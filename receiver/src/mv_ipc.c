/*
 * mv_ipc.c ― 受信部 → 合成部の受け渡し（共有メモリ）。配置と取り決めは mv_ipc.h を参照
 *
 * 書き手は系統ごとに 1 スレッド（映像は各系統の受信スレッド、音声は音声スレッド、状態は監視
 * スレッド）。読み手は何本あってもよく、共有メモリに書かない。
 *
 * seqlock の画素の読み取りは、規格上は書き込みと競合しうる（C11 のデータ競合）。共有メモリ上の
 * フレームバッファでは一般的なやり方であり、読み終えた後に lock を読み直して、上書きされて
 * いたら捨てることで整合を保つ（Linux の seqcount と同じ考え方）。
 */
#define _GNU_SOURCE
#include "mv_ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static const char k_magic_video[8] = "MVVIDEO";
static const char k_magic_audio[8] = "MVAUDIO";

static size_t align_up(size_t x, size_t a) { return (x + a - 1) / a * a; }

static uint64_t mono_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

bool mv_ipc_prefix_ok(const char* p) {
  if (!p || !*p) return false;
  size_t n = 0;
  for (; p[n]; n++) {
    const char c = p[n];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
          c == '_'))
      return false;
  }
  return n <= MV_IPC_PREFIX_MAX;
}

int mv_ipc_name(char* out, size_t n, const char* prefix, int ch) {
  if (!mv_ipc_prefix_ok(prefix)) return -1;
  int r;
  if (ch == 0)
    r = snprintf(out, n, "/%s-audio", prefix);
  else if (ch >= 1 && ch <= MV_IPC_VIDEO_CHANNELS)
    r = snprintf(out, n, "/%s-video%d", prefix, ch);
  else
    return -1;
  return (r > 0 && (size_t)r < n) ? 0 : -1;
}

/* 映像の配置: ヘッダ（1 ページ）→ スロットのメタデータ → 画素（ページ境界） */
static size_t video_slots_offset(void) { return MV_IPC_PAGE; }
static size_t video_data_offset(void) {
  return align_up(video_slots_offset() + sizeof(struct mv_ipc_video_slot) * MV_IPC_VIDEO_SLOTS,
                  MV_IPC_PAGE);
}
static size_t video_data_stride(void) { return align_up(MV_IPC_VIDEO_MAX_BYTES, MV_IPC_PAGE); }

size_t mv_ipc_video_total_size(void) {
  return video_data_offset() + video_data_stride() * MV_IPC_VIDEO_SLOTS;
}

size_t mv_ipc_audio_total_size(void) {
  return align_up(MV_IPC_PAGE + sizeof(struct mv_ipc_audio_slot) * MV_IPC_AUDIO_SLOTS, MV_IPC_PAGE);
}

/* ------------------------------------------------------------------------- */
/* 作成（書き手）                                                              */
/* ------------------------------------------------------------------------- */
/* 既存のオブジェクトの magic・版・大きさが一致するか */
static bool same_layout(int fd, size_t size, const char magic[8]) {
  void* p = mmap(NULL, MV_IPC_PAGE, PROT_READ, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) return false;
  const struct mv_ipc_video_header* h = p; /* 先頭の並びは映像・音声で共通 */
  const bool ok = !memcmp(h->magic, magic, 8) && h->version == MV_IPC_VERSION &&
                  h->header_size == MV_IPC_PAGE && h->total_size == size;
  munmap(p, MV_IPC_PAGE);
  return ok;
}

static int create_common(struct mv_ipc_map* m, const char* name, size_t size, mode_t mode,
                         const char magic[8], char* err, size_t errlen) {
  memset(m, 0, sizeof(*m));
  m->fd = -1;
  snprintf(m->name, sizeof(m->name), "%s", name);
  int fd = shm_open(name, O_RDWR | O_CREAT, mode);
  if (fd < 0) {
    snprintf(err, errlen, "shm_open(%s) に失敗: %s", name, strerror(errno));
    return -1;
  }
  struct stat st;
  if (fstat(fd, &st) < 0) {
    snprintf(err, errlen, "fstat(%s) に失敗: %s", name, strerror(errno));
    close(fd);
    return -1;
  }
  if (st.st_size != 0 && !((size_t)st.st_size == size && same_layout(fd, size, magic))) {
    /* 版か大きさが違う（古い受信部が作ったもの等）。その場で大きさを変えると、開いたままの
     * 読み手が範囲外を読んで SIGBUS になりうるため、名前を外して作り直す（読み手は開き直す） */
    close(fd);
    shm_unlink(name);
    fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, mode);
    if (fd < 0) {
      snprintf(err, errlen, "shm_open(%s) の作り直しに失敗: %s", name, strerror(errno));
      return -1;
    }
    st.st_size = 0;
  }
  if (fchmod(fd, mode) < 0) /* umask に左右されないようにする。所有者が別なら失敗するが続ける */
    fprintf(stderr, "注意: %s の権限を %03o にできません（%s）\n", name, (unsigned)mode,
            strerror(errno));
  if ((size_t)st.st_size != size && ftruncate(fd, (off_t)size) < 0) {
    snprintf(err, errlen, "ftruncate(%s, %zu) に失敗: %s（/dev/shm の空きを確認）", name, size,
             strerror(errno));
    close(fd);
    return -1;
  }
  void* p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    snprintf(err, errlen, "mmap(%s) に失敗: %s", name, strerror(errno));
    close(fd);
    return -1;
  }
  if (fstat(fd, &st) == 0) m->ino = st.st_ino;
  m->fd = fd;
  m->base = p;
  m->size = size;
  m->writable = true;
  return 0;
}

int mv_ipc_video_create(struct mv_ipc_map* m, const char* prefix, int ch, uint64_t epoch,
                        mode_t mode, char* err, size_t errlen) {
  char name[sizeof(m->name)];
  if (ch < 1 || ch > MV_IPC_VIDEO_CHANNELS || mv_ipc_name(name, sizeof(name), prefix, ch) < 0) {
    snprintf(err, errlen, "共有メモリの名前を作れません（prefix=%s、系統 %d）", prefix ? prefix : "", ch);
    return -1;
  }
  const size_t size = mv_ipc_video_total_size();
  if (create_common(m, name, size, mode, k_magic_video, err, errlen) < 0) return -1;
  struct mv_ipc_video_header* h = mv_ipc_vh(m);
  /* 初期化中であることを先に示す（読み手は epoch=0 の間は読まない） */
  atomic_store_explicit(&h->epoch, 0, memory_order_release);
  atomic_thread_fence(memory_order_seq_cst);
  memcpy(h->magic, k_magic_video, 8);
  h->version = MV_IPC_VERSION;
  h->header_size = MV_IPC_PAGE;
  h->total_size = size;
  h->slot_count = MV_IPC_VIDEO_SLOTS;
  h->slot_capacity = MV_IPC_VIDEO_MAX_BYTES;
  h->slots_offset = video_slots_offset();
  h->data_offset = video_data_offset();
  h->data_stride = video_data_stride();
  h->channel = (uint32_t)ch;
  for (uint32_t i = 0; i < MV_IPC_VIDEO_SLOTS; i++) {
    struct mv_ipc_video_slot* s = mv_ipc_vslot(h, i);
    atomic_store_explicit(&s->lock, 0, memory_order_relaxed);
    s->seq = 0;
    s->channel = (uint8_t)ch;
    s->data_offset = h->data_offset + (uint64_t)i * h->data_stride;
  }
  atomic_store_explicit(&h->latest_seq, 0, memory_order_relaxed);
  atomic_store_explicit(&h->producer_pid, (int32_t)getpid(), memory_order_relaxed);
  atomic_store_explicit(&h->heartbeat_mono_ns, mono_ns(), memory_order_relaxed);
  atomic_store_explicit(&h->sig, MV_IPC_SIG_NONE, memory_order_relaxed);
  atomic_store_explicit(&h->meta_lock, 0, memory_order_relaxed);
  memset(&h->fmt, 0, sizeof(h->fmt));
  memset(h->sdp_name, 0, sizeof(h->sdp_name));
  memset(h->reason, 0, sizeof(h->reason));
  atomic_store_explicit(&h->ch_state, MV_IPC_CH_UNCONFIGURED, memory_order_relaxed);
  atomic_store_explicit(&h->epoch, epoch ? epoch : 1, memory_order_release);
  return 0;
}

int mv_ipc_audio_create(struct mv_ipc_map* m, const char* prefix, uint64_t epoch, mode_t mode,
                        char* err, size_t errlen) {
  char name[sizeof(m->name)];
  if (mv_ipc_name(name, sizeof(name), prefix, 0) < 0) {
    snprintf(err, errlen, "共有メモリの名前を作れません（prefix=%s）", prefix ? prefix : "");
    return -1;
  }
  const size_t size = mv_ipc_audio_total_size();
  if (create_common(m, name, size, mode, k_magic_audio, err, errlen) < 0) return -1;
  struct mv_ipc_audio_header* h = mv_ipc_ah(m);
  atomic_store_explicit(&h->epoch, 0, memory_order_release);
  atomic_thread_fence(memory_order_seq_cst);
  memcpy(h->magic, k_magic_audio, 8);
  h->version = MV_IPC_VERSION;
  h->header_size = MV_IPC_PAGE;
  h->total_size = size;
  h->slot_count = MV_IPC_AUDIO_SLOTS;
  h->slot_size = (uint32_t)sizeof(struct mv_ipc_audio_slot);
  h->slots_offset = MV_IPC_PAGE;
  h->max_frames = MV_IPC_AUDIO_MAX_FRAMES;
  h->max_channels = MV_IPC_AUDIO_MAX_CH;
  for (uint32_t i = 0; i < MV_IPC_AUDIO_SLOTS; i++) {
    struct mv_ipc_audio_slot* s = mv_ipc_aslot(h, i);
    atomic_store_explicit(&s->lock, 0, memory_order_relaxed);
    s->seq = 0;
  }
  atomic_store_explicit(&h->latest_seq, 0, memory_order_relaxed);
  atomic_store_explicit(&h->producer_pid, (int32_t)getpid(), memory_order_relaxed);
  atomic_store_explicit(&h->heartbeat_mono_ns, mono_ns(), memory_order_relaxed);
  atomic_store_explicit(&h->sig, MV_IPC_SIG_NONE, memory_order_relaxed);
  atomic_store_explicit(&h->meta_lock, 0, memory_order_relaxed);
  memset(&h->fmt, 0, sizeof(h->fmt));
  memset(h->sdp_name, 0, sizeof(h->sdp_name));
  memset(h->reason, 0, sizeof(h->reason));
  atomic_store_explicit(&h->ch_state, MV_IPC_CH_UNCONFIGURED, memory_order_relaxed);
  atomic_store_explicit(&h->epoch, epoch ? epoch : 1, memory_order_release);
  return 0;
}

void mv_ipc_close(struct mv_ipc_map* m, bool unlink_object) {
  if (!m) return;
  if (m->base && m->base != MAP_FAILED) munmap(m->base, m->size);
  if (m->fd >= 0) close(m->fd);
  if (unlink_object && m->writable && m->name[0]) shm_unlink(m->name);
  m->base = NULL;
  m->fd = -1;
}

/* ------------------------------------------------------------------------- */
/* 書き込み                                                                    */
/* ------------------------------------------------------------------------- */
void* mv_ipc_video_begin(struct mv_ipc_map* m, uint64_t seq) {
  struct mv_ipc_video_header* h = mv_ipc_vh(m);
  struct mv_ipc_video_slot* s = mv_ipc_vslot(h, (uint32_t)(seq % h->slot_count));
  atomic_store_explicit(&s->lock, (seq << 1) | 1u, memory_order_relaxed);
  /* lock の「書き込み中」が、以降の画素の書き込みより先に見えるようにする */
  atomic_thread_fence(memory_order_release);
  return (uint8_t*)m->base + s->data_offset;
}

void mv_ipc_video_commit(struct mv_ipc_map* m, const struct mv_ipc_video_slot* meta) {
  struct mv_ipc_video_header* h = mv_ipc_vh(m);
  const uint64_t seq = meta->seq;
  struct mv_ipc_video_slot* s = mv_ipc_vslot(h, (uint32_t)(seq % h->slot_count));
  s->seq = seq;
  s->arrival_mono_ns = meta->arrival_mono_ns;
  s->arrival_real_ns = meta->arrival_real_ns;
  s->receive_tai_ns = meta->receive_tai_ns;
  s->rtp_timestamp = meta->rtp_timestamp;
  s->second_field = meta->second_field;
  s->complete = meta->complete;
  s->channel = (uint8_t)h->channel;
  s->pkts_total = meta->pkts_total;
  s->pkts_leg[0] = meta->pkts_leg[0];
  s->pkts_leg[1] = meta->pkts_leg[1];
  s->fmt = meta->fmt;
  atomic_store_explicit(&s->lock, seq << 1, memory_order_release);
  atomic_store_explicit(&h->latest_seq, seq, memory_order_release);
}

void mv_ipc_audio_publish(struct mv_ipc_map* m, const struct mv_ipc_audio_slot* b) {
  struct mv_ipc_audio_header* h = mv_ipc_ah(m);
  const uint64_t seq = b->seq;
  struct mv_ipc_audio_slot* s = mv_ipc_aslot(h, (uint32_t)(seq % h->slot_count));
  uint32_t frames = b->frames > MV_IPC_AUDIO_MAX_FRAMES ? MV_IPC_AUDIO_MAX_FRAMES : b->frames;
  uint32_t ch = b->channels > MV_IPC_AUDIO_MAX_CH ? MV_IPC_AUDIO_MAX_CH : b->channels;
  atomic_store_explicit(&s->lock, (seq << 1) | 1u, memory_order_relaxed);
  atomic_thread_fence(memory_order_release);
  s->seq = seq;
  s->arrival_mono_ns = b->arrival_mono_ns;
  s->arrival_real_ns = b->arrival_real_ns;
  s->rtp_timestamp = b->rtp_timestamp;
  s->frames = frames;
  s->channels = ch;
  s->sample_rate = b->sample_rate;
  s->complete = b->complete;
  memcpy(s->samples, b->samples, (size_t)frames * ch * sizeof(int32_t));
  atomic_store_explicit(&s->lock, seq << 1, memory_order_release);
  atomic_store_explicit(&h->latest_seq, seq, memory_order_release);
}

/* meta_lock で守る部分の書き換え（書き手は監視スレッドだけ） */
#define META_BEGIN(h)                                                          \
  const uint64_t ml_ = atomic_load_explicit(&(h)->meta_lock, memory_order_relaxed); \
  atomic_store_explicit(&(h)->meta_lock, ml_ + 1, memory_order_relaxed);        \
  atomic_thread_fence(memory_order_release)
#define META_END(h) atomic_store_explicit(&(h)->meta_lock, ml_ + 2, memory_order_release)

static void copy_text(char* dst, size_t n, const char* src) {
  if (!src) src = "";
  size_t l = strlen(src);
  if (l >= n) {
    l = n - 1;
    /* UTF-8 の途中で切らない */
    while (l > 0 && ((unsigned char)src[l] & 0xC0) == 0x80) l--;
  }
  memcpy(dst, src, l);
  memset(dst + l, 0, n - l);
}

void mv_ipc_video_set_state(struct mv_ipc_map* m, enum mv_ipc_ch_state st,
                            const struct mv_ipc_format* fmt, const char* sdp_name,
                            const char* reason) {
  struct mv_ipc_video_header* h = mv_ipc_vh(m);
  META_BEGIN(h);
  if (fmt)
    h->fmt = *fmt;
  else
    memset(&h->fmt, 0, sizeof(h->fmt));
  copy_text(h->sdp_name, sizeof(h->sdp_name), sdp_name);
  copy_text(h->reason, sizeof(h->reason), reason);
  META_END(h);
  atomic_store_explicit(&h->ch_state, (uint32_t)st, memory_order_release);
  if (st != MV_IPC_CH_ACTIVE) atomic_store_explicit(&h->sig, MV_IPC_SIG_NONE, memory_order_release);
}

void mv_ipc_audio_set_state(struct mv_ipc_map* m, enum mv_ipc_ch_state st,
                            const struct mv_ipc_audio_format* fmt, const char* sdp_name,
                            const char* reason) {
  struct mv_ipc_audio_header* h = mv_ipc_ah(m);
  META_BEGIN(h);
  if (fmt)
    h->fmt = *fmt;
  else
    memset(&h->fmt, 0, sizeof(h->fmt));
  copy_text(h->sdp_name, sizeof(h->sdp_name), sdp_name);
  copy_text(h->reason, sizeof(h->reason), reason);
  META_END(h);
  atomic_store_explicit(&h->ch_state, (uint32_t)st, memory_order_release);
  if (st != MV_IPC_CH_ACTIVE) atomic_store_explicit(&h->sig, MV_IPC_SIG_NONE, memory_order_release);
}

/* 映像と音声のヘッダは、sig・heartbeat・pid の位置が違うため別々に扱う */
static bool is_video(const struct mv_ipc_map* m) {
  return !memcmp(((const struct mv_ipc_video_header*)m->base)->magic, k_magic_video, 8);
}

void mv_ipc_set_sig(struct mv_ipc_map* m, enum mv_ipc_sig sig) {
  if (!m || !m->base) return;
  if (is_video(m))
    atomic_store_explicit(&mv_ipc_vh(m)->sig, (uint32_t)sig, memory_order_release);
  else
    atomic_store_explicit(&mv_ipc_ah(m)->sig, (uint32_t)sig, memory_order_release);
}

void mv_ipc_heartbeat(struct mv_ipc_map* m, uint64_t now) {
  if (!m || !m->base) return;
  if (is_video(m))
    atomic_store_explicit(&mv_ipc_vh(m)->heartbeat_mono_ns, now, memory_order_release);
  else
    atomic_store_explicit(&mv_ipc_ah(m)->heartbeat_mono_ns, now, memory_order_release);
}

void mv_ipc_mark_stopped(struct mv_ipc_map* m) {
  if (!m || !m->base) return;
  if (is_video(m)) {
    atomic_store_explicit(&mv_ipc_vh(m)->heartbeat_mono_ns, 0, memory_order_release);
    atomic_store_explicit(&mv_ipc_vh(m)->producer_pid, 0, memory_order_release);
  } else {
    atomic_store_explicit(&mv_ipc_ah(m)->heartbeat_mono_ns, 0, memory_order_release);
    atomic_store_explicit(&mv_ipc_ah(m)->producer_pid, 0, memory_order_release);
  }
}

/* ------------------------------------------------------------------------- */
/* 読み手                                                                      */
/* ------------------------------------------------------------------------- */
int mv_ipc_open_reader(struct mv_ipc_map* m, const char* prefix, int ch, char* err,
                       size_t errlen) {
  memset(m, 0, sizeof(*m));
  m->fd = -1;
  if (mv_ipc_name(m->name, sizeof(m->name), prefix, ch) < 0) {
    snprintf(err, errlen, "共有メモリの名前を作れません（prefix=%s、系統 %d）", prefix ? prefix : "", ch);
    return -1;
  }
  const int fd = shm_open(m->name, O_RDONLY, 0);
  if (fd < 0) {
    snprintf(err, errlen, "%s を開けません: %s", m->name, strerror(errno));
    return -1;
  }
  struct stat st;
  const size_t want = ch ? mv_ipc_video_total_size() : mv_ipc_audio_total_size();
  if (fstat(fd, &st) < 0 || (size_t)st.st_size != want) {
    snprintf(err, errlen, "%s の大きさが想定と違う（%lld、想定 %zu。受信部と版が違う可能性）", m->name,
             (long long)st.st_size, want);
    close(fd);
    return -1;
  }
  void* p = mmap(NULL, want, PROT_READ, MAP_SHARED, fd, 0);
  if (p == MAP_FAILED) {
    snprintf(err, errlen, "mmap(%s) に失敗: %s", m->name, strerror(errno));
    close(fd);
    return -1;
  }
  const struct mv_ipc_video_header* h = p;
  const char* magic = ch ? k_magic_video : k_magic_audio;
  bool ok = !memcmp(h->magic, magic, 8) && h->version == MV_IPC_VERSION &&
            h->header_size == MV_IPC_PAGE && h->total_size == want;
  if (ok && ch) {
    ok = h->channel == (uint32_t)ch && h->slot_count == MV_IPC_VIDEO_SLOTS &&
         h->slots_offset == video_slots_offset() && h->data_offset == video_data_offset() &&
         h->data_stride == video_data_stride();
  } else if (ok) {
    const struct mv_ipc_audio_header* a = p;
    ok = a->slot_count == MV_IPC_AUDIO_SLOTS && a->slot_size == sizeof(struct mv_ipc_audio_slot) &&
         a->slots_offset == MV_IPC_PAGE;
  }
  if (!ok) {
    snprintf(err, errlen, "%s の見出し（magic・版・配置）が想定と違う（受信部の初期化中、または版違い）",
             m->name);
    munmap(p, want);
    close(fd);
    return -1;
  }
  m->ino = st.st_ino;
  m->fd = fd;
  m->base = p;
  m->size = want;
  m->writable = false;
  return 0;
}

int mv_ipc_reader_replaced(const struct mv_ipc_map* m) {
  const int fd = shm_open(m->name, O_RDONLY, 0);
  if (fd < 0) return 1;
  struct stat st;
  const int r = (fstat(fd, &st) < 0 || st.st_ino != m->ino) ? 1 : 0;
  close(fd);
  return r;
}

int mv_ipc_video_read(const struct mv_ipc_video_header* h, uint64_t seq,
                      struct mv_ipc_video_slot* out, const uint8_t** data) {
  if (!seq) return -1;
  const struct mv_ipc_video_slot* s = mv_ipc_vslot(h, (uint32_t)(seq % h->slot_count));
  const uint64_t l1 = atomic_load_explicit(&s->lock, memory_order_acquire);
  if (l1 != (seq << 1)) return -1;
  atomic_store_explicit(&out->lock, l1, memory_order_relaxed);
  out->seq = s->seq;
  out->arrival_mono_ns = s->arrival_mono_ns;
  out->arrival_real_ns = s->arrival_real_ns;
  out->receive_tai_ns = s->receive_tai_ns;
  out->rtp_timestamp = s->rtp_timestamp;
  out->second_field = s->second_field;
  out->complete = s->complete;
  out->channel = s->channel;
  out->pkts_total = s->pkts_total;
  out->pkts_leg[0] = s->pkts_leg[0];
  out->pkts_leg[1] = s->pkts_leg[1];
  out->fmt = s->fmt;
  out->data_offset = s->data_offset;
  atomic_thread_fence(memory_order_acquire);
  const uint64_t l2 = atomic_load_explicit(&s->lock, memory_order_relaxed);
  if (l2 != l1 || out->seq != seq) return -1;
  /* 画素が共有メモリの範囲に収まっていること（書き手の誤りで範囲外を読まない） */
  if (out->data_offset < h->data_offset || out->fmt.data_size > h->slot_capacity ||
      out->data_offset + out->fmt.data_size > h->total_size)
    return -1;
  if (data) *data = (const uint8_t*)h + out->data_offset;
  return 0;
}

bool mv_ipc_video_still_valid(const struct mv_ipc_video_header* h, uint64_t seq) {
  const struct mv_ipc_video_slot* s = mv_ipc_vslot(h, (uint32_t)(seq % h->slot_count));
  atomic_thread_fence(memory_order_acquire);
  return atomic_load_explicit(&s->lock, memory_order_relaxed) == (seq << 1);
}

int mv_ipc_audio_read(const struct mv_ipc_audio_header* h, uint64_t seq,
                      struct mv_ipc_audio_slot* out) {
  if (!seq) return -1;
  const struct mv_ipc_audio_slot* s = mv_ipc_aslot(h, (uint32_t)(seq % h->slot_count));
  const uint64_t l1 = atomic_load_explicit(&s->lock, memory_order_acquire);
  if (l1 != (seq << 1)) return -1;
  out->seq = s->seq;
  out->arrival_mono_ns = s->arrival_mono_ns;
  out->arrival_real_ns = s->arrival_real_ns;
  out->rtp_timestamp = s->rtp_timestamp;
  out->frames = s->frames > MV_IPC_AUDIO_MAX_FRAMES ? MV_IPC_AUDIO_MAX_FRAMES : s->frames;
  out->channels = s->channels > MV_IPC_AUDIO_MAX_CH ? MV_IPC_AUDIO_MAX_CH : s->channels;
  out->sample_rate = s->sample_rate;
  out->complete = s->complete;
  memcpy(out->samples, s->samples, (size_t)out->frames * out->channels * sizeof(int32_t));
  atomic_thread_fence(memory_order_acquire);
  const uint64_t l2 = atomic_load_explicit(&s->lock, memory_order_relaxed);
  if (l2 != l1 || out->seq != seq) return -1;
  atomic_store_explicit(&out->lock, l1, memory_order_relaxed);
  return 0;
}

int mv_ipc_video_read_state(const struct mv_ipc_video_header* h, struct mv_ipc_format* fmt,
                            char* sdp_name, size_t sdp_len, char* reason, size_t reason_len) {
  for (int tries = 0; tries < 100; tries++) {
    const uint64_t l1 = atomic_load_explicit(&h->meta_lock, memory_order_acquire);
    if (l1 & 1u) {
      sched_yield();
      continue;
    }
    if (fmt) *fmt = h->fmt;
    if (sdp_name && sdp_len) {
      memcpy(sdp_name, h->sdp_name, sdp_len < sizeof(h->sdp_name) ? sdp_len : sizeof(h->sdp_name));
      sdp_name[sdp_len - 1] = '\0';
    }
    if (reason && reason_len) {
      memcpy(reason, h->reason, reason_len < sizeof(h->reason) ? reason_len : sizeof(h->reason));
      reason[reason_len - 1] = '\0';
    }
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&h->meta_lock, memory_order_relaxed) == l1) return 0;
  }
  return -1;
}

/* ------------------------------------------------------------------------- */
const char* mv_ipc_ch_state_key(uint32_t st) {
  switch (st) {
    case MV_IPC_CH_UNCONFIGURED:
      return "unconfigured";
    case MV_IPC_CH_DISABLED:
      return "disabled";
    case MV_IPC_CH_REJECTED:
      return "rejected";
    case MV_IPC_CH_FAILED:
      return "failed";
    case MV_IPC_CH_ACTIVE:
      return "active";
  }
  return "unknown";
}

const char* mv_ipc_ch_state_ja(uint32_t st) {
  switch (st) {
    case MV_IPC_CH_UNCONFIGURED:
      return "未設定";
    case MV_IPC_CH_DISABLED:
      return "Leave"; /* 画面の表示名（FR-GUI-11、FR-CMP-11） */
    case MV_IPC_CH_REJECTED:
      return "SDP 拒否";
    case MV_IPC_CH_FAILED:
      return "受信開始の失敗";
    case MV_IPC_CH_ACTIVE:
      return "有効";
  }
  return "不明";
}

const char* mv_ipc_sig_key(uint32_t s) {
  switch (s) {
    case MV_IPC_SIG_NONE:
      return "none";
    case MV_IPC_SIG_WAITING:
      return "waiting";
    case MV_IPC_SIG_RECEIVING:
      return "receiving";
    case MV_IPC_SIG_NO_SIGNAL:
      return "no_signal";
    case MV_IPC_SIG_MISMATCH:
      return "mismatch";
  }
  return "unknown";
}

const char* mv_ipc_sig_ja(uint32_t s) {
  switch (s) {
    case MV_IPC_SIG_NONE:
      return "判定なし";
    case MV_IPC_SIG_WAITING:
      return "判定待ち";
    case MV_IPC_SIG_RECEIVING:
      return "受信中";
    case MV_IPC_SIG_NO_SIGNAL:
      return "信号なし";
    case MV_IPC_SIG_MISMATCH:
      return "受信異常（形式不一致）";
  }
  return "不明";
}
