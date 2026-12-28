/*
 * mv-receiver ― MultiViewer 受信部（ステップ1a・1b・1c）の単体プロセス
 *
 * 映像 4 系統（系統 1〜4。番号は固定、FR-VID-06）＋音声 1 系統の ST2110 ストリームを、
 * SDP ファイルと最小限のオプション（または設定ファイル）で、ST2022-7 の A系／B系で受信する。
 * 受信したフィールドは共有メモリ（mv_ipc.h）で合成部へ渡し、状態と統計は JSON で公開する。
 *
 * 系統ごとに独立している: ある系統の SDP が読めない・対応範囲外でも、その系統だけを
 * 「SDP 拒否」として残りの系統で受信を始める（FR-VID-03、FR-PTP-07 と同じ方針）。
 *
 * 使い方は mv-receiver --help、または receiver/README.md を参照。
 *
 * 終了コード: 0=正常 / 1=引数・設定の誤り、実行時の失敗 / 2=拒否した SDP がある /
 *             3=安全確認で中止、MTL の初期化に失敗、または受信を開始できなかった系統がある
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#include "mv_ipc.h"
#include "mv_netvsc_guard.h"
#include "mv_rx.h"
#include "mv_sdp.h"

#define EXIT_USAGE 1
#define EXIT_SDP 2
#define EXIT_MTL 3
#define N_SRC (MV_VIDEO_CH_MAX + 1) /* [0]=音声、[1..4]=映像 系統1〜4 */
#define MAX_SCHED 16

struct sched_opt {
  double at;
  int ch;
  bool enable;
  char sdp[MV_PATH_LEN]; /* --switch-at の SDP（"" なら有効／無効の切り替え） */
};

struct opts {
  char sdp[N_SRC][MV_PATH_LEN];
  bool enabled[N_SRC];
  char field_log[MV_PATH_LEN];
  char dump_dir[MV_PATH_LEN];
  int dump_fields;
  bool preflight, check_sdp, strict_sdp, kv;
  struct sched_opt sched[MAX_SCHED];
  int n_sched;
  struct mv_rx_config cfg;
};

/* フィールド・音声の観察（ログ・保存。合成部への受け渡しは mv_rx の中で共有メモリに行う）。
 * 映像スレッドは系統ごとにあるため、コールバックは並行して呼ばれる */
struct observer {
  pthread_mutex_t mu;
  FILE* field_log;
  const char* dump_dir;
  int dump_left[MV_VIDEO_CH_MAX + 1];
  int dumped;
  uint64_t dump_bytes;
  int32_t peak[2]; /* 先頭 2ch のピーク（絶対値、S32） */
  uint64_t audio_samples;
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static const char* src_name(int i) {
  static const char* names[N_SRC] = {"音声", "映像 系統1", "映像 系統2", "映像 系統3", "映像 系統4"};
  return (i >= 0 && i < N_SRC) ? names[i] : "?";
}

/* ------------------------------------------------------------------------- */
/* 設定（設定ファイルとコマンドラインで同じキー）                                */
/* ------------------------------------------------------------------------- */
static void usage(FILE* o) {
  fprintf(o,
          "使い方: mv-receiver [オプション]\n"
          "  SDP（系統ごと。系統番号 1〜4 は固定。FR-VID-06）\n"
          "    --video1-sdp FILE … --video4-sdp FILE  映像の SDP（ST2110-20。a=group:DUP があれば A系／B系）\n"
          "    --video-sdp FILE        --video1-sdp と同じ（ステップ1a との互換）\n"
          "    --audio-sdp FILE        音声の SDP（ST2110-30。同上）\n"
          "    --video1-enabled on|off … --video4-enabled、--audio-enabled  有効／無効（既定 on）\n"
          "    --strict-sdp            マルチキャストで a=source-filter が無い SDP を拒否する\n"
          "    SDP が無い系統は「未設定」、読めない・対応範囲外の系統は「SDP 拒否」として、\n"
          "    残りの系統で受信を始める\n"
          "  MTL のポート（系統ごと。kernel:<if>＝kernel socket／native_af_xdp:<if>＝AF_XDP／PCI＝DPDK）\n"
          "    --port-a NAME           A系（PRIMARY）のポート\n"
          "    --port-b NAME           B系（SECONDARY）のポート（省略すると A系だけを受信）\n"
          "    --sip-a/--sip-b IP      ポートの IP（DPDK の PCI ポートでは必須）\n"
          "    --netmask-a/-b, --gateway-a/-b IP\n"
          "    --legs auto|a|b|ab      受信する系統（既定 auto: ポートが指定された系統）\n"
          "  合成部への受け渡し（共有メモリ。receiver/src/mv_ipc.h）\n"
          "    --ipc on|off            共有メモリへ公開する（既定 on）\n"
          "    --ipc-prefix NAME       共有メモリの名前の接頭辞（既定 multiviewer → /dev/shm/multiviewer-video1 等）\n"
          "    --ipc-mode MODE         作るときの権限（8 進、既定 0640）\n"
          "    --ipc-unlink            終了時に共有メモリを削除する（検証用）\n"
          "  状態と統計の公開\n"
          "    --status-json FILE      現在の状態と統計を JSON で書く（一時ファイル → rename で置き換え）\n"
          "    --status-interval-ms MS 定期の書き換え間隔（既定 1000。状態が変わったときは即時）\n"
          "    --stats-interval SEC    統計を画面と JSON Lines に出す間隔（既定 5、0 で出さない）\n"
          "    --stats-json FILE       統計と出来事を JSON Lines で追記する（履歴）\n"
          "    --summary FILE          終了時に key=value で集計を書く（検証スクリプト用）\n"
          "  観察\n"
          "    --field-log FILE        フィールド 1 枚ごとの記録（CSV、全系統）\n"
          "    --dump-dir DIR          受信したフィールドを伝送形式のままファイルに保存する\n"
          "    --dump-fields N         系統ごとに保存する枚数（既定 2。--dump-dir と併用）\n"
          "  受信\n"
          "    --no-signal-ms MS       信号なしと判定するまでの時間（既定 1000。FR-GUI-11）\n"
          "    --audio-frame-ms MS     音声の 1 フレームの長さ（既定 10、1〜20）\n"
          "    --audio-ptime-fallback on|off  SDP の ptime と実ストリームが食い違うとき作り直す（既定 on）\n"
          "    --path-diff auto|on|off 経路差の計測（タイミングパーサ。既定 auto＝2 系統のとき on）\n"
          "    --video-framebuffers N  映像の受信バッファ数（既定 3）\n"
          "  MTL のスケジューラ（ステップ1c。付録Bの「早期に決めるべき事項」7）\n"
          "    --data-quota-mbs-per-sch MBPS  スケジューラ 1 つあたりの帯域枠（既定 0＝MTL の既定。全系統が\n"
          "                            1 つに載る）。映像 1 系統は 1080/59.94i が 1294、1080/59.94p が\n"
          "                            2589 Mbps（どちらも × ポート数。10bit）、\n"
          "                            音声は 帯域枠/1000 として、作る順（系統1〜4、音声）に詰めて載る。\n"
          "                            例: 1 ポートの 59.94i を 2 系統ずつ＝2600、1 系統ずつ＝1300\n"
          "                            （2 ポートなら倍。59.94p が混ざる場合は README を参照）\n"
          "    --lcores LIST           MTL に渡す lcore（例 1,2。既定は MTL に任せる）。スケジューラは\n"
          "                            指定した CPU のうち 0 以外を小さい順に使う。lcore を使う MTL の\n"
          "                            プロセスが他にあるときは指定しない（mv_rx.h の説明を参照）\n"
          "    --duration SEC          指定秒数で終了（既定 0＝Ctrl-C まで）\n"
          "    --mtl-log-level LEVEL   debug|info|notice|warning|error|crit（既定 info）\n"
          "  検証用\n"
          "    --disable-at CH:SEC     受信開始から SEC 秒で系統 CH（1〜4、audio）を無効にする（複数可）\n"
          "    --enable-at CH:SEC      同じく有効にする\n"
          "    --switch-at CH:SEC:FILE 受信開始から SEC 秒で系統 CH の素材を FILE の SDP に切り替える（複数可。\n"
          "                            Leave の系統なら有効にする。3 つのオプションを合わせて 16 件まで）\n"
          "  その他\n"
          "    --config FILE           設定ファイル（\"キー = 値\" の行。キーはオプション名から -- を除いたもの）\n"
          "    --check-sdp             SDP を解釈・検証して結果を出し、受信せずに終了する（MTL 不要）\n"
          "    --kv                    --check-sdp の結果を key=value でも出す\n"
          "    --preflight             SDP の検証と安全確認だけを行い、MTL を初期化せずに終了する\n"
          "    --help\n");
}

static bool parse_bool(const char* v, bool* out) {
  if (!v || !*v || !strcasecmp(v, "1") || !strcasecmp(v, "on") || !strcasecmp(v, "yes") ||
      !strcasecmp(v, "true")) {
    *out = true;
    return true;
  }
  if (!strcasecmp(v, "0") || !strcasecmp(v, "off") || !strcasecmp(v, "no") ||
      !strcasecmp(v, "false")) {
    *out = false;
    return true;
  }
  return false;
}

static bool parse_int(const char* v, long lo, long hi, int* out) {
  if (!v || !*v) return false;
  char* end = NULL;
  errno = 0;
  long x = strtol(v, &end, 10);
  if (errno || *end || x < lo || x > hi) return false;
  *out = (int)x;
  return true;
}

static bool parse_double(const char* v, double lo, double hi, double* out) {
  if (!v || !*v) return false;
  char* end = NULL;
  errno = 0;
  double x = strtod(v, &end);
  if (errno || *end || !(x >= lo && x <= hi)) return false;
  *out = x;
  return true;
}

static bool parse_ip(const char* v, uint8_t out[4]) {
  struct in_addr a;
  if (!v || inet_pton(AF_INET, v, &a) != 1) return false;
  memcpy(out, &a.s_addr, 4); /* ネットワークバイト順＝a.b.c.d の並び */
  return true;
}

static bool copy_str(char* dst, size_t n, const char* v) {
  if (!v || strlen(v) >= n) return false;
  memcpy(dst, v, strlen(v) + 1);
  return true;
}

/* "CH:SEC"（CH は 1〜4 または audio） */
static bool parse_sched(const char* v, struct sched_opt* s) {
  if (!v) return false;
  const char* colon = strchr(v, ':');
  if (!colon) return false;
  char chs[16];
  const size_t n = (size_t)(colon - v);
  if (!n || n >= sizeof(chs)) return false;
  memcpy(chs, v, n);
  chs[n] = '\0';
  if (!strcasecmp(chs, "audio") || !strcmp(chs, "0"))
    s->ch = MV_AUDIO_CH;
  else if (!parse_int(chs, 1, MV_VIDEO_CH_MAX, &s->ch))
    return false;
  return parse_double(colon + 1, 0, 30 * 24 * 3600.0, &s->at);
}

/* "CH:SEC:FILE" */
static bool parse_switch(const char* v, struct sched_opt* s) {
  const char* c1 = v ? strchr(v, ':') : NULL;
  const char* c2 = c1 ? strchr(c1 + 1, ':') : NULL;
  char head[64];
  if (!c2 || !c2[1] || (size_t)(c2 - v) >= sizeof(head)) return false;
  memcpy(head, v, (size_t)(c2 - v));
  head[c2 - v] = '\0';
  return parse_sched(head, s) && copy_str(s->sdp, sizeof(s->sdp), c2 + 1);
}

static bool is_flag_key(const char* k) {
  return !strcmp(k, "preflight") || !strcmp(k, "check-sdp") || !strcmp(k, "strict-sdp") ||
         !strcmp(k, "kv") || !strcmp(k, "help") || !strcmp(k, "ipc-unlink");
}

/* "video<N>-sdp"／"video<N>-enabled" の N（1〜4）を返す。違えば 0 */
static int video_key(const char* key, const char* suffix) {
  if (strncmp(key, "video", 5) || key[5] < '1' || key[5] > '0' + MV_VIDEO_CH_MAX || key[6] != '-')
    return 0;
  return strcmp(key + 7, suffix) ? 0 : key[5] - '0';
}

/* キーと値を 1 つ適用する。戻り値: 0=成功 / -1=誤り（err に理由） */
static int apply(struct opts* o, const char* key, const char* val, char* err, size_t errlen) {
  struct mv_rx_config* c = &o->cfg;
  bool b;
  int ch;
#define BAD(...)                          \
  do {                                    \
    snprintf(err, errlen, __VA_ARGS__);   \
    return -1;                            \
  } while (0)
  if ((ch = video_key(key, "sdp")) > 0 || !strcmp(key, "video-sdp")) {
    if (ch <= 0) ch = 1;
    if (!copy_str(o->sdp[ch], sizeof(o->sdp[ch]), val)) BAD("%s のパスが長すぎる", key);
  } else if ((ch = video_key(key, "enabled")) > 0) {
    if (!parse_bool(val, &b)) BAD("%s は on|off", key);
    o->enabled[ch] = b;
  } else if (!strcmp(key, "audio-sdp")) {
    if (!copy_str(o->sdp[0], sizeof(o->sdp[0]), val)) BAD("audio-sdp のパスが長すぎる");
  } else if (!strcmp(key, "audio-enabled")) {
    if (!parse_bool(val, &b)) BAD("audio-enabled は on|off");
    o->enabled[0] = b;
  } else if (!strcmp(key, "port-a") || !strcmp(key, "port-b")) {
    const int l = key[5] == 'a' ? MV_LEG_A : MV_LEG_B;
    if (!copy_str(c->port[l], sizeof(c->port[l]), val)) BAD("%s が長すぎる", key);
  } else if (!strcmp(key, "sip-a") || !strcmp(key, "sip-b")) {
    const int l = key[4] == 'a' ? MV_LEG_A : MV_LEG_B;
    if (!parse_ip(val, c->sip[l])) BAD("%s の IP アドレスが不正: %s", key, val ? val : "");
    c->has_sip[l] = true;
  } else if (!strcmp(key, "netmask-a") || !strcmp(key, "netmask-b")) {
    const int l = key[8] == 'a' ? MV_LEG_A : MV_LEG_B;
    if (!parse_ip(val, c->netmask[l])) BAD("%s が不正: %s", key, val ? val : "");
  } else if (!strcmp(key, "gateway-a") || !strcmp(key, "gateway-b")) {
    const int l = key[8] == 'a' ? MV_LEG_A : MV_LEG_B;
    if (!parse_ip(val, c->gateway[l])) BAD("%s が不正: %s", key, val ? val : "");
  } else if (!strcmp(key, "legs")) {
    if (!val) BAD("legs に値が必要");
    if (!strcasecmp(val, "auto"))
      c->legs_mask = 0;
    else if (!strcasecmp(val, "a"))
      c->legs_mask = 1;
    else if (!strcasecmp(val, "b"))
      c->legs_mask = 2;
    else if (!strcasecmp(val, "ab"))
      c->legs_mask = 3;
    else
      BAD("legs は auto|a|b|ab: %s", val);
  } else if (!strcmp(key, "ipc")) {
    if (!parse_bool(val, &b)) BAD("ipc は on|off");
    c->ipc = b;
  } else if (!strcmp(key, "ipc-prefix")) {
    if (!val || !mv_ipc_prefix_ok(val) || !copy_str(c->ipc_prefix, sizeof(c->ipc_prefix), val))
      BAD("ipc-prefix は英数字と - _ で %d 文字まで: %s", MV_IPC_PREFIX_MAX, val ? val : "");
  } else if (!strcmp(key, "ipc-mode")) {
    char* end = NULL;
    const unsigned long m = val ? strtoul(val, &end, 8) : 0;
    if (!val || !*val || *end || m > 0777 || !(m & 0600)) BAD("ipc-mode は 8 進の権限（例 0640）: %s", val ? val : "");
    c->ipc_mode = (unsigned)m;
  } else if (!strcmp(key, "ipc-unlink")) {
    if (!parse_bool(val, &b)) BAD("ipc-unlink は on|off");
    c->ipc_unlink = b;
  } else if (!strcmp(key, "status-json")) {
    if (!copy_str(c->status_json, sizeof(c->status_json), val)) BAD("status-json のパスが長すぎる");
  } else if (!strcmp(key, "status-interval-ms")) {
    if (!parse_int(val, 100, 60000, &c->status_interval_ms)) BAD("status-interval-ms は 100〜60000");
  } else if (!strcmp(key, "stats-interval")) {
    if (!parse_double(val, 0, 3600, &c->stats_interval_s)) BAD("stats-interval が不正");
  } else if (!strcmp(key, "stats-json")) {
    if (!copy_str(c->stats_json, sizeof(c->stats_json), val)) BAD("stats-json のパスが長すぎる");
  } else if (!strcmp(key, "summary")) {
    if (!copy_str(c->summary, sizeof(c->summary), val)) BAD("summary のパスが長すぎる");
  } else if (!strcmp(key, "field-log")) {
    if (!copy_str(o->field_log, sizeof(o->field_log), val)) BAD("field-log のパスが長すぎる");
  } else if (!strcmp(key, "dump-dir")) {
    if (!copy_str(o->dump_dir, sizeof(o->dump_dir), val)) BAD("dump-dir のパスが長すぎる");
  } else if (!strcmp(key, "dump-fields")) {
    if (!parse_int(val, 0, 1000, &o->dump_fields)) BAD("dump-fields は 0〜1000");
  } else if (!strcmp(key, "no-signal-ms")) {
    if (!parse_int(val, 200, 60000, &c->no_signal_ms)) BAD("no-signal-ms は 200〜60000");
  } else if (!strcmp(key, "audio-frame-ms")) {
    /* 1 フレームは共有メモリの 1 スロット（48kHz で最大 20ms）に収める */
    if (!parse_int(val, 1, 20, &c->audio_frame_ms)) BAD("audio-frame-ms は 1〜20");
  } else if (!strcmp(key, "audio-ptime-fallback")) {
    if (!parse_bool(val, &b)) BAD("audio-ptime-fallback は on|off");
    c->audio_ptime_fallback = b;
  } else if (!strcmp(key, "path-diff")) {
    if (val && !strcasecmp(val, "auto"))
      c->path_diff = -1;
    else if (parse_bool(val, &b))
      c->path_diff = b ? 1 : 0;
    else
      BAD("path-diff は auto|on|off");
  } else if (!strcmp(key, "video-framebuffers")) {
    if (!parse_int(val, 2, 16, &c->video_framebuffers)) BAD("video-framebuffers は 2〜16");
  } else if (!strcmp(key, "data-quota-mbs-per-sch")) {
    int q;
    if (!parse_int(val, 0, 1000000, &q)) BAD("data-quota-mbs-per-sch は 0〜1000000（Mbps。0＝MTL の既定）");
    c->data_quota_mbs_per_sch = (uint32_t)q;
  } else if (!strcmp(key, "lcores")) {
    if (!copy_str(c->lcores, sizeof(c->lcores), val)) BAD("lcores が長すぎる");
  } else if (!strcmp(key, "duration")) {
    if (!parse_double(val, 0, 30 * 24 * 3600.0, &c->duration_s)) BAD("duration が不正");
  } else if (!strcmp(key, "mtl-log-level")) {
    static const char* names[] = {"debug", "info", "notice", "warning", "error", "crit"};
    int lv = -1;
    for (int i = 0; val && i < 6; i++)
      if (!strcasecmp(val, names[i])) lv = i;
    if (lv < 0 && !parse_int(val, 0, 5, &lv)) BAD("mtl-log-level が不正: %s", val ? val : "");
    c->mtl_log_level = lv;
  } else if (!strcmp(key, "disable-at") || !strcmp(key, "enable-at")) {
    if (o->n_sched >= MAX_SCHED) BAD("%s は %d 件まで", key, MAX_SCHED);
    struct sched_opt s = {0};
    if (!parse_sched(val, &s)) BAD("%s は CH:SEC（CH は 1〜4 または audio）: %s", key, val ? val : "");
    s.enable = key[0] == 'e';
    o->sched[o->n_sched++] = s;
  } else if (!strcmp(key, "switch-at")) {
    if (o->n_sched >= MAX_SCHED) BAD("%s は %d 件まで", key, MAX_SCHED);
    struct sched_opt s = {0};
    if (!parse_switch(val, &s))
      BAD("switch-at は CH:SEC:FILE（CH は 1〜4 または audio）: %s", val ? val : "");
    o->sched[o->n_sched++] = s;
  } else if (!strcmp(key, "preflight")) {
    if (!parse_bool(val, &o->preflight)) BAD("preflight は on|off");
  } else if (!strcmp(key, "check-sdp")) {
    if (!parse_bool(val, &o->check_sdp)) BAD("check-sdp は on|off");
  } else if (!strcmp(key, "strict-sdp")) {
    if (!parse_bool(val, &o->strict_sdp)) BAD("strict-sdp は on|off");
  } else if (!strcmp(key, "kv")) {
    if (!parse_bool(val, &o->kv)) BAD("kv は on|off");
  } else {
    BAD("不明なキー: %s", key);
  }
  return 0;
#undef BAD
}

static char* trim(char* s) {
  while (isspace((unsigned char)*s)) s++;
  char* e = s + strlen(s);
  while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
  return s;
}

/* キー名の正規化: 先頭の -- を外し、_ を - にする */
static void norm_key(char* k) {
  if (k[0] == '-' && k[1] == '-') memmove(k, k + 2, strlen(k + 2) + 1);
  for (char* p = k; *p; p++)
    if (*p == '_') *p = '-';
}

static int load_config(struct opts* o, const char* path) {
  FILE* f = fopen(path, "r");
  if (!f) {
    fprintf(stderr, "設定ファイルを開けません: %s（%s）\n", path, strerror(errno));
    return -1;
  }
  char line[1024], err[256];
  int no = 0, ret = 0;
  while (fgets(line, sizeof(line), f)) {
    no++;
    char* s = trim(line);
    if (!*s || *s == '#' || *s == ';') continue;
    char* eq = strchr(s, '=');
    char* val = NULL;
    if (eq) {
      *eq = '\0';
      val = trim(eq + 1);
    }
    char key[64];
    if (!copy_str(key, sizeof(key), trim(s))) {
      fprintf(stderr, "%s:%d: キーが長すぎます\n", path, no);
      ret = -1;
      continue;
    }
    norm_key(key);
    if (!strcmp(key, "config")) {
      fprintf(stderr, "%s:%d: 設定ファイルの中で config は使えません\n", path, no);
      ret = -1;
      continue;
    }
    if (!val && !is_flag_key(key)) {
      fprintf(stderr, "%s:%d: %s に値がありません（\"キー = 値\"）\n", path, no, key);
      ret = -1;
      continue;
    }
    if (apply(o, key, val, err, sizeof(err)) < 0) {
      fprintf(stderr, "%s:%d: %s\n", path, no, err);
      ret = -1;
    }
  }
  fclose(f);
  return ret;
}

static void defaults(struct opts* o) {
  memset(o, 0, sizeof(*o));
  o->dump_fields = 2;
  for (int i = 0; i < N_SRC; i++) o->enabled[i] = true;
  struct mv_rx_config* c = &o->cfg;
  c->stats_interval_s = 5;
  c->no_signal_ms = 1000;
  c->audio_frame_ms = 10;
  c->audio_ptime_fallback = true;
  c->path_diff = -1;
  c->video_framebuffers = 3;
  c->mtl_log_level = 1; /* MTL_LOG_LEVEL_INFO */
  c->ipc = true;
  snprintf(c->ipc_prefix, sizeof(c->ipc_prefix), "%s", MV_IPC_PREFIX_DEFAULT);
  c->ipc_mode = 0640;
  c->status_interval_ms = 1000;
}

/* 戻り値: 0=続行 / 1=--help で終了 / -1=誤り */
static int parse_args(struct opts* o, int argc, char** argv) {
  char err[256];
  /* 1) --config を先に読み、2) コマンドラインで上書きする */
  for (int i = 1; i < argc; i++) {
    const char* a = argv[i];
    if (!strcmp(a, "--config") || !strncmp(a, "--config=", 9)) {
      const char* path = a[8] == '=' ? a + 9 : (i + 1 < argc ? argv[++i] : NULL);
      if (!path) {
        fprintf(stderr, "--config にファイル名が必要です\n");
        return -1;
      }
      if (load_config(o, path) < 0) return -1;
    }
  }
  for (int i = 1; i < argc; i++) {
    const char* a = argv[i];
    if (strncmp(a, "--", 2)) {
      fprintf(stderr, "不明な引数: %s（オプションは -- で始める）\n", a);
      return -1;
    }
    char key[64];
    const char* val = NULL;
    const char* eq = strchr(a, '=');
    const size_t klen = eq ? (size_t)(eq - a) : strlen(a);
    if (klen >= sizeof(key)) {
      fprintf(stderr, "オプション名が長すぎます: %s\n", a);
      return -1;
    }
    memcpy(key, a, klen);
    key[klen] = '\0';
    norm_key(key);
    if (eq) val = eq + 1;
    if (!strcmp(key, "config")) {
      if (!eq) i++;
      continue;
    }
    if (!strcmp(key, "help")) {
      usage(stdout);
      return 1;
    }
    if (!eq && !is_flag_key(key)) {
      if (i + 1 >= argc) {
        fprintf(stderr, "--%s に値が必要です\n", key);
        return -1;
      }
      val = argv[++i];
    }
    if (apply(o, key, val, err, sizeof(err)) < 0) {
      fprintf(stderr, "--%s: %s\n", key, err);
      return -1;
    }
  }
  return 0;
}

/* ------------------------------------------------------------------------- */
/* SDP                                                                         */
/* ------------------------------------------------------------------------- */
/* src を埋める。受理できなければ accepted=false と理由（他の系統には影響させない） */
static void load_source(const char* path, enum mv_media_kind kind, int idx, bool strict, bool kv,
                        bool enabled, struct mv_rx_source* src) {
  memset(src, 0, sizeof(*src));
  src->configured = true;
  src->enabled = enabled;
  snprintf(src->sdp_path, sizeof(src->sdp_path), "%s", path);
  struct mv_sdp* sdp = calloc(1, sizeof(*sdp));
  struct mv_verdict* v = calloc(1, sizeof(*v));
  char err[512];
  printf("--- %sの SDP: %s ---\n", src_name(idx), path);
  if (!sdp || !v) {
    snprintf(src->reason, sizeof(src->reason), "メモリを確保できない");
    printf("  拒否の理由: %s\n", src->reason);
    goto out;
  }
  if (mv_sdp_load_file(path, sdp, err, sizeof(err)) < 0) {
    snprintf(src->reason, sizeof(src->reason), "SDP を読めない: %s", err);
    printf("  拒否の理由: %s\n", err);
    goto out;
  }
  for (int i = 0; i < sdp->n_note; i++) printf("  字面: %s\n", sdp->note[i]);
  const int ret = mv_sdp_get_stream(sdp, kind, strict, &src->st, v);
  if (src->st.n_legs > 0) mv_stream_print(stdout, &src->st);
  mv_verdict_print(stdout, v, "  ");
  if (ret == 0) {
    src->accepted = true;
  } else {
    size_t off = 0;
    for (int i = 0; i < v->n_err && off < sizeof(src->reason); i++)
      off += (size_t)snprintf(src->reason + off, sizeof(src->reason) - off, "%s%s", i ? "／" : "",
                              v->err[i]);
    if (!src->reason[0]) snprintf(src->reason, sizeof(src->reason), "対応範囲外");
  }
  printf("  判定: %s\n", ret == 0 ? "受理" : "拒否（この系統は受信しない。他の系統は続ける。FR-VID-03）");
  if (kv) {
    char prefix[16];
    if (kind == MV_MEDIA_VIDEO)
      snprintf(prefix, sizeof(prefix), "video%.0d", idx == 1 ? 0 : idx); /* 系統1 は "video" */
    else
      snprintf(prefix, sizeof(prefix), "audio");
    mv_stream_print_kv(stdout, prefix, &src->st, v);
  }
out:
  free(sdp);
  free(v);
}

/* ------------------------------------------------------------------------- */
/* 観察（内部コールバック）                                                    */
/* ------------------------------------------------------------------------- */
static int mkdir_p(const char* dir) {
  char tmp[MV_PATH_LEN];
  if (!copy_str(tmp, sizeof(tmp), dir)) return -1;
  for (char* p = tmp + 1; *p; p++) {
    if (*p != '/') continue;
    *p = '\0';
    if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
    *p = '/';
  }
  if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
  return 0;
}

static void on_field(const struct mv_field* f, void* user) {
  struct observer* ob = user;
  const int ch = (f->channel >= 1 && f->channel <= MV_VIDEO_CH_MAX) ? f->channel : 0;
  pthread_mutex_lock(&ob->mu);
  if (ob->field_log) {
    fprintf(ob->field_log, "%d,%" PRIu64 ",%u,%d,%u,%u,%zu,%zu,%d,%u,%u,%u,", ch, f->seq,
            f->rtp_timestamp, f->second_field ? 2 : 1, f->field_lines, f->height_full, f->linesize,
            f->data_size, f->complete ? 1 : 0, f->pkts_total, f->pkts_leg[MV_LEG_A],
            f->pkts_leg[MV_LEG_B]);
    if (f->has_path_diff) fprintf(ob->field_log, "%" PRId64, f->path_diff_ns);
    fprintf(ob->field_log, ",%.3f\n", (double)f->arrival_mono_ns / 1e6);
  }
  const bool dump = ob->dump_dir && ob->dump_left[ch] > 0 && f->data && f->data_size;
  if (dump) ob->dump_left[ch]--;
  pthread_mutex_unlock(&ob->mu);
  if (dump) {
    char path[MV_PATH_LEN + 80];
    snprintf(path, sizeof(path), "%s/ch%d_field_%06" PRIu64 "_%s_%ux%u_ls%zu%s.pgroup", ob->dump_dir,
             ch, f->seq, f->second_field ? "f2" : "f1", f->width, f->field_lines, f->linesize,
             f->complete ? "" : "_incomplete");
    FILE* d = fopen(path, "wb");
    if (d) {
      const size_t n = fwrite(f->data, 1, f->data_size, d);
      fclose(d);
      pthread_mutex_lock(&ob->mu);
      ob->dump_bytes += n;
      ob->dumped++;
      pthread_mutex_unlock(&ob->mu);
    } else {
      fprintf(stderr, "フィールドを保存できません: %s（%s）\n", path, strerror(errno));
    }
  }
}

static void on_audio(const struct mv_audio_block* b, void* user) {
  struct observer* ob = user; /* 音声スレッドは 1 本なので排他は要らない */
  for (uint32_t i = 0; i < b->n_samples; i++) {
    for (uint32_t c = 0; c < b->channels && c < 2; c++) {
      int32_t s = b->samples[i * b->channels + c];
      const int32_t a = s == INT32_MIN ? INT32_MAX : (s < 0 ? -s : s);
      if (a > ob->peak[c]) ob->peak[c] = a;
    }
  }
  ob->audio_samples += b->n_samples;
}

static double peak_dbfs(int32_t p) {
  return p > 0 ? 20.0 * log10((double)p / 2147483648.0) : -999.0;
}

/* ------------------------------------------------------------------------- */
int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  static struct opts o; /* SDP の内容を含み大きいので静的に置く */
  defaults(&o);
  const int pa = parse_args(&o, argc, argv);
  if (pa > 0) return 0;
  if (pa < 0) {
    fprintf(stderr, "（--help で使い方を表示）\n");
    return EXIT_USAGE;
  }

  /* 1) SDP の解釈と検証。系統ごとに判定し、拒否しても他の系統は続ける（FR-VID-03、FR-PTP-07） */
  static struct mv_rx_source src[N_SRC];
  int n_conf = 0, n_rej = 0;
  for (int i = 1; i <= MV_VIDEO_CH_MAX; i++) {
    if (!o.sdp[i][0]) continue;
    load_source(o.sdp[i], MV_MEDIA_VIDEO, i, o.strict_sdp, o.kv, o.enabled[i], &src[i]);
    n_conf++;
    if (!src[i].accepted) n_rej++;
  }
  if (o.sdp[0][0]) {
    load_source(o.sdp[0], MV_MEDIA_AUDIO, 0, o.strict_sdp, o.kv, o.enabled[0], &src[0]);
    n_conf++;
    if (!src[0].accepted) n_rej++;
  }
  /* --switch-at の SDP も先に読む（切り替えの時間に、ファイルの読み込みと解釈を含めないため）。
   * 受理できない SDP もそのまま予定に入れる（拒否されて、それまでの受信が続くことを試すため） */
  static struct mv_rx_source sw[MAX_SCHED];
  for (int i = 0; i < o.n_sched; i++) {
    if (!o.sched[i].sdp[0]) continue;
    printf("（予定: 受信開始から %.3f 秒で切り替える素材）\n", o.sched[i].at);
    load_source(o.sched[i].sdp, o.sched[i].ch == MV_AUDIO_CH ? MV_MEDIA_AUDIO : MV_MEDIA_VIDEO,
                o.sched[i].ch, o.strict_sdp, false, true, &sw[i]);
  }
  if (!n_conf && o.check_sdp) {
    fprintf(stderr, "--check-sdp には SDP（--video1-sdp 等）が必要です\n");
    return EXIT_USAGE;
  }

  /* 2) 系統ごとの一覧と、受信する系統（MTL 不要） */
  printf("--- 系統の一覧（番号は固定。FR-VID-06） ---\n");
  for (int i = 1; i <= N_SRC; i++) {
    const int k = i % N_SRC; /* 1,2,3,4 の後に 0（音声） */
    const struct mv_rx_source* s = &src[k];
    if (!s->configured) {
      printf("  %s: 未設定\n", src_name(k));
      continue;
    }
    if (!s->accepted) {
      printf("  %s: SDP 拒否（%s）← %s\n", src_name(k), s->reason, s->sdp_path);
      continue;
    }
    char why[512], note[256];
    int mask = 0;
    if (mv_rx_plan_legs(&o.cfg, &s->st, &mask, why, sizeof(why), note, sizeof(note)) < 0) {
      printf("  %s: 受信する系統を決められない（%s）← %s\n", src_name(k), why, s->sdp_path);
      continue;
    }
    printf("  %s: %s、受信する系統 %s%s%s%s ← %s\n", src_name(k), s->enabled ? "有効" : "無効",
           mask == 3 ? "A＋B（ST2022-7）" : (mask == 1 ? "A のみ" : "B のみ"), note[0] ? "（" : "",
           note, note[0] ? "）" : "", s->sdp_path);
    if (o.kv) {
      char key[16];
      if (k == 0)
        snprintf(key, sizeof(key), "audio");
      else
        snprintf(key, sizeof(key), "video%.0d", k == 1 ? 0 : k); /* 系統1 は 1a と同じ "video" */
      printf("%s.legs_planned=%s\n", key, mask == 3 ? "ab" : (mask == 1 ? "a" : "b"));
    }
  }
  if (o.check_sdp) {
    printf("結果: %s（--check-sdp のため受信しません）\n",
           n_rej ? "拒否した SDP がある" : "SDP を受理");
    return n_rej ? EXIT_SDP : 0;
  }
  if (!n_conf)
    printf("注意: SDP が 1 つも指定されていません。全系統「未設定」のまま起動します\n");
  else if (n_rej == n_conf)
    printf("注意: 指定した SDP をすべて拒否しました。受信する系統はありません（状態の公開は続けます）\n");

  /* 3) Hyper-V 上の安全確認（付録F-4。物理サーバーでは常に実行可） */
  if (mv_netvsc_guard(stdout) < 0) return EXIT_MTL;
  if (o.preflight) {
    printf("結果: 事前確認のみ（--preflight）。MTL は初期化していません\n");
    return 0;
  }

  /* 4) 受信 */
  static struct observer ob;
  pthread_mutex_init(&ob.mu, NULL);
  if (o.field_log[0]) {
    ob.field_log = fopen(o.field_log, "w");
    if (!ob.field_log) {
      fprintf(stderr, "field-log を開けません: %s（%s）\n", o.field_log, strerror(errno));
      return EXIT_USAGE;
    }
    fprintf(ob.field_log,
            "channel,seq,rtp_timestamp,field,field_lines,height_full,linesize,data_size,complete,"
            "pkts_total,pkts_a,pkts_b,path_diff_ns,arrival_ms\n");
  }
  if (o.dump_dir[0]) {
    if (mkdir_p(o.dump_dir) < 0) {
      fprintf(stderr, "dump-dir を作れません: %s（%s）\n", o.dump_dir, strerror(errno));
      return EXIT_USAGE;
    }
    ob.dump_dir = o.dump_dir;
    for (int i = 1; i <= MV_VIDEO_CH_MAX; i++) ob.dump_left[i] = o.dump_fields;
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  struct mv_rx* rx = NULL;
  if (mv_rx_create(&o.cfg, &rx) < 0) {
    if (ob.field_log) fclose(ob.field_log);
    return EXIT_MTL;
  }
  mv_rx_set_field_cb(rx, on_field, &ob);
  mv_rx_set_audio_cb(rx, on_audio, &ob);
  /* 系統ごとにセッションを作る。失敗はその系統だけに留める */
  for (int i = 1; i <= N_SRC; i++) {
    const int k = i % N_SRC;
    if (src[k].configured) mv_rx_set_source(rx, k, &src[k], NULL, 0); /* 理由はログと状態 JSON に出る */
  }
  for (int i = 0; i < o.n_sched; i++) {
    if (o.sched[i].sdp[0])
      mv_rx_schedule_source(rx, o.sched[i].at, o.sched[i].ch, &sw[i]);
    else
      mv_rx_schedule(rx, o.sched[i].at, o.sched[i].ch, o.sched[i].enable);
  }
  const int ret = mv_rx_run(rx, &g_stop);
  const int result = mv_rx_result(rx);
  mv_rx_destroy(rx); /* summary と最後の状態 JSON もここで書かれる */

  if (ob.field_log) fclose(ob.field_log);
  if (o.dump_dir[0])
    printf("フィールドの保存: %d 枚（%" PRIu64 " バイト）→ %s\n", ob.dumped, ob.dump_bytes,
           o.dump_dir);
  if (src[0].configured && src[0].accepted)
    printf("音声のピーク（先頭 2ch、受信全体）: ch1 %.2f dBFS／ch2 %.2f dBFS\n",
           peak_dbfs(ob.peak[0]), peak_dbfs(ob.peak[1]));
  if (o.cfg.summary[0]) {
    FILE* f = fopen(o.cfg.summary, "a");
    if (f) {
      fprintf(f, "observer.dumped_fields=%d\n", ob.dumped);
      if (src[0].configured && src[0].accepted)
        fprintf(f, "audio.peak_dbfs_ch1=%.2f\naudio.peak_dbfs_ch2=%.2f\n", peak_dbfs(ob.peak[0]),
                peak_dbfs(ob.peak[1]));
      fclose(f);
    }
  }
  if (ret < 0) return EXIT_USAGE;
  printf("結果: %s\n", result == 0   ? "設定した系統はすべて受信を開始できた"
                       : result == 2 ? "拒否した SDP がある（他の系統は受信した）"
                                     : "受信を開始できなかった系統がある（他の系統は受信した）");
  return result;
}
