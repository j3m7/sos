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

// A pass with nobody connected takes no lock (#1261); a connection is still picked up by the
// next one.
TEST(empty_slots_cost_no_lock) {
    sh_begin(SH_FRESH);
    sh_pass();
    unsigned before = fake_lwip_lock_takes();
    for (unsigned i = 0; i < 10; i++)
        ssh_server_service(sh_server());
    CHECK_EQ(fake_lwip_lock_takes() - before, 0u);
    fake_conn_t *c = fake_connect(IP4(10, 0, 9, 1), 49001);
    CHECK(c != NULL);
    sh_pass();
    CHECK_EQ(cstate(0), CS_ACCEPT);
    CHECK(fake_lwip_lock_takes() - before > 0);
    size_t len = 0;
    const uint8_t *out = fake_conn_output(c, &len);
    CHECK(len > 8 && out && !memcmp(out, "SSH-2.0-", 8));       // its handshake has begun
    sh_destroy();
    fake_lwip_reset(true);
}

// F096: three clients take the three slots and say nothing. With nobody refused, the last one
// keeps the 30 s login grace; once a fourth is refused (they are too new for it to take the place
// of one, #1448), they have 5 s.
TEST(grace_short_only_when_someone_waits) {
    sh_begin(SH_FRESH);
    for (unsigned i = 0; i < 3; i++) {
        CHECK(fake_connect(IP4(10, 0, 1, 1 + i), (uint16_t)(41000 + i)) != NULL);
        sh_pass();
    }
    run_for(1);
    for (unsigned i = 0; i < 3; i++)
        CHECK_EQ(cstate(i), CS_ACCEPT);
    fake_conn_t *late = fake_connect(IP4(10, 0, 1, 9), 41009);
    sh_pass();
    CHECK(late != NULL && fake_conn_open(late));    // refused with the busy message
    CHECK_EQ(sh_server()->rejected_busy, 1u);
    run_for(3);
    for (unsigned i = 0; i < 3; i++)
        CHECK_EQ(cstate(i), CS_ACCEPT);             // 4 s in: still waiting to log in
    run_for(2);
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

// --- #1448: a new connection takes the slot of one that doesn't log in ----------------------

static ssh_session_t *slot(unsigned i) {
    return ssh_server_session(sh_server(), i);
}

// Three clients that say nothing in the three slots, a quarter of a second apart.
static void fill_slots(uint8_t net, uint16_t port0, fake_conn_t *c[3]) {
    sh_begin(SH_FRESH);
    for (unsigned i = 0; i < 3; i++) {
        c[i] = fake_connect(IP4(10, 0, net, 1 + i), (uint16_t)(port0 + i));
        CHECK(c[i] != NULL);
        sh_pass();
        fake_time(250 * 1000);
    }
}

static size_t sent_to(const fake_conn_t *c) {
    size_t len = 0;
    fake_conn_output(c, &len);
    return len;
}

static void take_down(void) {
    sh_destroy();
    fake_all_hang_up();
    fake_irq();
    fake_lwip_reset(true);
}

static bool told_busy(fake_conn_t *c) {
    size_t len = 0;
    const uint8_t *out = fake_conn_output(c, &len);
    const uint8_t *nl = out ? memchr(out, '\n', len) : NULL;
    return nl && len > (size_t)(nl + 1 - out) + 5 && nl[1 + 5] == 1;    // SSH_MSG_DISCONNECT
}

// The oldest goes (reset, not left half closed), the new one has its slot; the others stay.
TEST(new_connection_takes_the_oldest_slot) {
    fake_conn_t *c[3];
    fill_slots(20, 50000, c);
    run_for(3);
    fake_conn_t *n = fake_connect(IP4(10, 0, 20, 9), 50009);
    sh_pass();
    CHECK(!fake_conn_open(c[0]) && fake_conn_aborted(c[0]));
    CHECK(fake_conn_open(c[1]) && fake_conn_open(c[2]));
    CHECK(fake_conn_open(n) && !told_busy(n));
    CHECK_EQ(cstate(0), CS_ACCEPT);
    CHECK_EQ(slot(0)->remote_ip.addr, IP4(10, 0, 20, 9));
    CHECK_EQ(sh_server()->rejected_busy, 0u);
    CHECK_EQ(sh_server()->dropped_stale, 1u);
    CHECK(sh_server()->waiting == NULL);
    // Two more take the other two; then all three are too new, and the next is refused.
    for (unsigned k = 0; k < 2; k++) {
        fake_connect(IP4(10, 0, 20, 10 + k), (uint16_t)(50010 + k));
        sh_pass();
    }
    CHECK(!fake_conn_open(c[1]) && !fake_conn_open(c[2]));
    fake_conn_t *r = fake_connect(IP4(10, 0, 20, 19), 50019);
    sh_pass();
    CHECK(fake_conn_open(r) && told_busy(r));
    CHECK(fake_conn_open(n));
    CHECK_EQ(sh_server()->rejected_busy, 1u);
    CHECK_EQ(sh_server()->dropped_stale, 3u);
    take_down();
}

// Nothing is given up while a slot is free.
TEST(free_slot_ends_no_one) {
    sh_begin(SH_FRESH);
    fake_conn_t *a = fake_connect(IP4(10, 0, 21, 1), 51001);
    sh_pass();
    run_for(20);
    fake_conn_t *b = fake_connect(IP4(10, 0, 21, 2), 51002);
    sh_pass();
    CHECK(fake_conn_open(a) && fake_conn_open(b));
    CHECK_EQ(sh_server()->dropped_stale, 0u);
    take_down();
}

// One that offered a listed key has 5 s, and goes after one that didn't; one whose login is
// verified isn't given up at all.
TEST(offered_and_verified_keys_are_kept) {
    fake_conn_t *c[3];
    fill_slots(22, 52000, c);
    slot(0)->key_offered = true;
    slot(1)->key_offered = true;
    slot(2)->auth_key_len = 51;
    run_for(3);
    fake_conn_t *r = fake_connect(IP4(10, 0, 22, 9), 52009);
    sh_pass();
    CHECK(told_busy(r));                                // under 5 s, and a login
    for (unsigned i = 0; i < 3; i++)
        CHECK(fake_conn_open(c[i]));
    take_down();

    fill_slots(22, 52100, c);
    slot(0)->key_offered = true;
    slot(2)->auth_key_len = 51;
    run_for(7);
    fake_conn_t *n = fake_connect(IP4(10, 0, 22, 9), 52109);
    sh_pass();
    CHECK(fake_conn_open(n) && !told_busy(n));
    CHECK(fake_conn_open(c[0]) && !fake_conn_open(c[1]) && fake_conn_open(c[2]));
    CHECK(!slot(1)->key_offered);                       // the new connection offered nothing yet
    n = fake_connect(IP4(10, 0, 22, 10), 52110);
    sh_pass();
    CHECK(fake_conn_open(n) && !told_busy(n));
    CHECK(!fake_conn_open(c[0]) && fake_conn_open(c[2]));
    fake_conn_t *last = fake_connect(IP4(10, 0, 22, 11), 52111);
    sh_pass();
    CHECK(told_busy(last));                             // (c[2]'s own 5 s are over then, too)
    take_down();
}

// What the new client sends before it has the slot isn't lost, and only one waits at a time.
TEST(waiting_connection_keeps_its_input) {
    static const uint8_t hello[] = "SSH-2.0-OpenSSH_9.9\r\n";
    fake_conn_t *c[3];
    fill_slots(23, 53000, c);
    run_for(3);
    fake_conn_t *n = fake_connect(IP4(10, 0, 23, 9), 53009);
    fake_irq();
    CHECK(sh_server()->waiting != NULL);
    CHECK(fake_conn_open(c[0]));                        // not in the callback: in the next pass
    fake_data(n, hello, sizeof(hello) - 1, 2);
    fake_irq();
    fake_conn_t *second = fake_connect(IP4(10, 0, 23, 10), 53010);
    fake_irq();
    CHECK(told_busy(second));
    sh_pass();
    CHECK(!fake_conn_open(c[0]) && fake_conn_open(n));
    CHECK_EQ(slot(0)->rx_bytes, (uint32_t)sizeof(hello) - 1);
    CHECK_EQ(fake_conn_window_max(n), (size_t)PICO_SSHD_TCP_WND_INITIAL);
    for (int p = 0; p < 4; p++) {
        fake_all_ack();
        sh_pass();
    }
    size_t len = 0;
    const uint8_t *out = fake_conn_output(n, &len);
    CHECK(out && len > 200 && !memcmp(out, "SSH-2.0-", 8));    // our version and KEXINIT
    CHECK(!told_busy(n));
    take_down();
}

// Input a connection sends before its session can take it stays in two packet buffers here,
// whatever the sizes it comes in; the rest is left with lwIP and follows, in order.
TEST(early_input_holds_two_buffers) {
    static const uint8_t hello[] = "SSH-2.0-OpenSSH_9.9\r\n";
    fake_conn_t *c[3];
    fill_slots(25, 55000, c);
    run_for(3);
    fake_conn_t *n = fake_connect(IP4(10, 0, 25, 9), 55009);
    fake_irq();
    CHECK(sh_server()->waiting != NULL);
    for (unsigned i = 0; i < sizeof(hello) - 1; i++) {
        fake_data(n, hello + i, 1, 1);
        fake_irq();
        CHECK(pbuf_clen(sh_server()->waiting_held) <= 2);
    }
    for (int p = 0; p < 10; p++) {
        sh_pass();
        fake_all_ack();
    }
    CHECK(fake_conn_open(n));
    CHECK_EQ(slot(0)->rx_bytes, (uint32_t)sizeof(hello) - 1);
    CHECK(sent_to(n) > 200);                            // our version and KEXINIT
    take_down();

    // And with a slot, before its session is set up.
    sh_begin(SH_FRESH);
    n = fake_connect(IP4(10, 0, 25, 1), 55100);
    for (unsigned i = 0; i < sizeof(hello) - 1; i++) {
        fake_data(n, hello + i, 1, 1);
        fake_irq();
        CHECK(pbuf_clen(slot(0)->rx_held) <= 2);
    }
    for (int p = 0; p < 10; p++) {
        sh_pass();
        fake_all_ack();
    }
    CHECK_EQ(slot(0)->rx_bytes, (uint32_t)sizeof(hello) - 1);
    CHECK(fake_conn_open(n) && sent_to(n) > 200);
    take_down();
}

// The waiting client hangs up, or is reset, or the server is taken down: nothing is left of it,
// and no one lost a slot for it.
TEST(waiting_connection_that_goes) {
    static const uint8_t hello[] = "SSH-2.0-x\r\n";
    for (int how = BY_FIN; how <= BY_POLL; how++) {
        fake_conn_t *c[3];
        fill_slots(24, 54000, c);
        run_for(3);
        fake_conn_t *n = fake_connect(IP4(10, 0, 24, 9), 54009);
        fake_irq();
        fake_data(n, hello, sizeof(hello) - 1, 1);
        fake_irq();
        CHECK(sh_server()->waiting != NULL && sh_server()->waiting_held != NULL);
        if (how == BY_POLL) {                           // the server goes first
            take_down();
            continue;
        }
        if (how == BY_FIN)
            fake_fin(n);
        else
            fake_reset(n);
        fake_irq();
        CHECK(sh_server()->waiting == NULL && sh_server()->waiting_held == NULL);
        CHECK(!fake_conn_open(n));
        sh_pass();
        for (unsigned i = 0; i < 3; i++)
            CHECK(fake_conn_open(c[i]));
        CHECK_EQ(sh_server()->dropped_stale, 0u);
        take_down();
    }
}

// The one to be given up logs in before the swap: it stays, and the new one is refused with the
// message.
TEST(login_before_the_swap_wins) {
    static const uint8_t hello[] = "SSH-2.0-x\r\n";
    fake_conn_t *c[3];
    fill_slots(25, 55000, c);
    run_for(3);
    fake_conn_t *n = fake_connect(IP4(10, 0, 25, 9), 55009);
    fake_irq();
    fake_data(n, hello, sizeof(hello) - 1, 1);
    fake_irq();
    for (unsigned i = 0; i < 3; i++)
        slot(i)->auth_key_len = 51;
    sh_pass();
    for (unsigned i = 0; i < 3; i++)
        CHECK(fake_conn_open(c[i]));
    CHECK(fake_conn_open(n) && told_busy(n));
    CHECK_EQ(sh_server()->rejected_busy, 1u);
    fake_all_ack();
    fake_fin(n);
    fake_irq();
    CHECK(!fake_conn_open(n) && !fake_conn_closed_with_rst(n));
    take_down();
}

// An address that keeps a slot by reconnecting just before it could be taken is refused within a
// minute, whether its old connection is ended by the swap or by itself: with every slot in use
// each counts twice. The other two slots are two users'.
static void renew_until_refused(uint8_t net, bool by_itself) {
    fake_conn_t *c[3];
    fill_slots(net, 56000, c);
    slot(0)->auth_key_len = slot(1)->auth_key_len = 51;
    uint32_t client = IP4(10, 0, net, 3);
    fake_conn_t *held = c[2];
    unsigned renewals = 0;
    while (renewals < 40 && fake_conn_open(held)) {
        // (the two users' own login grace isn't what this is about)
        slot(0)->accept_start_us = slot(1)->accept_start_us = slot(2)->accept_start_us;
        run_for(2);
        if (by_itself) {
            fake_fin(held);
            for (int p = 0; p < 3; p++) {
                fake_all_ack();
                sh_pass();
            }
        } else {
            fake_time(100 * 1000);
        }
        held = fake_connect(client, (uint16_t)(56100 + renewals));
        sh_pass();
        renewals++;
        fake_forget_closed();
    }
    // 15 x 2 counts, in about 30 s. A swap ends the old one after the new one is let in: one more.
    CHECK_EQ(renewals, by_itself ? 15u : 16u);
    CHECK_EQ(sh_server()->rejected_penalty, 1u);
    fake_conn_t *root = fake_connect(IP4(10, 0, net, 77), 56999);
    sh_pass();
    CHECK(fake_conn_open(root) && !told_busy(root));    // the slot is there for others
    take_down();
}

TEST(renewing_a_slot_is_penalized) {
    renew_until_refused(26, false);
    renew_until_refused(27, true);
}

// The penalty's window starts at an address's first failure: one from 40 s earlier has
// the count start again part way. The address is still refused, within a minute.
TEST(renewing_after_an_earlier_failure_is_penalized) {
    fake_conn_t *c[3];
    fill_slots(28, 57000, c);
    slot(0)->auth_key_len = slot(1)->auth_key_len = 51;
    uint32_t client = IP4(10, 0, 28, 3);
    fake_fin(c[2]);
    sh_pass();
    fake_conn_t *held = NULL;
    unsigned renewals = 0;
    for (unsigned s = 0; s < 40; s++) {
        run_for(1);
        slot(0)->accept_start_us += 1000 * 1000;    // (their own login grace doesn't matter here)
        slot(1)->accept_start_us += 1000 * 1000;
    }
    while (renewals < 60) {
        held = fake_connect(client, (uint16_t)(57100 + renewals));
        sh_pass();
        if (!fake_conn_open(held))
            break;
        renewals++;
        slot(0)->accept_start_us = slot(1)->accept_start_us = slot(2)->accept_start_us;
        run_for(2);
        fake_fin(held);
        for (int p = 0; p < 3; p++) {
            fake_all_ack();
            sh_pass();
        }
        fake_forget_closed();
    }
    CHECK_EQ(cstate(0), CS_ACCEPT);                     // every slot was in use throughout
    CHECK_EQ(cstate(1), CS_ACCEPT);
    CHECK(renewals > 15 && renewals < 30);              // under 15 before the reset, then 15
    CHECK_EQ(sh_server()->rejected_penalty, 1u);
    take_down();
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
    bool open = fake_conn_open(c) && !fake_conn_shut(c);   // neither closed nor being closed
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

// --- segment sizes, and connections that end without a login ------------------------------

static const uint8_t version_line[] = "SSH-2.0-OpenSSH_9.9\r\n";

// A client whose segments would be under 536 bytes, by its MSS or by half its window, is reset
// at accept; from 536 bytes up it is served.
TEST(small_segments_are_refused) {
    static const struct { uint16_t mss, window; bool served; } t[] = {
        {24, 65535, false}, {535, 65535, false}, {1460, 48, false}, {1460, 1071, false},
        {1460, 0, false},   {536, 65535, true},  {1460, 1072, true}, {1460, 65535, true},
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        sh_begin(SH_FRESH);
        fake_client_segments(t[i].mss, t[i].window);
        fake_conn_t *c = fake_connect(IP4(10, 0, 60, 1), 58000);
        CHECK(c != NULL);
        CHECK_EQ(fake_conn_open(c), t[i].served);       // decided in the accept callback
        sh_pass();
        CHECK_EQ(fake_conn_open(c), t[i].served);
        CHECK_EQ(sent_to(c) > 0, t[i].served);
        CHECK_EQ(cstate(0), t[i].served ? CS_ACCEPT : CS_NONE);
        take_down();
    }
}

// An MSS lowered after accept: the connection is reset when the server next has something to
// send, and nothing is queued.
TEST(segments_lowered_after_accept_are_reset) {
    sh_begin(SH_FRESH);
    fake_conn_t *c = fake_connect(IP4(10, 0, 61, 1), 58100);
    fake_set_segments(c, 24, 65535);
    sh_pass();
    CHECK(!fake_conn_open(c) && fake_conn_aborted(c));
    CHECK_EQ(sent_to(c), (size_t)0);
    sh_pass();
    CHECK_EQ(cstate(0), CS_NONE);
    take_down();

    // And one still waiting for a slot that is then refused gets no message.
    fake_conn_t *held[3];
    fill_slots(62, 58200, held);
    run_for(3);
    c = fake_connect(IP4(10, 0, 62, 9), 58209);
    fake_irq();
    CHECK(sh_server()->waiting != NULL);
    fake_set_segments(c, 24, 65535);
    for (unsigned i = 0; i < 3; i++)
        slot(i)->auth_key_len = 51;
    sh_pass();
    CHECK(!fake_conn_open(c) && fake_conn_aborted(c));
    CHECK_EQ(sent_to(c), (size_t)0);
    take_down();
}

// A connection in slot 0 that has been sent our first messages and has acknowledged nothing,
// at the end of its login grace.
static fake_conn_t *grace_over_unacked(uint8_t net) {
    sh_begin(SH_FRESH);
    fake_conn_t *c = fake_connect(IP4(10, 0, net, 1), 58300);
    fake_data(c, version_line, sizeof(version_line) - 1, 1);
    for (int p = 0; p < 4; p++)
        sh_pass();
    CHECK(fake_conn_unacked(c) > 0);
    fake_time(31 * 1000 * 1000);
    sh_pass();
    CHECK_EQ(cstate(0), CS_NONE);                       // the slot is free at once
    return c;
}

// Shut down and kept: not closed while the client's side is still open.
static void kept(const fake_conn_t *c) {
    CHECK(fake_conn_open(c) && fake_conn_shut(c));
    CHECK(!fake_conn_left_closing(c));
}

static void reset_after_the_time(const fake_conn_t *c) {
    fake_time(3 * 1000 * 1000);
    fake_irq();
    CHECK(!fake_conn_open(c) && fake_conn_aborted(c));
    CHECK(!fake_conn_left_closing(c));
    CHECK_EQ(sh_server()->busy_pending, 0);
}

// A connection that ends without a login is closed only once the client has closed too and
// taken everything; otherwise it is reset after the time a refused one has.
TEST(ends_without_a_login_through_an_entry) {
    // Everything acknowledged, but not our FIN.
    fake_conn_t *c = grace_over_unacked(63);
    kept(c);
    fake_ack(c, fake_conn_unacked(c) - 1);
    fake_irq();
    kept(c);
    reset_after_the_time(c);
    take_down();

    // All of it acknowledged, the client's side still open.
    c = grace_over_unacked(64);
    fake_ack(c, fake_conn_unacked(c));
    fake_irq();
    kept(c);
    reset_after_the_time(c);
    take_down();

    // And its FIN then: closed.
    c = grace_over_unacked(65);
    fake_ack(c, fake_conn_unacked(c));
    fake_fin(c);
    fake_irq();
    CHECK(!fake_conn_open(c) && !fake_conn_aborted(c) && !fake_conn_closed_with_rst(c));
    CHECK(!fake_conn_left_closing(c));
    CHECK_EQ(sh_server()->busy_pending, 0);
    take_down();

    // Its FIN with ours not taken: reset.
    c = grace_over_unacked(66);
    fake_fin(c);
    fake_irq();
    CHECK(!fake_conn_open(c) && fake_conn_aborted(c));
    CHECK_EQ(sh_server()->busy_pending, 0);
    take_down();

    // The client closing first, while it is the session's.
    for (unsigned acks = 0; acks < 2; acks++) {
        sh_begin(SH_FRESH);
        c = fake_connect(IP4(10, 0, 67, 1), 58400);
        fake_data(c, version_line, sizeof(version_line) - 1, 1);
        sh_pass();
        fake_fin(c);
        for (int p = 0; p < 3; p++)
            sh_pass();
        CHECK_EQ(cstate(0), CS_NONE);
        CHECK(!fake_conn_left_closing(c));
        if (acks) {
            fake_ack(c, fake_conn_unacked(c));
            fake_irq();
            CHECK(!fake_conn_open(c) && !fake_conn_aborted(c));
            CHECK_EQ(sh_server()->busy_pending, 0);
        } else {
            kept(c);
            reset_after_the_time(c);
        }
        take_down();
    }
}

// Only so many are kept that way: the next is reset at once. A client to be refused takes the
// place of one. Taking the server down leaves none.
TEST(no_room_to_keep_it_resets_at_once) {
    fake_conn_t *c[3];
    fill_slots(68, 58500, c);
    for (int p = 0; p < 4; p++)
        sh_pass();
    fake_time(31 * 1000 * 1000);
    sh_pass();
    unsigned n = 0, reset = 0;
    for (unsigned i = 0; i < 3; i++) {
        CHECK_EQ(cstate(i), CS_NONE);
        CHECK(!fake_conn_left_closing(c[i]));
        if (fake_conn_open(c[i]))
            n++;
        else if (fake_conn_aborted(c[i]))
            reset++;
    }
    CHECK_EQ(n, (unsigned)SSH_BUSY_MAX_PENDING);
    CHECK_EQ(reset, 3u - SSH_BUSY_MAX_PENDING);

    // With the slots taken again, the next is told so.
    for (unsigned i = 0; i < 3; i++) {
        CHECK(fake_connect(IP4(10, 0, 69, 1 + i), (uint16_t)(58550 + i)) != NULL);
        sh_pass();
    }
    CHECK_EQ(sh_server()->busy_pending, (unsigned)SSH_BUSY_MAX_PENDING);
    fake_conn_t *r = fake_connect(IP4(10, 0, 69, 9), 58559);
    fake_irq();
    for (unsigned i = 0; i < 3; i++)
        slot(i)->auth_key_len = 51;
    sh_pass();
    CHECK(r != NULL && sent_to(r) > 0);
    sh_destroy();
    for (unsigned i = 0; i < 3; i++)
        CHECK(!fake_conn_open(c[i]));
    fake_lwip_reset(true);
}

// A refused client that hangs up without having taken the message is reset.
TEST(refused_client_that_takes_nothing_is_reset) {
    sh_begin(SH_FRESH);
    fake_conn_t *r = refused_one(70, 58600);
    fake_fin(r);
    fake_irq();
    CHECK(!fake_conn_open(r) && fake_conn_aborted(r));
    CHECK_EQ(sh_server()->busy_pending, 0);
    take_down();
}

// Before the login more input is taken only once what was sent is acknowledged: here forty
// messages the server answers one by one.
TEST(input_before_login_waits_for_acks) {
    static uint8_t in[sizeof(version_line) - 1 + 40 * 16];
    memcpy(in, version_line, sizeof(version_line) - 1);
    for (unsigned i = 0; i < 40; i++) {
        uint8_t *p = in + sizeof(version_line) - 1 + i * 16;
        memset(p, 0, 16);
        p[3] = 12;                                      // packet length
        p[4] = 10;                                      // padding
        p[5] = 8;                                       // the message
    }
    for (unsigned logged_in = 0; logged_in < 2; logged_in++) {
        sh_begin(SH_FRESH);
        fake_conn_t *c = fake_connect(IP4(10, 0, 71, 1), 58700);
        fake_data(c, in, sizeof in, 1);
        if (logged_in)
            slot(0)->auth_key_len = 51;                 // a key has been verified
        for (int p = 0; p < 100; p++)
            sh_pass();
        CHECK(fake_conn_open(c));
        if (logged_in) {                                // no such wait
            CHECK(tcp_sndqueuelen(slot(0)->client) > 8);
        } else {                                        // our version line and KEXINIT
            CHECK_EQ(tcp_sndqueuelen(slot(0)->client), 2);
            for (unsigned k = 0; k < 3; k++) {          // then one answer for each ACK
                size_t before = sent_to(c);
                fake_ack(c, fake_conn_unacked(c));
                for (int p = 0; p < 10; p++)
                    sh_pass();
                CHECK(sent_to(c) > before);
                CHECK_EQ(tcp_sndqueuelen(slot(0)->client), 1);
            }
        }
        take_down();
    }
}

// All connections before their login together are held to a share of lwIP's heap: with it
// used up, the next waits; with only two others stalled it doesn't.
TEST(connections_before_login_share_a_bound) {
    sh_begin(SH_FRESH);
    fake_conn_t *c[4];
    for (unsigned i = 0; i < 4; i++) {
        if (i == 2) {                                   // the first two end, and are kept
            fake_time(31 * 1000 * 1000);
            sh_pass();
            CHECK_EQ(sh_server()->busy_pending, 2);
        }
        c[i] = fake_connect(IP4(10, 0, 72, 1 + i), (uint16_t)(58800 + i));
        fake_data(c[i], version_line, sizeof(version_line) - 1, 1);
        for (int p = 0; p < 4; p++)
            sh_pass();
    }
    // c[2] has had our KEXINIT; c[3] only the version line, its own not read.
    CHECK(fake_conn_unacked(c[2]) > fake_conn_unacked(c[3]));
    size_t before = sent_to(c[3]);
    fake_ack(c[3], fake_conn_unacked(c[3]));
    for (int p = 0; p < 4; p++)
        sh_pass();
    CHECK_EQ(sent_to(c[3]), before);
    fake_time(3 * 1000 * 1000);                         // the two kept ones are reset
    fake_irq();
    CHECK_EQ(sh_server()->busy_pending, 0);
    for (int p = 0; p < 4; p++)
        sh_pass();
    CHECK(sent_to(c[3]) > before);
    take_down();
}

// The reply to the client's NEWKEYS carries the server's extensions, with small segments and
// the first messages acknowledged late.
TEST(extensions_are_sent_with_small_segments) {
    static uint8_t in[16384];
    char path[512];
    snprintf(path, sizeof path, "%s/seed-login-kex-mlkem768x25519-sha256", SSH_SEEDS);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    size_t n = fread(in, 1, sizeof in, f);
    fclose(f);
    const uint8_t *nl = memchr(in, '\n', n);
    CHECK(nl != NULL);
    if (!nl)
        return;
    size_t a = (size_t)(nl - in) + 1;                   // the version line, then KEXINIT
    size_t first = a + 4 + ((size_t)in[a + 2] << 8 | in[a + 3]);
    static const uint16_t sizes[] = {536, 700, 1460};
    for (unsigned k = 0; k < 3; k++) {
        sh_begin(SH_FRESH);
        fake_client_segments(sizes[k], 65535);
        fake_conn_t *c = fake_connect(IP4(10, 0, 73, 1), 58900);
        fake_data(c, in, first, 1);
        for (int p = 0; p < 20; p++)
            sh_pass();                                  // nothing acknowledged
        fake_data(c, in + first, n - first, 1);
        for (int p = 0; p < 600 && sh_reached() < SH_LOGIN; p++) {
            sh_pass();
            if (p % 5 == 4)
                fake_ack(c, fake_conn_unacked(c));
        }
        CHECK_EQ(sh_reached(), SH_LOGIN);
        // The first encrypted message follows our NEWKEYS (21): EXT_INFO, 132 bytes of it.
        size_t len = 0;
        const uint8_t *out = fake_conn_output(c, &len);
        const uint8_t *p = memchr(out, '\n', len);
        CHECK(p != NULL);
        size_t at = p ? (size_t)(p - out) + 1 : len, plen = 0;
        while (at + 6 < len) {
            plen = (size_t)out[at + 2] << 8 | out[at + 3];
            bool newkeys = out[at + 5] == 21;
            at += 4 + plen;
            if (newkeys)
                break;
        }
        CHECK(at + 4 < len);
        if (at + 4 < len)
            CHECK_EQ(4 + ((size_t)out[at + 2] << 8 | out[at + 3]) + 16, (size_t)132);
        take_down();
    }
}

// A login raises the connection's priority, by which it may hold more receive buffers.
TEST(login_raises_the_priority) {
    static uint8_t in[16384];
    char path[512];
    snprintf(path, sizeof path, "%s/seed-login-shell", SSH_SEEDS);
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    size_t n = fread(in, 1, sizeof in, f);
    fclose(f);
    sh_begin(SH_FRESH);
    fake_conn_t *c = fake_connect(IP4(10, 0, 74, 1), 59000);
    CHECK_EQ(slot(0)->client->prio, TCP_PRIO_NORMAL);
    // A little at a time: the recording goes on to end the session.
    for (size_t at = 0; at < n && slot(0)->cstate == CS_ACCEPT; at += 64) {
        fake_data(c, in + at, n - at < 64 ? n - at : 64, 1);
        for (int p = 0; p < 3 && slot(0)->cstate == CS_ACCEPT; p++) {
            sh_pass();
            fake_all_ack();
        }
    }
    CHECK_EQ(slot(0)->cstate, CS_CONNECT);
    uint32_t client = 0, ours = 0;                  // for `fw`: whose session, and where it came in
    CHECK(ssh_session_ends(slot(0), &client, &ours));
    CHECK_EQ(client, 0x0a004a01);
    CHECK_EQ(ours, 0x0a000001);
    ssh_session_t other = *slot(0);
    other.cstate = CS_CLOSING;
    CHECK(!ssh_session_ends(&other, &client, &ours));
    other.cstate = CS_CONNECT;
    other.client = NULL;                            // lost, not yet noticed by the main loop
    CHECK(!ssh_session_ends(&other, &client, &ours));
    if (slot(0)->client)
        CHECK(slot(0)->client->prio > TCP_PRIO_NORMAL);
    take_down();
}

// A recorded OpenSSH login (tests/fuzz/corpus/ssh) whose client acknowledges a little at a
// time: it gets there. The logged-in session takes the rest of the recording with output
// unacknowledged, and ending so is closed, not reset.
TEST(slow_acks_still_log_in_and_a_session_is_closed) {
    static const char *const seeds[] = {"seed-login-shell", "seed-login-kex-mlkem768x25519-sha256"};
    for (unsigned k = 0; k < 2; k++) {
        static uint8_t in[16384];
        char path[512];
        snprintf(path, sizeof path, "%s/%s", SSH_SEEDS, seeds[k]);
        FILE *f = fopen(path, "rb");
        CHECK(f != NULL);
        if (!f)
            return;
        size_t n = fread(in, 1, sizeof in, f);
        fclose(f);
        sh_begin(SH_FRESH);
        fake_client_segments(536, 65535);
        fake_conn_t *c = fake_connect(IP4(10, 0, 70, 1), 58800);
        fake_data(c, in, n, 1);
        for (int p = 0; p < 400 && sh_reached() < SH_LOGIN; p++) {
            sh_pass();
            if (p % 4 == 3)
                fake_ack(c, 100);
        }
        CHECK_EQ(sh_reached(), SH_LOGIN);
        // (the recording goes on to end the session)
        for (int p = 0; p < 4 && fake_conn_open(c); p++)
            sh_pass();
        CHECK(!fake_conn_open(c) && !fake_conn_aborted(c));
        CHECK(fake_conn_unacked(c) > 0);
        CHECK_EQ(sh_server()->busy_pending, 0);
        take_down();
    }
}

int main(void) {
    RUN(stop_then_fin);
    RUN(stop_then_reset);
    RUN(stop_then_poll);
    RUN(empty_slots_cost_no_lock);
    RUN(grace_short_only_when_someone_waits);
    RUN(grace_long_lets_a_slow_login_finish);
    RUN(penalties_survive_rotation);
    RUN(new_connection_takes_the_oldest_slot);
    RUN(free_slot_ends_no_one);
    RUN(offered_and_verified_keys_are_kept);
    RUN(waiting_connection_keeps_its_input);
    RUN(early_input_holds_two_buffers);
    RUN(waiting_connection_that_goes);
    RUN(login_before_the_swap_wins);
    RUN(renewing_a_slot_is_penalized);
    RUN(renewing_after_an_earlier_failure_is_penalized);
    RUN(session_window_held_and_given_back);
    RUN(packet_before_login_is_held_to_the_limit);
    RUN(refused_client_that_stays_is_reset);
    RUN(refused_client_that_hangs_up_is_closed);
    RUN(refusal_carries_reason_12);
    RUN(small_segments_are_refused);
    RUN(segments_lowered_after_accept_are_reset);
    RUN(ends_without_a_login_through_an_entry);
    RUN(no_room_to_keep_it_resets_at_once);
    RUN(refused_client_that_takes_nothing_is_reset);
    RUN(input_before_login_waits_for_acks);
    RUN(connections_before_login_share_a_bound);
    RUN(extensions_are_sent_with_small_segments);
    RUN(login_raises_the_priority);
    RUN(slow_acks_still_log_in_and_a_session_is_closed);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
