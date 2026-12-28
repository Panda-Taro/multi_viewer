/*
 * test_sdp.c ― SDP の解釈・受理判定の単体試験（MTL 不要。ステップ1a の確認1・確認6）
 *
 *   make -C receiver test        （既定で receiver/tests/samples を読む）
 *   build/test_sdp <samples ディレクトリ>
 *
 * 付録F の 4 本（再構成）から取り出す値、表記のゆれ（FR-VID-07）、ptime の正規化（IF-AUD-05）、
 * 対応範囲外の拒否と理由（FR-VID-03）を確かめる。失敗があれば終了コード 1。
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/mv_sdp.h"

static int g_fail, g_pass;
static const char* g_dir = "tests/samples";

#define CHECK(cond, ...)                                    \
  do {                                                      \
    if (cond) {                                             \
      g_pass++;                                             \
    } else {                                                \
      g_fail++;                                             \
      printf("  NG %s:%d: ", __FILE__, __LINE__);           \
      printf(__VA_ARGS__);                                  \
      printf("  （%s）\n", #cond);                           \
    }                                                       \
  } while (0)

struct res {
  int ret;
  struct mv_stream st;
  struct mv_verdict v;
};

static struct res* load(const char* name, enum mv_media_kind kind, bool strict) {
  static struct res r;
  static struct mv_sdp sdp;
  char path[512], err[512];
  memset(&r, 0, sizeof(r));
  snprintf(path, sizeof(path), "%s/%s", g_dir, name);
  if (mv_sdp_load_file(path, &sdp, err, sizeof(err)) < 0) {
    printf("  NG %s を読めない: %s\n", path, err);
    g_fail++;
    r.ret = -2;
    return &r;
  }
  r.ret = mv_sdp_get_stream(&sdp, kind, strict, &r.st, &r.v);
  return &r;
}

static struct res* parse_text(const char* text, enum mv_media_kind kind) {
  static struct res r;
  static struct mv_sdp sdp;
  memset(&r, 0, sizeof(r));
  if (mv_sdp_parse(text, &sdp) < 0) {
    r.ret = -2;
    return &r;
  }
  r.ret = mv_sdp_get_stream(&sdp, kind, false, &r.st, &r.v);
  return &r;
}

static bool ip_is(const uint8_t ip[4], const char* s) {
  char b[20];
  mv_ip_str(ip, b, sizeof(b));
  return !strcmp(b, s);
}

static bool any_contains(char (*arr)[MV_SDP_MSG_LEN], int n, const char* needle) {
  for (int i = 0; i < n; i++)
    if (strstr(arr[i], needle)) return true;
  return false;
}

static void dump_verdict(const struct res* r) { mv_verdict_print(stdout, &r->v, "      "); }

static void leg_is(const struct res* r, int l, const char* dst, unsigned port, const char* src,
                   bool mc, const char* label) {
  const struct mv_stream_leg* L = &r->st.leg[l];
  char d[20], s[20];
  mv_ip_str(L->dst_ip, d, sizeof(d));
  mv_ip_str(L->src_ip, s, sizeof(s));
  CHECK(L->present, "%s %s系がない", label, l ? "B" : "A");
  CHECK(ip_is(L->dst_ip, dst), "%s %s系の宛先 %s（期待 %s）", label, l ? "B" : "A", d, dst);
  CHECK(L->udp_port == port, "%s %s系のポート %u（期待 %u）", label, l ? "B" : "A", L->udp_port, port);
  if (src) {
    CHECK(L->has_src && ip_is(L->src_ip, src), "%s %s系の source %s（期待 %s）", label,
          l ? "B" : "A", L->has_src ? s : "なし", src);
  }
  CHECK(L->multicast == mc, "%s %s系のマルチキャスト判定", label, l ? "B" : "A");
}

/* ------------------------------------------------------------------------- */
static void test_appendix_f(void) {
  printf("[1] 付録F の SDP（4 本、再構成）\n");
  struct res* r;

  r = load("appf-xscend-video.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0, "Xscend 映像が受理されない");
  if (r->ret) dump_verdict(r);
  CHECK(r->st.n_legs == 2, "Xscend 映像の系統数 %d", r->st.n_legs);
  leg_is(r, 0, "233.252.0.11", 50020, "192.0.2.11", true, "Xscend 映像");
  leg_is(r, 1, "233.252.0.12", 50020, "198.51.100.11", true, "Xscend 映像");
  CHECK(!strcmp(r->st.leg[0].mid, "PRIMARY") && !strcmp(r->st.leg[1].mid, "SECONDARY"),
        "Xscend 映像の mid");
  CHECK(r->st.video.pm == MV_PM_BPM, "Xscend 映像は BPM");
  CHECK(r->st.video.width == 1920 && r->st.video.height == 1080 && r->st.video.interlace,
        "Xscend 映像の解像度・走査");
  CHECK(r->st.video.rate_num == 30000 && r->st.video.rate_den == 1001, "exactframerate");
  CHECK(r->st.video.out_rate == MV_RATE_59_94, "出力はフィールド 59.94（IF-VID-07）");
  CHECK(r->st.video.out_rate_hz > 59.93 && r->st.video.out_rate_hz < 59.95, "out_rate_hz %.4f",
        r->st.video.out_rate_hz);
  CHECK(r->st.video.field_height == 540, "1 フィールド 540 ライン（%u）", r->st.video.field_height);
  CHECK(r->st.video.depth == 10, "depth");
  CHECK(strstr(r->st.ts_refclk, "00-00-5E-FF-FE-00-53-01:55") != NULL, "ts-refclk の記録 %s",
        r->st.ts_refclk);
  CHECK(r->v.n_warn == 0, "Xscend 映像に警告がある（ts-refclk 等で警告してはならない。FR-VID-08）");
  if (r->v.n_warn) dump_verdict(r);
  CHECK(any_contains(r->v.note, r->v.n_note, "FR-VID-08"), "ts-refclk を記録のみとする補足");
  CHECK(any_contains(r->v.note, r->v.n_note, "IF-VID-07"), "IF-VID-07 の補足");

  r = load("appf-fa1616-video.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0, "FA-1616 映像が受理されない（a=recvonly で拒否してはならない）");
  if (r->ret) dump_verdict(r);
  leg_is(r, 0, "233.252.0.21", 50020, "192.0.2.21", true, "FA-1616 映像");
  leg_is(r, 1, "233.252.0.22", 50020, "198.51.100.21", true, "FA-1616 映像");
  CHECK(r->st.video.pm == MV_PM_GPM, "FA-1616 映像は GPM");
  CHECK(r->st.video.out_rate == MV_RATE_59_94 && r->st.video.field_height == 540, "FA-1616 のレート");
  CHECK(!strcmp(r->st.direction, "recvonly"), "a=recvonly の記録 %s", r->st.direction);
  CHECK(strstr(r->st.ts_refclk, "00-00-00-00-00-00-00-00:127") != NULL, "ts-refclk（ドメイン127）");
  CHECK(r->v.n_warn == 0, "FA-1616 映像に警告がある");
  if (r->v.n_warn) dump_verdict(r);
  CHECK(any_contains(r->v.note, r->v.n_note, "FR-VID-07"), "recvonly を無視する補足");

  r = load("appf-xscend-audio.sdp", MV_MEDIA_AUDIO, false);
  CHECK(r->ret == 0, "Xscend 音声が受理されない");
  if (r->ret) dump_verdict(r);
  leg_is(r, 0, "233.252.0.13", 50030, "192.0.2.11", true, "Xscend 音声");
  leg_is(r, 1, "233.252.0.14", 50030, "198.51.100.11", true, "Xscend 音声");
  CHECK(r->st.audio.enc == MV_AENC_L24 && r->st.audio.bits == 24, "L24");
  CHECK(r->st.audio.clock == 48000 && r->st.audio.channels == 8, "48kHz 8ch");
  CHECK(r->st.audio.ptime_us == 125, "ptime 0.125 → 125µs（%u）", r->st.audio.ptime_us);
  CHECK(r->st.audio.samples_per_pkt == 6 && r->st.audio.pkt_bytes == 144, "1 パケット 6 サンプル・144 バイト");
  CHECK(r->st.audio.use_channels == 2, "先頭 2ch を使う");
  CHECK(r->v.n_warn == 0, "Xscend 音声に警告がある");

  r = load("appf-fa1616-audio.sdp", MV_MEDIA_AUDIO, false);
  CHECK(r->ret == 0, "FA-1616 音声が受理されない（ptime 0.12 で拒否してはならない）");
  if (r->ret) dump_verdict(r);
  leg_is(r, 0, "233.252.0.23", 50030, "192.0.2.21", true, "FA-1616 音声");
  leg_is(r, 1, "233.252.0.24", 50030, "198.51.100.21", true, "FA-1616 音声");
  CHECK(r->st.audio.ptime_us == 125, "ptime 0.12 → 125µs（%u）", r->st.audio.ptime_us);
  CHECK(!strcmp(r->st.audio.ptime_raw, "0.12"), "ptime の字面 %s", r->st.audio.ptime_raw);
  CHECK(!strcmp(r->st.audio.channel_order, "SMPTE2110.(U08)"), "channel-order %s",
        r->st.audio.channel_order);
  CHECK(any_contains(r->v.note, r->v.n_note, "IF-AUD-05"), "0.12 を 125µs とした補足");
  CHECK(r->v.n_warn == 0, "FA-1616 音声に警告がある");

  /* 映像の SDP を音声として読むと「音声の m= が無い」で拒否される */
  r = load("appf-xscend-video.sdp", MV_MEDIA_AUDIO, false);
  CHECK(r->ret != 0, "映像の SDP を音声として受理した");
}

static void test_variants(void) {
  printf("[2] 表記のゆれ・受理されるべき変種\n");
  struct res* r;
  r = load("ok-video-mid-lowercase.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0 && ip_is(r->st.leg[0].dst_ip, "239.1.1.1"), "小文字の mid");
  r = load("ok-video-mid-swapped.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0, "SECONDARY 先の並び");
  CHECK(ip_is(r->st.leg[0].dst_ip, "239.1.1.1") && ip_is(r->st.leg[1].dst_ip, "239.1.2.1"),
        "SECONDARY 先でも PRIMARY が A系");
  CHECK(!strcmp(r->st.leg[0].mid, "PRIMARY"), "A系の mid %s", r->st.leg[0].mid);
  r = load("ok-video-mid-order-only.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0 && ip_is(r->st.leg[0].dst_ip, "239.1.1.1"), "mid 名が無いときは並び");
  CHECK(any_contains(r->v.note, r->v.n_note, "並び"), "並びで決めた旨の補足");
  r = load("ok-video-no-pm.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0 && r->st.video.pm == MV_PM_NONE && r->v.n_warn >= 1, "PM なしは警告のみ");
  /* 1080/59.94p（IF-VID-07）。出力のレートは exactframerate のまま、1 枚は 1080 ライン */
  r = load("ok-video-1080p5994.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0, "1080p59.94 が受理されない");
  if (r->ret) dump_verdict(r);
  CHECK(r->st.video.out_rate == MV_RATE_59_94 && r->st.video.out_rate_hz > 59.93 &&
            r->st.video.out_rate_hz < 59.95,
        "1080p59.94 の出力レート %.4f", r->st.video.out_rate_hz);
  CHECK(!r->st.video.interlace && r->st.video.field_height == 1080, "1080p59.94 の 1 枚は 1080 ライン（%u）",
        r->st.video.field_height);
  CHECK(mv_video_format_id(&r->st.video) == MV_VFMT_1080P5994, "1080p59.94 の判別");
  r = load("appf-fa1616-video.sdp", MV_MEDIA_VIDEO, false);
  CHECK(mv_video_format_id(&r->st.video) == MV_VFMT_1080I5994, "1080i59.94 の判別");
  r = load("ok-video-no-source-filter.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0 && r->v.n_warn >= 1, "source-filter なしは通常は警告のみ");
  r = load("ok-video-no-source-filter.sdp", MV_MEDIA_VIDEO, true);
  CHECK(r->ret != 0 && any_contains(r->v.err, r->v.n_err, "source-filter"),
        "--strict-sdp では source-filter なしを拒否");
  r = load("ok-video-single-leg.sdp", MV_MEDIA_VIDEO, false);
  CHECK(r->ret == 0 && r->st.n_legs == 1, "DUP なしは 1 系統");
  r = load("ok-audio-ptime1.sdp", MV_MEDIA_AUDIO, false);
  CHECK(r->ret == 0 && r->st.audio.ptime_us == 1000 && r->st.audio.pkt_bytes == 1152, "ptime 1");
  r = load("ok-audio-l16-2ch.sdp", MV_MEDIA_AUDIO, false);
  CHECK(r->ret == 0 && r->st.audio.bits == 16 && r->st.audio.channels == 2 &&
            r->st.audio.pkt_bytes == 192 && r->st.audio.use_channels == 2,
        "L16 2ch");
  r = load("ok-audio-no-ptime.sdp", MV_MEDIA_AUDIO, false);
  CHECK(r->ret == 0 && r->st.audio.ptime_us == 1000 && r->v.n_warn >= 1, "ptime なしは 1ms＋警告");
  r = load("ok-audio-l24-1ch.sdp", MV_MEDIA_AUDIO, false);
  CHECK(r->ret == 0 && r->st.audio.channels == 1 && r->st.audio.use_channels == 1, "1ch");
}

static void test_rejects(void) {
  printf("[3] 対応範囲外の拒否と理由（FR-VID-03）\n");
  static const struct {
    const char* file;
    enum mv_media_kind kind;
    const char* reason; /* 理由に含まれるべき文字列 */
  } t[] = {
      {"ng-video-1080p2997.sdp", MV_MEDIA_VIDEO, "IF-VID-02"},
      {"ng-video-720p5994.sdp", MV_MEDIA_VIDEO, "IF-VID-02"},
      {"ng-video-1080i50.sdp", MV_MEDIA_VIDEO, "IF-VID-02"},
      {"ng-video-rgb.sdp", MV_MEDIA_VIDEO, "IF-VID-03"},
      {"ng-video-pm-unknown.sdp", MV_MEDIA_VIDEO, "IF-VID-06"},
      {"ng-video-segmented.sdp", MV_MEDIA_VIDEO, "segmented"},
      {"ng-video-depth16.sdp", MV_MEDIA_VIDEO, "depth=16"},
      {"ng-video-ab-mismatch.sdp", MV_MEDIA_VIDEO, "PM"},
      {"ng-video-jxsv.sdp", MV_MEDIA_VIDEO, "jxsv"},
      {"ng-video-no-conn.sdp", MV_MEDIA_VIDEO, "c="},
      {"ng-video-ipv6.sdp", MV_MEDIA_VIDEO, "IPv6"},
      {"ng-video-dup-missing-mid.sdp", MV_MEDIA_VIDEO, "FR-VID-07"},
      {"ng-audio-am824.sdp", MV_MEDIA_AUDIO, "AM824"},
      {"ng-audio-44k.sdp", MV_MEDIA_AUDIO, "44100"},
      {"ng-audio-ptime20.sdp", MV_MEDIA_AUDIO, "IF-AUD-05"},
      {"ng-audio-pkt-too-large.sdp", MV_MEDIA_AUDIO, "1440"},
  };
  for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
    struct res* r = load(t[i].file, t[i].kind, false);
    CHECK(r->ret == -1, "%s が拒否されない", t[i].file);
    CHECK(r->v.n_err >= 1 && any_contains(r->v.err, r->v.n_err, t[i].reason),
          "%s の理由に「%s」が無い", t[i].file, t[i].reason);
    if (r->ret == -1 && r->v.n_err) printf("    %s → %s\n", t[i].file, r->v.err[0]);
  }
}

/* 解像度・走査方式・フレームレートの組み合わせ（IF-VID-01、IF-VID-02）。理由は途中で切れないこと */
static void test_formats(void) {
  printf("[3b] 受け付ける 2 つのフォーマット（IF-VID-02）\n");
  static const struct {
    int w, h;
    bool i;
    const char* rate;
    bool ok;
  } t[] = {{1920, 1080, true, "30000/1001", true},   {1920, 1080, false, "60000/1001", true},
           {1920, 1080, true, "60000/1001", false},  {1920, 1080, false, "30000/1001", false},
           {1920, 1080, true, "30", false},          {1920, 1080, false, "60", false},
           {1920, 1080, true, "25", false},          {1920, 1080, false, "50", false},
           {1920, 1080, false, "24000/1001", false}, {1280, 720, false, "60000/1001", false},
           {3840, 2160, false, "60000/1001", false}, {1920, 540, true, "30000/1001", false},
           {1920, 1080, false, "77/3", false}};
  for (size_t k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
    char s[640];
    snprintf(s, sizeof(s),
             "v=0\ns=fmt\nt=0 0\nm=video 50020 RTP/AVP 96\nc=IN IP4 239.1.1.1/64\n"
             "a=source-filter: incl IN IP4 239.1.1.1 192.0.2.1\na=rtpmap:96 raw/90000\n"
             "a=fmtp:96 sampling=YCbCr-4:2:2; width=%d; height=%d; exactframerate=%s; depth=10; "
             "TCS=SDR; PM=2110GPM%s\n",
             t[k].w, t[k].h, t[k].rate, t[k].i ? "; interlace" : "");
    struct res* r = parse_text(s, MV_MEDIA_VIDEO);
    CHECK((r->ret == 0) == t[k].ok, "%dx%d%s %s", t[k].w, t[k].h, t[k].i ? "i" : "p", t[k].rate);
    if (!t[k].ok)
      CHECK(r->v.n_err == 1 && strstr(r->v.err[0], "1080/59.94i") && strstr(r->v.err[0], "1080/59.94p") &&
                strstr(r->v.err[0], "IF-VID-02）"),
            "拒否の理由は 1 つで、受け付ける形式を示す: %s", r->v.n_err ? r->v.err[0] : "なし");
    CHECK(!any_contains(r->v.note, r->v.n_note, "FR-VID-04"), "廃止した FR-VID-04 を参照しない");
  }
}

static void test_loopback(void) {
  printf("[4] VM のループバック試験用 SDP\n");
  struct res* r;
  r = load("lb-video-bpm-refclk55.sdp", MV_MEDIA_VIDEO, true);
  CHECK(r->ret == 0, "lb-video-bpm-refclk55");
  if (r->ret) dump_verdict(r);
  leg_is(r, 0, "127.0.0.1", 20000, "127.0.0.1", false, "lb BPM");
  leg_is(r, 1, "127.0.0.1", 20100, "127.0.0.1", false, "lb BPM");
  CHECK(r->st.video.pm == MV_PM_BPM && !strcmp(r->st.direction, "recvonly"), "lb BPM の PM／recvonly");
  r = load("lb-video-gpm-refclk127.sdp", MV_MEDIA_VIDEO, true);
  CHECK(r->ret == 0 && r->st.video.pm == MV_PM_GPM && r->st.leg[0].udp_port == 20200, "lb GPM");
  /* ステップ1b: 系統3・4 用（系統ごとに宛先ポートが重ならないこと） */
  r = load("lb-video-ch3-bpm-refclk0.sdp", MV_MEDIA_VIDEO, true);
  CHECK(r->ret == 0 && r->st.video.pm == MV_PM_BPM && r->st.n_legs == 2 && r->st.leg[0].udp_port == 20400 &&
            r->st.leg[1].udp_port == 20500 && r->st.video.field_height == 540,
        "lb 系統3（BPM、20400／20500）");
  if (r->ret) dump_verdict(r);
  r = load("lb-video-ch4-gpm-refclk1.sdp", MV_MEDIA_VIDEO, true);
  CHECK(r->ret == 0 && r->st.video.pm == MV_PM_GPM && r->st.n_legs == 2 && r->st.leg[0].udp_port == 20600 &&
            r->st.leg[1].udp_port == 20700 && !strcmp(r->st.direction, "recvonly"),
        "lb 系統4（GPM、20600／20700、recvonly）");
  if (r->ret) dump_verdict(r);
  /* 1080/59.94p の 3 本。宛先ポートは、ほかの lb-video-* と重ならない */
  static const struct {
    const char* f;
    unsigned port;
    enum mv_pm pm;
  } p[] = {{"lb-video-p1-1080p5994-bpm.sdp", 20800, MV_PM_BPM},
           {"lb-video-p2-1080p5994-gpm.sdp", 21000, MV_PM_GPM},
           {"lb-video-p3-1080p5994-gpm.sdp", 21200, MV_PM_GPM}};
  for (size_t i = 0; i < sizeof(p) / sizeof(p[0]); i++) {
    r = load(p[i].f, MV_MEDIA_VIDEO, true);
    CHECK(r->ret == 0 && mv_video_format_id(&r->st.video) == MV_VFMT_1080P5994 && r->st.video.pm == p[i].pm &&
              r->st.n_legs == 2 && r->st.leg[0].udp_port == p[i].port && r->st.leg[1].udp_port == p[i].port + 100,
          "%s", p[i].f);
    if (r->ret) dump_verdict(r);
  }
  static const struct {
    const char* f;
    unsigned port, us;
  } a[] = {{"lb-audio-ptime0125.sdp", 30000, 125},  {"lb-audio-ptime012.sdp", 30200, 125},
           {"lb-audio-ptime1.sdp", 30400, 1000},    {"lb-audio-ptime-mismatch.sdp", 30000, 1000}};
  for (size_t i = 0; i < sizeof(a) / sizeof(a[0]); i++) {
    r = load(a[i].f, MV_MEDIA_AUDIO, true);
    CHECK(r->ret == 0 && r->st.leg[0].udp_port == a[i].port && r->st.audio.ptime_us == a[i].us,
          "%s（ポート %u、ptime %u）", a[i].f, r->st.leg[0].udp_port, r->st.audio.ptime_us);
  }
}

static void test_ptime_table(void) {
  printf("[5] ptime の正規化（IF-AUD-05）\n");
  static const struct {
    double ms;
    unsigned us;
  } t[] = {{0.12, 125}, {0.125, 125}, {0.13, 125},  {0.15, 125}, {0.25, 250},  {0.333, 333},
           {0.33, 333}, {1.0, 1000},  {1.2, 1000},  {4.0, 4000}, {20.0, 0},    {2.0, 0},
           {0.0, 0},    {-1.0, 0}};
  for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
    const unsigned got = mv_ptime_normalize_us(t[i].ms);
    CHECK(got == t[i].us, "ptime %.3f → %u（期待 %u）", t[i].ms, got, t[i].us);
  }
}

static void test_text(void) {
  printf("[6] 字面の扱い（CRLF、セッション単位の属性）\n");
  const char* crlf =
      "v=0\r\no=- 1 1 IN IP4 10.0.0.1\r\ns=crlf\r\nt=0 0\r\na=group:DUP PRIMARY SECONDARY\r\n"
      "m=audio 50030 RTP/AVP 97\r\nc=IN IP4 239.3.1.1/64\r\n"
      "a=source-filter: incl IN IP4 239.3.1.1 10.0.0.1\r\na=rtpmap:97 L24/48000/8\r\n"
      "a=ptime:0.125\r\na=mid:PRIMARY\r\n"
      "m=audio 50030 RTP/AVP 97\r\nc=IN IP4 239.3.2.1/64\r\n"
      "a=source-filter: incl IN IP4 239.3.2.1 10.0.0.2\r\na=rtpmap:97 L24/48000/8\r\n"
      "a=ptime:0.125\r\na=mid:SECONDARY\r\n";
  struct res* r = parse_text(crlf, MV_MEDIA_AUDIO);
  CHECK(r->ret == 0 && r->st.n_legs == 2 && r->st.audio.ptime_us == 125, "CRLF の SDP");
  CHECK(ip_is(r->st.leg[1].src_ip, "10.0.0.2"), "CRLF の B系 source");

  const char* sess =
      "v=0\no=- 1 1 IN IP4 10.0.0.1\ns=session-level\nt=0 0\nc=IN IP4 239.4.1.1/64\n"
      "a=source-filter: incl IN IP4 239.4.1.1 10.0.0.9\na=recvonly\n"
      "a=ts-refclk:ptp=IEEE1588-2008:01-02-03-04-05-06-07-08:0\n"
      "m=video 50020 RTP/AVP 100\na=rtpmap:100 raw/90000\n"
      "a=fmtp:100 sampling=YCbCr-4:2:2; width=1920; height=1080; exactframerate=30000/1001; "
      "depth=10; PM=2110GPM; TP=2110TPW; interlace\n";
  r = parse_text(sess, MV_MEDIA_VIDEO);
  CHECK(r->ret == 0, "セッション単位の c=／source-filter を引き継ぐ");
  if (r->ret) dump_verdict(r);
  CHECK(ip_is(r->st.leg[0].dst_ip, "239.4.1.1") && ip_is(r->st.leg[0].src_ip, "10.0.0.9"),
        "引き継いだ宛先と source");
  CHECK(r->st.leg[0].pt == 100 && !strcmp(r->st.direction, "recvonly"), "PT とセッション単位の recvonly");
  CHECK(strstr(r->st.ts_refclk, "07-08:0") != NULL, "ドメイン0 の ts-refclk でも受理（FR-VID-08）");
}

int main(int argc, char** argv) {
  if (argc > 1) g_dir = argv[1];
  test_appendix_f();
  test_variants();
  test_rejects();
  test_formats();
  test_loopback();
  test_ptime_table();
  test_text();
  printf("結果: %d 件中 %d 件 OK、%d 件 NG\n", g_pass + g_fail, g_pass, g_fail);
  return g_fail ? 1 : 0;
}
