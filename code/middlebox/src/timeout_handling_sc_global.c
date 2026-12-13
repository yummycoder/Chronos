//#include "sc_global.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <assert.h>
#include <time.h>
#include <signal.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdbool.h>
#include <errno.h>
#include <sys/time.h>
#include <endian.h>
// [chronos-sn-v2 n3iwf D004] pinned participant set: CHRONOS_REQUIRED_PROXIES="0[,1..]" lists proxies that are never
// dropped. A required proxy that stays silent invalidates the attempt (ATTEMPT_INVALID) and the round keeps waiting;
// no release is sent without it.
static uint8_t required_proxy[100];
static uint8_t stall_logged[100];
static unsigned long invalid_events = 0;

#define GLOBAL_SC_RX_PORT 6000

#define MAX_PROXY 100
#define MAX_COMPONENT 100

#define STATE_ACTIVE 1

#define TYPE_PROXY 1
#define TYPE_COMPONENT 2
typedef struct __attribute__((__packed__)) slot_checker_ack {
    uint8_t type;
    uint32_t id;
    uint8_t slot;
} slot_checker_ack_t;

char global_sc_ip[100];
int proxy_socks[MAX_PROXY];
int component_socks[MAX_COMPONENT];
volatile sig_atomic_t terminate_requested = 0; // TODO: don't think we need this!
uint8_t proxies[MAX_PROXY];
uint8_t components[MAX_COMPONENT];

int udp_socket_open(struct sockaddr_in addr) {;

    int sock_udp = socket(AF_INET, SOCK_DGRAM, 0);
    assert(sock_udp >= 0); // Failed to setup UDP socket

    int bind_outcome = bind(sock_udp,(struct sockaddr *) &addr, sizeof(addr));
    assert(bind_outcome >= 0); // Failed to bind socket

    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 300000;
    if (setsockopt(sock_udp, SOL_SOCKET, SO_RCVTIMEO,&tv,sizeof(tv)) < 0) {
        perror("Error");
    }

    return sock_udp;
}


void udp_socket_connect(int sock, struct sockaddr_in addr) {
    int connect_outcome = connect(sock, (struct sockaddr *) &addr, sizeof(addr));
    assert(connect_outcome >= 0); // Failed to connect socket
}


struct sockaddr_in create_address(char * ip_address, uint16_t port) {
    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_addr.s_addr = inet_addr(ip_address);
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    return address;
}

uint8_t gslot;
// [n3iwf D045 patch 9] the release value most recently sent (gslot is already incremented while acks are collected) and
// the one before it; nrel counts releases. Used to resend a lost release to a component and to drop a stale ack.
uint8_t last_rel_slot, prev_rel_slot; uint32_t nrel;
int timeout_round;
uint8_t proxy_acks[MAX_PROXY];
uint8_t component_acks[MAX_PROXY];

void timeout_mitigation() {
    // log the components responsible for the timeout
    printf("Timedout %u waiting for socket\n", timeout_round);
    printf("Still waiting for components: ");
    for (int i = 0; i < MAX_COMPONENT; i++)
        if (components[i] == STATE_ACTIVE && ! component_acks[i])
            printf("%u ", i);
    printf("\n");
    printf("Still waiting for proxies: ");
    for (int i = 0; i < MAX_PROXY; i++)
        if (proxies[i] == STATE_ACTIVE && ! proxy_acks[i])
            printf("%u ", i);
    printf("\n");

    // perform the timeout mitigation
    // [chronos-sn-v2 D002] upstream fell through from case 0 and cases 4-6 into default, so one 300 ms receive timeout
    // dropped every unacked proxy. Now: timeouts 1-3 ignored, 4-6 resend the slot, 7+ mark the proxy as not connected.
    if (timeout_round < 3) {
        ; // ignore
    }
    // [n3iwf D045 patch 9] a release datagram lost on the way to one slot checker deadlocked every round (10:18Z: dn got
    // release 100 but not 101, waited for it while the coordinator waited for dn's ack). From the 4th timeout on, every
    // timeout resends THIS round's release (last_rel_slot, not gslot = the next slot) to each component that has not
    // acked. The slot checker treats a repeat of the release it already acted on as "my ack was lost" and only re-acks.
    if (timeout_round >= 3 && nrel > 0 && !getenv("CHRONOS_GSC_NO_COMPONENT_RESEND")) {
        for (int i = 0; i < MAX_COMPONENT; i++)
            if (components[i] == STATE_ACTIVE && ! component_acks[i]) {
                struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
                int res = send(component_socks[i], &last_rel_slot, sizeof(last_rel_slot), 0);
                printf("RESEND_COMPONENT %d slot %u timeout %d res %d mono_ns=%lu\n", i, last_rel_slot, timeout_round + 1, res,
                       (unsigned long) t.tv_sec * 1000000000ul + t.tv_nsec);
            }
    }
    if (timeout_round < 3) {
        ;
    } else if (timeout_round < 6) {
        // [chronos-sn-v2 n3iwf D003] no resend: a resent slot is a second release to the proxy, which runs an extra
        // round (repeating a P7 slot that the gNB skips) and sends an extra ack that completes a later round early
        if (getenv("CHRONOS_GSC_RESEND"))
        for (int i = 0; i < MAX_PROXY; i++) {
            if (proxies[i] == STATE_ACTIVE && ! proxy_acks[i]) {
                int res = send(proxy_socks[i], &gslot, sizeof(gslot), 0);
                if (res != sizeof(gslot)) {
                    printf("Failed to resend slot to proxy %d\n", i);
                    printf("Assuming it has crashed, so marking it as not connected\n");
                    proxies[i] = 0;
                }
            }
        }
    } else {
        for (int i = 0; i < MAX_PROXY; i++)
            if (proxies[i] == STATE_ACTIVE && ! proxy_acks[i]) {
                if (required_proxy[i]) {
                    if (! stall_logged[i]) {
                        struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
                        printf("ATTEMPT_INVALID required proxy %d silent for %d timeouts at slot %u mono_ns=%lu (not dropped; round still waits)\n",
                               i, timeout_round + 1, gslot, (unsigned long) t.tv_sec * 1000000000ul + t.tv_nsec);
                        stall_logged[i] = 1; invalid_events++;
                    }
                    continue;
                }
                printf("Proxy %d silent for %d timeouts, marking it as not connected\n", i, timeout_round + 1);
                proxies[i] = 0;
            }
    }

    // increment the timeout counter
    timeout_round++;
}

// [n3iwf D017] per-release event log: arrival time (CLOCK_MONOTONIC) of every member's ack of the round
static uint64_t ev_ack_ns[2][100];
int get_all_acks(int sock, uint8_t * proxies, uint8_t * components) {
    bzero(&proxy_acks, sizeof(proxy_acks));
    bzero(&component_acks, sizeof(component_acks));

    timeout_round = 0;
    
    while (1) {
        // check to see if we have received all the acks from proxies
        uint8_t found_all_proxy_ack = 1;
        for (int i = 0; i < MAX_PROXY; i++) {
            // first check is if proxy is connected, second check is if proxy has acked for this slot
            if (proxies[i] == STATE_ACTIVE && ! proxy_acks[i]) {
                found_all_proxy_ack = 0;
                break;
            }
        }

        // check to see if we have received all the acks from components
        uint8_t found_all_component_ack = 1;
        for (int i = 0; i < MAX_COMPONENT; i++) {
            // first check is if component is connected, second check is if component has acked for this slot
            if (components[i] == STATE_ACTIVE && ! component_acks[i]) {
                found_all_component_ack = 0;
                break;
            }
        }

        // [chronos-sn-v2 P1] a round needs at least one active participant; with no host component and no proxy yet the
        // round was vacuously complete, so the socket was never read and the first proxy ack was never accepted
        uint8_t any_active = 0;
        for (int i = 0; i < MAX_PROXY; i++) any_active |= (proxies[i] == STATE_ACTIVE);
        for (int i = 0; i < MAX_COMPONENT; i++) any_active |= (components[i] == STATE_ACTIVE);
        if (any_active && found_all_proxy_ack && found_all_component_ack) {
            break;
        }
        

        // if we reach here then we are still waiting for at least one ack
        slot_checker_ack_t ack;
        struct sockaddr_in client_addr;
        socklen_t from_len = sizeof(client_addr);
        memset(&client_addr, 0, sizeof(client_addr));
        int n = recvfrom(sock, &ack, sizeof(ack), 0, (struct sockaddr *) &client_addr, &from_len);

        // check ack length is correct
        if (n < 0 && errno == EINTR) // [chronos-sn-v2 D002] SIGUSR1 (hold request) interrupted recvfrom
            continue;
        if (n != sizeof(ack) && errno == EAGAIN) {
            timeout_mitigation();
            continue;
        }
        else if (n != sizeof(ack)) {
            printf("Error, received message of size %d (expected %lu)\n", n, sizeof(ack));
            continue;
        }

        // [n3iwf D045 patch 9] a component ack that carries the previous round's release is a late duplicate (e.g. the
        // re-ack of a resent release that crossed the original ack): it must not complete this round
        if ((ack.type == TYPE_COMPONENT || ack.type == 3) && nrel > 1 && ack.slot == prev_rel_slot) {
            printf("STALE_ACK component %u slot %u (round of release %u) ignored\n", ack.id, ack.slot, last_rel_slot);
            continue;
        }
        // [n3iwf D045 patch 9] a repeated type-3 ack (re-ack of a resent release) is a duplicate: ignored before it is
        // logged/counted as another invalid attempt
        if (ack.type == 3 && ack.id < MAX_COMPONENT && component_acks[ack.id] == 1) {
            printf("Error, duplicate ack received for component %u (ignored)\n", ack.id);
            continue;
        }
        // [n3iwf D023] type 3 = a component whose required per-round fence failed (its guest was not confirmed frozen;
        // the slot checker thawed it). The round is recorded as an invalid attempt and is never counted as a frozen
        // (successful) round; it still completes so that the bed is not blocked. Counted in FENCE_INVALID_TOTAL.
        if (ack.type == 3) {
            static uint64_t fence_invalid_total = 0; struct timespec ft; clock_gettime(CLOCK_MONOTONIC, &ft);
            printf("ATTEMPT_INVALID fence_failed component %u slot %u next_slot %u mono_ns=%lu FENCE_INVALID_TOTAL=%lu\n", ack.id, ack.slot,
                   gslot, (unsigned long) ft.tv_sec * 1000000000ul + ft.tv_nsec, ++fence_invalid_total);
            ack.type = TYPE_COMPONENT;
        }
        // check the type is valid
        if (ack.type != TYPE_PROXY && ack.type != TYPE_COMPONENT) {
            printf("Error, unknown component type %u\n", ack.type);
            return 1;
        }

        // check this ack is within range
        if (ack.type == TYPE_PROXY && ack.id >= MAX_PROXY) {
            printf("Error, proxy ack %u outside of range (0-%u)\n", ack.id, MAX_PROXY);
            return 1;
        }
        if (ack.type == TYPE_COMPONENT && ack.id >= MAX_COMPONENT) {
            printf("Error, component ack %u outside of range (0-%u)\n", ack.id, MAX_COMPONENT);
            return 1;
        }

        // check for a new proxy connecting
        if (ack.type == TYPE_PROXY && proxies[ack.id] == 0) {
            printf("New proxy connected: ID %u, IP %s:%u%s\n", ack.id, inet_ntoa(client_addr.sin_addr), ntohs(client_addr.sin_port),
                   required_proxy[ack.id] ? " (required)" : "");
            proxy_socks[ack.id] = udp_socket_open(create_address(global_sc_ip, 0));
            udp_socket_connect(proxy_socks[ack.id], create_address(inet_ntoa(client_addr.sin_addr), ntohs(client_addr.sin_port)));
            proxies[ack.id] = 1;
        }

        // check for ack from unconnected component
        if (ack.type == TYPE_COMPONENT && components[ack.id] == 0) {
            printf("Error, ack from component %u but it never connected\n", ack.id);
            return 1;
        }

        // check we haven't received this ack before
        // [chronos-sn-v2 n3iwf D003] a duplicate used to end the round (return 1) and release the next slot without
        // that round's acks; now it is logged and ignored, and the round still waits for every participant
        if (ack.type == TYPE_PROXY && proxy_acks[ack.id] == 1) {
            printf("Error, duplicate ack received for proxy %u (ignored)\n", ack.id);
            continue;
        }
        if (ack.type == TYPE_COMPONENT && component_acks[ack.id] == 1) {
            printf("Error, duplicate ack received for component %u (ignored)\n", ack.id);
            continue;
        }

        if (ack.type == TYPE_PROXY && stall_logged[ack.id]) {
            struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
            printf("STALL_END required proxy %u acked slot %u after %d timeouts mono_ns=%lu (attempt stays invalid)\n",
                   ack.id, gslot, timeout_round, (unsigned long) t.tv_sec * 1000000000ul + t.tv_nsec);
            stall_logged[ack.id] = 0;
        }
        // store the ack
        { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); ev_ack_ns[ack.type - 1][ack.id] = (uint64_t) t.tv_sec * 1000000000ull + t.tv_nsec; }
        if (ack.type == TYPE_PROXY) {
            proxy_acks[ack.id] = 1;
        }
        if (ack.type == TYPE_COMPONENT) {
            component_acks[ack.id] = 1;
        }
    }

    return 0;
}

void read_in_components(char * component_file) {
    FILE *fptr = fopen(component_file, "r");
    
    char component_ip_str[100];
    // Read data of file in specific format
    while (fscanf(fptr, "%99s", component_ip_str) == 1) {
        // [n3iwf D022] "ip=id" sets the component ID explicitly (hosts that share a /24 would collide on 3rd octet - 1)
        char * eq = strchr(component_ip_str, '='); int explicit_id = -1;
        if (eq) { *eq = 0; explicit_id = atoi(eq + 1); }
        int current_component = explicit_id >= 0 ? explicit_id : (uint8_t) ((inet_addr(component_ip_str) >> 16) & 0xFF) - 1  ;
        if (current_component < 0 || current_component >= MAX_COMPONENT || components[current_component]) {
            printf("Error, component ID %d for %s invalid or already used\n", current_component, component_ip_str); exit(1); }
        printf("Component %d is at IP %s\n", current_component, component_ip_str);
        components[current_component] = STATE_ACTIVE; // make first component only active
        component_socks[current_component] = udp_socket_open(create_address(global_sc_ip, 0));
        udp_socket_connect(component_socks[current_component], create_address(component_ip_str, 4322));
    }
    fclose(fptr);
}

void handle_signal(int signum) {
    uint8_t kill_signal = 0;
    for (int i = 0; i < MAX_COMPONENT; i++) {
        if (! components[i])
            continue;
        int t = send(component_socks[i], &kill_signal, sizeof(kill_signal), 0);
        assert(t == sizeof(kill_signal));
    }
    terminate_requested = 1;
    fprintf(stderr, "\nSignal %d received. Cleaning up...\n", signum);
    printf("Exiting sending -1 to components \n");
    alarm(5);  // failsafe: kill if cleanup takes too long
}

// [chronos-sn-v2 D002] coordinator hold: SIGUSR1 arms a hold of CHRONOS_HOLD_MS (default 1000) at the next slot boundary
// (all acks of the current round received, next slot not yet sent). Logs CLOCK_MONOTONIC/CLOCK_REALTIME at hold start/end
// and the send times of the 3 slots before and the 5 slots after the hold.
static volatile sig_atomic_t hold_req = 0;
static void handle_hold(int signum) { (void) signum; hold_req = 1; }
static uint64_t ts_ns(clockid_t c);
// [chronos-sn-v2 n3iwf D004] tagged guest clock probe inside the hold: CHRONOS_HOLD_PROBE=<guest ip>:<port> (clockprobe.py
// serve). "pre" is sent and acknowledged before HOLD_START, "post" is sent after HOLD_END and before the next release,
// so both guest readings are taken while the slot is held.
// [n3iwf D012] comma-separated targets, probed in order at the same two points; the first target's line is unchanged,
// further targets log tag=<tag>@<ip:port>
#define MAX_PROBE 4
static int probe_socks[MAX_PROBE]; static char probe_names[MAX_PROBE][72]; static int n_probe = 0;
static int probe_sock = -1; static uint64_t probe_seq = 1000000;
static void hold_probe_one(const char * tag);
static void hold_probe(const char * tag) {
    char t[96];
    for (int i = 0; i < n_probe; i++) {
        probe_sock = probe_socks[i];
        if (i == 0) hold_probe_one(tag);
        else { snprintf(t, sizeof(t), "%s@%s", tag, probe_names[i]); hold_probe_one(t); }
    }
}
static void hold_probe_one(const char * tag) {
    if (probe_sock < 0) return;
    uint64_t seq = ++probe_seq, be = htobe64(seq); uint8_t buf[64];
    uint64_t tx = ts_ns(CLOCK_MONOTONIC);
    if (send(probe_sock, &be, 8, 0) != 8) { printf("HOLD_PROBE tag=%s seq=%lu send_failed\n", tag, seq); return; }
    while (1) {
        int n = recv(probe_sock, buf, sizeof(buf), 0);
        uint64_t rx = ts_ns(CLOCK_MONOTONIC);
        if (n < 24) { printf("HOLD_PROBE tag=%s seq=%lu timeout tx_ns=%lu\n", tag, seq, tx); return; }
        uint64_t rseq, gm, gr; memcpy(&rseq, buf, 8); memcpy(&gm, buf + 8, 8); memcpy(&gr, buf + 16, 8);
        if (be64toh(rseq) != seq) continue;   // late reply to an older probe
        printf("HOLD_PROBE tag=%s seq=%lu tx_ns=%lu rx_ns=%lu guest_mono_ns=%lu guest_real_ns=%lu\n", tag, seq, tx, rx,
               (unsigned long) be64toh(gm), (unsigned long) be64toh(gr));
        return;
    }
}
static uint64_t ts_ns(clockid_t c) { struct timespec t; clock_gettime(c, &t); return (uint64_t) t.tv_sec * 1000000000ull + t.tv_nsec; }

int main(int argc, char ** argv) {
    int slowdown = 0;
    int iterations = 0;
    struct timeval start, stop;

    // disable buffering so the logs appear when run in systemd
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    if (argc != 3) {
        printf("Usage: ./slotchecker <Slotchecker IP> <Component IP File>\n");
        return 1;
    }

    // initialise state
    memset(proxies, 0, sizeof(proxies));
    memset(components, 0, sizeof(components));

    read_in_components(argv[2]);

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGQUIT, handle_signal);
    signal(SIGUSR1, handle_hold);
    { const char * rp = getenv("CHRONOS_REQUIRED_PROXIES");
      if (rp) { char tmp[256]; strncpy(tmp, rp, sizeof(tmp) - 1); tmp[255] = 0;
        for (char * t = strtok(tmp, ","); t; t = strtok(NULL, ",")) { int id = atoi(t); if (id >= 0 && id < 100) required_proxy[id] = 1; }
        printf("Required proxies: %s\n", rp); } }
    { const char * hp = getenv("CHRONOS_HOLD_PROBE");
      if (hp) { char list[512]; strncpy(list, hp, sizeof(list) - 1); list[sizeof(list) - 1] = 0;
        for (char * e = strtok(list, ","); e && n_probe < MAX_PROBE; e = strtok(NULL, ",")) {
        char ip[64]; int port = 9123; const char * c = strchr(e, ':');
        size_t l = c ? (size_t) (c - e) : strlen(e); if (l > 63) l = 63; memcpy(ip, e, l); ip[l] = 0; if (c) port = atoi(c + 1);
        int s = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = inet_addr(ip);
        struct timeval tv = {0, 200000}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        if (connect(s, (struct sockaddr *) &a, sizeof(a)) != 0) { close(s); s = -1; }
        probe_socks[n_probe] = s; snprintf(probe_names[n_probe], sizeof(probe_names[0]), "%s:%d", ip, port); n_probe++;
        printf("Hold probe: %s:%d %s\n", ip, port, s < 0 ? "FAILED" : "ok"); } } }
    const char * ev_path = getenv("CHRONOS_EVENT_LOG"); FILE * ev_fp = NULL; uint64_t ev_n = 0;
    const char * pace_env = getenv("CHRONOS_MIN_ROUND_US"); const char * pace_file = getenv("CHRONOS_MIN_ROUND_FILE");
    uint64_t min_round_ns = (pace_env ? strtoull(pace_env, NULL, 10) : 0) * 1000ull, pace_n = 0, pace_over = 0, pace_over_max = 0, pace_t0 = 0;
    printf("Min round: %lu us%s%s\n", min_round_ns / 1000, pace_file ? ", budget file " : "", pace_file ? pace_file : "");
    const char * hold_env = getenv("CHRONOS_HOLD_MS");
    uint64_t hold_ns = (hold_env ? strtoull(hold_env, NULL, 10) : 1000) * 1000000ull;
    uint64_t sent_mono[4] = {0}; uint32_t sent_slot[4] = {0}; uint32_t nsent = 0; int post_hold = 0;

    strcpy(global_sc_ip, argv[1]); // TODO: security risk
    printf("Running global slot checker on %s:%u\n", global_sc_ip, GLOBAL_SC_RX_PORT);
    int sock = udp_socket_open(create_address(global_sc_ip, GLOBAL_SC_RX_PORT));

    // start things running
    uint8_t start_signal = 1;
    for (int i = 0; i < MAX_COMPONENT; i++) {
        if (! components[i])
            continue;
        printf("Starting component %d\n", i);
        int t = send(component_socks[i], &start_signal, sizeof(start_signal), 0);
        assert(t == sizeof(start_signal));
    }


    gslot = 2;

    while (1) {
        // get all the ACKs from the current slot
        int res = get_all_acks(sock, proxies, components);
        assert(res >= 0);

        // in slowdown mode, wait for 100ms before sending new slot
        if (slowdown)
            usleep(100000);

        if (hold_req) {
            hold_probe("pre");   // acknowledged before HOLD_START (the round's acks are all in: the guest is held)
            uint64_t m0 = ts_ns(CLOCK_MONOTONIC), r0 = ts_ns(CLOCK_REALTIME);
            for (int k = 3; k >= 1; k--)
                if (nsent >= (uint32_t) k) printf("HOLD_PRE slot=%u sent_mono_ns=%lu\n", sent_slot[(nsent - k) & 3], sent_mono[(nsent - k) & 3]);
            printf("HOLD_START next_slot=%u mono_ns=%lu real_ns=%lu hold_ns=%lu\n", gslot, m0, r0, hold_ns);
            struct timespec until = { (time_t) ((m0 + hold_ns) / 1000000000ull), (long) ((m0 + hold_ns) % 1000000000ull) };
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) != 0) {}
            uint64_t m1 = ts_ns(CLOCK_MONOTONIC), r1 = ts_ns(CLOCK_REALTIME);
            printf("HOLD_END next_slot=%u mono_ns=%lu real_ns=%lu held_mono_ns=%lu held_real_ns=%lu\n", gslot, m1, r1, m1 - m0, r1 - r0);
            hold_probe("post");  // sent after HOLD_END, before the next release (the slot is still held)
            post_hold = 5;
            hold_req = 0; // a SIGUSR1 during the hold does not queue a second hold
        }

        // [n3iwf D016] wall-time budget per virtual slot: CHRONOS_MIN_ROUND_US = minimum wall time between consecutive
        // releases (0/unset = upstream, release as soon as all acks are in). CHRONOS_MIN_ROUND_FILE = a file holding the
        // budget in us, re-read every 1000 releases (budget changes without restarting the coordinator, logged). A round
        // whose acks arrive after the budget is released at once and counted as an overrun; PACE lines every 1000 releases.
        if (min_round_ns || pace_file) {
            if (pace_file && pace_n == 0) {
                FILE * pf = fopen(pace_file, "r"); unsigned long v;
                if (pf) { if (fscanf(pf, "%lu", &v) == 1 && v * 1000ull != min_round_ns) {
                    min_round_ns = v * 1000ull; printf("PACE_SET budget_us=%lu next_slot=%u mono_ns=%lu\n", v, gslot, ts_ns(CLOCK_MONOTONIC)); }
                  fclose(pf); }
            }
            if (min_round_ns && nsent > 0) {
                uint64_t due = sent_mono[(nsent - 1) & 3] + min_round_ns, now = ts_ns(CLOCK_MONOTONIC);
                if (now < due) { struct timespec u = { (time_t) (due / 1000000000ull), (long) (due % 1000000000ull) };
                    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &u, NULL) != 0) {} }
                else if (post_hold != 5) { pace_over++; if (now - due > pace_over_max) pace_over_max = now - due; }   // a hold is not an overrun
            }
            if (pace_n == 0) pace_t0 = ts_ns(CLOCK_MONOTONIC);
            if (++pace_n == 1000) { uint64_t t1 = ts_ns(CLOCK_MONOTONIC);
                printf("PACE releases=1000 budget_us=%lu overruns=%lu max_over_us=%lu wall_us=%lu next_slot=%u mono_ns=%lu\n",
                    min_round_ns / 1000, pace_over, pace_over_max / 1000, (t1 - pace_t0) / 1000, gslot, t1);
                pace_n = 0; pace_over = 0; pace_over_max = 0; }
        }

        // send the new slot to all components
        for (int i = 0; i < MAX_COMPONENT; i++) {
            if (! components[i])
                continue;
            res = send(component_socks[i], &gslot, sizeof(gslot), 0);
            assert(res == sizeof(gslot));
        }

        // send the new slot to all proxies
        for (int i = 0; i < MAX_PROXY; i++) {
            if (! proxies[i])
                continue;
            res = send(proxy_socks[i], &gslot, sizeof(gslot), 0);
            if (res != sizeof(gslot)) {
                printf("Failed to send new slot to proxy %d\n", i);
                printf("Assuming it has crashed, so marking it as not connected\n");
                proxies[i] = 0;
            }
        }

        sent_mono[nsent & 3] = ts_ns(CLOCK_MONOTONIC); sent_slot[nsent & 3] = gslot;
        prev_rel_slot = last_rel_slot; last_rel_slot = gslot; nrel++;   // [n3iwf D045 patch 9]
        // [n3iwf D017] CHRONOS_EVENT_LOG=<path>: while <path>.on exists (checked every 1000 releases), one line per release:
        // "<slot> <release_mono_ns> c<id>:<ack_ns> ... p<id>:<ack_ns> ..." = the acks that completed the previous round
        if (ev_path && (ev_n++ % 1000) == 0) {
            char on[300]; snprintf(on, sizeof(on), "%s.on", ev_path); int want = access(on, F_OK) == 0;
            if (want && !ev_fp) { ev_fp = fopen(ev_path, "a"); if (ev_fp) { setvbuf(ev_fp, NULL, _IOFBF, 1 << 20); printf("EVLOG on %s next_slot=%u\n", ev_path, gslot); } }
            else if (!want && ev_fp) { fclose(ev_fp); ev_fp = NULL; printf("EVLOG off next_slot=%u\n", gslot); }
        }
        if (ev_fp) {
            fprintf(ev_fp, "%u %lu", gslot, sent_mono[nsent & 3]);
            for (int i = 0; i < MAX_COMPONENT; i++) if (components[i]) fprintf(ev_fp, " c%d:%lu", i, ev_ack_ns[1][i]);
            for (int i = 0; i < MAX_PROXY; i++) if (proxies[i]) fprintf(ev_fp, " p%d:%lu", i, ev_ack_ns[0][i]);
            fputc('\n', ev_fp);
        }
        if (post_hold > 0) { printf("HOLD_POST slot=%u sent_mono_ns=%lu\n", gslot, sent_mono[nsent & 3]); post_hold--; }
        nsent++;

        // increment the slot
        gslot++;

        // slot IDs 0 and 1 are reserved for special purposes
        if(gslot==0) {
            gslot=2;
            // check if we want deliberate slowdown
            if (access("/slowdown", F_OK) == 0 && slowdown == 0) {
                printf("Slowdown mode enabled\n");
                slowdown = 1;
            }
        }

        // check if we want to stop the slowdown
        if (slowdown == 1 && access("/slowdown", F_OK) != 0) {
            printf("Slowdown mode disabled\n");
            slowdown = 0;
        }

        if (iterations >= 1000) {
            // report the current dilation factor
            gettimeofday(&stop, NULL);
            uint64_t elapsed = (stop.tv_sec - start.tv_sec) * 1e6 + (stop.tv_usec - start.tv_usec);
            float dilationf = elapsed / 1e6;
            printf("Elapsed: %lu, Dilation factor: %.2f\n", elapsed, dilationf);
            iterations = 0;
        }

        if (iterations == 0) {
            // start time for next 1000 slots
            gettimeofday(&start, NULL);
        }

        iterations ++;
    }
}
