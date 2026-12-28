/*
 * mv_rx.h ― ST2110-20/-30 受信の中核（MultiViewer 受信部、ステップ1a・1b・1c）
 *
 * 映像 4 系統（st20p、系統 1〜4 は固定。FR-VID-06）＋音声 1 系統（st30p）を、1 つの MTL
 * インスタンスで直接受信する（付録B）。
 *   - 映像は interlaced=true でフィールド単位に受信する（付録F-5: 1 フィールド 2,592,000 バイト、
 *     linesize 4,800、540 ライン）。フィールドの高さは st_frame_data_height() から得る。
 *     st_frame.height は interlace でも 1080 を返すため、フィールドの高さには使わない
 *   - ST2022-7: A系／B系の 2 ポート（FR-VID-02、FR-AUD-02）。マージは MTL が行う
 *   - バックエンドは MTL のポート名で切り替える（kernel:<if>＝kernel socket（VM の検証用）、
 *     native_af_xdp:<if>／dpdk_af_xdp:<if>＝AF_XDP（本番、CON-HW-04）、PCI アドレス＝DPDK）
 *
 * 系統ごとに独立している（FR-PTP-07 と同じ方針）。ある系統の SDP の拒否、セッション作成の失敗、
 * 信号断は、他の系統の受信を止めない。系統ごとに有効／無効を切り替えられる（NMOS の
 * activate／deactivate をつなぐ先。ステップ4）。
 *
 * 合成部への受け渡し（ステップ1b）: 受信したフィールドは共有メモリ（mv_ipc.h）へ 1 回だけ
 * 複写して公開する。合成部は自分の時計でそこから最新を取りにくる（プル型）。
 * 統計と状態は JSON ファイル（status_json）に現在値として公開する（ステップ4・5 が読む）。
 *
 * MTL のスケジューラ（ステップ1c）: セッションを載せるスケジューラ（lcore に固定された 1 本の
 * スレッド）を、帯域枠（data_quota_mbs_per_sch）で分けられる。既定は MTL のまま（全系統が 1 つ）。
 * どの系統がどのスケジューラに載り、そのスレッドがどの CPU で動くかをログと summary に出す。
 * MTL の初期化設定であり、合成部への受け渡し（付録B-2）には影響しない。
 *
 * 内部コールバック（mv_field_cb／mv_audio_cb）は観察用（フィールドのログ・保存）。
 * コールバックに渡したバッファは戻った直後に MTL へ返すため、保持したい場合は複製すること。
 */
#ifndef MV_RX_H
#define MV_RX_H

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mv_ipc.h"
#include "mv_sdp.h"

#define MV_PORT_NAME_LEN 64
#define MV_PATH_LEN 256
#define MV_VIDEO_CH_MAX MV_IPC_VIDEO_CHANNELS /* 映像の系統 1〜4 */
#define MV_AUDIO_CH 0                         /* 音声を指す番号（API の ch 引数） */
#define MV_REASON_LEN 512

/* 受信状態（FR-GUI-11）。有効な系統についてだけ意味を持つ */
enum mv_sig {
  MV_SIG_DISABLED = 0, /* 判定なし（有効でない） */
  MV_SIG_WAITING,      /* 起動直後でまだ判定できない（最大 no_signal_ms） */
  MV_SIG_RECEIVING,    /* 有効・受信中 */
  MV_SIG_NO_SIGNAL,    /* 有効・信号なし（no_signal_ms の間、パケットが 1 つも来ない） */
  MV_SIG_MISMATCH,     /* パケットは来ているが、すべて形式不一致で捨てられている */
};

/* フィールド 1 枚（progressive なら 1 フレーム） */
struct mv_field {
  int channel;                /* 系統番号 1〜4（FR-VID-06） */
  uint64_t seq;               /* この系統で受信部が数えた通し番号（1 から。共有メモリの seq と同じ） */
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
  /* MTL のスケジューラ（ステップ1c。付録Bの「早期に決めるべき事項」7）。
   * スケジューラ 1 つあたりの帯域枠（Mbps）。MTL の mtl_init_params.data_quota_mbs_per_sch に
   * そのまま渡す。0 で MTL の既定（1080p59.94 10bit の帯域 × 12 ＝ 31,068 Mbps。映像 4 系統と
   * 音声がすべて 1 つのスケジューラに載る）。
   * 0 以外を指定すると、セッションの枠は「映像の帯域 × ポート数」（1080i59.94 10bit なら
   * 1,294 Mbps、1080p59.94 10bit なら 2,589 Mbps × ポート数）、音声は「帯域枠 / 1000」になり、MTL は系統を作る順（系統1〜4、音声）に、
   * 枠の合計が帯域枠を超えない既存のスケジューラへ、無ければ新しいスケジューラへ載せる
   * （lib/src/mt_sch.c の mt_sch_get_by_socket、st_rx_video_session.c の st20_rx_create_with_mask）。
   * スケジューラ 1 つは lcore 1 つ（CPU 1 つ）をビジーポーリングで占有する */
  uint32_t data_quota_mbs_per_sch;
  /* MTL に渡す lcore の一覧（"" で MTL に任せる。既定）。MTL は EAL に「-l 0,<一覧>」と
   * --remap-lcore-ids を渡す（v26.09 の lib/src/dev/mt_dev.c）。DPDK の lcore 番号は CPU の
   * 小さい順に 0 から振り直され、0（CPU 0）が main lcore、スケジューラは 1 以降＝一覧の CPU を
   * 小さい順に使う。
   * MTL のプロセス間の lcore 管理（System V 共有メモリ。lib/src/mt_sch.c の mt_sch_get_lcore）は、
   * この振り直した lcore 番号で使用中かを記録する。同じ計算機で lcore を使う MTL のプロセスが
   * 2 つあると、番号が同じでも CPU が違う（逆に番号が違っても CPU が同じ）ことが起こり、
   * 取り合いを正しく避けられない。lcore を使う MTL のプロセスが受信部だけのとき（本番。VM の
   * 検証では送信側をスレッドで動かす）に指定すること */
  char lcores[128];
  double duration_s;       /* 指定秒数で終了（0 で無期限） */
  int mtl_log_level;       /* enum mtl_log_level の値 */

  /* 合成部への受け渡し（ステップ1b、mv_ipc.h） */
  bool ipc;                              /* 共有メモリへ公開する（既定 true） */
  char ipc_prefix[MV_IPC_PREFIX_MAX + 1]; /* 共有メモリの名前の接頭辞（既定 "multiviewer"） */
  unsigned ipc_mode;                     /* 作るときの権限（既定 0640。合成部を同じグループに） */
  bool ipc_unlink;                       /* 終了時に共有メモリの名前を外す（検証用。既定 false） */
  /* 状態と統計の公開（ステップ1b。ステップ4・5 が読む） */
  char status_json[MV_PATH_LEN];         /* 現在値の JSON（"" で書かない） */
  int status_interval_ms;                /* 定期の書き換え間隔（状態が変わったときは即時） */
};

/* mv_rx_set_source・mv_rx_set_enabled の結果。拒否と、セッションの作成の失敗を区別する */
enum mv_rx_ret {
  MV_RX_FAILED = -1,  /* 受け付けたが、受信セッションの作成に失敗した（状態「受信開始の失敗」） */
  MV_RX_OK = 0,       /* 受信セッションがある */
  MV_RX_INACTIVE = 1, /* 反映した。未設定または無効なので受信しない */
  MV_RX_REJECTED = 2, /* 拒否した（SDP、重複、59.94p の本数等。mv_admit.h） */
};

/* 系統の入力（SDP と有効／無効）。main が SDP を読んで作る */
struct mv_rx_source {
  bool configured;              /* SDP が与えられた（false なら「未設定」） */
  bool enabled;                 /* 有効（false なら「無効」） */
  bool accepted;                /* SDP を受理した（false なら reason に理由） */
  struct mv_stream st;          /* accepted のとき */
  char sdp_path[MV_PATH_LEN];   /* 表示・ログ用 */
  char reason[MV_REASON_LEN];
};

struct mv_rx;

/* ストリームで実際に受信する系統を決める（MTL 不要）。
 * 戻り値: 0=可（*mask_out に bit0=A／bit1=B）／-1=不可（why に理由）。note には補足 */
int mv_rx_plan_legs(const struct mv_rx_config* cfg, const struct mv_stream* st, int* mask_out,
                    char* why, size_t whylen, char* note, size_t notelen);

/* MTL を初期化し、共有メモリ（映像 4＋音声 1）を作る。セッションはまだ作らない。
 * 戻り値: 0=成功／-1=失敗（MTL の初期化・共有メモリの作成。理由は stderr） */
int mv_rx_create(const struct mv_rx_config* cfg, struct mv_rx** out);
/* 系統の入力を設定する（ch=1〜4 映像、ch=0 音声）。有効かつ受理済みならセッションを作る。
 * 先に受け付けるかを判定し（mv_admit.h: SDP の受理、重複、59.94p の本数）、通ったときだけ今の受信を
 * 止めて切り替える。拒否したときは、
 *   - 受信中・無効（Leave）の系統: それまでの受信（または Leave）と割り当てを何も変えずに続ける
 *   - それ以外（起動時、未設定、拒否、失敗）: 状態を「SDP 拒否」とし、理由を残す
 * どちらの場合も、拒否の理由と時刻を状態 JSON の last_rejection に残す。
 * 受け付けた後のセッションの作成の失敗は「受信開始の失敗」とし、前の素材には戻さない。
 * 拒否も失敗もその系統だけのもので、他の系統には影響しない。
 * mv_rx_run の前、または mv_rx_run を動かしているスレッド（予定の処理）から呼ぶこと。
 * why（NULL 可）には、拒否・失敗のときに理由を入れる（それ以外は空） */
enum mv_rx_ret mv_rx_set_source(struct mv_rx* rx, int ch, const struct mv_rx_source* src, char* why,
                                size_t whylen);
/* 有効／無効の切り替え（NMOS の activate／deactivate の接続点。呼べる場所は mv_rx_set_source と同じ）。
 * 有効に戻すときも同じ判定をする。無効の系統を有効に戻すのを拒否したときは、無効のままにする */
enum mv_rx_ret mv_rx_set_enabled(struct mv_rx* rx, int ch, bool on, char* why, size_t whylen);
/* 検証用の予定: 受信開始から at_s 秒で系統を有効／無効にする／素材を src に切り替える（合わせて最大 16 件） */
int mv_rx_schedule(struct mv_rx* rx, double at_s, int ch, bool enable);
int mv_rx_schedule_source(struct mv_rx* rx, double at_s, int ch, const struct mv_rx_source* src);
void mv_rx_set_field_cb(struct mv_rx* rx, mv_field_cb cb, void* user);
void mv_rx_set_audio_cb(struct mv_rx* rx, mv_audio_cb cb, void* user);
/* 受信を始め、*stop が立つか duration_s が過ぎるまで戻らない */
int mv_rx_run(struct mv_rx* rx, volatile sig_atomic_t* stop);
/* 終了処理（統計の最終出力、summary の書き出し、MTL の解放、共有メモリを閉じる） */
void mv_rx_destroy(struct mv_rx* rx);
/* 全体の結果: 0=設定した系統はすべて受信を開始できた／2=拒否した SDP がある／3=失敗した系統がある */
int mv_rx_result(const struct mv_rx* rx);

const char* mv_sig_name(enum mv_sig s); /* 日本語 */
const char* mv_sig_key(enum mv_sig s);  /* 英字（JSON・summary 用） */

#endif /* MV_RX_H */
