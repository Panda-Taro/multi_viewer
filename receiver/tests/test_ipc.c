/*
 * test_ipc.c ― 受信部 → 合成部の共有メモリ（mv_ipc）の単体試験（MTL 不要）
 *
 * 1 つのプロセスの中で書き手（読み書き可で作る）と読み手（読み取り専用で開く）を別々に
 * 対応付けて、取り決め（mv_ipc.h）どおりに動くことを確かめる:
 *   - 名前・大きさ・ヘッダ（系統番号、スロット数）、状態と理由の受け渡し
 *   - seqlock: 書き込み中・上書き済みのスロットは読めない、読んでいる間の上書きを検出できる
 *   - 画素の範囲の検査（書き手の誤りで範囲外を読まない）
 *   - 受信部の再起動（epoch の変化）、作り直し（inode の変化）、停止（heartbeat=0）
 *   - 音声のブロック
 *   - 2 スレッドでの読み書き: 「読めた」と判断した 1 枚が、別の通し番号の画素と混ざっていないこと
 *
 * 使い方: test_ipc   （/dev/shm に mvtest-<pid>-* を作り、終わったら消す）
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../src/mv_ipc.h"

static int g_pass, g_fail;
#define CHECK(cond, ...)                                      \
  do {                                                        \
    if (cond) {                                               \
      g_pass++;                                               \
    } else {                                                  \
      g_fail++;                                               \
      printf("NG %s:%d: ", __FILE__, __LINE__);               \
      printf(__VA_ARGS__);                                    \
      printf("\n");                                           \
    }                                                         \
  } while (0)

static char g_prefix[MV_IPC_PREFIX_MAX + 1];

static void cleanup(void) {
  char name[96];
  for (int ch = 0; ch <= MV_IPC_VIDEO_CHANNELS; ch++)
    if (mv_ipc_name(name, sizeof(name), g_prefix, ch) == 0) shm_unlink(name);
}

static uint64_t mono(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static struct mv_ipc_format fmt_1080i(void) {
  struct mv_ipc_format f;
  memset(&f, 0, sizeof(f));
  f.width = 1920;
  f.height = 1080;
  f.lines = 540;
  f.linesize = 4800;
  f.data_size = 4800u * 540u;
  f.interlaced = 1;
  f.depth = 10;
  f.pixfmt = MV_IPC_PIX_RFC4175_BE;
  f.sampling = 1;
  f.rate_num = 60000;
  f.rate_den = 1001;
  return f;
}

/* 1 枚を書く（先頭と末尾の 64 バイトに通し番号の印） */
static void put_field(struct mv_ipc_map* w, uint64_t seq, uint32_t data_size) {
  uint8_t* p = mv_ipc_video_begin(w, seq);
  const uint32_t n = data_size < MV_IPC_VIDEO_MAX_BYTES ? data_size : MV_IPC_VIDEO_MAX_BYTES;
  memset(p, (int)(seq & 0xff), 64);
  memcpy(p, &seq, sizeof(seq));
  memset(p + n - 64, (int)(seq & 0xff), 64);
  struct mv_ipc_video_slot meta;
  memset(&meta, 0, sizeof(meta));
  meta.seq = seq;
  meta.arrival_mono_ns = mono();
  meta.rtp_timestamp = (uint32_t)(seq * 1501u);
  meta.second_field = (seq % 2) == 0;
  meta.complete = 1;
  meta.fmt = fmt_1080i();
  meta.fmt.data_size = data_size;
  mv_ipc_video_commit(w, &meta);
}

static bool field_ok(const uint8_t* d, uint64_t seq, uint32_t data_size) {
  uint64_t s;
  memcpy(&s, d, sizeof(s));
  if (s != seq) return false;
  for (int i = 8; i < 64; i++)
    if (d[i] != (uint8_t)(seq & 0xff)) return false;
  for (uint32_t i = data_size - 64; i < data_size; i++)
    if (d[i] != (uint8_t)(seq & 0xff)) return false;
  return true;
}

static void test_names(void) {
  char n[96];
  CHECK(mv_ipc_prefix_ok("multiviewer"), "既定の prefix");
  CHECK(mv_ipc_prefix_ok("mv-verify_2"), "- と _ を含む prefix");
  CHECK(!mv_ipc_prefix_ok(""), "空の prefix は不可");
  CHECK(!mv_ipc_prefix_ok("a/b"), "/ を含む prefix は不可");
  CHECK(!mv_ipc_prefix_ok("a.b"), ". を含む prefix は不可");
  char p48[49], p49[50];
  memset(p48, 'a', 48);
  p48[48] = 0;
  memset(p49, 'a', 49);
  p49[49] = 0;
  CHECK(mv_ipc_prefix_ok(p48), "48 文字は可");
  CHECK(!mv_ipc_prefix_ok(p49), "49 文字は不可");
  CHECK(mv_ipc_name(n, sizeof(n), "multiviewer", 1) == 0 && !strcmp(n, "/multiviewer-video1"),
        "系統1 の名前: %s", n);
  CHECK(mv_ipc_name(n, sizeof(n), "multiviewer", 4) == 0 && !strcmp(n, "/multiviewer-video4"),
        "系統4 の名前: %s", n);
  CHECK(mv_ipc_name(n, sizeof(n), "multiviewer", 0) == 0 && !strcmp(n, "/multiviewer-audio"),
        "音声の名前: %s", n);
  CHECK(mv_ipc_name(n, sizeof(n), "multiviewer", 5) < 0, "系統5 は無い");
  CHECK(mv_ipc_name(n, sizeof(n), "multiviewer", -1) < 0, "系統-1 は無い");
  /* 大きさ: ヘッダ 4096＋スロット表（4096 に切り上げ）＋画素 4×5,185,536 */
  CHECK(mv_ipc_video_total_size() == 20750336u, "映像オブジェクトの大きさ %zu", mv_ipc_video_total_size());
  CHECK(sizeof(struct mv_ipc_audio_slot) == 7736u, "音声スロット %zu", sizeof(struct mv_ipc_audio_slot));
  CHECK(mv_ipc_audio_total_size() == 499712u, "音声オブジェクトの大きさ %zu", mv_ipc_audio_total_size());
}

static void test_video_basic(void) {
  char err[256];
  struct mv_ipc_map w, r, r2;
  CHECK(mv_ipc_open_reader(&r, g_prefix, 2, err, sizeof(err)) < 0, "作る前は開けない");
  CHECK(mv_ipc_video_create(&w, g_prefix, 2, 0x1234, 0600, err, sizeof(err)) == 0, "作成: %s", err);
  CHECK(mv_ipc_video_create(&r2, g_prefix, 5, 1, 0600, err, sizeof(err)) < 0, "系統5 は作れない");
  if (mv_ipc_open_reader(&r, g_prefix, 2, err, sizeof(err)) < 0) {
    CHECK(0, "読み手が開けない: %s", err);
    mv_ipc_close(&w, true);
    return;
  }
  CHECK(!r.writable, "読み手は読み取り専用");
  const struct mv_ipc_video_header* h = mv_ipc_vh(&r);
  CHECK(h->channel == 2, "ヘッダの系統番号 %u", h->channel);
  CHECK(h->slot_count == MV_IPC_VIDEO_SLOTS, "スロット数 %u", h->slot_count);
  CHECK(h->slot_capacity == MV_IPC_VIDEO_MAX_BYTES, "容量 %u", h->slot_capacity);
  CHECK(h->data_offset % MV_IPC_PAGE == 0 && h->data_stride % MV_IPC_PAGE == 0, "画素はページ境界");
  CHECK(atomic_load(&h->epoch) == 0x1234, "epoch");
  CHECK(atomic_load(&h->ch_state) == MV_IPC_CH_UNCONFIGURED, "最初は未設定");
  CHECK(atomic_load(&h->sig) == MV_IPC_SIG_NONE, "最初は判定なし");
  CHECK(atomic_load(&h->latest_seq) == 0, "最初はフィールドなし");
  CHECK(atomic_load(&h->producer_pid) == (int32_t)getpid(), "書き手の pid");
  for (uint32_t i = 0; i < h->slot_count; i++)
    CHECK(mv_ipc_vslot(h, i)->channel == 2, "スロット %u の系統番号", i);
  CHECK(mv_ipc_open_reader(&r2, g_prefix, 3, err, sizeof(err)) < 0, "系統3 はまだ無い");

  /* 状態と理由 */
  mv_ipc_video_set_state(&w, MV_IPC_CH_REJECTED, NULL, "ng-video-rgb.sdp",
                         "sampling=RGB は対応範囲外（FR-VID-03）");
  char sdp[128], reason[256];
  struct mv_ipc_format f;
  CHECK(atomic_load(&h->ch_state) == MV_IPC_CH_REJECTED, "拒否");
  CHECK(mv_ipc_video_read_state(h, &f, sdp, sizeof(sdp), reason, sizeof(reason)) == 0, "状態を読む");
  CHECK(!strcmp(sdp, "ng-video-rgb.sdp"), "SDP 名 %s", sdp);
  CHECK(strstr(reason, "RGB") != NULL, "理由 %s", reason);
  /* 長い理由は UTF-8 の途中で切らない */
  char longr[600] = "";
  while (strlen(longr) + 3 < sizeof(longr) - 1) strcat(longr, "あ");
  mv_ipc_video_set_state(&w, MV_IPC_CH_FAILED, NULL, "x.sdp", longr);
  mv_ipc_video_read_state(h, NULL, NULL, 0, reason, sizeof(reason));
  CHECK(strlen(reason) % 3 == 0 && strlen(reason) <= 255, "理由の切り詰め（%zu バイト）", strlen(reason));
  const struct mv_ipc_format f1080 = fmt_1080i();
  mv_ipc_video_set_state(&w, MV_IPC_CH_ACTIVE, &f1080, "lb-video-ch2.sdp", NULL);
  mv_ipc_set_sig(&w, MV_IPC_SIG_RECEIVING);
  mv_ipc_video_read_state(h, &f, NULL, 0, reason, sizeof(reason));
  CHECK(atomic_load(&h->ch_state) == MV_IPC_CH_ACTIVE && f.lines == 540 && f.data_size == 2592000u &&
            reason[0] == 0,
        "有効（形式 %u ライン %u バイト）", f.lines, f.data_size);
  CHECK(atomic_load(&h->sig) == MV_IPC_SIG_RECEIVING, "受信中");
  mv_ipc_video_set_state(&w, MV_IPC_CH_DISABLED, NULL, "lb-video-ch2.sdp", NULL);
  CHECK(atomic_load(&h->sig) == MV_IPC_SIG_NONE, "無効にすると判定なし");
  mv_ipc_video_set_state(&w, MV_IPC_CH_ACTIVE, &f1080, "lb-video-ch2.sdp", NULL);

  /* 1〜6 を書く。スロットは seq % 4 */
  for (uint64_t s = 1; s <= 6; s++) put_field(&w, s, 2592000u);
  CHECK(atomic_load(&h->latest_seq) == 6, "最新 %llu", (unsigned long long)atomic_load(&h->latest_seq));
  struct mv_ipc_video_slot m;
  const uint8_t* d = NULL;
  CHECK(mv_ipc_video_read(h, 6, &m, &d) == 0, "6 を読める");
  CHECK(m.seq == 6 && m.channel == 2 && m.second_field == 1 && m.rtp_timestamp == 6u * 1501u, "6 のメタデータ");
  CHECK(m.fmt.lines == 540 && m.fmt.linesize == 4800 && m.fmt.data_size == 2592000u, "6 の形式");
  CHECK(d && field_ok(d, 6, 2592000u), "6 の画素");
  CHECK(mv_ipc_video_still_valid(h, 6), "6 はまだ有効");
  CHECK(mv_ipc_video_read(h, 3, &m, &d) == 0 && field_ok(d, 3, 2592000u), "3 はまだ残っている");
  CHECK(mv_ipc_video_read(h, 2, &m, &d) < 0, "2 は 6 に上書きされた");
  CHECK(mv_ipc_video_read(h, 0, &m, &d) < 0, "0 は無い");
  CHECK(mv_ipc_video_read(h, 7, &m, &d) < 0, "7 はまだ無い");

  /* 書き込み中は読めない（7 は 3 と同じスロット） */
  uint8_t* wp = mv_ipc_video_begin(&w, 7);
  CHECK(wp != NULL, "begin");
  CHECK(mv_ipc_video_read(h, 3, &m, &d) < 0, "書き込み中のスロットの古い 1 枚は読めない");
  CHECK(mv_ipc_video_read(h, 7, &m, &d) < 0, "書き込み中の 1 枚は読めない");
  CHECK(atomic_load(&h->latest_seq) == 6, "確定するまで最新は 6");
  put_field(&w, 7, 2592000u); /* begin をもう一度呼んでから確定（同じ seq なので問題ない） */
  CHECK(mv_ipc_video_read(h, 7, &m, &d) == 0 && field_ok(d, 7, 2592000u), "確定した 7 を読める");

  /* 読んでいる間の上書きを検出する */
  CHECK(mv_ipc_video_read(h, 4, &m, &d) == 0, "4 を読み始める");
  put_field(&w, 8, 2592000u);
  CHECK(!mv_ipc_video_still_valid(h, 4), "8 に上書きされたことを検出");

  /* 画素の範囲の検査: 容量を超える大きさが書かれていたら読まない */
  put_field(&w, 9, 2592000u);
  {
    struct mv_ipc_video_header* wh = mv_ipc_vh(&w);
    mv_ipc_vslot(wh, 9 % 4)->fmt.data_size = MV_IPC_VIDEO_MAX_BYTES + 1;
  }
  CHECK(mv_ipc_video_read(h, 9, &m, &d) < 0, "容量を超える data_size は読まない");

  /* プログレッシブの最大（容量いっぱい） */
  put_field(&w, 10, MV_IPC_VIDEO_MAX_BYTES);
  CHECK(mv_ipc_video_read(h, 10, &m, &d) == 0 && field_ok(d, 10, MV_IPC_VIDEO_MAX_BYTES), "容量いっぱいの 1 枚");

  /* heartbeat と停止 */
  mv_ipc_heartbeat(&w, 4242);
  CHECK(atomic_load(&h->heartbeat_mono_ns) == 4242, "heartbeat");
  mv_ipc_mark_stopped(&w);
  CHECK(atomic_load(&h->heartbeat_mono_ns) == 0 && atomic_load(&h->producer_pid) == 0, "停止の印");
  CHECK(atomic_load(&h->ch_state) == MV_IPC_CH_ACTIVE, "停止しても系統の状態はそのまま");

  /* 受信部の再起動: 同じオブジェクトを使い回し、epoch が変わり、通し番号が振り直される */
  mv_ipc_close(&w, false);
  CHECK(mv_ipc_video_create(&w, g_prefix, 2, 0x5678, 0600, err, sizeof(err)) == 0, "作り直し: %s", err);
  CHECK(mv_ipc_reader_replaced(&r) == 0, "同じオブジェクトを使い回す（inode が同じ）");
  CHECK(atomic_load(&h->epoch) == 0x5678, "新しい epoch");
  CHECK(atomic_load(&h->latest_seq) == 0, "通し番号の振り直し");
  CHECK(atomic_load(&h->ch_state) == MV_IPC_CH_UNCONFIGURED, "状態も初期化");
  CHECK(mv_ipc_video_read(h, 10, &m, &d) < 0, "前の epoch の 1 枚は読めない");
  CHECK(atomic_load(&h->heartbeat_mono_ns) != 0, "heartbeat が戻る");

  /* 名前を外す → 読み手は「作り直された」と判断できる */
  mv_ipc_close(&w, true);
  CHECK(mv_ipc_reader_replaced(&r) == 1, "名前が外れた");
  CHECK(mv_ipc_video_create(&w, g_prefix, 2, 0x9abc, 0600, err, sizeof(err)) == 0, "新しく作る: %s", err);
  CHECK(mv_ipc_reader_replaced(&r) == 1, "別のオブジェクトになった（inode が違う）");
  mv_ipc_close(&r, false);
  CHECK(mv_ipc_open_reader(&r, g_prefix, 2, err, sizeof(err)) == 0, "開き直せる: %s", err);
  CHECK(atomic_load(&mv_ipc_vh(&r)->epoch) == 0x9abc, "開き直した先の epoch");
  mv_ipc_close(&r, false);
  mv_ipc_close(&w, true);
}

static void test_audio(void) {
  char err[256];
  struct mv_ipc_map w, r;
  CHECK(mv_ipc_audio_create(&w, g_prefix, 77, 0600, err, sizeof(err)) == 0, "音声の作成: %s", err);
  if (mv_ipc_open_reader(&r, g_prefix, 0, err, sizeof(err)) < 0) {
    CHECK(0, "音声の読み手: %s", err);
    mv_ipc_close(&w, true);
    return;
  }
  const struct mv_ipc_audio_header* h = mv_ipc_ah(&r);
  CHECK(h->slot_count == MV_IPC_AUDIO_SLOTS && h->max_frames == MV_IPC_AUDIO_MAX_FRAMES &&
            h->max_channels == 2,
        "音声ヘッダ");
  static struct mv_ipc_audio_slot b, o;
  for (uint64_t s = 1; s <= 3; s++) {
    memset(&b, 0, sizeof(b));
    b.seq = s;
    b.rtp_timestamp = (uint32_t)(s * 48);
    b.frames = 48;
    b.channels = 2;
    b.sample_rate = 48000;
    b.complete = 1;
    for (int i = 0; i < 96; i++) b.samples[i] = (int32_t)(s * 1000 + i) << 8;
    mv_ipc_audio_publish(&w, &b);
  }
  CHECK(atomic_load(&h->latest_seq) == 3, "音声の最新");
  CHECK(mv_ipc_audio_read(h, 2, &o) == 0, "2 を読める");
  CHECK(o.frames == 48 && o.channels == 2 && o.sample_rate == 48000 && o.rtp_timestamp == 96 &&
            o.samples[5] == (int32_t)(2005 << 8),
        "2 の中身");
  /* 64 を超えて書くと古いものは上書きされる */
  for (uint64_t s = 4; s <= 70; s++) {
    b.seq = s;
    mv_ipc_audio_publish(&w, &b);
  }
  CHECK(mv_ipc_audio_read(h, 2, &o) < 0, "2 は上書きされた");
  CHECK(mv_ipc_audio_read(h, 70, &o) == 0 && o.seq == 70, "70 を読める");
  /* 大きすぎる指定は切り詰める */
  b.seq = 71;
  b.frames = 5000;
  b.channels = 8;
  mv_ipc_audio_publish(&w, &b);
  CHECK(mv_ipc_audio_read(h, 71, &o) == 0 && o.frames == MV_IPC_AUDIO_MAX_FRAMES && o.channels == 2,
        "切り詰め（%u フレーム %u ch）", o.frames, o.channels);
  struct mv_ipc_audio_format af = {48000, 2, 8, 24, 1000, {0, 0, 0}};
  mv_ipc_audio_set_state(&w, MV_IPC_CH_ACTIVE, &af, "lb-audio.sdp", NULL);
  mv_ipc_set_sig(&w, MV_IPC_SIG_NO_SIGNAL); /* 音声のヘッダの sig に書かれること */
  CHECK(atomic_load(&h->ch_state) == MV_IPC_CH_ACTIVE && atomic_load(&h->sig) == MV_IPC_SIG_NO_SIGNAL,
        "音声の状態");
  CHECK(h->fmt.channels_in == 8 && h->fmt.channels_out == 2, "音声の形式");
  mv_ipc_heartbeat(&w, 99);
  CHECK(atomic_load(&h->heartbeat_mono_ns) == 99, "音声の heartbeat");
  /* 映像の名前で音声を開かない・音声の名前で映像を開かない（大きさと magic が違う） */
  struct mv_ipc_map x;
  CHECK(mv_ipc_open_reader(&x, g_prefix, 1, err, sizeof(err)) < 0, "系統1 は無い");
  mv_ipc_close(&r, false);
  mv_ipc_close(&w, true);
}

/* 2 スレッド: 書き手が上書きし続ける中で、読み手が「読めた」と判断した 1 枚は必ず正しいこと */
#define STRESS_FIELDS 20000u
#define STRESS_BYTES (64u * 1024u)
static struct mv_ipc_map g_sw;
static _Atomic int g_done;

static void* stress_writer(void* arg) {
  (void)arg;
  for (uint64_t s = 1; s <= STRESS_FIELDS; s++) {
    uint8_t* p = mv_ipc_video_begin(&g_sw, s);
    memset(p, (int)(s & 0xff), STRESS_BYTES);
    memcpy(p, &s, sizeof(s));
    struct mv_ipc_video_slot meta;
    memset(&meta, 0, sizeof(meta));
    meta.seq = s;
    meta.rtp_timestamp = (uint32_t)s;
    meta.fmt = fmt_1080i();
    meta.fmt.data_size = STRESS_BYTES;
    mv_ipc_video_commit(&g_sw, &meta);
  }
  atomic_store(&g_done, 1);
  return NULL;
}

static void test_stress(void) {
  char err[256];
  struct mv_ipc_map r;
  if (mv_ipc_video_create(&g_sw, g_prefix, 1, 1, 0600, err, sizeof(err)) < 0 ||
      mv_ipc_open_reader(&r, g_prefix, 1, err, sizeof(err)) < 0) {
    CHECK(0, "並行試験の準備: %s", err);
    return;
  }
  const struct mv_ipc_video_header* h = mv_ipc_vh(&r);
  uint8_t* buf = malloc(STRESS_BYTES);
  uint64_t ok = 0, torn = 0, bad = 0, gone = 0, last_ok = 0, backwards = 0;
  pthread_t th;
  pthread_create(&th, NULL, stress_writer, NULL);
  while (!atomic_load(&g_done)) {
    const uint64_t latest = atomic_load_explicit(&h->latest_seq, memory_order_acquire);
    if (!latest) continue;
    /* 最新と、上書きされそうな古いもの（latest-3）を交互に読む */
    const uint64_t want = (ok + torn + gone) % 2 ? latest : (latest > 3 ? latest - 3 : latest);
    struct mv_ipc_video_slot m;
    const uint8_t* d;
    if (mv_ipc_video_read(h, want, &m, &d) < 0) {
      gone++;
      continue;
    }
    memcpy(buf, d, STRESS_BYTES);
    if (!mv_ipc_video_still_valid(h, want)) {
      torn++;
      continue;
    }
    uint64_t s;
    memcpy(&s, buf, sizeof(s));
    bool good = s == want && m.seq == want && m.rtp_timestamp == (uint32_t)want;
    for (uint32_t i = 8; good && i < STRESS_BYTES; i += 61)
      if (buf[i] != (uint8_t)(want & 0xff)) good = false;
    if (buf[STRESS_BYTES - 1] != (uint8_t)(want & 0xff)) good = false;
    if (good) {
      ok++;
      if (want == latest && latest < last_ok) backwards++;
      if (want == latest) last_ok = latest;
    } else {
      bad++;
    }
  }
  pthread_join(th, NULL);
  printf("並行試験: 読めた %llu、読んでいる間に上書き %llu、すでに上書き %llu、混ざった %llu\n",
         (unsigned long long)ok, (unsigned long long)torn, (unsigned long long)gone,
         (unsigned long long)bad);
  CHECK(bad == 0, "「読めた」1 枚に別の通し番号が混ざっていない（%llu 件）", (unsigned long long)bad);
  CHECK(ok > 0, "1 枚以上読めた");
  CHECK(backwards == 0, "最新の通し番号が戻らない");
  CHECK(atomic_load(&h->latest_seq) == STRESS_FIELDS, "最後まで書けた");
  free(buf);
  mv_ipc_close(&r, false);
  mv_ipc_close(&g_sw, true);
}

/* 状態の名前。英字のキーは状態 JSON と検証スクリプトが使う */
static void test_state_names(void) {
  CHECK(!strcmp(mv_ipc_ch_state_ja(MV_IPC_CH_DISABLED), "Leave"), "無効の表示名は Leave（FR-GUI-11）");
  CHECK(!strcmp(mv_ipc_ch_state_key(MV_IPC_CH_DISABLED), "disabled"), "英字のキーは disabled のまま");
}

int main(void) {
  snprintf(g_prefix, sizeof(g_prefix), "mvtest-%d", (int)getpid());
  atexit(cleanup);
  test_names();
  test_state_names();
  test_video_basic();
  test_audio();
  test_stress();
  printf("test_ipc: %d 件合格、%d 件不合格\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
