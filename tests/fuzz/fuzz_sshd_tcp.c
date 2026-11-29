// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's real server.c, with real wolfSSH behind it and the fake lwIP under it
// (tests/fuzz/fake_lwip.h), as src/ssh/sshd.c sets it up: 3 sessions, 4096/8192-byte buffers, an
// Ed25519 host key, 6 auth tries (docs/design/sshd-server-fuzz.md §3).
//
// Input: a start state byte, then a script of TCP events on up to 4 connections (one byte: the
// event in the high 4 bits, the connection in the low 2; then its arguments):
//   0 connect   address byte (10.0.0.1..3, or 10.0.0.66, which allow_connect_cb refuses)
//   1 data      u16 length, pieces byte, bytes (in the keyed and logged-in states, records of
//               [u16 length][SSH message], framed here as plaintext packets)
//   2 fin       3 reset     4 ack u16      5 poll
//   6 time      u16 × 10 ms
//   7 service   count byte: that many passes of ssh_server_service() and the application
//   8 burst     u16: the application writes that much to the connection's session
//   9 fail      call byte, count byte: tcp_write / tcp_output / tcp_close returns ERR_MEM
//  10 closemode byte: the connection's next tcp_close() frees the pcb at once or later
// Start states (wolfSSH_new() wrapped): fresh; keyed (key exchange skipped, user auth in the
// clear, so server.c's user_auth_cb sees any key blob); logged in (channels and SFTP in the
// clear).
// Checked, beyond ASan/UBSan/LSan and the fake's rules: the server settles (no session keeps
// work_pending with nothing arriving), every slot is given back once the clients close and the
// timeouts pass, and taking the server down leaves no pcb or pbuf behind.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssh/error.h>
#include <wolfssh/internal.h>
#include <wolfssh/keygen.h>

#include "pico-sshd.h"

#include "fake_lwip.h"
#include "fuzz.h"
#include "memcard.h"
#include "seed.h"

#define HOSTKEY_SEED 0x5305u            // as tests/fuzz/ssh_server.c
#define CONN_SEED    0x5306u
#define NCONN        4
#define MAX_SESSIONS 3                  // src/ssh/sshd.c SOS_SSH_MAX_SESSIONS
#define SETTLE_PASSES 10000

// 10.0.0.1..3 and 10.0.0.66 (lwIP keeps the address in network order).
#define IP4(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
static const uint32_t addrs[NCONN] = {IP4(10, 0, 0, 1), IP4(10, 0, 0, 2), IP4(10, 0, 0, 3),
                                      IP4(10, 0, 0, 66)};
#define REFUSED_IP IP4(10, 0, 0, 66)

static const char banner[] = "\r\nSOS - Small/Secure OS\r\n\r\n";

// tests/fuzz/keys/user-INSECURE-*.pub (as tests/fuzz/ssh_server.c)
static const char *const trusted_b64[] = {
    "AAAAC3NzaC1lZDI1NTE5AAAAIFSZu/mT5O1ktlLiD/B0Vs9WHXwpiJ5qThRd6tCU21Jz",
    "AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBCrDEyqtGeBcR/z+aLO9N7VPlMQGBDXv03Cl"
    "HHx0PjACGRiMg/hb+50ZzsFe9xyVGxt4qmjG+xcNPe54aUQU6LY=",
};
#define NTRUSTED (sizeof(trusted_b64) / sizeof(trusted_b64[0]))
static uint8_t trusted[NTRUSTED][128];
static word32 trusted_len[NTRUSTED];
static uint8_t hostkey[256];
static int hostkey_len;

// --- start states --------------------------------------------------------------------------------

enum { START_FRESH, START_KEYED, START_LOGGED_IN, START_N };
static int start;

WOLFSSH *__real_wolfSSH_new(WOLFSSH_CTX *ctx);
WOLFSSH *__wrap_wolfSSH_new(WOLFSSH_CTX *ctx);
WOLFSSH *__wrap_wolfSSH_new(WOLFSSH_CTX *ctx) {
    WOLFSSH *ssh = __real_wolfSSH_new(ctx);
    if (ssh && start == START_KEYED) {          // keys stay "none": user auth in the clear
        ssh->acceptState = ACCEPT_KEYED;
        ssh->clientState = CLIENT_KEXDH_INIT_DONE;
    } else if (ssh && start == START_LOGGED_IN) {
        ssh->acceptState = ACCEPT_SERVER_USERAUTH_SENT;
        ssh->clientState = CLIENT_USERAUTH_DONE;
        // As user auth leaves it: wolfSSH refuses an empty name, so a real login has one.
        if (wolfSSH_SetUsername(ssh, "fuzz") != WS_SUCCESS)
            abort();
    }
    return ssh;
}

// --- the application (src/ssh/sshd.c, in behaviour) ----------------------------------------------

static int auth_cb(void *ctx, const byte *login, word32 login_len, const byte *auth,
                   word32 auth_len, int auth_type) {
    (void)ctx; (void)login; (void)login_len;
    if (auth_type != WOLFSSH_USERAUTH_PUBLICKEY || !auth)
        return WOLFSSH_USERAUTH_FAILURE;
    for (size_t i = 0; i < NTRUSTED; i++)
        if (auth_len == trusted_len[i] && !memcmp(auth, trusted[i], auth_len))
            return WOLFSSH_USERAUTH_SUCCESS;
    return WOLFSSH_USERAUTH_INVALID_PUBLICKEY;
}

// server.c's log lines go to stderr with SSHD_TCP_LOG set (to see what a seed reaches).
__attribute__((format(printf, 2, 3))) static void log_cb(int priority, const char *format, ...);
static void log_cb(int priority, const char *format, ...) {
    static int show = -1;
    if (show < 0)
        show = getenv("SSHD_TCP_LOG") != NULL;
    if (!show)
        return;
    va_list ap;
    va_start(ap, format);
    fprintf(stderr, "[%d] ", priority & 7);
    vfprintf(stderr, format, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static int allow_connect_cb(ip_addr_t *ip) {
    return ip->addr == REFUSED_IP ? 0 : 1;
}

static ssh_server_t *st;
static fake_conn_t *conn[NCONN];

static void app_pass(void) {
    for (unsigned i = 0; i < MAX_SESSIONS; i++) {
        ssh_session_t *ss = ssh_server_session(st, i);
        if (!ss || ss->cstate != CS_CONNECT || ss->sftp)
            continue;
        char buf[256];
        int n = ssh_session_read(ss, buf, sizeof(buf));
        if (n > 0) {
            if (memmem(buf, (size_t)n, "exit", 4)) {
                ssh_session_disconnect(ss);
                continue;
            }
            ssh_session_write(ss, buf, n);
        }
        ssh_session_send_output(ss);
    }
}

static void burst(unsigned slot, size_t len) {
    static char big[16384];
    ssh_session_t *ss = ssh_server_session(st, slot % MAX_SESSIONS);
    if (!ss || ss->cstate != CS_CONNECT || ss->sftp)
        return;
    memset(big, 'x', sizeof(big));
    ssh_session_write(ss, big, (int)(len < sizeof(big) ? len : sizeof(big)));
    ssh_session_send_output(ss);
}

// How far any session got: logged in to a shell, or to SFTP (the recorder names seeds by it).
enum { REACHED_NONE, REACHED_LOGIN, REACHED_SFTP };
static int reached;

static void pass(void) {
    fake_pass_begin();
    fake_irq();
    ssh_server_service(st);
    // Before the application runs: it may end a session it has just seen log in.
    for (unsigned i = 0; i < MAX_SESSIONS; i++) {
        ssh_session_t *ss = ssh_server_session(st, i);
        int r = ss->cstate != CS_CONNECT ? REACHED_NONE : ss->sftp ? REACHED_SFTP : REACHED_LOGIN;
        if (r > reached)
            reached = r;
    }
    if (st->logins && reached == REACHED_NONE)
        reached = REACHED_LOGIN;
    app_pass();
}

// --- plaintext framing (keyed and logged-in states) ----------------------------------------------

// Records of [u16 length][SSH message] become plaintext packets: length, padding length, the
// message, at least 4 bytes of padding to a multiple of 8 (no MAC: the keys are "none").
static size_t frame(const uint8_t *in, size_t len, uint8_t *out, size_t cap) {
    size_t o = 0;
    while (len >= 2) {
        size_t n = (size_t)in[0] << 8 | in[1];
        in += 2;
        len -= 2;
        if (n > len)
            n = len;
        size_t pad = 8 - ((5 + n) % 8);
        if (pad < 4)
            pad += 8;
        size_t plen = 1 + n + pad;
        if (o + 4 + plen > cap)
            break;
        out[o++] = (uint8_t)(plen >> 24);
        out[o++] = (uint8_t)(plen >> 16);
        out[o++] = (uint8_t)(plen >> 8);
        out[o++] = (uint8_t)plen;
        out[o++] = (uint8_t)pad;
        memcpy(out + o, in, n);
        o += n;
        memset(out + o, 0, pad);
        o += pad;
        in += n;
        len -= n;
    }
    return o;
}

// --- setup ---------------------------------------------------------------------------------------

static void init_once(void) {
    static bool done;
    if (done)
        return;
    done = true;
    if (wolfSSH_Init() != WS_SUCCESS)
        abort();
    for (size_t i = 0; i < NTRUSTED; i++) {
        trusted_len[i] = sizeof(trusted[i]);
        if (Base64_Decode((const byte *)trusted_b64[i], (word32)strlen(trusted_b64[i]),
                          trusted[i], &trusted_len[i]) != 0)
            abort();
    }
    wolfssh_host_seed_reset(HOSTKEY_SEED);
    hostkey_len = wolfSSH_MakeEd25519Key(hostkey, sizeof(hostkey), WOLFSSH_ED25519KEY);
    if (hostkey_len <= 0)
        abort();
}

static void server_up(void) {
    fake_lwip_reset(true);
    memcard_reset();
    wolfssh_host_seed_reset(CONN_SEED);
    if (!(st = ssh_server_new(MAX_SESSIONS, 4096, 8192)))
        abort();
    st->auth_enabled = true;
    st->auth_cb = auth_cb;
    st->log_cb = log_cb;
    st->allow_connect_cb = allow_connect_cb;
    st->banner = banner;
    st->max_auth_tries = 6;
    if (ssh_server_add_priv_key(st, WOLFSSH_FORMAT_ASN1, hostkey, (uint32_t)hostkey_len) != 0 ||
        !ssh_server_start(st))
        abort();
    for (int i = 0; i < NCONN; i++)
        conn[i] = NULL;
}

// --- checks --------------------------------------------------------------------------------------

static void die(const char *why) {
    fprintf(stderr, "sshd_tcp: %s\n", why);
    abort();
}

// With nothing arriving and time stopped, the server must come to rest.
static void settle(void) {
    for (int k = 0; k < SETTLE_PASSES; k++) {
        pass();
        bool busy = false;
        for (unsigned i = 0; i < MAX_SESSIONS; i++)
            busy |= ssh_server_session(st, i)->work_pending;
        if (!busy)
            return;
    }
    die("a session stays busy with nothing arriving");
}

// The clients close and read everything; once the timeouts pass, every slot must be free.
static bool all_free(void) {
    for (unsigned i = 0; i < MAX_SESSIONS; i++)
        if (ssh_server_session(st, i)->cstate != CS_NONE)
            return false;
    return !st->busy_pending && fake_live_pcbs() == 1;
}

static void release(void) {
    fake_all_hang_up();
    for (int sec = 0; sec < 70 && !all_free(); sec++) {     // longest timeout: 30 s login grace
        for (int k = 0; k < 4; k++) {
            fake_all_ack();
            pass();
        }
        fake_time(1000 * 1000);
    }
    for (unsigned i = 0; i < MAX_SESSIONS; i++)
        if (ssh_server_session(st, i)->cstate != CS_NONE)
            die("a slot is still held after its client closed and the timeouts passed");
    if (st->busy_pending)
        die("a refused connection is still counted as pending");
    if (fake_live_pcbs() != 1)
        die("lwIP still holds a connection after every client closed");
}

// --- the script ----------------------------------------------------------------------------------

static uint16_t u16(const uint8_t **d, size_t *n) {
    uint16_t hi = fuzz_byte(d, n);
    return (uint16_t)(hi << 8 | fuzz_byte(d, n));
}

// One event of the script (see the top of the file), consumed from *d.
static void run_event(const uint8_t **d, size_t *n) {
    static uint8_t framed[65536 * 2];
    uint8_t b = fuzz_byte(d, n);
    unsigned ev = b >> 4, ci = b & 3;
    fake_conn_t *c = conn[ci];
    switch (ev) {
    case 0:
        conn[ci] = fake_connect(addrs[fuzz_byte(d, n) % NCONN],
                                (uint16_t)(40000 + ci));
        break;
    case 1: {
        size_t len = u16(d, n);
        unsigned pieces = 1 + fuzz_byte(d, n) % 4;
        if (len > *n)
            len = *n;
        if (start == START_FRESH) {
            fake_data(c, *d, len, pieces);
        } else {
            size_t framed_len = frame(*d, len, framed, sizeof(framed));
            fake_data(c, framed, framed_len, pieces);
        }
        *d += len;
        *n -= len;
        break;
    }
    case 2: fake_fin(c); break;
    case 3: fake_reset(c); break;
    case 4: fake_ack(c, u16(d, n)); break;
    case 5: fake_poll_now(c); break;
    case 6: fake_time((uint64_t)u16(d, n) * 10000); break;
    case 7:
        for (unsigned k = 1 + fuzz_byte(d, n) % 16; k; k--)
            pass();
        break;
    case 8: burst(ci, u16(d, n)); break;
    case 9: {
        unsigned call = fuzz_byte(d, n) % FAKE_FAIL_N;
        fake_fail(c, call, fuzz_byte(d, n) % 8);
        break;
    }
    case 10: fake_close_later(c, fuzz_byte(d, n) & 1); break;
    default: pass(); break;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    init_once();
    start = fuzz_byte(&data, &size) % START_N;
    reached = REACHED_NONE;
    server_up();
    while (size)
        run_event(&data, &size);
    settle();
    release();
    ssh_server_destroy(st);
    st = NULL;
    fake_lwip_reset(false);
    return 0;
}

#ifdef SSHD_TCP_RECORD
// --- the recorder (sshd_tcp_record) --------------------------------------------------------------
//
// sshd_tcp_record <port> <file>: serves one connection on 127.0.0.1:<port> through the fake lwIP
// and saves what happened as a script for this target (docs/design/sshd-server-fuzz.md §4):
// the client's bytes as data events, the service passes and ACKs that sent the server's replies
// back, then FIN. Every event goes through run_event() as it is written, so replaying the file
// reproduces the server's side byte for byte (fixed host key and randomness), and the client's
// recorded keys and signature still fit. Prints how far the session got: none, login or sftp.
// tests/fuzz/record-sshd.sh drives it with OpenSSH's ssh and sftp.
//
// sshd_tcp_record --check <dir>: each seed-rec-<how far>-* in <dir> still gets that far.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "listdir.h"

static const char *const reached_name[] = {"none", "login", "sftp"};

static uint8_t *script;
static size_t script_len, script_cap;

static void put(const uint8_t *p, size_t n) {
    if (script_len + n > script_cap) {
        script_cap = (script_len + n) * 2;
        if (!(script = realloc(script, script_cap)))
            abort();
    }
    memcpy(script + script_len, p, n);
    script_len += n;
}

// Write an event and do it.
static void event(const uint8_t *e, size_t n) {
    put(e, n);
    run_event(&e, &n);
}

static int record(int port, const char *file) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (lfd < 0 || bind(lfd, (struct sockaddr *)&a, sizeof(a)) || listen(lfd, 1)) {
        perror("sshd_tcp_record: listen");
        return 1;
    }
    printf("listening\n");
    fflush(stdout);
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) {
        perror("sshd_tcp_record: accept");
        return 1;
    }
    init_once();
    start = START_FRESH;
    reached = REACHED_NONE;
    server_up();
    const uint8_t first = START_FRESH, connect[] = {0x00, 0}, passes[] = {0x70, 3},
                  ack[] = {0x40, 0xff, 0xff}, fin = 0x20;
    put(&first, 1);
    event(connect, sizeof(connect));
    size_t sent = 0;
    bool client_gone = false;
    for (int idle = 0; idle < 500;) {   // up to ~10 s without anything new
        bool news = false;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (!client_gone && poll(&p, 1, 20) > 0) {
            uint8_t e[4 + 4096];
            ssize_t n = recv(fd, e + 4, sizeof(e) - 4, 0);
            if (n <= 0) {
                event(&fin, 1);
                client_gone = true;
            } else {
                e[0] = 0x10;
                e[1] = (uint8_t)(n >> 8);
                e[2] = (uint8_t)n;
                e[3] = 0;                       // one pbuf
                event(e, 4 + (size_t)n);
            }
            news = true;
        }
        event(passes, sizeof(passes));
        size_t len;
        const uint8_t *out = fake_conn_output(conn[0], &len);
        if (len > sent) {
            if (!client_gone)
                send(fd, out + sent, len - sent, MSG_NOSIGNAL);
            sent = len;
            event(ack, sizeof(ack));
            news = true;
        }
        if (!fake_conn_open(conn[0]) || (client_gone && !news))
            break;
        idle = news ? 0 : idle + 1;
    }
    close(fd);
    close(lfd);
    FILE *f = fopen(file, "wb");
    if (!f || fwrite(script, 1, script_len, f) != script_len || fclose(f)) {
        perror(file);
        return 1;
    }
    printf("%s\n", reached_name[reached]);
    return 0;
}

typedef struct {
    const char *dir;
    int checked, failed;
} check_t;

static void check_one(const char *name, void *ctx) {
    check_t *c = ctx;
    if (strncmp(name, "seed-rec-", 9))
        return;
    int want = -1;
    for (int r = 0; r < 3; r++) {
        size_t k = strlen(reached_name[r]);
        if (!strncmp(name + 9, reached_name[r], k) && name[9 + k] == '-')
            want = r;
    }
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", c->dir, name);
    FILE *f = fopen(path, "rb");
    static uint8_t buf[1 << 20];
    size_t n = f ? fread(buf, 1, sizeof(buf), f) : 0;
    if (f)
        fclose(f);
    LLVMFuzzerTestOneInput(buf, n);
    c->checked++;
    if (reached != want) {
        fprintf(stderr, "%s: gets to %s\n", name, reached_name[reached]);
        c->failed++;
    }
}

static int check(const char *dir) {
    check_t c = {dir, 0, 0};
    if (list_dir(dir, check_one, &c))
        return 1;
    printf("%d recorded seeds checked, %d failed\n", c.checked, c.failed);
    return c.failed || !c.checked;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--check"))
        return check(argv[2]);
    if (argc == 3)
        return record(atoi(argv[1]), argv[2]);
    fprintf(stderr, "usage: sshd_tcp_record <port> <file> | --check <dir>\n");
    return 2;
}
#endif
