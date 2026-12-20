// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's server taken down while a refused ("server busy") connection is still delivering
// its message, as sshd_stop() does on `config reset` (#485, audit F094/F111): the real server.c
// over the fake lwIP (tests/fuzz/sshd_harness.c). Before the fix the refused pcb kept the freed
// server as its callbacks' arg, and the client's FIN, a reset or the 2 s poll then read and
// decremented freed heap (ASan: heap-use-after-free in busy_release / busy_err).

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fuzz/fake_lwip.h"
#include "fuzz/sshd_harness.h"
#include "test.h"

#define IP4(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)

enum { BY_FIN, BY_RST, BY_POLL };

// Three clients take the three slots, a fourth is refused and kept open for its message; then
// the server goes, then the refused client does `how`.
static void stop_with_refused_pending(int how) {
    sh_begin(SH_FRESH);
    fake_conn_t *c[4];
    for (unsigned i = 0; i < 4; i++) {
        c[i] = fake_connect(IP4(10, 0, 0, 1 + i), (uint16_t)(40000 + i));
        CHECK(c[i] != NULL);
        sh_pass();
    }
    // The refused one got its reply and is waiting for the client to hang up.
    size_t len = 0;
    const uint8_t *out = fake_conn_output(c[3], &len);
    CHECK(fake_conn_open(c[3]));
    CHECK(len > 0 && out && !memcmp(out, "SSH-2.0-", 8));

    sh_destroy();
    CHECK(!fake_conn_open(c[3]));               // aborted with the server, not left behind

    if (how == BY_FIN)
        fake_fin(c[3]);
    else if (how == BY_RST)
        fake_reset(c[3]);
    else {
        fake_poll_now(c[3]);
        fake_time(3 * 1000 * 1000);
    }
    fake_irq();                                 // where the callbacks ran on freed memory
    fake_all_hang_up();
    fake_irq();
    fake_lwip_reset(true);
}

TEST(stop_then_fin) {
    stop_with_refused_pending(BY_FIN);
}

TEST(stop_then_reset) {
    stop_with_refused_pending(BY_RST);
}

TEST(stop_then_poll) {
    stop_with_refused_pending(BY_POLL);
}

// --- #523: login grace and penalties -------------------------------------------------------

#include "pico-sshd.h"

static int cstate(unsigned i) {
    return ssh_server_session(sh_server(), i)->cstate;
}

// Seconds of service passes, a pass per 250 ms.
static void run_for(unsigned seconds) {
    for (unsigned k = 0; k < seconds * 4; k++) {
        fake_time(250 * 1000);
        fake_all_ack();
        sh_pass();
    }
}

// F096: three clients take the three slots and say nothing. With nobody refused, the last one
// keeps the 30 s login grace; once a fourth is refused, they have 5 s.
TEST(grace_short_only_when_someone_waits) {
    sh_begin(SH_FRESH);
    for (unsigned i = 0; i < 3; i++) {
        CHECK(fake_connect(IP4(10, 0, 1, 1 + i), (uint16_t)(41000 + i)) != NULL);
        sh_pass();
    }
    run_for(10);
    for (unsigned i = 0; i < 3; i++)
        CHECK_EQ(cstate(i), CS_ACCEPT);             // 10 s in: still waiting to log in
    fake_conn_t *late = fake_connect(IP4(10, 0, 1, 9), 41009);
    sh_pass();
    CHECK(late != NULL && fake_conn_open(late));    // refused with the busy message
    run_for(1);
    for (unsigned i = 0; i < 3; i++)
        CHECK(cstate(i) != CS_ACCEPT);              // past 5 s with someone waiting: dropped
    sh_destroy();
    fake_lwip_reset(true);
}

TEST(grace_long_lets_a_slow_login_finish) {
    sh_begin(SH_FRESH);
    for (unsigned i = 0; i < 3; i++) {
        fake_connect(IP4(10, 0, 2, 1 + i), (uint16_t)(42000 + i));
        sh_pass();
    }
    run_for(25);
    CHECK_EQ(cstate(2), CS_ACCEPT);                 // the last slot, 25 s in
    run_for(6);
    CHECK(cstate(2) != CS_ACCEPT);                  // the 30 s grace still ends it
    sh_destroy();
    fake_lwip_reset(true);
}

// F097: five addresses each end 30 connections without a login, one after the other: all five
// are refused afterwards (with 4 entries the fifth evicted the first, which got in again).
TEST(penalties_survive_rotation) {
    sh_begin(SH_FRESH);
    for (unsigned a = 0; a < 5; a++) {
        for (unsigned k = 0; k < 30; k++) {
            fake_conn_t *c = fake_connect(IP4(10, 0, 3, 1 + a), (uint16_t)(43000 + k));
            sh_pass();
            fake_fin(c);
            for (int p = 0; p < 4; p++) {
                fake_all_ack();
                sh_pass();
            }
            CHECK(!fake_conn_open(c));              // ended, without a login
        }
        fake_forget_closed();
    }
    for (unsigned a = 0; a < 5; a++) {
        fake_conn_t *c = fake_connect(IP4(10, 0, 3, 1 + a), 43999);
        sh_pass();
        CHECK(c != NULL && !fake_conn_open(c));     // reset at once: penalized
    }
    fake_conn_t *ok = fake_connect(IP4(10, 0, 3, 77), 43998);
    sh_pass();
    CHECK(ok != NULL && fake_conn_open(ok));        // another address still gets in
    sh_destroy();
    fake_lwip_reset(true);
}

// --- #678: a session's receive window ------------------------------------------------------

// TCP_WND is fetch's window; a session is held to PICO_SSHD_TCP_WND_INITIAL at accept, the size
// of its TCP input buffer (an SFTP session grows it later, test_sshd_rings.c), and gives the
// rest back before tcp_close(), so a client that hangs up after
// everything was read gets a FIN, not a reset. A refused connection never reads: TCP_WND.
TEST(session_window_held_and_given_back) {
    CHECK(PICO_SSHD_TCP_WND_INITIAL < TCP_WND);     // the case this test is about
    sh_begin(SH_FRESH);
    fake_conn_t *c = fake_connect(IP4(10, 0, 4, 1), 44000);
    sh_pass();
    CHECK(c != NULL && fake_conn_open(c));
    CHECK_EQ(fake_conn_window_max(c), (size_t)PICO_SSHD_TCP_WND_INITIAL);
    static const uint8_t hello[] = "SSH-2.0-OpenSSH_9.9\r\n";
    fake_data(c, hello, sizeof(hello) - 1, 1);
    for (int p = 0; p < 4; p++) {
        fake_all_ack();
        sh_pass();
    }
    fake_fin(c);
    for (int p = 0; p < 4; p++) {
        fake_all_ack();
        sh_pass();
    }
    CHECK(!fake_conn_open(c));
    CHECK(!fake_conn_closed_with_rst(c));
    sh_destroy();
    fake_lwip_reset(true);
}

// Before the user is authenticated a packet may be at most WOLFSSH_PREAUTH_MAX_PACKET_SZ
// (src/ssh/patches/wolfssh-preauth-packet.patch). Here the first packet after the version line,
// still unencrypted, gives only its first block: one under the limit is waited for, one over it
// ends the connection.
static bool open_after_announcing(uint32_t len, uint8_t net) {
    sh_begin(SH_FRESH);
    fake_conn_t *c = fake_connect(IP4(10, 0, net, 1), 46000);
    sh_pass();
    CHECK(c != NULL && fake_conn_open(c));
    static const uint8_t hello[] = "SSH-2.0-OpenSSH_9.9\r\n";
    fake_data(c, hello, sizeof(hello) - 1, 1);
    const uint8_t block[8] = {(uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8),
                              (uint8_t)len, 4, 20, 0, 0};   // padding length, SSH_MSG_KEXINIT
    fake_data(c, block, sizeof block, 1);
    for (int p = 0; p < 4; p++) {
        fake_all_ack();
        sh_pass();
    }
    bool open = fake_conn_open(c);
    sh_destroy();
    fake_all_hang_up();
    fake_irq();
    fake_lwip_reset(true);
    return open;
}

TEST(packet_before_login_is_held_to_the_limit) {
    CHECK(WOLFSSH_PREAUTH_MAX_PACKET_SZ < 35000);
    CHECK(open_after_announcing(4092, 6));          // 4 + 4092: a multiple of the 8-byte block
    CHECK(open_after_announcing(WOLFSSH_PREAUTH_MAX_PACKET_SZ - 4 - 8, 7));
    CHECK(open_after_announcing(WOLFSSH_PREAUTH_MAX_PACKET_SZ - 4, 10));   // the largest
    CHECK(!open_after_announcing(WOLFSSH_PREAUTH_MAX_PACKET_SZ + 4, 8));
    CHECK(!open_after_announcing(30004, 9));        // under the 35,000 bytes allowed after login
}

// --- #1123: a refused client that doesn't hang up -----------------------------------------

// Three clients hold the three slots; one more is refused and gets the busy message.
static fake_conn_t *refused_one(uint8_t net, uint16_t port0) {
    for (unsigned i = 0; i < 3; i++) {
        CHECK(fake_connect(IP4(10, 0, net, 1 + i), (uint16_t)(port0 + i)) != NULL);
        sh_pass();
    }
    fake_conn_t *r = fake_connect(IP4(10, 0, net, 9), (uint16_t)(port0 + 9));
    sh_pass();
    size_t len = 0;
    const uint8_t *out = fake_conn_output(r, &len);
    CHECK(r != NULL && fake_conn_open(r));
    CHECK(len > 0 && out && !memcmp(out, "SSH-2.0-", 8));
    return r;
}

// It is reset when the poll times it out: a tcp_close() would leave lwIP's pcb in FIN_WAIT,
// uncounted, and enough of those fill the pcb table. Its slot is free again for the next one.
TEST(refused_client_that_stays_is_reset) {
    sh_begin(SH_FRESH);
    fake_conn_t *r = refused_one(5, 45000);
    fake_all_ack();
    fake_poll_now(r);
    fake_irq();
    CHECK(!fake_conn_open(r));
    CHECK(fake_conn_aborted(r));
    CHECK(sh_server()->busy_pending == 0);
    for (unsigned k = 0; k < SSH_BUSY_MAX_PENDING; k++) {   // every refusal slot free again
        fake_conn_t *n = fake_connect(IP4(10, 0, 5, 20 + k), (uint16_t)(45020 + k));
        sh_pass();
        CHECK(n != NULL && fake_conn_open(n));              // told, not reset at once
    }
    sh_destroy();
    fake_all_hang_up();
    fake_irq();
    fake_lwip_reset(true);
}

// One that hangs up after the message still gets a graceful close.
TEST(refused_client_that_hangs_up_is_closed) {
    sh_begin(SH_FRESH);
    fake_conn_t *r = refused_one(6, 46000);
    fake_all_ack();
    fake_fin(r);
    fake_irq();
    CHECK(!fake_conn_open(r));
    CHECK(!fake_conn_aborted(r));
    CHECK(!fake_conn_closed_with_rst(r));
    CHECK(sh_server()->busy_pending == 0);
    sh_destroy();
    fake_all_hang_up();
    fake_irq();
    fake_lwip_reset(true);
}

// #1148: the refusal is our version line, then an SSH_MSG_DISCONNECT (1) in the clear with
// reason SSH_DISCONNECT_TOO_MANY_CONNECTIONS, which RFC 4253 section 11.1 numbers 12 (4 is
// reserved), and the description.
TEST(refusal_carries_reason_12) {
    sh_begin(SH_FRESH);
    fake_conn_t *r = refused_one(7, 47000);
    size_t len = 0;
    const uint8_t *out = fake_conn_output(r, &len);
    const uint8_t *nl = out ? memchr(out, '\n', len) : NULL;
    CHECK(nl != NULL);
    if (nl) {
        const uint8_t *pkt = nl + 1;
        size_t left = len - (size_t)(pkt - out);
        CHECK(left >= 4 + 1 + 1 + 4 + 4);
        if (left >= 4 + 1 + 1 + 4 + 4) {
            uint32_t plen = (uint32_t)pkt[0] << 24 | (uint32_t)pkt[1] << 16 |
                            (uint32_t)pkt[2] << 8 | pkt[3];
            CHECK_EQ(plen + 4, left);                       // one packet, all of it sent
            CHECK_EQ(pkt[5], 1);                            // SSH_MSG_DISCONNECT
            uint32_t reason = (uint32_t)pkt[6] << 24 | (uint32_t)pkt[7] << 16 |
                              (uint32_t)pkt[8] << 8 | pkt[9];
            CHECK_EQ(reason, 12u);
            CHECK_EQ(reason, (uint32_t)WOLFSSH_DISCONNECT_TOO_MANY_CONNECTIONS);
        }
    }
    sh_destroy();
    fake_all_hang_up();
    fake_irq();
    fake_lwip_reset(true);
}

int main(void) {
    RUN(stop_then_fin);
    RUN(stop_then_reset);
    RUN(stop_then_poll);
    RUN(grace_short_only_when_someone_waits);
    RUN(grace_long_lets_a_slow_login_finish);
    RUN(penalties_survive_rotation);
    RUN(session_window_held_and_given_back);
    RUN(packet_before_login_is_held_to_the_limit);
    RUN(refused_client_that_stays_is_reset);
    RUN(refused_client_that_hangs_up_is_closed);
    RUN(refusal_carries_reason_12);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
