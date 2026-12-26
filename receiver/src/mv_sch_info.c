/*
 * mv_sch_info.c ― MTL のスケジューラの観察と、CPU の一覧（ステップ1c）。mv_sch_info.h を参照
 */
#define _GNU_SOURCE
#include "mv_sch_info.h"

#include <ctype.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* path の 1 行目を buf に読む（末尾の改行は除く）。戻り値 0=成功 */
static int read_line(const char* path, char* buf, size_t n) {
  FILE* f = fopen(path, "r");
  if (!f) return -1;
  const bool ok = fgets(buf, (int)n, f) != NULL;
  fclose(f);
  if (!ok) return -1;
  buf[strcspn(buf, "\n")] = '\0';
  return 0;
}

/* /proc/self/task/TID/stat の processor（39 番目の項目）。名前の括弧の後ろから数える */
static int read_last_cpu(const char* tid) {
  char path[64], line[1024];
  snprintf(path, sizeof(path), "/proc/self/task/%s/stat", tid);
  if (read_line(path, line, sizeof(line)) < 0) return -1;
  const char* p = strrchr(line, ')');
  if (!p) return -1;
  p++;
  /* ") " の後ろが 3 番目の項目（state）。39 番目はそこから 37 個目 */
  int field = 2;
  char* save = NULL;
  for (char* tok = strtok_r((char*)p, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
    if (++field == 39) return atoi(tok);
  }
  return -1;
}

/* /proc/self/task/TID/status の Cpus_allowed_list */
static void read_allowed(const char* tid, char* buf, size_t n) {
  char path[64], line[512];
  snprintf(buf, n, "?");
  snprintf(path, sizeof(path), "/proc/self/task/%s/status", tid);
  FILE* f = fopen(path, "r");
  if (!f) return;
  while (fgets(line, sizeof(line), f)) {
    if (strncmp(line, "Cpus_allowed_list:", 18)) continue;
    char* v = line + 18;
    while (*v == ' ' || *v == '\t') v++;
    v[strcspn(v, "\n")] = '\0';
    snprintf(buf, n, "%s", v);
    break;
  }
  fclose(f);
}

int mv_sch_threads(struct mv_sch_thread* out, int max) {
  DIR* d = opendir("/proc/self/task");
  if (!d) return -1;
  int n = 0;
  struct dirent* e;
  while ((e = readdir(d)) != NULL && n < max) {
    if (!isdigit((unsigned char)e->d_name[0])) continue;
    char path[64], comm[64];
    snprintf(path, sizeof(path), "/proc/self/task/%s/comm", e->d_name);
    if (read_line(path, comm, sizeof(comm)) < 0) continue;
    if (strncmp(comm, "mtl_sch_", 8) || !isdigit((unsigned char)comm[8])) continue;
    struct mv_sch_thread t;
    memset(&t, 0, sizeof(t));
    t.sch = atoi(comm + 8);
    t.tid = atoi(e->d_name);
    t.last_cpu = read_last_cpu(e->d_name);
    read_allowed(e->d_name, t.allowed, sizeof(t.allowed));
    /* スケジューラ番号の順に並べる（数は少ないので挿入でよい） */
    int i = n;
    while (i > 0 && out[i - 1].sch > t.sch) {
      out[i] = out[i - 1];
      i--;
    }
    out[i] = t;
    n++;
  }
  closedir(d);
  return n;
}

int mv_cpulist_parse(const char* s, cpu_set_t* set) {
  CPU_ZERO(set);
  if (!s) return -1;
  int count = 0;
  const char* p = s;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == ',') p++;
    if (!*p) break;
    if (!isdigit((unsigned char)*p)) return -1;
    char* end = NULL;
    const long a = strtol(p, &end, 10);
    long b = a;
    p = end;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-') {
      p++;
      while (*p == ' ' || *p == '\t') p++;
      if (!isdigit((unsigned char)*p)) return -1;
      b = strtol(p, &end, 10);
      p = end;
    }
    if (a < 0 || b < a || b >= CPU_SETSIZE) return -1;
    for (long c = a; c <= b; c++) CPU_SET((int)c, set);
    count++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p && *p != ',') return -1;
  }
  return count > 0 ? 0 : -1;
}

void mv_cpulist_str(const cpu_set_t* set, char* buf, size_t n) {
  size_t off = 0;
  buf[0] = '\0';
  for (int c = 0; c < CPU_SETSIZE && off < n; c++) {
    if (!CPU_ISSET(c, set)) continue;
    int e = c;
    while (e + 1 < CPU_SETSIZE && CPU_ISSET(e + 1, set)) e++;
    int w;
    if (e > c)
      w = snprintf(buf + off, n - off, "%s%d-%d", off ? "," : "", c, e);
    else
      w = snprintf(buf + off, n - off, "%s%d", off ? "," : "", c);
    if (w < 0) break;
    off += (size_t)w;
    c = e;
  }
  if (!buf[0]) snprintf(buf, n, "なし");
}

void mv_affinity_str(char* buf, size_t n) {
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof(set), &set) != 0) {
    snprintf(buf, n, "?");
    return;
  }
  mv_cpulist_str(&set, buf, n);
}
