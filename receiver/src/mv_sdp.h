/*
 * mv_sdp.h ― SDP の解釈と、受信可否の検証（MultiViewer 受信部、ステップ1a）
 *
 * MTL に依存しない（単体テストと mv-sdp-check で、MTL の無い環境でも検証できるようにするため）。
 *
 * 方針（要件定義書 v5.1）:
 *   - 実機 Sender の表記のゆれに耐える（FR-VID-07）
 *       ① a=recvonly 等の方向属性は記録するだけで無視する
 *       ② a=ptime は最も近い有効なパケット化間隔に正規化し、標準値と違うことを理由に拒否しない
 *          （IF-AUD-05。0.12 と 0.125 はいずれも 125µs）
 *       ③ a=group:DUP で A系（PRIMARY）／B系（SECONDARY）を識別する
 *   - a=ts-refclk（GM 識別子・PTP ドメイン）は記録するだけで、受信可否の判断に用いない（FR-VID-08）
 *   - 対応範囲外のフォーマットは拒否し、理由を示す（FR-VID-03、IF-VID-01〜04・06・07、IF-AUD-01〜05。
 *     FR-CHK-16 のプリセット SDP 検証でも同じ関数を使う）
 *   - A系と B系で a=source-filter の source IP が異なる（付録F-1）。系統ごとに別々に保持する
 *   - 特定のアドレス・ポート・ラベル・PM・ptime を前提にしない（付録F の位置づけ）
 */
#ifndef MV_SDP_H
#define MV_SDP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define MV_SDP_MAX_MEDIA 8
#define MV_SDP_MAX_GROUPS 4
#define MV_SDP_MAX_MSG 24
#define MV_SDP_MSG_LEN 320
#define MV_SDP_MAX_BYTES (64 * 1024)

enum mv_media_kind { MV_MEDIA_UNKNOWN = 0, MV_MEDIA_VIDEO, MV_MEDIA_AUDIO, MV_MEDIA_OTHER };

/* 系統。A系＝PRIMARY（Amber）、B系＝SECONDARY（Blue） */
enum mv_leg { MV_LEG_A = 0, MV_LEG_B = 1, MV_LEG_MAX = 2 };

/* パッキングモード（fmtp の PM） */
enum mv_pm { MV_PM_NONE = 0, MV_PM_GPM, MV_PM_BPM, MV_PM_OTHER };

enum mv_audio_enc { MV_AENC_UNKNOWN = 0, MV_AENC_L16, MV_AENC_L24, MV_AENC_OTHER };

/* 出力のレート（interlace のときはフィールドレート）。MTL の enum st_fps と同じ並び。
 * mv_sdp は MTL に依存しないため、対応付けは受信部（mv_rx.c）の switch で行う */
enum mv_rate {
  MV_RATE_59_94 = 0,
  MV_RATE_50,
  MV_RATE_29_97,
  MV_RATE_25,
  MV_RATE_119_88,
  MV_RATE_120,
  MV_RATE_100,
  MV_RATE_60,
  MV_RATE_30,
  MV_RATE_24,
  MV_RATE_23_98,
  MV_RATE_INVALID,
};

/* ---- SDP の字面（m= 1 つ分） ---- */
struct mv_sdp_media {
  enum mv_media_kind kind;
  char media_name[16]; /* m= の先頭（video / audio 等） */
  uint16_t port;       /* m= のポート番号 */
  char proto[24];      /* RTP/AVP 等 */
  int pt;              /* m= の最初のフォーマット（ペイロードタイプ）。無ければ -1 */
  char mid[32];
  int line_no;

  bool has_conn;
  bool conn_ipv6;
  bool conn_bad;
  uint8_t conn_ip[4];
  bool conn_multicast;

  bool has_src; /* a=source-filter: incl の最初の source */
  uint8_t src_ip[4];
  bool has_sf_dest;
  bool sf_dest_any; /* source-filter の宛先が "*" */
  uint8_t sf_dest[4];
  bool sf_excl; /* excl は扱わない（記録のみ） */

  bool has_rtpmap;
  char enc_name[16];
  uint32_t clock;
  uint32_t channels;

  bool has_fmtp;
  uint32_t width, height;
  bool interlace, segmented;
  bool has_rate;
  uint32_t rate_num, rate_den; /* exactframerate（フレームレート） */
  char rate_raw[24];
  char sampling[24];
  uint32_t depth;
  char pm_raw[16];
  enum mv_pm pm;
  char tp[16], colorimetry[24], tcs[16], ssn[24], range[16], par[16];
  bool has_troff;
  int troff;
  char channel_order[64];

  bool has_ptime;
  bool ptime_bad;
  double ptime_ms;
  char ptime_raw[16];

  char ts_refclk[160]; /* 記録のみ（FR-VID-08） */
  int n_ts_refclk;
  char mediaclk[64];
  char direction[12]; /* recvonly 等。記録のみ（FR-VID-07①） */
};

struct mv_sdp_group {
  char mid[2][32]; /* a=group:DUP に並んだ順 */
  int n_mid;       /* 行に並んでいた mid の数 */
};

struct mv_sdp {
  char session_name[128]; /* s= */
  char origin[160];       /* o= */
  int n_groups;
  struct mv_sdp_group group[MV_SDP_MAX_GROUPS];
  int n_media;
  struct mv_sdp_media media[MV_SDP_MAX_MEDIA];
  int n_note;
  char note[MV_SDP_MAX_MSG][MV_SDP_MSG_LEN]; /* 字面の解釈で気づいたこと */
};

/* ---- 受信に使う形へ整理した 1 本のストリーム（エッセンス 1 つ＋A／B 系） ---- */
struct mv_stream_leg {
  bool present;
  int media_idx;
  char mid[32];
  uint8_t dst_ip[4]; /* c= の宛先（マルチキャストグループまたはユニキャスト宛先） */
  bool multicast;
  uint16_t udp_port;
  bool has_src;
  uint8_t src_ip[4]; /* a=source-filter の source（SSM の Join に使う） */
  int pt;
};

struct mv_video_format {
  uint32_t width;
  uint32_t height; /* 全体の高さ（1080）。interlace でも全体の高さ */
  bool interlace;
  uint32_t rate_num, rate_den; /* exactframerate（フレームレート。1080i59.94 なら 30000/1001） */
  enum mv_rate out_rate;       /* 出力のレート（interlace はフィールドレート。IF-VID-07） */
  double out_rate_hz;          /* 同上の数値（59.94 等） */
  uint32_t field_height;       /* 1 フィールド（または 1 フレーム）のライン数。interlace は height/2 */
  uint32_t depth;
  char sampling[24];
  enum mv_pm pm;
  char tp[16], colorimetry[24], tcs[16];
};

/* 受け付ける映像フォーマット（IF-VID-01、IF-VID-02）。これ以外の SDP は拒否する */
enum mv_vfmt {
  MV_VFMT_OTHER = 0,
  MV_VFMT_1080I5994, /* 1920x1080、interlace、exactframerate=30000/1001 */
  MV_VFMT_1080P5994, /* 1920x1080、interlace なし、exactframerate=60000/1001 */
};

struct mv_audio_format {
  enum mv_audio_enc enc;
  uint32_t bits;     /* 16 / 24 */
  uint32_t clock;    /* 48000 / 96000 */
  uint32_t channels; /* ストリームのチャンネル数（実機は 8） */
  bool ptime_given;
  double ptime_sdp_ms;
  char ptime_raw[16];
  uint32_t ptime_us;        /* 正規化後: 125 / 250 / 333 / 1000 / 4000 */
  uint32_t samples_per_pkt; /* clock × ptime */
  uint32_t pkt_bytes;       /* 1 パケットのペイロード長 */
  uint32_t use_channels;    /* 使用する先頭のチャンネル数（1 または 2。FR-AUD-04） */
  char channel_order[64];
};

struct mv_stream {
  enum mv_media_kind kind;
  int n_legs; /* 1（冗長なし）または 2（A系＋B系） */
  struct mv_stream_leg leg[MV_LEG_MAX];
  char leg_rule[160]; /* A／B をどう決めたか */
  struct mv_video_format video;
  struct mv_audio_format audio;
  char session_name[128];
  char ts_refclk[160]; /* 記録のみ */
  char direction[12];  /* 記録のみ */
};

/* 検証の結果。err が 1 つでもあれば受信しない（拒否） */
struct mv_verdict {
  bool ok;
  int n_err;
  char err[MV_SDP_MAX_MSG][MV_SDP_MSG_LEN];
  int n_warn;
  char warn[MV_SDP_MAX_MSG][MV_SDP_MSG_LEN];
  int n_note;
  char note[MV_SDP_MAX_MSG][MV_SDP_MSG_LEN];
};

/* SDP の字面を解釈する。0=成功 / -1=失敗（メモリ不足等。字面の誤りは失敗にせず note に残す） */
int mv_sdp_parse(const char* text, struct mv_sdp* sdp);
/* ファイルから読む。失敗時は err に理由 */
int mv_sdp_load_file(const char* path, struct mv_sdp* sdp, char* err, size_t errlen);

/*
 * SDP から kind（映像／音声）のストリームを 1 本取り出し、対応範囲を検証する。
 *   strict=true: プリセット SDP の登録検証（FR-CHK-16①）。マルチキャストで source-filter が
 *                無いものも拒否する
 * 戻り値: 0=受信可 / -1=拒否（理由は v->err）
 */
int mv_sdp_get_stream(const struct mv_sdp* sdp, enum mv_media_kind kind, bool strict,
                      struct mv_stream* st, struct mv_verdict* v);

/* ptime（ms）を最も近い有効なパケット化間隔（µs）に正規化する（IF-AUD-05）。
 * 有効な間隔から 25% を超えて離れていれば 0 */
uint32_t mv_ptime_normalize_us(double ptime_ms);

/* 映像フォーマットが、受け付ける 2 つのどちらに当たるか */
enum mv_vfmt mv_video_format_id(const struct mv_video_format* f);

/* 表示用 */
const char* mv_pm_name(enum mv_pm pm);
const char* mv_kind_name(enum mv_media_kind k); /* 映像 / 音声 */
const char* mv_leg_name(enum mv_leg l);         /* A / B */
void mv_ip_str(const uint8_t ip[4], char* buf, size_t len);
bool mv_ip_is_loopback(const uint8_t ip[4]);
void mv_stream_print(FILE* out, const struct mv_stream* st);
void mv_verdict_print(FILE* out, const struct mv_verdict* v, const char* indent);
/* 機械可読（key=value）。prefix は "video" 等 */
void mv_stream_print_kv(FILE* out, const char* prefix, const struct mv_stream* st,
                        const struct mv_verdict* v);

#endif /* MV_SDP_H */
