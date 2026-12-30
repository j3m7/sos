// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ssh_session_write() finding rb_out full, in pico-sshd's real server.c with real wolfSSH over the
// fake lwIP (tests/fuzz/sshd_harness.h). How it waits for room depends on the stack left under the
// caller (stackmon_room(), set by the test through sh_stack_room()):
//   - plenty: it takes the client's input in while it waits (the worker), and sends;
//   - enough to send, not to take input in: it only sends, and the input waits for the main loop;
//   - less: it doesn't wait at all; what doesn't fit is dropped, as for a client that isn't
//     reading (once per stall), and the session carries on once the output drains.
// And what the two buffers of a shell session must hold (SSHD_SHELL_IN_BUF, SSHD_SHELL_OUT_BUF).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"
#include "pico-sshd.h"
#include "pico/stdlib.h"
#include "ssh/sshd.h"
#include "test.h"

// The SSH_STACK_* figures in server.c: 3096 to take input in, 1952 to send, 2048 for interrupts.
#define ROOM_ALL (3096 + 2048)
#define ROOM_SEND (1952 + 2048)

static uint32_t client_window = 0x200000;       // what logged_in()'s channel opens with

static uint8_t msgs[4096];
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

// The queued messages, delivered as data on connection 0 (framed by the harness), no pass run.
static void deliver(void) {
    static uint8_t e[4 + sizeof(msgs)];
    e[0] = 0x10;
    e[1] = (uint8_t)(nmsgs >> 8);
    e[2] = (uint8_t)nmsgs;
    e[3] = 0;
    memcpy(e + 4, msgs, nmsgs);
    const uint8_t *d = e;
    size_t n = 4 + nmsgs;
    sh_event(&d, &n);
    nmsgs = 0;
}

static void passes(int n) {
    for (int i = 0; i < n; i++)
        sh_pass();
}

// A logged-in shell session on connection 0, everything so far acknowledged.
static ssh_session_t *logged_in(void) {
    nmsgs = 0;
    uint8_t b[64], *p = b;
    *p++ = 90;                                      // CHANNEL_OPEN "session"
    p = putstr(p, "session", 7);
    p = put32(p, 0);
    p = put32(p, client_window);
    p = put32(p, 0x8000);
    msg(b, (size_t)(p - b));
    p = b;
    *p++ = 98;                                      // CHANNEL_REQUEST "shell"
    p = put32(p, 0);
    p = putstr(p, "shell", 5);
    *p++ = 1;
    msg(b, (size_t)(p - b));

    sh_begin(SH_LOGGED_IN);
    static const uint8_t connect[] = {0x00, 0}, pass_ev[] = {0x70, 15}, ack[] = {0x40, 0xff, 0xff};
    const uint8_t *d = connect;
    size_t n = sizeof(connect);
    sh_event(&d, &n);
    deliver();
    for (int i = 0; i < 4; i++) {
        d = pass_ev;
        n = sizeof(pass_ev);
        sh_event(&d, &n);
        d = ack;
        n = sizeof(ack);
        sh_event(&d, &n);
    }
    CHECK_EQ(sh_reached(), SH_LOGIN);
    ssh_session_t *ss = ssh_server_session(sh_server(), 0);
    CHECK(ss->cstate == CS_CONNECT);
    return ss;
}

// TCP's send buffer and rb_out full, nothing acknowledged.
static void fill(ssh_session_t *ss) {
    static char x[8192];
    memset(x, 'x', sizeof(x));
    for (int r = 0; r < 8; r++) {
        ssh_session_write(ss, x, (int)ssh_ringbuffer_free(&ss->rb_out));
        ssh_session_send_output(ss);
        passes(2);
    }
    ssh_session_write(ss, x, (int)ssh_ringbuffer_free(&ss->rb_out));
    CHECK_EQ(ssh_ringbuffer_free(&ss->rb_out), 0u);
    CHECK(!ss->output_stalled);
}

// The client types TYPED (channel data), arriving while the server is busy. The harness's
// application echoes what it reads, so the main loop's taking it in shows in the output.
#define TYPED "q7Z"
static void client_types(void) {
    uint8_t b[32], *p = b;
    *p++ = 94;                                      // CHANNEL_DATA
    p = put32(p, 0);
    p = putstr(p, TYPED, 3);
    msg(b, (size_t)(p - b));
    deliver();
}

// A write of one byte into the full ring: how long it took.
static bool echoed(void) {
    size_t len;
    const uint8_t *out = fake_conn_output(sh_conn(0), &len);
    return out && memmem(out, len, TYPED, 3) != NULL;
}

static uint64_t write_one(ssh_session_t *ss) {
    fake_pass_begin();
    uint64_t t0 = time_us_64();
    CHECK_EQ(ssh_session_write(ss, "y", 1), 0);
    return time_us_64() - t0;
}

static void end(void) {
    fake_all_ack();
    passes(6);
    fake_all_hang_up();
    passes(2);
    sh_end();
}

TEST(with_room_the_write_takes_input_in_while_it_waits) {
    ssh_session_t *ss = logged_in();
    fill(ss);
    client_types();
    sh_stack_room(ROOM_ALL);
    uint64_t took = write_one(ss);
    CHECK(took >= 500 * 1000);                      // waited the whole SSH_WRITE_WAIT_US
    CHECK(ss->output_stalled);
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_in), 3u);  // taken in by the worker meanwhile
    end();
}

TEST(with_room_only_to_send_the_input_waits_for_the_main_loop) {
    ssh_session_t *ss = logged_in();
    fill(ss);
    client_types();
    sh_stack_room(ROOM_ALL - 1);
    uint64_t took = write_one(ss);
    CHECK(took >= 500 * 1000);                      // it still waited for ACKs
    CHECK(ss->output_stalled);
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_in), 0u);  // but took nothing in
    CHECK(ss->work_pending);                        // left for the main loop
    sh_stack_room(SIZE_MAX);
    fake_all_ack();
    passes(4);
    CHECK(echoed());                                // which takes it in
    end();
}

TEST(with_room_only_to_send_acks_make_room) {
    ssh_session_t *ss = logged_in();
    fill(ss);
    sh_stack_room(ROOM_SEND);
    fake_all_ack();                                 // ACKs that lwIP sees while it waits
    fake_pass_begin();
    CHECK_EQ(ssh_session_write(ss, "y", 1), 1);     // sent on, and the byte fits
    CHECK(!ss->output_stalled);
    end();
}

TEST(without_room_the_write_drops_at_once_and_the_session_carries_on) {
    ssh_session_t *ss = logged_in();
    fill(ss);
    client_types();
    sh_stack_room(ROOM_SEND - 1);
    size_t before = ssh_ringbuffer_used(&ss->rb_out);
    CHECK_EQ(write_one(ss), 0u);                    // no waiting, no sending
    CHECK(ss->output_stalled);
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_out), before);
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_in), 0u);
    CHECK_EQ(write_one(ss), 0u);                    // the stall holds: dropped, not retried
    CHECK_EQ(ssh_session_write_space(ss), 0);

    sh_stack_room(SIZE_MAX);                        // back in the main loop
    for (int i = 0; i < 6 && ssh_ringbuffer_used(&ss->rb_out); i++) {
        fake_all_ack();
        passes(2);
    }
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_out), 0u); // everything queued before went out
    CHECK(!ss->output_stalled);                     // the stall is over
    CHECK(ss->cstate == CS_CONNECT);
    CHECK(echoed());                                // and the input was taken in
    CHECK_EQ(ssh_session_write(ss, "z", 1), 1);
    end();
}

// `help` twice, typed ahead, on a link that acknowledges nothing for longer than a write waits: all
// of both is kept (SSHD_SHELL_OUT_BUF). The second is read once half the ring is free.
TEST(a_long_output_survives_a_link_that_stands_still) {
    static char help[7535];                         // its size on a Pico Plus 2 W, 2026-12-24
    memset(help, 'h', sizeof(help));
    fake_snd_buf(3 * TCP_MSS);                      // PICO_SSHD_TCP_SND_BUF (config/lwipopts.h)
    ssh_session_t *ss = logged_in();
    sh_stack_room(SIZE_MAX);
    for (int i = 0; i < 2; i++) {
        CHECK(ssh_ringbuffer_free(&ss->rb_out) >= ss->rb_out.size / 2);
        CHECK_EQ(ssh_session_write(ss, help, sizeof(help)), (int)sizeof(help));
        CHECK(!ss->output_stalled);
        ssh_session_send_output(ss);
        passes(2);
    }
    end();
    fake_snd_buf(TCP_SND_BUF);
}

// A paste: a line longer than the input ring holds (SSHD_SHELL_IN_BUF), then many short ones, faster
// than the shell reads. What has no place waits in wolfSSH's channel buffer: all of it arrives, in
// order. Each round is within the 4 KB window a client has.
TEST(a_paste_larger_than_the_input_buffer_arrives_whole) {
    enum { PIECE = 1000, PIECES = 3, ROUNDS = 5, ALL = PIECE * PIECES * ROUNDS };
    static char paste[ALL], got[ALL + 1];
    size_t at = 0, have = 0;
    for (; at < 2500; at++)
        paste[at] = (char)('a' + at % 23);
    for (unsigned line = 0; at < ALL; line++) {
        char s[32];
        int n = snprintf(s, sizeof(s), "\recho line %u", line);
        for (int i = 0; i < n && at < ALL; i++)
            paste[at++] = s[i];
    }
    ssh_session_t *ss = logged_in();
    sh_stack_room(SIZE_MAX);
    at = 0;
    for (int r = 0; r < ROUNDS; r++) {
        for (int k = 0; k < PIECES; k++, at += PIECE) {     // the shell reads nothing meanwhile
            static uint8_t b[16 + PIECE];
            uint8_t *p = b;
            *p++ = 94;                              // CHANNEL_DATA
            p = put32(p, 0);
            p = putstr(p, paste + at, PIECE);
            msg(b, (size_t)(p - b));
            deliver();
            fake_pass_begin();
            ssh_server_service(sh_server());
        }
        CHECK_EQ(ssh_ringbuffer_used(&ss->rb_in), (size_t)SSHD_SHELL_IN_BUF);   // full
        for (int i = 0; i < 400 && have < at; i++) {
            int n = ssh_session_read(ss, got + have, (int)(have + 37 < ALL ? 37 : ALL - have));
            CHECK(n >= 0);
            have += (size_t)(n > 0 ? n : 0);
            if (i % 5 == 0) {
                fake_all_ack();
                fake_pass_begin();
                ssh_server_service(sh_server());
            }
        }
        CHECK_EQ(have, at);
    }
    CHECK(!memcmp(got, paste, ALL));
    end();
}

// A client that reads slowly: its window opens a little at a time.
#define OPENED 256
static uint64_t opens_next;
static void opens_slowly(void) {
    fake_all_ack();
    if (time_us_64() < opens_next)
        return;
    opens_next = time_us_64() + 450 * 1000;
    uint8_t b[16], *p = b;
    *p++ = 93;                                      // CHANNEL_WINDOW_ADJUST
    p = put32(p, 0);
    p = put32(p, OPENED);
    msg(b, (size_t)(p - b));
    deliver();
}

// Many lines printed in one pass, each of which gets its room in time: together they wait no longer
// than SSH_PASS_WAIT_US. The next pass has its whole wait again.
TEST(the_writes_of_one_pass_wait_a_second_together) {
    static char line[100];
    memset(line, 'l', sizeof(line));
    client_window = 0;
    ssh_session_t *ss = logged_in();
    sh_stack_room(ROOM_ALL);
    opens_next = time_us_64() + 450 * 1000;
    fake_sleep_hook = opens_slowly;
    uint64_t t0 = time_us_64();
    unsigned waited = 0, whole = 0;
    for (int i = 0; i < 300; i++) {
        fake_pass_begin();                          // the fake's limit on sleeps only: no server pass
        uint64_t a = time_us_64();
        whole += ssh_session_write(ss, line, sizeof(line)) == (int)sizeof(line);
        waited += time_us_64() != a;
    }
    uint64_t took = time_us_64() - t0;
    CHECK(waited >= 3 && whole > 80);               // some got their room, and then no more waiting
    CHECK(took >= 1000 * 1000 && took < 1010 * 1000);
    CHECK(ss->output_stalled);

    fake_sleep_hook = NULL;                         // the client reads everything
    uint8_t b[16], *p = b;
    *p++ = 93;
    p = put32(p, 0);
    p = put32(p, 0x100000);
    msg(b, (size_t)(p - b));
    deliver();
    for (int i = 0; i < 12 && ss->output_stalled; i++) {
        fake_all_ack();
        passes(2);
    }
    CHECK(!ss->output_stalled);
    fill(ss);
    passes(1);
    CHECK_EQ(ssh_ringbuffer_free(&ss->rb_out), 0u);
    took = write_one(ss);
    CHECK(took >= 500 * 1000 && took < 510 * 1000);
    client_window = 0x200000;
    end();
}

TEST_MAIN(
    RUN(the_writes_of_one_pass_wait_a_second_together);
    RUN(with_room_the_write_takes_input_in_while_it_waits);
    RUN(with_room_only_to_send_the_input_waits_for_the_main_loop);
    RUN(with_room_only_to_send_acks_make_room);
    RUN(without_room_the_write_drops_at_once_and_the_session_carries_on);
    RUN(a_long_output_survives_a_link_that_stands_still);
    RUN(a_paste_larger_than_the_input_buffer_arrives_whole);
)
