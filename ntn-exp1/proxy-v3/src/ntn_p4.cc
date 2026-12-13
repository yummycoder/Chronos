#include <cstring>
/* [chronos-sn-v2 P4] One-way trace delay for the SN downlink at the scheduled virtual reception, in the Chronos nFAPI proxy.
 *
 * Enabled with env NTN_P4=1 (SN proxy only). Active while the experiment control file (/tmp/ntn_exp.conf, NTN_EXP_CTL) holds an
 * epoch and a trace; otherwise every message passes straight through and any held message is flushed at the next round.
 *
 * Virtual clock: one proxy slot round k = 0.5 ms (mu 1). k_epoch = first round whose wall clock >= epoch_ns; experiment time of
 * round k is t(k) = (k - k_epoch) * 0.5 ms (before k_epoch: wall - epoch, negative, i.e. trace state 0).
 * DL_TTI, TX_DATA and UL_DCI from the gNB for SFN/slot s, first seen in round n, are held and released at the start of round
 *   r = n + 1 + ceil(D(t(n)) / 0.5 ms),   D = trace delay_ms of the state at t(n) (state-wise, as the admission gate),
 * before the slot indication of round r goes to the UE. All messages of one SFN/slot share r (a later part released at once if
 * r passed); in a round TX_DATA goes before DL_TTI before UL_DCI (the UE pairs a DL_TTI with an already queued TX_DATA).
 * SFN/slot fields are not rewritten: the UE sees the DL "age" r - n. UL_TTI, slot indications and UL are not touched here.
 *
 * Held-slot test (D001/D027): NTN_P4_HOLD_AT_MS=<virtual ms after epoch>, NTN_P4_HOLD_MS (default 1000): at the first round with
 * t >= HOLD_AT that has a held TX_DATA carrying a DN->UE IPv4 packet not yet due, the slot thread sleeps HOLD_MS wall ms before
 * releasing/sending anything of that round. Logged: queue at hold start, messages enqueued or sent while held (quiescence).
 *
 * Log: NTN_P4_LOG (CSV). Rows: V (epoch), E (enqueue), R (release), P (pass-through while inactive), H (hold), F (flush).
 * The ip column lists inner IPv4 packets from 192.168.50.2 found in a TX_DATA (ip_id:proto:tcp_seq).
 */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <math.h>
#include <errno.h>
#include <unistd.h>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include <algorithm>
extern "C" {
#include "ntn_trace.h"
#include "ntn_round_shm.h"
extern volatile uint32_t g_round_gslot;
}
#include <arpa/inet.h>
#include <netinet/in.h>

namespace {
struct Held {
  uint64_t seq, n, r, nf; /* nf: round the first message of this SFN/slot was seen */
  int sock, type, sfn, slot;
  std::vector<char> buf;
  std::string ip;
  bool flow;
};
std::mutex mx;
std::vector<Held> q;
bool enabled = false, inited = false, active = false, hold_done = false, holding = false;
uint64_t k = 0, seq = 0;
int64_t k_epoch = -1;
bool align_frame = false; /* [E1] NTN_P4_ALIGN_FRAME */
ntn_trace_t tr;
FILE *lg = nullptr;
double hold_at_ms = -1, hold_ms = 1000;
uint64_t r_of[1024 * 20], n_of[1024 * 20];
double D_of[1024 * 20];
uint64_t released_k = 0;   /* [review 1] last round whose release_due has run */
int64_t armed_epoch = 0;
char armed_sha[65] = "";
uint64_t during_enq = 0;
/* [D035] prebind (NTN_P4_PREBIND=1): k_epoch is fixed when the arm is first seen before the epoch, as the round
   k_arm + round((epoch_ns - now) / 0.5 ms); the anchor file is written at once, so the gates bind to the coordinator before t0.
   barrier (NTN_P4_BARRIER=1, with NTN_P4_HOLD_AT_MS / NTN_P4_HOLD_MS): the hold is done by the coordinator (gsc), which withholds
   the grant of one pre-agreed round k_b from every participant (proxy, through it the SN gNB and UE, and both endpoint guests).
   k_b = k_epoch + ceil(HOLD_AT_MS / 0.5); the proxy arms it NTN_P4_BARRIER_LEAD rounds (default 40) ahead by UDP to the gsc
   (NTN_P4_BARRIER_ADDR, default 127.0.0.1:40990): "BARRIER g_a=<coordinator slot of this round> d=<k_b - k> hold_ms=..".
   It arms only with a DN->UE flow message held past k_b (an identified pending packet); else k_b moves LEAD rounds later. */
bool prebind = false, barrier = false, b_armed = false;
int64_t k_b = -1, b_lead = 40;
int b_tries = 0;
int64_t b_prev_wall = 0;
uint32_t b_g_last = 0;

const int T_DL_TTI = 0x80, T_UL_TTI = 0x81, T_TX_DATA = 0x84, T_UL_DCI = 0x83;
int prio(int t) { return t == T_TX_DATA ? 0 : t == T_DL_TTI ? 1 : 2; }

void init()
{
  if (inited)
    return;
  inited = true;
  const char *e = getenv("NTN_P4");
  enabled = e && atoi(e) == 1;
  if (!enabled)
    return;
  if ((e = getenv("NTN_P4_HOLD_AT_MS")) && *e)
    hold_at_ms = atof(e);
  if ((e = getenv("NTN_P4_HOLD_MS")) && *e)
    hold_ms = atof(e);
  prebind = (e = getenv("NTN_P4_PREBIND")) && atoi(e) == 1;
  align_frame = (e = getenv("NTN_P4_ALIGN_FRAME")) && atoi(e) == 1;
  barrier = (e = getenv("NTN_P4_BARRIER")) && atoi(e) == 1;
  if ((e = getenv("NTN_P4_BARRIER_LEAD")) && *e && atoi(e) > 0)
    b_lead = atoi(e);
  const char *p = getenv("NTN_P4_LOG");
  lg = fopen(p && *p ? p : "/tmp/ntn_p4.csv", "w");
  if (lg) {
    setvbuf(lg, nullptr, _IOFBF, 1 << 16);
    fprintf(lg, "row,k,n,sfn,slot,type,r,D_us,resid_us,len,wall_ns,ip\n");
  }
  memset(&tr, 0, sizeof(tr));
  printf("[P4] enabled: hold_at_ms %.1f hold_ms %.0f prebind %d barrier %d lead %ld log %s\n", hold_at_ms, hold_ms, prebind, barrier,
         (long)b_lead, p ? p : "/tmp/ntn_p4.csv");
}

/* inner IPv4 packets DN (192.168.50.2) -> UE in a TX_DATA payload (NEA0: plain in the MAC PDU) */
std::string scan_ip_raw(const char *b, int len, bool *flow)
{
  std::string s;
  *flow = false;
  const uint8_t *u = (const uint8_t *)b;
  for (int i = 0; i + 28 <= len; i++) {
    if (u[i] != 0x45 || u[i + 12] != 192 || u[i + 13] != 168 || u[i + 14] != 50 || u[i + 15] != 2 || u[i + 16] != 10)
      continue;
    const int id = (u[i + 4] << 8) | u[i + 5], proto = u[i + 9];
    uint32_t tseq = 0;
    if (proto == 6 && i + 28 <= len)
      tseq = ((uint32_t)u[i + 24] << 24) | ((uint32_t)u[i + 25] << 16) | ((uint32_t)u[i + 26] << 8) | u[i + 27];
    char t[48];
    snprintf(t, sizeof(t), "%s%d:%d:%u", s.empty() ? "" : ";", id, proto, tseq);
    s += t;
    *flow = true;
    i += 19;
  }
  return s;
}

/* The v3 codec packs the TX_DATA TLV value with pusharray32: each 32-bit word of the TB is written big-endian, which reverses
 * the bytes within every 4-byte word on this little-endian host. Un-swap at all four word alignments and scan each. */
std::string scan_ip(const char *b, int len, bool *flow)
{
  std::string all;
  *flow = false;
  std::vector<char> t(len);
  for (int off = 0; off < 4; off++) {
    int m = (len - off) / 4 * 4;
    for (int i = 0; i < m; i += 4) {
      t[i] = b[off + i + 3];
      t[i + 1] = b[off + i + 2];
      t[i + 2] = b[off + i + 1];
      t[i + 3] = b[off + i];
    }
    bool f = false;
    std::string r = scan_ip_raw(t.data(), m, &f);
    if (f) {
      *flow = true;
      all += (all.empty() ? "" : ";") + r;
    }
  }
  return all;
}

int64_t t_ns_of(uint64_t kk, int64_t now)
{
  if (k_epoch >= 0)
    return ((int64_t)kk - k_epoch) * 500000LL;
  return now - tr.epoch_ns;
}

void send_one(const Held &h, int64_t now)
{
  if (send(h.sock, h.buf.data(), h.buf.size(), 0) < 0)
    printf("[P4] send failed type 0x%x %d.%d\n", h.type, h.sfn, h.slot);
  if (lg)
    fprintf(lg, "R,%lu,%lu,%d,%d,0x%x,%lu,,,%zu,%ld,%s\n", k, h.n, h.sfn, h.slot, h.type, h.r, h.buf.size(), now, h.ip.c_str());
}

void release_due(int64_t now, bool all)
{
  std::vector<Held> due, keep;
  for (auto &h : q)
    (all || h.r <= k ? due : keep).push_back(std::move(h));
  q.swap(keep);
  std::stable_sort(due.begin(), due.end(), [](const Held &a, const Held &b) {
    const int sa = a.sfn * 20 + a.slot, sb = b.sfn * 20 + b.slot;
    if (a.r != b.r)
      return a.r < b.r;
    if (a.nf != b.nf)
      return a.nf < b.nf;
    if (sa != sb)
      return sa < sb;
    if (prio(a.type) != prio(b.type))
      return prio(a.type) < prio(b.type);
    return a.seq < b.seq;
  });
  for (auto &h : due)
    send_one(h, now);
}
} // namespace

/* called by the downlink thread for DL_TTI / TX_DATA / UL_DCI instead of send(); returns true if the message was held */
extern "C" bool ntn_p4_take(int sock, int type, int sfn, int slot, const char *buf, int len)
{
  std::lock_guard<std::mutex> l(mx);
  init();
  if (!enabled || (type != T_DL_TTI && type != T_TX_DATA && type != T_UL_DCI))
    return false;
  const int64_t now = ntn_now_ns();
  bool flow = false;
  std::string ip = type == T_TX_DATA ? scan_ip(buf, len, &flow) : std::string();
  { /* NTN_P4_DUMP=<n>: hex dump of the first n TX_DATA >= 1000 B to <log>.dump (layout check) */
    static int left = -1;
    if (left < 0) { const char *d = getenv("NTN_P4_DUMP"); left = d ? atoi(d) : 0; }
    if (left > 0 && type == T_TX_DATA && len >= 1000) {
      left--;
      const char *p = getenv("NTN_P4_LOG");
      std::string fn = std::string(p && *p ? p : "/tmp/ntn_p4.csv") + ".dump";
      FILE *df = fopen(fn.c_str(), "a");
      if (df) { fprintf(df, "len %d sfn %d slot %d\n", len, sfn, slot); for (int i = 0; i < len; i++) fprintf(df, "%02x%s", (uint8_t)buf[i], (i % 32) == 31 ? "\n" : ""); fprintf(df, "\n"); fclose(df); }
    }
  }
  if (holding)
    during_enq++;
  if (!active) {
    if (lg && flow)
      fprintf(lg, "P,%lu,%lu,%d,%d,0x%x,,,,%d,%ld,%s\n", k, k, sfn, slot, type, len, now, ip.c_str());
    return false;
  }
  const int s = (sfn % 1024) * 20 + slot % 20;
  uint64_t r;
  double D = 0, resid = 0;
  if (n_of[s] && k - n_of[s] < 200) {
    r = r_of[s];
    D = D_of[s];
    if (r <= released_k)
      r = released_k + 1; /* part of an already released SFN/slot: at the next round [review 1: not r <= k, the hold runs
                             before round k's release] */
  } else {
    const int64_t tn = t_ns_of(k, now);
    D = tr.e[ntn_trace_state(&tr, tn)].delay_ms;
    /* NTN_P4_ROUND=ceil (default) never releases before n+1+D; =nearest bounds the rounding error to +-0.25 ms (D029/D001
       receipt bound: the UE adds 0-1 slot of its own after the release, so ceil + 1 slot can exceed 1 ms) */
    static int nearest = -1;
    if (nearest < 0) {
      const char *v = getenv("NTN_P4_ROUND");
      nearest = v && !strcmp(v, "nearest");
    }
    const uint64_t d_slots = nearest ? (uint64_t)floor(D / 0.5 + 0.5) : (uint64_t)ceil(D / 0.5 - 1e-9);
    r = k + 1 + d_slots;
    resid = d_slots * 0.5 - D;
    r_of[s] = r;
    D_of[s] = D;
    n_of[s] = k ? k : 1;
  }
  if (type == T_TX_DATA) {
    /* [D029] TX_DATA lead (NTN_P4_TX_LEAD rounds, default 1): the UE stub matches a DL_TTI older than 2 slots only if its
       TX_DATA is already queued, else it expires it at once (NACK -> HARQ retx ~32 slots later, in-order delivery stalls the
       following packets: A5/B5 'expire' events). Releasing TX_DATA a round before its DL_TTI makes the pair complete at the UE. */
    static int lead = -1;
    if (lead < 0) {
      const char *v = getenv("NTN_P4_TX_LEAD");
      lead = v && *v ? atoi(v) : 1;
      if (lead < 0)
        lead = 0;
    }
    uint64_t re = r > (uint64_t)lead ? r - lead : r;
    if (re <= k)
      re = k + 1;
    if (re <= released_k)
      re = released_k + 1;
    r = re;
  }
  Held h{seq++, k, r, n_of[s] ? n_of[s] : k, sock, type, sfn, slot, std::vector<char>(buf, buf + len), ip, flow};
  if (lg)
    fprintf(lg, "E,%lu,%lu,%d,%d,0x%x,%lu,%.0f,%.0f,%d,%ld,%s\n", k, k, sfn, slot, type, r, D * 1000, resid * 1000, len, now, ip.c_str());
  q.push_back(std::move(h));
  return true;
}

/* [D029] coordinator anchor: the SFN/slot of the epoch round, for the gNB/UE slot clocks to bind to (NTN_ANCHOR_FILE).
   [D035] prebind=1: written before the epoch round (k_epoch > k); the readers bind ahead of t0. */
void write_anchor(uint16_t sfn_slot, int64_t now, int pre)
{
  const char *af = getenv("NTN_ANCHOR_FILE");
  std::string path = af && *af ? af : "/tmp/ntn_anchor.conf", tmp = path + ".tmp";
  const unsigned sfn = sfn_slot >> 6, sl = sfn_slot & 0x3f;
  const long back = (long)((int64_t)k - k_epoch); /* rounds the epoch round lies before this one (late arm); negative if ahead */
  const long fs = (((long)sfn * 20 + sl - back) % 20480 + 20480) % 20480;
  if (FILE *f = fopen(tmp.c_str(), "w")) {
    fprintf(f, "epoch_ns=%ld\nanchor_fs=%ld\nk_epoch=%ld\nprebind=%d\n", (long)tr.epoch_ns, fs, (long)k_epoch, pre);
    fclose(f);
    rename(tmp.c_str(), path.c_str());
  }
  if (lg)
    fprintf(lg, "V,%lu,,%u,%u,,,,,,%ld,anchor_file=%s anchor_fs=%ld prebind=%d rounds_to_epoch=%ld\n", k, sfn, sl, now, path.c_str(), fs, pre, -back);
}

/* [D035] arm the coordinator barrier for round k_b */
void barrier_arm(int64_t now)
{
  const char *a = getenv("NTN_P4_BARRIER_ADDR");
  char host[64] = "127.0.0.1";
  int port = 40990;
  if (a && *a)
    sscanf(a, "%63[^:]:%d", host, &port);
  const uint32_t g = g_round_gslot;
  char m[160];
  const int n = snprintf(m, sizeof(m), "BARRIER g_a=%u d=%ld hold_ms=%.0f k_a=%lu k_b=%ld", g, (long)(k_b - (int64_t)k), hold_ms, k, (long)k_b);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof(sa));
  sa.sin_family = AF_INET;
  sa.sin_port = htons(port);
  inet_pton(AF_INET, host, &sa.sin_addr);
  const long r = fd >= 0 ? sendto(fd, m, n, 0, (struct sockaddr *)&sa, sizeof(sa)) : -1;
  if (fd >= 0)
    close(fd);
  if (lg) {
    fprintf(lg, "B,%lu,,,,arm,,,,%zu,%ld,%s sent=%ld to=%s:%d\n", k, q.size(), now, m, r, host, port);
    fflush(lg);
  }
  printf("[P4] %s sent=%ld\n", m, r);
}

/* called by the slot thread at the start of every round, before the slot indication goes to the UEs */
/* [E1] NTN_ROUND_SHM=path: round starts for the gNB on this host (ntn_round_shm.h); independent of NTN_P4. One entry per new
   sfn_slot (a repeated sfn_slot, e.g. a second phy_id in the same round, is not written again). */
static ntn_rshm_t *rshm = NULL;
static bool rshm_inited = false;
static uint16_t rshm_last = 0xffff;
static uint64_t rshm_round = 0;

extern "C" void ntn_p4_round(uint16_t phy_id, uint16_t sfn_slot)
{
  (void)phy_id;
  const int64_t w_mono = ntn_rshm_mono_ns(); /* round start: before the lock and everything else of the round */
  std::unique_lock<std::mutex> l(mx);
  if (!rshm_inited) {
    rshm_inited = true;
    const char *p = getenv("NTN_ROUND_SHM");
    if (p && *p) {
      rshm = ntn_rshm_create(p);
      fprintf(stderr, "[NTN] round shm %s: %s\n", p, rshm ? "writing round starts (CLOCK_MONOTONIC)" : strerror(errno));
    }
  }
  if (rshm && sfn_slot != rshm_last) {
    rshm_last = sfn_slot;
    ntn_rshm_write(rshm, sfn_slot, (int64_t)rshm_round++, armed_epoch, w_mono);
  }
  init();
  if (!enabled)
    return;
  k++;
  const int64_t now = ntn_now_ns();
  if (ntn_ctl_poll(&tr, now)) {
    const bool was = active;
    active = tr.have_epoch && tr.n > 0;
    /* [review 2] a rewrite of the control file with the same epoch and trace keeps the virtual clock and the held pairs */
    const bool same = active && was && tr.epoch_ns == armed_epoch && !strcmp(tr.sha256, armed_sha);
    if (!same) {
      k_epoch = -1;
      hold_done = false;
      memset(n_of, 0, sizeof(n_of));
      armed_epoch = tr.epoch_ns;
      snprintf(armed_sha, sizeof(armed_sha), "%s", tr.sha256);
    }
    if (lg)
      fprintf(lg, "V,%lu,,,,,,,,,%ld,%s epoch_ns=%ld rep=%s states=%d active=%d\n", k, now, tr.sha256, tr.epoch_ns, tr.rep, tr.n, active);
    if (!same && active && prebind && now < tr.epoch_ns && (tr.epoch_ns - now) / 500000LL < 18000) {   /* < 9 s ahead: unambiguous in one SFN period */   /* [D035] fix the epoch round now, write the anchor before t0 */
      const int64_t ahead = (tr.epoch_ns - now + 250000LL) / 500000LL;
      k_epoch = (int64_t)k + ahead;
      /* [E1] NTN_P4_ALIGN_FRAME=1: move the epoch round forward to the next frame boundary (slot 0 of an SFN), so template slot
         k = 0 starts a frame and the OAI SR phase (FDD sl10 offset 1) is k mod 10 == 1. The wall epoch then precedes the epoch
         round by the logged align_rounds * 0.5 ms (< 10 ms); every reader binds to the anchor SFN/slot, not to the wall epoch. */
      long align = 0;
      if (align_frame) {
        const long fs_e = ((long)(sfn_slot >> 6) * 20 + (sfn_slot & 0x3f) + ahead) % 20;
        align = (20 - fs_e) % 20;
        k_epoch += align;
      }
      if (lg)
        fprintf(lg, "V,%lu,,%u,%u,,,,,,%ld,k_epoch=%ld prebind rounds_ahead=%ld epoch-wall_ns=%ld align_rounds=%ld\n", k, sfn_slot >> 6, sfn_slot & 0x3f, now,
                (long)k_epoch, (long)ahead, (long)(tr.epoch_ns - now), align);
      write_anchor(sfn_slot, now, 1);
    }
    if (!same) {
      b_armed = false;
      k_b = -1;
      b_tries = 0;
    }
    if (was && !active) {
      if (lg)
        fprintf(lg, "F,%lu,,,,,,,,%zu,%ld,flush on disarm\n", k, q.size(), now);
      release_due(now, true);
      if (lg)
        fflush(lg);
    }
  }
  if (!active) {
    if (!q.empty())
      release_due(now, true);
    return;
  }
  if (k_epoch < 0 && now >= tr.epoch_ns) {
    /* [review 3] armed late (or seen up to 20 ms late through the ctl poll): back-date k_epoch by the elapsed whole rounds */
    const int64_t late = (now - tr.epoch_ns) / 500000LL;
    k_epoch = (int64_t)k - late;
    if (lg)
      fprintf(lg, "V,%lu,,%u,%u,,,,,,%ld,k_epoch=%ld wall-epoch_ns=%ld backdated_rounds=%ld\n", k, sfn_slot >> 6, sfn_slot & 0x3f, now, k_epoch,
              now - tr.epoch_ns, late);
    write_anchor(sfn_slot, now, 0);
  }
  if (k_epoch >= 0 && (int64_t)k == k_epoch && lg)   /* [D035] the epoch round itself: its wall clock against epoch_ns */
    fprintf(lg, "V,%lu,,%u,%u,,,,,,%ld,epoch_round k=%lu wall-epoch_ns=%ld\n", k, sfn_slot >> 6, sfn_slot & 0x3f, now, k, now - tr.epoch_ns);
  if (barrier && hold_at_ms >= 0 && k_epoch >= 0) {
    const int64_t kk = (int64_t)k;
    if (k_b < 0)
      k_b = k_epoch + (int64_t)ceil(hold_at_ms * 2.0 - 1e-9);
    if (!b_armed && kk >= k_b - b_lead) {
      int nflow = 0;
      for (auto &h : q)
        if (h.flow && (int64_t)h.r >= k_b)
          nflow++;
      if (nflow && kk <= k_b - 2) {
        b_armed = true;
        barrier_arm(now);
      } else if (b_tries++ >= 200) {
        if (b_tries == 201 && lg)
          fprintf(lg, "B,%lu,,,,gave_up,,,,%zu,%ld,no flow message held past k_b=%ld after 200 moves: NO barrier\n", k, q.size(), now, (long)k_b);
      } else {
        if (lg)
          fprintf(lg, "B,%lu,,,,skip,,,,%zu,%ld,no flow message held past k_b=%ld: k_b += %ld\n", k, q.size(), now, (long)k_b, (long)b_lead);
        k_b += b_lead;
      }
    }
    if (b_armed && (kk == k_b - 1 || kk == k_b)) {
      std::string flows;
      int nflow = 0;
      for (auto &h : q)
        if (h.flow && (int64_t)h.r >= k_b) {
          nflow++;
          char t[64];
          snprintf(t, sizeof(t), "%s%lu>%lu[", flows.empty() ? "" : " ", h.n, h.r);
          flows += t + h.ip + "]";
        }
      if (lg) {
        fprintf(lg, "B,%lu,,,,%s,,,,%zu,%ld,gsc_slot=%u wall_since_prev_round_ns=%ld held_flow_msgs=%d %s\n", k,
                kk == k_b - 1 ? "last_grant" : "first_release", q.size(), now, g_round_gslot, (long)(now - b_prev_wall), nflow, flows.c_str());
        fflush(lg);
      }
    }
    b_prev_wall = now;
  } else if (!hold_done && hold_at_ms >= 0 && k_epoch >= 0 && t_ns_of(k, now) >= (int64_t)(hold_at_ms * 1e6)) {
    std::string flows;
    int nflow = 0;
    for (auto &h : q)
      if (h.flow && h.r > k) {
        nflow++;
        char t[64];
        snprintf(t, sizeof(t), "%s%lu>%lu[", flows.empty() ? "" : " ", h.n, h.r);
        flows += t + h.ip + "]";
      }
    if (nflow) {
      hold_done = true;
      holding = true;
      during_enq = 0;
      if (lg) {
        fprintf(lg, "H,%lu,,,,start,,,,%zu,%ld,held_flow_msgs=%d %s\n", k, q.size(), now, nflow, flows.c_str());
        fflush(lg);
      }
      l.unlock(); /* the downlink thread may run (and is counted) while held */
      struct timespec ts = {(time_t)(hold_ms / 1000), (long)(fmod(hold_ms, 1000.0) * 1e6)}, rem;
      while (nanosleep(&ts, &rem) != 0 && errno == EINTR)   /* [review 5] a signal must not shorten the hold */
        ts = rem;
      l.lock();
      holding = false;
      const int64_t now2 = ntn_now_ns();
      if (lg)
        fprintf(lg, "H,%lu,,,,end,,,,%zu,%ld,held_wall_ns=%ld enq_during_hold=%lu\n", k, q.size(), now2, now2 - now, during_enq);
    }
  }
  release_due(ntn_now_ns(), false);
  released_k = k;
  if (lg && (k % 40) == 0)   /* [review 4] flush every 20 ms of rounds: a killed proxy loses at most ~20 ms of rows */
    fflush(lg);
}

/* counter of non-held sends to the UE while the slot thread is held (UL_TTI etc.; quiescence check) */
extern "C" void ntn_p4_live_send(int type)
{
  std::lock_guard<std::mutex> l(mx);
  if (enabled && holding && lg)
    fprintf(lg, "L,%lu,,,,0x%x,,,,,%ld,live send while held\n", k, type, ntn_now_ns());
}
