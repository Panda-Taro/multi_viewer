/*
 * mv-receiver ― MultiViewer 受信部（ステップ1a）の単体プロセス
 *
 * SDP ファイル（映像・音声）と最小限のオプション（または設定ファイル）で、
 * 1 系統（映像 1＋音声 1）の ST2110 ストリームを ST2022-7 の A系／B系で受信する。
 * 1a では IPC を持たない。受信したフィールドは内部のコールバックに渡し、
 * ログ・統計・（任意で）フィールドのファイル保存で観察できるようにする。
 *
 * 使い方は mv-receiver --help、または receiver/README.md を参照。
 *
 * 終了コード: 0=正常 / 1=引数・設定の誤り、実行時の失敗 / 2=SDP を拒否 /
 *             3=安全確認で中止、または MTL の初期化・セッション作成に失敗
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "mv_netvsc_guard.h"
#include "mv_rx.h"
#include "mv_sdp.h"

#define EXIT_USAGE 1
#define EXIT_SDP 2
#define EXIT_MTL 3

struct opts {
  char video_sdp[MV_PATH_LEN];
  char audio_sdp[MV_PATH_LEN];
  char field_log[MV_PATH_LEN];
  char dump_dir[MV_PATH_LEN];
  int dump_fields;
  bool dump_fields_set;
  bool preflight, check_sdp, strict_sdp, kv;
  struct mv_rx_config cfg;
};

/* フィールド・音声の観察（1b ではここが合成部への受け渡しに置き換わる） */
struct observer {
  FILE* field_log;
  const char* dump_dir;
  int dump_left;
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

/* ------------------------------------------------------------------------- */
/* 設定（設定ファイルとコマンドラインで同じキー）                                */
/* ------------------------------------------------------------------------- */
static void usage(FILE* o) {
  fprintf(o,
          "使い方: mv-receiver [オプション]\n"
          "  SDP\n"
          "    --video-sdp FILE        映像の SDP（ST2110-20。a=group:DUP があれば A系／B系）\n"
          "    --audio-sdp FILE        音声の SDP（ST2110-30。同上）\n"
          "    --strict-sdp            マルチキャストで a=source-filter が無い SDP を拒否する\n"
          "  MTL のポート（系統ごと。kernel:<if>＝kernel socket／native_af_xdp:<if>＝AF_XDP／PCI＝DPDK）\n"
          "    --port-a NAME           A系（PRIMARY）のポート\n"
          "    --port-b NAME           B系（SECONDARY）のポート（省略すると A系だけを受信）\n"
          "    --sip-a/--sip-b IP      ポートの IP（DPDK の PCI ポートでは必須）\n"
          "    --netmask-a/-b, --gateway-a/-b IP\n"
          "    --legs auto|a|b|ab      受信する系統（既定 auto: ポートが指定された系統）\n"
          "  観察\n"
          "    --stats-interval SEC    統計を出す間隔（既定 5、0 で出さない）\n"
          "    --stats-json FILE       統計と出来事を JSON Lines で追記する\n"
          "    --summary FILE          終了時に key=value で集計を書く（検証スクリプト用）\n"
          "    --field-log FILE        フィールド 1 枚ごとの記録（CSV）\n"
          "    --dump-dir DIR          受信したフィールドを伝送形式のままファイルに保存する\n"
          "    --dump-fields N         保存する枚数（既定 2。--dump-dir と併用）\n"
          "  受信\n"
          "    --no-signal-ms MS       信号なしと判定するまでの時間（既定 1000。FR-GUI-11）\n"
          "    --audio-frame-ms MS     音声の 1 フレームの長さ（既定 10）\n"
          "    --audio-ptime-fallback on|off  SDP の ptime と実ストリームが食い違うとき作り直す（既定 on）\n"
          "    --path-diff auto|on|off 経路差の計測（タイミングパーサ。既定 auto＝2 系統のとき on）\n"
          "    --video-framebuffers N  映像の受信バッファ数（既定 3）\n"
          "    --lcores LIST           MTL に渡す lcore（既定は MTL に任せる。複数の MTL プロセスを\n"
          "                            同時に動かすときは指定しない。mv_rx.h の説明を参照）\n"
          "    --duration SEC          指定秒数で終了（既定 0＝Ctrl-C まで）\n"
          "    --mtl-log-level LEVEL   debug|info|notice|warning|error|crit（既定 info）\n"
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

static bool is_flag_key(const char* k) {
  return !strcmp(k, "preflight") || !strcmp(k, "check-sdp") || !strcmp(k, "strict-sdp") ||
         !strcmp(k, "kv") || !strcmp(k, "help");
}

/* キーと値を 1 つ適用する。戻り値: 0=成功 / -1=誤り（err に理由） */
static int apply(struct opts* o, const char* key, const char* val, char* err, size_t errlen) {
  struct mv_rx_config* c = &o->cfg;
  bool b;
#define BAD(...)                          \
  do {                                    \
    snprintf(err, errlen, __VA_ARGS__);   \
    return -1;                            \
  } while (0)
  if (!strcmp(key, "video-sdp")) {
    if (!copy_str(o->video_sdp, sizeof(o->video_sdp), val)) BAD("video-sdp のパスが長すぎる");
  } else if (!strcmp(key, "audio-sdp")) {
    if (!copy_str(o->audio_sdp, sizeof(o->audio_sdp), val)) BAD("audio-sdp のパスが長すぎる");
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
    o->dump_fields_set = true;
  } else if (!strcmp(key, "no-signal-ms")) {
    if (!parse_int(val, 200, 60000, &c->no_signal_ms)) BAD("no-signal-ms は 200〜60000");
  } else if (!strcmp(key, "audio-frame-ms")) {
    if (!parse_int(val, 1, 100, &c->audio_frame_ms)) BAD("audio-frame-ms は 1〜100");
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
  struct mv_rx_config* c = &o->cfg;
  c->stats_interval_s = 5;
  c->no_signal_ms = 1000;
  c->audio_frame_ms = 10;
  c->audio_ptime_fallback = true;
  c->path_diff = -1;
  c->video_framebuffers = 3;
  c->mtl_log_level = 1; /* MTL_LOG_LEVEL_INFO */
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
/* 戻り値: 0=受理 / -1=拒否・読めない */
static int load_stream(const char* path, enum mv_media_kind kind, bool strict, bool kv,
                       struct mv_stream* st) {
  struct mv_sdp* sdp = calloc(1, sizeof(*sdp));
  struct mv_verdict* v = calloc(1, sizeof(*v));
  int ret = -1;
  char err[512];
  if (!sdp || !v) {
    fprintf(stderr, "メモリを確保できません\n");
    goto out;
  }
  printf("--- %sの SDP: %s ---\n", mv_kind_name(kind), path);
  if (mv_sdp_load_file(path, sdp, err, sizeof(err)) < 0) {
    printf("  拒否の理由: %s\n", err);
    goto out;
  }
  for (int i = 0; i < sdp->n_note; i++) printf("  字面: %s\n", sdp->note[i]);
  ret = mv_sdp_get_stream(sdp, kind, strict, st, v);
  if (st->n_legs > 0) mv_stream_print(stdout, st);
  mv_verdict_print(stdout, v, "  ");
  printf("  判定: %s\n", ret == 0 ? "受理" : "拒否（受信しない。FR-VID-03）");
  if (kv) mv_stream_print_kv(stdout, kind == MV_MEDIA_VIDEO ? "video" : "audio", st, v);
out:
  free(sdp);
  free(v);
  return ret;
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
  if (ob->field_log) {
    fprintf(ob->field_log, "%" PRIu64 ",%u,%d,%u,%u,%zu,%zu,%d,%u,%u,%u,", f->seq, f->rtp_timestamp,
            f->second_field ? 2 : 1, f->field_lines, f->height_full, f->linesize, f->data_size,
            f->complete ? 1 : 0, f->pkts_total, f->pkts_leg[MV_LEG_A], f->pkts_leg[MV_LEG_B]);
    if (f->has_path_diff)
      fprintf(ob->field_log, "%" PRId64, f->path_diff_ns);
    fprintf(ob->field_log, ",%.3f\n", (double)f->arrival_mono_ns / 1e6);
  }
  if (ob->dump_left > 0 && ob->dump_dir && f->data && f->data_size) {
    char path[MV_PATH_LEN + 64];
    snprintf(path, sizeof(path), "%s/field_%06" PRIu64 "_%s_%ux%u_ls%zu%s.pgroup", ob->dump_dir,
             f->seq, f->second_field ? "f2" : "f1", f->width, f->field_lines, f->linesize,
             f->complete ? "" : "_incomplete");
    FILE* d = fopen(path, "wb");
    if (d) {
      const size_t n = fwrite(f->data, 1, f->data_size, d);
      fclose(d);
      ob->dump_bytes += n;
      ob->dumped++;
    } else {
      fprintf(stderr, "フィールドを保存できません: %s（%s）\n", path, strerror(errno));
    }
    ob->dump_left--;
  }
}

static void on_audio(const struct mv_audio_block* b, void* user) {
  struct observer* ob = user;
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
  struct opts o;
  defaults(&o);
  const int pa = parse_args(&o, argc, argv);
  if (pa > 0) return 0;
  if (pa < 0) {
    fprintf(stderr, "（--help で使い方を表示）\n");
    return EXIT_USAGE;
  }
  if (!o.video_sdp[0] && !o.audio_sdp[0]) {
    fprintf(stderr, "--video-sdp と --audio-sdp の少なくとも一方が必要です\n");
    usage(stderr);
    return EXIT_USAGE;
  }

  /* 1) SDP の解釈と検証（受理できないものは理由を出して受信しない。FR-VID-03） */
  struct mv_stream vst, ast;
  memset(&vst, 0, sizeof(vst));
  memset(&ast, 0, sizeof(ast));
  bool rejected = false;
  if (o.video_sdp[0] && load_stream(o.video_sdp, MV_MEDIA_VIDEO, o.strict_sdp, o.kv, &vst) < 0)
    rejected = true;
  if (o.audio_sdp[0] && load_stream(o.audio_sdp, MV_MEDIA_AUDIO, o.strict_sdp, o.kv, &ast) < 0)
    rejected = true;
  if (rejected) {
    printf("結果: SDP を拒否したため受信しません\n");
    return EXIT_SDP;
  }

  /* 2) 受信する系統（MTL 不要） */
  char why[512], note[256];
  const struct {
    const char* sdp;
    const struct mv_stream* st;
    const char* name;
  } list[2] = {{o.video_sdp, &vst, "映像"}, {o.audio_sdp, &ast, "音声"}};
  for (int i = 0; i < 2; i++) {
    if (!list[i].sdp[0]) continue;
    int mask = 0;
    if (mv_rx_plan_legs(&o.cfg, list[i].st, &mask, why, sizeof(why), note, sizeof(note)) < 0) {
      if (o.check_sdp) {
        printf("%s: 受信する系統を決められない（%s）。--check-sdp のため続行\n", list[i].name, why);
        continue;
      }
      fprintf(stderr, "%s: %s\n", list[i].name, why);
      return EXIT_USAGE;
    }
    printf("%s: 受信する系統 %s%s%s%s\n", list[i].name,
           mask == 3 ? "A＋B（ST2022-7）" : (mask == 1 ? "A のみ" : "B のみ"), note[0] ? "（" : "",
           note, note[0] ? "）" : "");
    if (o.kv)
      printf("%s.legs_planned=%s\n", list[i].st == &vst ? "video" : "audio",
             mask == 3 ? "ab" : (mask == 1 ? "a" : "b"));
  }
  if (o.check_sdp) {
    printf("結果: SDP を受理（--check-sdp のため受信しません）\n");
    return 0;
  }

  /* 3) Hyper-V 上の安全確認（付録F-4。物理サーバーでは常に実行可） */
  if (mv_netvsc_guard(stdout) < 0) return EXIT_MTL;
  if (o.preflight) {
    printf("結果: 事前確認のみ（--preflight）。MTL は初期化していません\n");
    return 0;
  }

  /* 4) 受信 */
  struct observer ob;
  memset(&ob, 0, sizeof(ob));
  if (o.field_log[0]) {
    ob.field_log = fopen(o.field_log, "w");
    if (!ob.field_log) {
      fprintf(stderr, "field-log を開けません: %s（%s）\n", o.field_log, strerror(errno));
      return EXIT_USAGE;
    }
    fprintf(ob.field_log,
            "seq,rtp_timestamp,field,field_lines,height_full,linesize,data_size,complete,"
            "pkts_total,pkts_a,pkts_b,path_diff_ns,arrival_ms\n");
  }
  if (o.dump_dir[0]) {
    if (mkdir_p(o.dump_dir) < 0) {
      fprintf(stderr, "dump-dir を作れません: %s（%s）\n", o.dump_dir, strerror(errno));
      return EXIT_USAGE;
    }
    ob.dump_dir = o.dump_dir;
    ob.dump_left = o.dump_fields;
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  struct mv_rx* rx = NULL;
  if (mv_rx_create(&o.cfg, o.video_sdp[0] ? &vst : NULL, o.audio_sdp[0] ? &ast : NULL, &rx) < 0) {
    if (ob.field_log) fclose(ob.field_log);
    return EXIT_MTL;
  }
  mv_rx_set_field_cb(rx, on_field, &ob);
  mv_rx_set_audio_cb(rx, on_audio, &ob);
  const int ret = mv_rx_run(rx, &g_stop);
  mv_rx_destroy(rx); /* summary もここで書かれる */

  if (ob.field_log) fclose(ob.field_log);
  if (o.dump_dir[0])
    printf("フィールドの保存: %d 枚（%" PRIu64 " バイト）→ %s\n", ob.dumped, ob.dump_bytes,
           o.dump_dir);
  if (o.audio_sdp[0])
    printf("音声のピーク（先頭 2ch、受信全体）: ch1 %.2f dBFS／ch2 %.2f dBFS\n",
           peak_dbfs(ob.peak[0]), peak_dbfs(ob.peak[1]));
  if (o.cfg.summary[0]) {
    FILE* f = fopen(o.cfg.summary, "a");
    if (f) {
      fprintf(f, "observer.dumped_fields=%d\n", ob.dumped);
      if (o.audio_sdp[0])
        fprintf(f, "audio.peak_dbfs_ch1=%.2f\naudio.peak_dbfs_ch2=%.2f\n", peak_dbfs(ob.peak[0]),
                peak_dbfs(ob.peak[1]));
      fclose(f);
    }
  }
  return ret < 0 ? EXIT_USAGE : 0;
}
