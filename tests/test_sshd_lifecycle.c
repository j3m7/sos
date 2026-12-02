// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// pico-sshd's server taken down while a refused ("server busy") connection is still delivering
// its message, as sshd_stop() does on `config reset` (#485, audit F094/F111): the real server.c
// over the fake lwIP (tests/fuzz/sshd_harness.c). Before the fix the refused pcb kept the freed
// server as its callbacks' arg, and the client's FIN, a reset or the 2 s poll then read and
// decremented freed heap (ASan: heap-use-after-free in busy_release / busy_err).

#include <stdio.h>
#include <stdlib.h>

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

// TCP_WND is fetch's window; a session is held to PICO_SSHD_TCP_WND at accept, the size of its
// TCP input buffer, and gives the rest back before tcp_close(), so a client that hangs up after
// everything was read gets a FIN, not a reset. A refused connection never reads: TCP_WND.
TEST(session_window_held_and_given_back) {
    CHECK(PICO_SSHD_TCP_WND < TCP_WND);             // the case this test is about
    sh_begin(SH_FRESH);
    fake_conn_t *c = fake_connect(IP4(10, 0, 4, 1), 44000);
    sh_pass();
    CHECK(c != NULL && fake_conn_open(c));
    CHECK_EQ(fake_conn_window_max(c), (size_t)PICO_SSHD_TCP_WND);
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

int main(void) {
    RUN(stop_then_fin);
    RUN(stop_then_reset);
    RUN(stop_then_poll);
    RUN(grace_short_only_when_someone_waits);
    RUN(grace_long_lets_a_slow_login_finish);
    RUN(penalties_survive_rotation);
    RUN(session_window_held_and_given_back);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
