/*
 * mv_ipc.h ― 受信部 → 合成部の受け渡し（共有メモリ）。ステップ1b
 *
 * 受信部（mv-receiver）が書き、合成部（ステップ2）が読む。合成部は自分の 59.94Hz の時計で
 * 「その時点で揃っている最新のフィールド」を取りにくる（プル型。FR-CMP-11、付録B、NFR-PER-03）。
 * このヘッダは受信部・検証用の受け側（mv-ipc-consumer）・合成部で共有する。libc だけに依存する。
 *
 * ■ オブジェクト（POSIX 共有メモリ。/dev/shm に置かれ、再起動で消える）
 *     /<prefix>-video1 … /<prefix>-video4   映像の系統 1〜4（番号は固定。FR-VID-06）
 *     /<prefix>-audio                       音声 1 系統（先頭 1ch/2ch。FR-AUD-04）
 *   prefix の既定は "multiviewer"。受信部は起動時に 5 つすべてを作る（未設定・無効の系統も）。
 *   合成部は系統の状態（未設定／無効／受信中…）もここから読める。
 *
 * ■ 映像オブジェクトの配置（すべて 4096 バイト境界）
 *     [0]                      struct mv_ipc_video_header（4096）
 *     [slots_offset]           struct mv_ipc_video_slot × slot_count（各 256）
 *     [data_offset + i*stride] スロット i の画素（slot_capacity バイト）
 *   スロット数は MV_IPC_VIDEO_SLOTS（4）。容量は受理しうる最大の 1 枚
 *   （1920×1080 プログレッシブ 4:2:2 10bit＝5,184,000 バイト）で固定し、SDP が変わっても
 *   作り直さない。1080i ではフィールド 1 枚（2,592,000 バイト）を使う。
 *
 * ■ 排他（ロックを持たない。書き手は受信部の系統ごとの 1 スレッドだけ）
 *   書き手: スロット (seq % slot_count) を選び、lock を (seq<<1)|1（書き込み中）にしてから
 *           画素とメタデータを書き、lock を seq<<1（確定）にし、最後に latest_seq = seq とする。
 *   読み手: latest_seq を読み、スロットの lock が seq<<1 であることを確かめてから読み、
 *           読み終えたら lock をもう一度読む。変わっていれば途中で上書きされたので捨てる（seqlock）。
 *   読み手は共有メモリに一切書かない（O_RDONLY／PROT_READ で開ける）。このため、合成部が
 *   止まっても落ちても、受信部はまったく影響を受けない（待たされない、壊されない）。
 *
 * ■ 時刻
 *   arrival_mono_ns は受信部が MTL からフィールドを受け取った時刻（CLOCK_MONOTONIC）。
 *   同じホストの別プロセスでも同じ時計なので、合成部は自分の CLOCK_MONOTONIC と直接比べて
 *   「最後の到着からの経過」を求められる（FR-CMP-12 の保持上限、目安 200ms）。
 *   PTP（ST2059）の時刻ではない。PTP が未ロックでも成り立つ（FR-PTP-07）。
 *
 * ■ 受信部の再起動
 *   受信部は既存のオブジェクトを（版と大きさが同じなら）そのまま使い、ヘッダを初期化し直して
 *   epoch を新しい値にする。読み手は epoch の変化で「通し番号が振り直された」ことを知る。
 *   heartbeat_mono_ns が MV_IPC_PRODUCER_TIMEOUT_MS より古ければ、受信部が止まっている。
 */
#ifndef MV_IPC_H
#define MV_IPC_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define MV_IPC_VERSION 1
#define MV_IPC_PREFIX_DEFAULT "multiviewer"
#define MV_IPC_PREFIX_MAX 48
#define MV_IPC_PAGE 4096u

#define MV_IPC_VIDEO_CHANNELS 4
#define MV_IPC_VIDEO_SLOTS 4
/* 受理しうる最大の 1 枚: 1920×1080 プログレッシブ 4:2:2 10bit（1080p29.97 等） */
#define MV_IPC_VIDEO_MAX_BYTES (1920u * 1080u * 5u / 2u)

#define MV_IPC_AUDIO_SLOTS 64
#define MV_IPC_AUDIO_MAX_CH 2         /* FR-AUD-04 */
#define MV_IPC_AUDIO_MAX_FRAMES 960   /* 1 スロットの最大サンプル数（48kHz で 20ms、96kHz で 10ms） */

/* 合成部が直前のフィールドを表示し続けてよい上限（FR-CMP-12、目安 200ms）。合成部の方針であり
 * 受信部はこの値を使わない。検証用の受け側と合成部で同じ既定値を使うためにここに置く */
#define MV_IPC_HOLD_MS_DEFAULT 200
/* heartbeat がこれより古ければ受信部が止まっているとみなす（受信部は 100ms ごとに更新する） */
#define MV_IPC_PRODUCER_TIMEOUT_MS 1000

/* 系統の設定上の状態（FR-CMP-11 のタイル表示の元になる） */
enum mv_ipc_ch_state {
  MV_IPC_CH_UNCONFIGURED = 0, /* 未設定（SDP が与えられていない） */
  MV_IPC_CH_DISABLED = 1,     /* 無効（SDP はあるが無効にされている） */
  MV_IPC_CH_REJECTED = 2,     /* SDP を拒否した（対応範囲外・読めない。理由は reason） */
  MV_IPC_CH_FAILED = 3,       /* 受信セッションを作れなかった（理由は reason） */
  MV_IPC_CH_ACTIVE = 4,       /* 有効（受信セッションあり。受信できているかは sig とフィールドの到着で見る） */
};

/* 受信部の受信状態の判定（FR-GUI-11、目安 1 秒）。ダッシュボード用の判定で、ヒステリシスを持つ。
 * タイルを黒にするかどうかの判断（FR-CMP-12、目安 200ms）には使わないこと（AC-CMP-08） */
enum mv_ipc_sig {
  MV_IPC_SIG_NONE = 0,      /* 判定なし（有効でない） */
  MV_IPC_SIG_WAITING = 1,   /* 判定待ち（有効にした直後） */
  MV_IPC_SIG_RECEIVING = 2, /* 受信中 */
  MV_IPC_SIG_NO_SIGNAL = 3, /* 信号なし（一定時間パケットが来ない） */
  MV_IPC_SIG_MISMATCH = 4,  /* パケットは来るがすべて形式不一致 */
};

enum mv_ipc_pixfmt {
  MV_IPC_PIX_NONE = 0,
  MV_IPC_PIX_RFC4175_BE = 1, /* ST2110-20 の伝送形式そのまま（YCbCr 4:2:2 の pgroup、ビッグエンディアン） */
};

/* 画素の形式（1 枚ごとに付ける。FR-CMP-09 で 1080i とそれ以外を分けるため） */
struct mv_ipc_format {
  uint32_t width;       /* 1920 */
  uint32_t height;      /* 全体の高さ（1080i でも 1080） */
  uint32_t lines;       /* この 1 枚のライン数（1080i のフィールドなら 540。st_frame_data_height） */
  uint32_t linesize;    /* 1 ラインのバイト長（1920 画素 10bit 4:2:2 なら 4,800） */
  uint32_t data_size;   /* = linesize × lines（1080i のフィールドなら 2,592,000） */
  uint8_t interlaced;   /* 1 ならフィールド単位（1 枚＝1 フィールド） */
  uint8_t depth;        /* 8／10／12 */
  uint8_t pixfmt;       /* enum mv_ipc_pixfmt */
  uint8_t sampling;     /* 1 = YCbCr-4:2:2 */
  uint32_t rate_num;    /* 1 枚の頻度（interlace ならフィールドレート）。59.94 なら 60000/1001 */
  uint32_t rate_den;
  uint32_t reserved[4];
};

/* 映像のスロット 1 つのメタデータ（256 バイト） */
struct mv_ipc_video_slot {
  _Atomic uint64_t lock;     /* 0=空／(seq<<1)|1=書き込み中／seq<<1=確定 */
  uint64_t seq;              /* この系統の通し番号（epoch ごとに 1 から） */
  uint64_t arrival_mono_ns;  /* 受信部が受け取った時刻（CLOCK_MONOTONIC。FR-CMP-12 の起点） */
  uint64_t arrival_real_ns;  /* 同じ時刻の CLOCK_REALTIME（ログ用） */
  uint64_t receive_tai_ns;   /* MTL が最初のパケットの受信時に測った時刻（参考） */
  uint32_t rtp_timestamp;    /* RTP タイムスタンプ（90kHz） */
  uint8_t second_field;      /* 1 なら第2フィールド（FR-CMP-08） */
  uint8_t complete;          /* 1 なら欠けなく揃った（欠けたものも渡す。扱いは合成部が決める） */
  uint8_t channel;           /* 系統番号 1〜4（FR-VID-06。ヘッダの channel と同じ） */
  uint8_t reserved0;
  uint32_t pkts_total;       /* 採用したパケット数 */
  uint32_t pkts_leg[2];      /* A系／B系それぞれの有効パケット数 */
  uint32_t reserved1;
  struct mv_ipc_format fmt;  /* 48 */
  uint64_t data_offset;      /* オブジェクト先頭からの画素の位置 */
  uint8_t pad[136];          /* 256 バイトにそろえる */
};

/* 映像オブジェクトのヘッダ（4096 バイト） */
struct mv_ipc_video_header {
  char magic[8];               /* "MVVIDEO" */
  uint32_t version;            /* MV_IPC_VERSION */
  uint32_t header_size;        /* 4096 */
  uint64_t total_size;         /* オブジェクトの大きさ */
  uint32_t slot_count;         /* MV_IPC_VIDEO_SLOTS */
  uint32_t slot_capacity;      /* 1 スロットの画素の容量 */
  uint64_t slots_offset;       /* struct mv_ipc_video_slot の配列の位置 */
  uint64_t data_offset;        /* スロット 0 の画素の位置 */
  uint64_t data_stride;        /* スロット間の画素の間隔 */
  uint32_t channel;            /* 系統番号 1〜4（FR-VID-06） */
  uint32_t reserved0;

  _Atomic uint64_t epoch;          /* 0=初期化中。受信部が起動するたびに変わる */
  _Atomic int32_t producer_pid;
  uint32_t reserved1;
  _Atomic uint64_t heartbeat_mono_ns; /* 受信部が 100ms ごとに更新する（CLOCK_MONOTONIC） */
  _Atomic uint32_t ch_state;       /* enum mv_ipc_ch_state */
  _Atomic uint32_t sig;            /* enum mv_ipc_sig（FR-GUI-11 の判定。タイルの判断には使わない） */
  _Atomic uint64_t latest_seq;     /* 最新の確定したフィールドの通し番号（0=まだ無い） */

  /* 以下は meta_lock（seqlock）で守る。状態が変わるときだけ書かれる */
  _Atomic uint64_t meta_lock;
  struct mv_ipc_format fmt;        /* SDP から決めた形式（ch_state が ACTIVE のとき有効） */
  char sdp_name[128];              /* SDP のファイル名（表示・ログ用） */
  char reason[256];                /* REJECTED／FAILED の理由（UTF-8） */
};

/* 音声のスロット 1 つ（ブロック＝st30p の 1 フレーム。長ければ分ける） */
struct mv_ipc_audio_slot {
  _Atomic uint64_t lock;
  uint64_t seq;
  uint64_t arrival_mono_ns;
  uint64_t arrival_real_ns;
  uint32_t rtp_timestamp;    /* 先頭サンプルの RTP タイムスタンプ */
  uint32_t frames;           /* サンプル数（1ch あたり） */
  uint32_t channels;         /* 1 または 2 */
  uint32_t sample_rate;      /* 48000 等 */
  uint8_t complete;          /* 0 なら欠けたパケットを含む（MTL が無音で埋めている） */
  uint8_t pad[7];
  int32_t samples[MV_IPC_AUDIO_MAX_FRAMES * MV_IPC_AUDIO_MAX_CH]; /* S32、インターリーブ、左詰め */
};

struct mv_ipc_audio_format {
  uint32_t sample_rate;
  uint32_t channels_out;     /* 1 または 2（先頭から。FR-AUD-04） */
  uint32_t channels_in;      /* ストリームの全 ch 数 */
  uint32_t bits;             /* 16／24 */
  uint32_t ptime_us;         /* 受信に使っている ptime */
  uint32_t reserved[3];
};

/* 音声オブジェクトのヘッダ（4096 バイト） */
struct mv_ipc_audio_header {
  char magic[8];               /* "MVAUDIO" */
  uint32_t version;
  uint32_t header_size;
  uint64_t total_size;
  uint32_t slot_count;         /* MV_IPC_AUDIO_SLOTS */
  uint32_t slot_size;          /* sizeof(struct mv_ipc_audio_slot) */
  uint64_t slots_offset;
  uint32_t max_frames;         /* MV_IPC_AUDIO_MAX_FRAMES */
  uint32_t max_channels;       /* MV_IPC_AUDIO_MAX_CH */

  _Atomic uint64_t epoch;
  _Atomic int32_t producer_pid;
  uint32_t reserved1;
  _Atomic uint64_t heartbeat_mono_ns;
  _Atomic uint32_t ch_state;
  _Atomic uint32_t sig;
  _Atomic uint64_t latest_seq;

  _Atomic uint64_t meta_lock;
  struct mv_ipc_audio_format fmt;
  char sdp_name[128];
  char reason[256];
};

/* 配置は受信部と合成部の取り決めなので、大きさが変わったらコンパイルで気づけるようにする */
_Static_assert(sizeof(struct mv_ipc_format) == 48, "mv_ipc_format は 48 バイト");
_Static_assert(sizeof(struct mv_ipc_video_slot) == 256, "mv_ipc_video_slot は 256 バイト");
_Static_assert(sizeof(struct mv_ipc_video_header) <= MV_IPC_PAGE, "映像ヘッダは 4096 バイト以内");
_Static_assert(sizeof(struct mv_ipc_audio_header) <= MV_IPC_PAGE, "音声ヘッダは 4096 バイト以内");
/* 共有メモリ上の原子変数はロックを使わない実装でなければプロセス間で成り立たない */
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "64bit の原子操作がロックフリーであること");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "32bit の原子操作がロックフリーであること");

/* ------------------------------------------------------------------------- */
/* 対応付け（受信部・読み手の共通）                                            */
/* ------------------------------------------------------------------------- */
struct mv_ipc_map {
  int fd;
  void* base;
  size_t size;
  bool writable;
  ino_t ino;
  char name[MV_IPC_PREFIX_MAX + 16];
};

/* オブジェクト名を作る（"/<prefix>-video<ch>"、"/<prefix>-audio"）。ch=0 で音声 */
int mv_ipc_name(char* out, size_t n, const char* prefix, int ch);
/* prefix に使えるか（英数字と - _ のみ、1〜MV_IPC_PREFIX_MAX 文字） */
bool mv_ipc_prefix_ok(const char* prefix);

size_t mv_ipc_video_total_size(void);
size_t mv_ipc_audio_total_size(void);

/* --- 書き手（受信部） --- */
/* オブジェクトを作る（既存で版と大きさが同じなら使い回す）。ヘッダを初期化し epoch を設定する。
 * mode は作るときの権限（例: 0640。読み手を同じグループにする想定）。戻り値 0／-1（err に理由） */
int mv_ipc_video_create(struct mv_ipc_map* m, const char* prefix, int ch, uint64_t epoch,
                        mode_t mode, char* err, size_t errlen);
int mv_ipc_audio_create(struct mv_ipc_map* m, const char* prefix, uint64_t epoch, mode_t mode,
                        char* err, size_t errlen);
void mv_ipc_close(struct mv_ipc_map* m, bool unlink_object);

static inline struct mv_ipc_video_header* mv_ipc_vh(const struct mv_ipc_map* m) {
  return (struct mv_ipc_video_header*)m->base;
}
static inline struct mv_ipc_audio_header* mv_ipc_ah(const struct mv_ipc_map* m) {
  return (struct mv_ipc_audio_header*)m->base;
}
static inline struct mv_ipc_video_slot* mv_ipc_vslot(const struct mv_ipc_video_header* h,
                                                     uint32_t i) {
  return (struct mv_ipc_video_slot*)((uint8_t*)h + h->slots_offset) + i;
}
static inline struct mv_ipc_audio_slot* mv_ipc_aslot(const struct mv_ipc_audio_header* h,
                                                     uint32_t i) {
  return (struct mv_ipc_audio_slot*)((uint8_t*)h + h->slots_offset) + i;
}

/* 映像 1 枚の書き込み: begin で書き込み先を得て（lock を書き込み中に）、画素を書き、commit で確定 */
void* mv_ipc_video_begin(struct mv_ipc_map* m, uint64_t seq);
void mv_ipc_video_commit(struct mv_ipc_map* m, const struct mv_ipc_video_slot* meta);
/* 音声 1 ブロック（frames ≤ MV_IPC_AUDIO_MAX_FRAMES） */
void mv_ipc_audio_publish(struct mv_ipc_map* m, const struct mv_ipc_audio_slot* blk);

/* 状態・形式・理由の更新（meta_lock で守る）。reason／sdp_name は NULL で空 */
void mv_ipc_video_set_state(struct mv_ipc_map* m, enum mv_ipc_ch_state st,
                            const struct mv_ipc_format* fmt, const char* sdp_name,
                            const char* reason);
void mv_ipc_audio_set_state(struct mv_ipc_map* m, enum mv_ipc_ch_state st,
                            const struct mv_ipc_audio_format* fmt, const char* sdp_name,
                            const char* reason);
/* 受信状態（FR-GUI-11）と heartbeat（どちらも 1 つの原子的な書き込み） */
void mv_ipc_set_sig(struct mv_ipc_map* m, enum mv_ipc_sig sig);
void mv_ipc_heartbeat(struct mv_ipc_map* m, uint64_t mono_ns);
/* 終了時: ch_state はそのまま、heartbeat を 0 にして読み手に停止を知らせる */
void mv_ipc_mark_stopped(struct mv_ipc_map* m);

/* --- 読み手（合成部・検証用の受け側） --- */
/* 読み取り専用で開く。版・大きさ・magic を確かめる。戻り値 0／-1（err に理由） */
int mv_ipc_open_reader(struct mv_ipc_map* m, const char* prefix, int ch, char* err,
                       size_t errlen);
/* オブジェクトが作り直されていないか（名前で開き直して inode を比べる）。1=作り直された */
int mv_ipc_reader_replaced(const struct mv_ipc_map* m);

/* 映像の 1 枚のメタデータを読む。seq のスロットが確定していれば *out に写して 0、
 * 上書き中・別の seq なら -1。画素は data に返す（読み終えたら mv_ipc_video_still_valid で確かめる） */
int mv_ipc_video_read(const struct mv_ipc_video_header* h, uint64_t seq,
                      struct mv_ipc_video_slot* out, const uint8_t** data);
/* 読み終えた後、その間に上書きされていなければ true */
bool mv_ipc_video_still_valid(const struct mv_ipc_video_header* h, uint64_t seq);
int mv_ipc_audio_read(const struct mv_ipc_audio_header* h, uint64_t seq,
                      struct mv_ipc_audio_slot* out);

/* meta_lock で守られた状態を読む（書き換え中なら数回やり直す）。戻り値 0／-1 */
int mv_ipc_video_read_state(const struct mv_ipc_video_header* h, struct mv_ipc_format* fmt,
                            char* sdp_name, size_t sdp_len, char* reason, size_t reason_len);

const char* mv_ipc_ch_state_key(uint32_t st); /* 英字 */
const char* mv_ipc_ch_state_ja(uint32_t st);  /* 日本語 */
const char* mv_ipc_sig_key(uint32_t s);
const char* mv_ipc_sig_ja(uint32_t s);

#endif /* MV_IPC_H */
