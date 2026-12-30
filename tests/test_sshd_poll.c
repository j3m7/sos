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
//
// And a session whose output TCP has no room for: the server takes no more input while over 8 KB
// is held (server.c's SSH_OUTPUT_HELD_MAX), a shell's and SFTP's alike. Held, it costs no work;
// the client's ACKs let it go on; the client's close, a disconnect and the server's end still end
// it. Less than that held (ordinary output) stops neither typing nor a new exchange of keys.
//
// And output the shell writes while a reply waits for room in TCP: it is kept and follows the reply.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/internal.h>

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
    CHECK_EQ(ssh_session_read_now(ss, buf, sizeof(buf)), 1);    // but for a shell that looks for a Ctrl-C
    CHECK_EQ(buf[0], 'x');
    end();
    (void)loop_pass_begin();
}

// A shell that has no room for what waits can have it dropped up to the last Ctrl-C.
TEST(input_is_dropped_up_to_the_last_ctrl_c) {
    ssh_session_t *ss = logged_in();
    char buf[64];
    while (ssh_session_read(ss, buf, sizeof(buf)) > 0)
        ;
    channel_data("ab\x03" "cd\x03" "ef");
    deliver();
    fake_irq();
    ssh_server_service(sh_server());
    CHECK(!ssh_session_drop_to(ss, 'z'));       // none: nothing goes
    CHECK(ssh_session_drop_to(ss, 0x03));
    CHECK_EQ(ssh_session_read(ss, buf, sizeof(buf)), 2);
    CHECK(!memcmp(buf, "ef", 2));
    CHECK(!ssh_session_drop_to(ss, 0x03));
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

// --- output held for want of room in TCP ----------------------------------------------------------

#define HELD_MAX (2u * DEFAULT_MAX_PACKET_SZ)       // server.c's SSH_OUTPUT_HELD_MAX
#define REPLY_MAX 64u                               // one of these replies, at most

static size_t held(const ssh_session_t *ss) {
    return ss->ssh->outputBuffer.length - ss->ssh->outputBuffer.idx;
}

static void ask_global(void) {                      // GLOBAL_REQUEST, answered with a failure
    uint8_t b[32], *p = b;
    *p++ = 80;
    p = putstr(p, "keepalive", 9);
    *p++ = 1;
    msg(b, (size_t)(p - b));
}

static void ask_channel(void) {                     // CHANNEL_OPEN of a kind the server refuses
    uint8_t b[64], *p = b;
    *p++ = 90;
    p = putstr(p, "direct-tcpip", 12);
    p = put32(p, 7);
    p = put32(p, 1000);
    p = put32(p, 1000);
    msg(b, (size_t)(p - b));
}

// `n` messages, `each` to a delivery, from a client that acknowledges nothing.
static void ask(void (*what)(void), int n, int each) {
    for (int i = 0; i < n; i += each) {
        for (int k = 0; k < each; k++)
            what();
        deliver();
        passes(4);
    }
}

// The server holds just over the limit, and the rest of the input waits in rb_tcp_in.
static void check_held(ssh_session_t *ss) {
    CHECK(held(ss) > HELD_MAX);
    CHECK(held(ss) <= HELD_MAX + REPLY_MAX);
    CHECK(ssh_ringbuffer_used(&ss->rb_tcp_in) > 0);
    CHECK(!ss->work_pending);
}

static ssh_session_t *held_shell(void) {
    ssh_session_t *ss = logged_in();
    ask(ask_global, 600, 10);
    check_held(ss);
    return ss;
}

// A logged-in SFTP session on connection 0, everything so far acknowledged.
static ssh_session_t *logged_in_sftp(void) {
    nmsgs = 0;
    uint8_t b[64], *p = b;
    *p++ = 90;                                      // CHANNEL_OPEN "session"
    p = putstr(p, "session", 7);
    p = put32(p, 0);
    p = put32(p, 0x200000);
    p = put32(p, 0x8000);
    msg(b, (size_t)(p - b));
    p = b;
    *p++ = 98;                                      // CHANNEL_REQUEST "subsystem" "sftp"
    p = put32(p, 0);
    p = putstr(p, "subsystem", 9);
    *p++ = 1;
    p = putstr(p, "sftp", 4);
    msg(b, (size_t)(p - b));
    static const uint8_t init[] = {0, 0, 0, 5, 1, 0, 0, 0, 3};
    p = b;
    *p++ = 94;                                      // CHANNEL_DATA: SFTP INIT, version 3
    p = put32(p, 0);
    p = putstr(p, init, sizeof(init));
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
    CHECK_EQ(sh_reached(), SH_SFTP);
    return ssh_server_session(sh_server(), 0);
}

// ACKs until nothing is held and no input waits.
static void drain(ssh_session_t *ss) {
    for (int i = 0; i < 2000 && ss->cstate == CS_CONNECT &&
                    (held(ss) || ssh_ringbuffer_used(&ss->rb_tcp_in)); i++) {
        fake_all_ack();
        passes(1);
    }
    CHECK(ss->cstate == CS_CONNECT);
    CHECK_EQ(held(ss), 0u);
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_tcp_in), 0u);
}

TEST(a_shell_takes_no_more_input_while_much_output_is_held) {
    ssh_session_t *ss = held_shell();
    drain(ss);
    end();
    ss = logged_in();
    ask(ask_channel, 200, 10);
    check_held(ss);
    drain(ss);
    end();
}

TEST(sftp_takes_no_more_input_while_much_output_is_held) {
    ssh_session_t *ss = logged_in_sftp();
    ask(ask_global, 600, 1);                        // one packet a delivery while it is stuck
    check_held(ss);
    drain(ss);
    end();
}

TEST(a_held_session_costs_no_work) {
    ssh_session_t *ss = held_shell();
    CHECK(!ssh_session_input_ready(ss));            // nothing the shell's reading would free
    CHECK(!ssh_session_input_waiting(ss, false));
    uint32_t calls = sh_server()->work_calls;
    for (int i = 0; i < 20; i++) {
        fake_time(500 * 1000);                      // the poll too
        passes(5);
    }
    CHECK_EQ(sh_server()->work_calls, calls);
    CHECK(ss->cstate == CS_CONNECT);
    drain(ss);
    end();
}

// What arrives during the hold, a window adjust and a key typed, gets through once the client
// ACKs, with nothing more sent by it.
TEST(held_input_goes_on_with_the_acks) {
    ssh_session_t *ss = held_shell();
    WOLFSSH_CHANNEL *ch = wolfSSH_ChannelFind(ss->ssh, 0, WS_CHANNEL_ID_SELF);
    CHECK(ch != NULL);
    word32 window = ch ? ch->peerWindowSz : 0;
    uint8_t b[16], *p = b;
    *p++ = 93;                                      // CHANNEL_WINDOW_ADJUST
    p = put32(p, 0);
    p = put32(p, 1000);
    msg(b, (size_t)(p - b));
    channel_data("z");
    deliver();
    char buf[8];
    int got = 0;
    for (int i = 0; i < 20; i++) {                  // no ACK: neither is taken
        fake_irq();
        ssh_server_service(sh_server());
        CHECK_EQ(ssh_session_read(ss, buf, sizeof(buf)), 0);
    }
    CHECK(ch && ch->peerWindowSz == window);
    for (int i = 0; i < 2000 && got <= 0; i++) {
        fake_all_ack();
        fake_irq();
        ssh_server_service(sh_server());
        got = ssh_session_read(ss, buf, sizeof(buf));
    }
    CHECK_EQ(got, 1);
    CHECK(buf[0] == 'z');
    CHECK(ch && ch->peerWindowSz == window + 1000);
    drain(ss);
    end();
}

// Ordinary output stuck behind a full TCP buffer: less than the limit is held.
static ssh_session_t *output_stuck(void) {
    ssh_session_t *ss = logged_in();
    char buf[64];
    while (ssh_session_read(ss, buf, sizeof(buf)) > 0)
        ;
    for (int i = 0; i < 16 && !wolfSSH_OutputPending(ss->ssh); i++) {
        app_writes(ss, 2048);
        passes(1);
    }
    CHECK(held(ss) > 0 && held(ss) < HELD_MAX);
    return ss;
}

TEST(typing_gets_through_behind_ordinary_output) {
    ssh_session_t *ss = output_stuck();
    channel_data("\x03");                           // Ctrl-C
    deliver();
    fake_irq();
    ssh_server_service(sh_server());
    char buf[8];
    CHECK_EQ(ssh_session_read(ss, buf, sizeof(buf)), 1);
    CHECK(buf[0] == 3);
    drain(ss);
    end();
}

// The client's side of an exchange of keys (mlkem768x25519, whose reply is the largest), as far
// as the server's answer: KEXINIT and KEXDH_INIT. The all-zero ML-KEM key is a valid one.
static void exchange_keys(void) {
    static const char *const lists[] = {
        "mlkem768x25519-sha256", "ssh-ed25519", "aes256-gcm@openssh.com", "aes256-gcm@openssh.com",
        "hmac-sha2-256", "hmac-sha2-256", "none", "none", "", ""};
    static uint8_t b[1300];
    uint8_t *p = b;
    memset(b, 0, sizeof(b));
    *p++ = 20;                                      // KEXINIT, the cookie zero
    p += 16;
    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++)
        p = putstr(p, lists[i], strlen(lists[i]));
    *p++ = 0;                                       // no guess follows
    p = put32(p, 0);
    msg(b, (size_t)(p - b));
    static uint8_t pub[1184 + 32];
    pub[1184] = 9;                                  // X25519's base point
    p = b;
    *p++ = 30;                                      // KEXDH_INIT
    p = putstr(p, pub, sizeof(pub));
    msg(b, (size_t)(p - b));
}

// Whether the server's KEXINIT, KEXDH_REPLY and NEWKEYS are, in that order, in what it has sent.
static bool keys_answered(void) {
    static const uint8_t want[] = {20, 31, 21};
    size_t len, off = 0, seen = 0;
    const uint8_t *out = fake_conn_output(sh_conn(0), &len);
    const uint8_t *nl = out ? memchr(out, '\n', len) : NULL;
    if (nl && !memcmp(out, "SSH-", 4))              // the version line, if it was sent
        off = (size_t)(nl - out) + 1;
    while (out && off + 6 <= len && seen < sizeof(want)) {
        size_t n = (size_t)out[off] << 24 | (size_t)out[off + 1] << 16 |
                   (size_t)out[off + 2] << 8 | out[off + 3];
        if (n < 2 || n > len - off - 4)
            break;
        if (out[off + 5] == want[seen])
            seen++;
        off += 4 + n;
    }
    return seen == sizeof(want);
}

TEST(an_exchange_of_keys_isnt_held_up) {
    // Behind ordinary output, no ACK yet: the server takes both messages and has its answer
    // ready, all within the limit.
    ssh_session_t *ss = output_stuck();
    size_t before = held(ss);
    exchange_keys();
    deliver();
    passes(6);
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_tcp_in), 0u);
    CHECK(held(ss) > before + 1184);                // KEXDH_REPLY and what goes with it
    CHECK(held(ss) + DEFAULT_MAX_PACKET_SZ - before <= HELD_MAX);   // a whole packet before it
    CHECK(!keys_answered());
    for (int i = 0; i < 50; i++) {
        fake_all_ack();
        passes(1);
    }
    CHECK(keys_answered());
    CHECK(ss->cstate == CS_CONNECT);
    end();
    // While held: it goes on with the ACKs, as other input does.
    ss = held_shell();
    exchange_keys();
    deliver();
    passes(6);
    CHECK(held(ss) <= HELD_MAX + REPLY_MAX);
    for (int i = 0; i < 2000 && !keys_answered(); i++) {
        fake_all_ack();
        passes(1);
    }
    CHECK(keys_answered());
    CHECK(ss->cstate == CS_CONNECT);
    end();
}

TEST(a_held_session_ends_when_the_client_closes) {
    ssh_session_t *ss = held_shell();
    fake_fin(sh_conn(0));
    passes(3);
    CHECK(ss->cstate == CS_NONE);
    end();
    ss = held_shell();
    fake_reset(sh_conn(0));
    passes(3);
    CHECK(ss->cstate == CS_NONE);
    end();
}

TEST(a_held_session_ends_when_disconnected) {
    // `ssh kick`, a user deleted: the client that takes nothing is dropped 10 s later.
    ssh_session_t *ss = held_shell();
    ssh_session_disconnect(ss);
    passes(5);
    CHECK(ss->cstate == CS_CLOSING);
    fake_time(11 * 1000 * 1000);
    passes(3);
    CHECK(ss->cstate == CS_NONE);
    end();
    // One that reads again gets what was held, then the channel's close.
    ss = held_shell();
    size_t out = sent();
    ssh_session_disconnect(ss);
    for (int i = 0; i < 2000 && !ss->exit_sent; i++) {
        fake_all_ack();
        passes(1);
    }
    CHECK(ss->exit_sent);
    CHECK(sent() > out + HELD_MAX);
    end();
}

TEST(the_server_stops_with_a_session_held) {
    held_shell();
    sh_destroy();                                   // as sshd_stop()
    fake_lwip_reset(false);                         // aborts if a pcb or pbuf is left
}

// --- output written while a reply waits for room in TCP ---------------------------------------------

// The CHANNEL_DATA the server has sent since `from`, the start of a packet, in `out`: its length.
static size_t shell_output(size_t from, uint8_t *out, size_t cap) {
    size_t len, n = 0;
    const uint8_t *o = fake_conn_output(sh_conn(0), &len);
    CHECK(len < FAKE_OUT_MAX);
    while (from + 5 <= len) {
        const uint8_t *q = o + from;
        size_t packet = (size_t)q[0] << 24 | (size_t)q[1] << 16 | (size_t)q[2] << 8 | q[3];
        if (from + 4 + packet > len)
            break;
        if (q[5] == 94) {
            size_t data = (size_t)q[10] << 24 | (size_t)q[11] << 16 | (size_t)q[12] << 8 | q[13];
            CHECK(data <= packet && n + data <= cap);
            if (data > packet || n + data > cap)
                return 0;
            memcpy(out + n, q + 14, data);
            n += data;
        }
        from += 4 + packet;
    }
    return n;
}

// A shell whose TCP connection is full, with replies waiting behind it and no output; `*from` is
// where what it sends from here on starts.
static ssh_session_t *reply_stuck(void (*what)(void), size_t *from) {
    ssh_session_t *ss = logged_in();
    char buf[64];
    while (ssh_session_read(ss, buf, sizeof(buf)) > 0)
        ;
    *from = sent();
    for (int i = 0; i < 200 && !held(ss); i++)
        ask(what, 1, 1);
    CHECK(held(ss) > 0 && held(ss) <= REPLY_MAX);
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_out), 0u);
    return ss;
}

static void app_says(ssh_session_t *ss, const char *text) {
    CHECK_EQ(ssh_session_write(ss, text, (int)strlen(text)), (int)strlen(text));
    ssh_session_send_output(ss);
}

static void check_output(size_t from, const char *want) {
    uint8_t got[256];
    size_t n = shell_output(from, got, sizeof(got));
    CHECK_EQ(n, strlen(want));
    CHECK(n == strlen(want) && !memcmp(got, want, n));
}

TEST(output_behind_a_reply_is_kept) {
    void (*const whats[])(void) = {ask_global, ask_channel};
    for (int k = 0; k < 2; k++) {
        size_t from;
        ssh_session_t *ss = reply_stuck(whats[k], &from);
        app_says(ss, "one\r\n");
        app_says(ss, "two\r\n");
        CHECK_EQ(ssh_ringbuffer_used(&ss->rb_out), 10u);
        uint32_t calls = sh_server()->work_calls;
        for (int i = 0; i < 20; i++) {              // waiting costs no work, the poll's included
            fake_time(500 * 1000);
            passes(5);
        }
        CHECK_EQ(sh_server()->work_calls, calls);
        fake_all_ack();                             // the ACK alone sets it going
        passes(2);
        CHECK_EQ(ssh_ringbuffer_used(&ss->rb_out), 0u);
        check_output(from, "one\r\ntwo\r\n");
        drain(ss);
        end();
    }
}

// Nothing in flight, so no ACK to come: the poll sets it going.
TEST(output_behind_a_reply_short_of_heap_is_kept) {
    ssh_session_t *ss = logged_in();
    size_t from = sent();
    fake_fail(sh_conn(0), FAKE_FAIL_WRITE, 1000);
    ask(ask_global, 1, 1);
    CHECK(held(ss) > 0 && ss->send_blocked);
    app_says(ss, "one\r\n");
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_out), 5u);
    passes(5);
    CHECK_EQ(sent(), from);
    CHECK_EQ(ssh_ringbuffer_used(&ss->rb_out), 5u);
    fake_fail(sh_conn(0), FAKE_FAIL_WRITE, 0);
    ssh_server_service(sh_server());
    CHECK_EQ(sent(), from);                         // no event, no work
    fake_time(500 * 1000);
    fake_irq();
    ssh_server_service(sh_server());
    check_output(from, "one\r\n");
    drain(ss);
    end();
}

// What ssh_session_write() says it took arrives, and what it had no room for isn't said to be.
TEST(a_long_output_behind_a_reply_is_kept_or_refused) {
    static uint8_t text[20000], got[sizeof(text)];
    for (size_t i = 0; i < sizeof(text); i++)
        text[i] = (uint8_t)(i % 251);
    size_t from;
    ssh_session_t *ss = reply_stuck(ask_global, &from);
    int took = ssh_session_write(ss, (const char *)text, (int)sizeof(text));
    CHECK(took > 0 && took < (int)sizeof(text));    // no ACK came while it waited
    CHECK(ss->output_stalled);
    for (int i = 0; i < 50; i++) {
        fake_all_ack();
        passes(1);
    }
    CHECK(!ss->output_stalled);                     // the client reads after all
    size_t n = shell_output(from, got, sizeof(got));
    CHECK_EQ(n, (size_t)took);
    CHECK(!memcmp(got, text, n));
    drain(ss);
    end();
}

// The last words of a session, behind a reply: they go out before its end.
TEST(output_behind_a_reply_goes_out_before_the_end) {
    size_t from;
    ssh_session_t *ss = reply_stuck(ask_global, &from);
    app_says(ss, "bye\r\n");
    ssh_session_disconnect(ss);
    passes(5);
    CHECK(!ss->exit_sent);
    for (int i = 0; i < 20 && !ss->exit_sent; i++) {
        fake_all_ack();
        passes(1);
    }
    CHECK(ss->exit_sent);
    check_output(from, "bye\r\n");
    end();
}

TEST_MAIN(
    RUN(an_idle_session_gets_no_work_from_the_poll);
    RUN(a_send_short_of_heap_with_nothing_in_flight_is_retried_by_the_poll);
    RUN(a_send_stalled_on_a_full_buffer_is_restarted_by_the_ack);
    RUN(a_connection_wakes_the_loop_by_its_login_state);
    RUN(a_peer_not_logged_in_wakes_with_the_gapped_class);
    RUN(queued_packets_all_reach_the_shell_in_one_pass);
    RUN(input_held_back_for_output_isnt_waiting);
    RUN(input_is_dropped_up_to_the_last_ctrl_c);
    RUN(input_ends_once_the_shell_has_read_it_all);
    RUN(a_shell_takes_no_more_input_while_much_output_is_held);
    RUN(sftp_takes_no_more_input_while_much_output_is_held);
    RUN(a_held_session_costs_no_work);
    RUN(held_input_goes_on_with_the_acks);
    RUN(typing_gets_through_behind_ordinary_output);
    RUN(an_exchange_of_keys_isnt_held_up);
    RUN(a_held_session_ends_when_the_client_closes);
    RUN(a_held_session_ends_when_disconnected);
    RUN(the_server_stops_with_a_session_held);
    RUN(output_behind_a_reply_is_kept);
    RUN(output_behind_a_reply_short_of_heap_is_kept);
    RUN(a_long_output_behind_a_reply_is_kept_or_refused);
    RUN(output_behind_a_reply_goes_out_before_the_end);
)
