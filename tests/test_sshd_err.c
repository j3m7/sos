// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A command's messages on SSH's second stream (docs/design/ssh-exec.md): pico-sshd's real server.c with real wolfSSH over
// the fake lwIP (tests/fuzz/sshd_harness.h). Whatever is written must arrive once, on its stream, and in its place among
// the rest, however little the client takes at a time.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/heaptag.h"
#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"
#include "pico-sshd.h"
#include "pico/stdlib.h"
#include "test.h"

static uint8_t msgs[1024];
static size_t nmsgs;

static uint8_t *put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    return p + 4;
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint8_t *putstr(uint8_t *p, const char *s) {
    size_t n = strlen(s);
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

// The queued messages, delivered as data on connection `c`, no pass run.
static void deliver(unsigned c) {
    uint8_t e[4 + sizeof(msgs)] = { (uint8_t)(0x10 | c), (uint8_t)(nmsgs >> 8), (uint8_t)nmsgs, 0 };
    memcpy(e + 4, msgs, nmsgs);
    const uint8_t *d = e;
    size_t n = 4 + nmsgs;
    sh_event(&d, &n);
    nmsgs = 0;
}

static void passes(int n) {
    while (n--)
        sh_pass();
}

enum { COMMAND, COMMAND_PTY, SHELL, SHELL_PTY };

// A session on connection 0 whose client takes `window` bytes for now.
static ssh_session_t *logged_in(int what, uint32_t window) {
    uint8_t b[96], *p = b;
    nmsgs = 0;
    *p++ = 90;                                      // CHANNEL_OPEN
    p = putstr(p, "session");
    p = put32(p, 0);
    p = put32(p, window);
    p = put32(p, 0x8000);
    msg(b, (size_t)(p - b));
    if (what == COMMAND_PTY || what == SHELL_PTY) {
        p = b;
        *p++ = 98;
        p = put32(p, 0);
        p = putstr(p, "pty-req");
        *p++ = 1;
        p = putstr(p, "xterm");
        for (int i = 0; i < 4; i++)
            p = put32(p, 24);
        p = putstr(p, "");
        msg(b, (size_t)(p - b));
    }
    p = b;
    *p++ = 98;                                      // CHANNEL_REQUEST
    p = put32(p, 0);
    p = putstr(p, what >= SHELL ? "shell" : "exec");
    *p++ = 1;
    if (what < SHELL)
        p = putstr(p, "x");
    msg(b, (size_t)(p - b));

    sh_begin(SH_LOGGED_IN);
    sh_command_stays(true);
    const uint8_t connect[] = { 0x00, 0 }, *d = connect;
    size_t n = sizeof(connect);
    sh_event(&d, &n);
    deliver(0);
    for (int i = 0; i < 4; i++) {
        passes(8);
        fake_all_ack();
    }
    CHECK_EQ(sh_reached(), SH_LOGIN);
    ssh_session_t *ss = ssh_server_session(sh_server(), 0);
    CHECK(ss->cstate == CS_CONNECT);
    return ss;
}

static void window_opens(uint32_t by) {
    uint8_t b[16], *p = b;
    *p++ = 93;                                      // CHANNEL_WINDOW_ADJUST
    p = put32(p, 0);
    p = put32(p, by);
    msg(b, (size_t)(p - b));
    deliver(0);
}

// What came, in its order: a byte, and which stream it was on.
#define ALL 200000
static uint8_t came[ALL];
static bool came_err[ALL];
static size_t ncame;
static void receive(void) {
    size_t len;
    const uint8_t *out = fake_conn_output(sh_conn(0), &len);
    ncame = 0;
    for (size_t off = 0; out && off + 6 <= len;) {
        uint32_t plen = get32(out + off);
        if (plen < 2 || off + 4 + plen > len)
            break;
        const uint8_t *m = out + off + 5;
        const bool err = m[0] == 95;
        if (m[0] == 94 || err) {
            if (err)
                CHECK_EQ(get32(m + 5), 1u);         // SSH_EXTENDED_DATA_STDERR
            m += err ? 9 : 5;
            const uint32_t n = get32(m);
            CHECK(ncame + n <= ALL);
            memcpy(came + ncame, m + 4, n);
            memset(came_err + ncame, err, n);
            ncame += n;
        }
        off += 4 + plen;
    }
}

static void end(void) {
    fake_all_ack();
    passes(6);
    fake_all_hang_up();
    passes(2);
    sh_end();
}

static uint8_t wrote[ALL];
static bool wrote_err[ALL];
static size_t nwrote;
static int put(ssh_session_t *ss, bool err, size_t n) {
    static char b[8192];
    for (size_t i = 0; i < n; i++)
        b[i] = (char)rand();
    int took = err ? ssh_session_write_err(ss, b, (int)n) : ssh_session_write(ss, b, (int)n);
    CHECK(nwrote + n <= ALL);
    for (int i = 0; i < took; i++) {
        wrote[nwrote] = (uint8_t)b[i];
        wrote_err[nwrote++] = err;
    }
    return took;
}

static void all_came(void) {
    receive();
    CHECK_EQ(ncame, nwrote);
    CHECK(!memcmp(came, wrote, nwrote));
    CHECK(!memcmp(came_err, wrote_err, nwrote * sizeof(bool)));
}

TEST(messages_come_apart_and_in_their_place) {
    ssh_session_t *ss = logged_in(COMMAND, 0x200000);
    nwrote = 0;
    put(ss, false, 100);
    put(ss, true, 10);
    put(ss, true, 5);
    put(ss, false, 1);
    put(ss, true, 1);
    CHECK_EQ(ss->out_err_queued, 16u);
    passes(1);
    all_came();
    CHECK_EQ(ss->out_err_queued, 0u);
    end();
}

// Pieces of any size, a client that takes them a little at a time, TCP that acknowledges now and then.
TEST(any_mix_through_any_window) {
    for (unsigned seed = 1; seed <= 60; seed++) {
        srand(seed);
        const unsigned step = seed % 3 == 0 ? 7 : seed % 3 == 1 ? 700 : 9000;
        ssh_session_t *ss = logged_in(COMMAND, seed % 4 ? (uint32_t)rand() % 50 : 0);
        nwrote = 0;
        for (int i = 0; i < 120; i++) {
            size_t n = (size_t)rand() % (rand() % 3 ? 60 : 3000), room = ssh_ringbuffer_free(&ss->rb_out);
            n = n < room ? n : room;                // as a command paced by its room
            if (n)
                CHECK_EQ(put(ss, rand() % 2, n), (int)n);
            if (rand() % 2)
                window_opens(1 + (uint32_t)rand() % step);
            if (rand() % 3 == 0)
                fake_all_ack();
            passes(rand() % 3);
        }
        window_opens(0x100000);
        for (int i = 0; i < 40; i++) {
            fake_all_ack();
            passes(1);
        }
        all_came();
        CHECK_EQ(ss->out_err_queued, 0u);
        for (size_t i = 0; i < ss->rb_out.size / 8; i++)
            CHECK(!ss->out_err[i]);                 // no byte is still marked
        end();
    }
}

// A client that takes nothing: neither stream moves, and once it reads again both go on. (It is one window.)
TEST(a_full_window_holds_both_and_lets_both_go) {
    for (int first = 0; first < 2; first++) {
        ssh_session_t *ss = logged_in(COMMAND, 0);
        nwrote = 0;
        put(ss, first, 8000);
        put(ss, !first, 100);
        passes(5);
        receive();
        CHECK_EQ(ncame, 0u);
        window_opens(8000);                         // all of the first, nothing of the other
        passes(3);
        fake_all_ack();
        passes(3);
        receive();
        CHECK_EQ(ncame, 8000u);
        CHECK_EQ(came_err[0], first);
        window_opens(100);
        passes(3);
        all_came();
        end();
    }
}

// Writes that find the buffer full wait and send from inside: what was taken before, between and after stays in its place.
TEST(a_write_that_waits_keeps_its_place) {
    for (int first = 0; first < 2; first++) {
        ssh_session_t *ss = logged_in(COMMAND, 0x200000);
        nwrote = 0;
        CHECK_EQ(put(ss, first, 8000), 8000);
        CHECK_EQ(put(ss, !first, 2000), 2000);
        CHECK_EQ(put(ss, first, 7000), 7000);
        CHECK(ss->rb_out.size < 17000);             // so they had to
        CHECK(!ss->output_stalled);
        for (int i = 0; i < 6; i++) {
            passes(1);
            fake_all_ack();
        }
        all_came();
        end();
    }
}

// The client goes with messages still queued: the next session in its place starts with none.
TEST(a_lost_connection_leaves_no_marks) {
    ssh_session_t *ss = logged_in(COMMAND, 0);
    nwrote = 0;
    put(ss, true, 5000);
    fake_reset(sh_conn(0));
    passes(3);
    CHECK(!ss->out_err);
    CHECK_EQ(ss->out_err_queued, 0u);
    end();
}

TEST(what_a_client_never_took_still_comes_and_no_more) {
    ssh_session_t *ss = logged_in(COMMAND, 0);
    nwrote = 0;
    put(ss, true, 8192);
    sh_stack_room(0);                               // no waiting
    CHECK_EQ(ssh_session_write_err(ss, "more", 4), 0);
    CHECK_EQ(ssh_session_write(ss, "more", 4), 0);
    CHECK(ss->output_stalled);
    CHECK_EQ(ss->out_err_queued, 8192u);
    sh_stack_room(SIZE_MAX);
    window_opens(0x10000);
    for (int i = 0; i < 6; i++) {
        passes(1);
        fake_all_ack();
    }
    all_came();
    CHECK_EQ(ssh_session_write_err(ss, "more", 4), 4);
    end();
}

// The end of the command: its status comes after both streams.
TEST(the_status_comes_last) {
    ssh_session_t *ss = logged_in(COMMAND, 0);
    nwrote = 0;
    put(ss, false, 3000);
    put(ss, true, 300);
    ss->exit_status = 7;
    ss->wait_reader = true;
    ss->busy = false;
    ssh_session_disconnect(ss);
    passes(3);
    size_t len;
    const uint8_t *out = fake_conn_output(sh_conn(0), &len);
    CHECK(!memmem(out, len, "exit-status", 11));
    window_opens(3000);
    for (int i = 0; i < 4; i++) {
        passes(2);
        fake_all_ack();
    }
    out = fake_conn_output(sh_conn(0), &len);
    CHECK(!memmem(out, len, "exit-status", 11));    // the message is still to come
    window_opens(300);
    for (int i = 0; i < 4; i++) {
        passes(2);
        fake_all_ack();
    }
    all_came();
    out = fake_conn_output(sh_conn(0), &len);
    CHECK(memmem(out, len, "exit-status\0\0\0\0\7", 16) != NULL);
    end();
}

TEST(a_terminal_has_one_stream) {
    for (int what = COMMAND_PTY; what <= SHELL_PTY; what++) {
        ssh_session_t *ss = logged_in(what, 0x200000);
        CHECK(!ss->out_err);
        CHECK_EQ(ssh_session_write_err(ss, "message", 7), 7);
        passes(1);
        receive();
        CHECK(ncame >= 7 && !memcmp(came + ncame - 7, "message", 7));
        for (size_t i = 0; i < ncame; i++)
            CHECK(!came_err[i]);
        end();
    }
}

TEST_MAIN(
    RUN(messages_come_apart_and_in_their_place);
    RUN(any_mix_through_any_window);
    RUN(a_full_window_holds_both_and_lets_both_go);
    RUN(a_write_that_waits_keeps_its_place);
    RUN(a_lost_connection_leaves_no_marks);
    RUN(what_a_client_never_took_still_comes_and_no_more);
    RUN(the_status_comes_last);
    RUN(a_terminal_has_one_stream);
)
