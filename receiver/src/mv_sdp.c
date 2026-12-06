/*
 * mv_sdp.c ― SDP の解釈と、受信可否の検証（MultiViewer 受信部、ステップ1a）
 *
 * 方針は mv_sdp.h の冒頭を参照。ここでは libc だけを使う（libm も使わない）。
 */
#define _GNU_SOURCE
#include "mv_sdp.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ------------------------------------------------------------------------- */
/* 文字列の小道具                                                              */
/* ------------------------------------------------------------------------- */
static void cpy(char* dst, size_t n, const char* src) {
  if (!n) return;
  if (!src) src = "";
  size_t l = strlen(src);
  if (l >= n) l = n - 1;
  memcpy(dst, src, l);
  dst[l] = '\0';
}

static char* trim(char* s) {
  while (*s && isspace((unsigned char)*s)) s++;
  char* e = s + strlen(s);
  while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
  return s;
}

static void msg_add(char (*arr)[MV_SDP_MSG_LEN], int* n, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));
static void msg_add(char (*arr)[MV_SDP_MSG_LEN], int* n, const char* fmt, ...) {
  if (*n >= MV_SDP_MAX_MSG) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(arr[*n], MV_SDP_MSG_LEN, fmt, ap);
  va_end(ap);
  (*n)++;
}

#define V_ERR(v, ...) msg_add((v)->err, &(v)->n_err, __VA_ARGS__)
#define V_WARN(v, ...) msg_add((v)->warn, &(v)->n_warn, __VA_ARGS__)
#define V_NOTE(v, ...) msg_add((v)->note, &(v)->n_note, __VA_ARGS__)
#define S_NOTE(s, ...) msg_add((s)->note, &(s)->n_note, __VA_ARGS__)

/* 10 進の符号なし整数。全体が数字でなければ false */
static bool parse_u32(const char* s, uint32_t* out) {
  if (!s || !*s) return false;
  char* end = NULL;
  errno = 0;
  unsigned long v = strtoul(s, &end, 10);
  if (errno || !end || *end != '\0' || v > 0xFFFFFFFFul) return false;
  *out = (uint32_t)v;
  return true;
}

/* 小数（ロケールに依存しない。SDP の小数点は常に '.'） */
static bool parse_decimal(const char* s, double* out) {
  if (!s || !*s) return false;
  double ip = 0, fp = 0, scale = 1;
  const char* p = s;
  bool digits = false;
  while (isdigit((unsigned char)*p)) {
    ip = ip * 10 + (*p - '0');
    p++;
    digits = true;
  }
  if (*p == '.') {
    p++;
    while (isdigit((unsigned char)*p)) {
      fp = fp * 10 + (*p - '0');
      scale *= 10;
      p++;
      digits = true;
    }
  }
  if (!digits || *p != '\0') return false;
  *out = ip + fp / scale;
  return true;
}

static uint32_t gcd_u32(uint32_t a, uint32_t b) {
  while (b) {
    uint32_t t = a % b;
    a = b;
    b = t;
  }
  return a ? a : 1;
}

static bool near(double a, double b, double tol) { return (a > b ? a - b : b - a) <= tol; }

/* exactframerate: "30000/1001"、"25"、まれに小数（"29.97" 等）も受け付ける */
static bool parse_rate(const char* s, uint32_t* num, uint32_t* den) {
  if (!s || !*s) return false;
  const char* slash = strchr(s, '/');
  if (slash) {
    char a[24], b[24];
    size_t la = (size_t)(slash - s);
    if (la == 0 || la >= sizeof(a)) return false;
    memcpy(a, s, la);
    a[la] = '\0';
    cpy(b, sizeof(b), slash + 1);
    uint32_t n, d;
    if (!parse_u32(a, &n) || !parse_u32(b, &d) || n == 0 || d == 0) return false;
    *num = n;
    *den = d;
    return true;
  }
  uint32_t n;
  if (parse_u32(s, &n)) {
    if (n == 0) return false;
    *num = n;
    *den = 1;
    return true;
  }
  double x;
  if (!parse_decimal(s, &x) || x <= 0) return false;
  static const struct {
    double v;
    uint32_t n, d;
  } ntsc[] = {{23.976, 24000, 1001}, {29.97, 30000, 1001}, {59.94, 60000, 1001},
              {119.88, 120000, 1001}};
  for (size_t i = 0; i < sizeof(ntsc) / sizeof(ntsc[0]); i++) {
    if (near(x, ntsc[i].v, 0.006)) {
      *num = ntsc[i].n;
      *den = ntsc[i].d;
      return true;
    }
  }
  uint32_t n2 = (uint32_t)(x * 1000.0 + 0.5);
  uint32_t g = gcd_u32(n2, 1000);
  *num = n2 / g;
  *den = 1000 / g;
  return true;
}

static bool parse_ip4(const char* s, uint8_t out[4]) {
  struct in_addr a;
  if (!s || inet_pton(AF_INET, s, &a) != 1) return false;
  memcpy(out, &a.s_addr, 4); /* ネットワークバイト順＝ a.b.c.d の順 */
  return true;
}

static bool ip_is_multicast(const uint8_t ip[4]) { return ip[0] >= 224 && ip[0] <= 239; }

bool mv_ip_is_loopback(const uint8_t ip[4]) { return ip[0] == 127; }

void mv_ip_str(const uint8_t ip[4], char* buf, size_t len) {
  snprintf(buf, len, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

const char* mv_pm_name(enum mv_pm pm) {
  switch (pm) {
    case MV_PM_GPM:
      return "2110GPM";
    case MV_PM_BPM:
      return "2110BPM";
    case MV_PM_OTHER:
      return "（対応外の値）";
    default:
      return "（指定なし）";
  }
}

const char* mv_kind_name(enum mv_media_kind k) {
  switch (k) {
    case MV_MEDIA_VIDEO:
      return "映像";
    case MV_MEDIA_AUDIO:
      return "音声";
    default:
      return "その他";
  }
}

const char* mv_leg_name(enum mv_leg l) { return l == MV_LEG_A ? "A" : "B"; }

/* ------------------------------------------------------------------------- */
/* 字面の解釈                                                                  */
/* ------------------------------------------------------------------------- */
struct sess_defaults {
  bool has_conn, conn_ipv6, conn_bad, conn_multicast;
  uint8_t conn_ip[4];
  bool has_src, has_sf_dest, sf_dest_any, sf_excl;
  uint8_t src_ip[4], sf_dest[4];
  char ts_refclk[160];
  int n_ts_refclk;
  char mediaclk[64];
  char direction[12];
};

/* c=IN IP4 225.33.18.101/64 */
static void parse_conn(struct mv_sdp* sdp, int line_no, char* val, bool* has, bool* ipv6,
                       bool* bad, uint8_t ip[4], bool* mc) {
  char* save = NULL;
  char* nettype = strtok_r(val, " \t", &save);
  char* addrtype = strtok_r(NULL, " \t", &save);
  char* addr = strtok_r(NULL, " \t", &save);
  *has = true;
  *ipv6 = false;
  *bad = false;
  if (!nettype || !addrtype || !addr) {
    *bad = true;
    S_NOTE(sdp, "行 %d: c= の形式が不正", line_no);
    return;
  }
  if (!strcasecmp(addrtype, "IP6")) {
    *ipv6 = true;
    return;
  }
  char* slash = strchr(addr, '/');
  if (slash) {
    *slash = '\0';
    if (strchr(slash + 1, '/'))
      S_NOTE(sdp, "行 %d: c= のアドレス数の指定（/ttl/数）は無視し、先頭の 1 つだけを使う",
             line_no);
  }
  if (strcasecmp(nettype, "IN") || strcasecmp(addrtype, "IP4") || !parse_ip4(addr, ip)) {
    *bad = true;
    S_NOTE(sdp, "行 %d: c= のアドレス %s を解釈できない", line_no, addr);
    return;
  }
  *mc = ip_is_multicast(ip);
}

/* a=source-filter: incl IN IP4 <dest> <src1> [src2 ...] */
static void parse_source_filter(struct mv_sdp* sdp, int line_no, char* val, bool* has_src,
                                uint8_t src[4], bool* has_dest, bool* dest_any,
                                uint8_t dest[4], bool* excl) {
  char* save = NULL;
  char* mode = strtok_r(val, " \t", &save);
  char* nettype = strtok_r(NULL, " \t", &save);
  char* addrtype = strtok_r(NULL, " \t", &save);
  char* d = strtok_r(NULL, " \t", &save);
  char* s1 = strtok_r(NULL, " \t", &save);
  if (!mode || !nettype || !addrtype || !d || !s1) {
    S_NOTE(sdp, "行 %d: a=source-filter の形式が不正なため無視", line_no);
    return;
  }
  if (!strcasecmp(mode, "excl")) {
    *excl = true;
    S_NOTE(sdp, "行 %d: a=source-filter の excl は扱わない（記録のみ）", line_no);
    return;
  }
  if (strcasecmp(mode, "incl") || strcasecmp(addrtype, "IP4")) {
    S_NOTE(sdp, "行 %d: a=source-filter（%s %s）は扱えないため無視", line_no, mode, addrtype);
    return;
  }
  if (!parse_ip4(s1, src)) {
    S_NOTE(sdp, "行 %d: a=source-filter の source %s を解釈できない", line_no, s1);
    return;
  }
  *has_src = true;
  if (!strcmp(d, "*")) {
    *has_dest = true;
    *dest_any = true;
  } else if (parse_ip4(d, dest)) {
    *has_dest = true;
    *dest_any = false;
  }
  if (strtok_r(NULL, " \t", &save))
    S_NOTE(sdp, "行 %d: a=source-filter の source が複数あるため、最初の %s を使う", line_no, s1);
}

static void parse_m(struct mv_sdp* sdp, int line_no, char* val, struct mv_sdp_media* m) {
  char* save = NULL;
  char* name = strtok_r(val, " \t", &save);
  char* port = strtok_r(NULL, " \t", &save);
  char* proto = strtok_r(NULL, " \t", &save);
  char* fmt = strtok_r(NULL, " \t", &save);
  m->pt = -1;
  m->line_no = line_no;
  cpy(m->media_name, sizeof(m->media_name), name);
  if (!name) {
    m->kind = MV_MEDIA_UNKNOWN;
  } else if (!strcasecmp(name, "video")) {
    m->kind = MV_MEDIA_VIDEO;
  } else if (!strcasecmp(name, "audio")) {
    m->kind = MV_MEDIA_AUDIO;
  } else {
    m->kind = MV_MEDIA_OTHER;
  }
  if (port) {
    char* slash = strchr(port, '/');
    if (slash) *slash = '\0';
    uint32_t p;
    if (parse_u32(port, &p) && p > 0 && p < 65536) m->port = (uint16_t)p;
  }
  cpy(m->proto, sizeof(m->proto), proto);
  if (fmt) {
    uint32_t pt;
    if (parse_u32(fmt, &pt) && pt <= 127) m->pt = (int)pt;
  }
  if (fmt && strtok_r(NULL, " \t", &save))
    S_NOTE(sdp, "行 %d: m= にフォーマットが複数あるため、最初の %s だけを使う", line_no, fmt);
}

static void parse_fmtp(struct mv_sdp_media* m, char* params) {
  m->has_fmtp = true;
  char* save = NULL;
  for (char* tok = strtok_r(params, ";", &save); tok; tok = strtok_r(NULL, ";", &save)) {
    char* kv = trim(tok);
    if (!*kv) continue;
    char* key = kv;
    char* v = NULL;
    char* eq = strchr(kv, '=');
    if (eq) {
      *eq = '\0';
      key = trim(kv);
      v = trim(eq + 1);
    }
    if (!strcasecmp(key, "sampling")) {
      cpy(m->sampling, sizeof(m->sampling), v);
    } else if (!strcasecmp(key, "width")) {
      if (!parse_u32(v, &m->width)) m->width = 0;
    } else if (!strcasecmp(key, "height")) {
      if (!parse_u32(v, &m->height)) m->height = 0;
    } else if (!strcasecmp(key, "exactframerate")) {
      cpy(m->rate_raw, sizeof(m->rate_raw), v);
      m->has_rate = parse_rate(v, &m->rate_num, &m->rate_den);
    } else if (!strcasecmp(key, "depth")) {
      if (!parse_u32(v, &m->depth)) m->depth = 0;
    } else if (!strcasecmp(key, "PM")) {
      cpy(m->pm_raw, sizeof(m->pm_raw), v);
      if (v && !strcasecmp(v, "2110GPM"))
        m->pm = MV_PM_GPM;
      else if (v && !strcasecmp(v, "2110BPM"))
        m->pm = MV_PM_BPM;
      else
        m->pm = MV_PM_OTHER;
    } else if (!strcasecmp(key, "TP")) {
      cpy(m->tp, sizeof(m->tp), v);
    } else if (!strcasecmp(key, "colorimetry")) {
      cpy(m->colorimetry, sizeof(m->colorimetry), v);
    } else if (!strcasecmp(key, "TCS")) {
      cpy(m->tcs, sizeof(m->tcs), v);
    } else if (!strcasecmp(key, "SSN")) {
      cpy(m->ssn, sizeof(m->ssn), v);
    } else if (!strcasecmp(key, "RANGE")) {
      cpy(m->range, sizeof(m->range), v);
    } else if (!strcasecmp(key, "PAR")) {
      cpy(m->par, sizeof(m->par), v);
    } else if (!strcasecmp(key, "TROFF")) {
      uint32_t t;
      if (parse_u32(v, &t)) {
        m->has_troff = true;
        m->troff = (int)t;
      }
    } else if (!strcasecmp(key, "interlace")) {
      m->interlace = !v || strcmp(v, "0") != 0;
    } else if (!strcasecmp(key, "segmented")) {
      m->segmented = !v || strcmp(v, "0") != 0;
    } else if (!strcasecmp(key, "channel-order")) {
      cpy(m->channel_order, sizeof(m->channel_order), v);
    }
    /* それ以外のキーは無視する（MAXUDP、CMAX、MAXUDP 等。受信可否に関わらない） */
  }
}

static void parse_attr(struct mv_sdp* sdp, struct mv_sdp_media* m, bool in_media,
                       struct sess_defaults* sd, int line_no, char* val) {
  char* rest = NULL;
  char* colon = strchr(val, ':');
  if (colon) {
    *colon = '\0';
    rest = trim(colon + 1);
  } else {
    rest = val + strlen(val); /* 空文字列 */
  }
  char* name = trim(val);

  if (!strcasecmp(name, "group")) {
    char* save = NULL;
    char* sem = strtok_r(rest, " \t", &save);
    if (!sem || strcasecmp(sem, "DUP")) return; /* DUP 以外のグループは扱わない */
    if (sdp->n_groups >= MV_SDP_MAX_GROUPS) {
      S_NOTE(sdp, "行 %d: a=group:DUP が多すぎるため無視", line_no);
      return;
    }
    struct mv_sdp_group* g = &sdp->group[sdp->n_groups];
    memset(g, 0, sizeof(*g));
    for (char* t = strtok_r(NULL, " \t", &save); t; t = strtok_r(NULL, " \t", &save)) {
      if (g->n_mid < 2) cpy(g->mid[g->n_mid], sizeof(g->mid[0]), t);
      g->n_mid++;
    }
    if (g->n_mid < 2) {
      S_NOTE(sdp, "行 %d: a=group:DUP の mid が 2 つ無いため無視", line_no);
      return;
    }
    if (g->n_mid > 2)
      S_NOTE(sdp, "行 %d: a=group:DUP の mid が %d 個あるため、先頭の 2 つ（%s、%s）だけを使う",
             line_no, g->n_mid, g->mid[0], g->mid[1]);
    sdp->n_groups++;
    return;
  }

  /* 以下は m= の中でも、セッション単位でも現れうる属性 */
  if (!strcasecmp(name, "source-filter")) {
    if (in_media && m)
      parse_source_filter(sdp, line_no, rest, &m->has_src, m->src_ip, &m->has_sf_dest,
                          &m->sf_dest_any, m->sf_dest, &m->sf_excl);
    else if (!in_media)
      parse_source_filter(sdp, line_no, rest, &sd->has_src, sd->src_ip, &sd->has_sf_dest,
                          &sd->sf_dest_any, sd->sf_dest, &sd->sf_excl);
    return;
  }
  if (!strcasecmp(name, "ts-refclk")) {
    if (in_media && !m) return;
    /* 記録するだけ（FR-VID-08）。複数あれば最初の 1 つを残す */
    if (in_media) {
      if (m->n_ts_refclk++ == 0) cpy(m->ts_refclk, sizeof(m->ts_refclk), rest);
    } else {
      if (sd->n_ts_refclk++ == 0) cpy(sd->ts_refclk, sizeof(sd->ts_refclk), rest);
    }
    return;
  }
  if (!strcasecmp(name, "mediaclk")) {
    if (in_media && m)
      cpy(m->mediaclk, sizeof(m->mediaclk), rest);
    else if (!in_media)
      cpy(sd->mediaclk, sizeof(sd->mediaclk), rest);
    return;
  }
  if (!strcasecmp(name, "recvonly") || !strcasecmp(name, "sendonly") ||
      !strcasecmp(name, "sendrecv") || !strcasecmp(name, "inactive")) {
    if (in_media && m)
      cpy(m->direction, sizeof(m->direction), name);
    else if (!in_media)
      cpy(sd->direction, sizeof(sd->direction), name);
    return;
  }

  if (!in_media || !m) return; /* 以下は m= の中だけで意味を持つ */

  if (!strcasecmp(name, "mid")) {
    cpy(m->mid, sizeof(m->mid), rest);
  } else if (!strcasecmp(name, "rtpmap")) {
    /* 96 raw/90000 ／ 97 L24/48000/8 */
    char* save = NULL;
    char* pt_s = strtok_r(rest, " \t", &save);
    char* enc = strtok_r(NULL, " \t", &save);
    uint32_t pt;
    if (!pt_s || !enc || !parse_u32(pt_s, &pt)) {
      S_NOTE(sdp, "行 %d: a=rtpmap の形式が不正なため無視", line_no);
      return;
    }
    if ((int)pt != m->pt) {
      S_NOTE(sdp, "行 %d: a=rtpmap:%u は m= のペイロードタイプ（%d）と異なるため無視", line_no,
             pt, m->pt);
      return;
    }
    char* s2 = NULL;
    char* e_name = strtok_r(enc, "/", &s2);
    char* e_clock = strtok_r(NULL, "/", &s2);
    char* e_ch = strtok_r(NULL, "/", &s2);
    cpy(m->enc_name, sizeof(m->enc_name), e_name);
    m->clock = 0;
    if (e_clock && !parse_u32(e_clock, &m->clock)) m->clock = 0;
    m->channels = 1; /* 省略時は 1ch（RFC 3551） */
    if (e_ch && !parse_u32(e_ch, &m->channels)) m->channels = 0;
    m->has_rtpmap = true;
  } else if (!strcasecmp(name, "fmtp")) {
    char* sp = rest;
    while (*sp && !isspace((unsigned char)*sp)) sp++;
    char* params = sp;
    if (*sp) {
      *sp = '\0';
      params = sp + 1;
    }
    uint32_t pt;
    if (!parse_u32(rest, &pt)) {
      S_NOTE(sdp, "行 %d: a=fmtp の形式が不正なため無視", line_no);
      return;
    }
    if ((int)pt != m->pt) {
      S_NOTE(sdp, "行 %d: a=fmtp:%u は m= のペイロードタイプ（%d）と異なるため無視", line_no,
             pt, m->pt);
      return;
    }
    parse_fmtp(m, params);
  } else if (!strcasecmp(name, "ptime")) {
    cpy(m->ptime_raw, sizeof(m->ptime_raw), rest);
    m->has_ptime = true;
    m->ptime_bad = !parse_decimal(rest, &m->ptime_ms) || m->ptime_ms <= 0;
  }
  /* framerate、maxptime、channel-order 以外の拡張等は無視する */
}

int mv_sdp_parse(const char* text, struct mv_sdp* sdp) {
  memset(sdp, 0, sizeof(*sdp));
  if (!text) return -1;
  size_t len = strlen(text);
  char* buf = malloc(len + 1);
  if (!buf) return -1;
  memcpy(buf, text, len + 1);

  struct sess_defaults sd;
  memset(&sd, 0, sizeof(sd));
  struct mv_sdp_media* m = NULL;
  bool in_media = false; /* m= 行を見た後か（上限超過で m が NULL のときも true） */
  int line_no = 0;
  char* p = buf;
  while (p) {
    char* nl = strchr(p, '\n');
    if (nl) *nl = '\0';
    line_no++;
    char* line = trim(p); /* 行末の \r もここで落ちる */
    p = nl ? nl + 1 : NULL;
    if (!*line) continue;
    if (strlen(line) < 2 || line[1] != '=') {
      S_NOTE(sdp, "行 %d: SDP の行ではないため無視（%.40s）", line_no, line);
      continue;
    }
    const char type = line[0];
    char* val = line + 2;
    switch (type) {
      case 'o':
        cpy(sdp->origin, sizeof(sdp->origin), val);
        break;
      case 's':
        if (!in_media) cpy(sdp->session_name, sizeof(sdp->session_name), val);
        break;
      case 'c':
        if (in_media && m)
          parse_conn(sdp, line_no, val, &m->has_conn, &m->conn_ipv6, &m->conn_bad, m->conn_ip,
                     &m->conn_multicast);
        else if (!in_media)
          parse_conn(sdp, line_no, val, &sd.has_conn, &sd.conn_ipv6, &sd.conn_bad, sd.conn_ip,
                     &sd.conn_multicast);
        break;
      case 'm':
        in_media = true;
        if (sdp->n_media >= MV_SDP_MAX_MEDIA) {
          S_NOTE(sdp, "行 %d: m= が多すぎるため、これ以降の m= を無視", line_no);
          m = NULL;
        } else {
          m = &sdp->media[sdp->n_media++];
          memset(m, 0, sizeof(*m));
          parse_m(sdp, line_no, val, m);
        }
        break;
      case 'a':
        parse_attr(sdp, m, in_media, &sd, line_no, val);
        break;
      default:
        break; /* v= t= b= i= u= e= p= k= r= z= は受信可否に関わらない */
    }
  }
  free(buf);

  /* セッション単位の値を、m= 側に無いものへ引き継ぐ */
  for (int i = 0; i < sdp->n_media; i++) {
    struct mv_sdp_media* x = &sdp->media[i];
    if (!x->has_conn && sd.has_conn) {
      x->has_conn = true;
      x->conn_ipv6 = sd.conn_ipv6;
      x->conn_bad = sd.conn_bad;
      memcpy(x->conn_ip, sd.conn_ip, 4);
      x->conn_multicast = sd.conn_multicast;
    }
    if (!x->has_src && !x->sf_excl && sd.has_src) {
      x->has_src = true;
      memcpy(x->src_ip, sd.src_ip, 4);
      x->has_sf_dest = sd.has_sf_dest;
      x->sf_dest_any = sd.sf_dest_any;
      memcpy(x->sf_dest, sd.sf_dest, 4);
    }
    if (!x->ts_refclk[0] && sd.ts_refclk[0]) {
      cpy(x->ts_refclk, sizeof(x->ts_refclk), sd.ts_refclk);
      x->n_ts_refclk = sd.n_ts_refclk;
    }
    if (!x->mediaclk[0] && sd.mediaclk[0]) cpy(x->mediaclk, sizeof(x->mediaclk), sd.mediaclk);
    if (!x->direction[0] && sd.direction[0])
      cpy(x->direction, sizeof(x->direction), sd.direction);
  }
  return 0;
}

int mv_sdp_load_file(const char* path, struct mv_sdp* sdp, char* err, size_t errlen) {
  FILE* f = fopen(path, "rb");
  if (!f) {
    snprintf(err, errlen, "SDP ファイルを開けない（%s: %s）", path, strerror(errno));
    return -1;
  }
  char* buf = malloc(MV_SDP_MAX_BYTES + 1);
  if (!buf) {
    fclose(f);
    snprintf(err, errlen, "メモリを確保できない");
    return -1;
  }
  size_t n = fread(buf, 1, MV_SDP_MAX_BYTES + 1, f);
  const bool rd_err = ferror(f) != 0;
  fclose(f);
  if (rd_err) {
    free(buf);
    snprintf(err, errlen, "SDP ファイルを読めない（%s）", path);
    return -1;
  }
  if (n > MV_SDP_MAX_BYTES) {
    free(buf);
    snprintf(err, errlen, "SDP ファイルが大きすぎる（%s、上限 %d バイト）", path,
             MV_SDP_MAX_BYTES);
    return -1;
  }
  buf[n] = '\0';
  if (memchr(buf, '\0', n)) {
    free(buf);
    snprintf(err, errlen, "SDP ファイルにテキスト以外のデータが含まれる（%s）", path);
    return -1;
  }
  int ret = mv_sdp_parse(buf, sdp);
  free(buf);
  if (ret < 0) snprintf(err, errlen, "SDP を解釈できない（%s）", path);
  return ret;
}

/* ------------------------------------------------------------------------- */
/* 検証                                                                        */
/* ------------------------------------------------------------------------- */
uint32_t mv_ptime_normalize_us(double ptime_ms) {
  static const struct {
    double ms;
    uint32_t us;
  } cand[] = {{0.125, 125}, {0.25, 250}, {1.0 / 3.0, 333}, {1.0, 1000}, {4.0, 4000}};
  if (!(ptime_ms > 0)) return 0;
  double best = 0;
  uint32_t best_us = 0;
  for (size_t i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
    double r = ptime_ms / cand[i].ms;
    double d = r >= 1 ? r : 1 / r; /* 比で測る（0.12→0.125 と 1→1.2 を同じ尺度で扱う） */
    if (!best_us || d < best) {
      best = d;
      best_us = cand[i].us;
    }
  }
  return best <= 1.25 ? best_us : 0;
}

static enum mv_rate rate_lookup(uint32_t num, uint32_t den, double* hz) {
  static const struct {
    uint32_t n, d;
    enum mv_rate r;
  } tab[] = {
      {60000, 1001, MV_RATE_59_94}, {50, 1, MV_RATE_50},      {30000, 1001, MV_RATE_29_97},
      {25, 1, MV_RATE_25},          {120000, 1001, MV_RATE_119_88}, {120, 1, MV_RATE_120},
      {100, 1, MV_RATE_100},        {60, 1, MV_RATE_60},      {30, 1, MV_RATE_30},
      {24, 1, MV_RATE_24},          {24000, 1001, MV_RATE_23_98},
  };
  for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
    if ((uint64_t)num * tab[i].d == (uint64_t)tab[i].n * den) {
      *hz = (double)tab[i].n / tab[i].d;
      return tab[i].r;
    }
  }
  *hz = den ? (double)num / den : 0;
  return MV_RATE_INVALID;
}

static bool is_mid(const char* mid, const char* name) { return mid && !strcasecmp(mid, name); }

static int find_mid(const struct mv_sdp* sdp, const char* mid) {
  for (int i = 0; i < sdp->n_media; i++)
    if (sdp->media[i].mid[0] && !strcmp(sdp->media[i].mid, mid)) return i;
  /* 大文字小文字だけが違う表記も受け付ける（表記のゆれ） */
  for (int i = 0; i < sdp->n_media; i++)
    if (sdp->media[i].mid[0] && !strcasecmp(sdp->media[i].mid, mid)) return i;
  return -1;
}

static void check_video(const struct mv_sdp_media* m, struct mv_stream* st, struct mv_verdict* v) {
  struct mv_video_format* f = &st->video;
  if (!strstr(m->proto, "RTP/AVP"))
    V_ERR(v, "プロトコル %s は対応範囲外（RTP/AVP のみ。IF-VID-04）", m->proto[0] ? m->proto : "（なし）");
  if (!m->has_rtpmap) {
    V_ERR(v, "a=rtpmap が無い（ペイロード形式を判定できない）");
  } else if (strcasecmp(m->enc_name, "raw")) {
    V_ERR(v, "エンコーディング %s は対応範囲外（ST2110-20 の raw のみ。IF-VID-04）", m->enc_name);
  } else if (m->clock != 90000) {
    V_ERR(v, "raw のクロック %u は不正（90000 であるべき）", m->clock);
  }
  if (!m->has_fmtp) {
    V_ERR(v, "a=fmtp が無い（映像フォーマットを判定できない。FR-CHK-16②）");
    return;
  }
  if (!m->sampling[0]) V_ERR(v, "fmtp に sampling が無い");
  if (!m->width) V_ERR(v, "fmtp に width が無い（または不正）");
  if (!m->height) V_ERR(v, "fmtp に height が無い（または不正）");
  if (!m->has_rate)
    V_ERR(v, "fmtp に exactframerate が無い（または不正: %s）", m->rate_raw[0] ? m->rate_raw : "なし");
  if (!m->depth) V_ERR(v, "fmtp に depth が無い（または不正）");

  if (m->sampling[0] && strcasecmp(m->sampling, "YCbCr-4:2:2"))
    V_ERR(v, "sampling=%s は対応範囲外（YCbCr-4:2:2 のみ。IF-VID-03）", m->sampling);
  if (m->depth && m->depth != 8 && m->depth != 10 && m->depth != 12)
    V_ERR(v, "depth=%u は対応範囲外（8／10／12bit。基本は 10bit。IF-VID-03）", m->depth);
  if (m->segmented) V_ERR(v, "segmented（PsF）は対応範囲外（OUT-23）");
  if (m->interlace && m->height && (m->height % 2))
    V_ERR(v, "interlace なのに height=%u が奇数", m->height);

  f->width = m->width;
  f->height = m->height;
  f->interlace = m->interlace;
  f->rate_num = m->rate_num;
  f->rate_den = m->rate_den;
  f->depth = m->depth;
  f->field_height = m->interlace ? m->height / 2 : m->height;
  f->pm = m->pm;
  cpy(f->sampling, sizeof(f->sampling), m->sampling);
  cpy(f->tp, sizeof(f->tp), m->tp);
  cpy(f->colorimetry, sizeof(f->colorimetry), m->colorimetry);
  cpy(f->tcs, sizeof(f->tcs), m->tcs);

  f->out_rate = MV_RATE_INVALID;
  f->out_rate_hz = 0;
  if (m->has_rate) {
    /* interlace の exactframerate はフレームレート。出力（フィールド）のレートは 2 倍（IF-VID-07） */
    uint32_t on = m->rate_num, od = m->rate_den;
    if (m->interlace) {
      if (od % 2 == 0)
        od /= 2;
      else
        on *= 2;
    }
    f->out_rate = rate_lookup(on, od, &f->out_rate_hz);
    if (f->out_rate == MV_RATE_INVALID)
      V_ERR(v, "exactframerate=%u/%u%s は対応範囲外（出力 %.3f/s を扱えない）", m->rate_num,
            m->rate_den, m->interlace ? "（interlace）" : "", f->out_rate_hz);
    /* 帯域の上限（IF-VID-05）: 1 系統あたり 1080/59.94i 相当まで。4 系統で 10GbE に収める */
    if (m->width && m->height) {
      const double px = (double)m->width * m->height * ((double)m->rate_num / m->rate_den);
      const double limit = 1920.0 * 1080.0 * 30.0 * 1.0001;
      if (px > limit)
        V_ERR(v,
              "%ux%u%s exactframerate=%u/%u は帯域の上限を超える（1 系統あたり 1080/59.94i "
              "相当まで。4 系統同時受信を 10GbE に収めるため。IF-VID-05）",
              m->width, m->height, m->interlace ? "i" : "p", m->rate_num, m->rate_den);
    }
  }

  if (m->pm == MV_PM_NONE)
    V_WARN(v, "fmtp に PM が無い（ST2110-20 では必須。受信は MTL がパケットから判別する）");
  else if (m->pm == MV_PM_OTHER)
    V_ERR(v, "PM=%s は対応範囲外（2110GPM／2110BPM のみ。IF-VID-06）", m->pm_raw);
  if (m->tcs[0] && strcasecmp(m->tcs, "SDR"))
    V_WARN(v, "TCS=%s（SDR を基本とする。IF-VID-03。トーンマッピングは行わない）", m->tcs);

  if (m->interlace && m->has_rate && f->out_rate != MV_RATE_INVALID)
    V_NOTE(v,
           "interlace＋exactframerate=%u/%u → フィールドレート %.3f/s、1 フィールド %u ライン"
           "（exactframerate はフレームレートであり出力レートではない。IF-VID-07）",
           m->rate_num, m->rate_den, f->out_rate_hz, f->field_height);
  if (!(m->width == 1920 && m->height == 1080 && m->interlace && m->rate_num == 30000 &&
        m->rate_den == 1001))
    V_NOTE(v, "1080/59.94i 以外のフォーマット（IF-VID-02: SDP に準じる。4 系統の一致は FR-VID-04 で判定）");
}

static void check_audio(const struct mv_sdp_media* m, struct mv_stream* st, struct mv_verdict* v) {
  struct mv_audio_format* f = &st->audio;
  if (!strstr(m->proto, "RTP/AVP"))
    V_ERR(v, "プロトコル %s は対応範囲外（RTP/AVP のみ）", m->proto[0] ? m->proto : "（なし）");
  if (!m->has_rtpmap) {
    V_ERR(v, "a=rtpmap が無い（音声フォーマットを判定できない。FR-CHK-16②）");
    return;
  }
  if (!strcasecmp(m->enc_name, "L16")) {
    f->enc = MV_AENC_L16;
    f->bits = 16;
  } else if (!strcasecmp(m->enc_name, "L24")) {
    f->enc = MV_AENC_L24;
    f->bits = 24;
  } else {
    f->enc = MV_AENC_OTHER;
    V_ERR(v, "エンコーディング %s は対応範囲外（L16／L24 のみ。IF-AUD-01%s）", m->enc_name,
          !strcasecmp(m->enc_name, "AM824") ? "。AM824 は ST2110-31" : "");
  }
  f->clock = m->clock;
  if (m->clock != 48000 && m->clock != 96000)
    V_ERR(v, "サンプリング周波数 %u Hz は対応範囲外（48kHz。SDP で指定があれば 96kHz。IF-AUD-02）",
          m->clock);
  f->channels = m->channels;
  if (m->channels == 0 || m->channels > 64)
    V_ERR(v, "チャンネル数 %u は不正", m->channels);
  cpy(f->channel_order, sizeof(f->channel_order), m->channel_order);

  f->ptime_given = m->has_ptime;
  f->ptime_sdp_ms = m->ptime_ms;
  cpy(f->ptime_raw, sizeof(f->ptime_raw), m->ptime_raw);
  if (m->has_ptime) {
    if (m->ptime_bad) {
      V_ERR(v, "a=ptime:%s を数値として解釈できない", m->ptime_raw);
    } else {
      f->ptime_us = mv_ptime_normalize_us(m->ptime_ms);
      if (!f->ptime_us)
        V_ERR(v,
              "a=ptime:%s は対応範囲外（125µs／250µs／333µs／1ms／4ms のいずれにも正規化できない。"
              "IF-AUD-04、IF-AUD-05）",
              m->ptime_raw);
      else if (!near(m->ptime_ms * 1000.0, (double)f->ptime_us, 0.6))
        V_NOTE(v, "a=ptime:%s を %u µs として扱う（最も近い有効なパケット化間隔に正規化。IF-AUD-05）",
               m->ptime_raw, f->ptime_us);
    }
  } else {
    f->ptime_us = 1000;
    V_WARN(v,
           "a=ptime が無いため 1ms とみなす（実ストリームと食い違えば、受信時に実ストリームを優先して"
           "ログに記録する。IF-AUD-04）");
  }
  if (f->ptime_us && f->clock)
    f->samples_per_pkt = (uint32_t)(((uint64_t)f->clock * f->ptime_us + 500000) / 1000000);
  if (f->bits && f->channels && f->samples_per_pkt) {
    f->pkt_bytes = f->channels * (f->bits / 8) * f->samples_per_pkt;
    if (f->pkt_bytes > 1440)
      V_ERR(v, "1 パケットのペイロード %u バイトが上限（1440）を超える（%u ch × %u bit × %u サンプル）",
            f->pkt_bytes, f->channels, f->bits, f->samples_per_pkt);
  }
  f->use_channels = f->channels >= 2 ? 2 : 1;
  if (f->channels > 2)
    V_NOTE(v, "%u ch のうち先頭 %u ch を使用する（FR-AUD-04、IF-AUD-03）", f->channels,
           f->use_channels);
}

/* 「、」区切りで項目名を足していく（バッファに収まらない分は捨てる） */
static void list_add(char* buf, size_t len, bool cond, const char* label) {
  if (!cond) return;
  const size_t used = strlen(buf);
  if (used + 1 >= len) return;
  snprintf(buf + used, len - used, "%s%s", used ? "、" : "", label);
}

static void compare_format(const struct mv_sdp_media* a, const struct mv_sdp_media* b,
                           enum mv_media_kind kind, struct mv_verdict* v) {
  char what[200] = "";
  const size_t n = sizeof(what);
  if (kind == MV_MEDIA_VIDEO) {
    list_add(what, n, strcasecmp(a->enc_name, b->enc_name) != 0, "エンコーディング");
    list_add(what, n, a->width != b->width || a->height != b->height, "解像度");
    list_add(what, n, a->interlace != b->interlace, "走査方式");
    list_add(what, n,
             (uint64_t)a->rate_num * b->rate_den != (uint64_t)b->rate_num * a->rate_den,
             "フレームレート");
    list_add(what, n, strcasecmp(a->sampling, b->sampling) != 0 || a->depth != b->depth,
             "サンプリング／深度");
    list_add(what, n, a->pm != b->pm, "PM");
  } else {
    list_add(what, n, strcasecmp(a->enc_name, b->enc_name) != 0, "エンコーディング");
    list_add(what, n, a->clock != b->clock, "サンプリング周波数");
    list_add(what, n, a->channels != b->channels, "チャンネル数");
    list_add(what, n,
             mv_ptime_normalize_us(a->has_ptime ? a->ptime_ms : 1.0) !=
                 mv_ptime_normalize_us(b->has_ptime ? b->ptime_ms : 1.0),
             "ptime");
  }
  if (what[0]) V_ERR(v, "A系と B系でフォーマットが異なる（%s）。ST2022-7 のマージができない（FR-VID-09）", what);
  if (a->pt != b->pt)
    V_WARN(v, "A系と B系でペイロードタイプが異なる（%d／%d）。ペイロードタイプの検査を行わずに受信する",
           a->pt, b->pt);
}

static void check_leg(const struct mv_sdp_media* m, enum mv_leg leg, bool strict,
                      struct mv_stream_leg* L, struct mv_verdict* v) {
  const char* ln = mv_leg_name(leg);
  char a[20], b[20];
  L->present = true;
  cpy(L->mid, sizeof(L->mid), m->mid);
  L->udp_port = m->port;
  L->pt = m->pt;
  if (m->conn_ipv6) {
    V_ERR(v, "%s系: IPv6 の c= は対応範囲外", ln);
  } else if (!m->has_conn || m->conn_bad) {
    V_ERR(v, "%s系: c= が無い、または解釈できない（宛先アドレスが不明。FR-CHK-16①）", ln);
  } else {
    memcpy(L->dst_ip, m->conn_ip, 4);
    L->multicast = m->conn_multicast;
  }
  if (!m->port) V_ERR(v, "%s系: m= のポート番号が無い、または不正（FR-CHK-16①）", ln);
  if (m->pt < 0) V_ERR(v, "%s系: ペイロードタイプが無い（FR-CHK-16①）", ln);
  if (m->has_src) {
    L->has_src = true;
    memcpy(L->src_ip, m->src_ip, 4);
    if (m->has_sf_dest && !m->sf_dest_any && m->has_conn && memcmp(m->sf_dest, m->conn_ip, 4)) {
      mv_ip_str(m->sf_dest, a, sizeof(a));
      mv_ip_str(m->conn_ip, b, sizeof(b));
      V_WARN(v, "%s系: a=source-filter の宛先 %s と c= の %s が異なる（c= を宛先として使う）", ln, a,
             b);
    }
  }
  if (L->multicast && !L->has_src) {
    if (strict)
      V_ERR(v, "%s系: a=source-filter が無い（SSM の Join に必要な source IP が不明。FR-CHK-16①）",
            ln);
    else
      V_WARN(v, "%s系: a=source-filter が無い（source IP が不明なため、送信元を限定せずに Join する）",
             ln);
  }
}

int mv_sdp_get_stream(const struct mv_sdp* sdp, enum mv_media_kind kind, bool strict,
                      struct mv_stream* st, struct mv_verdict* v) {
  memset(st, 0, sizeof(*st));
  memset(v, 0, sizeof(*v));
  st->kind = kind;
  cpy(st->session_name, sizeof(st->session_name), sdp->session_name);
  const char* kn = mv_kind_name(kind);
  int idx[MV_LEG_MAX] = {-1, -1};

  /* 1) a=group:DUP で結ばれた、この種類の m= の組を探す（FR-VID-07③） */
  for (int g = 0; g < sdp->n_groups && idx[0] < 0; g++) {
    const struct mv_sdp_group* gr = &sdp->group[g];
    const int i0 = find_mid(sdp, gr->mid[0]);
    const int i1 = find_mid(sdp, gr->mid[1]);
    const bool k0 = i0 >= 0 && sdp->media[i0].kind == kind;
    const bool k1 = i1 >= 0 && sdp->media[i1].kind == kind;
    if (!k0 && !k1) continue; /* 別の種類（音声の SDP の映像側等）のグループ */
    if (i0 < 0 || i1 < 0) {
      V_ERR(v, "a=group:DUP の mid=%s に対応する m= が無い（A系／B系を識別できない。FR-VID-07③）",
            i0 < 0 ? gr->mid[0] : gr->mid[1]);
      v->ok = false;
      return -1;
    }
    if (!k0 || !k1) {
      V_ERR(v, "a=group:DUP の 2 つの m= が映像と音声にまたがっている");
      v->ok = false;
      return -1;
    }
    if (is_mid(gr->mid[0], "primary") && is_mid(gr->mid[1], "secondary")) {
      idx[MV_LEG_A] = i0;
      idx[MV_LEG_B] = i1;
      snprintf(st->leg_rule, sizeof(st->leg_rule), "a=group:DUP の mid 名（%s＝A系、%s＝B系）",
               gr->mid[0], gr->mid[1]);
    } else if (is_mid(gr->mid[0], "secondary") && is_mid(gr->mid[1], "primary")) {
      idx[MV_LEG_A] = i1;
      idx[MV_LEG_B] = i0;
      snprintf(st->leg_rule, sizeof(st->leg_rule),
               "a=group:DUP の mid 名（%s＝A系、%s＝B系。行の並びとは逆）", gr->mid[1], gr->mid[0]);
    } else {
      idx[MV_LEG_A] = i0;
      idx[MV_LEG_B] = i1;
      snprintf(st->leg_rule, sizeof(st->leg_rule),
               "a=group:DUP の並び（先頭の %s＝A系、次の %s＝B系。mid 名が primary／secondary でないため）",
               gr->mid[0], gr->mid[1]);
      V_NOTE(v, "mid 名（%s、%s）が primary／secondary ではないため、a=group:DUP の並びで A系／B系を決めた",
             gr->mid[0], gr->mid[1]);
    }
  }

  /* 2) グループが無ければ、この種類の最初の m= を A系として扱う（冗長なし） */
  if (idx[0] < 0) {
    int count = 0;
    for (int i = 0; i < sdp->n_media; i++) {
      if (sdp->media[i].kind != kind) continue;
      if (idx[0] < 0) idx[0] = i;
      count++;
    }
    if (idx[0] < 0) {
      V_ERR(v, "%sの m= 行が無い", kn);
      v->ok = false;
      return -1;
    }
    snprintf(st->leg_rule, sizeof(st->leg_rule), "a=group:DUP が無いため単一の系統（A系）として扱う");
    if (count >= 2)
      V_WARN(v, "%sの m= が %d 個あるが a=group:DUP で結ばれていない。最初の m= だけを A系として使う",
             kn, count);
  }

  st->n_legs = idx[MV_LEG_B] >= 0 ? 2 : 1;
  const struct mv_sdp_media* ma = &sdp->media[idx[MV_LEG_A]];
  if (kind == MV_MEDIA_VIDEO)
    check_video(ma, st, v);
  else
    check_audio(ma, st, v);
  if (st->n_legs == 2) compare_format(ma, &sdp->media[idx[MV_LEG_B]], kind, v);
  for (int l = 0; l < st->n_legs; l++) {
    st->leg[l].media_idx = idx[l];
    check_leg(&sdp->media[idx[l]], (enum mv_leg)l, strict, &st->leg[l], v);
  }
  if (st->n_legs == 2 && st->leg[0].udp_port && st->leg[1].udp_port &&
      !memcmp(st->leg[0].dst_ip, st->leg[1].dst_ip, 4) &&
      st->leg[0].udp_port == st->leg[1].udp_port)
    V_WARN(v, "A系と B系の宛先（アドレスとポート）が同じ");

  /* 記録のみの属性 */
  cpy(st->ts_refclk, sizeof(st->ts_refclk), ma->ts_refclk);
  cpy(st->direction, sizeof(st->direction), ma->direction);
  if (st->ts_refclk[0])
    V_NOTE(v, "ts-refclk（%s）は記録のみで、受信可否の判断に用いない（FR-VID-08）", st->ts_refclk);
  if (st->direction[0])
    V_NOTE(v, "a=%s は方向属性として扱わず、無視する（FR-VID-07①）", st->direction);

  v->ok = v->n_err == 0;
  return v->ok ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* 表示                                                                        */
/* ------------------------------------------------------------------------- */
void mv_verdict_print(FILE* out, const struct mv_verdict* v, const char* indent) {
  if (!indent) indent = "";
  for (int i = 0; i < v->n_err; i++) fprintf(out, "%s拒否の理由: %s\n", indent, v->err[i]);
  for (int i = 0; i < v->n_warn; i++) fprintf(out, "%s注意: %s\n", indent, v->warn[i]);
  for (int i = 0; i < v->n_note; i++) fprintf(out, "%s補足: %s\n", indent, v->note[i]);
}

void mv_stream_print(FILE* out, const struct mv_stream* st) {
  char a[20], b[20];
  fprintf(out, "  %s（s=%s）\n", mv_kind_name(st->kind),
          st->session_name[0] ? st->session_name : "なし");
  for (int l = 0; l < st->n_legs; l++) {
    const struct mv_stream_leg* L = &st->leg[l];
    mv_ip_str(L->dst_ip, a, sizeof(a));
    if (L->has_src)
      mv_ip_str(L->src_ip, b, sizeof(b));
    else
      snprintf(b, sizeof(b), "なし");
    fprintf(out, "    %s系（mid=%s）: 宛先 %s:%u（%s）、source %s、PT %d\n",
            mv_leg_name((enum mv_leg)l), L->mid[0] ? L->mid : "なし", a, L->udp_port,
            L->multicast ? "マルチキャスト" : "ユニキャスト", b, L->pt);
  }
  fprintf(out, "    A／B の判定: %s\n", st->leg_rule);
  if (st->kind == MV_MEDIA_VIDEO) {
    const struct mv_video_format* f = &st->video;
    fprintf(out,
            "    フォーマット: %ux%u %s exactframerate=%u/%u（出力 %.3f/s、1 枚 %u ライン）%s %ubit "
            "PM=%s TP=%s %s %s\n",
            f->width, f->height, f->interlace ? "interlace" : "progressive", f->rate_num,
            f->rate_den, f->out_rate_hz, f->field_height, f->sampling, f->depth,
            mv_pm_name(f->pm), f->tp[0] ? f->tp : "なし", f->colorimetry, f->tcs);
  } else if (st->kind == MV_MEDIA_AUDIO) {
    const struct mv_audio_format* f = &st->audio;
    fprintf(out,
            "    フォーマット: L%u/%u/%u ptime=%s（%u µs、1 パケット %u サンプル・%u バイト）、"
            "使用 %u ch%s%s\n",
            f->bits, f->clock, f->channels, f->ptime_given ? f->ptime_raw : "なし（1ms とみなす）",
            f->ptime_us, f->samples_per_pkt, f->pkt_bytes, f->use_channels,
            f->channel_order[0] ? "、channel-order=" : "", f->channel_order);
  }
  fprintf(out, "    ts-refclk: %s（記録のみ）\n", st->ts_refclk[0] ? st->ts_refclk : "なし");
}

void mv_stream_print_kv(FILE* out, const char* prefix, const struct mv_stream* st,
                        const struct mv_verdict* v) {
  char a[20], b[20];
  fprintf(out, "%s.ok=%d\n", prefix, v->ok ? 1 : 0);
  fprintf(out, "%s.errors=%d\n", prefix, v->n_err);
  fprintf(out, "%s.warnings=%d\n", prefix, v->n_warn);
  fprintf(out, "%s.legs=%d\n", prefix, st->n_legs);
  for (int l = 0; l < st->n_legs; l++) {
    const struct mv_stream_leg* L = &st->leg[l];
    const char* ln = l == 0 ? "a" : "b";
    mv_ip_str(L->dst_ip, a, sizeof(a));
    if (L->has_src)
      mv_ip_str(L->src_ip, b, sizeof(b));
    else
      snprintf(b, sizeof(b), "-");
    fprintf(out, "%s.%s.mid=%s\n", prefix, ln, L->mid);
    fprintf(out, "%s.%s.dst=%s\n", prefix, ln, a);
    fprintf(out, "%s.%s.port=%u\n", prefix, ln, L->udp_port);
    fprintf(out, "%s.%s.src=%s\n", prefix, ln, b);
    fprintf(out, "%s.%s.pt=%d\n", prefix, ln, L->pt);
  }
  if (st->kind == MV_MEDIA_VIDEO) {
    const struct mv_video_format* f = &st->video;
    fprintf(out, "%s.width=%u\n%s.height=%u\n%s.interlace=%d\n", prefix, f->width, prefix,
            f->height, prefix, f->interlace ? 1 : 0);
    fprintf(out, "%s.rate=%u/%u\n%s.out_rate_hz=%.3f\n%s.field_height=%u\n", prefix, f->rate_num,
            f->rate_den, prefix, f->out_rate_hz, prefix, f->field_height);
    fprintf(out, "%s.depth=%u\n%s.pm=%s\n", prefix, f->depth, prefix,
            f->pm == MV_PM_GPM ? "GPM" : (f->pm == MV_PM_BPM ? "BPM" : "-"));
  } else if (st->kind == MV_MEDIA_AUDIO) {
    const struct mv_audio_format* f = &st->audio;
    fprintf(out, "%s.bits=%u\n%s.clock=%u\n%s.channels=%u\n%s.use_channels=%u\n", prefix, f->bits,
            prefix, f->clock, prefix, f->channels, prefix, f->use_channels);
    fprintf(out, "%s.ptime_raw=%s\n%s.ptime_us=%u\n", prefix, f->ptime_given ? f->ptime_raw : "-",
            prefix, f->ptime_us);
  }
  fprintf(out, "%s.ts_refclk=%s\n", prefix, st->ts_refclk[0] ? st->ts_refclk : "-");
}
