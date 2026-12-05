/*
 * mv_netvsc_guard.c ― Hyper-V 上で MTL（DPDK）を初期化する前の安全確認（付録F-4）
 *
 * 判定は ステップ0 追補4 の試験台（lb_netvsc_guard）と同じ。説明は mv_netvsc_guard.h を参照。
 */
#define _GNU_SOURCE
#include "mv_netvsc_guard.h"

#include <errno.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MV_NETVSC_CLASS_ID "{f8615163-df3e-46c5-913f-f2d2f965ed0e}"

/* vdev_netvsc_iface_is_netvsc と同じ判定（/sys/class/net/<if>/device/class_id） */
static bool iface_is_netvsc(const char* name) {
  char path[128];
  snprintf(path, sizeof(path), "/sys/class/net/%s/device/class_id", name);
  FILE* f = fopen(path, "r");
  if (!f) return false;
  char buf[64] = {0};
  const bool got = fgets(buf, sizeof(buf), f) != NULL;
  fclose(f);
  return got && strncmp(buf, MV_NETVSC_CLASS_ID, strlen(MV_NETVSC_CLASS_ID)) == 0;
}

/* vdev_netvsc_has_route と同じ方法で、インターフェースが IP アドレスを持つかを調べる。
 * 戻り値: 1=持つ / 0=見つからない / 負=エラー */
static int nl_has_addr(unsigned int ifindex, unsigned char family) {
  char buf[4096];
  int ret = 0;
  const int sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
  if (sock < 0) return -errno;
  struct sockaddr_nl sa;
  memset(&sa, 0, sizeof(sa));
  sa.nl_family = AF_NETLINK;
  sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
  if (bind(sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
    ret = -errno;
    goto out;
  }
  struct {
    struct nlmsghdr nlhdr;
    struct ifaddrmsg addrmsg;
  } msg;
  memset(&msg, 0, sizeof(msg));
  msg.nlhdr.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg));
  msg.nlhdr.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
  msg.nlhdr.nlmsg_type = RTM_GETADDR;
  msg.nlhdr.nlmsg_pid = (unsigned int)getpid();
  msg.addrmsg.ifa_family = family;
  msg.addrmsg.ifa_index = ifindex;
  if (send(sock, &msg, msg.nlhdr.nlmsg_len, 0) < 0) {
    ret = -errno;
    goto out;
  }
  memset(buf, 0, sizeof(buf));
  int len = (int)recv(sock, buf, sizeof(buf), 0); /* vdev_netvsc と同じく 1 回だけ受信 */
  if (len < 0) {
    ret = -errno;
    goto out;
  }
  for (struct nlmsghdr* nh = (struct nlmsghdr*)buf; NLMSG_OK(nh, (unsigned int)len);
       nh = NLMSG_NEXT(nh, len)) {
    if (nh->nlmsg_type != RTM_NEWADDR) continue;
    struct ifaddrmsg* ia = NLMSG_DATA(nh);
    if (ia->ifa_family != family || ia->ifa_index != ifindex) continue;
    struct rtattr* rta = IFA_RTA(ia);
    int attlen = (int)IFA_PAYLOAD(nh);
    for (; RTA_OK(rta, attlen); rta = RTA_NEXT(rta, attlen)) {
      if (rta->rta_type == IFA_ADDRESS) {
        ret = 1;
        goto out;
      }
    }
  }
out:
  close(sock);
  return ret;
}

static bool ifa_has_addr(const struct ifaddrs* list, const char* name) {
  for (const struct ifaddrs* a = list; a; a = a->ifa_next) {
    if (!a->ifa_addr || !a->ifa_name || strcmp(a->ifa_name, name) != 0) continue;
    if (a->ifa_addr->sa_family == AF_INET || a->ifa_addr->sa_family == AF_INET6) return true;
  }
  return false;
}

static const char* tri(int v) { return v == 1 ? "あり" : (v == 0 ? "なし" : "エラー"); }

int mv_netvsc_guard(FILE* out) {
  if (!out) out = stdout;
  fprintf(out, "--- 安全確認: NetVSC インターフェースの IP アドレス（読み取りのみ。付録F-4） ---\n");
  struct if_nameindex* ifs = if_nameindex();
  if (!ifs) {
    fprintf(out, " インターフェースの一覧を取得できません（%s）。安全を確かめられないため実行しません。\n",
            strerror(errno));
    return -1;
  }
  struct ifaddrs* ifa = NULL;
  if (getifaddrs(&ifa) < 0) {
    fprintf(out, " getifaddrs に失敗しました（%s）。安全を確かめられないため実行しません。\n",
            strerror(errno));
    if_freenameindex(ifs);
    return -1;
  }
  int n_netvsc = 0, n_bad = 0;
  for (unsigned int i = 0; ifs[i].if_name; i++) {
    const char* nm = ifs[i].if_name;
    if (!iface_is_netvsc(nm)) {
      fprintf(out, "  %-16s NetVSC ではない（vdev_netvsc の対象外）\n", nm);
      continue;
    }
    n_netvsc++;
    const int nl4 = nl_has_addr(ifs[i].if_index, AF_INET);
    const int nl6 = nl_has_addr(ifs[i].if_index, AF_INET6);
    const bool gi = ifa_has_addr(ifa, nm);
    const bool ok = (nl4 == 1 || nl6 == 1) && gi;
    fprintf(out,
            "  %-16s NetVSC。IP アドレス: RTM_GETADDR(IPv4) %s / RTM_GETADDR(IPv6) %s / "
            "getifaddrs %s → %s\n",
            nm, tri(nl4), tri(nl6), gi ? "あり" : "なし", ok ? "対象外（安全）" : "確認できない");
    if (!ok) n_bad++;
  }
  freeifaddrs(ifa);
  if_freenameindex(ifs);
  if (n_bad) {
    fprintf(out,
            " 結果: 中止。IP アドレスを確認できない NetVSC インターフェースが %d 個あります。\n"
            "       DPDK の vdev_netvsc がそのインターフェースに TAP を被せるおそれがあるため、\n"
            "       MTL を初期化せずに終了します（ネットワーク設定には何も触れていません）。\n",
            n_bad);
    fflush(out);
    return -1;
  }
  fprintf(out,
          " 結果: 実行可。NetVSC インターフェース %d 個はすべて IP アドレスを持つため、\n"
          "       DPDK の vdev_netvsc の対象になりません（NetVSC が 0 個なら Hyper-V 以外の環境）。\n",
          n_netvsc);
  fflush(out);
  return 0;
}
