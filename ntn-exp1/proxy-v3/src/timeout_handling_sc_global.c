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
    /* [D005] CHRONOS_REQUIRED_PROXIES=1: a proxy is a required participant. Never resend the slot (a duplicate grant can start an extra
       pump step) and never drop it; log ATTEMPT_INVALID (the measurement attempt is invalid) and keep waiting for its ack. */
    static int required_proxies = -1;
    if (required_proxies < 0) { const char *e = getenv("CHRONOS_REQUIRED_PROXIES"); required_proxies = e && atoi(e) == 1; }
    if (required_proxies) {
        if (timeout_round == 6 || (timeout_round > 6 && timeout_round % 10 == 0)) {
            struct timespec tn; clock_gettime(CLOCK_MONOTONIC, &tn);
            for (int i = 0; i < MAX_PROXY; i++)
                if (proxies[i] == STATE_ACTIVE && ! proxy_acks[i])
                    printf("ATTEMPT_INVALID proxy=%d gslot=%u timeouts=%d mono_ns=%ld (required proxy silent; still waiting)\n", i, gslot,
                           timeout_round + 1, tn.tv_sec * 1000000000L + tn.tv_nsec);
        }
    } else if (timeout_round < 3) {
        ; // ignore
    } else if (timeout_round < 6) {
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
                printf("Proxy %d silent for %d timeouts, marking it as not connected\n", i, timeout_round + 1);
                proxies[i] = 0;
            }
    }

    // increment the timeout counter
    timeout_round++;
}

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
            printf("New proxy connected: ID %u, IP %s:%u\n", ack.id, inet_ntoa(client_addr.sin_addr), ntohs(client_addr.sin_port));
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
        if (ack.type == TYPE_PROXY && proxy_acks[ack.id] == 1) {
            printf("Error, duplicate ack received for proxy %u\n", ack.id);
            return 1;
        }
        if (ack.type == TYPE_COMPONENT && component_acks[ack.id] == 1) {
            printf("Error, duplicate ack received for component %u\n", ack.id);
            return 1;
        }

        // store the ack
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
    /* [D031] a line may be "IP ID": the component ID is given explicitly (Chronos endpoint hosts on the shared 192.168.99.0/24
       management network would all map to the same third-octet ID). A line with only "IP" keeps the upstream rule. */
    char line[256];
    while (fgets(line, sizeof(line), fptr)) {
        int explicit_id = -1;
        if (sscanf(line, "%99s %d", component_ip_str, &explicit_id) < 1)
            continue;
        int current_component = explicit_id >= 0 ? explicit_id : (uint8_t) ((inet_addr(component_ip_str) >> 16) & 0xFF) - 1  ;
        if (current_component < 0 || current_component >= MAX_COMPONENT) {
            printf("Component ID %d for %s out of range\n", current_component, component_ip_str);
            exit(1);
        }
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
static uint64_t ts_ns(clockid_t c) { struct timespec t; clock_gettime(c, &t); return (uint64_t) t.tv_sec * 1000000000ull + t.tv_nsec; }

// [chronos-sn-v2 D004] causal clock bracket: CHRONOS_BRACKET="ip:port[,ip:port...]" (guest gbracket responders). Called while the
// round is held (all participants acked the frozen slot): each guest reads CLOCK_MONOTONIC only after the request arrives.
#include <sys/time.h>
#define BRK_MAGIC 0x42524b54u
struct __attribute__((packed)) brk_req { uint32_t magic; uint32_t seq; };
struct __attribute__((packed)) brk_rep { uint32_t magic; uint32_t seq; uint64_t mono_ns; uint64_t real_ns; };
static void bracket(const char *phase, uint32_t round_slot) {
    static int sock = -1; static uint32_t seq = 0;
    const char *env = getenv("CHRONOS_BRACKET");
    if (! env || ! *env) return;
    if (sock < 0) {
        sock = socket(AF_INET, SOCK_DGRAM, 0);
        struct timeval tv = { 2, 0 }; setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    }
    char buf[512]; strncpy(buf, env, sizeof buf - 1); buf[sizeof buf - 1] = 0;
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char ip[64]; int port; if (sscanf(tok, "%63[^:]:%d", ip, &port) != 2) continue;
        struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, ip, &a.sin_addr);
        int ok = 0;
        for (int attempt = 0; attempt < 3 && ! ok; attempt++) {
            struct brk_req q = { BRK_MAGIC, ++seq }; struct brk_rep r;
            uint64_t t0 = ts_ns(CLOCK_MONOTONIC);
            sendto(sock, &q, sizeof q, 0, (struct sockaddr *) &a, sizeof a);
            for (;;) {
                ssize_t n = recv(sock, &r, sizeof r, 0);
                if (n < 0) break;   // timeout: next attempt
                if (n == sizeof r && r.magic == BRK_MAGIC && r.seq == q.seq) {
                    uint64_t t1 = ts_ns(CLOCK_MONOTONIC);
                    printf("BRACKET phase=%s next_slot=%u guest=%s seq=%u host_send_mono_ns=%lu host_recv_mono_ns=%lu guest_mono_ns=%lu guest_real_ns=%lu\n",
                           phase, round_slot, ip, q.seq, t0, t1, r.mono_ns, r.real_ns);
                    ok = 1; break;
                }
            }
        }
        if (! ok) printf("BRACKET phase=%s next_slot=%u guest=%s FAILED (no reply in 3 x 2 s)\n", phase, round_slot, ip);
    }
}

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

    strcpy(global_sc_ip, argv[1]); /* [D031] before read_in_components: the component sockets bind to global_sc_ip */
    read_in_components(argv[2]);

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGQUIT, handle_signal);
    signal(SIGHUP, handle_signal); /* [D031] tmux kill-session sends SIGHUP: tell components to go idle (0) instead of leaving guests frozen */
    signal(SIGUSR1, handle_hold);
    const char * hold_env = getenv("CHRONOS_HOLD_MS");
    uint64_t hold_ns = (hold_env ? strtoull(hold_env, NULL, 10) : 1000) * 1000000ull;
    uint64_t sent_mono[4] = {0}; uint32_t sent_slot[4] = {0}; uint32_t nsent = 0; int post_hold = 0;
    /* [D035] coordinator barrier: CHRONOS_BARRIER_PORT (default 40990; 0 = off) on 127.0.0.1 takes "BARRIER g_a=<slot> d=<rounds>
       hold_ms=<ms> ..." from the SN proxy: the round the proxy handled with coordinator slot g_a, plus d rounds, is withheld from
       every participant for hold_ms. g_a maps to the absolute send index of its most recent send (within the last 200 sends).
       Logged: BARRIER_ARM (index and lead), then the hold exactly as a SIGUSR1 hold, labelled with the barrier index. */
    const char * bp_env = getenv("CHRONOS_BARRIER_PORT");
    int bport = bp_env ? atoi(bp_env) : 40990, bsock = -1;
    uint32_t n_of_g[256] = {0}; int have_g[256] = {0};
    int64_t barrier_n = -1; uint64_t barrier_ms = 0, saved_hold_ns = 0; int barrier_hold = 0;
    if (bport > 0) {
        bsock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        struct sockaddr_in ba; memset(&ba, 0, sizeof ba); ba.sin_family = AF_INET; ba.sin_port = htons(bport);
        inet_pton(AF_INET, "127.0.0.1", &ba.sin_addr);
        if (bsock < 0 || bind(bsock, (struct sockaddr *) &ba, sizeof ba) != 0) { printf("BARRIER socket on 127.0.0.1:%d failed\n", bport); bsock = -1; }
        else printf("BARRIER listening on 127.0.0.1:%d\n", bport);
    }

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

        if (bsock >= 0) {   /* [D035] barrier arm from the proxy (checked every round, before the next grant) */
            char m[200]; int r;
            while ((r = recv(bsock, m, sizeof m - 1, 0)) > 0) {
                m[r] = 0; unsigned ga = 0; long d = 0; unsigned long long hm = 0;
                uint64_t mt = ts_ns(CLOCK_MONOTONIC);
                if (sscanf(m, "BARRIER g_a=%u d=%ld hold_ms=%llu", &ga, &d, &hm) == 3 && ga < 256 && have_g[ga] && nsent - n_of_g[ga] < 200 && d > 0) {
                    int64_t nb = (int64_t) n_of_g[ga] + d;
                    if (nb >= (int64_t) nsent && barrier_n < 0) {
                        barrier_n = nb; barrier_ms = hm;
                        printf("BARRIER_ARM msg=[%s] g_a=%u n_a=%u d=%ld barrier_n=%ld next_send_n=%u lead_rounds=%ld mono_ns=%lu\n", m, ga, n_of_g[ga], d,
                               (long) nb, nsent, (long) (nb - nsent), mt);
                    } else
                        printf("BARRIER_REJECT msg=[%s] barrier_n=%ld next_send_n=%u armed=%ld mono_ns=%lu\n", m, (long) nb, nsent, (long) barrier_n, mt);
                } else
                    printf("BARRIER_REJECT msg=[%s] (unparsed, unknown slot or stale) next_send_n=%u mono_ns=%lu\n", m, nsent, mt);
            }
            if (barrier_n >= 0 && (int64_t) nsent == barrier_n) {
                barrier_hold = 1; hold_req = 1; saved_hold_ns = hold_ns; hold_ns = barrier_ms * 1000000ull;
                printf("BARRIER_HOLD barrier_n=%ld withheld_slot=%u last_sent_n=%u last_sent_slot=%u\n", (long) barrier_n, gslot, nsent - 1,
                       sent_slot[(nsent - 1) & 3]);
                barrier_n = -1;
            }
        }

        if (hold_req) {
            bracket("pre", gslot);    // all acks in, next slot not sent: guests frozen
            const char * hold_file = barrier_hold ? NULL : getenv("CHRONOS_HOLD_FILE");   // per-hold override (ms), read when the hold fires
            FILE * hf = hold_file ? fopen(hold_file, "r") : NULL;
            if (hf) { unsigned long long ms; if (fscanf(hf, "%llu", &ms) == 1) hold_ns = ms * 1000000ull; fclose(hf); }
            uint64_t m0 = ts_ns(CLOCK_MONOTONIC), r0 = ts_ns(CLOCK_REALTIME);
            for (int k = 3; k >= 1; k--)
                if (nsent >= (uint32_t) k) printf("HOLD_PRE slot=%u sent_mono_ns=%lu\n", sent_slot[(nsent - k) & 3], sent_mono[(nsent - k) & 3]);
            printf("HOLD_START next_slot=%u mono_ns=%lu real_ns=%lu hold_ns=%lu\n", gslot, m0, r0, hold_ns);
            struct timespec until = { (time_t) ((m0 + hold_ns) / 1000000000ull), (long) ((m0 + hold_ns) % 1000000000ull) };
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) != 0) {}
            uint64_t m1 = ts_ns(CLOCK_MONOTONIC), r1 = ts_ns(CLOCK_REALTIME);
            printf("HOLD_END next_slot=%u mono_ns=%lu real_ns=%lu held_mono_ns=%lu held_real_ns=%lu\n", gslot, m1, r1, m1 - m0, r1 - r0);
            bracket("post", gslot);   // still held: the next slot is sent only after both replies
            post_hold = 5;
            if (barrier_hold) hold_ns = saved_hold_ns;   /* [review] a barrier does not change the SIGUSR1 hold length */
            barrier_hold = 0;
            hold_req = 0; // a SIGUSR1 during the hold does not queue a second hold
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
        n_of_g[gslot] = nsent; have_g[gslot] = 1;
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
