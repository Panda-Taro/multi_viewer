/*
 * mv-sdp-check ― SDP の解釈と受理判定だけを行う道具（MTL 不要。ステップ1a）
 *
 * 受信部（mv-receiver）と同じ解釈（receiver/src/mv_sdp.c）で、SDP から
 * A系／B系のグループ・source IP・ポート・フォーマットを取り出し、受理／拒否と理由を出す。
 * 開発機や MTL の無い環境でも、付録F の SDP や試験用 SDP の確認に使える。
 *
 * 使い方: mv-sdp-check [--strict] [--kv] [--video|--audio] FILE...
 *   種類を指定しなければ、ファイルに含まれる映像・音声の m= をそれぞれ判定する。
 * 終了コード: 0=すべて受理 / 2=拒否が 1 つ以上 / 1=引数の誤り・読めない
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/mv_sdp.h"

static int check_one(const char* path, const struct mv_sdp* sdp, enum mv_media_kind kind,
                     bool strict, bool kv) {
  struct mv_stream* st = calloc(1, sizeof(*st));
  struct mv_verdict* v = calloc(1, sizeof(*v));
  if (!st || !v) {
    free(st);
    free(v);
    return -1;
  }
  const int ret = mv_sdp_get_stream(sdp, kind, strict, st, v);
  printf("[%s] %s: %s\n", mv_kind_name(kind), path, ret == 0 ? "受理" : "拒否");
  if (st->n_legs > 0) mv_stream_print(stdout, st);
  mv_verdict_print(stdout, v, "  ");
  if (kv) {
    printf("file=%s\n", path);
    mv_stream_print_kv(stdout, kind == MV_MEDIA_VIDEO ? "video" : "audio", st, v);
  }
  free(st);
  free(v);
  return ret;
}

int main(int argc, char** argv) {
  bool strict = false, kv = false;
  enum mv_media_kind only = MV_MEDIA_UNKNOWN;
  int n_files = 0, n_rej = 0, n_fail = 0;
  for (int i = 1; i < argc; i++) {
    const char* a = argv[i];
    if (!strcmp(a, "--strict")) {
      strict = true;
    } else if (!strcmp(a, "--kv")) {
      kv = true;
    } else if (!strcmp(a, "--video")) {
      only = MV_MEDIA_VIDEO;
    } else if (!strcmp(a, "--audio")) {
      only = MV_MEDIA_AUDIO;
    } else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
      printf("使い方: mv-sdp-check [--strict] [--kv] [--video|--audio] FILE...\n");
      return 0;
    } else if (!strncmp(a, "--", 2)) {
      fprintf(stderr, "不明なオプション: %s\n", a);
      return 1;
    } else {
      n_files++;
      struct mv_sdp* sdp = calloc(1, sizeof(*sdp));
      char err[512];
      if (!sdp) return 1;
      if (mv_sdp_load_file(a, sdp, err, sizeof(err)) < 0) {
        printf("[読み込み] %s: %s\n", a, err);
        n_fail++;
        free(sdp);
        continue;
      }
      for (int k = 0; k < sdp->n_note; k++) printf("  字面: %s\n", sdp->note[k]);
      bool has_v = false, has_a = false;
      for (int k = 0; k < sdp->n_media; k++) {
        if (sdp->media[k].kind == MV_MEDIA_VIDEO) has_v = true;
        if (sdp->media[k].kind == MV_MEDIA_AUDIO) has_a = true;
      }
      if (only != MV_MEDIA_UNKNOWN) {
        has_v = only == MV_MEDIA_VIDEO;
        has_a = only == MV_MEDIA_AUDIO;
      }
      if (!has_v && !has_a) {
        printf("[判定] %s: 拒否（映像・音声の m= 行が無い）\n", a);
        n_rej++;
      }
      if (has_v && check_one(a, sdp, MV_MEDIA_VIDEO, strict, kv) < 0) n_rej++;
      if (has_a && check_one(a, sdp, MV_MEDIA_AUDIO, strict, kv) < 0) n_rej++;
      free(sdp);
    }
  }
  if (!n_files) {
    fprintf(stderr, "SDP ファイルを指定してください（--help）\n");
    return 1;
  }
  if (n_fail) return 1;
  return n_rej ? 2 : 0;
}
