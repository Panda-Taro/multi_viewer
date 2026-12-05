/*
 * mv_rx.c ― ST2110-20/-30 受信の中核（MultiViewer 受信部、ステップ1a）
 *
 * 構成:
 *   - 映像スレッド: st20p_rx_get_frame（ブロック待ち）→ 集計 → フィールドのコールバック → put
 *   - 音声スレッド: st30p_rx_get_frame（ブロック待ち）→ 先頭 1/2ch の取り出し → コールバック → put
 *   - 監視（mv_rx_run を呼んだスレッド）: 100ms ごとに MTL のセッション統計を読み、
 *     系統ごとの受信状態（FR-GUI-11）を判定する。一定間隔で統計を出力する（FR-GUI-15 の素地）
 *
 * MTL から取れないものは推定せず「取得不可」と出す（FR-CHK-25 と同じ方針）。
 */
#define _GNU_SOURCE
#include "mv_rx.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mtl_api.h>
#include <st30_pipeline_api.h>
#include <st_pipeline_api.h>

#define MV_POLL_MS 100
#define MV_BLOCK_TIMEOUT_NS (200ull * 1000ull * 1000ull)
#define MV_FALLBACK_WAIT_NS (1500ull * 1000ull * 1000ull)
#define NS_PER_MS 1000000ull
#define NS_PER_S 1000000000ull

/* ------------------------------------------------------------------------- */
/* 内部の型                                                                    */
/* ------------------------------------------------------------------------- */
struct leg_sig {
  uint64_t last_pkts, last_err; /* 前回読んだ MTL の累計 */
  uint64_t t_last_good;         /* 受理されたパケットが増えた時刻 */
  uint64_t t_last_arrival;      /* 受理・不受理を問わずパケットが増えた時刻 */
  enum mv_sig state;
};

struct stream_sig {
  enum mv_sig state;
  uint64_t t_start;
  uint64_t t_state;
  uint64_t nosig_events;  /* 受信中 → 信号なし の回数 */
  int64_t nosig_delay_ms; /* 最後の「受信中 → 信号なし」で、最後の到着から判定までの時間 */
  uint64_t mismatch_since;
  struct leg_sig leg[MV_LEG_MAX]; /* セッションのポート順（0=P、1=R） */
};

struct vstats {
  uint64_t fields, first, second, incomplete;
  uint64_t parity_err, grid_err, skipped, jumps, size_err;
  uint32_t lines_min, lines_max, hfull_min, hfull_max;
  size_t linesize, data_size;
  bool have_last, last_second;
  uint32_t last_rtp;
  uint64_t t_first, t_last;
  /* 経路差（全体） */
  uint64_t pd_n, pd_a_first, pd_b_first;
  int64_t pd_min, pd_max;
  double pd_sum;
  /* 経路差（出力の区間ごと。出力のたびに消す） */
  uint64_t ipd_n, ipd_a_first, ipd_b_first;
  int64_t ipd_min, ipd_max;
  double ipd_sum;
};

struct astats {
  uint64_t frames, samples, incomplete, rtp_gaps;
  bool have_last;
  uint32_t last_rtp, last_n, first_n;
  uint64_t t_first, t_last;
};

struct vctx {
  bool on;
  struct mv_stream st;
  int mask, n_sp, sp_leg[MV_LEG_MAX];
  st20p_rx_handle h;
  pthread_t thr;
  bool thr_on;
  int stop;
  bool tp;
  double rtp_per_field;
  double field_ms;
  pthread_mutex_t mu;
  struct vstats s;
  struct stream_sig sig;
  struct st20_rx_user_stats mtl;
  bool have_mtl;
  uint64_t dump_prev_fields, dump_prev_t;
};

struct actx {
  bool on;
  struct mv_stream st;
  int mask, n_sp, sp_leg[MV_LEG_MAX];
  st30p_rx_handle h;
  pthread_t thr;
  bool thr_on;
  int stop;
  uint32_t ptime_us, pkt_size, ppf, fb_size;
  uint32_t cand[8];
  int n_cand, cand_idx, fallbacks;
  bool fallback_exhausted, fallback_reported;
  uint64_t len_mismatch_prev; /* 作り直す前のセッションまでの累計 */
  int32_t* buf;
  size_t buf_cap;
  pthread_mutex_t mu;
  struct astats s;
  struct stream_sig sig;
  struct st30_rx_user_stats mtl;
  bool have_mtl;
  uint64_t dump_prev_frames, dump_prev_t;
};

struct mv_rx {
  struct mv_rx_config cfg;
  mtl_handle mt;
  struct vctx v;
  struct actx a;
  mv_field_cb fcb;
  void* fcb_user;
  mv_audio_cb acb;
  void* acb_user;
  FILE* json;
  uint64_t t0;
  bool started;
  char lcores[128];
};

/* ------------------------------------------------------------------------- */
/* 小道具                                                                      */
/* ------------------------------------------------------------------------- */
static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static void sleep_ms(unsigned ms) {
  struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
  while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {
  }
}

const char* mv_sig_name(enum mv_sig s) {
  switch (s) {
    case MV_SIG_DISABLED:
      return "無効";
    case MV_SIG_WAITING:
      return "判定待ち";
    case MV_SIG_RECEIVING:
      return "受信中";
    case MV_SIG_NO_SIGNAL:
      return "信号なし";
    case MV_SIG_MISMATCH:
      return "受信異常（形式不一致）";
  }
  return "?";
}

const char* mv_sig_key(enum mv_sig s) {
  switch (s) {
    case MV_SIG_DISABLED:
      return "disabled";
    case MV_SIG_WAITING:
      return "waiting";
    case MV_SIG_RECEIVING:
      return "receiving";
    case MV_SIG_NO_SIGNAL:
      return "no_signal";
    case MV_SIG_MISMATCH:
      return "mismatch";
  }
  return "?";
}

static double rel_s(const struct mv_rx* rx, uint64_t t) {
  return rx->t0 && t >= rx->t0 ? (double)(t - rx->t0) / 1e9 : 0.0;
}

/* JSON の文字列として書く（UTF-8 はそのまま。制御文字と " \ だけエスケープ） */
static void json_str(FILE* f, const char* s) {
  fputc('"', f);
  for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
    if (*p == '"' || *p == '\\')
      fprintf(f, "\\%c", *p);
    else if (*p < 0x20)
      fprintf(f, "\\u%04x", *p);
    else
      fputc(*p, f);
  }
  fputc('"', f);
}

/* 出来事（状態の変化等）を画面と JSON に記録する */
static void ev(struct mv_rx* rx, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void ev(struct mv_rx* rx, const char* fmt, ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  const double t = rel_s(rx, now_ns());
  printf("[%9.3f] %s\n", t, msg);
  fflush(stdout);
  if (rx->json) {
    fprintf(rx->json, "{\"t\":%.3f,\"type\":\"event\",\"message\":", t);
    json_str(rx->json, msg);
    fprintf(rx->json, "}\n");
    fflush(rx->json);
  }
}

static enum st_fps rate_to_fps(enum mv_rate r) {
  switch (r) {
    case MV_RATE_59_94:
      return ST_FPS_P59_94;
    case MV_RATE_50:
      return ST_FPS_P50;
    case MV_RATE_29_97:
      return ST_FPS_P29_97;
    case MV_RATE_25:
      return ST_FPS_P25;
    case MV_RATE_119_88:
      return ST_FPS_P119_88;
    case MV_RATE_120:
      return ST_FPS_P120;
    case MV_RATE_100:
      return ST_FPS_P100;
    case MV_RATE_60:
      return ST_FPS_P60;
    case MV_RATE_30:
      return ST_FPS_P30;
    case MV_RATE_24:
      return ST_FPS_P24;
    case MV_RATE_23_98:
      return ST_FPS_P23_98;
    default:
      return ST_FPS_MAX;
  }
}

static enum st20_fmt depth_to_fmt(uint32_t depth) {
  switch (depth) {
    case 8:
      return ST20_FMT_YUV_422_8BIT;
    case 12:
      return ST20_FMT_YUV_422_12BIT;
    default:
      return ST20_FMT_YUV_422_10BIT;
  }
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

/* マスク（bit0=A、bit1=B）から、セッションのポート順（P、R）に系統を並べる */
static int mask_to_sp(int mask, int sp_leg[MV_LEG_MAX]) {
  int n = 0;
  if (mask & 1) sp_leg[n++] = MV_LEG_A;
  if (mask & 2) sp_leg[n++] = MV_LEG_B;
  return n;
}

int mv_rx_plan_legs(const struct mv_rx_config* cfg, const struct mv_stream* st, int* mask_out,
                    char* why, size_t whylen, char* note, size_t notelen) {
  const int avail = st->n_legs == 2 ? 3 : 1;
  int want = cfg->legs_mask;
  if (note && notelen) note[0] = '\0';
  if (!want) {
    want = 1;
    if (st->n_legs == 2 && cfg->port[MV_LEG_B][0])
      want |= 2;
    else if (st->n_legs == 2 && note)
      snprintf(note, notelen, "B系の MTL ポートが未指定のため、A系だけを受信する（冗長なし）");
  }
  if (want & ~avail) {
    snprintf(why, whylen, "SDP に B系が無い（a=group:DUP が無い）ため、B系は受信できない");
    return -1;
  }
  for (int l = 0; l < MV_LEG_MAX; l++) {
    if ((want & (1 << l)) && !cfg->port[l][0]) {
      snprintf(why, whylen, "%s系の MTL ポート（--port-%s）が指定されていない", mv_leg_name((enum mv_leg)l),
               l == 0 ? "a" : "b");
      return -1;
    }
  }
  if (want == 3 && !strcmp(cfg->port[MV_LEG_A], cfg->port[MV_LEG_B])) {
    snprintf(why, whylen,
             "A系と B系に同じ MTL ポート名（%s）は指定できない（MTL はセッションの 2 ポートを名前で"
             "対応付けるため、同名だと作成に失敗する。lib/src/mt_util.c mt_build_port_map）",
             cfg->port[MV_LEG_A]);
    return -1;
  }
  *mask_out = want;
  return 0;
}

/* st_rx_port を SDP の系統から埋める */
static void fill_rx_port(struct st_rx_port* p, const struct mv_rx_config* cfg,
                         const struct mv_stream* st, int n_sp, const int* sp_leg) {
  p->num_port = (uint8_t)n_sp;
  bool same_pt = true;
  for (int i = 0; i < n_sp; i++) {
    const struct mv_stream_leg* L = &st->leg[sp_leg[i]];
    snprintf(p->port[i], MTL_PORT_MAX_LEN, "%s", cfg->port[sp_leg[i]]);
    if (L->multicast) {
      memcpy(p->ip_addr[i], L->dst_ip, MTL_IP_ADDR_LEN);
      /* SSM: 系統ごとに、その系統の source IP で Join する（付録F-1: A系と B系で異なる） */
      if (L->has_src) memcpy(p->mcast_sip_addr[i], L->src_ip, MTL_IP_ADDR_LEN);
    } else {
      /* ユニキャストでは、MTL の ip_addr は送信元の IP（st_rx_port の説明）。
       * source-filter が無ければ c= のアドレスを使う */
      memcpy(p->ip_addr[i], L->has_src ? L->src_ip : L->dst_ip, MTL_IP_ADDR_LEN);
    }
    p->udp_port[i] = L->udp_port;
    if (i > 0 && L->pt != st->leg[sp_leg[0]].pt) same_pt = false;
  }
  p->payload_type = same_pt ? (uint8_t)st->leg[sp_leg[0]].pt : 0; /* 0 で PT の検査をしない */
}

/* ------------------------------------------------------------------------- */
/* 映像                                                                        */
/* ------------------------------------------------------------------------- */
static int video_open(struct mv_rx* rx) {
  struct vctx* v = &rx->v;
  const struct mv_video_format* f = &v->st.video;
  struct st20p_rx_ops o;
  memset(&o, 0, sizeof(o));
  o.name = "mv-video";
  o.priv = rx;
  fill_rx_port(&o.port, &rx->cfg, &v->st, v->n_sp, v->sp_leg);
  o.width = f->width;
  o.height = f->height; /* 全体の高さ（1080）を渡す。フィールドの高さは MTL が interlaced から決める（付録F-5） */
  o.fps = rate_to_fps(f->out_rate);
  o.interlaced = f->interlace;
  o.transport_fmt = depth_to_fmt(f->depth);
  o.output_fmt = st_frame_fmt_from_transport(o.transport_fmt); /* 変換しない（伝送形式のまま） */
  o.device = ST_PLUGIN_DEVICE_AUTO;
  o.framebuff_cnt = (uint16_t)rx->cfg.video_framebuffers;
  /* 欠けたフィールドも状態つきで受け取る（取りこぼしを数えるため。表示の扱いは合成部が決める） */
  o.flags = ST20P_RX_FLAG_BLOCK_GET | ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  if (v->tp) o.flags |= ST20P_RX_FLAG_TIMING_PARSER_META;
  if (o.fps == ST_FPS_MAX) {
    fprintf(stderr, "映像のレートを MTL の fps に対応付けられません\n");
    return -1;
  }
  v->h = st20p_rx_create(rx->mt, &o);
  if (!v->h) {
    fprintf(stderr, "st20p_rx_create に失敗しました（MTL のログを参照）\n");
    return -1;
  }
  st20p_rx_set_block_timeout(v->h, MV_BLOCK_TIMEOUT_NS);
  printf("映像セッション: %ux%u%s fps=%d transport=%s 受信バッファ %zu バイト／フィールド、"
         "タイミングパーサ %s\n",
         f->width, f->height, f->interlace ? "（interlace、フィールド単位）" : "", (int)o.fps,
         st20_fmt_name(o.transport_fmt), st20p_rx_frame_size(v->h), v->tp ? "有効" : "無効");
  return 0;
}

static void video_account(struct vctx* v, const struct mv_field* fd) {
  pthread_mutex_lock(&v->mu);
  struct vstats* s = &v->s;
  if (!s->fields) {
    s->t_first = fd->arrival_mono_ns;
    s->lines_min = s->lines_max = fd->field_lines;
    s->hfull_min = s->hfull_max = fd->height_full;
  }
  s->fields++;
  s->t_last = fd->arrival_mono_ns;
  if (fd->second_field)
    s->second++;
  else
    s->first++;
  if (!fd->complete) s->incomplete++;
  if (fd->field_lines < s->lines_min) s->lines_min = fd->field_lines;
  if (fd->field_lines > s->lines_max) s->lines_max = fd->field_lines;
  if (fd->height_full < s->hfull_min) s->hfull_min = fd->height_full;
  if (fd->height_full > s->hfull_max) s->hfull_max = fd->height_full;
  s->linesize = fd->linesize;
  s->data_size = fd->data_size;
  if (fd->linesize && fd->data_size != fd->linesize * (size_t)fd->field_lines) s->size_err++;

  if (s->have_last) {
    const uint32_t d = fd->rtp_timestamp - s->last_rtp; /* 32bit の折り返しはこれで吸収 */
    if (d >= 0x80000000u) {
      s->grid_err++; /* 逆行 */
    } else {
      const double k = (double)d / v->rtp_per_field;
      const int64_t kr = (int64_t)(k + 0.5);
      const double resid = (double)d - (double)kr * v->rtp_per_field;
      if (kr > 1200) {
        s->jumps++; /* 20 秒相当以上の飛び（送信の再開等）。並びの検査はしない */
      } else if (kr < 1 || resid > 1.0 || resid < -1.0) {
        s->grid_err++; /* 1 フィールド（フレーム）周期の整数倍から外れる */
      } else {
        if (kr > 1) s->skipped += (uint64_t)(kr - 1);
        if (fd->interlaced) {
          /* 飛んだフィールド数が偶数なら第1／第2は入れ替わらない */
          const bool expect = (kr % 2) ? !s->last_second : s->last_second;
          if (fd->second_field != expect) s->parity_err++;
        }
      }
    }
  }
  s->have_last = true;
  s->last_rtp = fd->rtp_timestamp;
  s->last_second = fd->second_field;

  if (fd->has_path_diff) {
    const int64_t d = fd->path_diff_ns;
    if (!s->pd_n || d < s->pd_min) s->pd_min = d;
    if (!s->pd_n || d > s->pd_max) s->pd_max = d;
    s->pd_n++;
    s->pd_sum += (double)d;
    if (!s->ipd_n || d < s->ipd_min) s->ipd_min = d;
    if (!s->ipd_n || d > s->ipd_max) s->ipd_max = d;
    s->ipd_n++;
    s->ipd_sum += (double)d;
    if (d > 0) {
      s->pd_a_first++;
      s->ipd_a_first++;
    } else if (d < 0) {
      s->pd_b_first++;
      s->ipd_b_first++;
    }
  }
  pthread_mutex_unlock(&v->mu);
}

static void* video_thread(void* arg) {
  struct mv_rx* rx = arg;
  struct vctx* v = &rx->v;
  uint64_t seq = 0;
  while (!__atomic_load_n(&v->stop, __ATOMIC_ACQUIRE)) {
    struct st_frame* f = st20p_rx_get_frame(v->h);
    if (!f) continue; /* ブロック待ちのタイムアウト */
    struct mv_field fd;
    memset(&fd, 0, sizeof(fd));
    fd.seq = seq++;
    fd.arrival_mono_ns = now_ns();
    fd.data = f->addr[0];
    fd.data_size = f->data_size;
    fd.linesize = f->linesize[0];
    fd.width = f->width;
    fd.height_full = f->height;
    fd.field_lines = st_frame_data_height(f); /* height（1080）ではなくこちらを使う（付録B） */
    fd.interlaced = f->interlaced;
    fd.second_field = f->second_field;
    fd.rtp_timestamp = f->rtp_timestamp;
    fd.receive_tai_ns = f->receive_timestamp;
    fd.complete = st_is_frame_complete(f->status);
    fd.pkts_total = f->pkts_total;
    for (int i = 0; i < v->n_sp; i++) fd.pkts_leg[v->sp_leg[i]] = f->pkts_recv[i];
    /* 経路差: タイミングパーサが系統ごとに出す latency（最初のパケットの到着と RTP 時刻の差）の差。
     * 同じフィールドについて両系に有効な計測があるときだけ使う */
    if (v->tp && v->n_sp == 2 && f->tp[0] && f->tp[1] && f->tp[0]->pkts_cnt &&
        f->tp[1]->pkts_cnt) {
      fd.has_path_diff = true;
      fd.path_diff_ns = (int64_t)f->tp[1]->latency - (int64_t)f->tp[0]->latency;
    }
    video_account(v, &fd);
    if (rx->fcb) rx->fcb(&fd, rx->fcb_user);
    st20p_rx_put_frame(v->h, f);
  }
  return NULL;
}

/* ------------------------------------------------------------------------- */
/* 音声                                                                        */
/* ------------------------------------------------------------------------- */
static int audio_open(struct mv_rx* rx) {
  struct actx* a = &rx->a;
  const struct mv_audio_format* f = &a->st.audio;
  struct st30p_rx_ops o;
  memset(&o, 0, sizeof(o));
  o.name = "mv-audio";
  o.priv = rx;
  fill_rx_port(&o.port, &rx->cfg, &a->st, a->n_sp, a->sp_leg);
  o.fmt = f->bits == 24 ? ST30_FMT_PCM24 : ST30_FMT_PCM16;
  o.channel = (uint16_t)f->channels; /* ストリームの全 ch 数（実機は 8）。使うのは先頭 1/2ch */
  o.sampling = f->clock == 96000 ? ST30_SAMPLING_96K : ST30_SAMPLING_48K;
  o.ptime = us_to_ptime(a->ptime_us);
  const int pkt = st30_get_packet_size(o.fmt, o.ptime, o.sampling, o.channel);
  if (pkt <= 0) {
    fprintf(stderr, "st30_get_packet_size に失敗しました（%d）\n", pkt);
    return -1;
  }
  a->pkt_size = (uint32_t)pkt;
  a->ppf = ((uint32_t)rx->cfg.audio_frame_ms * 1000u + a->ptime_us / 2) / a->ptime_us;
  if (a->ppf < 1) a->ppf = 1;
  a->fb_size = a->pkt_size * a->ppf;
  o.framebuff_cnt = 8;
  o.framebuff_size = a->fb_size;
  /* 欠けたフレームも受け取る（欠けたパケットは MTL が無音で埋める。AC-AUD-02 の「無音」） */
  o.flags = ST30P_RX_FLAG_BLOCK_GET | ST30P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  a->h = st30p_rx_create(rx->mt, &o);
  if (!a->h) {
    fprintf(stderr, "st30p_rx_create に失敗しました（MTL のログを参照）\n");
    return -1;
  }
  st30p_rx_set_block_timeout(a->h, MV_BLOCK_TIMEOUT_NS);
  printf("音声セッション: L%u/%u/%u ptime=%u µs、1 パケット %u バイト、1 フレーム %u パケット"
         "（%.3f ms、%u バイト）\n",
         f->bits, f->clock, f->channels, a->ptime_us, a->pkt_size, a->ppf,
         (double)a->ppf * a->ptime_us / 1000.0, a->fb_size);
  return 0;
}

static void audio_account(struct actx* a, const struct mv_audio_block* b) {
  pthread_mutex_lock(&a->mu);
  struct astats* s = &a->s;
  if (!s->frames) {
    s->t_first = b->arrival_mono_ns;
    s->first_n = b->n_samples;
  }
  s->frames++;
  s->samples += b->n_samples;
  s->t_last = b->arrival_mono_ns;
  if (!b->complete) s->incomplete++;
  if (s->have_last && (uint32_t)(b->rtp_timestamp - s->last_rtp) != s->last_n) s->rtp_gaps++;
  s->have_last = true;
  s->last_rtp = b->rtp_timestamp;
  s->last_n = b->n_samples;
  pthread_mutex_unlock(&a->mu);
}

static void* audio_thread(void* arg) {
  struct mv_rx* rx = arg;
  struct actx* a = &rx->a;
  const uint32_t ch = a->st.audio.channels;
  const uint32_t bps = a->st.audio.bits / 8;
  const uint32_t use = a->st.audio.use_channels;
  static uint64_t seq; /* 作り直しをまたいで通し番号を続ける（音声スレッドは常に 1 本） */
  while (!__atomic_load_n(&a->stop, __ATOMIC_ACQUIRE)) {
    struct st30_frame* f = st30p_rx_get_frame(a->h);
    if (!f) continue;
    size_t n = (ch && bps) ? f->data_size / ((size_t)ch * bps) : 0;
    if (n * use > a->buf_cap) {
      int32_t* nb = realloc(a->buf, n * use * sizeof(int32_t));
      if (nb) {
        a->buf = nb;
        a->buf_cap = n * use;
      } else {
        n = 0;
      }
    }
    const uint8_t* src = (const uint8_t*)f->addr;
    for (size_t i = 0; i < n; i++) {
      const uint8_t* p = src + i * ch * bps;
      for (uint32_t c = 0; c < use; c++) {
        const uint8_t* q = p + c * bps;
        uint32_t u = ((uint32_t)q[0] << 24) | ((uint32_t)q[1] << 16);
        if (bps == 3) u |= (uint32_t)q[2] << 8;
        a->buf[i * use + c] = (int32_t)u;
      }
    }
    struct mv_audio_block b;
    memset(&b, 0, sizeof(b));
    b.seq = seq++;
    b.samples = a->buf;
    b.n_samples = (uint32_t)n;
    b.channels = use;
    b.sample_rate = a->st.audio.clock;
    b.rtp_timestamp = f->rtp_timestamp;
    b.complete = st_is_frame_complete(f->status);
    b.arrival_mono_ns = now_ns();
    audio_account(a, &b);
    if (rx->acb) rx->acb(&b, rx->acb_user);
    st30p_rx_put_frame(a->h, f);
  }
  return NULL;
}

/* ------------------------------------------------------------------------- */
/* スレッドの開始と停止                                                         */
/* ------------------------------------------------------------------------- */
static int video_start(struct mv_rx* rx) {
  struct vctx* v = &rx->v;
  __atomic_store_n(&v->stop, 0, __ATOMIC_RELEASE);
  if (pthread_create(&v->thr, NULL, video_thread, rx) != 0) return -1;
  v->thr_on = true;
  return 0;
}

static void video_stop(struct mv_rx* rx) {
  struct vctx* v = &rx->v;
  if (!v->thr_on) return;
  __atomic_store_n(&v->stop, 1, __ATOMIC_RELEASE);
  if (v->h) st20p_rx_wake_block(v->h);
  pthread_join(v->thr, NULL);
  v->thr_on = false;
}

static int audio_start(struct mv_rx* rx) {
  struct actx* a = &rx->a;
  __atomic_store_n(&a->stop, 0, __ATOMIC_RELEASE);
  if (pthread_create(&a->thr, NULL, audio_thread, rx) != 0) return -1;
  a->thr_on = true;
  return 0;
}

static void audio_stop(struct mv_rx* rx) {
  struct actx* a = &rx->a;
  if (!a->thr_on) return;
  __atomic_store_n(&a->stop, 1, __ATOMIC_RELEASE);
  if (a->h) st30p_rx_wake_block(a->h);
  pthread_join(a->thr, NULL);
  a->thr_on = false;
}

/* ------------------------------------------------------------------------- */
/* 受信状態の判定（FR-GUI-11）                                                  */
/* ------------------------------------------------------------------------- */
static void sig_reset(struct stream_sig* ss, int n_sp, uint64_t now) {
  memset(ss, 0, sizeof(*ss));
  ss->state = MV_SIG_WAITING;
  ss->t_start = now;
  ss->t_state = now;
  ss->nosig_delay_ms = -1;
  for (int i = 0; i < n_sp; i++) ss->leg[i].state = MV_SIG_WAITING;
}

static void sig_leg_update(struct mv_rx* rx, const char* kind, struct stream_sig* ss, int i,
                           int leg, uint64_t pkts, uint64_t err, uint64_t now) {
  struct leg_sig* g = &ss->leg[i];
  bool good = pkts > g->last_pkts;
  bool bad = err > g->last_err;
  if (pkts < g->last_pkts || err < g->last_err) { /* セッションの作り直しで統計が 0 に戻った */
    good = pkts > 0;
    bad = err > 0;
  }
  g->last_pkts = pkts;
  g->last_err = err;
  if (good) g->t_last_good = now;
  if (good || bad) g->t_last_arrival = now;
  const uint64_t lim = (uint64_t)rx->cfg.no_signal_ms * NS_PER_MS;
  enum mv_sig ns = g->state;
  if (good) {
    ns = MV_SIG_RECEIVING;
  } else if (bad) {
    const uint64_t ref = g->t_last_good ? g->t_last_good : ss->t_start;
    if (now - ref >= lim) ns = MV_SIG_MISMATCH;
  } else {
    const uint64_t ref = g->t_last_arrival ? g->t_last_arrival : ss->t_start;
    if (now - ref >= lim) ns = MV_SIG_NO_SIGNAL;
  }
  if (ns != g->state) {
    ev(rx, "%s %s系: %s → %s", kind, mv_leg_name((enum mv_leg)leg), mv_sig_name(g->state),
       mv_sig_name(ns));
    g->state = ns;
  }
}

static void sig_stream_update(struct mv_rx* rx, const char* kind, struct stream_sig* ss, int n_sp,
                              uint64_t now) {
  bool any_recv = false, any_mis = false, all_wait = true;
  uint64_t last_arr = 0;
  for (int i = 0; i < n_sp; i++) {
    const enum mv_sig s = ss->leg[i].state;
    if (s == MV_SIG_RECEIVING) any_recv = true;
    if (s == MV_SIG_MISMATCH) any_mis = true;
    if (s != MV_SIG_WAITING) all_wait = false;
    if (ss->leg[i].t_last_arrival > last_arr) last_arr = ss->leg[i].t_last_arrival;
  }
  const enum mv_sig ns = any_recv ? MV_SIG_RECEIVING
                         : any_mis ? MV_SIG_MISMATCH
                         : all_wait ? MV_SIG_WAITING
                                    : MV_SIG_NO_SIGNAL;
  if (ns == ss->state) return;
  if (ss->state == MV_SIG_RECEIVING && ns == MV_SIG_NO_SIGNAL) {
    ss->nosig_events++;
    ss->nosig_delay_ms = last_arr ? (int64_t)((now - last_arr) / NS_PER_MS) : -1;
    ev(rx, "%s: %s → %s（最後にパケットを確認してから %" PRId64 " ms。判定時間 %d ms）", kind,
       mv_sig_name(ss->state), mv_sig_name(ns), ss->nosig_delay_ms, rx->cfg.no_signal_ms);
  } else {
    ev(rx, "%s: %s → %s", kind, mv_sig_name(ss->state), mv_sig_name(ns));
  }
  if (ns == MV_SIG_MISMATCH) ss->mismatch_since = now;
  ss->state = ns;
  ss->t_state = now;
}

static void poll_streams(struct mv_rx* rx, uint64_t now) {
  struct vctx* v = &rx->v;
  struct actx* a = &rx->a;
  if (v->on && v->h) {
    struct st20_rx_user_stats s;
    memset(&s, 0, sizeof(s));
    if (st20p_rx_get_session_stats(v->h, &s) >= 0) {
      v->mtl = s;
      v->have_mtl = true;
      for (int i = 0; i < v->n_sp; i++)
        sig_leg_update(rx, "映像", &v->sig, i, v->sp_leg[i], s.common.port[i].packets,
                       s.common.port[i].err_packets, now);
      sig_stream_update(rx, "映像", &v->sig, v->n_sp, now);
    }
  }
  if (a->on && a->h) {
    struct st30_rx_user_stats s;
    memset(&s, 0, sizeof(s));
    if (st30p_rx_get_session_stats(a->h, &s) >= 0) {
      a->mtl = s;
      a->have_mtl = true;
      for (int i = 0; i < a->n_sp; i++)
        sig_leg_update(rx, "音声", &a->sig, i, a->sp_leg[i], s.common.port[i].packets,
                       s.common.port[i].err_packets, now);
      sig_stream_update(rx, "音声", &a->sig, a->n_sp, now);
      if (a->fallbacks && !a->fallback_reported && a->sig.state == MV_SIG_RECEIVING) {
        a->fallback_reported = true;
        ev(rx,
           "音声: ptime=%u µs で受信できた。SDP の記載（%s）と実ストリームのパケット化間隔が"
           "食い違う（実ストリームを優先する。IF-AUD-04）",
           a->ptime_us, a->st.audio.ptime_given ? a->st.audio.ptime_raw : "ptime なし＝1ms");
      }
    }
  }
}

/* SDP の ptime と実ストリームが食い違うときの作り直し（IF-AUD-04）。
 * st30p は 1 パケットの長さが合わないパケットをすべて捨てる（stat_pkts_len_mismatch_dropped）。
 * MTL は届いたパケットの長さを教えないため、候補の ptime を順に試す */
static void audio_fallback_check(struct mv_rx* rx, uint64_t now) {
  struct actx* a = &rx->a;
  if (!a->on || !a->h || !rx->cfg.audio_ptime_fallback) return;
  if (a->sig.state != MV_SIG_MISMATCH || now - a->sig.mismatch_since < MV_FALLBACK_WAIT_NS) return;
  if (a->cand_idx + 1 >= a->n_cand) {
    if (!a->fallback_exhausted) {
      a->fallback_exhausted = true;
      ev(rx,
         "音声: どの ptime でもパケット長が合わない。SDP のチャンネル数・ビット深度が実ストリームと"
         "異なる可能性がある（受信できない）");
    }
    return;
  }
  const uint32_t from = a->ptime_us;
  const uint32_t to = a->cand[++a->cand_idx];
  ev(rx,
     "音声: 1 パケットの長さが ptime=%u µs と合わないパケットだけが届いている（不一致 %" PRIu64
     " 個）。ptime=%u µs で受信し直す（IF-AUD-04）",
     from, a->mtl.stat_pkts_len_mismatch_dropped, to);
  audio_stop(rx);
  a->len_mismatch_prev += a->mtl.stat_pkts_len_mismatch_dropped;
  st30p_rx_free(a->h);
  a->h = NULL;
  memset(&a->mtl, 0, sizeof(a->mtl));
  a->have_mtl = false;
  for (int i = 0; i < a->n_sp; i++) {
    a->sig.leg[i].last_pkts = 0;
    a->sig.leg[i].last_err = 0;
  }
  a->sig.mismatch_since = now;
  a->ptime_us = to;
  a->fallbacks++;
  if (audio_open(rx) < 0 || audio_start(rx) < 0) {
    ev(rx, "音声: セッションの作り直しに失敗した。音声の受信を止める");
    a->on = false;
    a->sig.state = MV_SIG_DISABLED;
  }
}

/* ------------------------------------------------------------------------- */
/* 統計の出力（FR-GUI-15 の素地）                                               */
/* ------------------------------------------------------------------------- */
static const char* leg_key(int leg) { return leg == MV_LEG_A ? "a" : "b"; }

static void dump_video(struct mv_rx* rx, uint64_t now) {
  struct vctx* v = &rx->v;
  pthread_mutex_lock(&v->mu);
  struct vstats s = v->s;
  v->s.ipd_n = v->s.ipd_a_first = v->s.ipd_b_first = 0;
  v->s.ipd_sum = 0;
  v->s.ipd_min = v->s.ipd_max = 0;
  pthread_mutex_unlock(&v->mu);
  const struct st20_rx_user_stats* m = &v->mtl;
  const double t = rel_s(rx, now);
  const double dt = v->dump_prev_t ? (double)(now - v->dump_prev_t) / 1e9 : 0;
  const double rate = dt > 0 ? (double)(s.fields - v->dump_prev_fields) / dt : 0;
  v->dump_prev_t = now;
  v->dump_prev_fields = s.fields;

  /* 経路差（FR-GUI-15①②） */
  char pd[320];
  bool pd_ok = false, pd_within = false;
  double pd_avg = 0, pd_min = 0, pd_max = 0;
  const char* pd_reason = NULL;
  if (v->n_sp < 2)
    pd_reason = "1 系統のみ受信";
  else if (!v->tp)
    pd_reason = "タイミングパーサ無効";
  else if (!s.ipd_n)
    pd_reason = "この区間に両系の有効な計測値が無い";
  if (pd_reason) {
    snprintf(pd, sizeof(pd), "経路差 取得不可（%s）", pd_reason);
  } else {
    pd_ok = true;
    pd_avg = s.ipd_sum / (double)s.ipd_n / 1e6;
    pd_min = (double)s.ipd_min / 1e6;
    pd_max = (double)s.ipd_max / 1e6;
    const double worst = (-pd_min > pd_max) ? -pd_min : pd_max;
    pd_within = worst < v->field_ms;
    snprintf(pd, sizeof(pd),
             "経路差 B−A 平均 %+.3f ms（最小 %+.3f／最大 %+.3f、%" PRIu64
             " 件）→ %s（暫定基準 ±%.2f ms＝1 フィールド時間）／A先着 %.0f%%",
             pd_avg, pd_min, pd_max, s.ipd_n,
             pd_within ? "許容範囲内" : "許容範囲外：冗長が機能しない可能性", v->field_ms,
             100.0 * (double)s.ipd_a_first / (double)s.ipd_n);
  }

  char legs[160] = "";
  size_t off = 0;
  for (int i = 0; i < v->n_sp && off < sizeof(legs); i++)
    off += (size_t)snprintf(legs + off, sizeof(legs) - off, "%s%s:%s", i ? " " : "",
                            mv_leg_name((enum mv_leg)v->sp_leg[i]), mv_sig_name(v->sig.leg[i].state));
  char loss[160] = "";
  off = 0;
  for (int i = 0; i < v->n_sp && off < sizeof(loss); i++)
    off += (size_t)snprintf(loss + off, sizeof(loss) - off, "%s=%" PRIu64 " ",
                            mv_leg_name((enum mv_leg)v->sp_leg[i]), m->common.port[i].lost_packets);
  printf("[%9.3f] 映像 %s（%s） フィールド %" PRIu64 "（%.2f/s、第1 %" PRIu64 "／第2 %" PRIu64
         "、欠け %" PRIu64 "）\n"
         "            損失 %s補完後=%" PRIu64 "（重複除去 %" PRIu64 "）／%s\n",
         t, mv_sig_name(v->sig.state), legs, s.fields, rate, s.first, s.second, s.incomplete, loss,
         m->common.stat_pkts_unrecovered, m->common.stat_pkts_redundant, pd);

  if (rx->json) {
    FILE* j = rx->json;
    fprintf(j, "{\"t\":%.3f,\"type\":\"video\",\"state\":\"%s\",\"legs\":{", t,
            mv_sig_key(v->sig.state));
    for (int i = 0; i < v->n_sp; i++) {
      fprintf(j,
              "%s\"%s\":{\"state\":\"%s\",\"packets\":%" PRIu64 ",\"err_packets\":%" PRIu64
              ",\"lost_packets\":%" PRIu64 ",\"reordered_packets\":%" PRIu64
              ",\"frames_completed_alone\":%" PRIu64 ",\"frames_partial\":%" PRIu64 "}",
              i ? "," : "", leg_key(v->sp_leg[i]), mv_sig_key(v->sig.leg[i].state),
              m->common.port[i].packets, m->common.port[i].err_packets,
              m->common.port[i].lost_packets, m->common.port[i].reordered_packets,
              m->common.port[i].frames, m->frames_partial[i]);
    }
    fprintf(j,
            "},\"fields\":%" PRIu64 ",\"fields_first\":%" PRIu64 ",\"fields_second\":%" PRIu64
            ",\"incomplete\":%" PRIu64 ",\"rate_fps\":%.3f,\"field_lines\":%u,\"height_full\":%u"
            ",\"post_merge\":{\"pkts_received\":%" PRIu64 ",\"unrecovered\":%" PRIu64
            ",\"redundant\":%" PRIu64 ",\"frames_incomplete\":%" PRIu64 ",\"frames_corrupted\":%" PRIu64
            ",\"frames_dropped_app\":%" PRIu64 "},",
            s.fields, s.first, s.second, s.incomplete, rate, s.lines_max, s.hfull_max,
            m->common.stat_pkts_received, m->common.stat_pkts_unrecovered,
            m->common.stat_pkts_redundant, m->stat_frames_incomplete,
            m->common.stat_frames_corrupted, m->common.stat_frames_dropped);
    if (pd_ok)
      fprintf(j,
              "\"path_diff\":{\"available\":true,\"avg_ms\":%.4f,\"min_ms\":%.4f,\"max_ms\":%.4f,"
              "\"n\":%" PRIu64 ",\"within_tolerance\":%s,\"tolerance_ms\":%.3f,\"provisional\":true},"
              "\"adoption\":{\"available\":true,\"basis\":\"path_diff_sign\",\"a_first_pct\":%.1f,"
              "\"b_first_pct\":%.1f}}\n",
              pd_avg, pd_min, pd_max, s.ipd_n, pd_within ? "true" : "false", v->field_ms,
              100.0 * (double)s.ipd_a_first / (double)s.ipd_n,
              100.0 * (double)s.ipd_b_first / (double)s.ipd_n);
    else {
      fprintf(j, "\"path_diff\":{\"available\":false,\"reason\":");
      json_str(j, pd_reason);
      fprintf(j, "},\"adoption\":{\"available\":false,\"reason\":");
      json_str(j, pd_reason);
      fprintf(j, "}}\n");
    }
    fflush(j);
  }
}

static void dump_audio(struct mv_rx* rx, uint64_t now) {
  struct actx* a = &rx->a;
  pthread_mutex_lock(&a->mu);
  struct astats s = a->s;
  pthread_mutex_unlock(&a->mu);
  const struct st30_rx_user_stats* m = &a->mtl;
  const double t = rel_s(rx, now);
  const double dt = a->dump_prev_t ? (double)(now - a->dump_prev_t) / 1e9 : 0;
  const double rate = dt > 0 ? (double)(s.frames - a->dump_prev_frames) / dt : 0;
  a->dump_prev_t = now;
  a->dump_prev_frames = s.frames;

  /* 採用割合: MTL の port[].frames は「そのポートにフレームの最初のパケットが先に届いた回数」 */
  char adopt[160];
  bool ad_ok = false;
  double a_pct = 0;
  if (a->n_sp == 2) {
    const uint64_t fa = m->common.port[0].frames, fb = m->common.port[1].frames;
    if (fa + fb) {
      ad_ok = true;
      a_pct = 100.0 * (double)fa / (double)(fa + fb);
      snprintf(adopt, sizeof(adopt), "A先着 %.0f%%（フレームの最初のパケット）", a_pct);
    } else {
      snprintf(adopt, sizeof(adopt), "採用割合 取得不可（フレーム未着）");
    }
  } else {
    snprintf(adopt, sizeof(adopt), "採用割合 取得不可（1 系統のみ受信）");
  }
  char legs[160] = "";
  size_t off = 0;
  for (int i = 0; i < a->n_sp && off < sizeof(legs); i++)
    off += (size_t)snprintf(legs + off, sizeof(legs) - off, "%s%s:%s", i ? " " : "",
                            mv_leg_name((enum mv_leg)a->sp_leg[i]), mv_sig_name(a->sig.leg[i].state));
  char loss[160] = "";
  off = 0;
  for (int i = 0; i < a->n_sp && off < sizeof(loss); i++)
    off += (size_t)snprintf(loss + off, sizeof(loss) - off, "%s=%" PRIu64 " ",
                            mv_leg_name((enum mv_leg)a->sp_leg[i]), m->common.port[i].lost_packets);
  printf("[%9.3f] 音声 %s（%s） フレーム %" PRIu64 "（%.2f/s、欠け %" PRIu64 "）ptime=%u µs "
         "使用 %u/%u ch\n"
         "            損失 %s補完後=%" PRIu64 "（重複除去 %" PRIu64 "、長さ不一致 %" PRIu64
         "）／経路差 取得不可（st30p はポートごとの到着時刻を出さない）／%s\n",
         t, mv_sig_name(a->sig.state), legs, s.frames, rate, s.incomplete, a->ptime_us,
         a->st.audio.use_channels, a->st.audio.channels, loss, m->common.stat_pkts_unrecovered,
         m->common.stat_pkts_redundant, a->len_mismatch_prev + m->stat_pkts_len_mismatch_dropped,
         adopt);
  if (rx->json) {
    FILE* j = rx->json;
    fprintf(j, "{\"t\":%.3f,\"type\":\"audio\",\"state\":\"%s\",\"legs\":{", t,
            mv_sig_key(a->sig.state));
    for (int i = 0; i < a->n_sp; i++)
      fprintf(j,
              "%s\"%s\":{\"state\":\"%s\",\"packets\":%" PRIu64 ",\"err_packets\":%" PRIu64
              ",\"lost_packets\":%" PRIu64 ",\"reordered_packets\":%" PRIu64
              ",\"duplicates_same_port\":%" PRIu64 ",\"frames_first_arrival\":%" PRIu64 "}",
              i ? "," : "", leg_key(a->sp_leg[i]), mv_sig_key(a->sig.leg[i].state),
              m->common.port[i].packets, m->common.port[i].err_packets,
              m->common.port[i].lost_packets, m->common.port[i].reordered_packets,
              m->common.port[i].duplicates_same_port, m->common.port[i].frames);
    fprintf(j,
            "},\"frames\":%" PRIu64 ",\"incomplete\":%" PRIu64 ",\"rate_fps\":%.3f,\"ptime_us\":%u"
            ",\"channels_in\":%u,\"channels_out\":%u,\"post_merge\":{\"pkts_received\":%" PRIu64
            ",\"unrecovered\":%" PRIu64 ",\"redundant\":%" PRIu64 ",\"len_mismatch\":%" PRIu64
            ",\"frames_incomplete\":%" PRIu64 "},\"path_diff\":{\"available\":false,\"reason\":"
            "\"st30p はポートごとの到着時刻を出さない\"},",
            s.frames, s.incomplete, rate, a->ptime_us, a->st.audio.channels,
            a->st.audio.use_channels, m->common.stat_pkts_received,
            m->common.stat_pkts_unrecovered, m->common.stat_pkts_redundant,
            a->len_mismatch_prev + m->stat_pkts_len_mismatch_dropped, m->stat_frames_incomplete);
    if (ad_ok)
      fprintf(j,
              "\"adoption\":{\"available\":true,\"basis\":\"frame_first_packet\",\"a_first_pct\":%.1f,"
              "\"b_first_pct\":%.1f}}\n",
              a_pct, 100.0 - a_pct);
    else
      fprintf(j, "\"adoption\":{\"available\":false}}\n");
    fflush(j);
  }
}

static void dump_all(struct mv_rx* rx, uint64_t now) {
  if (rx->v.on && rx->v.h) dump_video(rx, now);
  if (rx->a.on && rx->a.h) dump_audio(rx, now);
}

/* 終了時の key=value（検証スクリプトが読む） */
static void write_summary(struct mv_rx* rx) {
  if (!rx->cfg.summary[0]) return;
  FILE* f = fopen(rx->cfg.summary, "w");
  if (!f) {
    fprintf(stderr, "summary を書けません: %s\n", rx->cfg.summary);
    return;
  }
  struct vctx* v = &rx->v;
  struct actx* a = &rx->a;
  fprintf(f, "video.enabled=%d\n", v->on ? 1 : 0);
  if (v->on) {
    pthread_mutex_lock(&v->mu);
    struct vstats s = v->s;
    pthread_mutex_unlock(&v->mu);
    const struct st20_rx_user_stats* m = &v->mtl;
    const double span = s.fields >= 2 ? (double)(s.t_last - s.t_first) / 1e9 : 0;
    fprintf(f, "video.legs_used=%d\n", v->n_sp);
    fprintf(f, "video.fields=%" PRIu64 "\nvideo.fields_first=%" PRIu64 "\nvideo.fields_second=%" PRIu64 "\n",
            s.fields, s.first, s.second);
    fprintf(f, "video.incomplete=%" PRIu64 "\nvideo.parity_errors=%" PRIu64 "\nvideo.rtp_grid_errors=%" PRIu64
               "\nvideo.rtp_skipped_fields=%" PRIu64 "\nvideo.rtp_jumps=%" PRIu64 "\nvideo.size_errors=%" PRIu64 "\n",
            s.incomplete, s.parity_err, s.grid_err, s.skipped, s.jumps, s.size_err);
    fprintf(f, "video.field_lines_min=%u\nvideo.field_lines_max=%u\nvideo.height_full_min=%u\nvideo.height_full_max=%u\n",
            s.lines_min, s.lines_max, s.hfull_min, s.hfull_max);
    fprintf(f, "video.linesize=%zu\nvideo.data_size=%zu\n", s.linesize, s.data_size);
    fprintf(f, "video.receive_seconds=%.3f\nvideo.rate_fps=%.3f\n", span,
            span > 0 ? (double)(s.fields - 1) / span : 0.0);
    fprintf(f, "video.expected_rate=%.3f\n", v->st.video.out_rate_hz);
    fprintf(f, "video.state_final=%s\nvideo.no_signal_events=%" PRIu64 "\nvideo.no_signal_delay_ms=%" PRId64 "\n",
            mv_sig_key(v->sig.state), v->sig.nosig_events, v->sig.nosig_delay_ms);
    fprintf(f, "video.mtl.pkts_received=%" PRIu64 "\nvideo.mtl.redundant=%" PRIu64 "\nvideo.mtl.unrecovered=%" PRIu64
               "\nvideo.mtl.frames_incomplete=%" PRIu64 "\nvideo.mtl.frames_dropped_app=%" PRIu64 "\n",
            m->common.stat_pkts_received, m->common.stat_pkts_redundant,
            m->common.stat_pkts_unrecovered, m->stat_frames_incomplete, m->common.stat_frames_dropped);
    for (int i = 0; i < v->n_sp; i++)
      fprintf(f, "video.mtl.%s.packets=%" PRIu64 "\nvideo.mtl.%s.lost=%" PRIu64 "\nvideo.mtl.%s.err=%" PRIu64 "\n",
              leg_key(v->sp_leg[i]), m->common.port[i].packets, leg_key(v->sp_leg[i]),
              m->common.port[i].lost_packets, leg_key(v->sp_leg[i]), m->common.port[i].err_packets);
    if (s.pd_n)
      fprintf(f, "video.path_diff=available\nvideo.path_diff_avg_ms=%.4f\nvideo.path_diff_min_ms=%.4f\nvideo.path_diff_max_ms=%.4f\n",
              s.pd_sum / (double)s.pd_n / 1e6, (double)s.pd_min / 1e6, (double)s.pd_max / 1e6);
    else
      fprintf(f, "video.path_diff=unavailable\n");
  }
  fprintf(f, "audio.enabled=%d\n", a->on || a->fallbacks ? 1 : 0);
  if (a->on || a->fallbacks) {
    pthread_mutex_lock(&a->mu);
    struct astats s = a->s;
    pthread_mutex_unlock(&a->mu);
    const struct st30_rx_user_stats* m = &a->mtl;
    const double span = s.frames >= 2 ? (double)(s.t_last - s.t_first) / 1e9 : 0;
    fprintf(f, "audio.legs_used=%d\n", a->n_sp);
    fprintf(f, "audio.frames=%" PRIu64 "\naudio.samples=%" PRIu64 "\naudio.incomplete=%" PRIu64 "\naudio.rtp_gaps=%" PRIu64 "\n",
            s.frames, s.samples, s.incomplete, s.rtp_gaps);
    fprintf(f, "audio.receive_seconds=%.3f\naudio.rate_hz=%.1f\n", span,
            span > 0 ? (double)(s.samples - s.first_n) / span : 0.0);
    fprintf(f, "audio.expected_rate_hz=%u\n", a->st.audio.clock);
    fprintf(f, "audio.channels_in=%u\naudio.channels_out=%u\n", a->st.audio.channels,
            a->st.audio.use_channels);
    fprintf(f, "audio.ptime_us_sdp=%u\naudio.ptime_us_used=%u\naudio.ptime_fallbacks=%d\n",
            a->st.audio.ptime_us, a->ptime_us, a->fallbacks);
    fprintf(f, "audio.len_mismatch=%" PRIu64 "\n",
            a->len_mismatch_prev + m->stat_pkts_len_mismatch_dropped);
    fprintf(f, "audio.state_final=%s\naudio.no_signal_events=%" PRIu64 "\naudio.no_signal_delay_ms=%" PRId64 "\n",
            mv_sig_key(a->sig.state), a->sig.nosig_events, a->sig.nosig_delay_ms);
    fprintf(f, "audio.mtl.pkts_received=%" PRIu64 "\naudio.mtl.redundant=%" PRIu64 "\naudio.mtl.unrecovered=%" PRIu64 "\n",
            m->common.stat_pkts_received, m->common.stat_pkts_redundant,
            m->common.stat_pkts_unrecovered);
    for (int i = 0; i < a->n_sp; i++)
      fprintf(f, "audio.mtl.%s.packets=%" PRIu64 "\naudio.mtl.%s.lost=%" PRIu64 "\naudio.mtl.%s.err=%" PRIu64 "\n",
              leg_key(a->sp_leg[i]), m->common.port[i].packets, leg_key(a->sp_leg[i]),
              m->common.port[i].lost_packets, leg_key(a->sp_leg[i]), m->common.port[i].err_packets);
    fprintf(f, "audio.path_diff=unavailable\n");
  }
  fclose(f);
}

/* ------------------------------------------------------------------------- */
/* 公開関数                                                                    */
/* ------------------------------------------------------------------------- */
int mv_rx_create(const struct mv_rx_config* cfg, const struct mv_stream* video,
                 const struct mv_stream* audio, struct mv_rx** out) {
  *out = NULL;
  struct mv_rx* rx = calloc(1, sizeof(*rx));
  if (!rx) return -1;
  rx->cfg = *cfg;
  pthread_mutex_init(&rx->v.mu, NULL);
  pthread_mutex_init(&rx->a.mu, NULL);
  char why[512], note[256];

  if (video) {
    struct vctx* v = &rx->v;
    v->st = *video;
    if (mv_rx_plan_legs(cfg, video, &v->mask, why, sizeof(why), note, sizeof(note)) < 0) {
      fprintf(stderr, "映像: %s\n", why);
      goto fail;
    }
    v->n_sp = mask_to_sp(v->mask, v->sp_leg);
    v->tp = cfg->path_diff == 1 || (cfg->path_diff < 0 && v->n_sp == 2);
    if (v->st.video.out_rate_hz <= 0) {
      fprintf(stderr, "映像: 出力レートが不正です\n");
      goto fail;
    }
    v->rtp_per_field = 90000.0 / v->st.video.out_rate_hz; /* 59.94 なら 1501.5 */
    v->field_ms = 1000.0 / v->st.video.out_rate_hz;
    v->on = true;
  }
  if (audio) {
    struct actx* a = &rx->a;
    a->st = *audio;
    if (mv_rx_plan_legs(cfg, audio, &a->mask, why, sizeof(why), note, sizeof(note)) < 0) {
      fprintf(stderr, "音声: %s\n", why);
      goto fail;
    }
    a->n_sp = mask_to_sp(a->mask, a->sp_leg);
    a->ptime_us = audio->audio.ptime_us;
    /* 作り直しの候補: SDP の値を先頭に、MTL が扱う ptime を実機で多い順に */
    static const uint32_t order[] = {125, 1000, 250, 333, 4000};
    a->cand[a->n_cand++] = a->ptime_us;
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++)
      if (order[i] != a->ptime_us) a->cand[a->n_cand++] = order[i];
    a->on = true;
  }
  if (!rx->v.on && !rx->a.on) {
    fprintf(stderr, "映像・音声のどちらも指定されていません\n");
    goto fail;
  }

  /* MTL のポート: 使う系統を A、B の順に並べる。セッションのポートは名前で対応付けられる */
  int use[MV_LEG_MAX] = {0, 0};
  for (int i = 0; rx->v.on && i < rx->v.n_sp; i++) use[rx->v.sp_leg[i]]++;
  for (int i = 0; rx->a.on && i < rx->a.n_sp; i++) use[rx->a.sp_leg[i]]++;
  struct mtl_init_params p;
  memset(&p, 0, sizeof(p));
  int np = 0;
  for (int l = 0; l < MV_LEG_MAX; l++) {
    if (!use[l]) continue;
    snprintf(p.port[np], MTL_PORT_MAX_LEN, "%s", cfg->port[l]);
    p.pmd[np] = mtl_pmd_by_port_name(p.port[np]);
    if (cfg->has_sip[l]) {
      memcpy(p.sip_addr[np], cfg->sip[l], MTL_IP_ADDR_LEN);
      memcpy(p.netmask[np], cfg->netmask[l], MTL_IP_ADDR_LEN);
      memcpy(p.gateway[np], cfg->gateway[l], MTL_IP_ADDR_LEN);
      p.net_proto[np] = MTL_PROTO_STATIC;
    } else if (p.pmd[np] == MTL_PMD_DPDK_USER) {
      fprintf(stderr, "%s系のポート %s は DPDK（PCI）として扱われます。--sip-%s で IP を指定してください\n",
              mv_leg_name((enum mv_leg)l), cfg->port[l], l == 0 ? "a" : "b");
      goto fail;
    }
    p.rx_queues_cnt[np] = (uint16_t)use[l];
    p.tx_queues_cnt[np] = 0; /* 受信専用（CON-FNC-04） */
    printf("MTL ポート %d: %s（%s系、pmd=%d、受信セッション %d）\n", np, p.port[np],
           mv_leg_name((enum mv_leg)l), (int)p.pmd[np], use[l]);
    np++;
  }
  p.num_ports = (uint8_t)np;
  p.flags = MTL_FLAG_BIND_NUMA | MTL_FLAG_DEV_AUTO_START_STOP;
  p.log_level = (enum mtl_log_level)cfg->mtl_log_level;
  if (cfg->lcores[0]) {
    snprintf(rx->lcores, sizeof(rx->lcores), "%s", cfg->lcores);
    p.lcores = rx->lcores;
  }

  rx->mt = mtl_init(&p);
  if (!rx->mt) {
    fprintf(stderr, "mtl_init に失敗しました（hugepages・lcore の不足、ポート名の誤り等。MTL のログを参照）\n");
    goto fail;
  }
  if (rx->v.on && video_open(rx) < 0) goto fail;
  if (rx->a.on && audio_open(rx) < 0) goto fail;
  if (cfg->stats_json[0]) {
    rx->json = fopen(cfg->stats_json, "a");
    if (!rx->json) fprintf(stderr, "統計の JSON ファイルを開けません: %s\n", cfg->stats_json);
  }
  *out = rx;
  return 0;
fail:
  mv_rx_destroy(rx);
  return -1;
}

void mv_rx_set_field_cb(struct mv_rx* rx, mv_field_cb cb, void* user) {
  rx->fcb = cb;
  rx->fcb_user = user;
}

void mv_rx_set_audio_cb(struct mv_rx* rx, mv_audio_cb cb, void* user) {
  rx->acb = cb;
  rx->acb_user = user;
}

int mv_rx_run(struct mv_rx* rx, volatile sig_atomic_t* stop) {
  const uint64_t t0 = now_ns();
  rx->t0 = t0;
  if (rx->v.on) sig_reset(&rx->v.sig, rx->v.n_sp, t0);
  if (rx->a.on) sig_reset(&rx->a.sig, rx->a.n_sp, t0);
  if (rx->v.on && video_start(rx) < 0) {
    fprintf(stderr, "映像スレッドを作れません\n");
    return -1;
  }
  if (rx->a.on && audio_start(rx) < 0) {
    fprintf(stderr, "音声スレッドを作れません\n");
    video_stop(rx);
    return -1;
  }
  rx->started = true;
  if (rx->v.on)
    ev(rx,
       "映像: 受信を開始（%d 系統）。ST2022-7 のマージは MTL が 2 スロットで行う"
       "（ST_RX_VIDEO_REDUNDANT_SLOT_NUM）。経路差の許容は静的な見積もりで約 1〜2 フィールド時間",
       rx->v.n_sp);
  if (rx->a.on)
    ev(rx,
       "音声: 受信を開始（%d 系統）。ST2022-7 の補完は、開いている 1 フレーム（%.3f ms）の範囲に限られる",
       rx->a.n_sp, (double)rx->a.ppf * rx->a.ptime_us / 1000.0);

  const uint64_t interval = (uint64_t)(rx->cfg.stats_interval_s * 1e9);
  const uint64_t end = rx->cfg.duration_s > 0 ? t0 + (uint64_t)(rx->cfg.duration_s * 1e9) : 0;
  uint64_t next = interval ? t0 + interval : 0;
  while (!*stop) {
    sleep_ms(MV_POLL_MS);
    const uint64_t now = now_ns();
    poll_streams(rx, now);
    audio_fallback_check(rx, now);
    if (interval && now >= next) {
      dump_all(rx, now);
      next += interval;
      if (next < now) next = now + interval;
    }
    if (end && now >= end) break;
  }
  ev(rx, "受信を終了します");
  video_stop(rx);
  audio_stop(rx);
  const uint64_t now = now_ns();
  poll_streams(rx, now);
  dump_all(rx, now);
  return 0;
}

void mv_rx_destroy(struct mv_rx* rx) {
  if (!rx) return;
  video_stop(rx);
  audio_stop(rx);
  if (rx->started) write_summary(rx);
  if (rx->v.h) st20p_rx_free(rx->v.h);
  if (rx->a.h) st30p_rx_free(rx->a.h);
  if (rx->mt) mtl_uninit(rx->mt);
  if (rx->json) fclose(rx->json);
  free(rx->a.buf);
  pthread_mutex_destroy(&rx->v.mu);
  pthread_mutex_destroy(&rx->a.mu);
  free(rx);
}
