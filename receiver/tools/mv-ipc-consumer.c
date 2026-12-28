/*
 * mv-ipc-consumer ― 受信部の共有メモリ（receiver/src/mv_ipc.h）を読む、検証用の受け側（ステップ1b）
 *
 * 合成はしない。合成部（ステップ2）と同じ読み方をする: 自分の 59.94Hz の時計で動き
 * （到着には駆動されない。付録B、FR-CMP-11）、その時点で揃っている最新のフィールドを取りにいく。
 * 共有メモリには一切書かない（読み取り専用で開く）。確かめて記録すること:
 *
 *   - 系統ごとに second_field が交互になり、rtp_timestamp が単調に増えること（FR-CMP-08）
 *   - 最後の到着から hold-ms（既定 200ms）を超えた系統を「保持不可」（黒＋「信号なし」）と
 *     判断した時点と、その時の最後の到着からの経過（FR-CMP-12、AC-CMP-08）
 *   - 受信部の状態表示（共有メモリの sig、FR-GUI-11 の目安 1 秒）が「信号なし」に変わった時点
 *     （上の 200ms とは独立に動くこと。AC-CMP-08）
 *   - 系統番号の一貫性: 共有メモリの名前・ヘッダ・各スロットの系統番号、および試験用の送信
 *     プログラム（mtl-st2110-tx）が画素に書いた系統番号が一致すること（FR-VID-06）
 *   - 到着から取り出しまでの遅れ、1 周期に新しいフィールドが 0 枚／2 枚以上だった回数
 *
 * 使い方: mv-ipc-consumer [--prefix NAME] [--channels 1,2,3,4] [--audio on|off] [--duration SEC]
 *                         [--hold-ms MS] [--wait SEC] [--summary FILE] [--events FILE]
 *                         [--fields-csv FILE] [--read-full]
 *
 * 終了コード: 0=実行できた（判定はしない。summary を検証スクリプトが読む）／1=引数の誤り
 */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "mv_ipc.h"

#define NS_PER_MS 1000000ull
#define NS_PER_S 1000000000ull

enum tile {
  T_NONE = 0,    /* 共有メモリが無い・開けない */
  T_STARTING,    /* 受信部が初期化中（epoch=0） */
  T_DOWN,        /* 受信部が止まっている（heartbeat が古い） */
  T_UNCONF,      /* 未設定 */
  T_DISABLED,    /* 無効（表示は「Leave」） */
  T_REJECTED,    /* SDP 拒否 */
  T_FAILED,      /* 受信開始の失敗 */
  T_WAIT_FIRST,  /* 有効だが、まだ 1 枚も届いていない（黒＋「信号なし」） */
  T_PICTURE,     /* 映像を出す（最後の到着から hold-ms 以内） */
  T_NOSIG,       /* 保持不可（最後の到着から hold-ms を超えた。黒＋「信号なし」） */
  T_COUNT
};
static const char* tile_key[T_COUNT] = {"none",     "starting", "producer_down", "unconfigured",
                                        "disabled", "rejected", "failed",        "wait_first",
                                        "picture",  "nosignal"};
static const char* tile_ja[T_COUNT] = {"共有メモリなし", "受信部の初期化中", "受信部停止",
                                       "黒＋「未設定」", "黒＋「Leave」",  "黒＋「信号なし」（SDP 拒否）",
                                       "黒＋「信号なし」（受信開始の失敗）", "黒＋「信号なし」（未着）",
                                       "映像",           "黒＋「信号なし」（保持上限超過）"};

struct vchan {
  int ch;
  bool want, open;
  struct mv_ipc_map m;
  uint64_t epoch;
  uint64_t epoch_changes, reopen;
  uint64_t last_open_try;
  /* 読み取りの状態 */
  uint64_t last_seq;
  bool have_prev;
  uint64_t prev_seq;
  uint32_t prev_rtp;
  bool prev_second;
  bool have_counter;
  uint32_t prev_counter;
  bool have_field;
  uint64_t last_arrival;
  uint32_t last_sig, last_cstate;
  enum tile tile;
  /* 集計 */
  uint64_t fields, first, second, incomplete, seq_gaps, torn;
  uint64_t parity_err, rtp_backwards, rtp_grid_err, rtp_skipped, rtp_jumps;
  uint64_t size_err, channel_err, hdr_channel;
  uint64_t tag_ok, tag_absent, tag_line_err, tag_field_err, tag_channel_err, tag_channel_absent,
      tag_counter_gaps;
  uint32_t lines_min, lines_max, linesize, data_size, width, height, interlaced;
  uint64_t ticks[T_COUNT];
  uint64_t repeat_ticks, multi_ticks;
  uint64_t stale_events;
  double stale_ms_min, stale_ms_max, stale_ms_last;
  uint64_t sig_nosig_events;
  double sig_nosig_ms_last;
  uint64_t pickup_n;
  double pickup_sum_ms, pickup_max_ms;
  uint64_t t_first_field, t_last_field;
};

struct achan {
  bool want, open;
  struct mv_ipc_map m;
  uint64_t epoch, epoch_changes, last_open_try;
  uint64_t last_seq;
  bool have_prev;
  uint64_t prev_seq;
  uint32_t prev_rtp, prev_frames;
  bool have_block;
  uint64_t last_arrival;
  bool fresh;
  uint32_t last_sig;
  uint64_t blocks, frames, incomplete, seq_gaps, torn, rtp_gaps, bad_format;
  uint32_t channels, sample_rate;
  int32_t peak[2];
  uint64_t stale_events;
  double stale_ms_last;
  uint64_t sig_nosig_events;
  double sig_nosig_ms_last;
  uint64_t t_first, t_last;
  uint64_t frames_first;
};

static volatile sig_atomic_t g_stop;
static void on_signal(int s) {
  (void)s;
  g_stop = 1;
}

static struct {
  char prefix[MV_IPC_PREFIX_MAX + 1];
  bool want_ch[MV_IPC_VIDEO_CHANNELS + 1];
  bool audio;
  double duration;
  int hold_ms;
  double wait_s;
  const char* summary;
  const char* events;
  const char* fields_csv;
  bool read_full;
} g;

static FILE* g_ev;
static FILE* g_csv;
static uint64_t g_t0;
static uint8_t* g_copy;

static uint64_t now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static double rel(uint64_t t) { return t >= g_t0 ? (double)(t - g_t0) / 1e9 : 0.0; }

/* 経過時間。到着時刻が now より後（この周期に now を測った後で確定した 1 枚）なら 0 */
static uint64_t age_ns(uint64_t now, uint64_t t) { return now > t ? now - t : 0; }
static double age_ms(uint64_t now, uint64_t t) { return (double)age_ns(now, t) / 1e6; }

static void event(uint64_t t, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void event(uint64_t t, const char* fmt, ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  printf("[%9.3f] %s\n", rel(t), msg);
  fflush(stdout);
  if (g_ev) {
    fprintf(g_ev, "%.3f\t%.3f\t%s\n", rel(t), (double)t / 1e6, msg);
    fflush(g_ev);
  }
}

static void usage(void) {
  printf(
      "使い方: mv-ipc-consumer [--prefix NAME] [--channels 1,2,3,4] [--audio on|off]\n"
      "                        [--duration SEC] [--hold-ms MS] [--wait SEC] [--summary FILE]\n"
      "                        [--events FILE] [--fields-csv FILE] [--read-full]\n"
      "  --prefix      共有メモリの名前の接頭辞（既定 %s）\n"
      "  --channels    読む映像の系統（既定 1,2,3,4）\n"
      "  --duration    読む秒数（既定 0＝Ctrl-C まで）\n"
      "  --hold-ms     直前のフィールドを表示し続けてよい上限（既定 %d。FR-CMP-12）\n"
      "  --wait        共有メモリが現れるのを待つ秒数（既定 30）\n"
      "  --read-full   新しいフィールドを毎回すべて読み出す（合成部の読み出し負荷の模擬）\n",
      MV_IPC_PREFIX_DEFAULT, MV_IPC_HOLD_MS_DEFAULT);
}

static int parse_args(int argc, char** argv) {
  snprintf(g.prefix, sizeof(g.prefix), "%s", MV_IPC_PREFIX_DEFAULT);
  for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++) g.want_ch[c] = true;
  g.audio = true;
  g.hold_ms = MV_IPC_HOLD_MS_DEFAULT;
  g.wait_s = 30;
  for (int i = 1; i < argc; i++) {
    const char* a = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEEDV()                                  \
  do {                                           \
    if (!v) {                                    \
      fprintf(stderr, "%s に値が必要です\n", a); \
      return -1;                                 \
    }                                            \
    i++;                                         \
  } while (0)
    if (!strcmp(a, "--prefix")) {
      NEEDV();
      if (!mv_ipc_prefix_ok(v)) {
        fprintf(stderr, "--prefix は英数字と - _ で %d 文字まで\n", MV_IPC_PREFIX_MAX);
        return -1;
      }
      snprintf(g.prefix, sizeof(g.prefix), "%s", v);
    } else if (!strcmp(a, "--channels")) {
      NEEDV();
      for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++) g.want_ch[c] = false;
      for (const char* p = v; *p; p++) {
        if (*p >= '1' && *p <= '0' + MV_IPC_VIDEO_CHANNELS)
          g.want_ch[*p - '0'] = true;
        else if (*p != ',' && *p != ' ') {
          fprintf(stderr, "--channels は 1〜%d をカンマで区切る\n", MV_IPC_VIDEO_CHANNELS);
          return -1;
        }
      }
    } else if (!strcmp(a, "--audio")) {
      NEEDV();
      g.audio = !(strcasecmp(v, "off") == 0 || strcmp(v, "0") == 0 || strcasecmp(v, "no") == 0);
    } else if (!strcmp(a, "--duration")) {
      NEEDV();
      g.duration = atof(v);
    } else if (!strcmp(a, "--hold-ms")) {
      NEEDV();
      g.hold_ms = atoi(v);
      if (g.hold_ms < 17 || g.hold_ms > 10000) {
        fprintf(stderr, "--hold-ms は 17〜10000\n");
        return -1;
      }
    } else if (!strcmp(a, "--wait")) {
      NEEDV();
      g.wait_s = atof(v);
    } else if (!strcmp(a, "--summary")) {
      NEEDV();
      g.summary = v;
    } else if (!strcmp(a, "--events")) {
      NEEDV();
      g.events = v;
    } else if (!strcmp(a, "--fields-csv")) {
      NEEDV();
      g.fields_csv = v;
    } else if (!strcmp(a, "--read-full")) {
      g.read_full = true;
    } else if (!strcmp(a, "--help")) {
      usage();
      return 1;
    } else {
      fprintf(stderr, "不明な引数: %s\n", a);
      return -1;
    }
#undef NEEDV
  }
  return 0;
}

static uint32_t be32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static bool producer_alive(uint64_t hb, uint64_t now) {
  return hb && now >= hb ? (now - hb) <= (uint64_t)MV_IPC_PRODUCER_TIMEOUT_MS * NS_PER_MS : hb != 0;
}

/* ------------------------------------------------------------------------- */
/* 映像                                                                        */
/* ------------------------------------------------------------------------- */
static void v_try_open(struct vchan* c, uint64_t now, bool quiet) {
  if (c->open) return;
  if (c->last_open_try && now - c->last_open_try < 500 * NS_PER_MS) return;
  c->last_open_try = now;
  char err[256];
  if (mv_ipc_open_reader(&c->m, g.prefix, c->ch, err, sizeof(err)) < 0) {
    if (!quiet) event(now, "系統%d: 共有メモリを開けない（%s）", c->ch, err);
    return;
  }
  c->open = true;
  c->hdr_channel = mv_ipc_vh(&c->m)->channel;
  if (c->hdr_channel != (uint64_t)c->ch)
    event(now, "系統%d: 共有メモリのヘッダの系統番号が %" PRIu64 "（不一致。FR-VID-06）", c->ch, c->hdr_channel);
  event(now, "系統%d: 共有メモリ %s を開いた（ヘッダの系統番号 %u、%u スロット、読み取り専用）", c->ch,
        c->m.name, mv_ipc_vh(&c->m)->channel, mv_ipc_vh(&c->m)->slot_count);
}

static void v_reset_seq(struct vchan* c) {
  c->last_seq = 0;
  c->have_prev = false;
  c->have_counter = false;
  c->have_field = false;
}

/* 1 枚を読んで検査する */
static void v_read_one(struct vchan* c, const struct mv_ipc_video_header* h, uint64_t seq,
                       uint64_t now, bool newest) {
  struct mv_ipc_video_slot meta;
  const uint8_t* data = NULL;
  if (mv_ipc_video_read(h, seq, &meta, &data) < 0) {
    c->torn++;
    c->have_prev = false;
    return;
  }
  const struct mv_ipc_format* f = &meta.fmt;
  /* 画素の検査（試験用の送信プログラムがライン先頭に書いた印: "MVTX"、通し番号、ライン番号、
   * 第1／第2、系統番号） */
  bool tag = false;
  uint32_t counter = 0;
  if (f->linesize >= 16 && f->lines >= 1 && (uint64_t)f->linesize * f->lines <= f->data_size) {
    const uint8_t* l0 = data;
    const uint8_t* ll = data + (size_t)(f->lines - 1) * f->linesize;
    if (!memcmp(l0, "MVTX", 4)) {
      tag = true;
      counter = be32(l0 + 4);
      const unsigned ln0 = ((unsigned)l0[8] << 8) | l0[9];
      const unsigned lnl = ((unsigned)ll[8] << 8) | ll[9];
      if (ln0 != 0 || lnl != f->lines - 1 || memcmp(ll, "MVTX", 4)) c->tag_line_err++;
      if ((l0[10] != 0) != (meta.second_field != 0)) c->tag_field_err++;
      if (l0[11] >= 1 && l0[11] <= MV_IPC_VIDEO_CHANNELS) {
        if (l0[11] != c->ch) c->tag_channel_err++;
      } else {
        c->tag_channel_absent++;
      }
    }
  }
  if (g.read_full && g_copy && f->data_size <= MV_IPC_VIDEO_MAX_BYTES) memcpy(g_copy, data, f->data_size);
  if (!mv_ipc_video_still_valid(h, seq)) { /* 読んでいる間に上書きされた */
    c->torn++;
    c->have_prev = false;
    return;
  }
  if (tag) {
    c->tag_ok++;
    if (c->have_counter && counter != c->prev_counter + 1) c->tag_counter_gaps++;
    c->have_counter = true;
    c->prev_counter = counter;
  } else {
    c->tag_absent++;
  }
  if (meta.channel != c->ch) c->channel_err++;
  if (f->data_size != f->linesize * f->lines) c->size_err++;
  if (!c->fields) {
    c->lines_min = c->lines_max = f->lines;
    c->t_first_field = meta.arrival_mono_ns;
  }
  if (f->lines < c->lines_min) c->lines_min = f->lines;
  if (f->lines > c->lines_max) c->lines_max = f->lines;
  c->linesize = f->linesize;
  c->data_size = f->data_size;
  c->width = f->width;
  c->height = f->height;
  c->interlaced = f->interlaced;
  c->fields++;
  if (meta.second_field)
    c->second++;
  else
    c->first++;
  if (!meta.complete) c->incomplete++;
  c->t_last_field = meta.arrival_mono_ns;

  /* 並びの検査（FR-CMP-08）: 連続した通し番号の 2 枚について */
  const double rtp_per = (f->rate_num && f->rate_den) ? 90000.0 * f->rate_den / f->rate_num : 1501.5;
  if (c->have_prev && seq == c->prev_seq + 1) {
    const uint32_t d = meta.rtp_timestamp - c->prev_rtp;
    if (d == 0 || d >= 0x80000000u) {
      c->rtp_backwards++; /* 単調増加でない */
    } else {
      const double k = (double)d / rtp_per;
      const int64_t kr = (int64_t)(k + 0.5);
      const double resid = (double)d - (double)kr * rtp_per;
      if (kr > 1200) {
        c->rtp_jumps++;
      } else if (kr < 1 || resid > 1.0 || resid < -1.0) {
        c->rtp_grid_err++;
      } else {
        if (kr > 1) c->rtp_skipped += (uint64_t)(kr - 1); /* 受信部より前で抜けたフィールド */
        if (f->interlaced) {
          const bool expect = (kr % 2) ? !c->prev_second : c->prev_second;
          if ((meta.second_field != 0) != expect) c->parity_err++;
        }
      }
    }
  }
  c->have_prev = true;
  c->prev_seq = seq;
  c->prev_rtp = meta.rtp_timestamp;
  c->prev_second = meta.second_field != 0;
  c->have_field = true;
  c->last_arrival = meta.arrival_mono_ns;
  if (newest) {
    const double ms = age_ms(now, meta.arrival_mono_ns);
    c->pickup_n++;
    c->pickup_sum_ms += ms;
    if (ms > c->pickup_max_ms) c->pickup_max_ms = ms;
  }
  if (g_csv)
    fprintf(g_csv, "%d,%" PRIu64 ",%u,%d,%d,%u,%u,%.3f,%.3f,%d,%u\n", c->ch, seq, meta.rtp_timestamp,
            meta.second_field ? 2 : 1, meta.complete, f->lines, f->data_size,
            (double)meta.arrival_mono_ns / 1e6, (double)now / 1e6, tag ? (int)data[11] : 0, counter);
}

static enum tile v_tile(struct vchan* c, const struct mv_ipc_video_header* h, uint64_t now) {
  if (!producer_alive(atomic_load_explicit(&h->heartbeat_mono_ns, memory_order_acquire), now))
    return T_DOWN;
  switch (atomic_load_explicit(&h->ch_state, memory_order_acquire)) {
    case MV_IPC_CH_UNCONFIGURED:
      return T_UNCONF;
    case MV_IPC_CH_DISABLED:
      return T_DISABLED;
    case MV_IPC_CH_REJECTED:
      return T_REJECTED;
    case MV_IPC_CH_FAILED:
      return T_FAILED;
    default:
      break;
  }
  if (!c->have_field) return T_WAIT_FIRST;
  /* FR-CMP-12: 最後の到着から hold-ms を超えたら、直前のフィールドを出さない */
  return age_ns(now, c->last_arrival) <= (uint64_t)g.hold_ms * NS_PER_MS ? T_PICTURE : T_NOSIG;
}

static void v_tick(struct vchan* c, uint64_t now) {
  if (!c->want) return;
  v_try_open(c, now, c->reopen > 0 || c->last_open_try != 0);
  if (!c->open) {
    c->ticks[T_NONE]++;
    return;
  }
  const struct mv_ipc_video_header* h = mv_ipc_vh(&c->m);
  const uint64_t ep = atomic_load_explicit(&h->epoch, memory_order_acquire);
  if (!ep) {
    c->ticks[T_STARTING]++;
    return;
  }
  if (ep != c->epoch) {
    if (c->epoch) {
      c->epoch_changes++;
      event(now, "系統%d: 受信部が初期化し直した（epoch %016" PRIx64 " → %016" PRIx64 "）。通し番号を振り直す",
            c->ch, c->epoch, ep);
    }
    c->epoch = ep;
    v_reset_seq(c);
  }
  /* 新しいフィールドを古い順に読む（合成部は最新だけを使ってよいが、検証では全部を見る） */
  const uint64_t latest = atomic_load_explicit(&h->latest_seq, memory_order_acquire);
  uint64_t got = 0;
  if (latest < c->last_seq) v_reset_seq(c);
  if (latest > c->last_seq) {
    uint64_t first = c->last_seq + 1;
    /* 書き手が次に書くスロット（latest+1）と重なる古いものは読まない */
    const uint64_t safe = latest + 2 > h->slot_count ? latest + 2 - h->slot_count : 1;
    if (first < safe) {
      c->seq_gaps += safe - first; /* 取り出しが間に合わず読めなかった（受け側の都合） */
      c->have_prev = false;
      first = safe;
    }
    for (uint64_t s = first; s <= latest; s++) v_read_one(c, h, s, now, s == latest);
    got = latest - c->last_seq;
    c->last_seq = latest;
  }
  /* 受信部の状態表示（FR-GUI-11）の変化 */
  const uint32_t sig = atomic_load_explicit(&h->sig, memory_order_acquire);
  if (sig != c->last_sig) {
    if (sig == MV_IPC_SIG_NO_SIGNAL && c->have_field) {
      c->sig_nosig_events++;
      c->sig_nosig_ms_last = age_ms(now, c->last_arrival);
      event(now, "系統%d: 受信部の状態表示 %s → %s（最後の到着から %.1f ms。FR-GUI-11、目安 1 秒）", c->ch,
            mv_ipc_sig_ja(c->last_sig), mv_ipc_sig_ja(sig), c->sig_nosig_ms_last);
    } else {
      event(now, "系統%d: 受信部の状態表示 %s → %s", c->ch, mv_ipc_sig_ja(c->last_sig), mv_ipc_sig_ja(sig));
    }
    c->last_sig = sig;
  }
  /* タイルの判断（合成部が行う判断の模擬。FR-CMP-11、FR-CMP-12） */
  const enum tile t = v_tile(c, h, now);
  if (t != c->tile) {
    if (c->tile == T_PICTURE && t == T_NOSIG) {
      const double ms = age_ms(now, c->last_arrival);
      if (!c->stale_events || ms < c->stale_ms_min) c->stale_ms_min = ms;
      if (!c->stale_events || ms > c->stale_ms_max) c->stale_ms_max = ms;
      c->stale_ms_last = ms;
      c->stale_events++;
      event(now, "系統%d: タイル 映像 → %s（最後の到着から %.1f ms、保持上限 %d ms。FR-CMP-12）", c->ch,
            tile_ja[t], ms, g.hold_ms);
    } else if (t == T_REJECTED || t == T_FAILED) {
      char reason[256] = "";
      mv_ipc_video_read_state(h, NULL, NULL, 0, reason, sizeof(reason));
      event(now, "系統%d: タイル %s → %s（理由: %s）", c->ch, tile_ja[c->tile], tile_ja[t], reason);
    } else {
      event(now, "系統%d: タイル %s → %s", c->ch, tile_ja[c->tile], tile_ja[t]);
    }
    c->tile = t;
  }
  c->ticks[t]++;
  if (t == T_PICTURE) {
    if (got == 0) c->repeat_ticks++;
    if (got >= 2) c->multi_ticks++;
  }
  /* 受信部が止まっていたら、作り直されていないか確かめる */
  if (t == T_DOWN && mv_ipc_reader_replaced(&c->m)) {
    event(now, "系統%d: 共有メモリが作り直された。開き直す", c->ch);
    mv_ipc_close(&c->m, false);
    c->open = false;
    c->reopen++;
    c->epoch = 0;
    c->last_open_try = 0;
    v_reset_seq(c);
  }
}

/* ------------------------------------------------------------------------- */
/* 音声                                                                        */
/* ------------------------------------------------------------------------- */
static struct mv_ipc_audio_slot g_blk;

static void a_tick(struct achan* a, uint64_t now) {
  if (!a->want) return;
  if (!a->open && (!a->last_open_try || now - a->last_open_try >= 500 * NS_PER_MS)) {
    a->last_open_try = now;
    char err[256];
    if (mv_ipc_open_reader(&a->m, g.prefix, 0, err, sizeof(err)) == 0) {
      a->open = true;
      event(now, "音声: 共有メモリ %s を開いた（読み取り専用）", a->m.name);
    }
  }
  if (!a->open) return;
  const struct mv_ipc_audio_header* h = mv_ipc_ah(&a->m);
  const uint64_t ep = atomic_load_explicit(&h->epoch, memory_order_acquire);
  if (!ep) return;
  if (ep != a->epoch) {
    if (a->epoch) a->epoch_changes++;
    a->epoch = ep;
    a->last_seq = 0;
    a->have_prev = false;
    a->have_block = false;
  }
  const uint64_t latest = atomic_load_explicit(&h->latest_seq, memory_order_acquire);
  if (latest < a->last_seq) {
    a->last_seq = 0;
    a->have_prev = false;
  }
  if (latest > a->last_seq) {
    uint64_t first = a->last_seq + 1;
    const uint64_t safe = latest + 2 > h->slot_count ? latest + 2 - h->slot_count : 1;
    if (first < safe) {
      a->seq_gaps += safe - first;
      a->have_prev = false;
      first = safe;
    }
    for (uint64_t s = first; s <= latest; s++) {
      if (mv_ipc_audio_read(h, s, &g_blk) < 0) {
        a->torn++;
        a->have_prev = false;
        continue;
      }
      if (g_blk.channels < 1 || g_blk.channels > MV_IPC_AUDIO_MAX_CH || !g_blk.sample_rate)
        a->bad_format++;
      if (a->have_prev && s == a->prev_seq + 1 && g_blk.rtp_timestamp - a->prev_rtp != a->prev_frames)
        a->rtp_gaps++;
      if (!a->blocks) {
        a->t_first = g_blk.arrival_mono_ns;
        a->frames_first = g_blk.frames;
      }
      a->blocks++;
      a->frames += g_blk.frames;
      if (!g_blk.complete) a->incomplete++;
      a->channels = g_blk.channels;
      a->sample_rate = g_blk.sample_rate;
      for (uint32_t i = 0; i < g_blk.frames; i++)
        for (uint32_t k = 0; k < g_blk.channels && k < 2; k++) {
          const int32_t v = g_blk.samples[i * g_blk.channels + k];
          const int32_t av = v == INT32_MIN ? INT32_MAX : (v < 0 ? -v : v);
          if (av > a->peak[k]) a->peak[k] = av;
        }
      a->have_prev = true;
      a->prev_seq = s;
      a->prev_rtp = g_blk.rtp_timestamp;
      a->prev_frames = g_blk.frames;
      a->have_block = true;
      a->last_arrival = g_blk.arrival_mono_ns;
      a->t_last = g_blk.arrival_mono_ns;
    }
    a->last_seq = latest;
  }
  /* 音声も直前のバッファを繰り返さない（FR-CMP-11 の注記）。新しいブロックが hold-ms 来なければ無音 */
  const bool fresh = a->have_block && age_ns(now, a->last_arrival) <= (uint64_t)g.hold_ms * NS_PER_MS;
  if (a->fresh && !fresh) {
    a->stale_events++;
    a->stale_ms_last = age_ms(now, a->last_arrival);
    event(now, "音声: 新しいブロックが来ない → 無音（最後の到着から %.1f ms）", a->stale_ms_last);
  } else if (!a->fresh && fresh) {
    event(now, "音声: 受け取り開始（%u ch、%u Hz）", a->channels, a->sample_rate);
  }
  a->fresh = fresh;
  const uint32_t sig = atomic_load_explicit(&h->sig, memory_order_acquire);
  if (sig != a->last_sig) {
    if (sig == MV_IPC_SIG_NO_SIGNAL && a->have_block) {
      a->sig_nosig_events++;
      a->sig_nosig_ms_last = age_ms(now, a->last_arrival);
    }
    event(now, "音声: 受信部の状態表示 %s → %s", mv_ipc_sig_ja(a->last_sig), mv_ipc_sig_ja(sig));
    a->last_sig = sig;
  }
}

/* ------------------------------------------------------------------------- */
static double dbfs(int32_t p) { return p > 0 ? 20.0 * log10((double)p / 2147483648.0) : -999.0; }

static void write_summary(struct vchan* v, struct achan* a, uint64_t ticks, uint64_t t_start,
                          uint64_t t_end, double late_max_ms, uint64_t late_over_5ms) {
  FILE* f = g.summary ? fopen(g.summary, "w") : NULL;
  if (g.summary && !f) {
    fprintf(stderr, "summary を書けません: %s（%s）\n", g.summary, strerror(errno));
    return;
  }
  FILE* outs[2] = {stdout, f};
  for (int o = 0; o < 2; o++) {
    FILE* x = outs[o];
    if (!x) continue;
    if (x == stdout) printf("--- 集計 ---\n");
    const double span = (double)(t_end - t_start) / 1e9;
    fprintf(x, "consumer.prefix=%s\nconsumer.hold_ms=%d\nconsumer.ticks=%" PRIu64 "\n", g.prefix,
            g.hold_ms, ticks);
    fprintf(x, "consumer.seconds=%.3f\nconsumer.tick_rate_hz=%.3f\n", span,
            span > 0 ? (double)ticks / span : 0.0);
    fprintf(x, "consumer.tick_late_max_ms=%.3f\nconsumer.ticks_late_over_5ms=%" PRIu64 "\n", late_max_ms,
            late_over_5ms);
    for (int i = 1; i <= MV_IPC_VIDEO_CHANNELS; i++) {
      struct vchan* c = &v[i];
      if (!c->want) continue;
      char k[8];
      snprintf(k, sizeof(k), "ch%d", i);
      fprintf(x, "%s.present=%d\n%s.header_channel=%" PRIu64 "\n", k, c->open ? 1 : 0, k, c->hdr_channel);
      fprintf(x, "%s.epoch_changes=%" PRIu64 "\n%s.reopen=%" PRIu64 "\n", k, c->epoch_changes, k, c->reopen);
      fprintf(x, "%s.fields=%" PRIu64 "\n%s.fields_first=%" PRIu64 "\n%s.fields_second=%" PRIu64 "\n", k,
              c->fields, k, c->first, k, c->second);
      const double fspan = c->fields >= 2 ? (double)(c->t_last_field - c->t_first_field) / 1e9 : 0;
      fprintf(x, "%s.rate_fps=%.3f\n", k, fspan > 0 ? (double)(c->fields - 1) / fspan : 0.0);
      fprintf(x, "%s.incomplete=%" PRIu64 "\n%s.seq_gaps=%" PRIu64 "\n%s.torn=%" PRIu64 "\n", k,
              c->incomplete, k, c->seq_gaps, k, c->torn);
      fprintf(x,
              "%s.parity_errors=%" PRIu64 "\n%s.rtp_backwards=%" PRIu64 "\n%s.rtp_grid_errors=%" PRIu64
              "\n%s.rtp_skipped_fields=%" PRIu64 "\n%s.rtp_jumps=%" PRIu64 "\n",
              k, c->parity_err, k, c->rtp_backwards, k, c->rtp_grid_err, k, c->rtp_skipped, k,
              c->rtp_jumps);
      fprintf(x, "%s.size_errors=%" PRIu64 "\n%s.slot_channel_errors=%" PRIu64 "\n", k, c->size_err, k,
              c->channel_err);
      fprintf(x,
              "%s.tag_ok=%" PRIu64 "\n%s.tag_absent=%" PRIu64 "\n%s.tag_line_errors=%" PRIu64
              "\n%s.tag_field_errors=%" PRIu64 "\n%s.tag_channel_errors=%" PRIu64
              "\n%s.tag_channel_absent=%" PRIu64 "\n%s.tag_counter_gaps=%" PRIu64 "\n",
              k, c->tag_ok, k, c->tag_absent, k, c->tag_line_err, k, c->tag_field_err, k,
              c->tag_channel_err, k, c->tag_channel_absent, k, c->tag_counter_gaps);
      fprintf(x,
              "%s.width=%u\n%s.height=%u\n%s.interlaced=%u\n%s.lines_min=%u\n%s.lines_max=%u\n"
              "%s.linesize=%u\n%s.data_size=%u\n",
              k, c->width, k, c->height, k, c->interlaced, k, c->lines_min, k, c->lines_max, k,
              c->linesize, k, c->data_size);
      for (int t = 0; t < T_COUNT; t++) fprintf(x, "%s.ticks_%s=%" PRIu64 "\n", k, tile_key[t], c->ticks[t]);
      fprintf(x, "%s.tile_final=%s\n", k, tile_key[c->tile]);
      fprintf(x, "%s.repeat_ticks=%" PRIu64 "\n%s.multi_ticks=%" PRIu64 "\n", k, c->repeat_ticks, k,
              c->multi_ticks);
      fprintf(x, "%s.stale_events=%" PRIu64 "\n", k, c->stale_events);
      if (c->stale_events)
        fprintf(x, "%s.stale_delay_ms_min=%.1f\n%s.stale_delay_ms_max=%.1f\n%s.stale_delay_ms_last=%.1f\n", k,
                c->stale_ms_min, k, c->stale_ms_max, k, c->stale_ms_last);
      fprintf(x, "%s.sig_nosignal_events=%" PRIu64 "\n", k, c->sig_nosig_events);
      if (c->sig_nosig_events) fprintf(x, "%s.sig_nosignal_delay_ms_last=%.1f\n", k, c->sig_nosig_ms_last);
      fprintf(x, "%s.sig_final=%s\n", k, mv_ipc_sig_key(c->last_sig));
      /* 終了時点での「最後の到着からの経過」。保持不可・信号なしを観測できる時間があったかの判断に使う */
      if (c->fields)
        fprintf(x, "%s.last_arrival_age_at_end_ms=%.1f\n", k, age_ms(t_end, c->last_arrival));
      fprintf(x, "%s.pickup_ms_avg=%.3f\n%s.pickup_ms_max=%.3f\n", k,
              c->pickup_n ? c->pickup_sum_ms / (double)c->pickup_n : 0.0, k, c->pickup_max_ms);
    }
    if (a->want) {
      const double aspan = a->blocks >= 2 ? (double)(a->t_last - a->t_first) / 1e9 : 0;
      fprintf(x, "audio.present=%d\naudio.blocks=%" PRIu64 "\naudio.frames=%" PRIu64 "\n", a->open ? 1 : 0,
              a->blocks, a->frames);
      fprintf(x, "audio.rate_hz=%.1f\n", aspan > 0 ? (double)(a->frames - a->frames_first) / aspan : 0.0);
      fprintf(x, "audio.channels=%u\naudio.sample_rate=%u\n", a->channels, a->sample_rate);
      fprintf(x,
              "audio.incomplete=%" PRIu64 "\naudio.seq_gaps=%" PRIu64 "\naudio.torn=%" PRIu64
              "\naudio.rtp_gaps=%" PRIu64 "\naudio.bad_format=%" PRIu64 "\n",
              a->incomplete, a->seq_gaps, a->torn, a->rtp_gaps, a->bad_format);
      fprintf(x, "audio.peak_dbfs_ch1=%.2f\naudio.peak_dbfs_ch2=%.2f\n", dbfs(a->peak[0]), dbfs(a->peak[1]));
      fprintf(x, "audio.stale_events=%" PRIu64 "\naudio.sig_nosignal_events=%" PRIu64 "\n", a->stale_events,
              a->sig_nosig_events);
    }
  }
  if (f) fclose(f);
}

int main(int argc, char** argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  const int pa = parse_args(argc, argv);
  if (pa > 0) return 0;
  if (pa < 0) return 1;
  if (g.events && !(g_ev = fopen(g.events, "w"))) {
    fprintf(stderr, "events を開けません: %s\n", g.events);
    return 1;
  }
  if (g.fields_csv) {
    if (!(g_csv = fopen(g.fields_csv, "w"))) {
      fprintf(stderr, "fields-csv を開けません: %s\n", g.fields_csv);
      return 1;
    }
    fprintf(g_csv, "channel,seq,rtp_timestamp,field,complete,lines,data_size,arrival_ms,pickup_ms,tag_channel,tag_counter\n");
  }
  if (g.read_full && !(g_copy = malloc(MV_IPC_VIDEO_MAX_BYTES))) return 1;
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  static struct vchan v[MV_IPC_VIDEO_CHANNELS + 1];
  static struct achan a;
  for (int i = 1; i <= MV_IPC_VIDEO_CHANNELS; i++) {
    v[i].ch = i;
    v[i].want = g.want_ch[i];
    v[i].m.fd = -1;
  }
  a.want = g.audio;
  a.m.fd = -1;

  g_t0 = now_ns();
  event(g_t0, "開始: prefix=%s、保持上限 %d ms（FR-CMP-12）、受信部の停止判定 %d ms、%s", g.prefix, g.hold_ms,
        MV_IPC_PRODUCER_TIMEOUT_MS, g.read_full ? "毎回すべて読み出す" : "印と見出しだけを読む");
  /* 共有メモリが現れるのを待つ（受信部の起動待ち） */
  const uint64_t wait_end = g_t0 + (uint64_t)(g.wait_s * 1e9);
  for (;;) {
    const uint64_t now = now_ns();
    bool all = true;
    for (int i = 1; i <= MV_IPC_VIDEO_CHANNELS; i++) {
      if (!v[i].want) continue;
      v[i].last_open_try = 0;
      v_try_open(&v[i], now, true);
      if (!v[i].open) all = false;
    }
    if (all || now >= wait_end || g_stop) break;
    struct timespec ts = {0, 100 * 1000 * 1000};
    nanosleep(&ts, NULL);
  }
  for (int i = 1; i <= MV_IPC_VIDEO_CHANNELS; i++)
    if (v[i].want && !v[i].open) {
      v[i].last_open_try = 0;
      v_try_open(&v[i], now_ns(), false); /* 理由を記録する（以後も 0.5 秒ごとに試す） */
    }

  /* 59.94Hz の自分の時計で回す（周期 1001/60000 秒）。到着には駆動されない */
  const double period_ns = 1e9 * 1001.0 / 60000.0;
  const uint64_t t_start = now_ns();
  const uint64_t end = g.duration > 0 ? t_start + (uint64_t)(g.duration * 1e9) : 0;
  uint64_t k = 0, late_over = 0;
  double late_max = 0;
  while (!g_stop) {
    const uint64_t target = t_start + (uint64_t)((double)k * period_ns);
    struct timespec ts = {(time_t)(target / NS_PER_S), (long)(target % NS_PER_S)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR && !g_stop) {
    }
    if (g_stop) break;
    const uint64_t now = now_ns();
    const double late = now > target ? (double)(now - target) / 1e6 : 0.0;
    if (late > late_max) late_max = late;
    if (late > 5.0) late_over++;
    for (int i = 1; i <= MV_IPC_VIDEO_CHANNELS; i++) v_tick(&v[i], now);
    a_tick(&a, now);
    k++;
    if (end && now >= end) break;
    /* 大きく遅れたら（停止・高負荷）、遅れを取り戻そうと連続で回さない */
    if (now > target + (uint64_t)(4 * period_ns)) k = (uint64_t)((double)(now - t_start) / period_ns) + 1;
  }
  const uint64_t t_end = now_ns();
  event(t_end, "終了（%" PRIu64 " 周期）", k);
  write_summary(v, &a, k, t_start, t_end, late_max, late_over);
  for (int i = 1; i <= MV_IPC_VIDEO_CHANNELS; i++)
    if (v[i].open) mv_ipc_close(&v[i].m, false);
  if (a.open) mv_ipc_close(&a.m, false);
  if (g_ev) fclose(g_ev);
  if (g_csv) fclose(g_csv);
  free(g_copy);
  return 0;
}
