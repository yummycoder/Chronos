/*
 * chronos-sn-v2 (campaign chronos-sn-default-v2): satellite trace state, experiment epoch and the shared
 * user-plane admission gate (protocol v2 section 3). Header-only so that the RFsim library (delay) and the
 * softmodems (gate) share one implementation.
 *
 * Control file (env NTN_EXP_CTL, default /tmp/ntn_exp.conf), "key=value" lines, re-read when its mtime changes:
 *   epoch_ns=<CLOCK_REALTIME ns of experiment t=0>     (absent: no experiment, trace state 0, gate admits)
 *   rep=<01..>          two-digit repetition used in the PDR hash key
 *   trace=<path>        SatLink JSON (time [s], delay_ms, pdr, link_available)
 *   gate_log=<path>     per-datagram decision log of this process (CSV), optional
 * Trace semantics: left-closed, right-open state intervals [time_i, time_i+1); t < 0 (warm-up) uses state 0;
 * the last entry holds until the end of the window (and after it).
 * Gate: one decision per inner IPv4 datagram, numbered n = 0,1,... from t = 0 (warm-up datagrams are counted
 * separately and always admitted under state 0, which must be healthy). Drop if !link_available or pdr == 0;
 * admit if pdr == 1; else admit iff U / 2^64 < pdr, U = first 8 bytes (big endian) of
 * SHA-256("chronos-sn-default-v2/<rep>/<dir>/<n>").
 */
#ifndef NTN_TRACE_H
#define NTN_TRACE_H

#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#define NTN_CAMPAIGN_ID "chronos-sn-default-v2"
#define NTN_TRACE_MAX 256

typedef struct {
  double time_s, delay_ms, pdr;
  bool avail;
} ntn_trace_entry_t;

typedef struct {
  int n;
  ntn_trace_entry_t e[NTN_TRACE_MAX];
  char path[256];
  char sha256[65];
  /* control */
  bool have_epoch;
  int64_t epoch_ns;
  char rep[8];
  char gate_log[256];
  time_t ctl_mtime;
  long ctl_mtime_ns;
  int64_t last_check_ns;
} ntn_trace_t;

/* ---------------- SHA-256 (FIPS 180-4), small and self-contained ---------------- */
typedef struct {
  uint32_t h[8];
  uint64_t len;
  uint8_t buf[64];
  size_t blen;
} ntn_sha256_t;

static inline uint32_t ntn_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static inline void ntn_sha256_block(ntn_sha256_t *s, const uint8_t *p)
{
  static const uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
      0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
      0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
      0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ntn_ror(w[i - 15], 7) ^ ntn_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ntn_ror(w[i - 2], 17) ^ ntn_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t S1 = ntn_ror(e, 6) ^ ntn_ror(e, 11) ^ ntn_ror(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = h + S1 + ch + k[i] + w[i];
    uint32_t S0 = ntn_ror(a, 2) ^ ntn_ror(a, 13) ^ ntn_ror(a, 22);
    uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + mj;
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static inline void ntn_sha256_init(ntn_sha256_t *s)
{
  static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  memcpy(s->h, iv, sizeof(iv));
  s->len = 0;
  s->blen = 0;
}

static inline void ntn_sha256_update(ntn_sha256_t *s, const void *data, size_t n)
{
  const uint8_t *p = (const uint8_t *)data;
  s->len += n;
  while (n > 0) {
    size_t c = 64 - s->blen < n ? 64 - s->blen : n;
    memcpy(s->buf + s->blen, p, c);
    s->blen += c;
    p += c;
    n -= c;
    if (s->blen == 64) {
      ntn_sha256_block(s, s->buf);
      s->blen = 0;
    }
  }
}

static inline void ntn_sha256_final(ntn_sha256_t *s, uint8_t out[32])
{
  uint64_t bits = s->len * 8;
  uint8_t pad = 0x80;
  ntn_sha256_update(s, &pad, 1);
  uint8_t z = 0;
  while (s->blen != 56)
    ntn_sha256_update(s, &z, 1);
  uint8_t l[8];
  for (int i = 0; i < 8; i++)
    l[i] = (uint8_t)(bits >> (56 - 8 * i));
  ntn_sha256_update(s, l, 8);
  for (int i = 0; i < 8; i++) {
    out[4 * i] = s->h[i] >> 24;
    out[4 * i + 1] = s->h[i] >> 16;
    out[4 * i + 2] = s->h[i] >> 8;
    out[4 * i + 3] = s->h[i];
  }
}

/* ---------------- clock ---------------- */
static inline int64_t ntn_now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ---------------- trace ---------------- */
/* minimal parser for the SatLink JSON array: looks for "time", "delay_ms", "pdr", "link_available" per object */
static inline int ntn_trace_load(ntn_trace_t *t, const char *path)
{
  FILE *f = fopen(path, "rb");
  if (!f)
    return -1;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  char *b = (char *)malloc(sz + 1);
  if (!b || fread(b, 1, sz, f) != (size_t)sz) {
    fclose(f);
    free(b);
    return -1;
  }
  fclose(f);
  b[sz] = 0;
  ntn_sha256_t h;
  uint8_t d[32];
  ntn_sha256_init(&h);
  ntn_sha256_update(&h, b, sz);
  ntn_sha256_final(&h, d);
  for (int i = 0; i < 32; i++)
    sprintf(t->sha256 + 2 * i, "%02x", d[i]);
  t->n = 0;
  int depth = 0;
  ntn_trace_entry_t cur = {0};
  int have = 0;
  for (char *p = b; *p; p++) {
    if (*p == '{') {
      if (++depth == 1) {
        memset(&cur, 0, sizeof(cur));
        cur.avail = true;
        have = 0;
      }
    } else if (*p == '}') {
      if (--depth == 0 && (have & 7) == 7 && t->n < NTN_TRACE_MAX)
        t->e[t->n++] = cur;
    } else if (*p == '"' && depth == 1) {
      char *q = strchr(p + 1, '"');
      if (!q)
        break;
      size_t kl = q - p - 1;
      char *v = strchr(q, ':');
      if (!v)
        break;
      v++;
      while (*v == ' ' || *v == '\t' || *v == '\n' || *v == '\r')
        v++;
      if (kl == 4 && !strncmp(p + 1, "time", 4)) {
        cur.time_s = strtod(v, NULL);
        have |= 1;
      } else if (kl == 8 && !strncmp(p + 1, "delay_ms", 8)) {
        cur.delay_ms = strtod(v, NULL);
        have |= 2;
      } else if (kl == 3 && !strncmp(p + 1, "pdr", 3)) {
        cur.pdr = strtod(v, NULL);
        have |= 4;
      } else if (kl == 14 && !strncmp(p + 1, "link_available", 14)) {
        cur.avail = !strncmp(v, "true", 4);
      }
      p = q; /* continue after the key */
    }
  }
  free(b);
  snprintf(t->path, sizeof(t->path), "%s", path);
  return t->n > 0 ? 0 : -1;
}

/* re-read the control file if it changed (checked at most every 20 ms); returns true if the experiment changed */
static inline bool ntn_ctl_poll(ntn_trace_t *t, int64_t now_ns)
{
  if (now_ns - t->last_check_ns < 20000000LL && t->last_check_ns)
    return false;
  t->last_check_ns = now_ns;
  const char *cp = getenv("NTN_EXP_CTL");
  if (!cp)
    cp = "/tmp/ntn_exp.conf";
  struct stat st;
  if (stat(cp, &st) != 0) {
    bool changed = t->have_epoch;
    t->have_epoch = false;
    t->ctl_mtime = 0;
    return changed;
  }
  if (st.st_mtim.tv_sec == t->ctl_mtime && st.st_mtim.tv_nsec == t->ctl_mtime_ns)
    return false;
  t->ctl_mtime = st.st_mtim.tv_sec;
  t->ctl_mtime_ns = st.st_mtim.tv_nsec;
  FILE *f = fopen(cp, "r");
  if (!f)
    return false;
  char line[512], trace[256] = "";
  bool have_epoch = false;
  int64_t epoch = 0;
  char rep[8] = "00", glog[256] = "";
  while (fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (!strncmp(line, "epoch_ns=", 9)) {
      epoch = strtoll(line + 9, NULL, 10);
      have_epoch = true;
    } else if (!strncmp(line, "rep=", 4))
      snprintf(rep, sizeof(rep), "%s", line + 4);
    else if (!strncmp(line, "trace=", 6))
      snprintf(trace, sizeof(trace), "%s", line + 6);
    else if (!strncmp(line, "gate_log=", 9))
      snprintf(glog, sizeof(glog), "%s", line + 9);
  }
  fclose(f);
  if (trace[0] && strcmp(trace, t->path) != 0)
    ntn_trace_load(t, trace);
  t->have_epoch = have_epoch && t->n > 0;
  t->epoch_ns = epoch;
  snprintf(t->rep, sizeof(t->rep), "%s", rep);
  snprintf(t->gate_log, sizeof(t->gate_log), "%s", glog);
  return true;
}

/* index of the trace state at experiment time t (ns since epoch); t < 0 -> 0; beyond the last -> last */
static inline int ntn_trace_state(const ntn_trace_t *t, int64_t t_ns)
{
  if (t->n <= 0 || t_ns < 0)
    return 0;
  int i = 0;
  /* left-closed, right-open: state i holds for time_i <= t < time_{i+1}; compare in ns to avoid float drift */
  while (i + 1 < t->n && t_ns >= (int64_t)llround(t->e[i + 1].time_s * 1e9))
    i++;
  return i;
}

/* effective one-way delay at experiment time t: the trace value, approached from the previous state's value at a bounded
 * slew rate (env NTN_DELAY_SLEW_MS_PER_S, default 5 ms/s; 0 = instantaneous). A deterministic function of t, so both radio
 * ends (and the UE TA) follow the same trajectory. Rationale: an instantaneous change of thousands of samples (the +0.48 ms
 * satellite switch at 9.04571 s) breaks the RFsim/OAI UE data path; with 5 ms/s it completes in ~96 ms. */
static inline double ntn_trace_delay_eff_ms(const ntn_trace_t *t, int64_t t_ns)
{
  static double slew = -1;
  if (slew < 0) {
    const char *e = getenv("NTN_DELAY_SLEW_MS_PER_S");
    slew = e ? atof(e) : 5.0;
  }
  const int i = ntn_trace_state(t, t_ns);
  if (i == 0 || t_ns < 0 || slew <= 0)
    return t->e[i].delay_ms;
  const double prev = t->e[i - 1].delay_ms, tgt = t->e[i].delay_ms;
  const double since_s = (t_ns - (int64_t)llround(t->e[i].time_s * 1e9)) / 1e9;
  const double maxd = slew * since_s;
  const double d = tgt - prev;
  return prev + (d > maxd ? maxd : d < -maxd ? -maxd : d);
}

/* stateful rate limiter for every delay change (experiment start/end included): moves cur toward target by at most
 * slew x elapsed wall time. Both radio ends and the UE TA run the same limiter on the same wall clock. */
typedef struct {
  bool init;
  double cur_ms;
  int64_t last_ns;
} ntn_slew_t;

static inline double ntn_slew_to(ntn_slew_t *sl, double target_ms, int64_t now_ns)
{
  const char *e = getenv("NTN_DELAY_SLEW_MS_PER_S");
  const double slew = e ? atof(e) : 5.0;
  if (!sl->init || slew <= 0) {
    sl->init = true;
    sl->cur_ms = target_ms;
    sl->last_ns = now_ns;
    return target_ms;
  }
  const double maxd = slew * (now_ns - sl->last_ns) / 1e9;
  const double d = target_ms - sl->cur_ms;
  sl->cur_ms += d > maxd ? maxd : d < -maxd ? -maxd : d;
  sl->last_ns = now_ns;
  return sl->cur_ms;
}

/* reproducible admission draw for intermediate PDR */
static inline uint64_t ntn_gate_u64(const char *rep, const char *dir, uint64_t n)
{
  char key[96];
  int l = snprintf(key, sizeof(key), NTN_CAMPAIGN_ID "/%s/%s/%llu", rep, dir, (unsigned long long)n);
  ntn_sha256_t h;
  uint8_t d[32];
  ntn_sha256_init(&h);
  ntn_sha256_update(&h, key, l);
  ntn_sha256_final(&h, d);
  uint64_t u = 0;
  for (int i = 0; i < 8; i++)
    u = u << 8 | d[i];
  return u;
}

static inline bool ntn_gate_admit_state(const ntn_trace_entry_t *e, const char *rep, const char *dir, uint64_t n)
{
  if (!e->avail || e->pdr <= 0.0)
    return false;
  if (e->pdr >= 1.0)
    return true;
  /* U / 2^64 < pdr, evaluated in long double (64-bit mantissa on x86) */
  return (long double)ntn_gate_u64(rep, dir, n) / 18446744073709551616.0L < (long double)e->pdr;
}

/* ---------------- gate instance (one per process and direction) ---------------- */
typedef struct {
  pthread_mutex_t mx;
  bool init, enabled;
  char dir[4];
  ntn_trace_t tr;
  int64_t cur_epoch;
  uint64_t n;            /* datagrams numbered in the current experiment (t >= 0) */
  uint64_t warmup, wdrop; /* warm-up datagrams (t < 0) */
  bool flushed;
  uint64_t admitted, dropped;
  FILE *log;
  /* [D025] gate CSV rows are buffered in memory under mx and written by a background writer thread: no file I/O in the
     datapath. (A synchronous fflush of the 1 MiB stdio buffer under mx at t = 15 s stalled the UE SDAP/MAC path for ~640 ms
     in run 20261207T231737Z: UL config 64 frames stale, SN UL HARQ collapse, RLF; the same armed run without the CSV was
     clean, 20261207T233030Z.) */
  char *rows;
  size_t rows_len, rows_cap;
  FILE *ret_log; /* previous experiment's log: drained and closed by the writer */
  char *ret_rows;
  size_t ret_len;
  bool writer_started;
  pthread_t writer;
  pthread_mutex_t io; /* serialises file writes/closes between the writer and the rare synchronous paths */
} ntn_gate_t;

#define NTN_GATE_BUF (8u << 20) /* 8 MiB, pre-faulted: >= 200k rows per 50 ms writer period without growth */
static void *ntn_gate_writer(void *arg)
{
  ntn_gate_t *g = (ntn_gate_t *)arg;
  size_t wcap = NTN_GATE_BUF;
  char *wbuf = (char *)malloc(wcap);
  if (wbuf)
    memset(wbuf, 0, wcap); /* fault the pages in here, not in the datapath */
  else
    wcap = 0;
  for (;;) {
    usleep(50000);
    pthread_mutex_lock(&g->mx);
    FILE *rl = g->ret_log;
    char *rr = g->ret_rows;
    size_t rn = g->ret_len;
    g->ret_log = NULL;
    g->ret_rows = NULL;
    g->ret_len = 0;
    FILE *l = g->log;
    char *b = g->rows;
    size_t n = g->rows_len;
    if (n) { /* swap: the datapath continues on the writer's empty buffer */
      const size_t bcap = g->rows_cap;
      g->rows = wbuf;
      g->rows_cap = wcap;
      g->rows_len = 0;
      wbuf = b;
      wcap = bcap;
    }
    pthread_mutex_unlock(&g->mx);
    pthread_mutex_lock(&g->io); /* never taken while holding mx here; the datapath takes io under mx only in the rare
                                   double-rearm path */
    if (rl) {
      if (rr && rn)
        fwrite(rr, 1, rn, rl);
      free(rr);
      fclose(rl);
    }
    if (n && l) {
      fwrite(b, 1, n, l);
      fflush(l);
    }
    pthread_mutex_unlock(&g->io);
  }
  return NULL;
}

static inline void ntn_gate_row(ntn_gate_t *g, const char *row, int len)
{
  if (len <= 0)
    return;
  if (g->rows_len + (size_t)len > g->rows_cap) {
    size_t cap = g->rows_cap ? g->rows_cap : NTN_GATE_BUF;
    while (cap < g->rows_len + (size_t)len)
      cap *= 2;
    char *nb = (char *)realloc(g->rows, cap);
    if (!nb)
      return; /* row lost: memory exhausted (never expected; counted rows still in admitted/dropped) */
    g->rows = nb;
    g->rows_cap = cap;
  }
  memcpy(g->rows + g->rows_len, row, len);
  g->rows_len += len;
}

/* one decision per inner IPv4 datagram; returns true = admit. Env NTN_GATE=<dl|ul> enables the gate in this process. */
static inline bool ntn_gate_decide(ntn_gate_t *g, const uint8_t *ip, size_t len)
{
  if (!g->init) {
    pthread_mutex_lock(&g->mx);
    if (!g->init) {
      const char *d = getenv("NTN_GATE");
      g->enabled = d && (!strcmp(d, "dl") || !strcmp(d, "ul"));
      if (g->enabled)
        snprintf(g->dir, sizeof(g->dir), "%s", d);
      __atomic_store_n(&g->init, true, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g->mx);
  }
  if (!g->enabled || len < 20 || (ip[0] >> 4) != 4)
    return true; /* only inner IPv4 datagrams are gated */
  const int64_t now = ntn_now_ns();
  pthread_mutex_lock(&g->mx);
  ntn_ctl_poll(&g->tr, now);
  bool admit = true;
  if (g->tr.have_epoch) {
    if (g->cur_epoch != g->tr.epoch_ns) { /* new experiment: renumber from 0, new log */
      g->cur_epoch = g->tr.epoch_ns;
      g->n = g->warmup = g->wdrop = g->admitted = g->dropped = 0;
      g->flushed = false;
      if (g->log) { /* hand the previous log and its pending rows to the writer (synchronously if it has not taken the last one) */
        if (g->ret_log) { /* re-armed twice within one writer period: drain synchronously, excluding the writer */
          pthread_mutex_lock(&g->io);
          if (g->rows_len)
            fwrite(g->rows, 1, g->rows_len, g->log);
          fclose(g->log);
          pthread_mutex_unlock(&g->io);
        } else {
          g->ret_log = g->log;
          g->ret_rows = g->rows;
          g->ret_len = g->rows_len;
          g->rows = NULL;
          g->rows_cap = 0;
        }
      }
      g->rows_len = 0;
      g->log = g->tr.gate_log[0] ? fopen(g->tr.gate_log, "w") : NULL;
      if (g->log && !g->rows) { /* at arm time (before the epoch): allocate and pre-fault the row buffer */
        g->rows = (char *)malloc(NTN_GATE_BUF);
        if (g->rows) {
          memset(g->rows, 0, NTN_GATE_BUF);
          g->rows_cap = NTN_GATE_BUF;
        }
      }
      if (g->log) {
        char hdr[640];
        int hl = snprintf(hdr, sizeof(hdr), "# campaign=%s rep=%s dir=%s epoch_ns=%lld trace=%s trace_sha256=%s\nn,t_ns,state,admit,ip_len,ip_id,proto\n",
                          NTN_CAMPAIGN_ID, g->tr.rep, g->dir, (long long)g->cur_epoch, g->tr.path, g->tr.sha256);
        ntn_gate_row(g, hdr, hl < (int)sizeof(hdr) ? hl : (int)sizeof(hdr) - 1);
        if (!g->writer_started && pthread_create(&g->writer, NULL, ntn_gate_writer, g) == 0) {
          pthread_detach(g->writer);
          g->writer_started = true;
        }
      }
    }
    const int64_t t = now - g->cur_epoch;
    const int st = ntn_trace_state(&g->tr, t);
    if (t < 0) {
      g->warmup++; /* warm-up: always admitted under the first (healthy) trace state, not numbered */
    } else {
      admit = ntn_gate_admit_state(&g->tr.e[st], g->tr.rep, g->dir, g->n);
      if (g->log && t < 30000000000LL) {
        char row[96];
        int rl = snprintf(row, sizeof(row), "%llu,%lld,%d,%d,%u,%u,%u\n", (unsigned long long)g->n, (long long)t, st, admit ? 1 : 0,
                          (unsigned)(ip[2] << 8 | ip[3]), (unsigned)(ip[4] << 8 | ip[5]), (unsigned)ip[9]);
        ntn_gate_row(g, row, rl < (int)sizeof(row) ? rl : (int)sizeof(row) - 1);
      }
      g->n++;
      admit ? g->admitted++ : g->dropped++;
    }
  }
  pthread_mutex_unlock(&g->mx);
  return admit;
}

static inline void ntn_gate_flush(ntn_gate_t *g)
{
  pthread_mutex_lock(&g->mx); /* exit path only: write what the writer has not taken yet */
  pthread_mutex_lock(&g->io);
  if (g->log) {
    if (g->rows_len)
      fwrite(g->rows, 1, g->rows_len, g->log);
    g->rows_len = 0;
    fflush(g->log);
  }
  pthread_mutex_unlock(&g->io);
  pthread_mutex_unlock(&g->mx);
}

#endif
