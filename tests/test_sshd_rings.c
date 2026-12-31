// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shell's input and output buffers (rb_in, rb_out) in pico-sshd's real server.c, with real
// wolfSSH over the fake lwIP (tests/fuzz/sshd_harness.h), the server starting logged in with the
// client's messages in the clear: a shell login gets them; an SFTP session, served by wolfSSH's
// SFTP code on the channel itself, gets none, and stays SFTP when the client then asks for a
// shell (on its channel or a second one). And the receive windows: a shell keeps the initial TCP
// and SSH windows (rb_tcp_in and wolfSSH's channel buffer that size), an SFTP session grows both,
// tells the client, and gives the whole TCP window back at close.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/loopwake.h"
#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"
#include "pico-sshd.h"
#include "ssh/sshd.h"
#include "test.h"

#include <wolfssh/internal.h>               // the channel's buffer, to check its size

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

// One record for the harness: a big-endian 16-bit length and the SSH message.
static void msg(const uint8_t *body, size_t n) {
    msgs[nmsgs++] = (uint8_t)(n >> 8);
    msgs[nmsgs++] = (uint8_t)n;
    memcpy(msgs + nmsgs, body, n);
    nmsgs += n;
}

// CHANNEL_OPEN "session" with the client's channel number `ch`.
static void channel_open(uint32_t ch) {
    uint8_t b[64], *p = b;
    *p++ = 90;
    p = putstr(p, "session", 7);
    p = put32(p, ch);
    p = put32(p, 0x200000);
    p = put32(p, 0x8000);
    msg(b, (size_t)(p - b));
}

// CHANNEL_REQUEST on the server's channel `ch`: "shell", or "subsystem" "sftp".
static void channel_request(uint32_t ch, bool sftp) {
    uint8_t b[64], *p = b;
    *p++ = 98;
    p = put32(p, ch);
    p = sftp ? putstr(p, "subsystem", 9) : putstr(p, "shell", 5);
    *p++ = 1;                                       // want reply
    if (sftp)
        p = putstr(p, "sftp", 4);
    msg(b, (size_t)(p - b));
}

// SFTP INIT (version 3) as channel data on channel 0.
static void sftp_init(void) {
    uint8_t m[32], *q = m;
    *q++ = 94;
    q = put32(q, 0);
    q = put32(q, 9);
    q = put32(q, 5);
    *q++ = 1;
    q = put32(q, 3);
    msg(m, (size_t)(q - m));
}

// The records as one data event on connection 0, then service passes and ACKs.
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

static ssh_session_t *session0(void) {
    return ssh_server_session(sh_server(), 0);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// The bytes the server's CHANNEL_WINDOW_ADJUSTs gave the client in all (its packets are in the
// clear here).
static uint32_t window_adjusts(void) {
    size_t len;
    uint32_t total = 0;
    const uint8_t *out = fake_conn_output(sh_conn(0), &len);
    for (size_t off = 0; out && off + 6 <= len;) {
        uint32_t plen = get32(out + off);
        if (plen < 2 || off + 4 + plen > len)
            break;
        if (out[off + 5] == 93 && plen >= 1 + 1 + 8)    // type, channel, bytes to add
            total += get32(out + off + 10);
        off += 4 + plen;
    }
    return total;
}

// The size of wolfSSH's input buffer for the session's channel: its window's.
static uint32_t channel_buffer(ssh_session_t *ss) {
    WOLFSSH_CHANNEL *ch = wolfSSH_ChannelNext(ss->ssh, NULL);
    return ch ? ch->inputBuffer.bufferSz : 0;
}

TEST(a_shell_login_gets_the_shell_buffers) {
    nmsgs = 0;
    channel_open(0);
    channel_request(0, false);
    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_LOGIN);
    ssh_session_t *ss = session0();
    CHECK(!ss->sftp);
    CHECK(ss->rb_in.buf != NULL && ss->rb_in.size == SSHD_SHELL_IN_BUF);
    CHECK(ss->rb_out.buf != NULL && ss->rb_out.size == SSHD_SHELL_OUT_BUF);
    sh_end();
}

TEST(an_sftp_session_gets_none) {
    nmsgs = 0;
    channel_open(0);
    channel_request(0, true);
    sftp_init();
    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    ssh_session_t *ss = session0();
    CHECK(ss->sftp);
    CHECK(ss->rb_in.buf == NULL && ss->rb_in.size == 0);
    CHECK(ss->rb_out.buf == NULL && ss->rb_out.size == 0);
    CHECK_EQ(ssh_session_write(ss, "x", 1), -1);    // no shell output to queue
    sh_end();
}

// An SFTP session's traffic wakes the loop with its own class, which ends no batch step, and it
// never has input "waiting" for a shell (wake-on-event.md §3.5, decision 8).
TEST(an_sftp_sessions_traffic_isnt_typing) {
    nmsgs = 0;
    channel_open(0);
    channel_request(0, true);
    sftp_init();
    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    ssh_session_t *ss = session0();
    (void)loop_pass_begin();
    nmsgs = 0;
    sftp_init();                                    // more channel data from the client
    static uint8_t e[4 + sizeof(msgs)];
    e[0] = 0x10;
    e[1] = (uint8_t)(nmsgs >> 8);
    e[2] = (uint8_t)nmsgs;
    e[3] = 0;
    memcpy(e + 4, msgs, nmsgs);
    const uint8_t *d = e;
    size_t n = 4 + nmsgs;
    sh_event(&d, &n);
    fake_irq();                                     // the recv callback
    CHECK_EQ(loop_pass_begin(), WAKE_SSH_SFTP);
    CHECK(!ssh_session_input_waiting(ss, false));
    sh_end();
    (void)loop_pass_begin();
}

// A shell asked for on the SFTP channel after the subsystem: the session is still served as SFTP
// alone (logged in), without the shell's buffers.
TEST(an_sftp_session_asking_for_a_shell_stays_sftp) {
    nmsgs = 0;
    channel_open(0);
    channel_request(0, true);
    sftp_init();
    channel_request(0, false);
    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    ssh_session_t *ss = session0();
    CHECK_EQ((int)ss->cstate, (int)CS_CONNECT);
    CHECK(ss->sftp);
    CHECK(ss->rb_in.buf == NULL && ss->rb_out.buf == NULL);
    sh_end();
}

// A second channel with a shell on an SFTP connection: the connection is closed (the SFTP code
// serves the first channel only), so no shell ever runs on it.
TEST(a_second_channel_on_an_sftp_connection_ends_it) {
    nmsgs = 0;
    channel_open(0);
    channel_request(0, true);
    sftp_init();
    channel_open(1);
    channel_request(1, false);
    sh_begin(SH_LOGGED_IN);
    send_all();
    ssh_session_t *ss = session0();
    CHECK_EQ((int)ss->cstate, (int)CS_NONE);
    sh_end();
}

// --- the receive windows ---------------------------------------------------------------------

TEST(a_shell_keeps_the_initial_windows) {
    CHECK(PICO_SSHD_TCP_WND_INITIAL < PICO_SSHD_TCP_WND);   // the cases these tests are about
    CHECK(PICO_SSHD_SSH_WND_INITIAL < PICO_SSHD_SSH_WND);
    nmsgs = 0;
    channel_open(0);
    channel_request(0, false);
    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_LOGIN);
    ssh_session_t *ss = session0();
    CHECK_EQ(ss->tcp_wnd, (uint32_t)PICO_SSHD_TCP_WND_INITIAL);
    CHECK_EQ(ss->rb_tcp_in.size, (size_t)PICO_SSHD_TCP_WND_INITIAL);
    CHECK_EQ(fake_conn_window_max(sh_conn(0)), (size_t)PICO_SSHD_TCP_WND_INITIAL);
    CHECK_EQ(ss->ssh_wnd, (uint32_t)PICO_SSHD_SSH_WND_INITIAL);
    CHECK_EQ(channel_buffer(ss), (uint32_t)PICO_SSHD_SSH_WND_INITIAL);
    CHECK_EQ(window_adjusts(), 0u);
    CHECK(ss->rx_bytes > 0);
    CHECK_EQ(ss->rx_refused, 0u);
    sh_end();
}

TEST(an_sftp_session_grows_both_windows) {
    nmsgs = 0;
    channel_open(0);
    channel_request(0, true);
    sftp_init();
    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    ssh_session_t *ss = session0();
    CHECK_EQ(ss->tcp_wnd, (uint32_t)PICO_SSHD_TCP_WND);
    CHECK_EQ(ss->rb_tcp_in.size, (size_t)PICO_SSHD_TCP_WND);
    CHECK_EQ(fake_conn_window_max(sh_conn(0)), (size_t)PICO_SSHD_TCP_WND);
    CHECK_EQ(ss->ssh_wnd, (uint32_t)PICO_SSHD_SSH_WND);
    CHECK_EQ(channel_buffer(ss), (uint32_t)PICO_SSHD_SSH_WND);
    // The client was told: the difference, exactly (the INIT it sent, a few bytes, is too little
    // for an adjust of its own: wolfSSH gives credit back once half the buffer was used).
    CHECK_EQ(window_adjusts(), (uint32_t)(PICO_SSHD_SSH_WND - PICO_SSHD_SSH_WND_INITIAL));
    sh_end();
}

// The grown window is given back whole before tcp_close(): a client that hangs up after its
// transfer gets a FIN, not a reset (as a shell does, test_sshd_lifecycle.c).
TEST(an_sftp_session_closes_cleanly_after_growing) {
    nmsgs = 0;
    channel_open(0);
    channel_request(0, true);
    sftp_init();
    sh_begin(SH_LOGGED_IN);
    send_all();
    CHECK_EQ(sh_reached(), SH_SFTP);
    fake_conn_t *c = sh_conn(0);
    fake_fin(c);
    for (int p = 0; p < 6; p++) {
        fake_all_ack();
        sh_pass();
    }
    CHECK(!fake_conn_open(c));
    CHECK(!fake_conn_closed_with_rst(c));
    sh_end();
}

// --- a command: `ssh host <command>` ----------------------------------------------------------

static void exec_request(uint32_t ch, const void *cmd, size_t n) {
    uint8_t b[64], *p = b;
    *p++ = 98;
    p = put32(p, ch);
    p = putstr(p, "exec", 4);
    *p++ = 1;                                       // want reply
    p = putstr(p, cmd, n);
    msg(b, (size_t)(p - b));
}

// The client's end of its input, as `ssh -n` sends it at once.
static void channel_eof(uint32_t ch) {
    uint8_t b[8], *p = b;
    *p++ = 96;
    p = put32(p, ch);
    msg(b, (size_t)(p - b));
}

// Is this sequence of bytes among what the server sent?
static bool was_sent(const void *what, size_t n) {
    size_t len = 0;
    const uint8_t *out = fake_conn_output(sh_conn(0), &len);
    return out && memmem(out, len, what, n) != NULL;
}

// "exit-status", no reply wanted, then the status.
static bool status_sent(uint8_t status) {
    const uint8_t want[] = {'e', 'x', 'i', 't', '-', 's', 't', 'a', 't', 'u', 's', 0, 0, 0, 0, status};
    return was_sent(want, sizeof(want));
}

// The harness writes the command as its output and ends the session with status 7.
TEST(a_command_gets_its_output_and_status) {
    for (int eof = 0; eof < 2; eof++) {
        nmsgs = 0;
        sh_begin(SH_LOGGED_IN);
        channel_open(0);
        exec_request(0, "help me", 7);
        if (eof)                                    // doesn't end it before the command ran
            channel_eof(0);
        send_all();
        CHECK(was_sent("help me", 7));
        CHECK(status_sent(7));
        CHECK(!was_sent("onnected", 8));            // no greeting in the output
        sh_end();
    }
}

TEST(a_command_with_a_nul_in_it_is_none) {
    nmsgs = 0;
    sh_begin(SH_LOGGED_IN);
    channel_open(0);
    exec_request(0, "ls\0rm", 5);
    send_all();
    CHECK(was_sent("(none)", 6));
    sh_end();
}

TEST(an_sftp_session_cant_become_a_command) {
    nmsgs = 0;
    sh_begin(SH_LOGGED_IN);
    channel_open(0);
    channel_request(0, true);
    exec_request(0, "help me", 7);              // before the client's INIT: still logging in
    sftp_init();
    send_all();
    CHECK(session0()->sftp);
    CHECK(!session0()->exec);
    CHECK(!was_sent("help me", 7));
    sh_end();
}

// A shell that is logged in can't be turned into a command, on its channel or a second one.
TEST(a_shell_asking_for_a_command_stays_a_shell) {
    for (uint32_t ch = 0; ch < 2; ch++) {
        nmsgs = 0;
        sh_begin(SH_LOGGED_IN);
        channel_open(0);
        channel_request(0, false);
        if (ch)
            channel_open(1);
        exec_request(ch, "help me", 7);
        send_all();
        CHECK(!was_sent("help me", 7));
        CHECK(!session0()->exec);
        sh_end();
    }
}

TEST_MAIN(
    RUN(a_shell_keeps_the_initial_windows);
    RUN(an_sftp_session_grows_both_windows);
    RUN(an_sftp_session_closes_cleanly_after_growing);
    RUN(a_shell_login_gets_the_shell_buffers);
    RUN(an_sftp_session_gets_none);
    RUN(an_sftp_sessions_traffic_isnt_typing);
    RUN(an_sftp_session_asking_for_a_shell_stays_sftp);
    RUN(a_second_channel_on_an_sftp_connection_ends_it);
    RUN(a_command_gets_its_output_and_status);
    RUN(a_command_with_a_nul_in_it_is_none);
    RUN(an_sftp_session_cant_become_a_command);
    RUN(a_shell_asking_for_a_command_stays_a_shell);
)
