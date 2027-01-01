// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's real server.c over the fake lwIP, set up as sshd.c sets it up (see sshd_harness.h).

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/coding.h>
#include <wolfssh/error.h>
#include <wolfssh/internal.h>
#include <wolfssh/keygen.h>

#include "core/stackmon.h"
#include "pico-sshd.h"
#include "ssh/sshd.h"

#include "fake_lwip.h"
#include "fuzz.h"
#include "memcard.h"
#include "seed.h"
#include "sshd_harness.h"

#define HOSTKEY_SEED 0x5305u            // the host key's and every connection's RNG
#define CONN_SEED    0x5306u
#define NCONN        4
#define MAX_SESSIONS 3                  // src/ssh/sshd.c SOS_SSH_MAX_SESSIONS
#define SETTLE_PASSES 10000

// 10.0.0.1..3 and 10.0.0.66 (lwIP keeps the address in network order).
#define IP4(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
static const uint32_t addrs[NCONN] = {IP4(10, 0, 0, 1), IP4(10, 0, 0, 2), IP4(10, 0, 0, 3),
                                      IP4(10, 0, 0, 66)};
#define REFUSED_IP IP4(10, 0, 0, 66)

// tests/fuzz/keys/user-INSECURE-*.pub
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

static int start;

WOLFSSH *__real_wolfSSH_new(WOLFSSH_CTX *ctx);
WOLFSSH *__wrap_wolfSSH_new(WOLFSSH_CTX *ctx);
WOLFSSH *__wrap_wolfSSH_new(WOLFSSH_CTX *ctx) {
    WOLFSSH *ssh = __real_wolfSSH_new(ctx);
    if (ssh && start == SH_KEYED) {          // keys stay "none": user auth in the clear
        ssh->acceptState = ACCEPT_KEYED;
        ssh->clientState = CLIENT_KEXDH_INIT_DONE;
    } else if (ssh && start == SH_LOGGED_IN) {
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

// The decision again where the signature has been verified (sshd.c's verified_cb): the login name
// doesn't select a user here, every trusted key is root's.
static bool verified_cb(void *ctx, const byte *login, word32 login_len, const byte *key,
                        word32 key_len, uint16_t *user) {
    (void)ctx; (void)login; (void)login_len;
    for (size_t i = 0; i < NTRUSTED; i++)
        if (key_len == trusted_len[i] && !memcmp(key, trusted[i], key_len)) {
            *user = 0;
            return true;
        }
    return false;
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

static size_t stack_room = SIZE_MAX;

size_t stackmon_room(void) {            // core/stackmon.h, for server.c
    return stack_room;
}

void sh_stack_room(size_t room) {
    stack_room = room;
}
static fake_conn_t *conn[NCONN];

static bool command_stays;

void sh_command_stays(bool stays) {
    command_stays = stays;
}

bool sh_reads_nothing;

static void app_pass(void) {
    for (unsigned i = 0; i < MAX_SESSIONS; i++) {
        ssh_session_t *ss = ssh_server_session(st, i);
        if (!ss || ss->cstate != CS_CONNECT || ss->sftp)
            continue;
        char buf[256];
        if (ss->exec && command_stays) {
            ssh_session_send_output(ss);
            continue;
        }
        if (ss->exec) {                     // `ssh host <command>`: the command is its output, its status 7
            const char *cmd = ssh_session_command(ss);
            ssh_session_write_err(ss, "a message\n", 10);
            ssh_session_write(ss, cmd ? cmd : "(none)", cmd ? (int)strlen(cmd) : 6);
            ss->exit_status = 7;
            ss->busy = false;
            ssh_session_disconnect(ss);
            continue;
        }
        int n = sh_reads_nothing ? 0 : ssh_session_read(ss, buf, sizeof(buf));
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

static int reached;                     // SH_NONE..SH_SFTP: how far any session got

static void pass(void) {
    fake_pass_begin();
    fake_irq();
    ssh_server_service(st);
    // Before the application runs: it may end a session it has just seen log in.
    for (unsigned i = 0; i < MAX_SESSIONS; i++) {
        ssh_session_t *ss = ssh_server_session(st, i);
        int r = ss->cstate == CS_CONNECT ? (ss->sftp ? SH_SFTP : SH_LOGIN)
              : ss->auth_key_len ? SH_AUTH : SH_NONE;   // auth_key: recorded once verified
        if (r > reached)
            reached = r;
    }
    if (st->logins && reached < SH_LOGIN)
        reached = SH_LOGIN;
    // A session's window: never more open than it has (the initial one, or an SFTP session's
    // grown one), and rb_tcp_in holds all of it once it exists (pico-sshd.h). A credit given
    // twice shows here: the fake lets a window grow up to TCP_WND.
    for (unsigned i = 0; i < MAX_SESSIONS; i++) {
        ssh_session_t *ss = ssh_server_session(st, i);
        if (ss->client && ss->client->rcv_wnd > ss->tcp_wnd) {
            fprintf(stderr, "session %u: window %u open, more than its %u\n", i,
                    (unsigned)ss->client->rcv_wnd, (unsigned)ss->tcp_wnd);
            abort();
        }
        if (ss->client && ss->rb_tcp_in.buf && ss->rb_tcp_in.size < ss->tcp_wnd) {
            fprintf(stderr, "session %u: rb_tcp_in %zu smaller than its window %u\n", i,
                    ss->rb_tcp_in.size, (unsigned)ss->tcp_wnd);
            abort();
        }
    }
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
    if (!(st = ssh_server_new(MAX_SESSIONS, SSHD_SHELL_IN_BUF, SSHD_SHELL_OUT_BUF)))
        abort();
    st->auth_enabled = true;
    st->auth_cb = auth_cb;
    st->auth_verified_cb = verified_cb;
    st->log_cb = log_cb;
    st->allow_connect_cb = allow_connect_cb;
    st->banner = NULL;                  // as src/ssh/sshd.c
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
        if (start == SH_FRESH) {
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

// --- the interface (sshd_harness.h) --------------------------------------------------------------

void sh_begin(int start_state) {
    sh_reads_nothing = false;
    init_once();
    stack_room = SIZE_MAX;
    command_stays = false;
    start = start_state;
    reached = SH_NONE;
    server_up();
}

void sh_event(const uint8_t **d, size_t *n) {
    run_event(d, n);
}

void sh_end(void) {
    settle();
    release();
    ssh_server_destroy(st);
    st = NULL;
    fake_lwip_reset(false);
}

void sh_pass(void) {
    pass();
}

ssh_server_t *sh_server(void) {
    return st;
}

void sh_destroy(void) {
    ssh_server_destroy(st);
    st = NULL;
}

int sh_reached(void) {
    return reached;
}

fake_conn_t *sh_conn(unsigned i) {
    return i < NCONN ? conn[i] : NULL;
}
