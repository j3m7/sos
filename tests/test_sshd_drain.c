// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A shell session's graceful disconnect in pico-sshd's real server.c (ssh_session_disconnect(),
// then ssh_session_finish()), with real wolfSSH over the fake lwIP (tests/fuzz/sshd_harness.h),
// the server starting logged in with the client's messages in the clear:
//   - exit status, EOF and channel close go out only once the client has acknowledged everything
//     sent before them (#901): lwIP's heap may have no room for them while earlier output is
//     unacknowledged, whatever tcp_sndbuf() says, and wolfSSH_stream_exit() can't be resumed;
//   - the drain limit counts from the last progress, not from the disconnect (#902): a client
//     that reads slowly gets all of its output, one that stops reading is dropped
//     SSH_DRAIN_TIMEOUT_US (10 s) after it last took some, and one that keeps taking a little
//     at a time is still closed SSH_DRAIN_MAX_US (5 min) after the disconnect;
//   - none of that is for a connection that never logged in: only a logged-in session (CS_CONNECT)
//     enters CS_CLOSING, any other is closed at once, output queued or not;
//   - a client that closes the session channel ends the session at once, with or without EOF
//     first, even if it keeps the TCP connection open (#1103).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"
#include "pico-sshd.h"
#include "test.h"

// --- the client's messages (as tests/test_sshd_rings.c) ----------------------------------------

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

static void shell_channel(void) {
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
}

static void send_all(void) {
    static uint8_t e[4 + sizeof(msgs)];
    static const uint8_t connect[] = {0x00, 0}, passes[] = {0x70, 15}, ack[] = {0x40, 0xff, 0xff};
    const uint8_t *d = connect;
    size_t n = sizeof(connect);
    sh_event(&d, &n);
    e[0] = 0x10;
    e[1] = (uint8_t)(nmsgs >> 8);
    e[2] = (uint8_t)nmsgs;
    e[3] = 0;
    memcpy(e + 4, msgs, nmsgs);
    d = e;
    n = 4 + nmsgs;
    sh_event(&d, &n);
    for (int i = 0; i < 4; i++) {
        d = passes;
        n = sizeof(passes);
        sh_event(&d, &n);
        d = ack;
        n = sizeof(ack);
        sh_event(&d, &n);
    }
}

// More of the client's messages on connection 0 after the login (msgs from the start), then
// passes and acknowledgements as send_all() does.
static void send_more(void) {
    static uint8_t e[4 + sizeof(msgs)];
    static const uint8_t passes_ev[] = {0x70, 15}, ack[] = {0x40, 0xff, 0xff};
    e[0] = 0x10;
    e[1] = (uint8_t)(nmsgs >> 8);
    e[2] = (uint8_t)nmsgs;
    e[3] = 0;
    memcpy(e + 4, msgs, nmsgs);
    const uint8_t *d = e;
    size_t n = 4 + nmsgs;
    sh_event(&d, &n);
    for (int i = 0; i < 4; i++) {
        d = passes_ev;
        n = sizeof(passes_ev);
        sh_event(&d, &n);
        d = ack;
        n = sizeof(ack);
        sh_event(&d, &n);
    }
}

// CHANNEL_EOF (96) or CHANNEL_CLOSE (97) for the session channel (the server's channel 0).
static void channel_msg(uint8_t type) {
    uint8_t b[8], *p = b;
    *p++ = type;
    p = put32(p, 0);
    msg(b, (size_t)(p - b));
}

// --- the server's side ------------------------------------------------------------------------

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

#define MSG_CHANNEL_CLOSE 97

// The server sent an SSH message of this type (its packets are in the clear here).
static bool sent(uint8_t type) {
    size_t len;
    const uint8_t *out = fake_conn_output(sh_conn(0), &len);
    for (size_t off = 0; out && off + 6 <= len;) {
        uint32_t plen = get32(out + off);
        if (plen < 2 || off + 4 + plen > len)
            break;
        if (out[off + 5] == type)
            return true;
        off += 4 + plen;
    }
    return false;
}

static ssh_session_t *session0(void) {
    return ssh_server_session(sh_server(), 0);
}

static void passes(int n) {
    for (int i = 0; i < n; i++)
        sh_pass();
}

// A logged-in shell session on connection 0, everything so far acknowledged.
static ssh_session_t *logged_in(void) {
    nmsgs = 0;
    shell_channel();
    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_LOGIN);
    ssh_session_t *ss = session0();
    CHECK(ss->cstate == CS_CONNECT);
    return ss;
}

// As much output as the session takes, `rounds` times, each sent on as far as TCP allows.
static void fill(ssh_session_t *ss, int rounds) {
    static char x[8192];
    memset(x, 'x', sizeof(x));
    for (int r = 0; r < rounds; r++) {
        int space = ssh_session_write_space(ss);
        if (space > (int)sizeof(x))
            space = (int)sizeof(x);
        if (space > 0)
            ssh_session_write(ss, x, space);
        ssh_session_send_output(ss);
        passes(2);
    }
}

#define S (1000 * 1000)

// --- the tests --------------------------------------------------------------------------------

TEST(exit_waits_until_everything_sent_is_acknowledged) {
    ssh_session_t *ss = logged_in();
    static const char out[2000] = {'o'};
    CHECK_EQ(ssh_session_write(ss, out, (int)sizeof(out)), (int)sizeof(out));
    ssh_session_send_output(ss);
    passes(2);
    fake_conn_t *c = sh_conn(0);
    CHECK(fake_conn_unacked(c) >= sizeof(out));     // sent, not acknowledged
    CHECK(fake_conn_unacked(c) + 512 < 8 * 1460);   // tcp_sndbuf() shows room for the exit

    ssh_session_disconnect(ss);
    passes(4);
    CHECK(ss->cstate == CS_CLOSING);
    CHECK(!ss->exit_sent);                          // room by tcp_sndbuf(), but unacknowledged
    CHECK(!sent(MSG_CHANNEL_CLOSE));

    fake_all_ack();
    passes(4);
    CHECK(ss->exit_sent);
    CHECK(sent(MSG_CHANNEL_CLOSE));
    fake_all_hang_up();
    passes(2);
    sh_end();
}

TEST(a_slow_reader_gets_all_its_output) {
    ssh_session_t *ss = logged_in();
    fill(ss, 4);                                    // TCP's send buffer full, rb_out too
    fake_conn_t *c = sh_conn(0);
    CHECK(ssh_ringbuffer_used(&ss->rb_out) > 0);

    ssh_session_disconnect(ss);
    int t;
    for (t = 0; t < 200 && !ss->exit_sent && ss->cstate == CS_CLOSING; t += 2) {
        fake_ack(c, 500);                           // 250 bytes/s: well past the 10 s limit
        fake_time(2 * S);
        passes(3);
    }
    CHECK(t > 10);                                  // the fixed deadline would have cut it off
    CHECK(ss->exit_sent);
    CHECK(sent(MSG_CHANNEL_CLOSE));
    fake_all_hang_up();
    passes(2);
    sh_end();
}

TEST(a_client_that_stops_reading_is_dropped_10_s_after_its_last_progress) {
    ssh_session_t *ss = logged_in();
    fill(ss, 4);
    fake_conn_t *c = sh_conn(0);
    ssh_session_disconnect(ss);
    for (int t = 0; t < 8; t += 2) {                // 8 s of progress, then none
        fake_ack(c, 500);
        fake_time(2 * S);
        passes(3);
    }
    CHECK(ss->cstate == CS_CLOSING);
    fake_time(9 * S);                               // 9 s since the last progress: still on
    passes(3);
    CHECK(ss->cstate == CS_CLOSING);
    fake_time(2 * S);                               // 11 s: dropped
    passes(3);
    CHECK(ss->cstate != CS_CLOSING);
    CHECK(!ss->exit_sent);
    fake_all_hang_up();
    passes(2);
    sh_end();
}

TEST(a_trickling_reader_is_closed_5_min_after_the_disconnect) {
    ssh_session_t *ss = logged_in();
    fill(ss, 4);
    fake_conn_t *c = sh_conn(0);
    ssh_session_disconnect(ss);
    int t;
    for (t = 0; t < 400 && ss->cstate == CS_CLOSING; t += 9) {
        fake_ack(c, 100);                           // 100 bytes every 9 s: progress, barely
        fake_time(9 * S);
        passes(3);
    }
    CHECK(t > 290);                                 // never dropped for want of progress
    CHECK(t <= 310);                                // but within one step of 5 min
    CHECK(ss->cstate != CS_CLOSING);
    CHECK(!ss->exit_sent);
    fake_all_hang_up();
    passes(2);
    sh_end();
}

// `ssh board cat log | less`: the client takes nothing for long, before and after the exit status, and still
// gets all. Closed on it, it would report the status it has, and the rest would be missing with nobody told.
TEST(a_commands_reader_may_take_its_time) {
    ssh_session_t *ss = logged_in();
    ss->wait_reader = true;
    fill(ss, 4);
    ssh_session_disconnect(ss);
    for (int t = 0; t < 20; t++) {
        fake_time(60 * S);
        passes(3);
    }
    CHECK(ss->cstate == CS_CLOSING);                // 20 min without progress
    for (int t = 0; t < 200 && !ss->exit_sent; t++) {
        fake_ack(sh_conn(0), 500);
        passes(3);
    }
    CHECK(ss->exit_sent);
    for (int t = 0; t < 35; t++) {
        fake_time(60 * S);
        passes(2);
    }
    CHECK(ss->cstate == CS_CLOSING);                // and 35 min for the client's own reader

    uint32_t id = ss->session_id;                   // and nobody takes its slot meanwhile
    for (uint16_t i = 0; i < 4; i++) {
        fake_connect(0x0a000900u + i, (uint16_t)(50000 + i));
        passes(2);
    }
    CHECK(ss->cstate == CS_CLOSING);
    CHECK_EQ(ss->session_id, id);
    for (int t = 0; t < 6; t++) {
        fake_time(60 * S);
        passes(2);
    }
    CHECK(ss->cstate != CS_CLOSING || ss->session_id != id);    // an hour in all: enough
    fake_all_hang_up();
    passes(2);
    sh_end();
}

// A command that has ended, its status sent, and its client still busy passing the output on.
static ssh_session_t *waiting(void) {
    ssh_session_t *ss = logged_in();
    ss->wait_reader = true;
    ssh_session_disconnect(ss);
    for (int t = 0; t < 10 && !ss->exit_sent; t++) {
        fake_all_ack();
        passes(3);
    }
    CHECK(ss->exit_sent);
    fake_time(60 * S);
    passes(3);
    CHECK(ss->cstate == CS_CLOSING);
    return ss;
}

// The client closes its channel once it has passed all on. It may keep the connection for its next command
// (OpenSSH's ControlPersist), which would find nobody there: closed at once, it opens a new one.
TEST(the_clients_channel_close_ends_the_wait) {
    ssh_session_t *ss = waiting();
    nmsgs = 0;
    channel_msg(MSG_CHANNEL_CLOSE);
    static const uint8_t bye[] = {1, 0, 0, 0, 11, 0, 0, 0, 0, 0, 0, 0, 0};  // DISCONNECT, by application, in the same
    msg(bye, sizeof(bye));                                                  // segment
    send_more();
    passes(3);
    CHECK(ss->cstate != CS_CLOSING);
    CHECK(!fake_conn_closed_with_rst(sh_conn(0)));  // OpenSSH could take that for a lost connection: 255
    CHECK(!fake_conn_open(sh_conn(0)) || fake_conn_shut(sh_conn(0)));
    fake_all_hang_up();
    passes(2);
    sh_end();
}

// `printf 'cat log\n' | ssh -T board | less`: the client's EOF ends the session, and its reader takes its time.
TEST(lines_piped_in_wait_for_their_reader_too) {
    ssh_session_t *ss = logged_in();
    nmsgs = 0;
    channel_msg(96);
    send_more();
    for (int t = 0; t < 10 && !ss->exit_sent; t++) {
        fake_all_ack();
        passes(3);
    }
    CHECK(ss->exit_sent);
    for (int t = 0; t < 30; t++) {
        fake_time(60 * S);
        passes(2);
    }
    CHECK(ss->cstate == CS_CLOSING);
    CHECK(!ssh_session_given_up(ss));
    fake_all_hang_up();
    passes(2);
    sh_end();
}

TEST(the_wait_for_a_reader_can_be_given_up) {
    ssh_session_t *ss = waiting();
    ssh_session_give_up(ss);
    fake_time(1);
    passes(2);
    CHECK(ss->cstate != CS_CLOSING);
    fake_all_hang_up();
    passes(2);
    sh_end();
}

TEST(a_connection_that_never_logged_in_is_closed_at_once) {
    sh_begin(SH_KEYED);                             // user auth in the clear
    static const uint8_t connect[] = {0x00, 0}, passes_ev[] = {0x70, 15};
    const uint8_t *d = connect;
    size_t n = sizeof(connect);
    sh_event(&d, &n);
    nmsgs = 0;
    uint8_t b[32], *p = b;
    *p++ = 5;                                       // SERVICE_REQUEST "ssh-userauth"
    p = putstr(p, "ssh-userauth", 12);
    msg(b, (size_t)(p - b));
    static uint8_t e[4 + 64];
    e[0] = 0x10;
    e[1] = 0;
    e[2] = (uint8_t)nmsgs;
    e[3] = 0;
    memcpy(e + 4, msgs, nmsgs);
    d = e;
    n = 4 + nmsgs;
    sh_event(&d, &n);
    d = passes_ev;
    n = sizeof(passes_ev);
    sh_event(&d, &n);
    ssh_session_t *ss = session0();
    CHECK(ss->cstate == CS_ACCEPT);
    CHECK(fake_conn_unacked(sh_conn(0)) > 0);       // output sent, none acknowledged

    ssh_session_disconnect(ss);
    CHECK(ss->cstate != CS_CLOSING);
    passes(2);
    CHECK(ss->cstate == CS_NONE);                   // the slot is free again
    fake_all_hang_up();
    passes(2);
    sh_end();
}

// #1103: the client closes the session channel and keeps the TCP connection open. wolfSSH
// answers the close and removes the channel; the session must end with it, not hold its slot.
TEST(a_channel_closed_without_eof_ends_the_session) {
    ssh_session_t *ss = logged_in();
    nmsgs = 0;
    channel_msg(97);
    send_more();
    CHECK(ss->cstate == CS_NONE);                   // the slot is free again
    CHECK(!fake_conn_open(sh_conn(0)));
    fake_all_hang_up();
    passes(2);
    sh_end();
}

// With EOF first, while a command still runs (busy), the close ends the session at once,
// rather than leaving it to the drain limit once the command finishes.
TEST(a_channel_closed_after_eof_while_busy_ends_the_session) {
    ssh_session_t *ss = logged_in();
    ss->busy = true;
    nmsgs = 0;
    channel_msg(96);
    send_more();
    CHECK(ss->cstate == CS_CONNECT);                // EOF alone: the command goes on
    CHECK(ss->eof_received);
    nmsgs = 0;
    channel_msg(97);
    send_more();
    CHECK(ss->cstate == CS_NONE);
    CHECK(!fake_conn_open(sh_conn(0)));
    fake_all_hang_up();
    passes(2);
    sh_end();
}

// The same with input the busy command hasn't read: wolfSSH keeps such a channel for its data (since
// 1.7.0), closed all the same.
TEST(a_channel_closed_with_input_unread_ends_the_session) {
    ssh_session_t *ss = logged_in();
    ss->busy = sh_reads_nothing = true;
    uint8_t b[9 + 1000], left[1];
    memset(b, 'x', sizeof(b));
    b[0] = 94;                                      // CHANNEL_DATA
    put32(put32(b + 1, 0), 1000);
    for (int i = 0; i < 16 && wolfSSH_ChannelIdPeek(ss->ssh, 0, left, 1) <= 0; i++) {
        nmsgs = 0;
        msg(b, sizeof(b));
        send_more();
    }
    CHECK(ssh_ringbuffer_free(&ss->rb_in) == 0);
    CHECK(wolfSSH_ChannelIdPeek(ss->ssh, 0, left, 1) > 0);
    CHECK(ss->cstate == CS_CONNECT);
    nmsgs = 0;
    channel_msg(97);
    send_more();
    CHECK(ss->cstate == CS_NONE);
    CHECK(!fake_conn_open(sh_conn(0)));
    fake_all_hang_up();
    passes(2);
    sh_end();
}

TEST_MAIN(
    RUN(exit_waits_until_everything_sent_is_acknowledged);
    RUN(a_slow_reader_gets_all_its_output);
    RUN(a_client_that_stops_reading_is_dropped_10_s_after_its_last_progress);
    RUN(a_trickling_reader_is_closed_5_min_after_the_disconnect);
    RUN(a_commands_reader_may_take_its_time);
    RUN(the_clients_channel_close_ends_the_wait);
    RUN(lines_piped_in_wait_for_their_reader_too);
    RUN(the_wait_for_a_reader_can_be_given_up);
    RUN(a_connection_that_never_logged_in_is_closed_at_once);
    RUN(a_channel_closed_without_eof_ends_the_session);
    RUN(a_channel_closed_after_eof_while_busy_ends_the_session);
    RUN(a_channel_closed_with_input_unread_ends_the_session);
)
