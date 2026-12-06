/*
 * mv_sch_info.h ― MTL のスケジューラの観察と、CPU の一覧（ステップ1c）
 *
 * MTL は受信・送信のセッションを「スケジューラ」に載せる。スケジューラは 1 本のスレッドで、
 * MTL が "mtl_sch_<番号>" という名前を付ける（lib/src/mt_sch.c の sch_tasklet_func）。
 * lcore で動かす場合（既定）は DPDK がそのスレッドを 1 つの CPU に固定する。
 * ここでは自プロセスの /proc/self/task から、そのスレッドの「動いてよい CPU」
 * （Cpus_allowed_list）と「最後に動いた CPU」を読む。MTL の公開 API には
 * スケジューラと CPU の対応を返すものが無いため（付録Bの「早期に決めるべき事項」7 の確認用）。
 */
#ifndef MV_SCH_INFO_H
#define MV_SCH_INFO_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* cpu_set_t。取り込む側は、どのヘッダより先に _GNU_SOURCE を定義すること */
#endif
#include <sched.h>
#include <stddef.h>

#define MV_SCH_THREADS_MAX 32
#define MV_CPULIST_LEN 128

struct mv_sch_thread {
  int sch;                      /* スレッド名 mtl_sch_N の N（MTL のスケジューラ番号） */
  int tid;                      /* スレッド ID（MTL のログの t_pid と同じ） */
  int last_cpu;                 /* 最後に動いた CPU（/proc/self/task/TID/stat の processor）。不明は -1 */
  char allowed[MV_CPULIST_LEN]; /* 動いてよい CPU（status の Cpus_allowed_list）。不明は "?" */
};

/* 自プロセスのスレッドのうち、名前が mtl_sch_ で始まるもの（MTL のスケジューラ）を探す。
 * スケジューラ番号の小さい順に out へ入れ、見つけた数を返す（/proc を読めなければ -1） */
int mv_sch_threads(struct mv_sch_thread* out, int max);

/* "1,3-5" 形式の CPU の一覧を解釈する（空白は無視）。戻り値 0=成功／-1=形式の誤り・範囲外 */
int mv_cpulist_parse(const char* s, cpu_set_t* set);

/* CPU の集合を "1,3-5" 形式で書く（空なら "なし"） */
void mv_cpulist_str(const cpu_set_t* set, char* buf, size_t n);

/* 自プロセス（呼んだスレッド）の CPU affinity を "0-5" 形式で書く（取れなければ "?"） */
void mv_affinity_str(char* buf, size_t n);

#endif /* MV_SCH_INFO_H */
