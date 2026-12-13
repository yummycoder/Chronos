#include<stdio.h>
#include<stdlib.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <assert.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include <arpa/inet.h>  // Include this header for fixed-width integer types
#include <signal.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
// master connects to slave and and receives the slot completion status
#define SHARED_MEM_SIZE 4 // Size of shared memory (in bytes)
#define PORT 8080
#define SERVER_PORT 6000

#define MAXLINE 1024
typedef struct {
    char *shmPath;
    void *sharedMem;
    uint64_t size;
    int mapped;
} Host;

#define TYPE_PROXY 1
#define TYPE_COMPONENT 2
typedef struct __attribute__((__packed__)) slot_checker_ack {
    uint8_t type;
    uint32_t id;
    uint8_t slot;
} slot_checker_ack_t;

int16_t slot = 2;

// Function to create a new host mapper
Host* NewHost(const char *shmPath) {
    struct stat st;
    if (stat(shmPath, &st) != 0) {
        perror("stat file");
        return NULL;
    }

    Host *host = (Host *)malloc(sizeof(Host));
    if (!host) {
        perror("malloc");
        return NULL;
    }

    host->shmPath = strdup(shmPath);
    if (!host->shmPath) {
        perror("strdup");
        free(host);
        return NULL;
    }

    host->sharedMem = NULL;
    host->size = 0;
    host->mapped = 0;
    return host;
}

// Function to map the shared memory into the program memory space
int Map(Host *host) {
    int fd = open(host->shmPath, O_RDWR);
    if (fd == -1) {
        perror("open device file");
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) == -1) {
        perror("stat file");
        close(fd);
        return -1;
    }

    void *sharedMem = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (sharedMem == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return -1;
    }

    host->mapped = 1;
    host->sharedMem = sharedMem;
    host->size = st.st_size;
    close(fd);
    return 0;
}

// Function to unmap the shared memory
int Unmap(Host *host) {
    if (munmap(host->sharedMem, host->size) == -1) {
        perror("munmap");
        return -1;
    }
    host->mapped = 0;
    return 0;
}

// Function to get the size of the shared memory space
uint64_t Size(Host *host) {
    return host->size;
}

// Function to get the device path of the shared memory file
const char* DevPath(Host *host) {
    return host->shmPath;
}

// Function to return the already mapped shared memory, panics if Map() didn't succeed
void* SharedMem(Host *host) {
    if (!host->mapped) {
        fprintf(stderr, "tried to access non-mapped memory\n");
        exit(EXIT_FAILURE);
    }
    return host->sharedMem;
}

// Function to ensure the changes made to the shared memory are synced
int Sync(Host *host) {
    if (msync(host->sharedMem, host->size, MS_SYNC) == -1) {
        perror("msync");
        return -1;
    }
    return 0;
}

// Function to write data to shared memory
void WriteToSharedMem(Host *host, const char *data) {
    if (!host->mapped) {
        fprintf(stderr, "tried to write to non-mapped memory\n");
        exit(EXIT_FAILURE);
    }

    size_t data_len = strlen(data) + 1; // Include null terminator
    if (data_len > host->size) {
        fprintf(stderr, "data is too large to fit in shared memory\n");
        exit(EXIT_FAILURE);
    }

    memcpy(host->sharedMem, data, data_len);
}

// Function to read data from shared memory
void ReadFromSharedMem(Host *host, char *buffer, size_t buffer_size) {
    if (!host->mapped) {
        fprintf(stderr, "tried to read from non-mapped memory\n");
        exit(EXIT_FAILURE);
    }

    size_t data_len = strnlen((char*)host->sharedMem, host->size);
    if (data_len >= buffer_size) {
        fprintf(stderr, "buffer is too small to hold the data\n");
        exit(EXIT_FAILURE);
    }

    memcpy(buffer, host->sharedMem, data_len);
    buffer[data_len] = '\0'; // Null terminate the buffer
}


/* [n3iwf D045] the last ack sent (successful or type 3) and where it went: re-sent when the coordinator repeats the
 * release this slot checker already acted on (the coordinator resends a round's release after timeouts; a repeat means
 * our ack was lost, so the round must not run twice) */
static slot_checker_ack_t last_ack; static int last_ack_fd = -1; static struct sockaddr_in last_ack_to;
static void remember_ack(int fd, const slot_checker_ack_t *a, const struct sockaddr_in *to) { last_ack = *a; last_ack_fd = fd; last_ack_to = *to; }
int send_to_switch(int client_fd, int num_to_send, struct sockaddr_in servaddr){

    slot_checker_ack_t ack;
    ack.type = (uint8_t) TYPE_COMPONENT;
    ack.id = (uint32_t) num_to_send;
    ack.slot = (uint8_t) slot;
    sendto(client_fd, &ack, sizeof(ack), MSG_CONFIRM, (const struct sockaddr *) &servaddr, sizeof(servaddr));
    remember_ack(client_fd, &ack, &servaddr);
    return 0;
}
/* [n3iwf D045] v repeats the release we last acted on (= the slot our pending ack carries): re-ack, keep waiting */
/* Release values cycle 2..255 (254 values); 0 = exit and 1 = start are never repeats. A value 1..8 steps BEHIND the
 * last acked release (a resend overtaken by the next release) is dropped without an ack: it must not run a slot. */
static int repeat_release(uint8_t v) {
    if (last_ack_fd < 0 || v < 2 || last_ack.slot < 2) return 0;
    int behind = ((int) last_ack.slot - (int) v + 254) % 254;
    if (behind == 0) {
        sendto(last_ack_fd, &last_ack, sizeof(last_ack), MSG_CONFIRM, (const struct sockaddr *) &last_ack_to, sizeof(last_ack_to));
        printf("REPEAT_RELEASE %u: ack re-sent (type %u)\n", (unsigned) v, (unsigned) last_ack.type);
        return 1;
    }
    if (behind <= 8) { printf("OLD_RELEASE %u behind last acked %u: dropped\n", (unsigned) v, (unsigned) last_ack.slot); return 1; }
    return 0;
}


static const char *bind_ip = NULL; /* n3iwf bed: argv[3] = own component IP; the Chronos proxy runs on the same host on 10.3.1.1:4322 */
int bind_for_switch(int port){
    int sock;
    assert((sock = socket(AF_INET, SOCK_DGRAM, 0)) >= 0);

    struct sockaddr_in servaddr;
    memset(&servaddr, 0, sizeof(servaddr));

    // Filling server information
    servaddr.sin_family = AF_INET; // IPv4
    servaddr.sin_addr.s_addr = bind_ip ? inet_addr(bind_ip) : INADDR_ANY;
    servaddr.sin_port = htons(port);

    // Bind the socket with the server address
    if (bind(sock, (const struct sockaddr *)&servaddr, sizeof(servaddr)) < 0) {
        printf("Failed to bind socket");
        return 1;
    }

    return sock;
}

long long int accept_from_switch(int client_fd){
    int n;
    uint8_t num;
    uint8_t received_num;
    do {
    if (recvfrom(client_fd,&received_num, sizeof(received_num), MSG_WAITALL, NULL, NULL) == -1) {
    perror("recvfrom failed");
    return 1;
    }
    } while (repeat_release(received_num));   /* D045: repeated release = lost ack, not a new slot */

    slot = received_num;
    if(received_num == 0){
      printf("exit received from switch \n", received_num);
      return -1;
    }



    printf("Received %d from switch \n", received_num);
    return received_num ;
}


int connect_to_switch_udp(){
    int sockfd;
    char *hello = "Hello from client";
    // Creating socket file descriptor
    if ( (sockfd = socket(AF_INET, SOCK_DGRAM, 0)) < 0 ) {
        printf("Failed to create socket");
        return 1;
    }
    return sockfd;

}

// Function to create and bind a socket
int create_socket(struct sockaddr_in *address, int port) {
    int sockfd;
    int opt = 1;

    // Creating socket file descriptor
    if ((sockfd = socket(AF_INET, SOCK_STREAM, 0)) == 0) {
        perror("Socket creation failed");
        exit(EXIT_FAILURE);
    }

    // Setting options for the socket
    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR | SO_REUSEPORT, &opt, sizeof(opt))) {
        perror("setsockopt");
        exit(EXIT_FAILURE);
    }

    address->sin_family = AF_INET;
    address->sin_addr.s_addr = INADDR_ANY;
    address->sin_port = htons(port);

    // Bind the socket to the network address and port
    if (bind(sockfd, (struct sockaddr *)address, sizeof(*address)) < 0) {
        perror("Bind failed");
        close(sockfd);
        exit(EXIT_FAILURE);
    }

    return sockfd;
}

// Function to send data
void send_data(int sockfd, const char *message) {
    send(sockfd, message, strlen(message), 0);
    printf("Message sent: %s\n", message);
}

// Function to receive data
void receive_data(int sockfd) {
    char buffer[MAXLINE] = {0};
    int n;

    n = recv(sockfd, buffer, MAXLINE, 0);
    if (n < 0) {
        perror("Receive failed");
        return;
    }

    buffer[n] = '\0'; // Null-terminate the received string
    //printf("Message received: %s\n", buffer);
}





// Global flag to control the loop
volatile sig_atomic_t keep_running = 1;

/* [n3iwf D020] per-round fence: CHRONOS_FENCE_CGROUP=<cgroup v2 dir of the guest's vCPU threads> (e.g. the libvirt
 * subtree of the qemu scope). When the guest's slot is complete (state F) the guest is frozen (cgroup.freeze=1, waited
 * until cgroup.events says frozen) BEFORE the ack is sent, and thawed after the release arrives, BEFORE the state goes
 * back to S. So an ack means: no guest execution, hence no delivery or ACK inside the guest, until the next release.
 * Always thawed on exit. FENCE lines every 1000 rounds: mean/max freeze and thaw latency. */
static int fence_fd = -1, fence_evfd = -1, fence_required = 0; static char fence_ev[600]; static uint64_t fence_guard_ns = 1000000000ull;
static uint64_t f_n = 0, f_sum[2] = {0, 0}, f_max[2] = {0, 0}, f_slow = 0;
static uint64_t ev_fz0 = 0, ev_fz1 = 0, ev_ack = 0, ev_rel = 0;   /* this round: freeze start/done, ack sent, release received */
static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t) t.tv_sec * 1000000000ull + t.tv_nsec; }
/* returns 1 when the requested state (frozen / thawed) is confirmed by cgroup.events, 0 otherwise (write/read failure or
 * guard timeout). D023: a failed freeze must not be acknowledged as a frozen round (see the main loop). */
static int fence(int on) {
    if (fence_fd < 0) return !fence_required || !on;   /* required but unavailable: every freeze fails */
    uint64_t t0 = mono_ns(); int ok = 0;
    if (pwrite(fence_fd, on ? "1" : "0", 1, 0) != 1) { perror("fence write"); printf("FENCE_FAIL write on=%d mono_ns=%lu\n", on, mono_ns()); if (on) ev_fz1 = 0; return 0; }
    for (;;) {
        char b[256]; int n = fence_evfd >= 0 ? (int) pread(fence_evfd, b, sizeof(b) - 1, 0) : -1;
        if (n <= 0) { printf("FENCE_FAIL events read on=%d mono_ns=%lu\n", on, mono_ns()); break; }
        b[n] = 0;
        char * q = strstr(b, "frozen "); if (q && (q[7] == '1') == (on != 0)) { ok = 1; break; }
        if (mono_ns() - t0 > fence_guard_ns) {   /* 1 s guard (was 50 ms: 6 unfenced acks in f4): a slow freeze delays the ack
                                                   instead of breaking the fence; each event logged (the ack is then NOT fenced) */
            f_slow++; printf("FENCE_GUARD on=%d start_ns=%lu mono_ns=%lu\n", on, t0, mono_ns()); break; }
    }
    uint64_t d = mono_ns() - t0; f_sum[on ? 0 : 1] += d; if (d > f_max[on ? 0 : 1]) f_max[on ? 0 : 1] = d;
    if (on) { ev_fz0 = t0; ev_fz1 = t0 + d; }
    else {
        if (ev_fz1 && ev_rel > ev_fz1 && ev_rel - ev_fz1 > 100000000ull)   /* a frozen period > 100 ms (a coordinator hold): its events */
            printf("FENCE_LONG freeze_start_ns=%lu frozen_ns=%lu ack_sent_ns=%lu release_rx_ns=%lu thaw_done_ns=%lu\n", ev_fz0, ev_fz1, ev_ack, ev_rel, t0 + d);
        ev_fz1 = 0;
    }
    if (!on && ++f_n == 1000) {
        printf("FENCE rounds=1000 freeze_mean_us=%lu freeze_max_us=%lu thaw_mean_us=%lu thaw_max_us=%lu slow=%lu mono_ns=%lu\n",
               f_sum[0] / 1000000, f_max[0] / 1000, f_sum[1] / 1000000, f_max[1] / 1000, f_slow, mono_ns());
        f_n = 0; f_sum[0] = f_sum[1] = f_max[0] = f_max[1] = 0; f_slow = 0;
    }
    return ok;
}



/* [n3iwf D020 review] wait for the release after the ack. Returns the slot byte, 0 (coordinator exit), or -2 when the
 * process is being stopped (no release: the caller thaws and exits without starting a slot). While frozen, a release
 * missing for 10 s thaws the guest (logged FENCE_TIMEOUT; it stays in held time 'F' until the release, as unfenced). */
static int wait_release(int fd) {
    struct timeval tv = {10, 0}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    for (;;) {
        uint8_t v; ssize_t r = recvfrom(fd, &v, 1, 0, NULL, NULL);
        if (r == 1 && repeat_release(v)) continue;   /* D045: repeated release = lost ack, not a new slot */
        if (r == 1) { tv.tv_sec = 0; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)); if (v) printf("Received %d from switch \n", v); return v; }
        if (!keep_running) return -2;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && fence_fd >= 0) {
            printf("FENCE_TIMEOUT no release for 10 s: guest thawed (held time) mono_ns=%lu\n", mono_ns()); fence(0); }
    }
}

/* [D054] cq barrier shared with cq.c */
struct cqshm { volatile uint64_t req_round, req_tsc, done_round, done_tsc, sent_total, max_backlog; };
static struct cqshm *cq = NULL; static int cq_tscfd = -1;
// Signal handler for SIGINT (Ctrl+C)
void handle_sigint(int sig) {
    keep_running = 0;
}

int main(int argc, char *argv[]){
    int  c_id = atoi(argv[1]);
    const char *shmPath = "/dev/shm/my-little-shared-memory";
    Host *host = NewHost(shmPath);

    if (!host) {
        return 1;
    }

    if (Map(host) != 0) {
        free(host);
        return 1;
    }

    char mbuffer[256];

    int server_fd, new_socket, valread;
    struct sockaddr_in address;
    int opt = 1;
    int addrlen = sizeof(address);
    char buffer[1024] = {0};
    setvbuf(stdout, NULL, _IOLBF, 0);  /* n3iwf bed: log is piped to tee; release counts are read from it */
    bind_ip = argc > 3 ? argv[3] : NULL;
    { const char * fc = getenv("CHRONOS_FENCE_CGROUP"); const char * fg = getenv("CHRONOS_FENCE_GUARD_MS");
      if (fg && *fg) fence_guard_ns = strtoull(fg, NULL, 10) * 1000000ull;
      if (fc && *fc) { fence_required = 1;   /* D023: a requested fence is required: when it cannot be confirmed, the round is reported invalid */ char fz[600]; snprintf(fz, sizeof(fz), "%s/cgroup.freeze", fc); snprintf(fence_ev, sizeof(fence_ev), "%s/cgroup.events", fc);
        fence_fd = open(fz, O_WRONLY); fence_evfd = open(fence_ev, O_RDONLY);
        if (fence_evfd < 0 && fence_fd >= 0) { close(fence_fd); fence_fd = -1; }
        printf("Fence cgroup: %s %s\n", fc, fence_fd < 0 ? "FAILED" : "ok"); fence(0); } }
    { const char *cs = getenv("CHRONOS_CQ_SHM");
      if (cs && *cs) { int f = open(cs, O_RDWR); cq_tscfd = open("/proc/global_tsc", O_RDONLY);
        if (f >= 0 && cq_tscfd >= 0) { cq = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0); if (cq == MAP_FAILED) cq = NULL; }
        printf("CQ barrier %s: %s\n", cs, cq ? "on" : "FAILED"); } }
    int from_slave_fd = bind_for_switch(PORT);
    int switch_fd = connect_to_switch_udp();

    struct sockaddr_in servaddr;
    memset(&servaddr, 0, sizeof(servaddr));

    // Filling server information
    servaddr.sin_family = AF_INET;
    servaddr.sin_port = htons(SERVER_PORT);
    servaddr.sin_addr.s_addr = inet_addr(argc > 2 ? argv[2] : "10.4.1.1"); /* n3iwf bed: coordinator IP as argv[2] */
    int port = 4322;
    int from_switch_fd = bind_for_switch(port);
    int new_value = 1;

    struct sigaction sa;

    // Set up the sigaction structure to handle SIGINT
    sa.sa_handler = handle_sigint;
    sa.sa_flags = 0; // No special flags
    sigemptyset(&sa.sa_mask); // Do not block additional signals during the handler

    // Set up the SIGINT signal handler
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGHUP, &sa, NULL);   /* D020 review: every stop path thaws */
    signal(SIGPIPE, SIG_IGN);
    accept_from_switch(from_switch_fd);
    printf("Switch connected \n");
    sleep(1);
    WriteToSharedMem(host,"S");
    if (Sync(host) != 0) {
        fprintf(stderr, "Failed to sync memory\n");
        }
    while (keep_running) {
        ReadFromSharedMem(host, mbuffer, sizeof(mbuffer));
      //  printf("Read from shared memory: %c\n", mbuffer[0]);
        if(mbuffer[0]=='F'){
//           printf("Slot finished \n");
  //         printf("Sending info to switch\n");
            int frozen_ok = fence(1);   /* D020: guest stopped before the ack */
            if (!frozen_ok && fence_required) {
                /* D023: not confirmed frozen -> bounded cleanup (thaw, max one guard interval) and an invalid-round ack
                 * (type 3) instead of the successful one; the coordinator records ATTEMPT_INVALID fence_failed */
                int th = fence(0);
                printf("FENCE_FAIL_ACK slot=%u thawed=%d mono_ns=%lu\n", (unsigned) slot, th, mono_ns());
                slot_checker_ack_t fa; fa.type = 3; fa.id = (uint32_t) c_id; fa.slot = (uint8_t) slot;
                sendto(switch_fd, &fa, sizeof(fa), MSG_CONFIRM, (const struct sockaddr *) &servaddr, sizeof(servaddr));
                remember_ack(switch_fd, &fa, &servaddr);
            } else {
                /* [D054] CHRONOS_CQ_SHM: the host's coordinator-driven delay queue (cq) must have sent every packet
                 * due by this round's end (the frozen virtual TSC) before the round is acknowledged */
                if (cq) {
                    char tb[32]; ssize_t tn = pread(cq_tscfd, tb, sizeof(tb) - 1, 0); tb[tn > 0 ? tn : 0] = 0;
                    cq->req_tsc = strtoull(tb, NULL, 10); __sync_synchronize(); cq->req_round++;
                    uint64_t w0 = mono_ns();
                    while (cq->done_round != cq->req_round && keep_running) {
                        if (mono_ns() - w0 > 1000000000ull) { printf("CQ_LATE round=%lu tsc=%lu no drain within 1 s mono_ns=%lu\n", (unsigned long)cq->req_round, (unsigned long)cq->req_tsc, mono_ns()); break; }
                    }
                }
                send_to_switch(switch_fd, c_id, servaddr);
            }
            ev_ack = mono_ns();
    //        printf("Waiting for switch to complete\n");
            int res = fence_fd >= 0 ? wait_release(from_switch_fd) : accept_from_switch(from_switch_fd);
            if (res == -2) break;                       /* stopping: no release, no slot; thawed below */
            if (fence_fd >= 0) { slot = res; if (res == 0) { printf("exit received from switch \n"); res = -1; } }
        //    printf("Switch completed\n");
          //  printf("Unfreeze the time\n");
            ev_rel = mono_ns();
            fence(0);   /* D020: guest runs again before its next slot starts */
            { /* D038 diagnosis: a slot start must follow the timer's 'F'; log any S write over another state or
               * within 400 us of the previous one (dn showed rounds with two consecutive 'S' ticks = 11 running ticks) */
              static unsigned long last_s = 0; char cur = ((volatile char *) host->sharedMem)[0]; unsigned long now = mono_ns();
              if (cur != 'F' || (last_s && now - last_s < 400000))
                  printf("S_ANOMALY state=%c dt_since_last_S_us=%lu slot=%u res=%d mono_ns=%lu\n", cur ? cur : '0',
                         last_s ? (now - last_s) / 1000 : 0, (unsigned) slot, res, now);
              last_s = now; }
            WriteToSharedMem(host,"S");
            if (Sync(host) != 0) {
            fprintf(stderr, "Failed to sync memory\n");
            }
            if(res == -1){
            WriteToSharedMem(host,"I");

            res=accept_from_switch(from_switch_fd);
            while(res!=1){
               sleep(1);
               res=accept_from_switch(from_switch_fd);
               }
           WriteToSharedMem(host,"S");
           printf("Switch connected \n");
           }
            }
        else{
            usleep(1);
        }
        }
    fence(0);
    printf("Exiting\n");
    close(new_socket);
    close(server_fd);
    WriteToSharedMem(host,"I");
    if (Unmap(host) != 0) {
        fprintf(stderr, "Failed to unmap memory\n");
    }

    free(host->shmPath);
    free(host);

    return 0;
}
