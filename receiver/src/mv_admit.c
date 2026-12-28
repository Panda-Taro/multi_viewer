/* mv_admit.c ― 素材の設定と有効化を受け付けるかの判定（説明は mv_admit.h） */
#include "mv_admit.h"

#include <stdio.h>
#include <string.h>

static bool same_dest(const struct mv_stream* a, const struct mv_stream* b, enum mv_leg l) {
  const struct mv_stream_leg *x = &a->leg[l], *y = &b->leg[l];
  return x->present && y->present && x->udp_port == y->udp_port &&
         !memcmp(x->dst_ip, y->dst_ip, sizeof(x->dst_ip));
}

enum mv_admit_kind mv_admit_check(const struct mv_admit_ch video[MV_IPC_VIDEO_CHANNELS], int ch,
                                  const struct mv_stream* st, char* why, size_t whylen) {
  for (int i = 0; i < MV_IPC_VIDEO_CHANNELS; i++) {
    if (i + 1 == ch || video[i].state != MV_IPC_CH_ACTIVE) continue;
    if (same_dest(video[i].st, st, MV_LEG_A) || same_dest(video[i].st, st, MV_LEG_B)) {
      snprintf(why, whylen, "すでにReceiver%dで選択中のSenderです", i + 1);
      return MV_ADMIT_DUPLICATE;
    }
  }
  if (mv_video_format_id(&st->video) == MV_VFMT_1080P5994) {
    char who[96] = "";
    size_t off = 0;
    int n = 0;
    for (int i = 0; i < MV_IPC_VIDEO_CHANNELS; i++) {
      if (i + 1 == ch || video[i].state != MV_IPC_CH_ACTIVE) continue;
      if (mv_video_format_id(&video[i].st->video) != MV_VFMT_1080P5994) continue;
      if (off < sizeof(who))
        off += (size_t)snprintf(who + off, sizeof(who) - off, "%sReceiver%d", n ? "、" : "", i + 1);
      n++;
    }
    if (n >= MV_ADMIT_MAX_1080P5994) {
      snprintf(why, whylen, "1080/59.94pを同時に受信できるのは%d系統までです（59.94pを受信中：%s）",
               MV_ADMIT_MAX_1080P5994, who);
      return MV_ADMIT_1080P5994;
    }
  }
  return MV_ADMIT_NONE;
}

enum mv_admit_action mv_admit_decide(const struct mv_admit_ch video[MV_IPC_VIDEO_CHANNELS], int ch,
                                     enum mv_ipc_ch_state prev, const struct mv_admit_req* req,
                                     enum mv_admit_kind* kind, char* why, size_t whylen) {
  *kind = MV_ADMIT_NONE;
  if (whylen) why[0] = '\0';
  if (!req->configured) return MV_ADMIT_APPLY;
  if (!req->accepted) {
    *kind = MV_ADMIT_SDP;
    snprintf(why, whylen, "%s",
             req->sdp_reason && req->sdp_reason[0] ? req->sdp_reason : "SDP を受理できない");
  } else if (req->enabled) {
    /* 無効のまま割り当てだけを変える操作は、受信しないのでここを通らない。有効に戻すときに判定する */
    if (req->legs_reason) {
      *kind = MV_ADMIT_LEGS;
      snprintf(why, whylen, "%s", req->legs_reason);
    } else if (ch >= 1) {
      *kind = mv_admit_check(video, ch, req->st, why, whylen);
    }
  }
  if (*kind == MV_ADMIT_NONE) return MV_ADMIT_APPLY;
  if (prev == MV_IPC_CH_ACTIVE || prev == MV_IPC_CH_DISABLED) return MV_ADMIT_KEEP;
  if (*kind == MV_ADMIT_LEGS) {
    /* ポートの指定などの設定の誤り。続けるものが無ければ、反映した側で「受信開始の失敗」になる */
    *kind = MV_ADMIT_NONE;
    if (whylen) why[0] = '\0';
    return MV_ADMIT_APPLY;
  }
  return MV_ADMIT_SHOW_REJECTED;
}

const char* mv_admit_kind_key(enum mv_admit_kind k) {
  switch (k) {
    case MV_ADMIT_NONE:
      return "none";
    case MV_ADMIT_SDP:
      return "sdp";
    case MV_ADMIT_LEGS:
      return "legs";
    case MV_ADMIT_DUPLICATE:
      return "duplicate";
    case MV_ADMIT_1080P5994:
      return "limit_1080p5994";
  }
  return "?";
}
