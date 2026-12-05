/*
 * mv_netvsc_guard.h ― Hyper-V 上で MTL（DPDK）を初期化する前の安全確認（付録F-4）
 *
 * MTL は DPDK を共有ライブラリとして使うため、初期化時に DPDK の全 PMD が読み込まれる。
 * そのうち vdev_netvsc は Hyper-V 上で指定がなくても動作し、IP アドレスを持たない NetVSC
 * インターフェースに TAP を被せる（DPDK v26.07 drivers/net/vdev_netvsc）。
 * MTL の初期化前に、すべての NetVSC インターフェースが IP アドレスを持つことを
 * vdev_netvsc と同じ方法（RTM_GETADDR の 1 回の受信）と getifaddrs() の両方で確かめる。
 * 読み取りのみで、ネットワーク設定には触れない。
 *
 * ステップ0 追補4 の試験台（setup/mtl-loopback/mtl-interlace-loopback.c の lb_netvsc_guard）と
 * 同じ判定を、受信部と送信プログラムで共用できるよう切り出したもの。
 * 本番の対象機（物理サーバー）には NetVSC が無いため、常に「実行可」になる。
 */
#ifndef MV_NETVSC_GUARD_H
#define MV_NETVSC_GUARD_H

#include <stdio.h>

/* 戻り値: 0=実行してよい / -1=実行しない（out に経過と理由を書く。out が NULL なら stdout） */
int mv_netvsc_guard(FILE* out);

#endif /* MV_NETVSC_GUARD_H */
