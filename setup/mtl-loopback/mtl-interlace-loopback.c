/*
 * mtl-interlace-loopback.c
 *
 * MultiViewer ステップ0 追補4 ― MTL のインターレース受信のループバック実測
 * （検証用の試験プログラム。本体の実装ではない。本体は receiver/ にステップ1で実装する）
 *
 * 目的: 要件定義書 付録B（v4.3）で確定した受信方式の前提を、実行時の挙動で確かめる。
 *   1) interlaced=true で受信したバッファに入るのが 1 フィールド（540 ライン）であること
 *   2) second_field で第1／第2フィールドが区別できること
 *   3) フィールドが時刻順に到着すること（交互に並び、逆転しないこと）
 *   4) 各フィールドの rtp_timestamp が異なり、増分が 1 フィールド分であること
 *   5) 受信レートが 59.94 フィールド/秒であること
 *
 * 方式（根拠は上流 MTL v26.09 のソースとドキュメント）:
 *   - MTL の kernel socket バックエンドで、ループバックインターフェース lo を使い、
 *     同一プロセス内で st20p の送信（TX）→ 受信（RX）を行う。宛先は 127.0.0.1。
 *     上流は kernel:lo で st20p を送受信する設定例を同梱している
 *     （tests/tools/RxTxApp/script/kernel_socket_json/st20p.json）。
 *   - kernel socket の送信は AF_INET の UDP ソケットを SO_BINDTODEVICE で lo に結び付けて
 *     sendto する（lib/src/datapath/mt_dp_socket.c）。宛先が 127.0.0.1 なので、パケットは
 *     NIC に出ない。ネットワーク設定も変更しない。
 *   - インターレースの指定は上流 doc/design.md 6.6 に従う:
 *     interlaced=true、height=1080（全体の高さ）、fps=ST_FPS_P59_94（1秒あたりのフィールド数）。
 *     これは SDP の exactframerate=30000/1001 ＋ interlace に当たる。
 *   - ポートとアドレスは kernel:lo と 127.0.0.1 に固定する（NIC に流さないことを保証するため）。
 *   - MTL のうち、インターフェースの設定を変える処理（mt_socket_set_if_ip／set_if_up）は
 *     virtio_user（MTL_FLAG_VIRTIO_USER かつ DPDK_USER）でしか呼ばれず、本試験では通らない。
 *     EAL には --no-pci が付き（ポートが kernel socket だけのため。lib/src/dev/mt_dev.c）、
 *     PCI デバイスは探索されない。
 *
 * 安全確認: Hyper-V 上では DPDK の vdev_netvsc が自動で起動し、IP アドレスを持たない
 *   NetVSC インターフェースに TAP を被せる。SSH の NIC がこれに当たらないことを、MTL の
 *   初期化前に毎回確かめ、確かめられなければ実行しない（lb_netvsc_guard の説明を参照）。
 *
 * 送信内容: 各フィールドの全ラインの先頭 16 バイトに、送信側の通し番号（カウンタ）、
 *   ライン番号、送信時の second_field を埋め込み、残りを第1／第2フィールドで異なる値で
 *   塗りつぶす。受信側はこれを読み、「本当に別のフィールドが来ているか」と
 *   「1 つのバッファに 1 つのフィールドだけが入っているか」を確かめる。
 *   second_field は MTL が交互に設定する値（lib/src/st2110/pipeline/st20_pipeline_tx.c）を
 *   そのまま使い、アプリでは上書きしない。
 *
 * 映像形式: 1920x1080 interlace、YCbCr 4:2:2 10bit（ST20_FMT_YUV_422_10BIT）、59.94 フィールド/秒。
 *   アプリ側のバッファ形式は伝送形式そのもの（ST_FRAME_FMT_YUV422RFC4175PG2BE10）とし、
 *   MTL の形式変換を通さない（埋め込んだ値がそのまま届く）。
 *
 * 使い方: 通常は run-mtl-interlace-loopback.sh から呼ぶ（hugepages の一時確保とログ保存を行う）。
 *   mtl-interlace-loopback [--preflight] [--warmup 秒] [--seconds 秒] [--show 件数]
 *                          [--report ファイル] [--csv ファイル] [--lcores リスト]
 *   --preflight は安全確認だけを行って終了する（MTL を初期化しない）。
 *
 * 終了コード: 0=5項目すべて PASS（--preflight では実行可） / 1=FAIL あり /
 *             2=確認不可あり（FAIL なし） / 3=準備に失敗または安全確認で中止
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/socket.h>

#include <mtl_api.h>
#include <st_pipeline_api.h>

#define LB_PORT "kernel:lo"
#define LB_WIDTH 1920u
#define LB_HEIGHT 1080u               /* 全体の高さ（doc/design.md 6.6） */
#define LB_FIELD_LINES (LB_HEIGHT / 2u) /* 1 フィールドのライン数 */
#define LB_UDP_PORT 20000
#define LB_PAYLOAD_TYPE 112
#define LB_TAG_LEN 16
#define LB_FILL_FIRST 0x5Au
#define LB_FILL_SECOND 0xA5u
#define LB_RTP_CLOCK 90000.0
#define LB_FIELD_RATE (60000.0 / 1001.0)              /* 59.94 フィールド/秒 */
#define LB_RTP_PER_FIELD (LB_RTP_CLOCK / LB_FIELD_RATE) /* 1501.5 */
#define LB_MAX_REC 20000
#define LB_MAX_HIST 8

static const uint8_t lb_magic[4] = {'M', 'V', 'F', 'L'};
static const uint8_t lb_lo_ip[MTL_IP_ADDR_LEN] = {127, 0, 0, 1};

/* 受信した 1 フィールドの記録 */
struct lb_rec {
  uint64_t t_ns;        /* 受信時刻（CLOCK_MONOTONIC） */
  uint32_t height;      /* st_frame.height */
  uint32_t width;       /* st_frame.width */
  uint32_t data_height; /* st_frame_data_height() */
  uint32_t buf_lines;   /* data_size / linesize（バッファに実際に入っているライン数） */
  size_t linesize;
  size_t data_size;
  size_t buffer_size;
  bool interlaced;
  bool second_field; /* MTL が受信側で報告した second_field */
  uint32_t rtp;
  int status;
  uint32_t pkts_total;
  uint32_t pkts_recv;
  /* 画に埋め込んだ内容の検査結果 */
  bool tag_ok;          /* 先頭ラインのタグが読めた */
  uint32_t img_counter; /* 送信側の通し番号 */
  int img_second;       /* 送信時の second_field（0/1、読めなければ -1） */
  uint32_t lines_ok;    /* 同じフィールドのタグ・ライン番号・塗りつぶし値が揃っていたライン数 */
};

struct lb_ctx {
  mtl_handle mt;
  st20p_tx_handle tx;
  st20p_rx_handle rx;
  pthread_t tx_thread;
  bool tx_thread_started;
  uint32_t tx_count; /* 送信スレッドが MTL に渡したフィールド数（__atomic で読み書き） */
  uint32_t tx_cap0, tx_cap1; /* 記録の開始時・終了時の tx_count */
  uint64_t t_cap0, t_cap1;   /* 記録の開始時刻・終了時刻 */
  struct lb_rec* recs;
  uint32_t n_rec;
  uint32_t n_warmup;
  double warmup_s;
  double capture_s;
  int show;
  const char* report_path;
  const char* csv_path;
  char* lcores;
};

static int g_stop; /* __atomic で読み書きする（シグナルハンドラと複数スレッドから） */
static FILE* g_report;

static void lb_set_stop(void) { __atomic_store_n(&g_stop, 1, __ATOMIC_SEQ_CST); }
static bool lb_stopped(void) { return __atomic_load_n(&g_stop, __ATOMIC_SEQ_CST) != 0; }

static void lb_sig(int signo) {
  (void)signo;
  lb_set_stop();
}

/* 画面と報告ファイルの両方に出力する */
static void rp(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void rp(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stdout, fmt, ap);
  va_end(ap);
  if (g_report) {
    va_start(ap, fmt);
    vfprintf(g_report, fmt, ap);
    va_end(ap);
  }
}

static uint64_t lb_now_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void put_be32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}
static void put_be16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}
static uint32_t get_be32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
         (uint32_t)p[3];
}
static uint16_t get_be16(const uint8_t* p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/* 送信するフィールドに、通し番号・ライン番号・second_field を埋め込む */
static void lb_fill_field(struct st_frame* f, uint32_t counter, bool second) {
  const uint8_t fill = second ? LB_FILL_SECOND : LB_FILL_FIRST;
  const size_t ls = f->linesize[0];
  uint32_t lines = st_frame_data_height(f);
  if (!f->addr[0] || ls < LB_TAG_LEN + 1) return;
  if (f->data_size && (size_t)lines * ls > f->data_size) lines = (uint32_t)(f->data_size / ls);
  uint8_t* base = (uint8_t*)f->addr[0];
  for (uint32_t l = 0; l < lines; l++) {
    uint8_t* p = base + (size_t)l * ls;
    memset(p, fill, ls);
    memcpy(p, lb_magic, sizeof(lb_magic));
    put_be32(p + 4, counter);
    put_be16(p + 8, (uint16_t)l);
    p[10] = second ? 1 : 0;
    p[11] = fill;
    put_be32(p + 12, counter ^ 0xA5A5A5A5u);
  }
}

/* 受信したフィールドの中身を検査する */
static void lb_check_field(const struct st_frame* f, struct lb_rec* r) {
  r->tag_ok = false;
  r->img_counter = 0;
  r->img_second = -1;
  r->lines_ok = 0;
  r->buf_lines = 0;
  const size_t ls = f->linesize[0];
  if (!f->addr[0] || ls < LB_TAG_LEN + 1) return;
  r->buf_lines = (uint32_t)(f->data_size / ls);
  const uint8_t* base = (const uint8_t*)f->addr[0];
  if (memcmp(base, lb_magic, sizeof(lb_magic)) != 0) return;
  const uint32_t c0 = get_be32(base + 4);
  if (get_be32(base + 12) != (c0 ^ 0xA5A5A5A5u)) return;
  const uint8_t s0 = base[10];
  const uint8_t fill0 = base[11];
  if (s0 > 1) return;
  r->tag_ok = true;
  r->img_counter = c0;
  r->img_second = s0;
  for (uint32_t l = 0; l < r->buf_lines; l++) {
    const uint8_t* p = base + (size_t)l * ls;
    if (memcmp(p, lb_magic, sizeof(lb_magic)) != 0) continue;
    if (get_be32(p + 4) != c0 || get_be16(p + 8) != (uint16_t)l) continue;
    if (p[10] != s0 || p[11] != fill0) continue;
    if (p[LB_TAG_LEN] != fill0 || p[ls / 2] != fill0 || p[ls - 1] != fill0) continue;
    r->lines_ok++;
  }
}

/* 送信スレッド: MTL からバッファを受け取り、内容を書いて返す（送出のタイミングは MTL が決める） */
static void* lb_tx_thread(void* arg) {
  struct lb_ctx* c = arg;
  while (!lb_stopped()) {
    struct st_frame* f = st20p_tx_get_frame(c->tx);
    if (!f) continue; /* ブロック待ちのタイムアウト */
    const bool second = f->second_field; /* MTL が交互に設定した値をそのまま使う */
    lb_fill_field(f, __atomic_load_n(&c->tx_count, __ATOMIC_RELAXED), second);
    st20p_tx_put_frame(c->tx, f);
    __atomic_add_fetch(&c->tx_count, 1, __ATOMIC_RELAXED);
  }
  return NULL;
}

static const char* lb_status_str(int s) {
  switch (s) {
    case ST_FRAME_STATUS_COMPLETE:
      return "complete";
    case ST_FRAME_STATUS_RECONSTRUCTED:
      return "reconstructed";
    case ST_FRAME_STATUS_CORRUPTED:
      return "corrupted";
    default:
      return "other";
  }
}

enum lb_judge { LB_PASS = 0, LB_FAIL, LB_NA };
static const char* lb_judge_str(enum lb_judge j) {
  return j == LB_PASS ? "PASS" : (j == LB_FAIL ? "FAIL" : "確認不可");
}

static void lb_write_csv(const struct lb_ctx* c) {
  if (!c->csv_path) return;
  FILE* fp = fopen(c->csv_path, "w");
  if (!fp) {
    fprintf(stderr, "CSV を書けません: %s (%s)\n", c->csv_path, strerror(errno));
    return;
  }
  fprintf(fp,
          "idx,t_ms,height,width,data_height,buf_lines,linesize,data_size,buffer_size,interlaced,"
          "second_field,rtp_timestamp,status,pkts_total,pkts_recv,tag_ok,img_counter,"
          "img_second,lines_ok\n");
  const uint64_t t0 = c->n_rec ? c->recs[0].t_ns : 0;
  for (uint32_t i = 0; i < c->n_rec; i++) {
    const struct lb_rec* r = &c->recs[i];
    fprintf(fp, "%u,%.3f,%u,%u,%u,%u,%zu,%zu,%zu,%d,%d,%u,%s,%u,%u,%d,%u,%d,%u\n", i,
            (double)(r->t_ns - t0) / 1e6, r->height, r->width, r->data_height, r->buf_lines,
            r->linesize, r->data_size, r->buffer_size, (int)r->interlaced,
            (int)r->second_field, r->rtp, lb_status_str(r->status), r->pkts_total,
            r->pkts_recv, (int)r->tag_ok, r->img_counter, r->img_second, r->lines_ok);
  }
  fclose(fp);
}

/* 集計と判定。戻り値は終了コード（0/1/2） */
static int lb_analyze(const struct lb_ctx* c, const struct st20_tx_user_stats* ts, bool ts_ok,
                      const struct st20_rx_user_stats* rs, bool rs_ok) {
  const uint32_t n = c->n_rec;
  const struct lb_rec* R = c->recs;

  rp("\n=============================================================================\n");
  rp(" MTL インターレース受信のループバック実測（ステップ0 追補4）\n");
  rp("=============================================================================\n");
  rp(" MTL                : %s\n", mtl_version());
  rp(" バックエンド       : kernel socket（%s、宛先 127.0.0.1:%d。パケットは NIC に出ない）\n",
     LB_PORT, LB_UDP_PORT);
  rp(" 送信の指定         : %ux%u interlaced、ST_FPS_P59_94（59.94 フィールド/秒 = "
     "exactframerate 30000/1001 + interlace）、YCbCr 4:2:2 10bit、BPM\n",
     LB_WIDTH, LB_HEIGHT);
  rp(" 受信の指定         : 同上、interlaced=true、出力形式は伝送形式のまま（変換なし）\n");
  rp(" 計測               : 立ち上がり %.0f 秒を捨て、続く %.0f 秒を記録\n", c->warmup_s,
     c->capture_s);
  /* 送信スレッドは停止・join 済みのため、ここでは通常の読み出しでよい */
  rp(" 送信したフィールド : %u（立ち上がりを含む）\n", c->tx_count);
  rp(" 受信したフィールド : %u（記録対象。立ち上がりで捨てた %u を除く）\n", n, c->n_warmup);

  if (n == 0) {
    rp("\n フィールドを 1 つも受信できませんでした。全項目 確認不可です。\n");
    rp(" MTL のログ（mtl.log）で、セッションの作成やソケットのエラーを確認してください。\n");
    for (int i = 1; i <= 5; i++) rp(" 項目%d: 確認不可\n", i);
    return 2;
  }

  /* ---- 受信の並び（先頭 show 件） ---- */
  uint32_t show = c->show > 0 ? (uint32_t)c->show : 0;
  if (show > n) show = n;
  rp("\n--- 受信したフィールドの並び（先頭 %u 件） ---\n", show);
  rp(" 列: idx=受信順 / counter=画に埋めた送信側の通し番号 / sf=MTL が報告した second_field /\n"
     "     sf_img=送信時の second_field（画から読んだ値）/ d_rtp=前のフィールドとの rtp 差 /\n"
     "     d_t=前のフィールドとの受信間隔 / height=st_frame.height /\n"
     "     data_h=st_frame_data_height() / lines=バッファ内のライン数 / ok=同じフィールドで揃っていたライン数\n");
  rp(" %4s %8s %3s %6s %12s %6s %8s %6s %6s %5s %5s %s\n", "idx", "counter", "sf", "sf_img",
     "rtp_ts", "d_rtp", "d_t[ms]", "height", "data_h", "lines", "ok", "status");
  for (uint32_t i = 0; i < show; i++) {
    const struct lb_rec* r = &R[i];
    char cnt[16], sfi[8], drtp[16], dt[16];
    if (r->tag_ok)
      snprintf(cnt, sizeof(cnt), "%u", r->img_counter);
    else
      snprintf(cnt, sizeof(cnt), "-");
    if (r->img_second >= 0)
      snprintf(sfi, sizeof(sfi), "%d", r->img_second);
    else
      snprintf(sfi, sizeof(sfi), "-");
    if (i > 0) {
      snprintf(drtp, sizeof(drtp), "%u", (uint32_t)(r->rtp - R[i - 1].rtp));
      snprintf(dt, sizeof(dt), "%.2f", (double)(r->t_ns - R[i - 1].t_ns) / 1e6);
    } else {
      snprintf(drtp, sizeof(drtp), "-");
      snprintf(dt, sizeof(dt), "-");
    }
    rp(" %4u %8s %3d %6s %12u %6s %8s %6u %6u %5u %5u %s\n", i, cnt, (int)r->second_field, sfi,
       r->rtp, drtp, dt, r->height, r->data_height, r->buf_lines, r->lines_ok,
       lb_status_str(r->status));
  }

  /* ---- 集計 ---- */
  uint32_t n_complete = 0, n_tag = 0, n_content_ok = 0;
  uint32_t n_sf0 = 0, n_sf1 = 0, sf_mismatch = 0;
  uint32_t h_min = UINT32_MAX, h_max = 0, dh_min = UINT32_MAX, dh_max = 0, bl_min = UINT32_MAX,
           bl_max = 0, w_min = UINT32_MAX, w_max = 0;
  uint32_t n_1080 = 0, n_not540 = 0;
  size_t bs_min = SIZE_MAX, bs_max = 0;
  const size_t field_bytes = (size_t)LB_FIELD_LINES * R[0].linesize;
  for (uint32_t i = 0; i < n; i++) {
    const struct lb_rec* r = &R[i];
    if (r->status == ST_FRAME_STATUS_COMPLETE) n_complete++;
    if (r->buffer_size < bs_min) bs_min = r->buffer_size;
    if (r->buffer_size > bs_max) bs_max = r->buffer_size;
    /* データ・確保されたバッファ・data_height のいずれかが 1 フレーム（1080 ライン）分あるか */
    const bool full_buf = r->linesize && r->buffer_size >= (size_t)LB_HEIGHT * r->linesize;
    if (full_buf || r->buf_lines >= LB_HEIGHT || r->data_height >= LB_HEIGHT) n_1080++;
    if (r->height < h_min) h_min = r->height;
    if (r->height > h_max) h_max = r->height;
    if (r->width < w_min) w_min = r->width;
    if (r->width > w_max) w_max = r->width;
    if (r->data_height < dh_min) dh_min = r->data_height;
    if (r->data_height > dh_max) dh_max = r->data_height;
    if (r->buf_lines < bl_min) bl_min = r->buf_lines;
    if (r->buf_lines > bl_max) bl_max = r->buf_lines;
    if (!r->tag_ok) continue;
    n_tag++;
    if (r->img_second >= 0 && (int)r->second_field != r->img_second) sf_mismatch++;
    /* バッファ内の全ラインが同じフィールドのものなら「内容一致」 */
    if (r->buf_lines > 0 && r->lines_ok == r->buf_lines) {
      n_content_ok++;
      if (r->second_field)
        n_sf1++;
      else
        n_sf0++;
      if (r->buf_lines != LB_FIELD_LINES || r->data_height != LB_FIELD_LINES) n_not540++;
    }
  }

  /* 並び・rtp の解析（画のタグが読めたフィールドだけを、受信順に見る） */
  uint32_t reorder = 0, missing = 0, alt_viol = 0, pairs1 = 0, rtp_nonincr = 0, rtp_bad = 0;
  uint32_t rtp_k1 = 0, rtp_skip = 0;
  double per_min = 1e18, per_max = 0, per_sum = 0;
  uint32_t per_n = 0;
  uint32_t hist_v[LB_MAX_HIST] = {0}, hist_c[LB_MAX_HIST] = {0}, hist_n = 0, hist_other = 0;
  int64_t first = -1, last = -1, prev = -1;
  double dt_min = 1e18, dt_max = 0;
  for (uint32_t i = 0; i < n; i++) {
    const struct lb_rec* r = &R[i];
    if (!r->tag_ok) continue;
    if (first < 0) first = i;
    last = i;
    if (prev >= 0) {
      const struct lb_rec* q = &R[prev];
      const int64_t dc = (int64_t)r->img_counter - (int64_t)q->img_counter;
      if (dc <= 0) {
        reorder++;
      } else {
        if (dc > 1) missing += (uint32_t)(dc - 1);
        const uint32_t drtp = r->rtp - q->rtp; /* 32 ビットで折り返す */
        if (drtp == 0 || drtp >= 0x80000000u) {
          rtp_nonincr++;
        } else {
          const double per = (double)drtp / (double)dc;
          if (per < per_min) per_min = per;
          if (per > per_max) per_max = per;
          per_sum += per;
          per_n++;
          /* rtp の差が 1 フィールド周期（1501.5）の整数倍（±1）に乗っているか。
           * MTL の送信は、遅れると次の送出枠（同じ第1/第2の偶奇の枠）まで進めるため、
           * 差は 1 周期とは限らない（lib/src/st2110/st_tx_video_session.c tv_sync_pacing） */
          const double k = (double)drtp / LB_RTP_PER_FIELD;
          const double kr = (double)(int64_t)(k + 0.5);
          if (kr < 1.0 || ((double)drtp - kr * LB_RTP_PER_FIELD) > 1.0 ||
              (kr * LB_RTP_PER_FIELD - (double)drtp) > 1.0) {
            rtp_bad++;
          } else if ((int64_t)kr == 1) {
            rtp_k1++;
          } else if ((int64_t)kr > dc) {
            rtp_skip++; /* 送信側が送出枠を飛ばした（取りこぼしでは説明できない分） */
          }
        }
        if (dc == 1) {
          pairs1++;
          if (r->second_field == q->second_field) alt_viol++;
          const double dtm = (double)(r->t_ns - q->t_ns) / 1e6;
          if (dtm < dt_min) dt_min = dtm;
          if (dtm > dt_max) dt_max = dtm;
          uint32_t k;
          for (k = 0; k < hist_n; k++)
            if (hist_v[k] == drtp) break;
          if (k < hist_n) {
            hist_c[k]++;
          } else if (hist_n < LB_MAX_HIST) {
            hist_v[hist_n] = drtp;
            hist_c[hist_n] = 1;
            hist_n++;
          } else {
            hist_other++;
          }
        }
      }
    }
    prev = i;
  }

  double span_s = 0, cadence = 0, rx_rate = 0, rtp_rate = 0;
  uint32_t cnt_span = 0;
  if (first >= 0 && last > first) {
    span_s = (double)(R[last].t_ns - R[first].t_ns) / 1e9;
    if (R[last].img_counter > R[first].img_counter)
      cnt_span = R[last].img_counter - R[first].img_counter;
    if (span_s > 0) {
      cadence = (double)cnt_span / span_s;
      rx_rate = (double)(n_tag - 1) / span_s;
    }
    const uint32_t rtp_span = R[last].rtp - R[first].rtp;
    if (rtp_span > 0 && rtp_span < 0x80000000u)
      rtp_rate = LB_RTP_CLOCK * (double)cnt_span / (double)rtp_span;
  }

  rp("\n--- 集計 ---\n");
  rp(" 受信したフィールド             : %u（complete %u）\n", n, n_complete);
  rp(" 画のタグが読めたフィールド     : %u\n", n_tag);
  rp(" 全ラインが同じフィールドだった : %u（第1フィールド %u、第2フィールド %u）\n",
     n_content_ok, n_sf0, n_sf1);
  rp(" st_frame.width                 : %u〜%u\n", w_min, w_max);
  rp(" st_frame.height                : %u〜%u（構造体の値。doc/design.md 6.6 により全体の高さ）\n",
     h_min, h_max);
  rp(" st_frame_data_height()         : %u〜%u\n", dh_min, dh_max);
  rp(" バッファ内のライン数           : %u〜%u（data_size / linesize、linesize=%zu）\n", bl_min,
     bl_max, R[0].linesize);
  rp(" 確保されたバッファの大きさ     : %zu〜%zu バイト（1 フィールド = %zu、1 フレーム = %zu）\n",
     bs_min, bs_max, field_bytes, field_bytes * 2);
  rp(" MTL の sf と画の sf の不一致   : %u\n", sf_mismatch);
  rp(" 通し番号の逆転・重複           : %u\n", reorder);
  rp(" 通し番号の欠け（取りこぼし）   : %u フィールド\n", missing);
  rp(" 連続する 2 フィールドの組      : %u（うち sf が交互でないもの %u）\n", pairs1, alt_viol);
  rp(" rtp_timestamp が増えていない   : %u\n", rtp_nonincr);
  rp(" rtp 差と 1 フィールド周期      : 周期の整数倍から外れる %u 件 / ちょうど 1 周期 %u 件 /"
     " 送信側の送出枠の飛び %u 件\n",
     rtp_bad, rtp_k1, rtp_skip);
  if (per_n)
    rp(" 通し番号 1 つあたりの rtp 増分 : 最小 %.1f / 平均 %.3f / 最大 %.1f（期待値 %.1f = 90000/59.94）\n",
       per_min, per_sum / per_n, per_max, LB_RTP_PER_FIELD);
  if (hist_n) {
    rp(" 連続する組の rtp 差の内訳      :");
    for (uint32_t k = 0; k < hist_n; k++) rp(" %u×%u", hist_v[k], hist_c[k]);
    if (hist_other) rp(" その他×%u", hist_other);
    rp("\n");
  }
  if (pairs1) rp(" 連続する組の受信間隔           : 最小 %.2f ms / 最大 %.2f ms（期待値 16.68 ms）\n",
                 dt_min, dt_max);
  rp(" 計測時間                       : %.3f 秒\n", span_s);
  rp(" フィールドレート（実測）       : %.3f フィールド/秒（通し番号の進み ÷ 経過時間）\n",
     cadence);
  rp("   受信できた数 ÷ 経過時間      : %.3f フィールド/秒\n", rx_rate);
  rp("   rtp_timestamp から算出       : %.3f フィールド/秒\n", rtp_rate);
  double tx_rate = 0;
  if (c->t_cap1 > c->t_cap0 && c->tx_cap1 >= c->tx_cap0)
    tx_rate = (double)(c->tx_cap1 - c->tx_cap0) / ((double)(c->t_cap1 - c->t_cap0) / 1e9);
  rp("   送信側がバッファを渡した速さ : %.3f フィールド/秒（記録中の送信スレッドの進み）\n",
     tx_rate);
  if (ts_ok) {
    rp(" MTL 統計（送信）               : 第1フィールド %" PRIu64 " / 第2フィールド %" PRIu64
       " / 送出済み %" PRIu64 " / 遅れて破棄 %" PRIu64 "\n",
       ts->stat_interlace_first_field, ts->stat_interlace_second_field,
       ts->common.stat_frames_sent, ts->common.stat_frames_dropped);
    rp("                                  epoch_drop %" PRIu64 " / epoch_onward %" PRIu64
       " / exceed_frame_time %" PRIu64 " / user_busy %" PRIu64 "\n",
       ts->common.stat_epoch_drop, ts->common.stat_epoch_onward,
       ts->common.stat_exceed_frame_time, ts->stat_user_busy);
  }
  if (rs_ok)
    rp(" MTL 統計（受信）               : 第1フィールド %" PRIu64 " / 第2フィールド %" PRIu64
       " / パケット %" PRIu64 " / 欠落パケット %" PRIu64 "\n",
       rs->stat_interlace_first_field, rs->stat_interlace_second_field,
       rs->common.stat_pkts_received, rs->common.stat_lost_packets);

  /* ---- 判定 ---- */
  enum lb_judge j[6] = {LB_NA, LB_NA, LB_NA, LB_NA, LB_NA, LB_NA};
  char why[6][512];
  why[0][0] = '\0';

  /* 1. バッファに入るのが 1 フィールド（540 ライン）か */
  if (n_content_ok == 0) {
    j[1] = LB_NA;
    snprintf(why[1], sizeof(why[1]), "全ラインが同じフィールドで揃ったバッファが無い");
  } else if (n_1080 > 0 || n_not540 > 0) {
    j[1] = LB_FAIL;
    snprintf(why[1], sizeof(why[1]),
             "540 ラインでないバッファがある（1080 相当 %u 件、540 以外 %u 件）", n_1080,
             n_not540);
  } else {
    j[1] = LB_PASS;
    snprintf(why[1], sizeof(why[1]),
             "受信 %u 件すべてでバッファは 1 フィールド分（%u ライン×%u 画素、%zu バイト）。"
             "うち %u 件で全 %u ラインが同じ 1 フィールドの内容と一致。st_frame.height は %u"
             "（全体の高さ）、st_frame_data_height() は %u",
             n, LB_FIELD_LINES, w_max, bs_max, n_content_ok, LB_FIELD_LINES, h_max, dh_max);
  }

  /* 2. second_field で第1／第2フィールドが区別できるか */
  if (n_content_ok == 0) {
    j[2] = LB_NA;
    snprintf(why[2], sizeof(why[2]), "内容を確認できたフィールドが無い");
  } else if (sf_mismatch > 0) {
    j[2] = LB_FAIL;
    snprintf(why[2], sizeof(why[2]), "MTL の second_field と送信時の値の不一致 %u 件",
             sf_mismatch);
  } else if (n_sf0 == 0 || n_sf1 == 0) {
    j[2] = LB_FAIL;
    snprintf(why[2], sizeof(why[2]), "片方のフィールドしか来ない（第1 %u、第2 %u）", n_sf0,
             n_sf1);
  } else {
    j[2] = LB_PASS;
    snprintf(why[2], sizeof(why[2]),
             "第1 %u 件・第2 %u 件。second_field は送信時の値と全件一致し、塗りつぶし値も対応",
             n_sf0, n_sf1);
  }

  /* 3. 時刻順に到着するか */
  if (n_tag < 10 || pairs1 < 5) {
    j[3] = LB_NA;
    snprintf(why[3], sizeof(why[3]), "連続するフィールドが少なすぎる（タグ %u、連続組 %u）",
             n_tag, pairs1);
  } else if (reorder > 0 || alt_viol > 0 || rtp_nonincr > 0) {
    j[3] = LB_FAIL;
    snprintf(why[3], sizeof(why[3]), "逆転・重複 %u、交互でない組 %u、rtp が増えない %u",
             reorder, alt_viol, rtp_nonincr);
  } else {
    j[3] = LB_PASS;
    snprintf(why[3], sizeof(why[3]),
             "通し番号は単調増加（逆転 0）、連続する %u 組すべてで second_field が交互",
             pairs1);
  }

  /* 4. rtp_timestamp が異なり、増分が 1 フィールド分か
   *    判定: すべての組で rtp が増え、差が 1 フィールド周期（1501.5）の整数倍に乗り、
   *    ちょうど 1 周期の組が実際にある。1 フレーム単位の付番なら、同じフレームの 2 つの
   *    フィールドで rtp が同じ（差 0）になるか、差が 1501.5 の倍数に乗らない。 */
  if (n_tag < 10 || per_n == 0) {
    j[4] = LB_NA;
    snprintf(why[4], sizeof(why[4]), "比較できるフィールドが少なすぎる");
  } else if (rtp_nonincr > 0 || rtp_bad > 0) {
    j[4] = LB_FAIL;
    snprintf(why[4], sizeof(why[4]),
             "rtp が増えない %u 件、差が 1 フィールド周期（%.1f）の整数倍から外れる %u 件",
             rtp_nonincr, LB_RTP_PER_FIELD, rtp_bad);
  } else if (rtp_k1 == 0) {
    j[4] = LB_NA;
    snprintf(why[4], sizeof(why[4]),
             "rtp は全フィールドで異なり周期の整数倍に乗るが、ちょうど 1 周期の組が無い"
             "（送信側の送出枠の飛び %u 件）",
             rtp_skip);
  } else {
    j[4] = LB_PASS;
    snprintf(why[4], sizeof(why[4]),
             "全フィールドで異なる値。差がちょうど 1 フィールド周期（%.1f）の組 %u 件、"
             "すべての組が周期の整数倍（送信側の送出枠の飛び %u 件）。値の内訳は集計の"
             "「連続する組の rtp 差の内訳」",
             LB_RTP_PER_FIELD, rtp_k1, rtp_skip);
  }

  /* 5. 59.94 フィールド/秒か
   *    cadence は送信側の通し番号の進みで測るため、受信側の取りこぼしの影響を受けない。
   *    送信側（kernel socket）が送出枠を飛ばして 59.94 を維持できなかった場合は、受信側の
   *    扱いの問題と区別できないため、FAIL ではなく確認不可とする。 */
  const bool tx_late = rtp_skip > 0 ||
                       (ts_ok && (ts->common.stat_epoch_drop > 0 ||
                                  ts->common.stat_frames_dropped > 0 ||
                                  ts->common.stat_exceed_frame_time > 0));
  if (n_tag < 10 || span_s < 2.0) {
    j[5] = LB_NA;
    snprintf(why[5], sizeof(why[5]), "計測時間またはフィールド数が足りない（%.1f 秒）", span_s);
  } else if (cadence >= LB_FIELD_RATE * 0.99 && cadence <= LB_FIELD_RATE * 1.01) {
    j[5] = LB_PASS;
    snprintf(why[5], sizeof(why[5]),
             "%.3f フィールド/秒（期待値 59.940、±1%%）。各フィールドが別々のバッファで届いた。"
             "受信側の取りこぼし %u フィールド",
             cadence, missing);
  } else if (tx_late) {
    j[5] = LB_NA;
    snprintf(why[5], sizeof(why[5]),
             "%.3f フィールド/秒。送信側が 59.94 を維持できていない（送出枠の飛び %u 件、"
             "送信スレッドの進み %.3f フィールド/秒）。kernel socket の送信性能の制約で、"
             "受信側の扱いは判定できない。rtp の 1 フィールド周期は %.1f（= 59.94 フィールド/秒相当）",
             cadence, rtp_skip, tx_rate, LB_RTP_PER_FIELD);
  } else {
    j[5] = LB_FAIL;
    snprintf(why[5], sizeof(why[5]), "%.3f フィールド/秒（期待値 59.940）%s", cadence,
             (cadence > 29.97 * 0.97 && cadence < 29.97 * 1.03) ? "。29.97 に近い" : "");
  }

  static const char* names[6] = {
      "",
      "1 受信バッファの高さが 540（1 フィールド）",
      "2 second_field で第1／第2を区別できる",
      "3 フィールドが時刻順に到着する",
      "4 rtp_timestamp が異なり、増分が 1 フィールド分",
      "5 受信レートが 59.94 フィールド/秒",
  };
  rp("\n--- 判定 ---\n");
  int n_fail = 0, n_na = 0;
  for (int i = 1; i <= 5; i++) {
    rp(" [%s] %s\n        根拠: %s\n", lb_judge_str(j[i]), names[i], why[i]);
    if (j[i] == LB_FAIL) n_fail++;
    if (j[i] == LB_NA) n_na++;
  }
  rp("\n 注意: st_frame.height には全体の高さ（1080）が入る（上流 doc/design.md 6.6 の仕様）。\n"
     "       1 フィールドの実データの高さは st_frame_data_height()（= height/2）で得る。\n");
  rp(" 注意: kernel socket は上流で実験的なバックエンドとされている。送出タイミングの精度は\n"
     "       本番（AF_XDP）と異なる。本試験で見ているのはフィールドの扱い（セッション層）である。\n"
     "       送信が間に合わないと、MTL は次の同じ偶奇（第1/第2）の送出枠まで進めるため、\n"
     "       rtp の差が 1 周期の 3 倍等になる。これは「送出枠の飛び」として別に数える。\n");
  rp(" 注意: 受信側の second_field は、RTP ペイロードヘッダの F ビットから MTL が設定する\n"
     "       （lib/src/st2110/st_rx_video_session.c）。送信機器が F ビットを正しく付けることが前提。\n");
  rp("=============================================================================\n");
  if (n_fail) return 1;
  if (n_na) return 2;
  return 0;
}

/* ---------------------------------------------------------------------------
 * 安全確認（SSH の NIC に触れないことの担保。読み取りのみ）
 *
 * MTL は DPDK の EAL を初期化する。DPDK を共有ライブラリで使う構成（MTL の Linux ビルドは
 * これ）では、EAL は既定の PMD ディレクトリの全 PMD を読み込む（DPDK v26.07
 * lib/eal/common/eal_common_options.c の eal_plugins_init）。その中の vdev_netvsc は、
 * Hyper-V 上では指定が無くても自動で起動し（drivers/net/vdev_netvsc/vdev_netvsc.c の
 * RTE_INIT(vdev_netvsc_custom_scan_add)）、IP アドレスを持たない NetVSC インターフェースに
 * TAP（remote=<そのNIC>）を被せる。これが SSH の NIC に起きると通信を奪われる。
 * IP アドレスを持つ NetVSC インターフェースは対象外になる（同ファイル
 * vdev_netvsc_netvsc_probe の "Routed NetVSC should not be probed"。判定は
 * vdev_netvsc_has_route による NETLINK の RTM_GETADDR）。
 *
 * そこで MTL を初期化する前に、すべての NetVSC インターフェースが IP アドレスを持つことを、
 * vdev_netvsc と同じ方法（RTM_GETADDR の 1 回の受信）と getifaddrs() の両方で確かめる。
 * 1 つでも確かめられなければ、MTL を初期化せずに終了する。
 * ------------------------------------------------------------------------- */
#define LB_NETVSC_CLASS_ID "{f8615163-df3e-46c5-913f-f2d2f965ed0e}"

/* vdev_netvsc_iface_is_netvsc と同じ判定（/sys/class/net/<if>/device/class_id） */
static bool lb_iface_is_netvsc(const char* name) {
  char path[128];
  snprintf(path, sizeof(path), "/sys/class/net/%s/device/class_id", name);
  FILE* f = fopen(path, "r");
  if (!f) return false;
  char buf[64] = {0};
  const bool got = fgets(buf, sizeof(buf), f) != NULL;
  fclose(f);
  return got && strncmp(buf, LB_NETVSC_CLASS_ID, strlen(LB_NETVSC_CLASS_ID)) == 0;
}

/* vdev_netvsc_has_route と同じ方法で、インターフェースが IP アドレスを持つかを調べる。
 * 戻り値: 1=持つ / 0=見つからない / 負=エラー */
static int lb_nl_has_addr(unsigned int ifindex, unsigned char family) {
  char buf[4096];
  int ret = 0;
  const int sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
  if (sock < 0) return -errno;
  struct sockaddr_nl sa;
  memset(&sa, 0, sizeof(sa));
  sa.nl_family = AF_NETLINK;
  sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
  if (bind(sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
    ret = -errno;
    goto out;
  }
  struct {
    struct nlmsghdr nlhdr;
    struct ifaddrmsg addrmsg;
  } msg;
  memset(&msg, 0, sizeof(msg));
  msg.nlhdr.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg));
  msg.nlhdr.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
  msg.nlhdr.nlmsg_type = RTM_GETADDR;
  msg.nlhdr.nlmsg_pid = (unsigned int)getpid();
  msg.addrmsg.ifa_family = family;
  msg.addrmsg.ifa_index = ifindex;
  if (send(sock, &msg, msg.nlhdr.nlmsg_len, 0) < 0) {
    ret = -errno;
    goto out;
  }
  memset(buf, 0, sizeof(buf));
  int len = (int)recv(sock, buf, sizeof(buf), 0); /* vdev_netvsc と同じく 1 回だけ受信 */
  if (len < 0) {
    ret = -errno;
    goto out;
  }
  for (struct nlmsghdr* nh = (struct nlmsghdr*)buf; NLMSG_OK(nh, (unsigned int)len);
       nh = NLMSG_NEXT(nh, len)) {
    if (nh->nlmsg_type != RTM_NEWADDR) continue;
    struct ifaddrmsg* ia = NLMSG_DATA(nh);
    if (ia->ifa_family != family || ia->ifa_index != ifindex) continue;
    struct rtattr* rta = IFA_RTA(ia);
    int attlen = (int)IFA_PAYLOAD(nh);
    for (; RTA_OK(rta, attlen); rta = RTA_NEXT(rta, attlen)) {
      if (rta->rta_type == IFA_ADDRESS) {
        ret = 1;
        goto out;
      }
    }
  }
out:
  close(sock);
  return ret;
}

static bool lb_ifa_has_addr(const struct ifaddrs* list, const char* name) {
  for (const struct ifaddrs* a = list; a; a = a->ifa_next) {
    if (!a->ifa_addr || !a->ifa_name || strcmp(a->ifa_name, name) != 0) continue;
    if (a->ifa_addr->sa_family == AF_INET || a->ifa_addr->sa_family == AF_INET6) return true;
  }
  return false;
}

static const char* lb_tri(int v) { return v == 1 ? "あり" : (v == 0 ? "なし" : "エラー"); }

/* 戻り値: 0=実行してよい / -1=実行しない */
static int lb_netvsc_guard(void) {
  rp("--- 安全確認: NetVSC インターフェースの IP アドレス（読み取りのみ） ---\n");
  struct if_nameindex* ifs = if_nameindex();
  if (!ifs) {
    rp(" インターフェースの一覧を取得できません（%s）。安全を確かめられないため実行しません。\n",
       strerror(errno));
    return -1;
  }
  struct ifaddrs* ifa = NULL;
  if (getifaddrs(&ifa) < 0) {
    rp(" getifaddrs に失敗しました（%s）。安全を確かめられないため実行しません。\n",
       strerror(errno));
    if_freenameindex(ifs);
    return -1;
  }
  int n_netvsc = 0, n_bad = 0;
  for (unsigned int i = 0; ifs[i].if_name; i++) {
    const char* nm = ifs[i].if_name;
    if (!lb_iface_is_netvsc(nm)) {
      rp("  %-16s NetVSC ではない（vdev_netvsc の対象外）\n", nm);
      continue;
    }
    n_netvsc++;
    const int nl4 = lb_nl_has_addr(ifs[i].if_index, AF_INET);
    const int nl6 = lb_nl_has_addr(ifs[i].if_index, AF_INET6);
    const bool gi = lb_ifa_has_addr(ifa, nm);
    const bool ok = (nl4 == 1 || nl6 == 1) && gi;
    rp("  %-16s NetVSC。IP アドレス: RTM_GETADDR(IPv4) %s / RTM_GETADDR(IPv6) %s / "
       "getifaddrs %s → %s\n",
       nm, lb_tri(nl4), lb_tri(nl6), gi ? "あり" : "なし",
       ok ? "対象外（安全）" : "確認できない");
    if (!ok) n_bad++;
  }
  freeifaddrs(ifa);
  if_freenameindex(ifs);
  if (n_bad) {
    rp(" 結果: 中止。IP アドレスを確認できない NetVSC インターフェースが %d 個あります。\n"
       "       DPDK の vdev_netvsc がそのインターフェースに TAP を被せるおそれがあるため、\n"
       "       MTL を初期化せずに終了します（ネットワーク設定には何も触れていません）。\n",
       n_bad);
    return -1;
  }
  rp(" 結果: 実行可。NetVSC インターフェース %d 個はすべて IP アドレスを持つため、\n"
     "       DPDK の vdev_netvsc の対象になりません（NetVSC が 0 個なら Hyper-V 以外の環境）。\n",
     n_netvsc);
  return 0;
}

static void lb_usage(const char* prog) {
  fprintf(stderr,
          "usage: %s [--preflight] [--warmup 秒] [--seconds 秒] [--show 件数] "
          "[--report ファイル] [--csv ファイル] [--lcores リスト]\n"
          "  --preflight  安全確認だけを行って終了する（0=実行可 / 3=中止）\n",
          prog);
}

int main(int argc, char** argv) {
  struct lb_ctx c;
  memset(&c, 0, sizeof(c));
  c.warmup_s = 3;
  c.capture_s = 10;
  c.show = 40;
  bool preflight_only = false;

  static const struct option opts[] = {
      {"warmup", required_argument, 0, 'w'}, {"seconds", required_argument, 0, 's'},
      {"show", required_argument, 0, 'n'},   {"report", required_argument, 0, 'r'},
      {"csv", required_argument, 0, 'c'},    {"lcores", required_argument, 0, 'l'},
      {"preflight", no_argument, 0, 'p'},   {"help", no_argument, 0, 'h'},
      {0, 0, 0, 0},
  };
  int o;
  while ((o = getopt_long(argc, argv, "w:s:n:r:c:l:ph", opts, NULL)) != -1) {
    switch (o) {
      case 'w':
        c.warmup_s = atof(optarg);
        break;
      case 's':
        c.capture_s = atof(optarg);
        break;
      case 'n':
        c.show = atoi(optarg);
        break;
      case 'r':
        c.report_path = optarg;
        break;
      case 'c':
        c.csv_path = optarg;
        break;
      case 'l':
        c.lcores = optarg;
        break;
      case 'p':
        preflight_only = true;
        break;
      default:
        lb_usage(argv[0]);
        return 3;
    }
  }
  if (c.warmup_s < 0) c.warmup_s = 0;
  if (c.capture_s < 2) c.capture_s = 2;

  if (c.report_path) {
    g_report = fopen(c.report_path, "w");
    if (!g_report) fprintf(stderr, "報告ファイルを開けません: %s\n", c.report_path);
  }

  /* ---- 安全確認（MTL＝DPDK の EAL を初期化する前に、毎回行う） ---- */
  if (lb_netvsc_guard() != 0) {
    if (g_report) fclose(g_report);
    return 3;
  }
  if (preflight_only) {
    if (g_report) fclose(g_report);
    return 0;
  }

  c.recs = calloc(LB_MAX_REC, sizeof(*c.recs));
  if (!c.recs) {
    fprintf(stderr, "メモリを確保できません\n");
    return 3;
  }
  signal(SIGINT, lb_sig);
  signal(SIGTERM, lb_sig);

  /* ---- MTL の初期化（kernel socket、lo の 1 ポート） ---- */
  struct mtl_init_params p;
  memset(&p, 0, sizeof(p));
  snprintf(p.port[MTL_PORT_P], sizeof(p.port[MTL_PORT_P]), "%s", LB_PORT);
  p.pmd[MTL_PORT_P] = mtl_pmd_by_port_name(p.port[MTL_PORT_P]);
  if (p.pmd[MTL_PORT_P] != MTL_PMD_KERNEL_SOCKET) {
    fprintf(stderr, "%s が kernel socket バックエンドとして解釈されませんでした（pmd=%d）\n",
            LB_PORT, (int)p.pmd[MTL_PORT_P]);
    return 3;
  }
  p.num_ports = 1;
  p.tx_queues_cnt[MTL_PORT_P] = 1;
  p.rx_queues_cnt[MTL_PORT_P] = 1;
  p.flags |= MTL_FLAG_BIND_NUMA;
  p.flags |= MTL_FLAG_DEV_AUTO_START_STOP; /* 上流サンプルと同じく、セッション作成時に自動で開始 */
  p.log_level = MTL_LOG_LEVEL_INFO;
  if (c.lcores) p.lcores = c.lcores;

  int ret = 3;
  c.mt = mtl_init(&p);
  if (!c.mt) {
    fprintf(stderr, "mtl_init に失敗しました（hugepages の不足、lcore の不足等。mtl.log を参照）\n");
    goto out;
  }

  /* ---- 受信セッション（先に作り、送信の最初のフィールドから受けられるようにする） ---- */
  struct st20p_rx_ops rxo;
  memset(&rxo, 0, sizeof(rxo));
  rxo.name = "mv-loopback-rx";
  rxo.port.num_port = 1;
  snprintf(rxo.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s", LB_PORT);
  memcpy(rxo.port.ip_addr[MTL_SESSION_PORT_P], lb_lo_ip, MTL_IP_ADDR_LEN);
  rxo.port.udp_port[MTL_SESSION_PORT_P] = LB_UDP_PORT;
  rxo.port.payload_type = LB_PAYLOAD_TYPE;
  rxo.width = LB_WIDTH;
  rxo.height = LB_HEIGHT;
  rxo.fps = ST_FPS_P59_94;
  rxo.interlaced = true;
  rxo.transport_fmt = ST20_FMT_YUV_422_10BIT;
  rxo.output_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  rxo.device = ST_PLUGIN_DEVICE_AUTO;
  rxo.framebuff_cnt = 4;
  /* 不完全なフィールドも受け取り、状態（status）を記録する（取りこぼしの有無を見るため） */
  rxo.flags = ST20P_RX_FLAG_BLOCK_GET | ST20P_RX_FLAG_RECEIVE_INCOMPLETE_FRAME;
  c.rx = st20p_rx_create(c.mt, &rxo);
  if (!c.rx) {
    fprintf(stderr, "st20p_rx_create に失敗しました\n");
    goto out;
  }

  /* ---- 送信セッション ---- */
  struct st20p_tx_ops txo;
  memset(&txo, 0, sizeof(txo));
  txo.name = "mv-loopback-tx";
  txo.port.num_port = 1;
  snprintf(txo.port.port[MTL_SESSION_PORT_P], MTL_PORT_MAX_LEN, "%s", LB_PORT);
  memcpy(txo.port.dip_addr[MTL_SESSION_PORT_P], lb_lo_ip, MTL_IP_ADDR_LEN);
  txo.port.udp_port[MTL_SESSION_PORT_P] = LB_UDP_PORT;
  txo.port.payload_type = LB_PAYLOAD_TYPE;
  txo.width = LB_WIDTH;
  txo.height = LB_HEIGHT;
  txo.fps = ST_FPS_P59_94;
  txo.interlaced = true;
  txo.input_fmt = ST_FRAME_FMT_YUV422RFC4175PG2BE10;
  txo.transport_fmt = ST20_FMT_YUV_422_10BIT;
  txo.transport_packing = ST20_PACKING_BPM;
  txo.device = ST_PLUGIN_DEVICE_AUTO;
  txo.framebuff_cnt = 3;
  txo.flags = ST20P_TX_FLAG_BLOCK_GET;
  c.tx = st20p_tx_create(c.mt, &txo);
  if (!c.tx) {
    fprintf(stderr, "st20p_tx_create に失敗しました\n");
    goto out;
  }
  fprintf(stderr, "送信フレームサイズ %zu バイト / 受信フレームサイズ %zu バイト\n",
          st20p_tx_frame_size(c.tx), st20p_rx_frame_size(c.rx));

  if (pthread_create(&c.tx_thread, NULL, lb_tx_thread, &c) != 0) {
    fprintf(stderr, "送信スレッドを作れません\n");
    goto out;
  }
  c.tx_thread_started = true;

  /* ---- 受信して記録する ---- */
  const uint64_t t_begin = lb_now_ns();
  const uint64_t warm_end = t_begin + (uint64_t)(c.warmup_s * 1e9);
  const uint64_t give_up = warm_end + (uint64_t)((c.capture_s + 15.0) * 1e9);
  uint64_t cap_end = 0;
  while (!lb_stopped()) {
    struct st_frame* f = st20p_rx_get_frame(c.rx);
    const uint64_t t = lb_now_ns();
    if (!f) {
      if (t > give_up) break;
      continue;
    }
    if (t < warm_end) {
      c.n_warmup++;
      st20p_rx_put_frame(c.rx, f);
      continue;
    }
    if (!cap_end) {
      cap_end = t + (uint64_t)(c.capture_s * 1e9);
      c.t_cap0 = t;
      c.tx_cap0 = __atomic_load_n(&c.tx_count, __ATOMIC_RELAXED);
    }
    if (t >= cap_end || c.n_rec >= LB_MAX_REC) {
      st20p_rx_put_frame(c.rx, f);
      break;
    }
    c.t_cap1 = t;
    c.tx_cap1 = __atomic_load_n(&c.tx_count, __ATOMIC_RELAXED);
    struct lb_rec* r = &c.recs[c.n_rec++];
    r->t_ns = t;
    r->height = f->height;
    r->width = f->width;
    r->data_height = st_frame_data_height(f);
    r->linesize = f->linesize[0];
    r->data_size = f->data_size;
    r->buffer_size = f->buffer_size;
    r->interlaced = f->interlaced;
    r->second_field = f->second_field;
    r->rtp = f->rtp_timestamp;
    r->status = (int)f->status;
    r->pkts_total = f->pkts_total;
    r->pkts_recv = f->pkts_recv[MTL_SESSION_PORT_P];
    lb_check_field(f, r);
    st20p_rx_put_frame(c.rx, f);
  }

  struct st20_tx_user_stats ts;
  struct st20_rx_user_stats rs;
  memset(&ts, 0, sizeof(ts));
  memset(&rs, 0, sizeof(rs));
  const bool ts_ok = st20p_tx_get_session_stats(c.tx, &ts) >= 0;
  const bool rs_ok = st20p_rx_get_session_stats(c.rx, &rs) >= 0;

  /* 送信を止める */
  lb_set_stop();
  st20p_tx_wake_block(c.tx);
  pthread_join(c.tx_thread, NULL);
  c.tx_thread_started = false;

  lb_write_csv(&c);
  ret = lb_analyze(&c, &ts, ts_ok, &rs, rs_ok);

out:
  lb_set_stop();
  if (c.tx_thread_started) {
    if (c.tx) st20p_tx_wake_block(c.tx);
    pthread_join(c.tx_thread, NULL);
  }
  if (c.tx) st20p_tx_free(c.tx);
  if (c.rx) st20p_rx_free(c.rx);
  if (c.mt) mtl_uninit(c.mt);
  if (g_report) fclose(g_report);
  free(c.recs);
  return ret;
}
