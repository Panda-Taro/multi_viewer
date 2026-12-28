/*
 * test_admit.c ― 素材の設定と有効化を受け付けるかの判定（mv_admit）の単体試験（MTL 不要）
 *
 *   make -C receiver test
 *
 * 重複（FR-SRC-16）、1080/59.94p の本数（FR-SRC-17）、拒否したときの扱い（受信中・Leave の系統は
 * それまでの状態と割り当てを保つ）を確かめる。失敗があれば終了コード 1。
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "../src/mv_admit.h"

static int g_fail, g_pass;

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

#define N MV_IPC_VIDEO_CHANNELS

static void leg(struct mv_stream* s, enum mv_leg l, int ip, int port, int src) {
  struct mv_stream_leg* L = &s->leg[l];
  L->present = true;
  L->multicast = true;
  L->has_src = true;
  L->udp_port = (uint16_t)port;
  memcpy(L->dst_ip, (uint8_t[4]){239, 1, (uint8_t)(1 + l), (uint8_t)ip}, 4);
  memcpy(L->src_ip, (uint8_t[4]){192, 0, 2, (uint8_t)src}, 4);
}

/* A系 239.1.1.a:ap、B系 239.1.2.b:bp（b=0 なら B系なし）。送信元は 192.0.2.src */
static struct mv_stream mk(bool p5994, int a, int ap, int b, int bp, int src) {
  struct mv_stream s;
  memset(&s, 0, sizeof(s));
  s.kind = MV_MEDIA_VIDEO;
  s.video.width = 1920;
  s.video.height = 1080;
  s.video.interlace = !p5994;
  s.video.rate_num = p5994 ? 60000 : 30000;
  s.video.rate_den = 1001;
  leg(&s, MV_LEG_A, a, ap, src);
  s.n_legs = 1;
  if (b) {
    leg(&s, MV_LEG_B, b, bp, src);
    s.n_legs = 2;
  }
  return s;
}
#define I(n) mk(false, n, 50020, n, 50020, 1) /* 59.94i の素材 n */
#define P(n) mk(true, n, 50020, n, 50020, 1)  /* 59.94p の素材 n */

static char g_why[256];

static enum mv_admit_kind chk(const struct mv_admit_ch* v, int ch, struct mv_stream st) {
  g_why[0] = '\0';
  return mv_admit_check(v, ch, &st, g_why, sizeof(g_why));
}

static void idle(struct mv_admit_ch v[N], const struct mv_stream* any) {
  for (int i = 0; i < N; i++) v[i] = (struct mv_admit_ch){MV_IPC_CH_UNCONFIGURED, any};
}

static void test_duplicate(void) {
  printf("[1] 重複（FR-SRC-16）\n");
  const struct mv_stream r1 = mk(false, 10, 50020, 20, 50021, 1);
  struct mv_admit_ch v[N];
  idle(v, &r1);
  CHECK(chk(v, 2, r1) == MV_ADMIT_NONE && !g_why[0], "受信中の系統が無ければ受理");
  v[0].state = MV_IPC_CH_ACTIVE;

  CHECK(chk(v, 2, r1) == MV_ADMIT_DUPLICATE, "A系・B系とも一致");
  CHECK(!strcmp(g_why, "すでにReceiver1で選択中のSenderです"), "理由の文言: %s", g_why);
  CHECK(chk(v, 2, mk(false, 10, 50020, 99, 50021, 1)) == MV_ADMIT_DUPLICATE, "A系どうしだけの一致");
  CHECK(chk(v, 2, mk(false, 99, 50020, 20, 50021, 1)) == MV_ADMIT_DUPLICATE, "B系どうしだけの一致");
  CHECK(chk(v, 2, mk(false, 10, 50020, 20, 50021, 7)) == MV_ADMIT_DUPLICATE, "送信元IPだけが違う");
  CHECK(chk(v, 2, mk(true, 10, 50020, 20, 50021, 1)) == MV_ADMIT_DUPLICATE, "フォーマットの違いは問わない");
  CHECK(chk(v, 2, mk(false, 10, 60020, 20, 60021, 1)) == MV_ADMIT_NONE, "アドレスが同じでポートが違う");
  CHECK(chk(v, 2, mk(false, 11, 50020, 21, 50021, 1)) == MV_ADMIT_NONE, "ポートが同じでアドレスが違う");
  CHECK(chk(v, 1, r1) == MV_ADMIT_NONE, "自分自身の今の設定は数えない");

  /* A系と B系の間だけで一致（新しい素材の A系＝Receiver1 の B系、その逆） */
  struct mv_stream x = mk(false, 1, 1, 1, 1, 1);
  x.leg[MV_LEG_A] = r1.leg[MV_LEG_B];
  x.leg[MV_LEG_B] = r1.leg[MV_LEG_A];
  CHECK(chk(v, 2, x) == MV_ADMIT_NONE, "A系とB系の間だけの一致は受理");

  /* B系がない素材 */
  CHECK(chk(v, 2, mk(false, 10, 50020, 0, 0, 1)) == MV_ADMIT_DUPLICATE, "新しい素材だけB系なし、A系一致");
  CHECK(chk(v, 2, mk(false, 11, 50020, 0, 0, 1)) == MV_ADMIT_NONE, "新しい素材だけB系なし、A系不一致");
  const struct mv_stream a_only = mk(false, 30, 50020, 0, 0, 1);
  v[0].st = &a_only;
  CHECK(chk(v, 2, mk(false, 30, 50020, 0, 0, 1)) == MV_ADMIT_DUPLICATE, "B系がない素材どうし、A系一致");
  CHECK(chk(v, 2, mk(false, 31, 50020, 0, 0, 1)) == MV_ADMIT_NONE, "B系がない素材どうし、A系不一致");
  CHECK(chk(v, 2, mk(false, 30, 50020, 40, 50021, 1)) == MV_ADMIT_DUPLICATE, "受信中だけB系なし、A系一致");
  CHECK(chk(v, 2, mk(false, 31, 50020, 40, 50021, 1)) == MV_ADMIT_NONE, "受信中だけB系なし、A系不一致");

  /* 受信中でない系統は数えない */
  v[0].st = &r1;
  static const enum mv_ipc_ch_state off[] = {MV_IPC_CH_UNCONFIGURED, MV_IPC_CH_DISABLED,
                                             MV_IPC_CH_REJECTED, MV_IPC_CH_FAILED};
  for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
    v[0].state = off[i];
    CHECK(chk(v, 2, r1) == MV_ADMIT_NONE, "受信中でない系統（状態 %d）は数えない", (int)off[i]);
  }
  /* 系統番号の表示 */
  v[0].state = MV_IPC_CH_UNCONFIGURED;
  v[3] = (struct mv_admit_ch){MV_IPC_CH_ACTIVE, &r1};
  CHECK(chk(v, 1, r1) == MV_ADMIT_DUPLICATE && strstr(g_why, "Receiver4"), "Receiver4 と示す: %s", g_why);
}

static void test_limit(void) {
  printf("[2] 1080/59.94p の本数（FR-SRC-17）\n");
  CHECK(MV_ADMIT_MAX_1080P5994 == 2, "上限は 2（要件定義書 v6.1。変えるときはこの試験も直す）");
  const struct mv_stream s[N] = {P(1), P(2), I(3), I(4)};
  struct mv_admit_ch v[N];
  idle(v, &s[0]);
  /* p、p、i、i の順に受信を始める */
  for (int i = 0; i < N; i++) {
    CHECK(chk(v, i + 1, s[i]) == MV_ADMIT_NONE, "59.94p×2＋59.94i×2 の系統%d: %s", i + 1, g_why);
    v[i] = (struct mv_admit_ch){MV_IPC_CH_ACTIVE, &s[i]};
  }
  CHECK(chk(v, 3, P(5)) == MV_ADMIT_1080P5994, "3 つ目の 59.94p は拒否");
  CHECK(strstr(g_why, "2系統まで") && strstr(g_why, "Receiver1、Receiver2") && !strstr(g_why, "Receiver3") &&
            !strstr(g_why, "Receiver4"),
        "理由に上限と、59.94pを受信中のReceiverを含める: %s", g_why);
  printf("    理由: %s\n", g_why);
  CHECK(chk(v, 1, P(5)) == MV_ADMIT_NONE, "59.94p を受信中の系統を別の 59.94p に差し替え");
  CHECK(chk(v, 2, I(5)) == MV_ADMIT_NONE, "59.94p から 59.94i への切り替え");
  CHECK(chk(v, 3, I(5)) == MV_ADMIT_NONE, "59.94i から 59.94i への切り替え");
  CHECK(chk(v, 3, P(1)) == MV_ADMIT_DUPLICATE, "重複と上限の両方に当たれば重複を示す");
  v[1].state = MV_IPC_CH_DISABLED;
  CHECK(chk(v, 3, P(5)) == MV_ADMIT_NONE, "無効の 59.94p は数えない");
  v[1].state = MV_IPC_CH_ACTIVE;

  /* 番号が離れていても、受信中の系統を正しく示す */
  const struct mv_stream p4 = P(4);
  v[1] = (struct mv_admit_ch){MV_IPC_CH_ACTIVE, &s[2]};
  v[2] = (struct mv_admit_ch){MV_IPC_CH_UNCONFIGURED, &s[0]};
  v[3] = (struct mv_admit_ch){MV_IPC_CH_ACTIVE, &p4};
  CHECK(chk(v, 3, P(5)) == MV_ADMIT_1080P5994 && strstr(g_why, "Receiver1、Receiver4"), "%s", g_why);
}

/* 操作の全体。req を作って mv_admit_decide を呼ぶ */
static enum mv_admit_kind g_kind;
static enum mv_admit_action act(const struct mv_admit_ch* v, int ch, enum mv_ipc_ch_state prev,
                                const struct mv_stream* st, bool enabled, const char* sdp_err,
                                const char* legs_err) {
  const struct mv_admit_req r = {.configured = true,
                                 .enabled = enabled,
                                 .accepted = !sdp_err,
                                 .sdp_reason = sdp_err,
                                 .legs_reason = legs_err,
                                 .st = st};
  return mv_admit_decide(v, ch, prev, &r, &g_kind, g_why, sizeof(g_why));
}

static void test_decide(void) {
  printf("[3] 拒否したときの扱い\n");
  const struct mv_stream p1 = P(1), p2 = P(2), i3 = I(3), p5 = P(5), i6 = I(6);
  struct mv_admit_ch v[N] = {{MV_IPC_CH_ACTIVE, &p1},
                             {MV_IPC_CH_ACTIVE, &p2},
                             {MV_IPC_CH_ACTIVE, &i3},
                             {MV_IPC_CH_DISABLED, &i3}};
  /* 拒否の 4 つの理由 × 操作する系統の状態。受信中と Leave は KEEP */
  static const struct {
    enum mv_ipc_ch_state prev;
    enum mv_admit_action want;
    const char* name;
  } t[] = {{MV_IPC_CH_ACTIVE, MV_ADMIT_KEEP, "受信中"},
           {MV_IPC_CH_DISABLED, MV_ADMIT_KEEP, "Leave"},
           {MV_IPC_CH_UNCONFIGURED, MV_ADMIT_SHOW_REJECTED, "未設定（起動時）"},
           {MV_IPC_CH_REJECTED, MV_ADMIT_SHOW_REJECTED, "拒否"},
           {MV_IPC_CH_FAILED, MV_ADMIT_SHOW_REJECTED, "失敗"}};
  for (size_t k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
    const int ch = t[k].prev == MV_IPC_CH_ACTIVE ? 3 : 4;
    v[3].state = ch == 4 ? t[k].prev : MV_IPC_CH_DISABLED;
    CHECK(act(v, ch, t[k].prev, &p1, true, NULL, NULL) == t[k].want && g_kind == MV_ADMIT_DUPLICATE &&
              strstr(g_why, "Receiver1"),
          "%s の系統に重複する素材: %s", t[k].name, g_why);
    CHECK(act(v, ch, t[k].prev, &p5, true, NULL, NULL) == t[k].want && g_kind == MV_ADMIT_1080P5994,
          "%s の系統に 3 つ目の 59.94p: %s", t[k].name, g_why);
    CHECK(act(v, ch, t[k].prev, &i6, true, "対応範囲外", NULL) == t[k].want && g_kind == MV_ADMIT_SDP &&
              !strcmp(g_why, "対応範囲外"),
          "%s の系統に対応範囲外の SDP: %s", t[k].name, g_why);
    CHECK(act(v, ch, t[k].prev, &i6, true, NULL, NULL) == MV_ADMIT_APPLY && g_kind == MV_ADMIT_NONE && !g_why[0],
          "%s の系統に問題のない素材", t[k].name);
    /* 受信するポートを決められない: 続けるものがあれば保ち、無ければ反映する側で「受信開始の失敗」 */
    const enum mv_admit_action want = t[k].want == MV_ADMIT_KEEP ? MV_ADMIT_KEEP : MV_ADMIT_APPLY;
    CHECK(act(v, ch, t[k].prev, &i6, true, NULL, "ポートなし") == want, "%s の系統でポートなし", t[k].name);
  }

  /* 有効に戻す操作（今の素材で判定する）。拒否したら無効のまま */
  v[3] = (struct mv_admit_ch){MV_IPC_CH_DISABLED, &p5};
  CHECK(act(v, 4, MV_IPC_CH_DISABLED, &p5, true, NULL, NULL) == MV_ADMIT_KEEP && g_kind == MV_ADMIT_1080P5994,
        "有効に戻すと 59.94p が 3 つ目: %s", g_why);
  v[3].st = &p2;
  CHECK(act(v, 4, MV_IPC_CH_DISABLED, &p2, true, NULL, NULL) == MV_ADMIT_KEEP && g_kind == MV_ADMIT_DUPLICATE &&
            strstr(g_why, "Receiver2"),
        "有効に戻すと重複: %s", g_why);
  v[1].state = MV_IPC_CH_DISABLED;
  CHECK(act(v, 4, MV_IPC_CH_DISABLED, &p2, true, NULL, NULL) == MV_ADMIT_APPLY, "相手が無効になれば有効に戻せる");
  v[1].state = MV_IPC_CH_ACTIVE;

  /* 無効のまま割り当てだけを変える操作は、有効に戻すときに判定する */
  CHECK(act(v, 4, MV_IPC_CH_DISABLED, &p1, false, NULL, NULL) == MV_ADMIT_APPLY, "無効のままの割り当て");
  /* 受信中の素材を同じ素材で設定し直す */
  CHECK(act(v, 1, MV_IPC_CH_ACTIVE, &p1, true, NULL, NULL) == MV_ADMIT_APPLY, "同じ素材の設定し直し");
  /* 未設定に戻す */
  const struct mv_admit_req none = {.configured = false};
  CHECK(mv_admit_decide(v, 1, MV_IPC_CH_ACTIVE, &none, &g_kind, g_why, sizeof(g_why)) == MV_ADMIT_APPLY,
        "未設定に戻す");
  /* 音声（ch=0）は系統をまたぐ制限を見ないが、SDP の拒否では受信を続ける */
  CHECK(act(v, 0, MV_IPC_CH_ACTIVE, &p1, true, NULL, NULL) == MV_ADMIT_APPLY, "音声は重複・本数の対象外");
  CHECK(act(v, 0, MV_IPC_CH_ACTIVE, &p1, true, "対応範囲外", NULL) == MV_ADMIT_KEEP, "音声も SDP の拒否では続ける");
}

/* 起動時: 系統1 から順に判定し、後の系統を拒否する */
static void test_startup(void) {
  printf("[4] 起動時の順番\n");
  const struct mv_stream s[N] = {P(1), P(2), P(3), P(1)};
  struct mv_admit_ch v[N];
  idle(v, &s[0]);
  enum mv_admit_action a[N];
  enum mv_admit_kind k[N];
  for (int i = 0; i < N; i++) {
    a[i] = act(v, i + 1, MV_IPC_CH_UNCONFIGURED, &s[i], true, NULL, NULL);
    k[i] = g_kind;
    v[i] = (struct mv_admit_ch){a[i] == MV_ADMIT_APPLY ? MV_IPC_CH_ACTIVE : MV_IPC_CH_REJECTED, &s[i]};
  }
  CHECK(a[0] == MV_ADMIT_APPLY && a[1] == MV_ADMIT_APPLY, "系統1・2 は受信する");
  CHECK(a[2] == MV_ADMIT_SHOW_REJECTED && k[2] == MV_ADMIT_1080P5994, "系統3 は本数で拒否");
  CHECK(a[3] == MV_ADMIT_SHOW_REJECTED && k[3] == MV_ADMIT_DUPLICATE, "系統4 は重複で拒否");
}

int main(void) {
  test_duplicate();
  test_limit();
  test_decide();
  test_startup();
  printf("結果: %d 件中 %d 件 OK、%d 件 NG\n", g_pass + g_fail, g_pass, g_fail);
  return g_fail ? 1 : 0;
}
