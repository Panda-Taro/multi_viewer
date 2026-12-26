/*
 * mtl-st2110-tx.c ― SDP どおりに ST2110-20／-30 を送る試験用の送信プログラム（ステップ1a〜1d）
 *
 * ステップ0 追補4 の試験台（mtl-interlace-loopback.c）は送受信を 1 プロセスで行っていた。
 * ステップ1a では受信を受信部（receiver/ の mv-receiver）に置き換えるため、送信だけを
 * 独立に起動できるよう切り出した。送る内容は SDP（receiver/tests/samples/lb-*.sdp 等）で決める。
 *   - 映像: st20p。最大 4 系統（ステップ1b）。1920×1080 interlace 等、SDP の fmtp のとおり。
 *           PM=2110GPM なら GPM、それ以外は BPM で送る（IF-VID-06 の受信確認用）。
 *           各ラインの先頭に印を書く: "MVTX"、通し番号（BE32）、ライン番号（BE16）、
 *           第2フィールドなら 1、系統番号（1〜4）。受信部・検証用の受け側が、フィールドの並びと
 *           系統番号の取り違えがないこと（FR-VID-06）を画素で確かめるため。
 *           画素の残りは、MTL のフレームバッファを初めて使うときに 1 回だけ埋める（毎回は埋めない。
 *           4 系統で毎秒 約 621MB の memset を送信側で使わないため）
 *   - 音声: st30p。SDP の L16／L24、チャンネル数、ptime のとおり。ch1 は 1 kHz・−6.02 dBFS、
 *           ch2 は 2 kHz・−12.04 dBFS、以降 ch ごとに周波数を上げ振幅を半分にした正弦波
 *           （受信側で先頭 2ch を正しく取り出せたかをピークで確かめるため）
 *   - SDP の系統（A／B）のうち、MTL のポートを指定した系統へ送る
 *
 * 安全のため、既定では宛先が 127.0.0.0/8 かつポートが kernel:lo の場合しか送らない
 * （NIC にパケットを出さない）。それ以外は --allow-non-loopback を明示したときだけ送る。
 * MTL の初期化前に、Hyper-V の vdev_netvsc に対する安全確認（付録F-4）を必ず通す。
 *
 * 使い方:
 *   mtl-st2110-tx [--video-sdp [CH:]FILE]... [--audio-sdp FILE] [--port-a kernel:lo]
 *                 [--port-b NAME] [--legs auto|a|b|ab] [--seconds N] [--lcores LIST | --cpus LIST]
 *                 [--data-quota-mbs-per-sch MBPS]
 *                 [--stop-video CH@SEC]... [--mute-a-at SEC] [--unmute-a-at SEC] [--mute-port N]
 *                 [--mtl-log-level LEVEL] [--preflight] [--allow-non-loopback]
 *   --video-sdp は 4 回まで繰り返せる。CH（1〜4）を省くと、空いている小さい番号を順に使う。
 *   --stop-video は、送信開始から SEC 秒でその系統の送信を止める（セッションを解放する。
 *   他の系統はそのまま送り続ける。受信部の系統ごとの独立の確認用。ステップ1b）。
 *   --mute-a-at は A系の宛先ポートを --mute-port（既定 39999）に付け替えて A系を受信側から
 *   消す（B系はそのまま）。2 ポートで送るときだけ意味がある（ST2022-7 の試験用）。
 *   --cpus は、このプログラム全体（MTL のスレッドを含む）を指定した CPU に限定し、MTL の
 *   スケジューラを lcore ではなく普通のスレッドとして動かす（MTL_FLAG_TASKLET_THREAD）。
 *   VM の検証で受信部と同じ計算機で動かすとき、受信部が指定した lcore と取り合わないため
 *   （ステップ1c）。MTL のプロセス間の lcore 管理は、DPDK が振り直した lcore 番号で使用中を
 *   記録するため、2 つのプロセスがそれぞれ lcore を指定すると正しく避けられない。スレッドで
 *   動かせば lcore を使わないので、その管理に載らない（receiver/src/mv_rx.h の lcores の説明）。
 *   --data-quota-mbs-per-sch は MTL のスケジューラ 1 つあたりの帯域枠（受信部と同じ指定）。
 *   ただし送信の映像の 1 系統あたりの帯域は、受信と同じではない（ステップ1d で確認）。MTL の
 *   st20_tx_create は interlace のとき高さを半分にしてから st20_get_bandwidth_bps を呼び、
 *   st20_get_bandwidth_bps も interlace なら半分にするため、1080i59.94 10bit は 1 系統
 *   647 Mbps × ポート数になる（受信の st20_rx_create_with_mask は高さをそのまま渡すので 1294）。
 *   送信の音声は 帯域枠 ÷ 300（tx_audio_sessions_max_per_sch の既定）。したがって 4 系統を
 *   2 つのスケジューラに分けるには帯域枠 1300（647×2＋音声 4＝1298）を指定する。2600 では
 *   4 系統（2588）＋音声（8）＝2596 が 1 つに収まり、分かれない（ステップ1c の s1・s2 の送信）。
 *   この食い違いは MTL の上流のもの。本ツールは MTL を変更せず、計算をそのまま表示する。
 *
 * 終了コード: 0=正常 / 1=引数の誤り / 2=SDP を拒否 / 3=安全確認・MTL の失敗
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mtl_api.h>
#include <st30_pipeline_api.h>
#include <st_pipeline_api.h>

#include "mv_netvsc_guard.h"
#include "mv_sch_info.h"
#include "mv_sdp.h"

#define TX_LEG_MAX 2
#define TX_VIDEO_MAX 4
#define TX_FB_MAX 8
/* 送信の音声の帯域枠の割り算（MTL の tx_audio_sessions_max_per_sch の既定。st30_tx_create は
 * 「帯域枠 ÷ これ」を音声 1 セッションの枠にする。本ツールは mtl_init_params で変えない） */
#define TX_MTL_AUDIO_PER_SCH 300

struct tx_cfg {
  int n_video;
  int video_ch[TX_VIDEO_MAX];
  const char* video_sdp[TX_VIDEO_MAX];
  double video_stop_at[TX_VIDEO_MAX + 1]; /* 系統番号で引く。負なら止めない */
  const char* audio_sdp;
  char port[TX_LEG_MAX][MTL_PORT_MAX_LEN];
  int legs_mask; /* 0=自動 */
  double seconds;
  double mute_a_at, unmute_a_at;
  int mute_port;
  const char* lcores;
  const char* cpus;   /* --cpus（プロセス全体の CPU。MTL のスケジューラはスレッドで動かす） */
  uint32_t quota_mbs; /* --data-quota-mbs-per-sch（0＝MTL の既定） */
  int log_level;
  bool preflight, allow_non_loopback;
};

struct tx_stream {
  bool on;
  struct mv_stream st;
  int n_sp, sp_leg[TX_LEG_MAX];
};

struct tx_ctx;

/* 映像 1 系統 */
struct tx_video {
  struct tx_ctx* c;
  int ch;               /* 系統番号 1〜4（画素の印に書く） */
  const char* path;
  struct tx_stream s;
  st20p_tx_handle h;
  pthread_t thr;
  bool thr_on;
  volatile int stop;    /* この系統だけを止める */
  uint64_t count;
  double stop_at;       /* 負なら止めない */
  bool stopped;
  double stopped_at;
  /* 止める前に取った統計（解放後は取れないため） */
  bool have_stats;
  uint64_t frames_sent, packets[TX_LEG_MAX];
  /* 初めて見るフレームバッファだけ全体を埋める */
  void* fb_seen[TX_FB_MAX];
  int n_fb_seen;
  char name[32];
  /* MTL のスケジューラ（ステップ1d）。quota_mbs は st20_tx_create と同じ計算で求めた帯域 */
  uint32_t quota_mbs;
  int sch;
};

struct tx_ctx {
  struct tx_cfg cfg;
  mtl_handle mt;
  int n_v;
  struct tx_video v[TX_VIDEO_MAX];
  struct tx_stream a;
  st30p_tx_handle ah;
  pthread_t athr;
  bool athr_on;
  uint64_t a_count;
  size_t a_frame_size;
  uint64_t a_sample_idx;
};

static volatile sig_atomic_t g_stop;
static void on_signal(int s) {
  (void)s;
  g_stop = 1;
}
static bool stopped(void) { return g_stop != 0; }

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static enum st_fps rate_to_fps(enum mv_rate r) {
  /* enum mv_rate は enum st_fps と同じ並び（mv_sdp.h） */
  return r == MV_RATE_INVALID ? ST_FPS_MAX : (enum st_fps)r;
}

static enum st20_fmt depth_to_fmt(uint32_t d) {
  return d == 8 ? ST20_FMT_YUV_422_8BIT : (d == 12 ? ST20_FMT_YUV_422_12BIT : ST20_FMT_YUV_422_10BIT);
}

static enum st30_ptime us_to_ptime(uint32_t us) {
  switch (us) {
    case 125:
      return ST30_PTIME_125US;
    case 250:
      return ST30_PTIME_250US;
    case 333:
      return ST30_PTIME_333US;
    case 4000:
      return ST30_PTIME_4MS;
    default:
      return ST30_PTIME_1MS;
  }
}

/* ------------------------------------------------------------------------- */
static void usage(void) {
  printf(
      "使い方: mtl-st2110-tx [--video-sdp [CH:]FILE]... [--audio-sdp FILE] [--port-a kernel:lo]\n"
      "                      [--port-b NAME] [--legs auto|a|b|ab] [--seconds N]\n"
      "                      [--lcores LIST | --cpus LIST] [--data-quota-mbs-per-sch MBPS]\n"
      "                      [--stop-video CH@SEC]... [--mute-a-at SEC]\n"
      "                      [--unmute-a-at SEC] [--mute-port N] [--mtl-log-level LEVEL]\n"
      "                      [--preflight] [--allow-non-loopback]\n");
}

/* "[CH:]FILE" を分ける。CH を省いたら 0 */
static int split_ch(const char* v, int* ch, const char** file) {
  *ch = 0;
  *file = v;
  if (v[0] >= '1' && v[0] <= '0' + TX_VIDEO_MAX && v[1] == ':') {
    *ch = v[0] - '0';
    *file = v + 2;
  }
  return **file ? 0 : -1;
}

static int parse_args(struct tx_cfg* c, int argc, char** argv) {
  memset(c, 0, sizeof(*c));
  snprintf(c->port[0], sizeof(c->port[0]), "kernel:lo");
  c->seconds = 10;
  c->mute_a_at = c->unmute_a_at = -1;
  c->mute_port = 39999;
  c->log_level = MTL_LOG_LEVEL_INFO;
  for (int k = 0; k <= TX_VIDEO_MAX; k++) c->video_stop_at[k] = -1;
  for (int i = 1; i < argc; i++) {
    const char* a = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEEDV()                                         \
  do {                                                  \
    if (!v) {                                           \
      fprintf(stderr, "%s に値が必要です\n", a);        \
      return -1;                                        \
    }                                                   \
    i++;                                                \
  } while (0)
    if (!strcmp(a, "--video-sdp")) {
      NEEDV();
      int ch;
      const char* file;
      if (c->n_video >= TX_VIDEO_MAX || split_ch(v, &ch, &file) < 0) {
        fprintf(stderr, "--video-sdp は [CH:]FILE の形で %d 回まで\n", TX_VIDEO_MAX);
        return -1;
      }
      c->video_ch[c->n_video] = ch;
      c->video_sdp[c->n_video] = file;
      c->n_video++;
    } else if (!strcmp(a, "--stop-video")) {
      NEEDV();
      const char* at = strchr(v, '@');
      const int ch = atoi(v);
      if (!at || ch < 1 || ch > TX_VIDEO_MAX || !(atof(at + 1) >= 0)) {
        fprintf(stderr, "--stop-video は CH@SEC（CH は 1〜%d）\n", TX_VIDEO_MAX);
        return -1;
      }
      c->video_stop_at[ch] = atof(at + 1);
    } else if (!strcmp(a, "--audio-sdp")) {
      NEEDV();
      c->audio_sdp = v;
    } else if (!strcmp(a, "--port-a") || !strcmp(a, "--port-b")) {
      NEEDV();
      snprintf(c->port[a[7] == 'a' ? 0 : 1], MTL_PORT_MAX_LEN, "%s", v);
    } else if (!strcmp(a, "--legs")) {
      NEEDV();
      if (!strcmp(v, "auto"))
        c->legs_mask = 0;
      else if (!strcmp(v, "a"))
        c->legs_mask = 1;
      else if (!strcmp(v, "b"))
        c->legs_mask = 2;
      else if (!strcmp(v, "ab"))
        c->legs_mask = 3;
      else {
        fprintf(stderr, "--legs は auto|a|b|ab\n");
        return -1;
      }
    } else if (!strcmp(a, "--seconds")) {
      NEEDV();
      c->seconds = atof(v);
    } else if (!strcmp(a, "--mute-a-at")) {
      NEEDV();
      c->mute_a_at = atof(v);
    } else if (!strcmp(a, "--unmute-a-at")) {
      NEEDV();
      c->unmute_a_at = atof(v);
    } else if (!strcmp(a, "--mute-port")) {
      NEEDV();
      c->mute_port = atoi(v);
    } else if (!strcmp(a, "--lcores")) {
      NEEDV();
      c->lcores = v;
    } else if (!strcmp(a, "--cpus")) {
      NEEDV();
      c->cpus = v;
    } else if (!strcmp(a, "--data-quota-mbs-per-sch")) {
      NEEDV();
      char* end = NULL;
      const unsigned long q = strtoul(v, &end, 10);
      if (!*v || *end || q > 1000000ul) {
        fprintf(stderr, "--data-quota-mbs-per-sch は 0〜1000000（Mbps）\n");
        return -1;
      }
      c->quota_mbs = (uint32_t)q;
    } else if (!strcmp(a, "--mtl-log-level")) {
      NEEDV();
      static const char* names[] = {"debug", "info", "notice", "warning", "error", "crit"};
      c->log_level = -1;
      for (int k = 0; k < 6; k++)
        if (!strcmp(v, names[k])) c->log_level = k;
      if (c->log_level < 0) {
        fprintf(stderr, "--mtl-log-level が不正です\n");
        return -1;
      }
    } else if (!strcmp(a, "--preflight")) {
      c->preflight = true;
    } else if (!strcmp(a, "--allow-non-loopback")) {
      c->allow_non_loopback = true;
    } else if (!strcmp(a, "--help")) {
      usage();
      return 1;
    } else {
      fprintf(stderr, "不明な引数: %s\n", a);
      return -1;
    }
#undef NEEDV
  }
  if (c->lcores && c->cpus) {
    fprintf(stderr, "--lcores と --cpus は同時に指定できません（--cpus では lcore を使わない）\n");
    return -1;
  }
  /* 系統番号を決める（省いたものは空いている小さい番号から） */
  bool used[TX_VIDEO_MAX + 1] = {false};
  for (int k = 0; k < c->n_video; k++) {
    const int ch = c->video_ch[k];
    if (!ch) continue;
    if (used[ch]) {
      fprintf(stderr, "--video-sdp: 系統 %d が重複しています\n", ch);
      return -1;
    }
    used[ch] = true;
  }
  for (int k = 0; k < c->n_video; k++) {
    if (c->video_ch[k]) continue;
    for (int ch = 1; ch <= TX_VIDEO_MAX; ch++)
      if (!used[ch]) {
        used[ch] = true;
        c->video_ch[k] = ch;
        break;
      }
  }
  for (int ch = 1; ch <= TX_VIDEO_MAX; ch++)
    if (c->video_stop_at[ch] >= 0 && !used[ch]) {
      fprintf(stderr, "--stop-video: 系統 %d は送信しません\n", ch);
      return -1;
    }
  if (!c->n_video && !c->audio_sdp) {
    fprintf(stderr, "--video-sdp と --audio-sdp の少なくとも一方が必要です\n");
    return -1;
  }
  if (!(c->seconds > 0)) {
    fprintf(stderr, "--seconds は正の数\n");
    return -1;
  }
  if (c->mute_port <= 0 || c->mute_port > 65535) {
    fprintf(stderr, "--mute-port が不正です\n");
    return -1;
  }
  return 0;
}

static int load(const char* path, enum mv_media_kind kind, struct tx_stream* s) {
  struct mv_sdp* sdp = calloc(1, sizeof(*sdp));
  struct mv_verdict* v = calloc(1, sizeof(*v));
  char err[512];
  int ret = -1;
  if (!sdp || !v) goto out;
  printf("--- 送信する%sの SDP: %s ---\n", mv_kind_name(kind), path);
  if (mv_sdp_load_file(path, sdp, err, sizeof(err)) < 0) {
    printf("  読めません: %s\n", err);
    goto out;
  }
  ret = mv_sdp_get_stream(sdp, kind, false, &s->st, v);
  if (s->st.n_legs > 0) mv_stream_print(stdout, &s->st);
  mv_verdict_print(stdout, v, "  ");
  if (ret < 0) printf("  この SDP は受信部で受理されない形式のため、送信しません\n");
out:
  free(sdp);
  free(v);
  return ret;
}

/* 送る系統を決め、宛先の安全を確かめる */
static int plan(struct tx_ctx* c, struct tx_stream* s, const char* name) {
  const int avail = s->st.n_legs == 2 ? 3 : 1;
  int want = c->cfg.legs_mask;
  if (!want) want = 1 | ((s->st.n_legs == 2 && c->cfg.port[1][0]) ? 2 : 0);
  if (want & ~avail) {
    fprintf(stderr, "%s: SDP に B系が無いため B系へは送れません\n", name);
    return -1;
  }
  s->n_sp = 0;
  for (int l = 0; l < TX_LEG_MAX; l++) {
    if (!(want & (1 << l))) continue;
    if (!c->cfg.port[l][0]) {
      fprintf(stderr, "%s: %s系の MTL ポートが指定されていません\n", name, l ? "B" : "A");
      return -1;
    }
    const struct mv_stream_leg* L = &s->st.leg[l];
    char ip[20];
    mv_ip_str(L->dst_ip, ip, sizeof(ip));
    const bool loop = mv_ip_is_loopback(L->dst_ip) && !strcmp(c->cfg.port[l], "kernel:lo");
    if (!loop && !c->cfg.allow_non_loopback) {
      fprintf(stderr,
              "%s %s系: 宛先 %s:%u／ポート %s はループバックではありません。NIC にパケットを出さない"
              "ため送信しません（意図して送る場合は --allow-non-loopback）\n",
              name, l ? "B" : "A", ip, L->udp_port, c->cfg.port[l]);
      return -1;
    }
    printf("%s %s系: %s → %s:%u（PT %d）\n", name, l ? "B" : "A", c->cfg.port[l], ip, L->udp_port,
           L->pt);
    s->sp_leg[s->n_sp++] = l;
  }
  if (s->n_sp == 2 && !strcmp(c->cfg.port[0], c->cfg.port[1])) {
    fprintf(stderr,
            "%s: A系と B系に同じ MTL ポート名（%s）は使えません（MTL はセッションの 2 ポートを名前で"
            "対応付けるため。lib/src/mt_util.c mt_build_port_map）\n",
            name, c->cfg.port[0]);
    return -1;
  }
  s->on = true;
  return 0;
}

static void fill_tx_port(struct st_tx_port* p, const struct tx_ctx* c, const struct tx_stream* s) {
  p->num_port = (uint8_t)s->n_sp;
  for (int i = 0; i < s->n_sp; i++) {
    const struct mv_stream_leg* L = &s->st.leg[s->sp_leg[i]];
    snprintf(p->port[i], MTL_PORT_MAX_LEN, "%s", c->cfg.port[s->sp_leg[i]]);
    memcpy(p->dip_addr[i], L->dst_ip, MTL_IP_ADDR_LEN);
    p->udp_port[i] = L->udp_port;
  }
  p->payload_type = (uint8_t)s->st.leg[s->sp_leg[0]].pt;
}

/* ------------------------------------------------------------------------- */
/* 映像                                                                        */
/* ------------------------------------------------------------------------- */
static void put_be32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

/* フィールドに印を書く。ライン先頭 12 バイト: "MVTX"、通し番号、ライン番号、第2なら 1、系統番号。
 * バッファ全体（印以外）は、そのバッファを初めて使うときに 1 回だけ埋める */
static void fill_field(struct tx_video* v, struct st_frame* f, uint32_t counter) {
  const bool second = f->second_field;
  const size_t ls = f->linesize[0];
  uint32_t lines = st_frame_data_height(f);
  if (!f->addr[0] || ls < 16) return;
  if (f->data_size && (size_t)lines * ls > f->data_size) lines = (uint32_t)(f->data_size / ls);
  uint8_t* base = (uint8_t*)f->addr[0];
  bool seen = false;
  for (int i = 0; i < v->n_fb_seen; i++)
    if (v->fb_seen[i] == f->addr[0]) seen = true;
  if (!seen) {
    memset(base, 0x95, (size_t)lines * ls);
    if (v->n_fb_seen < TX_FB_MAX) v->fb_seen[v->n_fb_seen++] = f->addr[0];
  }
  for (uint32_t l = 0; l < lines; l++) {
    uint8_t* p = base + (size_t)l * ls;
    p[0] = 'M';
    p[1] = 'V';
    p[2] = 'T';
    p[3] = 'X';
    put_be32(p + 4, counter);
    p[8] = (uint8_t)(l >> 8);
    p[9] = (uint8_t)l;
    p[10] = second ? 1 : 0;
    p[11] = (uint8_t)v->ch;
  }
}

static void* video_thread(void* arg) {
  struct tx_video* v = arg;
  while (!stopped() && !v->stop) {
    struct st_frame* f = st20p_tx_get_frame(v->h);
    if (!f) continue;
    fill_field(v, f, (uint32_t)__atomic_load_n(&v->count, __ATOMIC_RELAXED));
    st20p_tx_put_frame(v->h, f);
    __atomic_add_fetch(&v->count, 1, __ATOMIC_RELAXED);
  }
  return NULL;
}

static void video_take_stats(struct tx_video* v) {
  if (!v->h) return;
  struct st20_tx_user_stats s;
  memset(&s, 0, sizeof(s));
  st20p_tx_get_session_stats(v->h, &s);
  v->frames_sent = s.common.stat_frames_sent;
  for (int i = 0; i < v->s.n_sp && i < TX_LEG_MAX; i++) v->packets[i] = s.common.port[i].packets;
  v->have_stats = true;
}

/* 1 系統の送信を止めてセッションを解放する（他の系統はそのまま） */
static void video_stop(struct tx_video* v, double el) {
  if (v->stopped) return;
  v->stop = 1;
  if (v->thr_on) {
    st20p_tx_wake_block(v->h);
    pthread_join(v->thr, NULL);
    v->thr_on = false;
  }
  video_take_stats(v);
  if (v->h) {
    st20p_tx_free(v->h);
    v->h = NULL;
  }
  v->stopped = true;
  v->stopped_at = el;
}

static int video_open(struct tx_ctx* c, struct tx_video* v) {
  const struct mv_video_format* f = &v->s.st.video;
  struct st20p_tx_ops o;
  memset(&o, 0, sizeof(o));
  snprintf(v->name, sizeof(v->name), "mv-test-tx-video%d", v->ch);
  o.name = v->name;
  o.priv = v;
  fill_tx_port(&o.port, c, &v->s);
  o.width = f->width;
  o.height = f->height;
  o.fps = rate_to_fps(f->out_rate);
  o.interlaced = f->interlace;
  o.transport_fmt = depth_to_fmt(f->depth);
  o.input_fmt = st_frame_fmt_from_transport(o.transport_fmt);
  o.transport_pacing = ST21_PACING_NARROW;
  o.transport_packing = f->pm == MV_PM_GPM ? ST20_PACKING_GPM : ST20_PACKING_BPM;
  o.device = ST_PLUGIN_DEVICE_AUTO;
  o.framebuff_cnt = 3;
  o.flags = ST20P_TX_FLAG_BLOCK_GET;
  if (o.fps == ST_FPS_MAX) {
    fprintf(stderr, "映像のレートを MTL の fps に対応付けられません\n");
    return -1;
  }
  /* MTL がこのセッションをスケジューラに載せるときの帯域（lib/src/st2110/st_tx_video_session.c の
   * st20_tx_create と同じ計算）。interlace では高さを半分にしてから st20_get_bandwidth_bps に渡し、
   * st20_get_bandwidth_bps の中でもう一度半分になる。ポート数を掛ける */
  {
    uint64_t bps = 0;
    const int h = o.interlaced ? (int)(o.height >> 1) : (int)o.height;
    if (st20_get_bandwidth_bps((int)o.width, h, o.transport_fmt, o.fps, o.interlaced, &bps) == 0)
      v->quota_mbs = (uint32_t)(bps / (1000 * 1000)) * (uint32_t)o.port.num_port;
  }
  v->h = st20p_tx_create(c->mt, &o);
  if (!v->h) {
    fprintf(stderr, "映像 系統%d: st20p_tx_create に失敗しました\n", v->ch);
    return -1;
  }
  v->sch = st20p_tx_get_sch_idx(v->h);
  printf("映像 系統%d の送信: %ux%u%s fps=%d packing=%s 1 枚 %zu バイト、MTL のスケジューラ sch %d"
         "（このセッションの帯域 %u Mbps。st20_tx_create の計算）\n",
         v->ch, f->width, f->height, f->interlace ? " interlace" : "", (int)o.fps,
         o.transport_packing == ST20_PACKING_GPM ? "GPM" : "BPM", st20p_tx_frame_size(v->h), v->sch,
         v->quota_mbs);
  return 0;
}

/* 送信のスケジューラの数の予想（ステップ1d）。MTL の mt_sch_get_by_socket と同じく、作成した順に
 * 「合計＋帯域 ≦ 帯域枠（または空のスケジューラ）」の最初のものに載せる。映像のあとに音声（帯域枠 ÷ 300）。
 * 帯域枠が 0（MTL の既定）のときは予想しない。実際の数（映像が載った sch の種類）と並べて出す */
static void report_tx_plan(const struct tx_ctx* c) {
  const uint32_t limit = c->cfg.quota_mbs;
  int actual_n = 0, actual[TX_VIDEO_MAX];
  for (int k = 0; k < c->n_v; k++) {
    const struct tx_video* v = &c->v[k];
    if (!v->h || v->sch < 0) continue;
    bool seen = false;
    for (int i = 0; i < actual_n; i++)
      if (actual[i] == v->sch) seen = true;
    if (!seen) actual[actual_n++] = v->sch;
  }
  printf("送信のスケジューラ（映像）: 実際 %d 個（", actual_n);
  for (int k = 0; k < c->n_v; k++)
    printf("%s系統%d→sch %d／%u Mbps", k ? "、" : "", c->v[k].ch, c->v[k].sch, c->v[k].quota_mbs);
  printf("）\n");
  if (!limit) {
    printf("送信のスケジューラの予想: 帯域枠が MTL の既定のため予想しない\n");
    printf("tx.sch_video_count=%d\ntx.sch_expected=\n", actual_n);
    return;
  }
  uint32_t tot[TX_VIDEO_MAX + 1];
  int n = 0;
  uint32_t q[TX_VIDEO_MAX + 1];
  int nq = 0;
  for (int k = 0; k < c->n_v; k++)
    if (c->v[k].h) q[nq++] = c->v[k].quota_mbs;
  if (c->ah) q[nq++] = limit / TX_MTL_AUDIO_PER_SCH;
  for (int i = 0; i < nq; i++) {
    int s = 0;
    while (s < n && !(tot[s] == 0 || tot[s] + q[i] <= limit)) s++;
    if (s == n) tot[n++] = 0;
    tot[s] += q[i];
  }
  printf("送信のスケジューラの予想: %d 個（帯域枠 %u Mbps。映像の帯域は上の値、音声は %u Mbps）\n", n, limit,
         c->ah ? limit / TX_MTL_AUDIO_PER_SCH : 0);
  printf("tx.sch_video_count=%d\ntx.sch_expected=%d\n", actual_n, n);
}

/* 送信側の MTL のスケジューラのスレッドと CPU（受信部と同じ形式。ステップ1c） */
static void report_sch(void) {
  struct mv_sch_thread t[MV_SCH_THREADS_MAX];
  const int n = mv_sch_threads(t, MV_SCH_THREADS_MAX);
  printf("送信側の MTL のスケジューラ: スレッド %d 本\n", n < 0 ? 0 : n);
  for (int i = 0; i < n; i++)
    printf("  sch %d: スレッド mtl_sch_%d（tid %d）動いてよい CPU %s、最後に動いた CPU %d\n", t[i].sch,
           t[i].sch, t[i].tid, t[i].allowed, t[i].last_cpu);
}

/* ------------------------------------------------------------------------- */
/* 音声                                                                        */
/* ------------------------------------------------------------------------- */
static void* audio_thread(void* arg) {
  struct tx_ctx* c = arg;
  const struct mv_audio_format* af = &c->a.st.audio;
  const uint32_t ch = af->channels, bps = af->bits / 8;
  const double rate = af->clock;
  while (!stopped()) {
    struct st30_frame* f = st30p_tx_get_frame(c->ah);
    if (!f) continue;
    uint8_t* p = (uint8_t*)f->addr;
    const size_t n = (ch && bps) ? c->a_frame_size / ((size_t)ch * bps) : 0;
    for (size_t i = 0; i < n; i++) {
      const double t = (double)(c->a_sample_idx + i) / rate;
      for (uint32_t k = 0; k < ch; k++) {
        const double amp = 0.5 / (double)(1u << (k < 20 ? k : 20));
        const double x = amp * sin(2.0 * M_PI * 1000.0 * (double)(k + 1) * t);
        uint8_t* q = p + (i * ch + k) * bps;
        if (bps == 3) {
          const int32_t s = (int32_t)lrint(x * 8388607.0);
          q[0] = (uint8_t)((uint32_t)s >> 16);
          q[1] = (uint8_t)((uint32_t)s >> 8);
          q[2] = (uint8_t)s;
        } else {
          const int32_t s = (int32_t)lrint(x * 32767.0);
          q[0] = (uint8_t)((uint32_t)s >> 8);
          q[1] = (uint8_t)s;
        }
      }
    }
    c->a_sample_idx += n;
    st30p_tx_put_frame(c->ah, f);
    __atomic_add_fetch(&c->a_count, 1, __ATOMIC_RELAXED);
  }
  return NULL;
}

static int audio_open(struct tx_ctx* c) {
  const struct mv_audio_format* f = &c->a.st.audio;
  struct st30p_tx_ops o;
  memset(&o, 0, sizeof(o));
  o.name = "mv-test-tx-audio";
  o.priv = c;
  fill_tx_port(&o.port, c, &c->a);
  o.fmt = f->bits == 24 ? ST30_FMT_PCM24 : ST30_FMT_PCM16;
  o.channel = (uint16_t)f->channels;
  o.sampling = f->clock == 96000 ? ST30_SAMPLING_96K : ST30_SAMPLING_48K;
  o.ptime = us_to_ptime(f->ptime_us);
  const int pkt = st30_get_packet_size(o.fmt, o.ptime, o.sampling, o.channel);
  if (pkt <= 0) {
    fprintf(stderr, "st30_get_packet_size に失敗しました（%d）\n", pkt);
    return -1;
  }
  uint32_t ppf = (10000u + f->ptime_us / 2) / f->ptime_us; /* 10ms 相当 */
  if (ppf < 1) ppf = 1;
  o.framebuff_cnt = 4;
  o.framebuff_size = (uint32_t)pkt * ppf;
  o.flags = ST30P_TX_FLAG_BLOCK_GET;
  c->ah = st30p_tx_create(c->mt, &o);
  if (!c->ah) {
    fprintf(stderr, "st30p_tx_create に失敗しました\n");
    return -1;
  }
  c->a_frame_size = st30p_tx_frame_size(c->ah);
  if (!c->a_frame_size) c->a_frame_size = o.framebuff_size;
  printf("音声の送信: L%u/%u/%u ptime=%u µs（SDP の表記 %s）1 パケット %d バイト、1 フレーム %u パケット\n",
         f->bits, f->clock, f->channels, f->ptime_us, f->ptime_given ? f->ptime_raw : "なし", pkt,
         ppf);
  return 0;
}

/* A系の宛先ポートを付け替える（mute=true で --mute-port へ、false で元へ） */
static void mute_a(struct tx_ctx* c, bool mute) {
  for (int s = 0; s <= c->n_v; s++) {
    const bool is_audio = s == c->n_v;
    struct tx_stream* x = is_audio ? &c->a : &c->v[s].s;
    if (!x->on || x->n_sp < 2) continue;
    if (!is_audio && (c->v[s].stopped || !c->v[s].h)) continue;
    struct st_tx_dest_info d;
    memset(&d, 0, sizeof(d));
    for (int i = 0; i < x->n_sp; i++) {
      const struct mv_stream_leg* L = &x->st.leg[x->sp_leg[i]];
      memcpy(d.dip_addr[i], L->dst_ip, MTL_IP_ADDR_LEN);
      d.udp_port[i] = (mute && x->sp_leg[i] == 0) ? (uint16_t)c->cfg.mute_port : L->udp_port;
    }
    int r = is_audio ? st30p_tx_update_destination(c->ah, &d) : st20p_tx_update_destination(c->v[s].h, &d);
    char who[32];
    if (is_audio)
      snprintf(who, sizeof(who), "音声");
    else
      snprintf(who, sizeof(who), "映像 系統%d", c->v[s].ch);
    printf("[%s] A系を%s（update_destination=%d）\n", who, mute ? "止めた（宛先ポートを付け替え）" : "戻した", r);
  }
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  struct tx_ctx c;
  memset(&c, 0, sizeof(c));
  const int pa = parse_args(&c.cfg, argc, argv);
  if (pa > 0) return 0;
  if (pa < 0) return 1;

  c.n_v = c.cfg.n_video;
  bool any2 = false;
  for (int k = 0; k < c.n_v; k++) {
    struct tx_video* v = &c.v[k];
    v->c = &c;
    v->ch = c.cfg.video_ch[k];
    v->path = c.cfg.video_sdp[k];
    v->stop_at = c.cfg.video_stop_at[v->ch];
    char name[32];
    snprintf(name, sizeof(name), "映像 系統%d", v->ch);
    printf("=== %s ===\n", name);
    if (load(v->path, MV_MEDIA_VIDEO, &v->s) < 0) return 2;
    if (plan(&c, &v->s, name) < 0) return 1;
    if (v->s.n_sp == 2) any2 = true;
  }
  if (c.cfg.audio_sdp && load(c.cfg.audio_sdp, MV_MEDIA_AUDIO, &c.a) < 0) return 2;
  if (c.cfg.audio_sdp && plan(&c, &c.a, "音声") < 0) return 1;
  if (c.a.on && c.a.n_sp == 2) any2 = true;
  /* 同じ宛先（IP とポート）に 2 つのストリームを送らない（受信側で混ざり、系統の確認にならない） */
  for (int i = 0; i <= c.n_v; i++)
    for (int j = i + 1; j <= c.n_v; j++) {
      const struct tx_stream* x = i == c.n_v ? &c.a : &c.v[i].s;
      const struct tx_stream* y = j == c.n_v ? &c.a : &c.v[j].s;
      if (!x->on || !y->on) continue;
      for (int li = 0; li < x->n_sp; li++)
        for (int lj = 0; lj < y->n_sp; lj++) {
          const struct mv_stream_leg* A = &x->st.leg[x->sp_leg[li]];
          const struct mv_stream_leg* B = &y->st.leg[y->sp_leg[lj]];
          if (A->udp_port == B->udp_port && !memcmp(A->dst_ip, B->dst_ip, 4)) {
            fprintf(stderr, "宛先 :%u が 2 つのストリームで重なっています。SDP を確認してください\n",
                    A->udp_port);
            return 1;
          }
        }
    }
  if ((c.cfg.mute_a_at >= 0) && !any2)
    printf("注意: --mute-a-at は 2 ポートで送るときだけ意味があります（1 ポートでは何もしません）\n");

  if (mv_netvsc_guard(stdout) < 0) return 3;
  if (c.cfg.preflight) {
    printf("結果: 事前確認のみ（--preflight）。MTL は初期化していません\n");
    return 0;
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  /* MTL のポート: 使う系統を A、B の順に */
  /* 送信キューは系統（A／B）ごとに、その系統を使うセッションの数だけ */
  int use[TX_LEG_MAX] = {0, 0};
  for (int k = 0; k < c.n_v; k++)
    for (int i = 0; c.v[k].s.on && i < c.v[k].s.n_sp; i++) use[c.v[k].s.sp_leg[i]]++;
  for (int i = 0; c.a.on && i < c.a.n_sp; i++) use[c.a.sp_leg[i]]++;
  struct mtl_init_params p;
  memset(&p, 0, sizeof(p));
  int np = 0;
  for (int l = 0; l < TX_LEG_MAX; l++) {
    if (!use[l]) continue;
    snprintf(p.port[np], MTL_PORT_MAX_LEN, "%s", c.cfg.port[l]);
    p.pmd[np] = mtl_pmd_by_port_name(p.port[np]);
    if (p.pmd[np] == MTL_PMD_DPDK_USER) {
      fprintf(stderr, "ポート %s は DPDK（PCI）として扱われます。この試験用プログラムは対応しません\n",
              p.port[np]);
      return 1;
    }
    p.tx_queues_cnt[np] = (uint16_t)use[l];
    p.rx_queues_cnt[np] = 0;
    np++;
  }
  p.num_ports = (uint8_t)np;
  p.flags = MTL_FLAG_BIND_NUMA | MTL_FLAG_DEV_AUTO_START_STOP;
  p.log_level = (enum mtl_log_level)c.cfg.log_level;
  char lcores[128];
  if (c.cfg.lcores) {
    snprintf(lcores, sizeof(lcores), "%s", c.cfg.lcores);
    p.lcores = lcores;
  }
  p.data_quota_mbs_per_sch = c.cfg.quota_mbs;
  if (c.cfg.cpus) {
    /* プロセス全体を指定の CPU に限定する（以後に作られるスレッドはこの affinity を引き継ぐ）。
     * MTL は rte_eal_init を別スレッドで呼んで待つため（lib/src/dev/mt_dev.c の dev_eal_init_thread）、
     * EAL が main lcore に固定するのはそのスレッドだけで、このスレッドの affinity は変わらない。
     * スケジューラのスレッド（MTL_FLAG_TASKLET_THREAD）はセッションを作るときにこのスレッドから作られる */
    cpu_set_t set;
    char str[MV_CPULIST_LEN];
    if (mv_cpulist_parse(c.cfg.cpus, &set) < 0) {
      fprintf(stderr, "--cpus の形式が不正です: %s（例 4,5 や 4-5）\n", c.cfg.cpus);
      return 1;
    }
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
      fprintf(stderr, "--cpus %s に限定できません（%s）\n", c.cfg.cpus, strerror(errno));
      return 3;
    }
    p.flags |= MTL_FLAG_TASKLET_THREAD;
    mv_affinity_str(str, sizeof(str));
    printf("CPU: 送信プログラム全体を CPU %s に限定（MTL のスケジューラは lcore ではなくスレッドとして動かす。"
           "MTL のプロセス間の lcore 管理に載らない）\n",
           str);
  } else {
    char str[MV_CPULIST_LEN];
    mv_affinity_str(str, sizeof(str));
    printf("CPU: %s（lcore %s。MTL のスケジューラは lcore で動く）\n", str,
           c.cfg.lcores ? c.cfg.lcores : "は MTL に任せる");
  }
  if (c.cfg.quota_mbs)
    printf("MTL のスケジューラ: 帯域枠 1 つあたり %u Mbps（--data-quota-mbs-per-sch で指定）\n", c.cfg.quota_mbs);
  else
    printf("MTL のスケジューラ: 帯域枠は MTL の既定\n");

  int ret = 3;
  uint64_t t0 = now_ns();
  c.mt = mtl_init(&p);
  if (!c.mt) {
    fprintf(stderr, "mtl_init に失敗しました\n");
    return 3;
  }
  {
    char str[MV_CPULIST_LEN];
    mv_affinity_str(str, sizeof(str));
    printf("CPU: mtl_init の後の main スレッド: %s\n", str);
  }
  for (int k = 0; k < c.n_v; k++)
    if (c.v[k].s.on && video_open(&c, &c.v[k]) < 0) goto out;
  if (c.a.on && audio_open(&c) < 0) goto out;
  report_tx_plan(&c);
  for (int k = 0; k < c.n_v; k++) {
    if (!c.v[k].s.on) continue;
    if (pthread_create(&c.v[k].thr, NULL, video_thread, &c.v[k]) != 0) goto out;
    c.v[k].thr_on = true;
  }
  if (c.a.on) {
    if (pthread_create(&c.athr, NULL, audio_thread, &c) != 0) goto out;
    c.athr_on = true;
  }
  printf("送信を開始しました（%.1f 秒、映像 %d 系統［", c.cfg.seconds, c.n_v);
  for (int k = 0; k < c.n_v; k++) printf("%s%d", k ? "," : "", c.v[k].ch);
  printf("］、音声 %s）\n", c.a.on ? "あり" : "なし");

  t0 = now_ns();
  bool muted = false, unmuted = false, sch_reported = false;
  uint64_t last_print = t0;
  while (!stopped()) {
    struct timespec ts = {0, 50 * 1000 * 1000};
    nanosleep(&ts, NULL);
    const double el = (double)(now_ns() - t0) / 1e9;
    if (el >= c.cfg.seconds) break;
    if (!sch_reported && el >= 1.0) {
      /* スケジューラのスレッドは動き出してから名前が付くため、少し待ってから読む */
      report_sch();
      sch_reported = true;
    }
    if (!muted && c.cfg.mute_a_at >= 0 && el >= c.cfg.mute_a_at) {
      mute_a(&c, true);
      muted = true;
    }
    if (muted && !unmuted && c.cfg.unmute_a_at >= 0 && el >= c.cfg.unmute_a_at) {
      mute_a(&c, false);
      unmuted = true;
    }
    for (int k = 0; k < c.n_v; k++) {
      struct tx_video* v = &c.v[k];
      if (v->stop_at >= 0 && !v->stopped && v->h && el >= v->stop_at) {
        video_stop(v, el);
        printf("[%7.3f 秒] 映像 系統%d の送信を止めた（セッションを解放。%" PRIu64
               " 枚送信済み。他の系統は送り続ける）\n",
               el, v->ch, v->count);
      }
    }
    if (now_ns() - last_print >= 5000000000ull) {
      last_print = now_ns();
      printf("[%7.1f 秒] 映像", el);
      for (int k = 0; k < c.n_v; k++)
        printf(" 系統%d %" PRIu64 " 枚%s", c.v[k].ch, __atomic_load_n(&c.v[k].count, __ATOMIC_RELAXED),
               c.v[k].stopped ? "（停止）" : "");
      printf("、音声 %" PRIu64 " フレームを送信\n", __atomic_load_n(&c.a_count, __ATOMIC_RELAXED));
    }
  }
  g_stop = 1;
  ret = 0;
out:
  g_stop = 1;
  for (int k = 0; k < c.n_v; k++)
    if (c.v[k].thr_on) {
      c.v[k].stop = 1;
      st20p_tx_wake_block(c.v[k].h);
      pthread_join(c.v[k].thr, NULL);
      c.v[k].thr_on = false;
    }
  if (c.athr_on) {
    st30p_tx_wake_block(c.ah);
    pthread_join(c.athr, NULL);
  }
  const double el = (double)(now_ns() - t0) / 1e9;
  printf("--- 送信の集計 ---\n");
  printf("tx.seconds=%.3f\n", el);
  printf("tx.video.streams=%d\n", c.n_v);
  for (int k = 0; k < c.n_v; k++) {
    struct tx_video* v = &c.v[k];
    if (v->h) {
      video_take_stats(v);
      st20p_tx_free(v->h);
      v->h = NULL;
    }
    printf("tx.video%d.sdp=%s\ntx.video%d.fields=%" PRIu64 "\n", v->ch, v->path, v->ch, v->count);
    if (v->have_stats) {
      printf("tx.video%d.frames_sent=%" PRIu64 "\n", v->ch, v->frames_sent);
      for (int i = 0; i < v->s.n_sp; i++)
        printf("tx.video%d.%s.packets=%" PRIu64 "\n", v->ch, v->s.sp_leg[i] ? "b" : "a", v->packets[i]);
    }
    if (v->stopped) printf("tx.video%d.stopped_at=%.3f\n", v->ch, v->stopped_at);
  }
  if (c.ah) {
    struct st30_tx_user_stats s;
    memset(&s, 0, sizeof(s));
    st30p_tx_get_session_stats(c.ah, &s);
    printf("tx.audio.frames=%" PRIu64 "\ntx.audio.frames_sent=%" PRIu64 "\n", c.a_count,
           s.common.stat_frames_sent);
    for (int i = 0; i < c.a.n_sp; i++)
      printf("tx.audio.%s.packets=%" PRIu64 "\n", c.a.sp_leg[i] ? "b" : "a",
             s.common.port[i].packets);
    st30p_tx_free(c.ah);
  }
  mtl_uninit(c.mt);
  return ret;
}
