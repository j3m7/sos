// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's 500 ms poll callback (#1225), in its real server.c with real wolfSSH over the fake
// lwIP (tests/fuzz/sshd_harness.h). It flags a session for work only while a send is stalled:
//   - an idle session, everything acknowledged, gets no work from the poll (no wolfSSH call),
//     so under wake-on-event it wouldn't wake the main loop;
//   - a send that finds lwIP's heap short with nothing of the session in flight gets no sent
//     callback: the poll is what retries it, and the output then goes out;
//   - a send stalled on a full TCP send buffer, data queued, is left to the client's ACK: the
//     poll doesn't flag it, so a client that stops reading costs no poll work.
// And the main loop's wakes (wake-on-event.md §3.3, §3.5): a connection wakes it as WAKE_SSH_PRE
// until it has logged in, then as its slot's WAKE_SSH_IN; packets queued behind one another all
// reach the shell in one pass; ssh_session_input_waiting() says when typed input waits.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/loopwake.h"
#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"
#include "pico-sshd.h"
#include "pico/stdlib.h"
#include "test.h"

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
    p = put32(p, 0x200000);
    p = put32(p, 0x8000);
    msg(b, (size_t)(p - b));
    p = b;
    *p++ = 98;                                      // CHANNEL_REQUEST "shell"
    p = put32(p, 0);
    p = putstr(p, "shell", 5);
    *p++ = 1;
    msg(b, (size_t)(p - b));

    sh_begin(SH_LOGGED_IN);
    static const uint8_t connect[] = {0x00, 0};
    const uint8_t *d = connect;
    size_t n = sizeof(connect);
    sh_event(&d, &n);
    deliver();
    for (int i = 0; i < 4; i++) {
        passes(15);
        fake_all_ack();
    }
    passes(4);
    CHECK_EQ(sh_reached(), SH_LOGIN);
    ssh_session_t *ss = ssh_server_session(sh_server(), 0);
    CHECK(ss->cstate == CS_CONNECT);
    CHECK_EQ(fake_conn_unacked(sh_conn(0)), 0u);
    return ss;
}

static size_t sent(void) {
    size_t len;
    fake_conn_output(sh_conn(0), &len);
    return len;
}

// The application writes `len` bytes to the session and sends them (as sshd.c does after the
// shell has run).
static void app_writes(ssh_session_t *ss, size_t len) {
    static char x[2048];
    memset(x, 'x', sizeof(x));
    CHECK(len <= sizeof(x));
    CHECK_EQ(ssh_session_write(ss, x, (int)len), (int)len);
    ssh_session_send_output(ss);
}

// A CHANNEL_DATA message for channel 0 carrying `text`, queued.
static void channel_data(const char *text) {
    uint8_t b[128], *p = b;
    *p++ = 94;                                      // CHANNEL_DATA
    p = put32(p, 0);
    p = putstr(p, text, strlen(text));
    msg(b, (size_t)(p - b));
}

static void end(void) {
    fake_all_ack();
    passes(6);
    fake_all_hang_up();
    passes(2);
    sh_end();
}

TEST(an_idle_session_gets_no_work_from_the_poll) {
    ssh_session_t *ss = logged_in();
    ssh_server_t *st = sh_server();
    CHECK(!ss->work_pending);
    CHECK(!ss->send_blocked);
    uint32_t calls = st->work_calls;
    size_t out = sent();
    for (int i = 0; i < 20; i++) {                  // 10 s of polls
        fake_time(500 * 1000);
        fake_irq();                                 // the poll callback runs here
        CHECK(!ss->work_pending);
        passes(1);
    }
    CHECK_EQ(st->work_calls, calls);                // no wolfSSH call for it
    CHECK_EQ(sent(), out);
    CHECK(ss->cstate == CS_CONNECT);
    end();
}

TEST(a_send_short_of_heap_with_nothing_in_flight_is_retried_by_the_poll) {
    ssh_session_t *ss = logged_in();
    fake_fail(sh_conn(0), FAKE_FAIL_WRITE, 1);      // lwIP's heap short, once
    size_t out = sent();
    app_writes(ss, 100);
    CHECK_EQ(sent(), out);                          // nothing went
    CHECK(ss->send_blocked);
    CHECK_EQ(fake_conn_unacked(sh_conn(0)), 0u);    // and nothing is in flight: no ACK will come
    passes(10);
    CHECK_EQ(sent(), out);                          // no event, no retry
    fake_time(500 * 1000);                          // the poll
    passes(2);
    CHECK(sent() > out + 100);                      // the packet went out
    CHECK(!ss->send_blocked);
    fake_all_ack();
    passes(2);
    fake_time(500 * 1000);                          // and the poll is quiet again
    fake_irq();
    CHECK(!ss->work_pending);
    end();
}

TEST(a_send_stalled_on_a_full_buffer_is_restarted_by_the_ack) {
    ssh_session_t *ss = logged_in();
    // Fill TCP's send buffer, nothing acknowledged, until wolfSSH holds output TCP refused.
    for (int i = 0; i < 16 && !wolfSSH_OutputPending(ss->ssh); i++) {
        app_writes(ss, 2048);
        passes(1);
    }
    CHECK(wolfSSH_OutputPending(ss->ssh));
    CHECK(fake_conn_unacked(sh_conn(0)) > 0);
    CHECK(!ss->send_blocked);                       // data queued: the ACK restarts the send
    passes(2);
    for (int i = 0; i < 4; i++) {                   // so the poll leaves the session alone
        fake_time(500 * 1000);
        fake_irq();
        CHECK(!ss->work_pending);
    }
    size_t out = sent();
    fake_all_ack();                                 // the sent callback
    passes(2);
    CHECK(sent() > out);
    end();
}

TEST(a_connection_wakes_the_loop_by_its_login_state) {
    (void)loop_pass_begin();
    ssh_session_t *ss = logged_in();                // its handshake woke the loop as a peer
    (void)ss;
    (void)loop_pass_begin();
    channel_data("ls\r");
    deliver();
    fake_irq();                                     // the recv callback
    CHECK_EQ(loop_pass_begin(), WAKE_SSH_IN(0));    // logged in: its slot's bit, no gap
    end();
    (void)loop_pass_begin();
}

TEST(a_peer_not_logged_in_wakes_with_the_gapped_class) {
    (void)loop_pass_begin();
    sh_begin(SH_LOGGED_IN);
    static const uint8_t connect[] = {0x00, 0};
    const uint8_t *d = connect;
    size_t n = sizeof(connect);
    sh_event(&d, &n);
    fake_irq();                                     // the accept callback
    CHECK_EQ(loop_pass_begin(), WAKE_SSH_PRE);      // accepted
    passes(2);
    end();
    (void)loop_pass_begin();
}

// Packets queued behind one another reach rb_in in one pass (§3.5), not one a pass.
TEST(queued_packets_all_reach_the_shell_in_one_pass) {
    ssh_session_t *ss = logged_in();
    char buf[64];
    while (ssh_session_read(ss, buf, sizeof(buf)) > 0)
        ;
    channel_data("one ");
    channel_data("two ");
    channel_data("three\r");
    deliver();
    fake_irq();
    CHECK(!ssh_session_input_waiting(ss, true));    // still encrypted
    CHECK(ssh_session_input_waiting(ss, false));
    ssh_server_service(sh_server());                // one service, without the harness's app
    CHECK(ssh_session_input_waiting(ss, true));
    int got = ssh_session_read(ss, buf, sizeof(buf) - 1);
    CHECK(got > 0);
    buf[got > 0 ? got : 0] = '\0';
    CHECK(strcmp(buf, "one two three\r") == 0);
    CHECK(!ssh_session_input_waiting(ss, false));   // read: nothing waits
    end();
    (void)loop_pass_begin();
}

// Input that output flow control holds back isn't "waiting": the shell can't read it yet.
TEST(input_held_back_for_output_isnt_waiting) {
    ssh_session_t *ss = logged_in();
    char buf[64];
    while (ssh_session_read(ss, buf, sizeof(buf)) > 0)
        ;
    channel_data("x");
    deliver();
    fake_irq();
    ssh_server_service(sh_server());
    CHECK(ssh_session_input_waiting(ss, true));
    static char out[16384];
    memset(out, 'o', sizeof(out));
    int room = ssh_session_write_space(ss);         // output queued, not yet sent: rb_out full
    CHECK(room > 0 && room <= (int)sizeof(out));
    CHECK_EQ(ssh_session_write(ss, out, room), room);
    CHECK(!ssh_session_input_waiting(ss, true));    // rb_out past its reserve: held back
    CHECK(!ssh_session_input_waiting(ss, false));
    CHECK_EQ(ssh_session_read(ss, buf, sizeof(buf)), 0);
    end();
    (void)loop_pass_begin();
}

// The client's EOF counts as the end of the input once the shell has read everything before it,
// and `busy` (a question that hasn't heard it yet, #1155) keeps the session until then.
TEST(input_ends_once_the_shell_has_read_it_all) {
    ssh_session_t *ss = logged_in();
    char buf[64];
    while (ssh_session_read(ss, buf, sizeof(buf)) > 0)
        ;
    CHECK(!ssh_session_input_ended(ss));
    channel_data("last\r");
    uint8_t b[8], *p = b;
    *p++ = 96;                                      // CHANNEL_EOF
    p = put32(p, 0);
    msg(b, (size_t)(p - b));
    deliver();
    fake_irq();
    for (int i = 0; i < 4; i++)
        ssh_server_service(sh_server());
    CHECK(ss->eof_received);
    CHECK(!ssh_session_input_ended(ss));            // "last" is still unread
    CHECK(ssh_session_read(ss, buf, sizeof(buf)) > 0);
    CHECK(ssh_session_input_ended(ss));
    ss->busy = true;
    ssh_server_service(sh_server());
    CHECK(ss->cstate == CS_CONNECT);
    ss->busy = false;
    ssh_server_service(sh_server());
    CHECK(ss->cstate != CS_CONNECT);
    CHECK(!ssh_session_input_ended(ss));
    end();
    (void)loop_pass_begin();
}

TEST_MAIN(
    RUN(an_idle_session_gets_no_work_from_the_poll);
    RUN(a_send_short_of_heap_with_nothing_in_flight_is_retried_by_the_poll);
    RUN(a_send_stalled_on_a_full_buffer_is_restarted_by_the_ack);
    RUN(a_connection_wakes_the_loop_by_its_login_state);
    RUN(a_peer_not_logged_in_wakes_with_the_gapped_class);
    RUN(queued_packets_all_reach_the_shell_in_one_pass);
    RUN(input_held_back_for_output_isnt_waiting);
    RUN(input_ends_once_the_shell_has_read_it_all);
)
