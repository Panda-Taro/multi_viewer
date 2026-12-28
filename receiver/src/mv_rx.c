/*
 * mv_rx.c ― ST2110-20/-30 受信の中核（MultiViewer 受信部、ステップ1a・1b）
 *
 * 構成:
 *   - 映像スレッド（系統ごとに 1 本）: st20p_rx_get_frame（ブロック待ち）→ 共有メモリへ 1 回複写して
 *     公開（mv_ipc.h）→ 集計 → 観察用のコールバック → put
 *   - 音声スレッド: st30p_rx_get_frame（ブロック待ち）→ 先頭 1/2ch の取り出し → 共有メモリへ公開 →
 *     コールバック → put
 *   - 監視（mv_rx_run を呼んだスレッド）: 100ms ごとに MTL のセッション統計を読み、系統ごとの受信状態
 *     （FR-GUI-11）を判定し、共有メモリの heartbeat と状態を更新する。状態の JSON（現在値）と
 *     統計の JSON Lines（履歴）を書く。素材の切り替えと系統の有効／無効の切り替え（セッションの
 *     作成・解放）もこのスレッドだけが行う
 *
 * 操作の受け付け: 素材の設定と「有効に戻す」は、受信を止める前に mv_admit.h の判定（SDP の受理、
 * 重複、59.94p の本数）を通す。拒否したら、受信中・Leave の系統には何も触れない。
 *
 * 系統ごとに独立している。ある系統の SDP の拒否・セッション作成の失敗・信号断は、他の系統の
 * 受信を止めない（FR-PTP-07 と同じ方針）。
 *
 * MTL から取れないものは推定せず「取得不可」と出す（FR-CHK-25 と同じ方針）。
 *
 * MTL のスケジューラ（ステップ1c）: 帯域枠（data_quota_mbs_per_sch）を MTL に渡し、系統ごとに
 * 載ったスケジューラ（st20p_rx_get_sch_idx）と、スケジューラのスレッドの CPU（mv_sch_info.h）を
 * ログと summary に出す。音声のスケジューラ番号は MTL が公開していないため推定しない。
 */
#define _GNU_SOURCE
#include "mv_rx.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mtl_api.h>
#include <st20_api.h>
#include <st30_pipeline_api.h>
#include <st_pipeline_api.h>

#include "mv_admit.h"
#include "mv_sch_info.h"

#define MV_POLL_MS 100
#define MV_BLOCK_TIMEOUT_NS (200ull * 1000ull * 1000ull)
#define MV_FALLBACK_WAIT_NS (1500ull * 1000ull * 1000ull)
#define MV_SCHED_MAX 16
#define MV_SWITCH_LOG_MAX 16 /* 切り替えの所要時間を summary に残す件数 */
#define NS_PER_MS 1000000ull
#define NS_PER_S 1000000000ull
/* MTL v26.09 の既定値（内部ヘッダ lib/src/st2110/st_header.h、lib/src/mt_main.c）。
 * 帯域枠の既定＝1080p59.94 10bit の帯域 × MV_MTL_QUOTA_1080P_PER_SCH、
 * 枠を指定しないときの受信映像の枠＝帯域 × 12 / 8（DMA を使わない場合の補正）、
 * 音声の枠＝帯域枠 / MV_MTL_RX_AUDIO_PER_SCH */
#define MV_MTL_QUOTA_1080P_PER_SCH 12
#define MV_MTL_RX_AUDIO_PER_SCH 1000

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

/* 経路差の集計（全体・統計出力の区間・状態ファイルの区間で別々に持つ） */
struct pd_acc {
  uint64_t n, a_first, b_first;
  int64_t min, max;
  double sum;
};

struct vstats {
  uint64_t fields, first, second, incomplete;
  uint64_t parity_err, grid_err, skipped, jumps, size_err;
  uint32_t lines_min, lines_max, hfull_min, hfull_max;
  size_t linesize, data_size;
  bool have_last, last_second;
  uint32_t last_rtp;
  uint64_t t_first, t_last;
  struct pd_acc pd_all, pd_dump, pd_status;
  /* 共有メモリへの公開 */
  uint64_t ipc_published, ipc_oversize;
  uint64_t copy_ns_sum, copy_ns_max;
};

struct astats {
  uint64_t frames, samples, incomplete, rtp_gaps;
  bool have_last;
  uint32_t last_rtp, last_n, first_n;
  uint64_t t_first, t_last;
  uint64_t ipc_published, ipc_split;
};

/* 最後に拒否した操作（受信を続けているときも残す） */
struct reject_rec {
  uint64_t count;
  uint64_t t;                 /* CLOCK_MONOTONIC */
  char at[40];                /* 時刻（ISO 8601） */
  bool is_enable;             /* 有効に戻す操作（false なら素材の設定） */
  enum mv_admit_kind kind;
  char reason[MV_REASON_LEN];
  char sdp_path[MV_PATH_LEN]; /* 拒否した素材 */
};

/* 受信中の切り替え・有効化の指示から、最初の 1 枚が届くまでの時間（FR-SRC-18）。
 * 指示は監視スレッドが書き、到着は映像スレッドが書く（vch.mu で守る） */
struct switch_rec {
  uint64_t t_req;             /* 指示を受けた時刻 */
  double first_ms;            /* 最初の 1 枚まで（-1=まだ） */
  double complete_ms;         /* 欠けのない最初の 1 枚まで（-1=まだ） */
  bool reported;
  char sdp[96];
};

struct mv_rx;

struct vch {
  struct mv_rx* rx;
  int ch;                        /* 系統番号 1〜4（FR-VID-06） */
  char label[32];                /* ログの見出し（「映像 系統1」） */
  char sess_name[32];            /* MTL のセッション名 */
  struct mv_rx_source src;
  enum mv_ipc_ch_state cstate;
  char reason[MV_REASON_LEN];
  bool on;                       /* セッションあり */
  struct mv_stream st;
  int mask, n_sp, sp_leg[MV_LEG_MAX];
  st20p_rx_handle h;
  pthread_t thr;
  bool thr_on;
  int stop;
  bool tp;
  double rtp_per_field;
  double field_ms;
  uint64_t seq;                  /* 通し番号（映像スレッドだけが進める。有効化をまたいで続く） */
  struct mv_ipc_format ipc_fmt;
  struct mv_ipc_map ipc;
  bool ipc_on;
  pthread_mutex_t mu;
  struct vstats s;
  struct stream_sig sig;
  struct st20_rx_user_stats mtl;
  bool have_mtl;
  uint64_t dump_prev_fields, dump_prev_t;
  int sessions;                  /* セッションを作った回数 */
  int mtl_sch;                   /* 載った MTL のスケジューラ（st20p_rx_get_sch_idx。無ければ -1） */
  int mtl_quota_mbs;             /* MTL がこの系統に数える帯域枠（Mbps。計算できなければ -1） */
  struct reject_rec rej;
  struct switch_rec sw[MV_SWITCH_LOG_MAX];
  int n_sw;                      /* 記録した切り替えの数（mu で守る） */
  uint64_t t_req;                /* 反映中の操作の指示を受けた時刻 */
};

struct ach {
  struct mv_rx* rx;
  struct mv_rx_source src;
  enum mv_ipc_ch_state cstate;
  char reason[MV_REASON_LEN];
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
  uint64_t seq;               /* 観察用のブロック番号（作り直しをまたいで続ける） */
  uint64_t ipc_seq;           /* 共有メモリのスロット番号（1 から） */
  struct mv_ipc_audio_slot* blk;
  struct mv_ipc_map ipc;
  bool ipc_on;
  pthread_mutex_t mu;
  struct astats s;
  struct stream_sig sig;
  struct st30_rx_user_stats mtl;
  bool have_mtl;
  uint64_t dump_prev_frames, dump_prev_t;
  int sessions;
  int mtl_quota_mbs; /* MTL が音声に数える帯域枠（Mbps）。スケジューラ番号は MTL が公開していない */
  struct reject_rec rej;
};

struct sched_item {
  double at_s;
  int ch;
  bool enable, done;
  struct mv_rx_source* src; /* 素材の切り替え（NULL なら有効／無効の切り替え） */
};

struct mv_rx {
  struct mv_rx_config cfg;
  mtl_handle mt;
  struct vch v[MV_VIDEO_CH_MAX];
  struct ach a;
  mv_field_cb fcb;
  void* fcb_user;
  mv_audio_cb acb;
  void* acb_user;
  FILE* json;
  uint64_t t0;
  bool started, running;
  char lcores[128];
  uint64_t epoch;
  struct sched_item sched[MV_SCHED_MAX];
  int n_sched;
  bool status_dirty;
  uint64_t status_next;
  uint64_t status_writes, status_errors;
  /* MTL のスケジューラ（ステップ1c） */
  uint32_t quota_limit_mbs;      /* 1 スケジューラあたりの帯域枠（指定値、または MTL の既定） */
  char affinity[MV_CPULIST_LEN]; /* mtl_init の前のプロセスの CPU affinity（EAL が lcore を作る元） */
  char affinity_after[MV_CPULIST_LEN]; /* mtl_init の後の main スレッドの affinity（MTL は rte_eal_init を
                                        * 別スレッドで呼ぶので変わらないはず。以後に作る受信スレッド・監視は
                                        * これを引き継ぐ） */
  uint64_t sch_report_at;        /* スケジューラの配置をログに出す時刻（0 なら予定なし） */
};

/* ------------------------------------------------------------------------- */
/* 小道具                                                                      */
/* ------------------------------------------------------------------------- */
static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static uint64_t real_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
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
      return "判定なし";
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
      return "none";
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

static enum mv_ipc_sig sig_to_ipc(enum mv_sig s) {
  switch (s) {
    case MV_SIG_WAITING:
      return MV_IPC_SIG_WAITING;
    case MV_SIG_RECEIVING:
      return MV_IPC_SIG_RECEIVING;
    case MV_SIG_NO_SIGNAL:
      return MV_IPC_SIG_NO_SIGNAL;
    case MV_SIG_MISMATCH:
      return MV_IPC_SIG_MISMATCH;
    default:
      return MV_IPC_SIG_NONE;
  }
}

static double rel_s(const struct mv_rx* rx, uint64_t t) {
  return rx->t0 && t >= rx->t0 ? (double)(t - rx->t0) / 1e9 : 0.0;
}

static const char* base_name(const char* p) {
  const char* s = strrchr(p, '/');
  return s ? s + 1 : p;
}

/* JSON の文字列として書く（UTF-8 はそのまま。制御文字と " \ だけエスケープ） */
static void json_str(FILE* f, const char* s) {
  fputc('"', f);
  for (const unsigned char* p = (const unsigned char*)(s ? s : ""); *p; p++) {
    if (*p == '"' || *p == '\\')
      fprintf(f, "\\%c", *p);
    else if (*p < 0x20)
      fprintf(f, "\\u%04x", *p);
    else
      fputc(*p, f);
  }
  fputc('"', f);
}

/* 出来事（状態の変化等）を画面と JSON Lines に記録する */
static void ev(struct mv_rx* rx, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void switch_begin(struct vch* v, uint64_t t_req);
static void ev(struct mv_rx* rx, const char* fmt, ...) {
  char msg[768];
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

static const char* leg_key(int leg) { return leg == MV_LEG_A ? "a" : "b"; }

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

static void pd_add(struct pd_acc* p, int64_t d) {
  if (!p->n || d < p->min) p->min = d;
  if (!p->n || d > p->max) p->max = d;
  p->n++;
  p->sum += (double)d;
  if (d > 0)
    p->a_first++;
  else if (d < 0)
    p->b_first++;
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

static void sig_leg_update(struct mv_rx* rx, const char* label, struct stream_sig* ss, int i,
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
    ev(rx, "%s %s系: %s → %s", label, mv_leg_name((enum mv_leg)leg), mv_sig_name(g->state),
       mv_sig_name(ns));
    g->state = ns;
  }
}

/* 戻り値: 状態が変わったら true */
static bool sig_stream_update(struct mv_rx* rx, const char* label, struct stream_sig* ss, int n_sp,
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
  if (ns == ss->state) return false;
  if (ss->state == MV_SIG_RECEIVING && ns == MV_SIG_NO_SIGNAL) {
    ss->nosig_events++;
    ss->nosig_delay_ms = last_arr ? (int64_t)((now - last_arr) / NS_PER_MS) : -1;
    ev(rx, "%s: %s → %s（最後にパケットを確認してから %" PRId64 " ms。判定時間 %d ms。FR-GUI-11）",
       label, mv_sig_name(ss->state), mv_sig_name(ns), ss->nosig_delay_ms, rx->cfg.no_signal_ms);
  } else {
    ev(rx, "%s: %s → %s", label, mv_sig_name(ss->state), mv_sig_name(ns));
  }
  if (ns == MV_SIG_MISMATCH) ss->mismatch_since = now;
  ss->state = ns;
  ss->t_state = now;
  return true;
}

/* ------------------------------------------------------------------------- */
/* 映像                                                                        */
/* ------------------------------------------------------------------------- */
static int video_open(struct vch* v) {
  struct mv_rx* rx = v->rx;
  const struct mv_video_format* f = &v->st.video;
  struct st20p_rx_ops o;
  memset(&o, 0, sizeof(o));
  snprintf(v->sess_name, sizeof(v->sess_name), "mv-video%d", v->ch);
  o.name = v->sess_name;
  o.priv = v;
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
    snprintf(v->reason, sizeof(v->reason), "映像のレートを MTL の fps に対応付けられない");
    return -1;
  }
  v->h = st20p_rx_create(rx->mt, &o);
  if (!v->h) {
    snprintf(v->reason, sizeof(v->reason), "st20p_rx_create に失敗した（MTL のログを参照）");
    return -1;
  }
  st20p_rx_set_block_timeout(v->h, MV_BLOCK_TIMEOUT_NS);
  v->sessions++;
  printf("%s のセッション: %ux%u%s fps=%d transport=%s 受信バッファ %zu バイト／フィールド、"
         "タイミングパーサ %s\n",
         v->label, f->width, f->height, f->interlace ? "（interlace、フィールド単位）" : "",
         (int)o.fps, st20_fmt_name(o.transport_fmt), st20p_rx_frame_size(v->h),
         v->tp ? "有効" : "無効");
  /* MTL がこの系統に数える帯域枠（st20_rx_create_with_mask と同じ計算）と、載ったスケジューラ */
  uint64_t bps = 0;
  v->mtl_quota_mbs = -1;
  if (st20_get_bandwidth_bps((int)f->width, (int)f->height, o.transport_fmt, o.fps, o.interlaced, &bps) == 0)
    v->mtl_quota_mbs = (int)(bps / (1000 * 1000)) * v->n_sp;
  v->mtl_sch = st20p_rx_get_sch_idx(v->h);
  if (rx->cfg.data_quota_mbs_per_sch)
    printf("%s: MTL のスケジューラ sch %d に載った（この系統の帯域枠 %d Mbps＝帯域 × ポート %d）\n",
           v->label, v->mtl_sch, v->mtl_quota_mbs, v->n_sp);
  else
    printf("%s: MTL のスケジューラ sch %d に載った（この系統の帯域枠 %d Mbps。帯域枠を指定しないため、"
           "MTL はこれを 12/8 倍して数える）\n",
           v->label, v->mtl_sch, v->mtl_quota_mbs);
  return 0;
}

static void video_account(struct vch* v, const struct mv_field* fd, bool published, bool oversize,
                          uint64_t copy_ns) {
  pthread_mutex_lock(&v->mu);
  struct vstats* s = &v->s;
  if (!s->fields) {
    s->t_first = fd->arrival_mono_ns;
    s->lines_min = s->lines_max = fd->field_lines;
    s->hfull_min = s->hfull_max = fd->height_full;
  }
  s->fields++;
  s->t_last = fd->arrival_mono_ns;
  if (v->n_sw) {
    struct switch_rec* w = &v->sw[v->n_sw - 1];
    const double ms = ((double)fd->arrival_mono_ns - (double)w->t_req) / 1e6;
    if (w->first_ms < 0) w->first_ms = ms;
    if (w->complete_ms < 0 && fd->complete) w->complete_ms = ms;
  }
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
        s->jumps++; /* 20 秒相当以上の飛び（送信の再開・無効化からの復帰等）。並びの検査はしない */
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
    pd_add(&s->pd_all, fd->path_diff_ns);
    pd_add(&s->pd_dump, fd->path_diff_ns);
    pd_add(&s->pd_status, fd->path_diff_ns);
  }
  if (published) {
    s->ipc_published++;
    s->copy_ns_sum += copy_ns;
    if (copy_ns > s->copy_ns_max) s->copy_ns_max = copy_ns;
  }
  if (oversize) s->ipc_oversize++;
  pthread_mutex_unlock(&v->mu);
}

static void* video_thread(void* arg) {
  struct vch* v = arg;
  struct mv_rx* rx = v->rx;
  while (!__atomic_load_n(&v->stop, __ATOMIC_ACQUIRE)) {
    struct st_frame* f = st20p_rx_get_frame(v->h);
    if (!f) continue; /* ブロック待ちのタイムアウト */
    struct mv_field fd;
    memset(&fd, 0, sizeof(fd));
    fd.channel = v->ch;
    fd.seq = __atomic_add_fetch(&v->seq, 1, __ATOMIC_RELAXED);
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

    /* 合成部への公開: 共有メモリのスロットへ 1 回だけ複写する（mv_ipc.h） */
    bool published = false, oversize = false;
    uint64_t copy_ns = 0;
    if (v->ipc_on && fd.data && fd.data_size) {
      if (fd.data_size <= MV_IPC_VIDEO_MAX_BYTES) {
        const uint64_t c0 = now_ns();
        uint8_t* dst = mv_ipc_video_begin(&v->ipc, fd.seq);
        memcpy(dst, fd.data, fd.data_size);
        struct mv_ipc_video_slot meta;
        memset(&meta, 0, sizeof(meta));
        meta.seq = fd.seq;
        meta.arrival_mono_ns = fd.arrival_mono_ns;
        meta.arrival_real_ns = real_ns();
        meta.receive_tai_ns = fd.receive_tai_ns;
        meta.rtp_timestamp = fd.rtp_timestamp;
        meta.second_field = fd.second_field ? 1 : 0;
        meta.complete = fd.complete ? 1 : 0;
        meta.pkts_total = fd.pkts_total;
        meta.pkts_leg[0] = fd.pkts_leg[MV_LEG_A];
        meta.pkts_leg[1] = fd.pkts_leg[MV_LEG_B];
        meta.fmt = v->ipc_fmt;
        meta.fmt.width = fd.width;
        meta.fmt.height = fd.height_full;
        meta.fmt.lines = fd.field_lines;
        meta.fmt.linesize = (uint32_t)fd.linesize;
        meta.fmt.data_size = (uint32_t)fd.data_size;
        meta.fmt.interlaced = fd.interlaced ? 1 : 0;
        mv_ipc_video_commit(&v->ipc, &meta);
        copy_ns = now_ns() - c0;
        published = true;
      } else {
        oversize = true; /* 共有メモリの容量を超える（受理しない形式のはず） */
      }
    }
    video_account(v, &fd, published, oversize, copy_ns);
    if (rx->fcb) rx->fcb(&fd, rx->fcb_user);
    st20p_rx_put_frame(v->h, f);
  }
  return NULL;
}

static int video_start(struct vch* v) {
  __atomic_store_n(&v->stop, 0, __ATOMIC_RELEASE);
  if (pthread_create(&v->thr, NULL, video_thread, v) != 0) return -1;
  v->thr_on = true;
  return 0;
}

static void video_stop(struct vch* v) {
  if (!v->thr_on) return;
  __atomic_store_n(&v->stop, 1, __ATOMIC_RELEASE);
  if (v->h) st20p_rx_wake_block(v->h);
  pthread_join(v->thr, NULL);
  v->thr_on = false;
}

/* 共有メモリに載せる形式（SDP から。1 枚ごとの値は受信時に上書きする） */
static void video_ipc_format(const struct mv_video_format* f, struct mv_ipc_format* o) {
  memset(o, 0, sizeof(*o));
  o->width = f->width;
  o->height = f->height;
  o->lines = f->field_height;
  o->linesize = f->width / 2 * (f->depth == 8 ? 4 : (f->depth == 12 ? 6 : 5)); /* 2 画素＝1 pgroup */
  o->data_size = o->linesize * o->lines;
  o->interlaced = f->interlace ? 1 : 0;
  o->depth = (uint8_t)f->depth;
  o->pixfmt = MV_IPC_PIX_RFC4175_BE;
  o->sampling = 1; /* YCbCr-4:2:2（IF-VID-03 により受理するのはこれだけ） */
  if (f->interlace) {
    o->rate_num = f->rate_num * 2; /* フィールドレート（1080i59.94 なら 60000/1001） */
    o->rate_den = f->rate_den;
  } else {
    o->rate_num = f->rate_num;
    o->rate_den = f->rate_den;
  }
}

/* ------------------------------------------------------------------------- */
/* 音声                                                                        */
/* ------------------------------------------------------------------------- */
static int audio_open(struct ach* a) {
  struct mv_rx* rx = a->rx;
  const struct mv_audio_format* f = &a->st.audio;
  struct st30p_rx_ops o;
  memset(&o, 0, sizeof(o));
  o.name = "mv-audio";
  o.priv = a;
  fill_rx_port(&o.port, &rx->cfg, &a->st, a->n_sp, a->sp_leg);
  o.fmt = f->bits == 24 ? ST30_FMT_PCM24 : ST30_FMT_PCM16;
  o.channel = (uint16_t)f->channels; /* ストリームの全 ch 数（実機は 8）。使うのは先頭 1/2ch */
  o.sampling = f->clock == 96000 ? ST30_SAMPLING_96K : ST30_SAMPLING_48K;
  o.ptime = us_to_ptime(a->ptime_us);
  const int pkt = st30_get_packet_size(o.fmt, o.ptime, o.sampling, o.channel);
  if (pkt <= 0) {
    snprintf(a->reason, sizeof(a->reason), "st30_get_packet_size に失敗した（%d）", pkt);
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
    snprintf(a->reason, sizeof(a->reason), "st30p_rx_create に失敗した（MTL のログを参照）");
    return -1;
  }
  st30p_rx_set_block_timeout(a->h, MV_BLOCK_TIMEOUT_NS);
  a->sessions++;
  printf("音声のセッション: L%u/%u/%u ptime=%u µs、1 パケット %u バイト、1 フレーム %u パケット"
         "（%.3f ms、%u バイト）\n",
         f->bits, f->clock, f->channels, a->ptime_us, a->pkt_size, a->ppf,
         (double)a->ppf * a->ptime_us / 1000.0, a->fb_size);
  /* 音声の枠は「帯域枠 / 1000」（st30_rx_create）。載ったスケジューラの番号を返す API は無いため、
   * MTL のログ「st30_rx_create(sch,session), succ on …」の sch を見る（推定はしない） */
  a->mtl_quota_mbs = (int)(rx->quota_limit_mbs / MV_MTL_RX_AUDIO_PER_SCH);
  printf("音声: MTL の帯域枠 %d Mbps（スケジューラの番号は MTL が公開していないため、MTL のログの"
         "「st30_rx_create(sch,session), succ on …」の sch で確かめる）\n",
         a->mtl_quota_mbs);
  return 0;
}

static void audio_account(struct ach* a, const struct mv_audio_block* b, uint64_t published,
                          bool split) {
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
  s->ipc_published += published;
  if (split) s->ipc_split++;
  pthread_mutex_unlock(&a->mu);
}

static void* audio_thread(void* arg) {
  struct ach* a = arg;
  struct mv_rx* rx = a->rx;
  const uint32_t ch = a->st.audio.channels;
  const uint32_t bps = a->st.audio.bits / 8;
  const uint32_t use = a->st.audio.use_channels;
  while (!__atomic_load_n(&a->stop, __ATOMIC_ACQUIRE)) {
    struct st30_frame* f = st30p_rx_get_frame(a->h);
    if (!f) continue;
    const uint64_t arrival = now_ns();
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
    const bool complete = st_is_frame_complete(f->status);
    /* 合成部への公開（1 スロットに収まらなければ分ける。RTP の時刻はサンプル数で進める） */
    uint64_t published = 0;
    const bool split = n > MV_IPC_AUDIO_MAX_FRAMES;
    if (a->ipc_on && a->blk && n) {
      const uint64_t rnow = real_ns();
      for (size_t off = 0; off < n; off += MV_IPC_AUDIO_MAX_FRAMES) {
        const size_t k = (n - off) > MV_IPC_AUDIO_MAX_FRAMES ? MV_IPC_AUDIO_MAX_FRAMES : (n - off);
        a->blk->seq = ++a->ipc_seq;
        a->blk->arrival_mono_ns = arrival;
        a->blk->arrival_real_ns = rnow;
        a->blk->rtp_timestamp = f->rtp_timestamp + (uint32_t)off;
        a->blk->frames = (uint32_t)k;
        a->blk->channels = use;
        a->blk->sample_rate = a->st.audio.clock;
        a->blk->complete = complete ? 1 : 0;
        memcpy(a->blk->samples, a->buf + off * use, k * use * sizeof(int32_t));
        mv_ipc_audio_publish(&a->ipc, a->blk);
        published++;
      }
    }
    struct mv_audio_block b;
    memset(&b, 0, sizeof(b));
    b.seq = ++a->seq;
    b.samples = a->buf;
    b.n_samples = (uint32_t)n;
    b.channels = use;
    b.sample_rate = a->st.audio.clock;
    b.rtp_timestamp = f->rtp_timestamp;
    b.complete = complete;
    b.arrival_mono_ns = arrival;
    audio_account(a, &b, published, split);
    if (rx->acb) rx->acb(&b, rx->acb_user);
    st30p_rx_put_frame(a->h, f);
  }
  return NULL;
}

static int audio_start(struct ach* a) {
  __atomic_store_n(&a->stop, 0, __ATOMIC_RELEASE);
  if (pthread_create(&a->thr, NULL, audio_thread, a) != 0) return -1;
  a->thr_on = true;
  return 0;
}

static void audio_stop(struct ach* a) {
  if (!a->thr_on) return;
  __atomic_store_n(&a->stop, 1, __ATOMIC_RELEASE);
  if (a->h) st30p_rx_wake_block(a->h);
  pthread_join(a->thr, NULL);
  a->thr_on = false;
}

static void audio_ipc_format(const struct ach* a, struct mv_ipc_audio_format* o) {
  memset(o, 0, sizeof(*o));
  o->sample_rate = a->st.audio.clock;
  o->channels_out = a->st.audio.use_channels;
  o->channels_in = a->st.audio.channels;
  o->bits = a->st.audio.bits;
  o->ptime_us = a->ptime_us;
}

/* ------------------------------------------------------------------------- */
/* 系統の有効化・無効化（監視スレッドだけが呼ぶ）                               */
/* ------------------------------------------------------------------------- */
static void video_publish_state(struct vch* v) {
  if (!v->ipc_on) return;
  mv_ipc_video_set_state(&v->ipc, v->cstate, v->cstate == MV_IPC_CH_ACTIVE ? &v->ipc_fmt : NULL,
                         v->src.configured ? base_name(v->src.sdp_path) : NULL,
                         (v->cstate == MV_IPC_CH_REJECTED || v->cstate == MV_IPC_CH_FAILED)
                             ? v->reason
                             : NULL);
  if (v->cstate == MV_IPC_CH_ACTIVE) mv_ipc_set_sig(&v->ipc, sig_to_ipc(v->sig.state));
}

static void video_deactivate(struct vch* v) {
  video_stop(v);
  if (v->h) {
    st20p_rx_free(v->h);
    v->h = NULL;
  }
  v->on = false;
  v->have_mtl = false;
  memset(&v->mtl, 0, sizeof(v->mtl));
  v->sig.state = MV_SIG_DISABLED;
}

/* src の内容どおりの状態にする */
static int video_apply(struct vch* v) {
  struct mv_rx* rx = v->rx;
  const enum mv_ipc_ch_state prev = v->cstate;
  if (v->on) video_deactivate(v);
  v->reason[0] = '\0';
  int ret = 1;
  if (!v->src.configured) {
    v->cstate = MV_IPC_CH_UNCONFIGURED;
  } else if (!v->src.accepted) {
    v->cstate = MV_IPC_CH_REJECTED;
    snprintf(v->reason, sizeof(v->reason), "%s", v->src.reason[0] ? v->src.reason : "SDP を受理できない");
  } else if (!v->src.enabled) {
    v->cstate = MV_IPC_CH_DISABLED;
  } else {
    v->st = v->src.st;
    char why[512], note[256];
    if (mv_rx_plan_legs(&rx->cfg, &v->st, &v->mask, why, sizeof(why), note, sizeof(note)) < 0) {
      v->cstate = MV_IPC_CH_FAILED;
      snprintf(v->reason, sizeof(v->reason), "%s", why);
      ret = -1;
    } else if (v->st.video.out_rate_hz <= 0) {
      v->cstate = MV_IPC_CH_FAILED;
      snprintf(v->reason, sizeof(v->reason), "出力レートが不正");
      ret = -1;
    } else {
      v->n_sp = mask_to_sp(v->mask, v->sp_leg);
      v->tp = rx->cfg.path_diff == 1 || (rx->cfg.path_diff < 0 && v->n_sp == 2);
      v->rtp_per_field = 90000.0 / v->st.video.out_rate_hz; /* 59.94 なら 1501.5 */
      v->field_ms = 1000.0 / v->st.video.out_rate_hz;
      video_ipc_format(&v->st.video, &v->ipc_fmt);
      if (note[0]) printf("%s: %s\n", v->label, note);
      if (video_open(v) < 0) {
        v->cstate = MV_IPC_CH_FAILED;
        ret = -1;
      } else {
        v->on = true;
        v->cstate = MV_IPC_CH_ACTIVE;
        sig_reset(&v->sig, v->n_sp, now_ns());
        /* 無効にしていた間の空白を、並び・周期の検査で飛びとして数えない */
        pthread_mutex_lock(&v->mu);
        v->s.have_last = false;
        pthread_mutex_unlock(&v->mu);
        if (rx->running) switch_begin(v, v->t_req);
        if (rx->running && video_start(v) < 0) {
          video_deactivate(v);
          v->cstate = MV_IPC_CH_FAILED;
          snprintf(v->reason, sizeof(v->reason), "映像スレッドを作れない");
          ret = -1;
        } else {
          ret = 0;
          /* 受信中に作ったセッションは、新しいスケジューラができたかもしれないので配置を出し直す */
          if (rx->running) rx->sch_report_at = now_ns() + NS_PER_S;
        }
      }
    }
  }
  video_publish_state(v);
  rx->status_dirty = true;
  if (v->cstate == MV_IPC_CH_ACTIVE)
    ev(rx, "%s: %s（%s、%s）", v->label, prev == MV_IPC_CH_ACTIVE ? "受信を再設定" : "受信を有効化",
       base_name(v->src.sdp_path), v->n_sp == 2 ? "A＋B（ST2022-7）" : (v->mask == 1 ? "A のみ" : "B のみ"));
  else if (v->cstate == MV_IPC_CH_REJECTED || v->cstate == MV_IPC_CH_FAILED)
    ev(rx, "%s: %s（%s）。他の系統の受信は続ける", v->label, mv_ipc_ch_state_ja(v->cstate), v->reason);
  else if (prev != v->cstate)
    ev(rx, "%s: %s", v->label, mv_ipc_ch_state_ja(v->cstate));
  return ret;
}

static void audio_publish_state(struct ach* a) {
  if (!a->ipc_on) return;
  struct mv_ipc_audio_format f;
  audio_ipc_format(a, &f);
  mv_ipc_audio_set_state(&a->ipc, a->cstate, a->cstate == MV_IPC_CH_ACTIVE ? &f : NULL,
                         a->src.configured ? base_name(a->src.sdp_path) : NULL,
                         (a->cstate == MV_IPC_CH_REJECTED || a->cstate == MV_IPC_CH_FAILED)
                             ? a->reason
                             : NULL);
  if (a->cstate == MV_IPC_CH_ACTIVE) mv_ipc_set_sig(&a->ipc, sig_to_ipc(a->sig.state));
}

static void audio_deactivate(struct ach* a) {
  audio_stop(a);
  if (a->h) {
    st30p_rx_free(a->h);
    a->h = NULL;
  }
  a->on = false;
  a->have_mtl = false;
  memset(&a->mtl, 0, sizeof(a->mtl));
  a->sig.state = MV_SIG_DISABLED;
}

static int audio_apply(struct ach* a) {
  struct mv_rx* rx = a->rx;
  const enum mv_ipc_ch_state prev = a->cstate;
  if (a->on) audio_deactivate(a);
  a->reason[0] = '\0';
  int ret = 1;
  if (!a->src.configured) {
    a->cstate = MV_IPC_CH_UNCONFIGURED;
  } else if (!a->src.accepted) {
    a->cstate = MV_IPC_CH_REJECTED;
    snprintf(a->reason, sizeof(a->reason), "%s", a->src.reason[0] ? a->src.reason : "SDP を受理できない");
  } else if (!a->src.enabled) {
    a->cstate = MV_IPC_CH_DISABLED;
  } else {
    a->st = a->src.st;
    char why[512], note[256];
    if (mv_rx_plan_legs(&rx->cfg, &a->st, &a->mask, why, sizeof(why), note, sizeof(note)) < 0) {
      a->cstate = MV_IPC_CH_FAILED;
      snprintf(a->reason, sizeof(a->reason), "%s", why);
      ret = -1;
    } else {
      a->n_sp = mask_to_sp(a->mask, a->sp_leg);
      a->ptime_us = a->st.audio.ptime_us;
      /* 作り直しの候補: SDP の値を先頭に、MTL が扱う ptime を実機で多い順に（IF-AUD-04） */
      static const uint32_t order[] = {125, 1000, 250, 333, 4000};
      a->n_cand = 0;
      a->cand_idx = 0;
      a->fallback_exhausted = a->fallback_reported = false;
      a->cand[a->n_cand++] = a->ptime_us;
      for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++)
        if (order[i] != a->ptime_us) a->cand[a->n_cand++] = order[i];
      if (note[0]) printf("音声: %s\n", note);
      if (audio_open(a) < 0) {
        a->cstate = MV_IPC_CH_FAILED;
        ret = -1;
      } else {
        a->on = true;
        a->cstate = MV_IPC_CH_ACTIVE;
        sig_reset(&a->sig, a->n_sp, now_ns());
        if (rx->running && audio_start(a) < 0) {
          audio_deactivate(a);
          a->cstate = MV_IPC_CH_FAILED;
          snprintf(a->reason, sizeof(a->reason), "音声スレッドを作れない");
          ret = -1;
        } else {
          ret = 0;
          if (rx->running) rx->sch_report_at = now_ns() + NS_PER_S;
        }
      }
    }
  }
  audio_publish_state(a);
  rx->status_dirty = true;
  if (a->cstate == MV_IPC_CH_ACTIVE)
    ev(rx, "音声: %s（%s、%s）", prev == MV_IPC_CH_ACTIVE ? "受信を再設定" : "受信を有効化",
       base_name(a->src.sdp_path), a->n_sp == 2 ? "A＋B（ST2022-7）" : (a->mask == 1 ? "A のみ" : "B のみ"));
  else if (a->cstate == MV_IPC_CH_REJECTED || a->cstate == MV_IPC_CH_FAILED)
    ev(rx, "音声: %s（%s）。映像の受信は続ける", mv_ipc_ch_state_ja(a->cstate), a->reason);
  else if (prev != a->cstate)
    ev(rx, "音声: %s", mv_ipc_ch_state_ja(a->cstate));
  return ret;
}

/* ------------------------------------------------------------------------- */
/* 操作の受け付け（監視スレッドだけが呼ぶ）                                     */
/* ------------------------------------------------------------------------- */
/* 今の時刻を ISO 8601 で書く（状態 JSON 用） */
static void iso_now(char* buf, size_t len) {
  const time_t tt = time(NULL);
  struct tm tmv;
  buf[0] = '\0';
  if (localtime_r(&tt, &tmv)) strftime(buf, len, "%Y-%m-%dT%H:%M:%S%z", &tmv);
}

/* 素材 src を、有効／無効を enabled として系統 ch に設定してよいかを判定する。受信には触れない */
static enum mv_admit_action admit(const struct mv_rx* rx, int ch, const struct mv_rx_source* src,
                                  bool enabled, enum mv_admit_kind* kind, char* why, size_t whylen) {
  struct mv_admit_ch cur[MV_VIDEO_CH_MAX];
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++)
    cur[c] = (struct mv_admit_ch){.state = rx->v[c].cstate, .st = &rx->v[c].st};
  struct mv_admit_req req = {.configured = src->configured,
                             .enabled = enabled,
                             .accepted = src->accepted,
                             .sdp_reason = src->reason,
                             .st = &src->st};
  char legs[512], note[256];
  int mask;
  if (src->configured && src->accepted &&
      mv_rx_plan_legs(&rx->cfg, &src->st, &mask, legs, sizeof(legs), note, sizeof(note)) < 0)
    req.legs_reason = legs;
  const enum mv_ipc_ch_state prev = ch == MV_AUDIO_CH ? rx->a.cstate : rx->v[ch - 1].cstate;
  return mv_admit_decide(cur, ch, prev, &req, kind, why, whylen);
}

/* 拒否した操作を記録する。action が SHOW_REJECTED なら、系統の状態も「SDP 拒否」にする */
static void reject(struct mv_rx* rx, int ch, bool is_enable, enum mv_admit_action action,
                   enum mv_admit_kind kind, const char* why, const char* sdp_path) {
  const bool audio = ch == MV_AUDIO_CH;
  struct vch* v = audio ? NULL : &rx->v[ch - 1];
  struct reject_rec* r = audio ? &rx->a.rej : &v->rej;
  const char* label = audio ? "音声" : v->label;
  r->count++;
  r->t = now_ns();
  iso_now(r->at, sizeof(r->at));
  r->is_enable = is_enable;
  r->kind = kind;
  snprintf(r->reason, sizeof(r->reason), "%s", why);
  snprintf(r->sdp_path, sizeof(r->sdp_path), "%s", sdp_path);
  rx->status_dirty = true;
  if (action == MV_ADMIT_SHOW_REJECTED) {
    if (audio) {
      rx->a.cstate = MV_IPC_CH_REJECTED;
      snprintf(rx->a.reason, sizeof(rx->a.reason), "%s", why);
      audio_publish_state(&rx->a);
    } else {
      v->cstate = MV_IPC_CH_REJECTED;
      snprintf(v->reason, sizeof(v->reason), "%s", why);
      video_publish_state(v);
    }
    ev(rx, "%s: %s（%s）← %s。他の系統の受信は続ける", label, mv_ipc_ch_state_ja(MV_IPC_CH_REJECTED), why,
       base_name(sdp_path));
    return;
  }
  const bool active = (audio ? rx->a.cstate : v->cstate) == MV_IPC_CH_ACTIVE;
  ev(rx, "%s: %sを拒否した（%s）← %s。%s", label, is_enable ? "有効化" : "素材の設定", why,
     base_name(sdp_path), active ? "それまでの受信を続ける" : "Leave のままとする");
}

/* 受信中に受け付けた操作の、最初の 1 枚までの時間を測り始める（映像スレッドは止まっている） */
static void switch_begin(struct vch* v, uint64_t t_req) {
  pthread_mutex_lock(&v->mu);
  if (v->n_sw < MV_SWITCH_LOG_MAX) {
    struct switch_rec* w = &v->sw[v->n_sw++];
    *w = (struct switch_rec){.t_req = t_req, .first_ms = -1, .complete_ms = -1};
    snprintf(w->sdp, sizeof(w->sdp), "%s", base_name(v->src.sdp_path));
  }
  pthread_mutex_unlock(&v->mu);
}

static enum mv_rx_ret apply_result(struct mv_rx* rx, int ch, int ret, char* why, size_t whylen) {
  const char* reason = ch == MV_AUDIO_CH ? rx->a.reason : rx->v[ch - 1].reason;
  if (ret < 0 && why && whylen) snprintf(why, whylen, "%s", reason);
  return ret < 0 ? MV_RX_FAILED : (ret == 0 ? MV_RX_OK : MV_RX_INACTIVE);
}

/* 判定 → 拒否の記録、または反映。src は新しい素材、または（有効／無効の切り替えなら）今の素材 */
static enum mv_rx_ret operate(struct mv_rx* rx, int ch, const struct mv_rx_source* src, bool enabled,
                              bool is_enable, char* why, size_t whylen) {
  const uint64_t t_req = now_ns();
  enum mv_admit_kind kind = MV_ADMIT_NONE;
  char msg[MV_REASON_LEN] = "";
  enum mv_admit_action action = MV_ADMIT_APPLY;
  if (why && whylen) why[0] = '\0';
  /* 無効にする操作は判定しない（いつでもできる） */
  if (!is_enable || enabled) action = admit(rx, ch, src, enabled, &kind, msg, sizeof(msg));
  struct mv_rx_source* cur = ch == MV_AUDIO_CH ? &rx->a.src : &rx->v[ch - 1].src;
  if (action == MV_ADMIT_KEEP) {
    reject(rx, ch, is_enable, action, kind, msg, src->sdp_path);
    if (why && whylen) snprintf(why, whylen, "%s", msg);
    return MV_RX_REJECTED;
  }
  if (cur != src) *cur = *src;
  cur->enabled = enabled;
  if (action == MV_ADMIT_SHOW_REJECTED) {
    reject(rx, ch, is_enable, action, kind, msg, cur->sdp_path);
    if (why && whylen) snprintf(why, whylen, "%s", msg);
    return MV_RX_REJECTED;
  }
  if (ch == MV_AUDIO_CH) return apply_result(rx, ch, audio_apply(&rx->a), why, whylen);
  rx->v[ch - 1].t_req = t_req;
  return apply_result(rx, ch, video_apply(&rx->v[ch - 1]), why, whylen);
}

enum mv_rx_ret mv_rx_set_source(struct mv_rx* rx, int ch, const struct mv_rx_source* src, char* why,
                                size_t whylen) {
  if (ch < 0 || ch > MV_VIDEO_CH_MAX) {
    if (why && whylen) snprintf(why, whylen, "系統番号 %d は不正", ch);
    return MV_RX_FAILED;
  }
  return operate(rx, ch, src, src->enabled, false, why, whylen);
}

enum mv_rx_ret mv_rx_set_enabled(struct mv_rx* rx, int ch, bool on, char* why, size_t whylen) {
  if (ch < 0 || ch > MV_VIDEO_CH_MAX) {
    if (why && whylen) snprintf(why, whylen, "系統番号 %d は不正", ch);
    return MV_RX_FAILED;
  }
  return operate(rx, ch, ch == MV_AUDIO_CH ? &rx->a.src : &rx->v[ch - 1].src, on, true, why, whylen);
}

static int schedule_add(struct mv_rx* rx, double at_s, int ch, bool enable, struct mv_rx_source* src) {
  if (rx->n_sched >= MV_SCHED_MAX || ch < 0 || ch > MV_VIDEO_CH_MAX || !(at_s >= 0)) return -1;
  rx->sched[rx->n_sched++] = (struct sched_item){at_s, ch, enable, false, src};
  return 0;
}

int mv_rx_schedule(struct mv_rx* rx, double at_s, int ch, bool enable) {
  return schedule_add(rx, at_s, ch, enable, NULL);
}

int mv_rx_schedule_source(struct mv_rx* rx, double at_s, int ch, const struct mv_rx_source* src) {
  struct mv_rx_source* s = malloc(sizeof(*s));
  if (!s) return -1;
  *s = *src;
  if (schedule_add(rx, at_s, ch, true, s) == 0) return 0;
  free(s);
  return -1;
}

/* ------------------------------------------------------------------------- */
/* 監視                                                                        */
/* ------------------------------------------------------------------------- */
static void poll_streams(struct mv_rx* rx, uint64_t now) {
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    struct vch* v = &rx->v[c];
    if (!v->on || !v->h) continue;
    struct st20_rx_user_stats s;
    memset(&s, 0, sizeof(s));
    if (st20p_rx_get_session_stats(v->h, &s) < 0) continue;
    v->mtl = s;
    v->have_mtl = true;
    for (int i = 0; i < v->n_sp; i++)
      sig_leg_update(rx, v->label, &v->sig, i, v->sp_leg[i], s.common.port[i].packets,
                     s.common.port[i].err_packets, now);
    if (sig_stream_update(rx, v->label, &v->sig, v->n_sp, now)) {
      if (v->ipc_on) mv_ipc_set_sig(&v->ipc, sig_to_ipc(v->sig.state));
      rx->status_dirty = true;
    }
  }
  struct ach* a = &rx->a;
  if (a->on && a->h) {
    struct st30_rx_user_stats s;
    memset(&s, 0, sizeof(s));
    if (st30p_rx_get_session_stats(a->h, &s) >= 0) {
      a->mtl = s;
      a->have_mtl = true;
      for (int i = 0; i < a->n_sp; i++)
        sig_leg_update(rx, "音声", &a->sig, i, a->sp_leg[i], s.common.port[i].packets,
                       s.common.port[i].err_packets, now);
      if (sig_stream_update(rx, "音声", &a->sig, a->n_sp, now)) {
        if (a->ipc_on) mv_ipc_set_sig(&a->ipc, sig_to_ipc(a->sig.state));
        rx->status_dirty = true;
      }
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
  struct ach* a = &rx->a;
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
  audio_stop(a);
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
  if (audio_open(a) < 0 || audio_start(a) < 0) {
    ev(rx, "音声: セッションの作り直しに失敗した。音声の受信を止める（映像は続ける）");
    if (a->h) {
      st30p_rx_free(a->h);
      a->h = NULL;
    }
    a->on = false;
    a->cstate = MV_IPC_CH_FAILED;
    snprintf(a->reason, sizeof(a->reason), "ptime=%u µs でのセッションの作り直しに失敗", to);
    a->sig.state = MV_SIG_DISABLED;
  }
  audio_publish_state(a); /* 受信に使う ptime が変わった */
  rx->status_dirty = true;
}

/* 切り替えの後、最初の 1 枚が届いたらログに出す */
static void report_switch(struct mv_rx* rx) {
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    struct vch* v = &rx->v[c];
    struct switch_rec w = {0};
    pthread_mutex_lock(&v->mu);
    const bool done = v->n_sw && !v->sw[v->n_sw - 1].reported && v->sw[v->n_sw - 1].complete_ms >= 0;
    if (done) {
      v->sw[v->n_sw - 1].reported = true;
      w = v->sw[v->n_sw - 1];
    }
    pthread_mutex_unlock(&v->mu);
    if (done)
      ev(rx, "%s: 指示から最初の 1 枚まで %.1f ms、欠けのない最初の 1 枚まで %.1f ms（%s。目標 1 秒以内、FR-SRC-18）",
         v->label, w.first_ms, w.complete_ms, w.sdp);
  }
}

static void run_schedule(struct mv_rx* rx, uint64_t now) {
  const double el = rel_s(rx, now);
  for (int i = 0; i < rx->n_sched; i++) {
    struct sched_item* s = &rx->sched[i];
    if (s->done || el < s->at_s) continue;
    s->done = true;
    char who[32];
    if (s->ch)
      snprintf(who, sizeof(who), "映像 系統%d", s->ch);
    else
      snprintf(who, sizeof(who), "音声");
    if (s->src) {
      ev(rx, "予定: %s の素材を %s に切り替える（検証用の --switch-at）", who, base_name(s->src->sdp_path));
      mv_rx_set_source(rx, s->ch, s->src, NULL, 0);
    } else {
      ev(rx, "予定: %s を%sにする（検証用の --%s-at）", who, s->enable ? "有効" : "無効",
         s->enable ? "enable" : "disable");
      mv_rx_set_enabled(rx, s->ch, s->enable, NULL, 0);
    }
  }
}

/* ------------------------------------------------------------------------- */
/* 統計の出力（JSON Lines の履歴と画面。FR-GUI-15 の素地）                      */
/* ------------------------------------------------------------------------- */
struct pd_view {
  bool ok, within;
  double avg, min, max, a_pct, b_pct;
  uint64_t n;
  const char* reason;
};

static void pd_eval(const struct vch* v, const struct pd_acc* p, struct pd_view* o) {
  memset(o, 0, sizeof(*o));
  if (v->n_sp < 2)
    o->reason = "1 系統のみ受信";
  else if (!v->tp)
    o->reason = "タイミングパーサ無効";
  else if (!p->n)
    o->reason = "この区間に両系の有効な計測値が無い";
  if (o->reason) return;
  o->ok = true;
  o->n = p->n;
  o->avg = p->sum / (double)p->n / 1e6;
  o->min = (double)p->min / 1e6;
  o->max = (double)p->max / 1e6;
  const double worst = (-o->min > o->max) ? -o->min : o->max;
  o->within = worst < v->field_ms;
  o->a_pct = 100.0 * (double)p->a_first / (double)p->n;
  o->b_pct = 100.0 * (double)p->b_first / (double)p->n;
}

static void json_path_diff(FILE* j, const struct vch* v, const struct pd_view* pd) {
  if (pd->ok)
    fprintf(j,
            "\"path_diff\":{\"available\":true,\"avg_ms\":%.4f,\"min_ms\":%.4f,\"max_ms\":%.4f,"
            "\"n\":%" PRIu64 ",\"within_tolerance\":%s,\"tolerance_ms\":%.3f,\"provisional\":true},"
            "\"adoption\":{\"available\":true,\"basis\":\"path_diff_sign\",\"a_first_pct\":%.1f,"
            "\"b_first_pct\":%.1f}",
            pd->avg, pd->min, pd->max, pd->n, pd->within ? "true" : "false", v->field_ms, pd->a_pct,
            pd->b_pct);
  else {
    fprintf(j, "\"path_diff\":{\"available\":false,\"reason\":");
    json_str(j, pd->reason);
    fprintf(j, "},\"adoption\":{\"available\":false,\"reason\":");
    json_str(j, pd->reason);
    fprintf(j, "}");
  }
}

static void dump_video(struct mv_rx* rx, struct vch* v, uint64_t now) {
  pthread_mutex_lock(&v->mu);
  struct vstats s = v->s;
  memset(&v->s.pd_dump, 0, sizeof(v->s.pd_dump));
  pthread_mutex_unlock(&v->mu);
  const struct st20_rx_user_stats* m = &v->mtl;
  const double t = rel_s(rx, now);
  const double dt = v->dump_prev_t ? (double)(now - v->dump_prev_t) / 1e9 : 0;
  const double rate = dt > 0 ? (double)(s.fields - v->dump_prev_fields) / dt : 0;
  v->dump_prev_t = now;
  v->dump_prev_fields = s.fields;

  struct pd_view pd;
  pd_eval(v, &s.pd_dump, &pd);
  char pds[320];
  if (!pd.ok)
    snprintf(pds, sizeof(pds), "経路差 取得不可（%s）", pd.reason);
  else
    snprintf(pds, sizeof(pds),
             "経路差 B−A 平均 %+.3f ms（最小 %+.3f／最大 %+.3f、%" PRIu64
             " 件）→ %s（暫定基準 ±%.2f ms＝1 フィールド時間）／A先着 %.0f%%",
             pd.avg, pd.min, pd.max, pd.n,
             pd.within ? "許容範囲内" : "許容範囲外：冗長が機能しない可能性", v->field_ms, pd.a_pct);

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
  printf("[%9.3f] %s %s（%s） フィールド %" PRIu64 "（%.2f/s、第1 %" PRIu64 "／第2 %" PRIu64
         "、欠け %" PRIu64 "）共有メモリ %" PRIu64 " 枚（複写 平均 %.3f ms）\n"
         "            損失 %s補完後=%" PRIu64 "（重複除去 %" PRIu64 "）／%s\n",
         t, v->label, mv_sig_name(v->sig.state), legs, s.fields, rate, s.first, s.second,
         s.incomplete, s.ipc_published,
         s.ipc_published ? (double)s.copy_ns_sum / (double)s.ipc_published / 1e6 : 0.0, loss,
         m->common.stat_pkts_unrecovered, m->common.stat_pkts_redundant, pds);

  if (rx->json) {
    FILE* j = rx->json;
    fprintf(j, "{\"t\":%.3f,\"type\":\"video\",\"channel\":%d,\"state\":\"%s\",\"legs\":{", t, v->ch,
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
            ",\"frames_dropped_app\":%" PRIu64 ",\"slot_get_frame_fail\":%" PRIu64 "},"
            "\"ipc\":{\"published\":%" PRIu64 ",\"copy_ms_avg\":%.4f,\"copy_ms_max\":%.4f},",
            s.fields, s.first, s.second, s.incomplete, rate, s.lines_max, s.hfull_max,
            m->common.stat_pkts_received, m->common.stat_pkts_unrecovered,
            m->common.stat_pkts_redundant, m->stat_frames_incomplete,
            m->common.stat_frames_corrupted, m->common.stat_frames_dropped,
            m->stat_slot_get_frame_fail, s.ipc_published,
            s.ipc_published ? (double)s.copy_ns_sum / (double)s.ipc_published / 1e6 : 0.0,
            (double)s.copy_ns_max / 1e6);
    json_path_diff(j, v, &pd);
    fprintf(j, "}\n");
    fflush(j);
  }
}

/* 採用割合（音声）: MTL の port[].frames は「そのポートにフレームの最初のパケットが先に届いた回数」 */
static bool audio_adoption(const struct ach* a, double* a_pct, const char** reason) {
  if (a->n_sp != 2) {
    *reason = "1 系統のみ受信";
    return false;
  }
  const uint64_t fa = a->mtl.common.port[0].frames, fb = a->mtl.common.port[1].frames;
  if (!(fa + fb)) {
    *reason = "フレーム未着";
    return false;
  }
  *a_pct = 100.0 * (double)fa / (double)(fa + fb);
  return true;
}

static void dump_audio(struct mv_rx* rx, uint64_t now) {
  struct ach* a = &rx->a;
  pthread_mutex_lock(&a->mu);
  struct astats s = a->s;
  pthread_mutex_unlock(&a->mu);
  const struct st30_rx_user_stats* m = &a->mtl;
  const double t = rel_s(rx, now);
  const double dt = a->dump_prev_t ? (double)(now - a->dump_prev_t) / 1e9 : 0;
  const double rate = dt > 0 ? (double)(s.frames - a->dump_prev_frames) / dt : 0;
  a->dump_prev_t = now;
  a->dump_prev_frames = s.frames;

  double a_pct = 0;
  const char* ad_reason = NULL;
  const bool ad_ok = audio_adoption(a, &a_pct, &ad_reason);
  char adopt[160];
  if (ad_ok)
    snprintf(adopt, sizeof(adopt), "A先着 %.0f%%（フレームの最初のパケット）", a_pct);
  else
    snprintf(adopt, sizeof(adopt), "採用割合 取得不可（%s）", ad_reason);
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
            ",\"frames_incomplete\":%" PRIu64 "},\"ipc\":{\"published\":%" PRIu64 "},"
            "\"path_diff\":{\"available\":false,\"reason\":"
            "\"st30p はポートごとの到着時刻を出さない\"},",
            s.frames, s.incomplete, rate, a->ptime_us, a->st.audio.channels,
            a->st.audio.use_channels, m->common.stat_pkts_received,
            m->common.stat_pkts_unrecovered, m->common.stat_pkts_redundant,
            a->len_mismatch_prev + m->stat_pkts_len_mismatch_dropped, m->stat_frames_incomplete,
            s.ipc_published);
    if (ad_ok)
      fprintf(j,
              "\"adoption\":{\"available\":true,\"basis\":\"frame_first_packet\",\"a_first_pct\":%.1f,"
              "\"b_first_pct\":%.1f}}\n",
              a_pct, 100.0 - a_pct);
    else {
      fprintf(j, "\"adoption\":{\"available\":false,\"reason\":");
      json_str(j, ad_reason);
      fprintf(j, "}}\n");
    }
    fflush(j);
  }
}

static void dump_all(struct mv_rx* rx, uint64_t now) {
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++)
    if (rx->v[c].on && rx->v[c].h) dump_video(rx, &rx->v[c], now);
  if (rx->a.on && rx->a.h) dump_audio(rx, now);
}

/* ------------------------------------------------------------------------- */
/* 状態の公開（現在値の JSON。ステップ4 の REST API、ステップ5 の WebGUI が読む）  */
/* ------------------------------------------------------------------------- */
/* ダッシュボードに出す状態（FR-GUI-11）。有効でなければ設定上の状態、有効なら受信状態 */
static const char* dash_key(enum mv_ipc_ch_state cs, enum mv_sig sig) {
  return cs == MV_IPC_CH_ACTIVE ? mv_sig_key(sig) : mv_ipc_ch_state_key(cs);
}
static const char* dash_ja(enum mv_ipc_ch_state cs, enum mv_sig sig) {
  return cs == MV_IPC_CH_ACTIVE ? mv_sig_name(sig) : mv_ipc_ch_state_ja(cs);
}

static void json_legs_sdp(FILE* j, const struct mv_stream* st) {
  fprintf(j, "\"legs\":{");
  for (int l = 0; l < st->n_legs && l < MV_LEG_MAX; l++) {
    const struct mv_stream_leg* L = &st->leg[l];
    char dst[20], src[20];
    mv_ip_str(L->dst_ip, dst, sizeof(dst));
    if (L->has_src)
      mv_ip_str(L->src_ip, src, sizeof(src));
    else
      src[0] = '\0';
    fprintf(j, "%s\"%s\":{\"dst\":\"%s\",\"udp_port\":%u,\"source\":", l ? "," : "", leg_key(l), dst,
            L->udp_port);
    if (L->has_src)
      json_str(j, src);
    else
      fprintf(j, "null");
    fprintf(j, ",\"multicast\":%s,\"mid\":", L->multicast ? "true" : "false");
    json_str(j, L->mid);
    fprintf(j, "}");
  }
  fprintf(j, "}");
}

/* 最後に拒否した操作。受信や Leave を続けているときも出す（state・reason は今の状態を表す） */
static void json_rejection(FILE* j, const struct mv_rx* rx, const struct reject_rec* r) {
  if (!r->count) {
    fprintf(j, ",\"last_rejection\":null");
    return;
  }
  fprintf(j, ",\"last_rejection\":{\"at\":\"%s\",\"t\":%.3f,\"operation\":\"%s\",\"kind\":\"%s\",\"reason\":",
          r->at, r->t > rx->t0 ? rel_s(rx, r->t) : 0.0, r->is_enable ? "enable" : "set_source",
          mv_admit_kind_key(r->kind));
  json_str(j, r->reason);
  fprintf(j, ",\"sdp_file\":");
  json_str(j, r->sdp_path);
  fprintf(j, ",\"count\":%" PRIu64 "}", r->count);
}

static void status_video(FILE* j, struct mv_rx* rx, struct vch* v, uint64_t now) {
  pthread_mutex_lock(&v->mu);
  struct vstats s = v->s;
  memset(&v->s.pd_status, 0, sizeof(v->s.pd_status));
  pthread_mutex_unlock(&v->mu);
  fprintf(j, "{\"channel\":%d,\"config_state\":\"%s\",\"config_state_ja\":", v->ch,
          mv_ipc_ch_state_key(v->cstate));
  json_str(j, mv_ipc_ch_state_ja(v->cstate));
  fprintf(j, ",\"enabled\":%s,\"state\":\"%s\",\"state_ja\":",
          v->src.configured && v->src.enabled ? "true" : "false", dash_key(v->cstate, v->sig.state));
  json_str(j, dash_ja(v->cstate, v->sig.state));
  fprintf(j, ",\"reason\":");
  if (v->reason[0])
    json_str(j, v->reason);
  else
    fprintf(j, "null");
  json_rejection(j, rx, &v->rej);
  fprintf(j, ",\"sdp\":");
  if (!v->src.configured) {
    fprintf(j, "null");
  } else {
    fprintf(j, "{\"file\":");
    json_str(j, v->src.sdp_path);
    fprintf(j, ",\"accepted\":%s", v->src.accepted ? "true" : "false");
    if (v->src.accepted) {
      const struct mv_video_format* f = &v->src.st.video;
      fprintf(j, ",\"session_name\":");
      json_str(j, v->src.st.session_name);
      fprintf(j,
              ",\"format\":{\"width\":%u,\"height\":%u,\"scan\":\"%s\",\"exactframerate\":\"%u/%u\","
              "\"output_rate_hz\":%.3f,\"field_lines\":%u,\"depth\":%u,\"sampling\":",
              f->width, f->height, f->interlace ? "interlace" : "progressive", f->rate_num,
              f->rate_den, f->out_rate_hz, f->field_height, f->depth);
      json_str(j, f->sampling);
      fprintf(j, ",\"pm\":\"%s\"},", mv_pm_name(f->pm));
      json_legs_sdp(j, &v->src.st);
    }
    fprintf(j, "}");
  }
  if (v->cstate != MV_IPC_CH_ACTIVE) {
    fprintf(j, ",\"receive\":null,\"path_diff\":{\"available\":false,\"reason\":\"受信していない\"},"
               "\"adoption\":{\"available\":false,\"reason\":\"受信していない\"}");
  } else {
    const struct st20_rx_user_stats* m = &v->mtl;
    fprintf(j, ",\"receive\":{\"legs_used\":[");
    for (int i = 0; i < v->n_sp; i++) fprintf(j, "%s\"%s\"", i ? "," : "", leg_key(v->sp_leg[i]));
    fprintf(j, "],\"legs\":{");
    for (int i = 0; i < v->n_sp; i++)
      fprintf(j,
              "%s\"%s\":{\"state\":\"%s\",\"packets\":%" PRIu64 ",\"lost_packets\":%" PRIu64
              ",\"err_packets\":%" PRIu64 ",\"reordered_packets\":%" PRIu64
              ",\"frames_partial\":%" PRIu64 "}",
              i ? "," : "", leg_key(v->sp_leg[i]), mv_sig_key(v->sig.leg[i].state),
              m->common.port[i].packets, m->common.port[i].lost_packets,
              m->common.port[i].err_packets, m->common.port[i].reordered_packets,
              m->frames_partial[i]);
    const double span = s.fields >= 2 ? (double)(s.t_last - s.t_first) / 1e9 : 0;
    fprintf(j,
            "},\"post_merge\":{\"pkts_received\":%" PRIu64 ",\"redundant\":%" PRIu64
            ",\"unrecovered\":%" PRIu64 ",\"frames_incomplete\":%" PRIu64 "},"
            "\"fields\":%" PRIu64 ",\"fields_incomplete\":%" PRIu64 ",\"rate_fps\":%.3f,"
            "\"last_field_age_ms\":",
            m->common.stat_pkts_received, m->common.stat_pkts_redundant,
            m->common.stat_pkts_unrecovered, m->stat_frames_incomplete, s.fields, s.incomplete,
            span > 0 ? (double)(s.fields - 1) / span : 0.0);
    if (s.fields)
      fprintf(j, "%.1f", now > s.t_last ? (double)(now - s.t_last) / 1e6 : 0.0);
    else
      fprintf(j, "null");
    fprintf(j, ",\"no_signal_events\":%" PRIu64 ",\"no_signal_last_delay_ms\":%" PRId64 "},",
            v->sig.nosig_events, v->sig.nosig_delay_ms);
    struct pd_view pd;
    pd_eval(v, &s.pd_status, &pd);
    json_path_diff(j, v, &pd);
  }
  fprintf(j, ",\"ipc\":{\"object\":");
  char name[MV_IPC_PREFIX_MAX + 16];
  if (v->ipc_on && mv_ipc_name(name, sizeof(name), rx->cfg.ipc_prefix, v->ch) == 0)
    json_str(j, name);
  else
    fprintf(j, "null");
  fprintf(j, ",\"published\":%" PRIu64 ",\"latest_seq\":%" PRIu64 ",\"copy_ms_avg\":%.4f,\"copy_ms_max\":%.4f}}",
          s.ipc_published, __atomic_load_n(&v->seq, __ATOMIC_RELAXED),
          s.ipc_published ? (double)s.copy_ns_sum / (double)s.ipc_published / 1e6 : 0.0,
          (double)s.copy_ns_max / 1e6);
}

static void status_audio(FILE* j, struct mv_rx* rx, uint64_t now) {
  struct ach* a = &rx->a;
  pthread_mutex_lock(&a->mu);
  struct astats s = a->s;
  pthread_mutex_unlock(&a->mu);
  fprintf(j, "{\"config_state\":\"%s\",\"config_state_ja\":", mv_ipc_ch_state_key(a->cstate));
  json_str(j, mv_ipc_ch_state_ja(a->cstate));
  fprintf(j, ",\"enabled\":%s,\"state\":\"%s\",\"state_ja\":",
          a->src.configured && a->src.enabled ? "true" : "false", dash_key(a->cstate, a->sig.state));
  json_str(j, dash_ja(a->cstate, a->sig.state));
  fprintf(j, ",\"reason\":");
  if (a->reason[0])
    json_str(j, a->reason);
  else
    fprintf(j, "null");
  json_rejection(j, rx, &a->rej);
  fprintf(j, ",\"sdp\":");
  if (!a->src.configured) {
    fprintf(j, "null");
  } else {
    fprintf(j, "{\"file\":");
    json_str(j, a->src.sdp_path);
    fprintf(j, ",\"accepted\":%s", a->src.accepted ? "true" : "false");
    if (a->src.accepted) {
      const struct mv_audio_format* f = &a->src.st.audio;
      fprintf(j, ",\"session_name\":");
      json_str(j, a->src.st.session_name);
      fprintf(j,
              ",\"format\":{\"bits\":%u,\"sample_rate\":%u,\"channels\":%u,\"channels_used\":%u,"
              "\"ptime_us\":%u,\"ptime_raw\":",
              f->bits, f->clock, f->channels, f->use_channels, f->ptime_us);
      if (f->ptime_given)
        json_str(j, f->ptime_raw);
      else
        fprintf(j, "null");
      fprintf(j, "},");
      json_legs_sdp(j, &a->src.st);
    }
    fprintf(j, "}");
  }
  if (a->cstate != MV_IPC_CH_ACTIVE) {
    fprintf(j, ",\"receive\":null");
  } else {
    const struct st30_rx_user_stats* m = &a->mtl;
    fprintf(j, ",\"receive\":{\"legs_used\":[");
    for (int i = 0; i < a->n_sp; i++) fprintf(j, "%s\"%s\"", i ? "," : "", leg_key(a->sp_leg[i]));
    fprintf(j, "],\"legs\":{");
    for (int i = 0; i < a->n_sp; i++)
      fprintf(j,
              "%s\"%s\":{\"state\":\"%s\",\"packets\":%" PRIu64 ",\"lost_packets\":%" PRIu64
              ",\"err_packets\":%" PRIu64 "}",
              i ? "," : "", leg_key(a->sp_leg[i]), mv_sig_key(a->sig.leg[i].state),
              m->common.port[i].packets, m->common.port[i].lost_packets,
              m->common.port[i].err_packets);
    fprintf(j,
            "},\"post_merge\":{\"pkts_received\":%" PRIu64 ",\"redundant\":%" PRIu64
            ",\"unrecovered\":%" PRIu64 ",\"len_mismatch\":%" PRIu64 "},\"frames\":%" PRIu64
            ",\"frames_incomplete\":%" PRIu64 ",\"ptime_us_used\":%u,\"ptime_fallbacks\":%d,"
            "\"last_block_age_ms\":",
            m->common.stat_pkts_received, m->common.stat_pkts_redundant,
            m->common.stat_pkts_unrecovered,
            a->len_mismatch_prev + m->stat_pkts_len_mismatch_dropped, s.frames, s.incomplete,
            a->ptime_us, a->fallbacks);
    if (s.frames)
      fprintf(j, "%.1f", now > s.t_last ? (double)(now - s.t_last) / 1e6 : 0.0);
    else
      fprintf(j, "null");
    fprintf(j, ",\"no_signal_events\":%" PRIu64 ",\"no_signal_last_delay_ms\":%" PRId64 "}",
            a->sig.nosig_events, a->sig.nosig_delay_ms);
  }
  double a_pct = 0;
  const char* ad_reason = a->cstate == MV_IPC_CH_ACTIVE ? NULL : "受信していない";
  const bool ad_ok = a->cstate == MV_IPC_CH_ACTIVE && audio_adoption(a, &a_pct, &ad_reason);
  fprintf(j, ",\"path_diff\":{\"available\":false,\"reason\":\"st30p はポートごとの到着時刻を出さない\"}");
  if (ad_ok)
    fprintf(j,
            ",\"adoption\":{\"available\":true,\"basis\":\"frame_first_packet\",\"a_first_pct\":%.1f,"
            "\"b_first_pct\":%.1f}",
            a_pct, 100.0 - a_pct);
  else {
    fprintf(j, ",\"adoption\":{\"available\":false,\"reason\":");
    json_str(j, ad_reason);
    fprintf(j, "}");
  }
  fprintf(j, ",\"ipc\":{\"object\":");
  char name[MV_IPC_PREFIX_MAX + 16];
  if (a->ipc_on && mv_ipc_name(name, sizeof(name), rx->cfg.ipc_prefix, 0) == 0)
    json_str(j, name);
  else
    fprintf(j, "null");
  fprintf(j, ",\"published\":%" PRIu64 "}}", s.ipc_published);
}

/* 一時ファイルに書いてから rename で置き換える（読み手が書きかけを読むことはない） */
static void write_status(struct mv_rx* rx, uint64_t now, bool running) {
  if (!rx->cfg.status_json[0]) return;
  char tmp[MV_PATH_LEN + 32];
  snprintf(tmp, sizeof(tmp), "%s.tmp.%d", rx->cfg.status_json, (int)getpid());
  FILE* j = fopen(tmp, "w");
  if (!j) {
    if (!rx->status_errors++)
      fprintf(stderr, "状態の JSON を書けません: %s（%s）\n", tmp, strerror(errno));
    return;
  }
  char ts[64];
  iso_now(ts, sizeof(ts));
  fprintf(j,
          "{\"schema\":\"multiviewer.receiver.status\",\"version\":1,\"running\":%s,\"pid\":%d,"
          "\"epoch\":\"%016" PRIx64 "\",\"updated_at\":\"%s\",\"updated_mono_ns\":%" PRIu64
          ",\"uptime_s\":%.3f,\"no_signal_ms\":%d,\"ipc\":{\"enabled\":%s,\"prefix\":",
          running ? "true" : "false", (int)getpid(), rx->epoch, ts, now, rel_s(rx, now),
          rx->cfg.no_signal_ms, rx->cfg.ipc ? "true" : "false");
  json_str(j, rx->cfg.ipc_prefix);
  fprintf(j, ",\"video_slots\":%d,\"audio_slots\":%d},\"video\":[", MV_IPC_VIDEO_SLOTS,
          MV_IPC_AUDIO_SLOTS);
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    if (c) fputc(',', j);
    status_video(j, rx, &rx->v[c], now);
  }
  fprintf(j, "],\"audio\":");
  status_audio(j, rx, now);
  fprintf(j, "}\n");
  const bool bad = ferror(j) != 0;
  if (fclose(j) != 0 || bad || rename(tmp, rx->cfg.status_json) != 0) {
    if (!rx->status_errors++)
      fprintf(stderr, "状態の JSON を置き換えられません: %s（%s）\n", rx->cfg.status_json,
              strerror(errno));
    unlink(tmp);
    return;
  }
  rx->status_writes++;
}

/* ------------------------------------------------------------------------- */
/* 終了時の key=value（検証スクリプトが読む）                                   */
/* ------------------------------------------------------------------------- */
static void summary_rejection(FILE* f, const char* k, const struct reject_rec* r) {
  fprintf(f, "%s.rejections=%" PRIu64 "\n", k, r->count);
  if (r->count)
    fprintf(f, "%s.last_rejection.kind=%s\n%s.last_rejection.reason=%s\n", k, mv_admit_kind_key(r->kind),
            k, r->reason);
}

static void summary_video(FILE* f, struct vch* v) {
  char k[16]; /* キーの接頭辞 videoN（N は系統番号。FR-VID-06） */
  snprintf(k, sizeof(k), "video%d", v->ch);
  fprintf(f, "%s.channel=%d\n%s.config_state=%s\n", k, v->ch, k, mv_ipc_ch_state_key(v->cstate));
  fprintf(f, "%s.enabled=%d\n", k, v->src.configured && v->src.enabled ? 1 : 0);
  if (v->src.configured) {
    fprintf(f, "%s.sdp=%s\n", k, v->src.sdp_path);
    if (v->src.accepted)
      for (int l = 0; l < v->src.st.n_legs && l < MV_LEG_MAX; l++)
        fprintf(f, "%s.sdp.%s.udp_port=%u\n", k, leg_key(l), v->src.st.leg[l].udp_port);
  }
  if (v->reason[0]) fprintf(f, "%s.reason=%s\n", k, v->reason);
  summary_rejection(f, k, &v->rej);
  fprintf(f, "%s.sessions=%d\n", k, v->sessions);
  if (!v->sessions) return;
  pthread_mutex_lock(&v->mu);
  struct vstats s = v->s;
  pthread_mutex_unlock(&v->mu);
  const struct st20_rx_user_stats* m = &v->mtl;
  const double span = s.fields >= 2 ? (double)(s.t_last - s.t_first) / 1e9 : 0;
  fprintf(f, "%s.legs_used=%d\n", k, v->n_sp);
  fprintf(f, "%s.fields=%" PRIu64 "\n%s.fields_first=%" PRIu64 "\n%s.fields_second=%" PRIu64 "\n", k,
          s.fields, k, s.first, k, s.second);
  fprintf(f,
          "%s.incomplete=%" PRIu64 "\n%s.parity_errors=%" PRIu64 "\n%s.rtp_grid_errors=%" PRIu64
          "\n%s.rtp_skipped_fields=%" PRIu64 "\n%s.rtp_jumps=%" PRIu64 "\n%s.size_errors=%" PRIu64 "\n",
          k, s.incomplete, k, s.parity_err, k, s.grid_err, k, s.skipped, k, s.jumps, k, s.size_err);
  fprintf(f, "%s.field_lines_min=%u\n%s.field_lines_max=%u\n%s.height_full_min=%u\n%s.height_full_max=%u\n",
          k, s.lines_min, k, s.lines_max, k, s.hfull_min, k, s.hfull_max);
  fprintf(f, "%s.linesize=%zu\n%s.data_size=%zu\n", k, s.linesize, k, s.data_size);
  fprintf(f, "%s.receive_seconds=%.3f\n%s.rate_fps=%.3f\n", k, span, k,
          span > 0 ? (double)(s.fields - 1) / span : 0.0);
  fprintf(f, "%s.expected_rate=%.3f\n", k, v->st.video.out_rate_hz);
  fprintf(f, "%s.state_final=%s\n%s.no_signal_events=%" PRIu64 "\n%s.no_signal_delay_ms=%" PRId64 "\n",
          k, v->cstate == MV_IPC_CH_ACTIVE ? mv_sig_key(v->sig.state) : mv_ipc_ch_state_key(v->cstate),
          k, v->sig.nosig_events, k, v->sig.nosig_delay_ms);
  fprintf(f,
          "%s.mtl.pkts_received=%" PRIu64 "\n%s.mtl.redundant=%" PRIu64 "\n%s.mtl.unrecovered=%" PRIu64
          "\n%s.mtl.frames_incomplete=%" PRIu64 "\n%s.mtl.frames_dropped_app=%" PRIu64
          "\n%s.mtl.slot_get_frame_fail=%" PRIu64 "\n",
          k, m->common.stat_pkts_received, k, m->common.stat_pkts_redundant, k,
          m->common.stat_pkts_unrecovered, k, m->stat_frames_incomplete, k,
          m->common.stat_frames_dropped, k, m->stat_slot_get_frame_fail);
  for (int i = 0; i < v->n_sp; i++)
    fprintf(f, "%s.mtl.%s.packets=%" PRIu64 "\n%s.mtl.%s.lost=%" PRIu64 "\n%s.mtl.%s.err=%" PRIu64 "\n",
            k, leg_key(v->sp_leg[i]), m->common.port[i].packets, k, leg_key(v->sp_leg[i]),
            m->common.port[i].lost_packets, k, leg_key(v->sp_leg[i]), m->common.port[i].err_packets);
  if (s.pd_all.n)
    fprintf(f, "%s.path_diff=available\n%s.path_diff_avg_ms=%.4f\n%s.path_diff_min_ms=%.4f\n%s.path_diff_max_ms=%.4f\n",
            k, k, s.pd_all.sum / (double)s.pd_all.n / 1e6, k, (double)s.pd_all.min / 1e6, k,
            (double)s.pd_all.max / 1e6);
  else
    fprintf(f, "%s.path_diff=unavailable\n", k);
  fprintf(f, "%s.ipc.published=%" PRIu64 "\n%s.ipc.oversize=%" PRIu64 "\n%s.ipc.copy_ms_avg=%.4f\n%s.ipc.copy_ms_max=%.4f\n",
          k, s.ipc_published, k, s.ipc_oversize, k,
          s.ipc_published ? (double)s.copy_ns_sum / (double)s.ipc_published / 1e6 : 0.0, k,
          (double)s.copy_ns_max / 1e6);
  fprintf(f, "%s.mtl.sch=%d\n%s.mtl.quota_mbs=%d\n", k, v->mtl_sch, k, v->mtl_quota_mbs);
  /* 受信中の切り替え・有効化ごとの、指示から最初の 1 枚までの時間（FR-SRC-18） */
  fprintf(f, "%s.switches=%d\n", k, v->n_sw);
  for (int i = 0; i < v->n_sw; i++)
    fprintf(f, "%s.switch%d.sdp=%s\n%s.switch%d.first_ms=%.1f\n%s.switch%d.complete_ms=%.1f\n", k, i + 1,
            v->sw[i].sdp, k, i + 1, v->sw[i].first_ms, k, i + 1, v->sw[i].complete_ms);
}

static void summary_audio(FILE* f, struct ach* a) {
  fprintf(f, "audio.config_state=%s\n", mv_ipc_ch_state_key(a->cstate));
  fprintf(f, "audio.enabled=%d\n", a->src.configured && a->src.enabled ? 1 : 0);
  if (a->src.configured) fprintf(f, "audio.sdp=%s\n", a->src.sdp_path);
  if (a->reason[0]) fprintf(f, "audio.reason=%s\n", a->reason);
  summary_rejection(f, "audio", &a->rej);
  fprintf(f, "audio.sessions=%d\n", a->sessions);
  if (!a->sessions) return;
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
          a->cstate == MV_IPC_CH_ACTIVE ? mv_sig_key(a->sig.state) : mv_ipc_ch_state_key(a->cstate),
          a->sig.nosig_events, a->sig.nosig_delay_ms);
  fprintf(f, "audio.mtl.pkts_received=%" PRIu64 "\naudio.mtl.redundant=%" PRIu64 "\naudio.mtl.unrecovered=%" PRIu64 "\n",
          m->common.stat_pkts_received, m->common.stat_pkts_redundant,
          m->common.stat_pkts_unrecovered);
  for (int i = 0; i < a->n_sp; i++)
    fprintf(f, "audio.mtl.%s.packets=%" PRIu64 "\naudio.mtl.%s.lost=%" PRIu64 "\naudio.mtl.%s.err=%" PRIu64 "\n",
            leg_key(a->sp_leg[i]), m->common.port[i].packets, leg_key(a->sp_leg[i]),
            m->common.port[i].lost_packets, leg_key(a->sp_leg[i]), m->common.port[i].err_packets);
  fprintf(f, "audio.path_diff=unavailable\n");
  fprintf(f, "audio.ipc.published=%" PRIu64 "\naudio.ipc.split_blocks=%" PRIu64 "\n", s.ipc_published,
          s.ipc_split);
  fprintf(f, "audio.mtl.quota_mbs=%d\n", a->mtl_quota_mbs);
}

/* MTL のスケジューラ（ステップ1c）。スケジューラのスレッドは MTL の後片付けまで残るため、
 * 終了時（セッションを解放する前）に読み直す */
static void summary_sch(FILE* f, struct mv_rx* rx) {
  fprintf(f,
          "mtl.data_quota_mbs_per_sch=%u\nmtl.quota_limit_mbs=%u\nmtl.lcores=%s\nmtl.affinity_before_init=%s\n"
          "mtl.affinity_after_init=%s\n",
          rx->cfg.data_quota_mbs_per_sch, rx->quota_limit_mbs, rx->cfg.lcores, rx->affinity,
          rx->affinity_after);
  if (!rx->mt) return;
  struct mtl_var_info vi;
  memset(&vi, 0, sizeof(vi));
  if (mtl_get_var_info(rx->mt, &vi) == 0)
    fprintf(f, "mtl.sch_cnt=%d\nmtl.lcore_cnt=%d\n", (int)vi.sch_cnt, (int)vi.lcore_cnt);
  struct mv_sch_thread t[MV_SCH_THREADS_MAX];
  const int n = mv_sch_threads(t, MV_SCH_THREADS_MAX);
  fprintf(f, "mtl.sch_threads=%d\n", n);
  for (int i = 0; i < n; i++)
    fprintf(f, "mtl.sch%d.tid=%d\nmtl.sch%d.cpus_allowed=%s\nmtl.sch%d.last_cpu=%d\n", t[i].sch, t[i].tid,
            t[i].sch, t[i].allowed, t[i].sch, t[i].last_cpu);
}

static void write_summary(struct mv_rx* rx) {
  if (!rx->cfg.summary[0]) return;
  FILE* f = fopen(rx->cfg.summary, "w");
  if (!f) {
    fprintf(stderr, "summary を書けません: %s\n", rx->cfg.summary);
    return;
  }
  fprintf(f, "receiver.result=%d\n", mv_rx_result(rx));
  fprintf(f, "ipc.enabled=%d\nipc.prefix=%s\nipc.epoch=%016" PRIx64 "\n", rx->cfg.ipc ? 1 : 0,
          rx->cfg.ipc_prefix, rx->epoch);
  fprintf(f, "status.path=%s\nstatus.writes=%" PRIu64 "\nstatus.errors=%" PRIu64 "\n",
          rx->cfg.status_json, rx->status_writes, rx->status_errors);
  summary_sch(f, rx);
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) summary_video(f, &rx->v[c]);
  summary_audio(f, &rx->a);
  fclose(f);
}

/* ------------------------------------------------------------------------- */
/* MTL のスケジューラの配置（ステップ1c）                                       */
/* ------------------------------------------------------------------------- */
/* スケジューラ s に載っている映像の系統を「映像 系統1、映像 系統2」の形で */
static void sch_channels(const struct mv_rx* rx, int s, char* buf, size_t n) {
  size_t off = 0;
  buf[0] = '\0';
  for (int c = 0; c < MV_VIDEO_CH_MAX && off < n; c++) {
    const struct vch* v = &rx->v[c];
    if (!v->on || v->mtl_sch != s) continue;
    const int w = snprintf(buf + off, n - off, "%s映像 系統%d", off ? "、" : "", v->ch);
    if (w < 0) break;
    off += (size_t)w;
  }
  if (!buf[0]) snprintf(buf, n, "映像なし");
}

/* どのスケジューラがいくつあり、どの系統が載り、そのスレッドがどの CPU で動くか。
 * 1b の検証スクリプトの「最後に動いた CPU／動いてよい CPU」と同じ値（/proc から読む） */
static void sch_report(struct mv_rx* rx) {
  struct mtl_var_info vi;
  memset(&vi, 0, sizeof(vi));
  const int vr = mtl_get_var_info(rx->mt, &vi);
  struct mv_sch_thread t[MV_SCH_THREADS_MAX];
  const int n = mv_sch_threads(t, MV_SCH_THREADS_MAX);
  ev(rx, "MTL のスケジューラの配置: %s%d 個（使用中の lcore %d 個）、スレッド %d 本。帯域枠 1 つあたり %u Mbps（%s）",
     vr < 0 ? "取得できず " : "", (int)vi.sch_cnt, (int)vi.lcore_cnt, n < 0 ? 0 : n, rx->quota_limit_mbs,
     rx->cfg.data_quota_mbs_per_sch ? "data-quota-mbs-per-sch で指定" : "MTL の既定");
  for (int i = 0; i < n; i++) {
    char chs[192];
    sch_channels(rx, t[i].sch, chs, sizeof(chs));
    printf("  sch %d: スレッド mtl_sch_%d（tid %d）動いてよい CPU %s、最後に動いた CPU %d。%s\n", t[i].sch,
           t[i].sch, t[i].tid, t[i].allowed, t[i].last_cpu, chs);
  }
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    const struct vch* v = &rx->v[c];
    if (!v->on) continue;
    bool found = false;
    for (int i = 0; i < n; i++)
      if (t[i].sch == v->mtl_sch) found = true;
    if (!found)
      printf("  %s: sch %d（そのスレッド mtl_sch_%d が見つからない）\n", v->label, v->mtl_sch, v->mtl_sch);
  }
  if (rx->a.on)
    printf("  音声: スケジューラの番号は MTL が公開していない（MTL のログの「st30_rx_create(sch,session), "
           "succ on …」の sch を参照）\n");
  fflush(stdout);
}

/* ------------------------------------------------------------------------- */
/* 公開関数                                                                    */
/* ------------------------------------------------------------------------- */
int mv_rx_create(const struct mv_rx_config* cfg, struct mv_rx** out) {
  *out = NULL;
  struct mv_rx* rx = calloc(1, sizeof(*rx));
  if (!rx) return -1;
  rx->cfg = *cfg;
  if (!rx->cfg.ipc_prefix[0]) snprintf(rx->cfg.ipc_prefix, sizeof(rx->cfg.ipc_prefix), "%s", MV_IPC_PREFIX_DEFAULT);
  if (!rx->cfg.ipc_mode) rx->cfg.ipc_mode = 0640;
  if (rx->cfg.status_interval_ms <= 0) rx->cfg.status_interval_ms = 1000;
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    struct vch* v = &rx->v[c];
    v->rx = rx;
    v->ch = c + 1;
    snprintf(v->label, sizeof(v->label), "映像 系統%d", v->ch);
    v->cstate = MV_IPC_CH_UNCONFIGURED;
    v->ipc.fd = -1;
    v->mtl_sch = -1;
    v->mtl_quota_mbs = -1;
    pthread_mutex_init(&v->mu, NULL);
  }
  rx->a.rx = rx;
  rx->a.cstate = MV_IPC_CH_UNCONFIGURED;
  rx->a.ipc.fd = -1;
  rx->a.mtl_quota_mbs = -1;
  pthread_mutex_init(&rx->a.mu, NULL);

  if (!cfg->port[MV_LEG_A][0] && !cfg->port[MV_LEG_B][0]) {
    fprintf(stderr, "MTL のポート（--port-a）が指定されていません\n");
    goto fail;
  }
  if (cfg->port[MV_LEG_A][0] && !strcmp(cfg->port[MV_LEG_A], cfg->port[MV_LEG_B])) {
    fprintf(stderr,
            "A系と B系に同じ MTL ポート名（%s）は指定できません（MTL はポートを名前で対応付けるため）\n",
            cfg->port[MV_LEG_A]);
    goto fail;
  }
  if (rx->cfg.ipc && !mv_ipc_prefix_ok(rx->cfg.ipc_prefix)) {
    fprintf(stderr, "ipc-prefix に使えない文字があります（英数字と - _ のみ、%d 文字まで）: %s\n",
            MV_IPC_PREFIX_MAX, rx->cfg.ipc_prefix);
    goto fail;
  }

  /* 合成部への受け渡し: 映像 4＋音声 1 の共有メモリを、系統の設定によらずすべて作る */
  rx->epoch = (real_ns() ^ ((uint64_t)getpid() << 32)) | 1u;
  if (rx->cfg.ipc) {
    char err[256];
    for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
      struct vch* v = &rx->v[c];
      if (mv_ipc_video_create(&v->ipc, rx->cfg.ipc_prefix, v->ch, rx->epoch, (mode_t)rx->cfg.ipc_mode,
                              err, sizeof(err)) < 0) {
        fprintf(stderr, "共有メモリを作れません: %s\n", err);
        goto fail;
      }
      v->ipc_on = true;
    }
    if (mv_ipc_audio_create(&rx->a.ipc, rx->cfg.ipc_prefix, rx->epoch, (mode_t)rx->cfg.ipc_mode, err,
                            sizeof(err)) < 0) {
      fprintf(stderr, "共有メモリを作れません: %s\n", err);
      goto fail;
    }
    rx->a.ipc_on = true;
    rx->a.blk = calloc(1, sizeof(*rx->a.blk));
    if (!rx->a.blk) goto fail;
    printf("共有メモリ: /dev/shm/%s-video1〜%d（各 %zu バイト、%d スロット）、/dev/shm/%s-audio（%zu バイト）"
           "、権限 %03o、epoch %016" PRIx64 "\n",
           rx->cfg.ipc_prefix, MV_VIDEO_CH_MAX, mv_ipc_video_total_size(), MV_IPC_VIDEO_SLOTS,
           rx->cfg.ipc_prefix, mv_ipc_audio_total_size(), rx->cfg.ipc_mode, rx->epoch);
  } else {
    printf("共有メモリ: 使わない（--ipc off）\n");
  }

  /* MTL のポート: 指定された系統のポートを A、B の順に並べる。系統を後から有効にできるよう、
   * 受信キューは映像 4＋音声 1 の分を常に確保する */
  struct mtl_init_params p;
  memset(&p, 0, sizeof(p));
  int np = 0;
  for (int l = 0; l < MV_LEG_MAX; l++) {
    if (!cfg->port[l][0]) continue;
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
    p.rx_queues_cnt[np] = (uint16_t)(MV_VIDEO_CH_MAX + 1);
    p.tx_queues_cnt[np] = 0; /* 受信専用（CON-FNC-04） */
    printf("MTL ポート %d: %s（%s系、pmd=%d、受信キュー %d）\n", np, p.port[np],
           mv_leg_name((enum mv_leg)l), (int)p.pmd[np], MV_VIDEO_CH_MAX + 1);
    np++;
  }
  p.num_ports = (uint8_t)np;
  p.flags = MTL_FLAG_BIND_NUMA | MTL_FLAG_DEV_AUTO_START_STOP;
  p.log_level = (enum mtl_log_level)cfg->mtl_log_level;
  if (cfg->lcores[0]) {
    snprintf(rx->lcores, sizeof(rx->lcores), "%s", cfg->lcores);
    p.lcores = rx->lcores;
  }
  /* MTL のスケジューラ（ステップ1c）。0 なら MTL の既定のまま（既定の動作は変えない） */
  p.data_quota_mbs_per_sch = cfg->data_quota_mbs_per_sch;
  rx->quota_limit_mbs =
      cfg->data_quota_mbs_per_sch
          ? cfg->data_quota_mbs_per_sch
          : (uint32_t)(MV_MTL_QUOTA_1080P_PER_SCH * st20_1080p59_yuv422_10bit_bandwidth_mps());
  mv_affinity_str(rx->affinity, sizeof(rx->affinity));
  if (cfg->data_quota_mbs_per_sch)
    printf("MTL のスケジューラ: 帯域枠 1 つあたり %u Mbps（data-quota-mbs-per-sch で指定）。系統の枠の合計が"
           "これを超えると次のスケジューラに載る（スケジューラ 1 つ＝lcore 1 つをビジーポーリングで占有）\n",
           rx->quota_limit_mbs);
  else
    printf("MTL のスケジューラ: 帯域枠は MTL の既定（1 つあたり %u Mbps＝1080p59.94 10bit の帯域 × %d。"
           "1080i59.94 の映像 4 系統と音声は 1 つのスケジューラに載る）\n",
           rx->quota_limit_mbs, MV_MTL_QUOTA_1080P_PER_SCH);
  if (cfg->lcores[0])
    printf("lcore: %s を指定（MTL は EAL に「-l 0,%s」と --remap-lcore-ids を渡す。lcore 0＝CPU 0 は DPDK の "
           "main lcore で、スケジューラは指定した CPU のうち 0 以外を小さい順に使う）\n",
           cfg->lcores, cfg->lcores);
  else
    printf("lcore: 指定なし（MTL に任せる。EAL はこのプロセスの CPU affinity %s から lcore を作り、"
           "スケジューラは空いている lcore を小さい順に使う）\n",
           rx->affinity);
  rx->mt = mtl_init(&p);
  if (!rx->mt) {
    fprintf(stderr, "mtl_init に失敗しました（hugepages・lcore の不足、ポート名の誤り等。MTL のログを参照）\n");
    goto fail;
  }
  /* DPDK の rte_eal_init は呼んだスレッドを main lcore の CPU に固定するが、MTL はそれを別スレッドで呼んで
   * 待つ（lib/src/dev/mt_dev.c の dev_eal_init_thread）。受信部の main スレッドの affinity は変わらず、
   * この後に作る受信スレッド（映像・音声の取り出しと共有メモリへの書き込み）と監視はそれを引き継ぐ。
   * つまり受信スレッドはスケジューラの CPU にも載りうる（CPU の割り振りはステップ2で決める） */
  mv_affinity_str(rx->affinity_after, sizeof(rx->affinity_after));
  printf("CPU: mtl_init の後の受信部の main スレッド: %s（映像・音声の受信スレッドと監視はこの範囲で動く。"
         "固定するのは MTL のスケジューラのスレッドだけ）\n",
         rx->affinity_after);
  if (cfg->stats_json[0]) {
    rx->json = fopen(cfg->stats_json, "a");
    if (!rx->json) fprintf(stderr, "統計の JSON ファイルを開けません: %s\n", cfg->stats_json);
  }
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) video_publish_state(&rx->v[c]);
  audio_publish_state(&rx->a);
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

static void heartbeat_all(struct mv_rx* rx, uint64_t now) {
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++)
    if (rx->v[c].ipc_on) mv_ipc_heartbeat(&rx->v[c].ipc, now);
  if (rx->a.ipc_on) mv_ipc_heartbeat(&rx->a.ipc, now);
}

int mv_rx_run(struct mv_rx* rx, volatile sig_atomic_t* stop) {
  const uint64_t t0 = now_ns();
  rx->t0 = t0;
  rx->running = true;
  int n_video = 0;
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    struct vch* v = &rx->v[c];
    if (!v->on) continue;
    sig_reset(&v->sig, v->n_sp, t0);
    if (v->ipc_on) mv_ipc_set_sig(&v->ipc, MV_IPC_SIG_WAITING);
    if (video_start(v) < 0) {
      video_deactivate(v);
      v->cstate = MV_IPC_CH_FAILED;
      snprintf(v->reason, sizeof(v->reason), "映像スレッドを作れない");
      video_publish_state(v);
      ev(rx, "%s: 受信開始の失敗（%s）。他の系統の受信は続ける", v->label, v->reason);
      continue;
    }
    n_video++;
  }
  if (rx->a.on) {
    sig_reset(&rx->a.sig, rx->a.n_sp, t0);
    if (rx->a.ipc_on) mv_ipc_set_sig(&rx->a.ipc, MV_IPC_SIG_WAITING);
    if (audio_start(&rx->a) < 0) {
      audio_deactivate(&rx->a);
      rx->a.cstate = MV_IPC_CH_FAILED;
      snprintf(rx->a.reason, sizeof(rx->a.reason), "音声スレッドを作れない");
      audio_publish_state(&rx->a);
    }
  }
  rx->started = true;
  char chs[64] = "";
  size_t off = 0;
  for (int c = 0; c < MV_VIDEO_CH_MAX && off < sizeof(chs); c++)
    off += (size_t)snprintf(chs + off, sizeof(chs) - off, "%s%d:%s", c ? " " : "", c + 1,
                            mv_ipc_ch_state_ja(rx->v[c].cstate));
  ev(rx,
     "受信を開始（映像 %d 系統［%s］、音声 %s）。ST2022-7 のマージは MTL が行う（映像は 2 スロット、"
     "音声は開いている 1 フレームの範囲）",
     n_video, chs, rx->a.on ? "有効" : mv_ipc_ch_state_ja(rx->a.cstate));
  heartbeat_all(rx, t0);
  write_status(rx, t0, true);
  rx->status_next = t0 + (uint64_t)rx->cfg.status_interval_ms * NS_PER_MS;
  rx->status_dirty = false;
  /* スケジューラのスレッドは MTL が動かし始めてから名前を付けるため、少し待ってから読む */
  rx->sch_report_at = t0 + NS_PER_S;

  const uint64_t interval = (uint64_t)(rx->cfg.stats_interval_s * 1e9);
  const uint64_t end = rx->cfg.duration_s > 0 ? t0 + (uint64_t)(rx->cfg.duration_s * 1e9) : 0;
  uint64_t next = interval ? t0 + interval : 0;
  while (!*stop) {
    sleep_ms(MV_POLL_MS);
    const uint64_t now = now_ns();
    heartbeat_all(rx, now);
    poll_streams(rx, now);
    audio_fallback_check(rx, now);
    run_schedule(rx, now);
    report_switch(rx);
    if (rx->sch_report_at && now >= rx->sch_report_at) {
      rx->sch_report_at = 0;
      sch_report(rx);
    }
    if (rx->status_dirty || now >= rx->status_next) {
      write_status(rx, now, true);
      rx->status_dirty = false;
      rx->status_next = now + (uint64_t)rx->cfg.status_interval_ms * NS_PER_MS;
    }
    if (interval && now >= next) {
      dump_all(rx, now);
      next += interval;
      if (next < now) next = now + interval;
    }
    if (end && now >= end) break;
  }
  ev(rx, "受信を終了します");
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) video_stop(&rx->v[c]);
  audio_stop(&rx->a);
  rx->running = false;
  const uint64_t now = now_ns();
  poll_streams(rx, now);
  dump_all(rx, now);
  return 0;
}

int mv_rx_result(const struct mv_rx* rx) {
  bool rej = false, fail = false;
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    if (rx->v[c].cstate == MV_IPC_CH_REJECTED) rej = true;
    if (rx->v[c].cstate == MV_IPC_CH_FAILED) fail = true;
  }
  if (rx->a.cstate == MV_IPC_CH_REJECTED) rej = true;
  if (rx->a.cstate == MV_IPC_CH_FAILED) fail = true;
  return fail ? 3 : (rej ? 2 : 0);
}

void mv_rx_destroy(struct mv_rx* rx) {
  if (!rx) return;
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) video_stop(&rx->v[c]);
  audio_stop(&rx->a);
  if (rx->started) {
    write_summary(rx);
    write_status(rx, now_ns(), false); /* 読み手に「止まった」ことを残す */
  }
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    if (rx->v[c].h) st20p_rx_free(rx->v[c].h);
    rx->v[c].h = NULL;
  }
  if (rx->a.h) st30p_rx_free(rx->a.h);
  rx->a.h = NULL;
  if (rx->mt) mtl_uninit(rx->mt);
  for (int c = 0; c < MV_VIDEO_CH_MAX; c++) {
    if (rx->v[c].ipc_on) {
      mv_ipc_mark_stopped(&rx->v[c].ipc);
      mv_ipc_close(&rx->v[c].ipc, rx->cfg.ipc_unlink);
    }
    pthread_mutex_destroy(&rx->v[c].mu);
  }
  if (rx->a.ipc_on) {
    mv_ipc_mark_stopped(&rx->a.ipc);
    mv_ipc_close(&rx->a.ipc, rx->cfg.ipc_unlink);
  }
  if (rx->json) fclose(rx->json);
  for (int i = 0; i < rx->n_sched; i++) free(rx->sched[i].src);
  free(rx->a.buf);
  free(rx->a.blk);
  pthread_mutex_destroy(&rx->a.mu);
  free(rx);
}
