/* [E1] proxy round starts shared with the gNB on the same host (sn-gnb) through POSIX shared memory.
 * Identical copies: src/oai common/utils/ntn_round_shm.h (gNB, reader) and proxy-v3 src/ntn_round_shm.h (writer).
 *
 * Env NTN_ROUND_SHM = path of the shared file (e.g. /dev/shm/ntn_round_ring), read by both processes; unset or empty: off.
 * The proxy (writer, ntn_p4_round: one call per round, at the round start, before the slot indication is sent) writes one entry
 * per round into a ring of NTN_RSHM_N entries: sfn_slot of the round, its local round counter, the armed epoch (coordinator
 * epoch_ns, 0 before the first arm) and W = CLOCK_MONOTONIC ns at the round start. CLOCK_MONOTONIC is one clock per host, so the
 * gNB compares W directly with its own CLOCK_MONOTONIC arrival times (no delay D). Per-entry seqlock: seq odd while the entry is
 * written; head = number of entries written (entry i is at e[i % N]). A reader copies an entry and accepts it if seq was even
 * and unchanged around the copy. Single writer. The file is created (and sized) by the writer; a reader maps it read-only and
 * checks magic/version/n; if it is absent the reader retries at most every 100 ms. */
#ifndef NTN_ROUND_SHM_H
#define NTN_ROUND_SHM_H

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <time.h>

#define NTN_RSHM_MAGIC 0x444e5252u /* "RRND" */
#define NTN_RSHM_VERSION 1u
#define NTN_RSHM_N 1024

typedef struct {
  volatile uint32_t seq;
  uint16_t sfn_slot; /* NFAPI sfn_slot: sfn << 6 | slot */
  uint16_t pad;
  int64_t round;     /* writer's round counter */
  int64_t epoch;     /* armed epoch_ns, 0 if none */
  int64_t w_mono_ns; /* round start, CLOCK_MONOTONIC */
} ntn_rshm_ent_t;

typedef struct {
  uint32_t magic, version, n, pad;
  volatile uint64_t head;
  ntn_rshm_ent_t e[NTN_RSHM_N];
} ntn_rshm_t;

static inline int64_t ntn_rshm_mono_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* writer: create/size/map the file; NULL on error */
static inline ntn_rshm_t *ntn_rshm_create(const char *path)
{
  const int fd = open(path, O_RDWR | O_CREAT, 0644);
  if (fd < 0)
    return NULL;
  if (ftruncate(fd, sizeof(ntn_rshm_t)) != 0) {
    close(fd);
    return NULL;
  }
  void *p = mmap(NULL, sizeof(ntn_rshm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED)
    return NULL;
  ntn_rshm_t *r = (ntn_rshm_t *)p;
  memset(r, 0, sizeof(*r)); /* a new writer starts a new ring (readers see head restart; entries are matched by time) */
  r->version = NTN_RSHM_VERSION;
  r->n = NTN_RSHM_N;
  __atomic_store_n(&r->magic, NTN_RSHM_MAGIC, __ATOMIC_RELEASE);
  return r;
}

static inline void ntn_rshm_write(ntn_rshm_t *r, uint16_t sfn_slot, int64_t round, int64_t epoch, int64_t w_mono_ns)
{
  const uint64_t h = r->head;
  ntn_rshm_ent_t *e = &r->e[h % NTN_RSHM_N];
  __atomic_store_n(&e->seq, e->seq + 1, __ATOMIC_RELAXED); /* odd */
  __atomic_thread_fence(__ATOMIC_RELEASE);
  e->sfn_slot = sfn_slot;
  e->round = round;
  e->epoch = epoch;
  e->w_mono_ns = w_mono_ns;
  __atomic_thread_fence(__ATOMIC_RELEASE);
  __atomic_store_n(&e->seq, e->seq + 1, __ATOMIC_RELEASE); /* even */
  __atomic_store_n(&r->head, h + 1, __ATOMIC_RELEASE);
}

/* reader: map read-only; NULL if absent or not (yet) valid */
static inline const ntn_rshm_t *ntn_rshm_open(const char *path)
{
  const int fd = open(path, O_RDONLY);
  if (fd < 0)
    return NULL;
  void *p = mmap(NULL, sizeof(ntn_rshm_t), PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED)
    return NULL;
  const ntn_rshm_t *r = (const ntn_rshm_t *)p;
  if (__atomic_load_n(&r->magic, __ATOMIC_ACQUIRE) != NTN_RSHM_MAGIC || r->version != NTN_RSHM_VERSION || r->n != NTN_RSHM_N) {
    munmap(p, sizeof(ntn_rshm_t));
    return NULL;
  }
  return r;
}

/* consistent copy of entry i (absolute index); false if torn (retry) or overwritten */
static inline bool ntn_rshm_read(const ntn_rshm_t *r, uint64_t i, ntn_rshm_ent_t *out)
{
  const ntn_rshm_ent_t *e = &r->e[i % NTN_RSHM_N];
  for (int tries = 0; tries < 4; tries++) {
    const uint32_t s1 = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
    if (s1 & 1)
      continue;
    out->sfn_slot = e->sfn_slot;
    out->round = e->round;
    out->epoch = e->epoch;
    out->w_mono_ns = e->w_mono_ns;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&e->seq, __ATOMIC_RELAXED) == s1) {
      out->seq = s1;
      return __atomic_load_n(&r->head, __ATOMIC_ACQUIRE) <= i + NTN_RSHM_N; /* not overwritten meanwhile */
    }
  }
  return false;
}

/* the round containing t: the newest entry with W <= t whose successor entry (written, W > t) exists. 1: found (*cur, *nxt);
 * 0: the round of t has not ended yet (*cur = the newest entry, to detect a stalled writer; *nxt untouched); -1: t is older than
 * the ring, the ring is empty, or an entry was torn */
static inline int ntn_rshm_round_of(const ntn_rshm_t *r, int64_t t, ntn_rshm_ent_t *cur, ntn_rshm_ent_t *nxt)
{
  const uint64_t h = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
  if (h == 0)
    return -1;
  const uint64_t lo = h > NTN_RSHM_N - 8 ? h - (NTN_RSHM_N - 8) : 0; /* keep clear of the entry being written */
  ntn_rshm_ent_t b, a;
  if (!ntn_rshm_read(r, h - 1, &b))
    return -1;
  if (b.w_mono_ns <= t) {
    *cur = b;
    return 0; /* the newest round started before t: not ended yet */
  }
  for (uint64_t i = h - 1; i > lo; i--) { /* b = entry i, a = entry i - 1 */
    if (!ntn_rshm_read(r, i - 1, &a))
      return -1;
    if (a.w_mono_ns <= t) {
      *cur = a;
      *nxt = b;
      return 1;
    }
    b = a;
  }
  return -1;
}

#endif
