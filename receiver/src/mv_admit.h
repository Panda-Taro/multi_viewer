/*
 * mv_admit.h ― 素材の設定と有効化を受け付けるかの判定（MultiViewer 受信部）
 *
 * 系統をまたぐ 2 つの制限（要件定義書 v6.1）を判定する。
 *   - 重複（FR-SRC-16）: 受信中のほかの映像系統と、A系どうし、または B系どうしで、宛先アドレスと
 *     ポート番号が一致する素材は受信しない。送信元 IP の違いは問わない。A系と B系の間は比べない。
 *     比べるのは SDP に書かれたアドレスであり、受信に使うポートの構成（A系だけを受ける等）によらない
 *   - 1080/59.94p の本数（FR-SRC-17、IF-VID-05）: 同時に受信するのは MV_ADMIT_MAX_1080P5994 系統まで
 *
 * あわせて、拒否したときに系統をどうするか（それまでの状態を続けるか、「SDP 拒否」にするか）も決める。
 *
 * MTL に依存せず、状態を持たない。受信部（mv_rx.c）は、素材の設定と「有効に戻す」の両方で、受信を
 * 止める前に mv_admit_decide を呼ぶ（最後の守り）。制御側（ステップ4）も画面に理由を出すために同じ
 * 関数を使う予定。
 */
#ifndef MV_ADMIT_H
#define MV_ADMIT_H

#include <stdbool.h>
#include <stddef.h>

#include "mv_ipc.h"
#include "mv_sdp.h"

/* 1080/59.94p を同時に受信できる系統数（FR-SRC-17）。実機の測定で CPU が足りなければ 1 に下げる
 * （IF-VID-05、付録B「早期に決めるべき事項」8）。上限を定めるのはこの 1 か所だけ */
#define MV_ADMIT_MAX_1080P5994 2

/* 拒否の種類。NONE は拒否していない */
enum mv_admit_kind {
  MV_ADMIT_NONE = 0,
  MV_ADMIT_SDP,       /* SDP を読めない、対応範囲外（IF-VID-02 等） */
  MV_ADMIT_LEGS,      /* 受信する系統（A／B）を決められない */
  MV_ADMIT_DUPLICATE, /* 受信中のほかの系統と同じ素材（FR-SRC-16） */
  MV_ADMIT_1080P5994, /* 1080/59.94p の本数の上限（FR-SRC-17） */
};

/* 判定の結果、系統をどうするか */
enum mv_admit_action {
  MV_ADMIT_APPLY = 0,     /* 受け付けた。操作を反映する */
  MV_ADMIT_KEEP,          /* 拒否。それまでの状態と割り当てを何も変えずに続ける（受信中、Leave） */
  MV_ADMIT_SHOW_REJECTED, /* 拒否。続けるものが無いので「SDP 拒否」とし、理由を出す */
};

/* 映像 1 系統の現在の状態。「受信中」は受信セッションを持つこと（state が MV_IPC_CH_ACTIVE）を指し、
 * 信号が届いているかは問わない */
struct mv_admit_ch {
  enum mv_ipc_ch_state state;
  const struct mv_stream* st; /* 受信中のときに見る */
};

/* 設定しようとしている素材 */
struct mv_admit_req {
  bool configured;             /* 素材がある（false なら「未設定」にする操作） */
  bool enabled;                /* 有効にする（false なら無効のまま割り当てだけを変える操作） */
  bool accepted;               /* SDP を受理できた */
  const char* sdp_reason;      /* accepted=false の理由 */
  const char* legs_reason;     /* 受信する系統を決められない理由（決められたら NULL） */
  const struct mv_stream* st;  /* accepted のとき */
};

/*
 * 系統をまたぐ 2 つの制限だけを判定する。
 *   video: 映像 系統1〜4 の現在の状態（添字＝系統番号 − 1）
 *   ch:    判定する系統（1〜4）。自分自身の今の設定は数えない
 * 戻り値: MV_ADMIT_NONE（可）／MV_ADMIT_DUPLICATE／MV_ADMIT_1080P5994。拒否なら why に理由の文言
 */
enum mv_admit_kind mv_admit_check(const struct mv_admit_ch video[MV_IPC_VIDEO_CHANNELS], int ch,
                                  const struct mv_stream* st, char* why, size_t whylen);

/*
 * 操作（素材の設定、または有効に戻す）を受け付けるかと、拒否したときの扱いを決める。
 *   ch:   1〜4＝映像、0＝音声（音声は 1 系統なので、系統をまたぐ制限は見ない）
 *   prev: 操作する系統の今の状態
 * 受信中と無効（Leave）の系統は、どの理由で拒否しても、それまでの状態と割り当てを保つ（KEEP）。
 * それ以外の系統で legs_reason があるときは APPLY を返す（反映した側で「受信開始の失敗」になる）
 */
enum mv_admit_action mv_admit_decide(const struct mv_admit_ch video[MV_IPC_VIDEO_CHANNELS], int ch,
                                     enum mv_ipc_ch_state prev, const struct mv_admit_req* req,
                                     enum mv_admit_kind* kind, char* why, size_t whylen);

const char* mv_admit_kind_key(enum mv_admit_kind k); /* 英字（状態 JSON 用） */

#endif /* MV_ADMIT_H */
