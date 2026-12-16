/* RTSP server: descriptor ownership.
 *
 * The real src/rtsp/rtsp.c, rtp.c and mime.c run a server on loopback;
 * rtsp_testwrap.h (force-included into them) routes every descriptor the
 * server creates or closes through the tracker below. A close of a
 * descriptor the server does not own -- a second or third close of one
 * socket, which can hit a number another thread has been given again --
 * is a violation, counted deterministically. Failures of dup, fdopen and
 * the per-slot transmit buffer can be injected.
 *
 * Covered: unauthenticated and authenticated DESCRIBE (and a wrong
 * password), a client closing right after the first response line, EOF in
 * the middle of a request, a client gone before the reply, repeated
 * connections, a thread holding and checking its own descriptors while
 * connections come and go (reuse pressure), a full connection pool, and
 * the failure of each dup, each fdopen and the buffer allocation. Every
 * case also checks that the server owns no connection descriptor
 * afterwards (no leak) and still answers. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "rtsp/rtsp_server.h"

/* ------------------------------------------------------------------ */
/* the descriptor tracker behind rtsp_testwrap.h                      */
#define MAXFD 4096
static pthread_mutex_t fdt_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char owned[MAXFD];         /* created by the server, not yet closed */
static int violations, closes;
static int fail_dup_at = -1, fail_fdopen_at = -1, fail_txbuf;  /* injected failures */
static int dup_calls, fdopen_calls;

static void own(int fd) {
    if (fd < 0 || fd >= MAXFD) return;
    pthread_mutex_lock(&fdt_lock);
    owned[fd] = 1;
    pthread_mutex_unlock(&fdt_lock);
}

/* called before the real close: a descriptor the server does not own is a
   violation (and is not closed, so the test's own descriptors survive) */
static int disown(int fd) {
    int ok = 0;
    pthread_mutex_lock(&fdt_lock);
    closes++;
    if (fd >= 0 && fd < MAXFD && owned[fd]) {
        owned[fd] = 0;
        ok = 1;
    } else {
        violations++;
        fprintf(stderr, "VIOLATION: close of fd %d the server does not own\n", fd);
    }
    pthread_mutex_unlock(&fdt_lock);
    return ok;
}

int fdt_close(int fd) {
    if (!disown(fd)) { errno = EBADF; return -1; }
    return close(fd);
}

int fdt_fclose(FILE *f) {
    int fd = fileno(f);
    if (!disown(fd)) {
        /* free the FILE without touching the descriptor: a fresh one is
           opened in its place, then closed by fclose */
        int keep = dup(fd);
        int r = fclose(f);
        if (keep >= 0) { dup2(keep, fd); close(keep); }
        errno = EBADF;
        (void)r;
        return EOF;
    }
    return fclose(f);
}

int fdt_dup(int fd) {
    int n = __atomic_fetch_add(&dup_calls, 1, __ATOMIC_SEQ_CST);
    if (n == fail_dup_at) { errno = EMFILE; return -1; }
    int r = dup(fd);
    own(r);
    return r;
}

FILE *fdt_fdopen(int fd, const char *mode) {
    int n = __atomic_fetch_add(&fdopen_calls, 1, __ATOMIC_SEQ_CST);
    if (n == fail_fdopen_at) { errno = ENOMEM; return NULL; }
    return fdopen(fd, mode);
}

int fdt_accept(int fd, struct sockaddr *a, socklen_t *l) {
    int r = accept(fd, a, l);
    own(r);
    return r;
}

int fdt_socket(int d, int t, int p) {
    int r = socket(d, t, p);
    own(r);
    return r;
}

void *fdt_malloc(size_t n) {
    if (fail_txbuf && n == 64 * 1024) { fail_txbuf = 0; errno = ENOMEM; return NULL; }
    return malloc(n);
}

static int owned_count(void) {
    int n = 0;
    pthread_mutex_lock(&fdt_lock);
    for (int i = 0; i < MAXFD; i++) n += owned[i];
    pthread_mutex_unlock(&fdt_lock);
    return n;
}

/* divinus' encoder hook, not reached without a stream */
void request_idr(void) {}

/* ------------------------------------------------------------------ */
static int starts(const char *b, const char *prefix) { return !strncmp(b, prefix, strlen(prefix)); }

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int port;
static int base_owned;      /* the listening socket */

static int conn(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = {3, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (connect(s, (struct sockaddr *)&a, sizeof(a))) { close(s); return -1; }
    return s;
}

static void sendall(int s, const char *m) {
    size_t n = strlen(m);
    while (n) {
        ssize_t w = send(s, m, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        m += w; n -= w;
    }
}

/* read until "\r\n" (first_line) or the end of the headers + body, or
   EOF/timeout; returns the bytes read */
static int recv_until(int s, char *buf, int max, const char *end) {
    int n = 0;
    buf[0] = 0;
    while (n < max - 1) {
        ssize_t r = recv(s, buf + n, max - 1 - n, 0);
        if (r <= 0) break;
        n += r;
        buf[n] = 0;
        if (strstr(buf, end)) {
            /* a body announced by Content-Length is read in full */
            char *cl = strcasestr(buf, "Content-Length:"), *hdr_end = strstr(buf, "\r\n\r\n");
            if (!strcmp(end, "\r\n\r\n") && cl && hdr_end) {
                int want = (int)(hdr_end + 4 - buf) + atoi(cl + 15);
                while (n < want && n < max - 1 && (r = recv(s, buf + n, max - 1 - n, 0)) > 0) { n += r; buf[n] = 0; }
            }
            break;
        }
    }
    return n;
}

/* wait until the server has dropped every connection descriptor */
static int settle(void) {
    for (int i = 0; i < 300; i++) {
        if (owned_count() == base_owned) return 1;
        usleep(10000);
    }
    return 0;
}

static const char *DESCRIBE = "DESCRIBE rtsp://127.0.0.1/ RTSP/1.0\r\nCSeq: 2\r\n\r\n";
/* "testuser:testpass" -- placeholder credentials of this test */
static const char *DESCRIBE_AUTH = "DESCRIBE rtsp://127.0.0.1/ RTSP/1.0\r\nCSeq: 3\r\n"
                                   "Authorization: Basic dGVzdHVzZXI6dGVzdHBhc3M=\r\n\r\n";
static const char *DESCRIBE_BADPW = "DESCRIBE rtsp://127.0.0.1/ RTSP/1.0\r\nCSeq: 4\r\n"
                                    "Authorization: Basic dGVzdHVzZXI6d3Jvbmc=\r\n\r\n";

/* one full unauthenticated exchange: the server is alive and well */
static int healthy(void) {
    char b[2048];
    int s = conn();
    if (s < 0) return 0;
    sendall(s, DESCRIBE);
    recv_until(s, b, sizeof(b), "\r\n\r\n");
    close(s);
    return starts(b, "RTSP/1.0 401 Unauthorized\r\nCSeq: 2\r\n");
}

static void after(const char *name) {
    CHECK(settle(), "%s: no connection descriptor left (owned %d, want %d)", name, owned_count(), base_owned);
    CHECK(healthy(), "%s: the server still answers", name);
    CHECK(settle(), "%s: health probe released", name);
}

/* ------------------------------------------------------------------ */
/* reuse pressure: hold descriptors of our own and keep checking that each
   still refers to the very pipe it was opened as */
static volatile int pressure_run;
static int pressure_broken;
static void *pressure(void *arg) {
    (void)arg;
    enum { K = 8 };
    int fd[K][2];
    struct stat st[K];
    while (pressure_run) {
        for (int i = 0; i < K; i++) {
            if (pipe(fd[i])) { fd[i][0] = fd[i][1] = -1; continue; }
            fstat(fd[i][0], &st[i]);
        }
        usleep(200);
        for (int i = 0; i < K; i++) {
            struct stat now;
            if (fd[i][0] < 0) continue;
            if (fstat(fd[i][0], &now) || now.st_ino != st[i].st_ino ||
                fcntl(fd[i][1], F_GETFD) < 0) {
                __atomic_add_fetch(&pressure_broken, 1, __ATOMIC_SEQ_CST);
            }
            close(fd[i][0]);
            close(fd[i][1]);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
int main(void) {
    char b[4096];
    signal(SIGPIPE, SIG_IGN);           /* as divinus' main() */
    setvbuf(stdout, NULL, _IONBF, 0);

    /* a free port */
    {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = {.sin_family = AF_INET};
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t l = sizeof(a);
        bind(s, (struct sockaddr *)&a, sizeof(a));
        getsockname(s, (struct sockaddr *)&a, &l);
        port = ntohs(a.sin_port);
        close(s);
    }
    rtsp_handle h = rtsp_create(RTSP_MAXIMUM_CONNECTIONS, port, 1);
    CHECK(h != NULL, "server created");
    if (!h) return 1;
    rtsp_configure_auth(h, "testuser", "testpass");
    usleep(300000);                     /* the server thread binds the port */
    base_owned = owned_count();
    CHECK(base_owned == 1, "only the listening socket owned at the start (%d)", base_owned);

    /* RTSPFD_ONLY=segments: only the incident's client, once, then the
       verdict -- to show the unfixed server dying of exactly this */
    if (getenv("RTSPFD_ONLY") && !strcmp(getenv("RTSPFD_ONLY"), "segments")) {
        int s = conn();
        sendall(s, "DESCRIBE rtsp://127.0.0.1/ RTSP/1.0\r\n");
        usleep(30000);
        sendall(s, "CSeq: 2\r\n");
        usleep(30000);
        sendall(s, "\r\n");
        recv_until(s, b, sizeof(b), "\r\n");
        close(s);
        CHECK(healthy(), "the server survives a request in three segments");
        printf("rtsp-fd (segments only): %d checks, %d failures\n", checks, fails);
        return fails != 0;
    }

    /* the buffer allocation fails for the very first slot */
    fail_txbuf = 1;
    {
        int s = conn();
        sendall(s, DESCRIBE);
        int n = recv_until(s, b, sizeof(b), "\r\n");
        CHECK(n == 0, "transmit buffer failure: the client is refused (got %d bytes)", n);
        close(s);
    }
    after("transmit buffer failure");

    /* unauthenticated DESCRIBE */
    {
        int s = conn();
        sendall(s, DESCRIBE);
        recv_until(s, b, sizeof(b), "\r\n\r\n");
        CHECK(starts(b, "RTSP/1.0 401 Unauthorized\r\nCSeq: 2\r\nWWW-Authenticate: Basic"),
              "unauthenticated DESCRIBE -> 401 with the challenge");
        close(s);
    }
    after("unauthenticated DESCRIBE");

    /* authenticated DESCRIBE, and a wrong password */
    {
        int s = conn();
        sendall(s, DESCRIBE_AUTH);
        recv_until(s, b, sizeof(b), "\r\n\r\n");
        CHECK(starts(b, "RTSP/1.0 200 OK\r\nCSeq: 3\r\nContent-Type: application/sdp"),
              "authenticated DESCRIBE -> 200 with an SDP");
        CHECK(strstr(b, "m=video 0 RTP/AVP 96") != NULL, "the SDP describes the video track");
        close(s);
        s = conn();
        sendall(s, DESCRIBE_BADPW);
        recv_until(s, b, sizeof(b), "\r\n");
        CHECK(starts(b, "RTSP/1.0 401"), "wrong password -> 401");
        close(s);
    }
    after("authenticated DESCRIBE");

    /* the incident's client: FIN right after the first response line */
    for (int i = 0; i < 20; i++) {
        int s = conn();
        sendall(s, DESCRIBE);
        recv_until(s, b, sizeof(b), "\r\n");
        CHECK(starts(b, "RTSP/1.0 401"), "FIN after the first line, round %d: 401", i);
        close(s);
    }
    after("FIN after the first response line");

    /* EOF in the middle of a request, and a client gone before the reply */
    {
        int s = conn();
        sendall(s, "DESCRIBE rtsp://127.0.0.1/ RTSP/1.0\r\nCSe");
        shutdown(s, SHUT_WR);
        recv_until(s, b, sizeof(b), "\r\n");
        close(s);
        s = conn();
        sendall(s, "DESCRIBE rtsp://127.0.0.1/ RTSP/1.0\r\nCSeq: 5\r\n");
        close(s);                      /* no blank line, gone */
        s = conn();
        sendall(s, DESCRIBE);
        struct linger lg = {1, 0};    /* RST instead of FIN */
        setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        close(s);
        s = conn();                    /* connect, nothing, close */
        close(s);
    }
    after("EOF during request handling");

    /* the 2026-11-29 incident's client: bash's printf wrote the request in
       three write()s (line by line). With the rest not yet readable, the
       parser released the connection and then answered it on a closed
       stream: SIGSEGV, divinus gone, watchdog reset. More rounds than the
       pool has slots, so a slot not handed back shows as well. */
    for (int i = 0; i < RTSP_MAXIMUM_CONNECTIONS + 4; i++) {
        int s = conn();
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        sendall(s, "DESCRIBE rtsp://127.0.0.1/ RTSP/1.0\r\n");
        usleep(30000);
        sendall(s, "CSeq: 2\r\n");
        usleep(30000);
        sendall(s, "\r\n");
        recv_until(s, b, sizeof(b), "\r\n");
        close(s);
    }
    after("request in three segments");

    /* a line without its end, then nothing: released once, not twice */
    for (int i = 0; i < RTSP_MAXIMUM_CONNECTIONS + 4; i++) {
        int s = conn();
        sendall(s, "X");
        usleep(30000);
        close(s);
    }
    after("line without an end");

    /* request lines, no blank line, then EOF */
    for (int i = 0; i < RTSP_MAXIMUM_CONNECTIONS + 4; i++) {
        int s = conn();
        sendall(s, "DESCRIBE rtsp://127.0.0.1/ RTSP/1.0\r\nCSeq: 6\r\n");
        usleep(30000);
        shutdown(s, SHUT_WR);
        recv_until(s, b, sizeof(b), "\r\n");
        close(s);
    }
    after("request lines, then EOF");

    /* repeated connections, mixed */
    for (int i = 0; i < 300; i++) {
        int s = conn();
        CHECK(s >= 0, "repeated connection %d", i);
        if (s < 0) break;
        sendall(s, i % 3 == 0 ? DESCRIBE_AUTH : DESCRIBE);
        recv_until(s, b, sizeof(b), i % 2 ? "\r\n" : "\r\n\r\n");
        close(s);
    }
    after("repeated connections");

    /* reuse pressure: our own descriptors must survive the server's
       connection resets */
    pressure_run = 1;
    pthread_t pt;
    pthread_create(&pt, NULL, pressure, NULL);
    for (int i = 0; i < 300; i++) {
        int s = conn();
        if (s < 0) continue;
        sendall(s, DESCRIBE);
        recv_until(s, b, sizeof(b), "\r\n");
        close(s);
    }
    pressure_run = 0;
    pthread_join(pt, NULL);
    CHECK(pressure_broken == 0, "reuse pressure: no descriptor of another thread was closed (%d broken)", pressure_broken);
    after("reuse pressure");

    /* a full pool: the client beyond it is refused, the server goes on */
    {
        int idle[RTSP_MAXIMUM_CONNECTIONS];
        for (int i = 0; i < RTSP_MAXIMUM_CONNECTIONS; i++) idle[i] = conn();
        usleep(300000);
        int s = conn();
        CHECK(s >= 0, "a 17th client can still connect to the listener");
        sendall(s, DESCRIBE);
        int n = recv_until(s, b, sizeof(b), "\r\n");
        CHECK(n == 0, "the client beyond a full pool is refused (got %d bytes)", n);
        close(s);
        close(idle[0]);
        usleep(300000);
        s = conn();
        sendall(s, DESCRIBE);
        recv_until(s, b, sizeof(b), "\r\n");
        CHECK(starts(b, "RTSP/1.0 401"), "after one slot is free the server answers again");
        close(s);
        for (int i = 1; i < RTSP_MAXIMUM_CONNECTIONS; i++) close(idle[i]);
    }
    after("full pool");

    /* each dup and each fdopen of a connection fails once */
    struct { const char *name; int *at; int *calls; int k; } inj[] = {
        {"first dup (read stream)", &fail_dup_at, &dup_calls, 0},
        {"second dup (write stream)", &fail_dup_at, &dup_calls, 1},
        {"fdopen of the read stream", &fail_fdopen_at, &fdopen_calls, 0},
        {"fdopen of the write stream", &fail_fdopen_at, &fdopen_calls, 1},
    };
    for (unsigned j = 0; j < sizeof(inj) / sizeof(*inj); j++) {
        /* more failures than there are slots: a slot not handed back would
           exhaust the pool */
        int unused = 0;
        for (int r = 0; r < RTSP_MAXIMUM_CONNECTIONS + 4; r++) {
            int target = __atomic_load_n(inj[j].calls, __ATOMIC_SEQ_CST) + inj[j].k;
            *inj[j].at = target;
            int s = conn();
            sendall(s, DESCRIBE);
            int n = recv_until(s, b, sizeof(b), "\r\n");
            /* a server that never makes this call cannot fail in it: not
               exercised, rather than a failure of the server */
            if (__atomic_load_n(inj[j].calls, __ATOMIC_SEQ_CST) <= target)
                unused++;
            else
                CHECK(n == 0, "%s failing (round %d): the client is refused", inj[j].name, r);
            close(s);
            settle();
        }
        *inj[j].at = -1;
        if (unused)
            printf("note: %s not exercised in %d rounds (the server does not make that call)\n",
                   inj[j].name, unused);
        after(inj[j].name);
    }

    CHECK(violations == 0, "no close of a descriptor the server does not own (%d violations in %d closes)",
          violations, closes);
    rtsp_finish(h);
    printf("rtsp-fd: %d checks, %d failures\n", checks, fails);
    if (!fails)
        printf("%s: ok\n", __FILE__);
    return fails != 0;
}
