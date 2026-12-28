/*
 * shm-feeder ― 合成部への試験入力（ステップ1d。検証専用。製品・systemd のユニットには含めない）
 *
 * 受信部（mv-receiver）の代わりに、受け渡しの共有メモリ（receiver/src/mv_ipc.h）へ試験用の
 * フィールドと音声を 59.94Hz で書き込む。MTL もネットワークも使わない。ステップ2 の合成部・符号化を、
 * 送信プログラムと受信部のスケジューラ（ビジーポーリングで CPU を 1 つずつ占有する）なしで動かすため
 * （付録F-10 の ②。受け渡しはプル型なので、合成部の出力レートは入力レートから独立している）。
 *
 * 取り決めは受信部と同じものを使う（このファイルは mv_ipc.h を読み込み、mv_ipc.c の書き手の関数で
 * 書く。名前・スロット 4 つ・見出し・seqlock・epoch・heartbeat・状態の値を複製しない）:
 *   - 共有メモリ /<prefix>-video1〜4 と /<prefix>-audio を作る（受信部と同じく 5 つすべて）。
 *     --channels に無い系統は無効（表示は「Leave」）（--off-state で「未設定」も選べる）
 *   - 映像: 1080i59.94 の 1 フィールド（1920×540、4:2:2 10bit の pgroup、linesize 4,800、
 *     2,592,000 バイト）。BPM／GPM のパケット構造は再現しない（共有メモリには画素だけが載る）
 *   - 時刻: CLOCK_MONOTONIC の絶対時刻で待つ。k 番目のフィールドの時刻は k × 1001/60000 秒を
 *     整数（ns）で計算する（浮動小数点で周期を足し合わせない。丸めが累積しない）
 *   - rtp_timestamp は 1 フィールドごとに 1501／1502 を交互に足す（k × 1501.5 の切り捨て）。
 *     second_field は交互（k が奇数なら第2）
 *   - 画素: 系統ごとの色で埋めた 1 フィールドを毎回複写し（memcpy）、各ラインの先頭 12 バイトに
 *     送信プログラム（mtl-st2110-tx）と同じ印を書く: "MVTX"、通し番号（BE32。k）、ライン番号（BE16）、
 *     第2フィールドなら 1、系統番号（1〜4）。検証用の受け側（mv-ipc-consumer）がそのまま確かめられる。
 *     既定では白い縦棒（32 画素）を 1 フィールドに 8 画素ずつ動かす（合成の出力が止まっていないかを
 *     目で見るため。--bar off で無し）
 *   - 音声: 48kHz、2ch、10ms（480 サンプル）ごと。ch1 は 1 kHz・−6.02 dBFS、ch2 は 2 kHz・
 *     −12.04 dBFS（ステップ1b の送信プログラムと同じ）。L24 を左詰めの S32 にした値（受信部が
 *     共有メモリに書くのと同じ形）。480 サンプルは 1 kHz の 10 周期・2 kHz の 20 周期なので、
 *     1 ブロックを一度だけ作って毎回複写する（位相は連続する）
 *   - 状態: 書いている系統は「有効」・受信状態「受信中」。heartbeat は 100ms ごと（受信部と同じ）
 *   - --stop CH@SEC で、その系統（a は音声）の書き込みを SEC 秒で止める。heartbeat と「有効」は
 *     そのまま（受信部が動いていて、その系統だけ信号が来なくなった状態）。合成部の保持上限
 *     （FR-CMP-12、目安 200ms）の確認用。止めてから --nosig-ms（既定 1000）で受信状態を「信号なし」に
 *     する（受信部の FR-GUI-11 の判定の模擬）。--resume CH@SEC で再開する（時刻・rtp・第1／第2は
 *     止めていた間も時計どおりに進んだものとして続ける）
 *
 * 遅れたとき（VM の停止等）: 2 フィールドを超えて遅れたら、遅れを取り戻そうと連続で書かず、今の時刻の
 * フィールドへ飛ぶ（実際の送信元は止まらないので、受け取れなかったフィールドは飛ぶ。rtp と通し番号も
 * 飛ぶので、受け側では rtp_skipped_fields と tag_counter_gaps に出る）。飛ばした数を記録する。
 *
 * 安全のため、同じ名前の共有メモリを、動いている別のプロセス（受信部や別の供給器）が書いていれば
 * 何もせずに終わる（heartbeat が新しく、producer_pid が生きている場合）。
 *
 * 使い方: shm-feeder [--prefix NAME] [--channels 1,2,3,4|none] [--audio on|off] [--duration SEC]
 *                    [--stop CH@SEC]... [--resume CH@SEC]... [--nosig-ms MS] [--bar on|off]
 *                    [--off-state disabled|unconfigured] [--mode OCTAL] [--unlink]
 *                    [--summary FILE] [--events FILE]
 *
 * 終了コード: 0=実行できた（判定はしない）／1=引数の誤り／3=共有メモリを作れない・別の書き手が動いている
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
#include <sys/resource.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "mv_ipc.h"

#define NS_PER_MS 1000000ull
#define NS_PER_S 1000000000ull
#define NONE UINT64_MAX

/* 映像: 1080i59.94、4:2:2 10bit（付録B の 1080i のフィールド） */
#define F_WIDTH 1920u
#define F_HEIGHT 1080u
#define F_LINES 540u
#define F_LINESIZE 4800u /* 1920 画素 ÷ 2 × 5 バイト（2 画素＝1 pgroup） */
#define F_SIZE (F_LINESIZE * F_LINES)
#define RATE_NUM 60000ull /* フィールドレート 60000/1001 */
#define RATE_DEN 1001ull
#define RTP_X2_PER_FIELD 3003ull /* 1 フィールドの RTP（90kHz）の 2 倍＝90000×1001/60000×2 */

/* 音声: 48kHz、2ch、10ms（受信部の audio-frame-ms の既定）のブロック */
#define A_RATE 48000u
#define A_CH 2u
#define A_FRAMES 480u
#define A_BLOCK_NS (10ull * NS_PER_MS)
#define A_LATE_SKIP_NS (50ull * NS_PER_MS)

#define HB_NS (100ull * NS_PER_MS) /* heartbeat（受信部と同じ 100ms） */

#define BAR_PIXELS 32u
#define BAR_STEP 8u /* 1 フィールドに動く画素数 */
#define BAR_X0 8u   /* ライン先頭の印（12 バイト＝4.8 画素）を避ける */

_Static_assert(F_SIZE == 2592000u, "1080i の 1 フィールドは 2,592,000 バイト");
_Static_assert(F_SIZE <= MV_IPC_VIDEO_MAX_BYTES, "共有メモリのスロットに収まること");
_Static_assert(A_FRAMES <= MV_IPC_AUDIO_MAX_FRAMES, "音声のスロットに収まること");
_Static_assert(A_CH <= MV_IPC_AUDIO_MAX_CH, "音声は 2ch まで（FR-AUD-04）");

/* 系統ごとの色（Cb, Y, Cr。10bit）。系統の取り違えを目で見分けるため */
static const unsigned k_color[MV_IPC_VIDEO_CHANNELS + 1][3] = {
    {512, 64, 512},  /* 使わない */
    {410, 250, 860}, /* 系統1: 赤系 */
    {300, 520, 260}, /* 系統2: 緑系 */
    {860, 140, 470}, /* 系統3: 青系 */
    {512, 500, 512}, /* 系統4: 灰 */
};

struct vch {
  int ch;
  bool on;
  struct mv_ipc_map m;
  uint8_t* src; /* 系統の色で埋めた 1 フィールド（毎回これを複写する） */
  uint64_t stop_ns, resume_ns;
  bool writing;
  uint32_t sig;
  uint32_t rtp0;
  uint64_t seq, fields, first_arrival, last_arrival;
  bool have_write;
  uint64_t stopped_at_ns, resumed_at_ns;
  uint64_t nosig_at_ns;
};

struct ach {
  bool on;
  struct mv_ipc_map m;
  struct mv_ipc_audio_slot* blk; /* 1 ブロック分（samples は一度だけ作る） */
  uint64_t stop_ns, resume_ns;
  bool writing;
  uint32_t sig;
  uint32_t rtp0;
  uint64_t seq, blocks, skipped, first_arrival, last_arrival;
  bool have_write;
  uint64_t stopped_at_ns, resumed_at_ns;
};

static struct {
  char prefix[MV_IPC_PREFIX_MAX + 1];
  bool want_ch[MV_IPC_VIDEO_CHANNELS + 1];
  bool audio;
  double duration;
  int nosig_ms;
  unsigned mode;
  bool unlink_at_exit;
  bool bar;
  enum mv_ipc_ch_state off_state;
  const char* summary;
  const char* events;
  uint64_t stop_ns[MV_IPC_VIDEO_CHANNELS + 1]; /* 添字 0 は音声 */
  uint64_t resume_ns[MV_IPC_VIDEO_CHANNELS + 1];
} g;

static volatile sig_atomic_t g_stop;
static void on_signal(int s) {
  (void)s;
  g_stop = 1;
}

static FILE* g_ev;
static uint64_t g_t0;
static struct vch g_v[MV_IPC_VIDEO_CHANNELS + 1];
static struct ach g_a;
static struct mv_ipc_format g_fmt;
static uint8_t g_bar[BAR_PIXELS / 2 * 5];

static uint64_t mono_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}
static uint64_t real_now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

/* 開始から k 番目のフィールドの時刻（ns）＝ k × 1001/60000 秒。60000 フィールド＝1001 秒ちょうどで
 * 区切って整数で計算する（積の桁あふれを避け、丸めを累積させない） */
static uint64_t field_ns(uint64_t k) {
  const uint64_t blk = RATE_DEN * NS_PER_S;
  return (k / RATE_NUM) * blk + ((k % RATE_NUM) * blk) / RATE_NUM;
}
/* field_ns(k) ≦ t となる最大の k */
static uint64_t field_index_at(uint64_t t) {
  const uint64_t blk = RATE_DEN * NS_PER_S;
  uint64_t k = (t / blk) * RATE_NUM + ((t % blk) * RATE_NUM) / blk;
  while (field_ns(k + 1) <= t) k++;
  while (k > 0 && field_ns(k) > t) k--;
  return k;
}

static double rel_s(uint64_t t) { return t >= g_t0 && g_t0 ? (double)(t - g_t0) / 1e9 : 0.0; }

static void event(uint64_t t, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void event(uint64_t t, const char* fmt, ...) {
  char msg[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  printf("[%9.3f] %s\n", rel_s(t), msg);
  fflush(stdout);
  if (g_ev) {
    fprintf(g_ev, "%.3f\t%.3f\t%s\n", rel_s(t), (double)t / 1e6, msg);
    fflush(g_ev);
  }
}

static void usage(void) {
  printf(
      "使い方: shm-feeder [--prefix NAME] [--channels 1,2,3,4|none] [--audio on|off] [--duration SEC]\n"
      "                   [--stop CH@SEC]... [--resume CH@SEC]... [--nosig-ms MS] [--bar on|off]\n"
      "                   [--off-state disabled|unconfigured] [--mode OCTAL] [--unlink]\n"
      "                   [--summary FILE] [--events FILE]\n"
      "  --prefix     共有メモリの名前の接頭辞（既定 %s。受信部と同じ名前を使うときは受信部を止めておく）\n"
      "  --channels   書く映像の系統（既定 1,2,3,4。none で映像なし）。無い系統は --off-state の状態にする\n"
      "  --duration   書く秒数（既定 0＝Ctrl-C まで）\n"
      "  --stop       CH@SEC: 系統 CH（1〜4、a＝音声）の書き込みを SEC 秒で止める（FR-CMP-12 の確認用）\n"
      "  --resume     CH@SEC: 止めた系統を SEC 秒で再開する\n"
      "  --nosig-ms   止めてから受信状態を「信号なし」にするまで（既定 1000。FR-GUI-11 の模擬）\n"
      "  --bar        動く縦棒（既定 on）\n"
      "  --mode       作るときの権限（既定 0640。受信部と同じ）\n"
      "  --unlink     終了時に共有メモリを消す（既定は消さない。受信部と同じ）\n",
      MV_IPC_PREFIX_DEFAULT);
}

/* "CH@SEC" を読む。CH は 1〜4、a（音声）。idx は 0＝音声 */
static int parse_at(const char* v, int* idx, uint64_t* ns) {
  const char* at = strchr(v, '@');
  if (!at) return -1;
  const size_t n = (size_t)(at - v);
  if (n == 1 && v[0] >= '1' && v[0] <= '0' + MV_IPC_VIDEO_CHANNELS)
    *idx = v[0] - '0';
  else if ((n == 1 && (v[0] == 'a' || v[0] == 'A')) || (n == 5 && !strncasecmp(v, "audio", 5)))
    *idx = 0;
  else
    return -1;
  char* end = NULL;
  const double s = strtod(at + 1, &end);
  if (end == at + 1 || *end || !(s >= 0.0) || s > 86400.0) return -1;
  *ns = (uint64_t)llround(s * 1e9);
  return 0;
}

static bool on_off(const char* v) {
  return !(strcasecmp(v, "off") == 0 || strcmp(v, "0") == 0 || strcasecmp(v, "no") == 0);
}

static int parse_args(int argc, char** argv) {
  snprintf(g.prefix, sizeof(g.prefix), "%s", MV_IPC_PREFIX_DEFAULT);
  for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++) g.want_ch[c] = true;
  g.audio = true;
  g.nosig_ms = 1000;
  g.mode = 0640;
  g.bar = true;
  g.off_state = MV_IPC_CH_DISABLED;
  for (int c = 0; c <= MV_IPC_VIDEO_CHANNELS; c++) g.stop_ns[c] = g.resume_ns[c] = NONE;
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
      if (strcasecmp(v, "none") != 0) {
        for (const char* p = v; *p; p++) {
          if (*p >= '1' && *p <= '0' + MV_IPC_VIDEO_CHANNELS)
            g.want_ch[*p - '0'] = true;
          else if (*p != ',' && *p != ' ') {
            fprintf(stderr, "--channels は 1〜%d をカンマで区切る（none で映像なし）\n", MV_IPC_VIDEO_CHANNELS);
            return -1;
          }
        }
      }
    } else if (!strcmp(a, "--audio")) {
      NEEDV();
      g.audio = on_off(v);
    } else if (!strcmp(a, "--duration")) {
      NEEDV();
      char* end = NULL;
      g.duration = strtod(v, &end);
      if (end == v || *end || !(g.duration >= 0.0) || g.duration > 864000.0) {
        fprintf(stderr, "--duration は 0〜864000（秒）\n");
        return -1;
      }
    } else if (!strcmp(a, "--stop") || !strcmp(a, "--resume")) {
      NEEDV();
      int idx;
      uint64_t ns;
      if (parse_at(v, &idx, &ns) < 0) {
        fprintf(stderr, "%s は CH@SEC（CH は 1〜%d または a）: %s\n", a, MV_IPC_VIDEO_CHANNELS, v);
        return -1;
      }
      if (a[2] == 's')
        g.stop_ns[idx] = ns;
      else
        g.resume_ns[idx] = ns;
    } else if (!strcmp(a, "--nosig-ms")) {
      NEEDV();
      g.nosig_ms = atoi(v);
      if (g.nosig_ms < 100 || g.nosig_ms > 60000) {
        fprintf(stderr, "--nosig-ms は 100〜60000\n");
        return -1;
      }
    } else if (!strcmp(a, "--bar")) {
      NEEDV();
      g.bar = on_off(v);
    } else if (!strcmp(a, "--off-state")) {
      NEEDV();
      if (!strcasecmp(v, "disabled"))
        g.off_state = MV_IPC_CH_DISABLED;
      else if (!strcasecmp(v, "unconfigured"))
        g.off_state = MV_IPC_CH_UNCONFIGURED;
      else {
        fprintf(stderr, "--off-state は disabled または unconfigured\n");
        return -1;
      }
    } else if (!strcmp(a, "--mode")) {
      NEEDV();
      char* end = NULL;
      const unsigned long m = strtoul(v, &end, 8);
      if (end == v || *end || m > 0777) {
        fprintf(stderr, "--mode は 8 進数（例 0640）\n");
        return -1;
      }
      g.mode = (unsigned)m;
    } else if (!strcmp(a, "--unlink")) {
      g.unlink_at_exit = true;
    } else if (!strcmp(a, "--summary")) {
      NEEDV();
      g.summary = v;
    } else if (!strcmp(a, "--events")) {
      NEEDV();
      g.events = v;
    } else if (!strcmp(a, "--help")) {
      usage();
      return 1;
    } else {
      fprintf(stderr, "不明な引数: %s\n", a);
      return -1;
    }
#undef NEEDV
  }
  for (int c = 0; c <= MV_IPC_VIDEO_CHANNELS; c++) {
    if (g.resume_ns[c] == NONE) continue;
    if (g.stop_ns[c] == NONE || g.resume_ns[c] <= g.stop_ns[c]) {
      fprintf(stderr, "--resume は同じ系統の --stop より後の時刻にしてください（%s）\n",
              c ? "映像" : "音声");
      return -1;
    }
  }
  return 0;
}

/* RFC 4175 の 4:2:2 10bit の pgroup（2 画素＝5 バイト。Cb Y0 Cr Y1 の順にビッグエンディアンで詰める） */
static void pg_pack(uint8_t* p, unsigned cb, unsigned y0, unsigned cr, unsigned y1) {
  p[0] = (uint8_t)(cb >> 2);
  p[1] = (uint8_t)(((cb & 0x3u) << 6) | (y0 >> 4));
  p[2] = (uint8_t)(((y0 & 0xFu) << 4) | (cr >> 6));
  p[3] = (uint8_t)(((cr & 0x3Fu) << 2) | (y1 >> 8));
  p[4] = (uint8_t)(y1 & 0xFFu);
}

static uint8_t* build_field(int ch) {
  uint8_t* b = malloc(F_SIZE);
  if (!b) return NULL;
  uint8_t pg[5];
  pg_pack(pg, k_color[ch][0], k_color[ch][1], k_color[ch][2], k_color[ch][1]);
  for (size_t i = 0; i + 5 <= F_LINESIZE; i += 5) memcpy(b + i, pg, 5);
  for (uint32_t l = 1; l < F_LINES; l++) memcpy(b + (size_t)l * F_LINESIZE, b, F_LINESIZE);
  return b;
}

/* ライン先頭の印（送信プログラム mtl-st2110-tx の fill_field と同じ並び） */
static void put_tags(uint8_t* f, uint32_t counter, bool second, int ch) {
  for (uint32_t l = 0; l < F_LINES; l++) {
    uint8_t* p = f + (size_t)l * F_LINESIZE;
    p[0] = 'M';
    p[1] = 'V';
    p[2] = 'T';
    p[3] = 'X';
    p[4] = (uint8_t)(counter >> 24);
    p[5] = (uint8_t)(counter >> 16);
    p[6] = (uint8_t)(counter >> 8);
    p[7] = (uint8_t)counter;
    p[8] = (uint8_t)(l >> 8);
    p[9] = (uint8_t)l;
    p[10] = second ? 1 : 0;
    p[11] = (uint8_t)ch;
  }
}

static void put_bar(uint8_t* f, uint64_t k) {
  const uint32_t span = F_WIDTH - BAR_X0 - BAR_PIXELS;
  const uint32_t x = (BAR_X0 + (uint32_t)((k * BAR_STEP) % span)) & ~1u; /* pgroup（2 画素）の境界 */
  const size_t off = (size_t)x / 2 * 5;
  for (uint32_t l = 0; l < F_LINES; l++) memcpy(f + (size_t)l * F_LINESIZE + off, g_bar, sizeof(g_bar));
}

/* 1 ブロック分の試験音（L24 を左詰めの S32 にした値。受信部が共有メモリに書く形と同じ） */
static void build_audio(struct mv_ipc_audio_slot* b) {
  for (uint32_t i = 0; i < A_FRAMES; i++)
    for (uint32_t k = 0; k < A_CH; k++) {
      const double amp = 0.5 / (double)(1u << k);
      const double t = (double)i / (double)A_RATE;
      const double x = amp * sin(2.0 * M_PI * 1000.0 * (double)(k + 1) * t);
      const int32_t s24 = (int32_t)lrint(x * 8388607.0);
      b->samples[i * A_CH + k] = (int32_t)((uint32_t)s24 << 8);
    }
}

/* その時刻に書くか（--stop の時刻以降、--resume の時刻より前は書かない） */
static bool active_at(uint64_t rel, uint64_t stop, uint64_t resume) {
  if (stop == NONE || rel < stop) return true;
  return resume != NONE && rel >= resume;
}

/* 同じ名前の共有メモリを、動いている別のプロセスが書いていないか */
static int check_no_live_writer(void) {
  for (int ch = 0; ch <= MV_IPC_VIDEO_CHANNELS; ch++) {
    struct mv_ipc_map m;
    char err[256];
    if (mv_ipc_open_reader(&m, g.prefix, ch, err, sizeof(err)) < 0) continue; /* 無い・版違い */
    int32_t pid;
    uint64_t hb;
    if (ch) {
      pid = atomic_load_explicit(&mv_ipc_vh(&m)->producer_pid, memory_order_acquire);
      hb = atomic_load_explicit(&mv_ipc_vh(&m)->heartbeat_mono_ns, memory_order_acquire);
    } else {
      pid = atomic_load_explicit(&mv_ipc_ah(&m)->producer_pid, memory_order_acquire);
      hb = atomic_load_explicit(&mv_ipc_ah(&m)->heartbeat_mono_ns, memory_order_acquire);
    }
    char name[sizeof(m.name)];
    snprintf(name, sizeof(name), "%s", m.name);
    mv_ipc_close(&m, false);
    const uint64_t now = mono_now();
    const bool fresh = hb && (now < hb || now - hb <= (uint64_t)MV_IPC_PRODUCER_TIMEOUT_MS * NS_PER_MS);
    const bool alive = pid > 0 && pid != (int32_t)getpid() && (kill((pid_t)pid, 0) == 0 || errno == EPERM);
    if (fresh && alive) {
      fprintf(stderr,
              "共有メモリ %s は動いている別のプロセス（pid %d）が書いています（受信部か別の供給器）。\n"
              "何もせずに終わります。--prefix を変えるか、そのプロセスを止めてから実行してください。\n",
              name, (int)pid);
      return -1;
    }
  }
  return 0;
}

static void set_sig_v(struct vch* c, uint32_t sig) {
  if (c->sig == sig) return;
  c->sig = sig;
  mv_ipc_set_sig(&c->m, (enum mv_ipc_sig)sig);
}
static void set_sig_a(struct ach* a, uint32_t sig) {
  if (a->sig == sig) return;
  a->sig = sig;
  mv_ipc_set_sig(&a->m, (enum mv_ipc_sig)sig);
}

/* 映像 1 系統の k 番目のフィールド */
static void video_tick(struct vch* c, uint64_t k, uint64_t rel) {
  const bool want = active_at(rel, c->stop_ns, c->resume_ns);
  if (want != c->writing) {
    c->writing = want;
    const uint64_t now = mono_now();
    if (!want) {
      c->stopped_at_ns = now;
      event(now, "系統%d: 書き込みを止めた（--stop。heartbeat と「有効」はそのまま。最後のフィールドの到着から "
                 "%.1f ms）",
            c->ch, c->have_write ? (double)(now - c->last_arrival) / 1e6 : 0.0);
    } else {
      c->resumed_at_ns = now;
      event(now, "系統%d: 書き込みを再開した（--resume）", c->ch);
    }
  }
  if (!want) return;
  const bool second = (k & 1u) != 0;
  const uint64_t seq = ++c->seq;
  uint8_t* dst = mv_ipc_video_begin(&c->m, seq);
  const uint64_t arrival = mono_now(); /* 受信部の「MTL からフィールドを受け取った時刻」に当たる */
  memcpy(dst, c->src, F_SIZE);
  put_tags(dst, (uint32_t)k, second, c->ch);
  if (g.bar) put_bar(dst, k);
  struct mv_ipc_video_slot meta;
  memset(&meta, 0, sizeof(meta));
  meta.seq = seq;
  meta.arrival_mono_ns = arrival;
  meta.arrival_real_ns = real_now();
  meta.rtp_timestamp = c->rtp0 + (uint32_t)((k * RTP_X2_PER_FIELD) / 2u);
  meta.second_field = second ? 1 : 0;
  meta.complete = 1;
  meta.fmt = g_fmt;
  mv_ipc_video_commit(&c->m, &meta);
  if (!c->have_write) c->first_arrival = arrival;
  c->have_write = true;
  c->last_arrival = arrival;
  c->fields++;
  if (c->sig != MV_IPC_SIG_RECEIVING) {
    if (c->sig == MV_IPC_SIG_NO_SIGNAL) event(arrival, "系統%d: 受信状態 信号なし → 受信中", c->ch);
    set_sig_v(c, MV_IPC_SIG_RECEIVING);
  }
}

static void audio_tick(struct ach* a, uint64_t j, uint64_t rel) {
  const bool want = active_at(rel, a->stop_ns, a->resume_ns);
  if (want != a->writing) {
    a->writing = want;
    const uint64_t now = mono_now();
    if (!want) {
      a->stopped_at_ns = now;
      event(now, "音声: 書き込みを止めた（--stop）");
    } else {
      a->resumed_at_ns = now;
      event(now, "音声: 書き込みを再開した（--resume）");
    }
  }
  if (!want) return;
  const uint64_t arrival = mono_now();
  a->blk->seq = ++a->seq;
  a->blk->arrival_mono_ns = arrival;
  a->blk->arrival_real_ns = real_now();
  a->blk->rtp_timestamp = a->rtp0 + (uint32_t)(j * A_FRAMES);
  a->blk->frames = A_FRAMES;
  a->blk->channels = A_CH;
  a->blk->sample_rate = A_RATE;
  a->blk->complete = 1;
  mv_ipc_audio_publish(&a->m, a->blk);
  if (!a->have_write) a->first_arrival = arrival;
  a->have_write = true;
  a->last_arrival = arrival;
  a->blocks++;
  if (a->sig != MV_IPC_SIG_RECEIVING) set_sig_a(a, MV_IPC_SIG_RECEIVING);
}

/* 止めた系統の受信状態を、--nosig-ms の後に「信号なし」にする（受信部の FR-GUI-11 の判定の模擬） */
static void check_nosig(uint64_t now, uint64_t start) {
  const uint64_t lim = (uint64_t)g.nosig_ms * NS_PER_MS;
  for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++) {
    struct vch* v = &g_v[c];
    if (!v->on || v->writing || v->sig == MV_IPC_SIG_NO_SIGNAL) continue;
    const uint64_t ref = v->have_write ? v->last_arrival : start;
    if (now >= ref && now - ref >= lim) {
      set_sig_v(v, MV_IPC_SIG_NO_SIGNAL);
      v->nosig_at_ns = now;
      event(now, "系統%d: 受信状態 → 信号なし（最後のフィールドの到着から %.1f ms。FR-GUI-11 の模擬）", c,
            (double)(now - ref) / 1e6);
    }
  }
  if (g_a.on && !g_a.writing && g_a.sig != MV_IPC_SIG_NO_SIGNAL) {
    const uint64_t ref = g_a.have_write ? g_a.last_arrival : start;
    if (now >= ref && now - ref >= lim) {
      set_sig_a(&g_a, MV_IPC_SIG_NO_SIGNAL);
      event(now, "音声: 受信状態 → 信号なし");
    }
  }
}

static double cpu_s(const struct rusage* r) {
  return (double)r->ru_utime.tv_sec + (double)r->ru_utime.tv_usec / 1e6 + (double)r->ru_stime.tv_sec +
         (double)r->ru_stime.tv_usec / 1e6;
}

static void sleep_until(uint64_t t) {
  struct timespec ts = {(time_t)(t / NS_PER_S), (long)(t % NS_PER_S)};
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR && !g_stop) {
  }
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
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal; /* SA_RESTART を付けない（clock_nanosleep を EINTR で抜ける） */
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  if (check_no_live_writer() < 0) return 3;

  /* 形式（1 枚ごとに付ける。受信部が 1080i59.94 10bit を受けたときと同じ値） */
  memset(&g_fmt, 0, sizeof(g_fmt));
  g_fmt.width = F_WIDTH;
  g_fmt.height = F_HEIGHT;
  g_fmt.lines = F_LINES;
  g_fmt.linesize = F_LINESIZE;
  g_fmt.data_size = F_SIZE;
  g_fmt.interlaced = 1;
  g_fmt.depth = 10;
  g_fmt.pixfmt = MV_IPC_PIX_RFC4175_BE;
  g_fmt.sampling = 1;
  g_fmt.rate_num = (uint32_t)RATE_NUM;
  g_fmt.rate_den = (uint32_t)RATE_DEN;
  for (size_t i = 0; i + 5 <= sizeof(g_bar); i += 5) pg_pack(g_bar + i, 512, 940, 512, 940);

  /* 受信部と同じく 5 つすべてを作る。epoch も受信部と同じ作り方 */
  const uint64_t epoch = (real_now() ^ ((uint64_t)getpid() << 32)) | 1u;
  char err[256];
  int rc = 3;
  for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++) {
    struct vch* v = &g_v[c];
    v->ch = c;
    v->on = g.want_ch[c];
    v->m.fd = -1;
    v->stop_ns = g.stop_ns[c];
    v->resume_ns = g.resume_ns[c];
    v->writing = true;
    v->rtp0 = (uint32_t)(epoch >> 16) + (uint32_t)c * 0x10000000u;
    if (mv_ipc_video_create(&v->m, g.prefix, c, epoch, (mode_t)g.mode, err, sizeof(err)) < 0) {
      fprintf(stderr, "共有メモリを作れません: %s\n", err);
      goto out;
    }
    if (v->on) {
      if (!(v->src = build_field(c))) {
        fprintf(stderr, "メモリが足りません\n");
        goto out;
      }
      mv_ipc_video_set_state(&v->m, MV_IPC_CH_ACTIVE, &g_fmt, "shm-feeder", NULL);
      set_sig_v(v, MV_IPC_SIG_WAITING);
    } else {
      mv_ipc_video_set_state(&v->m, g.off_state, NULL, NULL, NULL);
    }
  }
  g_a.on = g.audio;
  g_a.m.fd = -1;
  g_a.stop_ns = g.stop_ns[0];
  g_a.resume_ns = g.resume_ns[0];
  g_a.writing = true;
  g_a.rtp0 = (uint32_t)(epoch >> 24);
  if (mv_ipc_audio_create(&g_a.m, g.prefix, epoch, (mode_t)g.mode, err, sizeof(err)) < 0) {
    fprintf(stderr, "共有メモリを作れません: %s\n", err);
    goto out;
  }
  if (g_a.on) {
    if (!(g_a.blk = calloc(1, sizeof(*g_a.blk)))) goto out;
    build_audio(g_a.blk);
    struct mv_ipc_audio_format af;
    memset(&af, 0, sizeof(af));
    af.sample_rate = A_RATE;
    af.channels_out = A_CH;
    af.channels_in = A_CH;
    af.bits = 24;
    af.ptime_us = 1000; /* 1b の試験の音声（lb-audio-ptime1.sdp）と同じ値。中身には影響しない */
    mv_ipc_audio_set_state(&g_a.m, MV_IPC_CH_ACTIVE, &af, "shm-feeder", NULL);
    set_sig_a(&g_a, MV_IPC_SIG_WAITING);
  } else {
    mv_ipc_audio_set_state(&g_a.m, g.off_state, NULL, NULL, NULL);
  }

  printf("共有メモリ: /dev/shm/%s-video1〜%d（各 %zu バイト）、/dev/shm/%s-audio（%zu バイト）、権限 %03o、"
         "epoch %016" PRIx64 "\n",
         g.prefix, MV_IPC_VIDEO_CHANNELS, mv_ipc_video_total_size(), g.prefix, mv_ipc_audio_total_size(),
         g.mode, epoch);
  printf("映像: 系統");
  for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++)
    printf(" %d=%s", c, g_v[c].on ? "書く" : mv_ipc_ch_state_ja((uint32_t)g.off_state));
  printf("（1920x1080 interlace、1 フィールド %u バイト、60000/1001 フィールド/秒、縦棒 %s）\n", F_SIZE,
         g.bar ? "あり" : "なし");
  printf("音声: %s\n", g_a.on ? "48kHz 2ch、10ms ごと（ch1 1kHz −6.02 dBFS、ch2 2kHz −12.04 dBFS）" : "書かない");

  /* 開始。最初のフィールドを 50ms 後に置く */
  struct rusage ru0, ru1;
  getrusage(RUSAGE_SELF, &ru0);
  g_t0 = mono_now() + 50 * NS_PER_MS;
  const uint64_t end_rel = g.duration > 0 ? (uint64_t)llround(g.duration * 1e9) : NONE;
  event(g_t0, "供給を開始しました（%s）", g.duration > 0 ? "時間指定あり" : "Ctrl-C まで");
  const uint64_t late_skip = field_ns(2); /* 2 フィールド（約 33.4ms）を超えて遅れたら飛ぶ */
  uint64_t kv = 0, ja = 0, ticks = 0, skipped = 0, last_hb = 0;
  uint64_t late_max = 0, late_over2 = 0, late_over5 = 0, work_sum = 0, work_max = 0;
  while (!g_stop) {
    uint64_t next = field_ns(kv);
    if (g_a.on && ja * A_BLOCK_NS < next) next = ja * A_BLOCK_NS;
    if (end_rel != NONE && next >= end_rel) break;
    sleep_until(g_t0 + next);
    if (g_stop) break;
    const uint64_t now = mono_now();
    const uint64_t rel = now > g_t0 ? now - g_t0 : 0;
    /* 音声: 期限の来たブロックを書く（大きく遅れたら飛ぶ） */
    if (g_a.on && ja * A_BLOCK_NS <= rel) {
      if (rel - ja * A_BLOCK_NS > A_LATE_SKIP_NS) {
        const uint64_t nj = rel / A_BLOCK_NS;
        g_a.skipped += nj - ja;
        ja = nj;
      }
      while (ja * A_BLOCK_NS <= rel && (end_rel == NONE || ja * A_BLOCK_NS < end_rel)) {
        audio_tick(&g_a, ja, ja * A_BLOCK_NS);
        ja++;
      }
    }
    /* 映像: 期限の来たフィールド（1 周に 1 枚。遅れていれば次の周ですぐに次を書く） */
    const uint64_t target = field_ns(kv);
    if (target <= rel) {
      uint64_t late = rel - target;
      if (late > late_skip) {
        const uint64_t nk = field_index_at(rel);
        skipped += nk - kv;
        kv = nk;
        late = rel - field_ns(kv);
      }
      if (late > late_max) late_max = late;
      if (late > 2 * NS_PER_MS) late_over2++;
      if (late > 5 * NS_PER_MS) late_over5++;
      for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++)
        if (g_v[c].on) video_tick(&g_v[c], kv, field_ns(kv));
      const uint64_t w = mono_now() - now;
      work_sum += w;
      if (w > work_max) work_max = w;
      ticks++;
      kv++;
    }
    /* heartbeat（5 つすべて。受信部と同じ 100ms ごと）と、止めた系統の受信状態 */
    if (!last_hb || now - last_hb >= HB_NS) {
      for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++) mv_ipc_heartbeat(&g_v[c].m, now);
      mv_ipc_heartbeat(&g_a.m, now);
      last_hb = now;
    }
    check_nosig(now, g_t0);
  }
  const uint64_t t_end = mono_now();
  getrusage(RUSAGE_SELF, &ru1);
  event(t_end, "終了（映像 %" PRIu64 " 周期、飛ばした周期 %" PRIu64 "）", ticks, skipped);

  /* 集計 */
  {
    FILE* f = g.summary ? fopen(g.summary, "w") : NULL;
    if (g.summary && !f) fprintf(stderr, "summary を書けません: %s（%s）\n", g.summary, strerror(errno));
    FILE* outs[2] = {stdout, f};
    const double wall = t_end > g_t0 ? (double)(t_end - g_t0) / 1e9 : 0.0;
    const double cu = (double)ru1.ru_utime.tv_sec + (double)ru1.ru_utime.tv_usec / 1e6 -
                      ((double)ru0.ru_utime.tv_sec + (double)ru0.ru_utime.tv_usec / 1e6);
    const double cs = cpu_s(&ru1) - cpu_s(&ru0) - cu;
    for (int o = 0; o < 2; o++) {
      FILE* x = outs[o];
      if (!x) continue;
      if (x == stdout) printf("--- 集計 ---\n");
      fprintf(x, "feeder.prefix=%s\nfeeder.epoch=%016" PRIx64 "\n", g.prefix, epoch);
      fprintf(x, "feeder.seconds=%.3f\nfeeder.rate=60000/1001\nfeeder.ticks=%" PRIu64 "\nfeeder.skipped_ticks=%" PRIu64
                 "\n",
              wall, ticks, skipped);
      fprintf(x, "feeder.wake_late_ms_max=%.3f\nfeeder.wake_late_over_2ms=%" PRIu64
                 "\nfeeder.wake_late_over_5ms=%" PRIu64 "\n",
              (double)late_max / 1e6, late_over2, late_over5);
      fprintf(x, "feeder.work_ms_avg=%.3f\nfeeder.work_ms_max=%.3f\n",
              ticks ? (double)work_sum / (double)ticks / 1e6 : 0.0, (double)work_max / 1e6);
      fprintf(x, "feeder.cpu_user_s=%.3f\nfeeder.cpu_sys_s=%.3f\nfeeder.cpu_pct=%.1f\n", cu, cs,
              wall > 0 ? (cu + cs) / wall * 100.0 : 0.0);
      fprintf(x, "feeder.copy_mb_per_s=%.1f\n",
              wall > 0 ? (double)F_SIZE * (double)(g_v[1].fields + g_v[2].fields + g_v[3].fields + g_v[4].fields) /
                             wall / 1e6
                       : 0.0);
      for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++) {
        const struct vch* v = &g_v[c];
        fprintf(x, "feeder.ch%d.on=%d\nfeeder.ch%d.fields=%" PRIu64 "\n", c, v->on ? 1 : 0, c, v->fields);
        const double span = v->fields >= 2 ? (double)(v->last_arrival - v->first_arrival) / 1e9 : 0.0;
        fprintf(x, "feeder.ch%d.rate_fps=%.3f\n", c, span > 0 ? (double)(v->fields - 1) / span : 0.0);
        if (v->stopped_at_ns) fprintf(x, "feeder.ch%d.stopped_at_s=%.3f\n", c, rel_s(v->stopped_at_ns));
        if (v->nosig_at_ns) fprintf(x, "feeder.ch%d.nosig_at_s=%.3f\n", c, rel_s(v->nosig_at_ns));
        if (v->resumed_at_ns) fprintf(x, "feeder.ch%d.resumed_at_s=%.3f\n", c, rel_s(v->resumed_at_ns));
      }
      const double aspan = g_a.blocks >= 2 ? (double)(g_a.last_arrival - g_a.first_arrival) / 1e9 : 0.0;
      fprintf(x, "feeder.audio.on=%d\nfeeder.audio.blocks=%" PRIu64 "\nfeeder.audio.skipped_blocks=%" PRIu64 "\n",
              g_a.on ? 1 : 0, g_a.blocks, g_a.skipped);
      fprintf(x, "feeder.audio.rate_hz=%.1f\n",
              aspan > 0 ? (double)(g_a.blocks - 1) * (double)A_FRAMES / aspan : 0.0);
      if (g_a.stopped_at_ns) fprintf(x, "feeder.audio.stopped_at_s=%.3f\n", rel_s(g_a.stopped_at_ns));
    }
    if (f) fclose(f);
  }
  rc = 0;
out:
  for (int c = 1; c <= MV_IPC_VIDEO_CHANNELS; c++) {
    if (g_v[c].m.base) {
      mv_ipc_mark_stopped(&g_v[c].m);
      mv_ipc_close(&g_v[c].m, g.unlink_at_exit);
    }
    free(g_v[c].src);
  }
  if (g_a.m.base) {
    mv_ipc_mark_stopped(&g_a.m);
    mv_ipc_close(&g_a.m, g.unlink_at_exit);
  }
  free(g_a.blk);
  if (g_ev) fclose(g_ev);
  return rc;
}
