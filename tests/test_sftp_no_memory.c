// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A request of an SFTP client that there is no memory for, through pico-sshd's real server.c and
// wolfSSH with SOS's patches (src/ssh/patches/wolfsftp-no-memory.patch) over the fake lwIP: the
// session ends. So does one whose client closes its channel while TCP has no room for the answer.

#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>
#include <wolfssh/ssh.h>
#include <wolfssh/internal.h>

#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"

#include <pico-sshd.h>
#include "test.h"

// --- the client's messages (as tests/test_sftp_setstat_wolfssh.c) ---------------------------

static uint8_t msgs[16384];
static size_t nmsgs;

static uint8_t *put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    return p + 4;
}

static uint8_t *putstr(uint8_t *p, const void *s, size_t n) {
    p = put32(p, (uint32_t)n);
    memcpy(p, s, n);
    return p + n;
}

static void msg(const uint8_t *body, size_t n) {
    msgs[nmsgs++] = (uint8_t)(n >> 8);
    msgs[nmsgs++] = (uint8_t)n;
    memcpy(msgs + nmsgs, body, n);
    nmsgs += n;
}

static void sftp(uint8_t type, uint32_t id, const uint8_t *body, size_t n) {
    uint8_t pkt[512], m[600], *p = pkt + 4;
    *p++ = type;
    if (type != 1)
        p = put32(p, id);
    memcpy(p, body, n);
    p += n;
    put32(pkt, (uint32_t)(p - pkt - 4));
    uint8_t *q = m;
    *q++ = 94;                                      // CHANNEL_DATA
    q = put32(q, 0);
    q = putstr(q, pkt, (size_t)(p - pkt));
    msg(m, (size_t)(q - m));
}

static void sftp_session(void) {
    uint8_t b[256], *p = b;
    p = putstr(p, "session", 7);
    p = put32(p, 0);
    p = put32(p, 0x200000);
    p = put32(p, 0x8000);
    uint8_t open[64];
    open[0] = 90;                                   // CHANNEL_OPEN
    memcpy(open + 1, b, (size_t)(p - b));
    msg(open, 1 + (size_t)(p - b));
    p = b;
    *p++ = 98;                                      // CHANNEL_REQUEST subsystem sftp
    p = put32(p, 0);
    p = putstr(p, "subsystem", 9);
    *p++ = 1;
    p = putstr(p, "sftp", 4);
    msg(b, (size_t)(p - b));
    const uint8_t version[4] = {0, 0, 0, 3};
    sftp(1, 0, version, sizeof(version));           // INIT
}

// --- the server's side ----------------------------------------------------------------------

static void event(const uint8_t *e, size_t n) {
    sh_event(&e, &n);
}

// The messages from `from` on, as data on connection 0.
static void deliver(size_t from) {
    static uint8_t e[4 + sizeof(msgs)];
    size_t n = nmsgs - from;
    e[0] = 0x10;
    e[1] = (uint8_t)(n >> 8);
    e[2] = (uint8_t)n;
    e[3] = 0;
    memcpy(e + 4, msgs + from, n);
    event(e, 4 + n);
}

static void passes(int n, bool acks) {
    static const uint8_t pass[] = {0x70, 15}, ack[] = {0x40, 0xff, 0xff};
    for (int i = 0; i < n; i++) {
        event(pass, sizeof(pass));
        if (acks)
            event(ack, sizeof(ack));
    }
}

// wolfSSH's sends find no room in TCP while this is set.
static int (*real_send)(WOLFSSH *, void *, word32, void *);
static bool no_room;
static unsigned waited;
static int my_send(WOLFSSH *ssh, void *buf, word32 sz, void *ctx) {
    if (!no_room)
        return real_send(ssh, buf, sz, ctx);
    waited++;
    ssh_server_session(sh_server(), 0)->send_blocked = true;    // as send_cb() does: the poll tries again
    return WS_CBIO_ERR_WANT_WRITE;
}

// The next allocation of `fail_size` bytes fails.
static size_t fail_size;
static void *my_malloc(size_t n) {
    if (!fail_size || n != fail_size)
        return malloc(n);
    fail_size = 0;
    return NULL;
}
static void my_free(void *p) { free(p); }
static void *my_realloc(void *p, size_t n) { return realloc(p, n); }

#define BODY 3000
static void request_without_memory(bool blocked) {
    nmsgs = 0;
    sftp_session();
    // Some work first: REALPATHs.
    static char dots[201];
    for (int i = 0; i < 200; i += 2)
        memcpy(dots + i, "/.", 2);
    for (uint32_t id = 100; id < 133; id++) {
        uint8_t b[260];
        sftp(16, id, b, (size_t)(putstr(b, dots, 200) - b));
    }
    size_t first = nmsgs;
    static uint8_t pkt[4 + 5 + BODY], m[sizeof(pkt) + 16];
    put32(pkt, 5 + BODY);
    pkt[4] = 200;                                   // a type nobody knows: the body is all that matters
    put32(pkt + 5, 7);
    uint8_t *q = m;
    *q++ = 94;                                      // CHANNEL_DATA
    q = put32(q, 0);
    q = putstr(q, pkt, sizeof(pkt));

    sh_begin(SH_LOGGED_IN);
    real_send = sh_server()->ssh_ctx->ioSendCb;
    sh_server()->ssh_ctx->ioSendCb = my_send;
    static const uint8_t connect[] = {0x00, 0};
    event(connect, sizeof(connect));
    deliver(0);
    passes(60, true);
    ssh_session_t *ss = ssh_server_session(sh_server(), 0);
    CHECK(ss->cstate == CS_CONNECT && ss->sftp);

    waited = 0;
    no_room = blocked;
    fail_size = BODY;
    nmsgs = first;
    msg(m, (size_t)(q - m));
    deliver(first);
    passes(6, false);
    CHECK_EQ(fail_size, 0u);                        // it was asked for, and refused
    CHECK_EQ(waited > 0, blocked);
    CHECK(ss->cstate == CS_NONE);
    no_room = false;
    sh_end();
}

TEST(a_request_without_memory_ends_the_session) { request_without_memory(false); }
TEST(with_output_queued_too) { request_without_memory(true); }

// The client closes the channel and keeps the connection. The answer to the close finds no room in TCP:
// the close counts all the same.
static void channel_closed(bool full) {
    nmsgs = 0;
    sftp_session();
    sh_begin(SH_LOGGED_IN);
    real_send = sh_server()->ssh_ctx->ioSendCb;
    sh_server()->ssh_ctx->ioSendCb = my_send;
    static const uint8_t connect[] = {0x00, 0};
    event(connect, sizeof(connect));
    deliver(0);
    passes(60, true);
    ssh_session_t *ss = ssh_server_session(sh_server(), 0);
    CHECK(ss->cstate == CS_CONNECT && ss->sftp);

    waited = 0;
    no_room = full;
    size_t first = nmsgs;
    uint8_t b[5];
    b[0] = 97;                                      // CHANNEL_CLOSE
    put32(b + 1, 0);
    msg(b, sizeof(b));
    deliver(first);
    passes(6, false);
    CHECK_EQ(waited > 0, full);
    CHECK(ss->cstate != CS_CONNECT);
    no_room = false;
    passes(60, true);
    // The poll sends what waited. Then the client has 2 s to hang up, and doesn't.
    static const uint8_t later[] = {0x60, 1, 0x2c};  // 3 s
    event(later, sizeof(later));
    passes(6, true);
    CHECK(!wolfSSH_OutputPending(ss->ssh) || ss->cstate == CS_NONE);
    event(later, sizeof(later));
    passes(6, true);
    CHECK(ss->cstate == CS_NONE);                   // the slot is free again
    CHECK(!fake_conn_open(sh_conn(0)));
    sh_end();
}

TEST(a_channel_closed_ends_the_session) { channel_closed(false); }
TEST(so_does_one_closed_while_tcp_is_full) { channel_closed(true); }

TEST_MAIN(
    CHECK_EQ(wolfSSL_SetAllocators(my_malloc, my_free, my_realloc), 0);
    RUN(a_request_without_memory_ends_the_session);
    RUN(with_output_queued_too);
    RUN(a_channel_closed_ends_the_session);
    RUN(so_does_one_closed_while_tcp_is_full);
)
