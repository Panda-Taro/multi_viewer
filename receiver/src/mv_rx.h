/*
 * mv_rx.h ― ST2110-20/-30 受信の中核（MultiViewer 受信部、ステップ1a）
 *
 * 映像 1 系統（st20p）＋音声 1 系統（st30p）を、MTL のパイプライン API で直接受信する（付録B）。
 *   - 映像は interlaced=true でフィールド単位に受信する（付録F-5: 1 フィールド 2,592,000 バイト、
 *     linesize 4,800、540 ライン）。フィールドの高さは st_frame_data_height() から得る。
 *     st_frame.height は interlace でも 1080 を返すため、フィールドの高さには使わない
 *   - ST2022-7: A系／B系の 2 ポート（FR-VID-02、FR-AUD-02）。マージは MTL が行う
 *   - バックエンドは MTL のポート名で切り替える（kernel:<if>＝kernel socket（VM の検証用）、
 *     native_af_xdp:<if>／dpdk_af_xdp:<if>＝AF_XDP（本番、CON-HW-04）、PCI アドレス＝DPDK）
 *
 * 1a では IPC を持たない。フィールド 1 枚ごと・音声フレーム 1 つごとに内部コールバックを呼ぶ
 * （1b でここに合成部への受け渡しをつなぐ）。コールバックに渡したバッファは、戻った直後に
 * MTL へ返すため、保持したい場合はコールバックの中で複製すること。
 */
#ifndef MV_RX_H
#define MV_RX_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mv_sdp.h"

#define MV_PORT_NAME_LEN 64
#define MV_PATH_LEN 256

/* 受信状態（FR-GUI-11） */
enum mv_sig {
  MV_SIG_DISABLED = 0, /* 無効（設定されていない） */
  MV_SIG_WAITING,      /* 起動直後でまだ判定できない（最大 no_signal_ms） */
  MV_SIG_RECEIVING,    /* 有効・受信中 */
  MV_SIG_NO_SIGNAL,    /* 有効・信号なし（no_signal_ms の間、パケットが 1 つも来ない） */
  MV_SIG_MISMATCH,     /* パケットは来ているが、すべて形式不一致で捨てられている */
};

/* フィールド 1 枚（progressive なら 1 フレーム） */
struct mv_field {
  uint64_t seq;               /* 受信部が数えた通し番号（0 から） */
  const void* data;           /* 画素。伝送形式のまま（1080i 10bit なら RFC4175 pgroup BE） */
  size_t data_size;           /* = linesize × field_lines（1080i 10bit なら 2,592,000） */
  size_t linesize;            /* 1 ラインのバイト長（1920 画素 10bit 4:2:2 なら 4,800） */
  uint32_t width;
  uint32_t field_lines;       /* st_frame_data_height()。interlace なら 540 */
  uint32_t height_full;       /* st_frame.height（interlace でも 1080。参考値） */
  bool interlaced;
  bool second_field;          /* 第2フィールドなら true（RTP ペイロードヘッダの F ビット） */
  uint32_t rtp_timestamp;
  uint64_t receive_tai_ns;    /* MTL が最初のパケットの受信時に測った時刻 */
  uint64_t arrival_mono_ns;   /* 受信部が受け取った時刻（CLOCK_MONOTONIC） */
  bool complete;              /* 欠けなく揃ったか（揃わないものも渡す） */
  uint32_t pkts_total;        /* 採用したパケット数（冗長の重複を除く） */
  uint32_t pkts_leg[MV_LEG_MAX]; /* 系統ごとの有効パケット数 */
  bool has_path_diff;
  int64_t path_diff_ns;       /* 経路差（B系 − A系。正なら B系が遅れて届いた） */
};
typedef void (*mv_field_cb)(const struct mv_field* f, void* user);

/* 音声フレーム 1 つ（ptime × パケット数ぶん） */
struct mv_audio_block {
  uint64_t seq;
  const int32_t* samples; /* インターリーブ、channels ch。値は 32bit に左詰め（S32） */
  uint32_t n_samples;     /* 1 ch あたりのサンプル数 */
  uint32_t channels;      /* 使用する先頭の ch 数（1 または 2。FR-AUD-04） */
  uint32_t sample_rate;
  uint32_t rtp_timestamp;
  bool complete;          /* 欠けたパケットは MTL が 0（無音）で埋めている */
  uint64_t arrival_mono_ns;
};
typedef void (*mv_audio_cb)(const struct mv_audio_block* b, void* user);

struct mv_rx_config {
  char port[MV_LEG_MAX][MV_PORT_NAME_LEN]; /* 系統ごとの MTL ポート名。"" は未指定 */
  bool has_sip[MV_LEG_MAX];                /* DPDK（PCI）ポートでは必須 */
  uint8_t sip[MV_LEG_MAX][4];
  uint8_t netmask[MV_LEG_MAX][4];
  uint8_t gateway[MV_LEG_MAX][4];
  int legs_mask;           /* bit0=A、bit1=B。0 なら自動（A、B系のポートがあれば B も） */
  double stats_interval_s; /* 統計を出す間隔（0 で出さない） */
  char stats_json[MV_PATH_LEN]; /* JSON Lines で追記するファイル（"" で出さない） */
  char summary[MV_PATH_LEN];    /* 終了時に key=value で書くファイル（"" で書かない） */
  int no_signal_ms;        /* 信号なしと判定するまでの時間（FR-GUI-11、目安 1000） */
  int audio_frame_ms;      /* st30p の 1 フレームの長さ（ST2022-7 の補完範囲にも効く） */
  bool audio_ptime_fallback; /* SDP の ptime と実ストリームが食い違うとき作り直すか（IF-AUD-04） */
  int path_diff;           /* 経路差の計測: -1=自動（2 系統のとき有効）／0=無効／1=有効 */
  int video_framebuffers;  /* st20p の framebuff_cnt */
  /* MTL に渡す lcore の一覧（"" で MTL に任せる。既定）。MTL v26.09 は DPDK 25.11 以降で
   * --remap-lcore-ids を付けるため、ここに書いた番号は DPDK の中で 0 から振り直される。
   * MTL のプロセス間の lcore 管理（共有メモリ）は振り直し後の番号で行われるので、
   * 複数の MTL プロセスを同時に動かすときは指定しないこと（lib/src/dev/mt_dev.c、mt_sch.c） */
  char lcores[128];
  double duration_s;       /* 指定秒数で終了（0 で無期限） */
  int mtl_log_level;       /* enum mtl_log_level の値 */
};

struct mv_rx;

/* ストリームで実際に受信する系統を決める（MTL 不要）。
 * 戻り値: 0=可（*mask_out に bit0=A／bit1=B）／-1=不可（why に理由）。note には補足 */
int mv_rx_plan_legs(const struct mv_rx_config* cfg, const struct mv_stream* st, int* mask_out,
                    char* why, size_t whylen, char* note, size_t notelen);

/* video／audio は NULL 可（その系統は無効）。cfg と stream は内部に複製する。
 * MTL を初期化し、セッションを作る。戻り値: 0=成功／-1=失敗（理由は stderr） */
int mv_rx_create(const struct mv_rx_config* cfg, const struct mv_stream* video,
                 const struct mv_stream* audio, struct mv_rx** out);
void mv_rx_set_field_cb(struct mv_rx* rx, mv_field_cb cb, void* user);
void mv_rx_set_audio_cb(struct mv_rx* rx, mv_audio_cb cb, void* user);
/* 受信を始め、*stop が立つか duration_s が過ぎるまで戻らない */
int mv_rx_run(struct mv_rx* rx, volatile sig_atomic_t* stop);
/* 終了処理（統計の最終出力、summary の書き出し、MTL の解放） */
void mv_rx_destroy(struct mv_rx* rx);

const char* mv_sig_name(enum mv_sig s); /* 日本語 */
const char* mv_sig_key(enum mv_sig s);  /* 英字（JSON・summary 用） */

#endif /* MV_RX_H */
