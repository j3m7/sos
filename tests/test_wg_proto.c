// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/wg_proto.c, the WireGuard protocol: against a responder of our own (tests/wg_peer.h)
// and an exchange recorded with Linux.

#include "test.h"
#include "wg_peer.h"

#include "net/wg_proto.h"
#include "wg_linux_vector.h"

static uint8_t next_random;
static bool random_fails;

static bool fake_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    if (random_fails)
        return false;
    memset(out, ++next_random, len);
    return true;
}

static wg_t w;
static wg_peer_t p;
static uint8_t psk[32], *inner;
static size_t inner_len;
#define UNIX 1800000000u

static void setup(unsigned persistent) {
    uint8_t priv[32];
    memset(priv, 0x11, sizeof(priv));
    memset(psk, 0x77, sizeof(psk));
    next_random = 0;
    random_fails = false;
    wgp_init(&p, 0x22, psk);
    CHECK(wg_init(&w, priv, p.pub, psk, persistent, fake_random, NULL, 0));
}

static void send_initiation(uint64_t now) {
    CHECK(wg_start(&w, now, UNIX + now / 1000, 0));
    CHECK_EQ(wg_step(&w, now), WG_STEP_MORE);
    CHECK_EQ(wg_step(&w, now), WG_STEP_SEND);
    CHECK_EQ(wg_step(&w, now), WG_STEP_NOTHING);
}

static void answer(uint64_t now, uint32_t index) {
    uint8_t m[92];
    CHECK(wgp_initiation(&p, w.message));
    wgp_response(&p, m, index, 0x33);
    CHECK_EQ(wg_receive(&w, m, sizeof(m), now, &inner, &inner_len), WG_RX_RESPONSE);
    CHECK_EQ(wg_step(&w, now), WG_STEP_MORE);
    CHECK_EQ(wg_step(&w, now), WG_STEP_UP);
}

static void connect(uint64_t now) {
    send_initiation(now);
    answer(now, 0xabcd);
}

static wg_rx_t deliver(uint64_t counter, const char *text, uint64_t now) {
    uint8_t m[256];
    size_t n = wgp_data(&p, m, counter, text, strlen(text));
    wg_rx_t r = wg_receive(&w, m, n, now, &inner, &inner_len);
    if (r == WG_RX_DATA) {
        CHECK_EQ(inner_len, strlen(text));
        CHECK_MEM(inner, text, strlen(text));
    }
    return r;
}

TEST(handshake_and_data) {
    setup(0);
    CHECK(!wg_up(&w, 0));
    CHECK_EQ(wg_due(&w, 0), WG_DUE_NOTHING);
    connect(1000);
    CHECK(wg_up(&w, 1000));
    CHECK_MEM(p.other, w.pub, 32);
    CHECK_EQ(wg_due(&w, 1000), WG_DUE_KEEPALIVE);       // the peer waits to hear from us

    uint8_t m[16 + 100 + 28], out[128];
    for (unsigned i = 0; i < 3; i++) {
        memset(m, 0xee, sizeof(m));
        memcpy(m + WG_DATA_HEADER, "hello", 5);
        CHECK_EQ(wg_seal(&w, m, sizeof(m), 5, 1000), 48);
        uint32_t to;
        memcpy(&to, m + 4, 4);
        CHECK_EQ(to, 0xabcd);
        CHECK_EQ(m[8], i);
        CHECK(wgp_open(out, p.recv, i, m + 16, 16, (const uint8_t *)"", 0));
        CHECK_MEM(out, "hello\0\0\0\0\0\0\0\0\0\0\0", 16);
    }
    CHECK_EQ(wg_due(&w, 1000), WG_DUE_NOTHING);
    CHECK_EQ(wg_seal(&w, m, sizeof(m), 0, 1000), 32);
    CHECK_EQ(deliver(0, "answer", 1100), WG_RX_DATA);
    CHECK_EQ(deliver(1, "", 1100), WG_RX_KEEPALIVE);
}

TEST(padding_stops_at_the_buffer) {
    setup(0);
    connect(0);
    uint8_t m[32 + 20];
    memset(m, 0, sizeof(m));
    CHECK_EQ(wg_seal(&w, m, sizeof(m), 17, 0), 52);
    CHECK_EQ(wg_seal(&w, m, sizeof(m), 20, 0), 52);
    CHECK_EQ(wg_seal(&w, m, sizeof(m), 21, 0), 0);
    CHECK_EQ(wg_seal(&w, m, 31, 0, 0), 0);
    CHECK_EQ(w.current.send_counter, 2);
}

TEST(replays_and_order) {
    setup(0);
    connect(0);
    CHECK_EQ(deliver(5, "a", 0), WG_RX_DATA);
    CHECK_EQ(deliver(5, "a", 0), WG_RX_DROP);
    CHECK_EQ(deliver(3, "b", 0), WG_RX_DATA);           // late, not a replay
    CHECK_EQ(deliver(3, "b", 0), WG_RX_DROP);
    CHECK_EQ(deliver(68, "c", 0), WG_RX_DATA);
    CHECK_EQ(deliver(5, "a", 0), WG_RX_DROP);           // the window's last place: seen
    CHECK_EQ(deliver(4, "d", 0), WG_RX_DROP);           // before the window
    CHECK_EQ(deliver(6, "e", 0), WG_RX_DATA);
    CHECK_EQ(deliver(1000000, "f", 0), WG_RX_DATA);
    CHECK_EQ(deliver(1000000 - 63, "g", 0), WG_RX_DATA);
    CHECK_EQ(deliver(1000000 - 64, "h", 0), WG_RX_DROP);
    CHECK_EQ(deliver(UINT64_MAX, "i", 0), WG_RX_DROP);
    CHECK_EQ(deliver(1000001, "j", 0), WG_RX_DATA);
}

TEST(changed_packets_are_dropped) {
    setup(0);
    connect(0);
    uint8_t good[64], m[64];
    size_t n = wgp_data(&p, good, 0, "0123456789abcdef", 16);
    for (size_t i = 0; i < n; i++) {
        memcpy(m, good, n);
        m[i] ^= 1;
        CHECK_EQ(wg_receive(&w, m, n, 0, &inner, &inner_len), WG_RX_DROP);
        CHECK(!inner && !inner_len);
    }
    for (size_t i = 0; i < n; i++) {
        memcpy(m, good, n);
        CHECK_EQ(wg_receive(&w, m, i, 0, &inner, &inner_len), WG_RX_DROP);
    }
    memcpy(m, good, n);                     // none of them used the counter up
    CHECK_EQ(wg_receive(&w, m, n, 0, &inner, &inner_len), WG_RX_DATA);
}

TEST(forged_response_leaves_the_real_one_welcome) {
    setup(0);
    send_initiation(0);
    uint8_t real[92], bad[92], key[32];
    CHECK(wgp_initiation(&p, w.message));
    wgp_response(&p, real, 7, 0x33);
    for (size_t i = 0; i < sizeof(real); i++) {         // mac1 no longer fits: no work done
        memcpy(bad, real, sizeof(bad));
        bad[i] ^= 1;
        CHECK_EQ(wg_receive(&w, bad, sizeof(bad), 0, &inner, &inner_len),
                 i >= 76 ? WG_RX_RESPONSE : WG_RX_DROP);        // mac2 isn't ours to check
        if (i >= 76)
            w.hs = WG_HS_SENT;
    }
    memcpy(bad, real, sizeof(bad));                     // mac1 right, contents not
    bad[50] ^= 1;
    wgp_label(key, "mac1----", w.pub);
    wgp_mac(bad + 60, key, 32, bad, 60);
    CHECK_EQ(wg_receive(&w, bad, sizeof(bad), 0, &inner, &inner_len), WG_RX_RESPONSE);
    CHECK_EQ(wg_receive(&w, real, sizeof(real), 0, &inner, &inner_len), WG_RX_DROP);  // busy
    CHECK_EQ(wg_step(&w, 0), WG_STEP_MORE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_BAD_RESPONSE);
    CHECK(!wg_up(&w, 0));
    memset(bad + 12, 0, 32);                            // an all-zero key
    wgp_mac(bad + 60, key, 32, bad, 60);
    CHECK_EQ(wg_receive(&w, bad, sizeof(bad), 0, &inner, &inner_len), WG_RX_RESPONSE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_BAD_RESPONSE);
    CHECK_EQ(wg_receive(&w, real, sizeof(real), 0, &inner, &inner_len), WG_RX_RESPONSE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_MORE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_UP);
    CHECK_EQ(wg_receive(&w, real, sizeof(real), 0, &inner, &inner_len), WG_RX_DROP);  // again
}

TEST(other_preshared_key) {
    setup(0);
    p.psk[0] ^= 1;
    send_initiation(0);
    uint8_t m[92];
    CHECK(wgp_initiation(&p, w.message));
    wgp_response(&p, m, 7, 0x33);
    CHECK_EQ(wg_receive(&w, m, sizeof(m), 0, &inner, &inner_len), WG_RX_RESPONSE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_MORE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_BAD_RESPONSE);
}

TEST(initiations_from_the_peer_are_dropped) {
    setup(0);
    uint8_t m[148] = {1};
    CHECK_EQ(wg_receive(&w, m, sizeof(m), 0, &inner, &inner_len), WG_RX_DROP);
}

TEST(cookie) {
    setup(0);
    send_initiation(0);
    CHECK(wgp_initiation(&p, w.message));
    uint8_t m[64], bad[64], cookie[16], want[16];
    static const uint8_t none[16];
    CHECK_MEM(w.message + 132, none, 16);
    memset(cookie, 0x99, sizeof(cookie));
    wgp_cookie(&p, m, w.message + 116, cookie);
    for (size_t i = 0; i < sizeof(m); i++) {
        memcpy(bad, m, sizeof(m));
        bad[i] ^= 1;
        CHECK_EQ(wg_receive(&w, bad, sizeof(bad), 0, &inner, &inner_len), WG_RX_DROP);
    }
    CHECK_EQ(wg_receive(&w, m, sizeof(m), 100, &inner, &inner_len), WG_RX_COOKIE);
    CHECK_EQ(wg_due(&w, 100), WG_DUE_NOTHING);          // the next try keeps its time
    send_initiation(6000);
    wgp_mac(want, cookie, 16, w.message, 132);
    CHECK_MEM(w.message + 132, want, 16);
    send_initiation(100 + WG_COOKIE_MS);                // too old
    CHECK_MEM(w.message + 132, none, 16);
}

static uint64_t stamp_ns(void) {
    uint64_t s = 0;
    uint32_t ns = 0;
    CHECK(wgp_initiation(&p, w.message));
    for (int i = 0; i < 8; i++)
        s = s << 8 | p.stamp[i];
    for (int i = 8; i < 12; i++)
        ns = ns << 8 | p.stamp[i];
    CHECK(ns < 1000000000u);
    return (s - 0x400000000000000aull) * 1000000000u + ns;
}

TEST(stamps_only_go_up) {
    setup(0);
    static const uint64_t at[] = {UNIX, UNIX, UNIX - 3600, UNIX + 1, UNIX + 1};
    uint64_t last = 0;
    for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
        CHECK(wg_start(&w, 0, at[i], 999999999));
        CHECK_EQ(wg_step(&w, 0), WG_STEP_MORE);
        CHECK_EQ(wg_step(&w, 0), WG_STEP_SEND);
        uint64_t t = stamp_ns();
        CHECK(t > last);
        if (i == 0)
            CHECK_EQ(t / 1000000000u, UNIX);
        CHECK(t <= (uint64_t)(UNIX + 2) * 1000000000u);
        last = t;
    }
}

TEST(tries_and_giving_up) {
    setup(0);
    wg_want(&w, 0);
    unsigned tries = 0;
    for (uint64_t t = 0; t < 200000; t += 100) {
        if (wg_due(&w, t) == WG_DUE_HANDSHAKE) {
            send_initiation(t);
            tries++;
        }
    }
    CHECK(tries >= 16 && tries <= 18);
    CHECK_EQ(w.hs, WG_HS_NONE);
    uint8_t m[64];
    CHECK_EQ(wg_seal(&w, m, sizeof(m), 4, 200000), 0);  // a packet asks again
    CHECK_EQ(wg_due(&w, 200000), WG_DUE_HANDSHAKE);
    connect(200000);
    CHECK(wg_up(&w, 200000));
}

TEST(kept_up_without_end) {
    setup(25);
    unsigned tries = 0;
    for (uint64_t t = 0; t < 1000000; t += 100) {
        if (wg_due(&w, t) == WG_DUE_HANDSHAKE) {
            send_initiation(t);
            tries++;
        }
    }
    CHECK(tries > 180);
    connect(1000000);
    uint8_t m[64];
    uint64_t sent = 0;
    unsigned n = 0;
    for (uint64_t t = 1000000; t < 1100000; t += 100) {
        if (wg_due(&w, t) == WG_DUE_KEEPALIVE) {
            CHECK_EQ(wg_seal(&w, m, sizeof(m), 0, t), 32);
            if (n++)
                CHECK_EQ(t - sent, 25000);
            sent = t;
        }
    }
    CHECK_EQ(n, 4);
}

TEST(rekey_when_used_and_old_packets) {
    setup(0);
    connect(0);
    wg_peer_t old = p;
    uint8_t m[64];
    CHECK(wg_seal(&w, m, sizeof(m), 4, WG_REKEY_AFTER_MS - 1));
    CHECK_EQ(deliver(0, "x", WG_REKEY_AFTER_MS - 1), WG_RX_DATA);
    CHECK_EQ(wg_due(&w, WG_REKEY_AFTER_MS - 1), WG_DUE_NOTHING);
    CHECK(wg_seal(&w, m, sizeof(m), 4, WG_REKEY_AFTER_MS));
    CHECK_EQ(wg_due(&w, WG_REKEY_AFTER_MS), WG_DUE_HANDSHAKE);
    send_initiation(WG_REKEY_AFTER_MS);
    CHECK(wg_seal(&w, m, sizeof(m), 4, WG_REKEY_AFTER_MS));     // still in the old one
    answer(WG_REKEY_AFTER_MS, 99);
    CHECK_EQ(w.current.send_counter, 0);
    wg_peer_t now = p;
    p = old;
    CHECK_EQ(deliver(1, "late", WG_REKEY_AFTER_MS), WG_RX_DATA);
    CHECK_EQ(deliver(1, "late", WG_REKEY_AFTER_MS), WG_RX_DROP);
    CHECK_EQ(deliver(2, "too late", WG_REJECT_AFTER_MS), WG_RX_DROP);
    p = now;
    CHECK_EQ(deliver(0, "new", WG_REJECT_AFTER_MS), WG_RX_DATA);
    wg_due(&w, WG_REJECT_AFTER_MS);
    CHECK(!w.previous.valid);
}

TEST(rekey_when_only_receiving) {
    setup(0);
    connect(0);
    CHECK_EQ(deliver(0, "x", 164999), WG_RX_DATA);
    CHECK(!w.wanted);
    CHECK_EQ(deliver(1, "x", 165000), WG_RX_DATA);
    CHECK_EQ(wg_due(&w, 165000), WG_DUE_HANDSHAKE);
}

TEST(session_ends) {
    setup(0);
    connect(0);
    uint8_t m[64];
    CHECK_EQ(deliver(0, "x", WG_REJECT_AFTER_MS), WG_RX_DROP);
    CHECK(!wg_up(&w, WG_REJECT_AFTER_MS));
    CHECK_EQ(wg_seal(&w, m, sizeof(m), 4, WG_REJECT_AFTER_MS), 0);
    wg_due(&w, 3 * WG_REJECT_AFTER_MS);
    static const uint8_t none[32];
    CHECK_MEM(w.current.send_key, none, 32);
}

static bool any(const uint8_t *b, size_t len) {
    while (len--)
        if (*b++)
            return true;
    return false;
}

TEST(keys_expire_without_the_timers) {
    setup(0);
    connect(0);
    send_initiation(1000);                              // and nothing answers this one
    wg_expire(&w, 180000);
    CHECK(any(w.current.send_key, 32) && any(w.hs_priv, 32));
    wg_expire(&w, 3 * 180000 + 1000);
    CHECK(!w.current.valid && !any(w.current.send_key, 32) && !any(w.current.recv_key, 32));
    CHECK_EQ(w.hs, WG_HS_NONE);
    CHECK(!any(w.hs_priv, 32) && !any(w.hs_chain, 32));
}

TEST(expected_messages) {
    setup(0);
    uint32_t index[WG_INDEXES];
    CHECK_EQ(wg_indexes(&w, index), 0);
    connect(0);
    uint32_t first = w.current.local;
    send_initiation(121000);
    answer(121000, 0xabce);
    send_initiation(122000);
    unsigned n = wg_indexes(&w, index);
    CHECK_EQ(n, 3);
    CHECK(first != w.current.local && w.current.local != w.hs_local);
    const struct {
        uint8_t type;
        size_t len, receiver;
        uint32_t to;
        bool good;
    } cases[] = {
        {2, 92, 8, w.hs_local, true},  {2, 91, 8, w.hs_local, false}, {2, 93, 8, w.hs_local, false},
        {3, 64, 4, w.hs_local, true},  {3, 65, 4, w.hs_local, false}, {4, 32, 4, first, true},
        {4, 1452, 4, w.current.local, true}, {4, 31, 4, first, false}, {4, 32, 4, 0x999, false},
        {4, 32, 8, first, false},      {1, 148, 8, w.hs_local, false}, {0, 32, 4, first, false},
        {5, 32, 4, first, false},      {2, 92, 4, w.hs_local, false},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint8_t head[WG_HEAD_LEN] = {cases[i].type};
        for (int k = 0; k < 4; k++)
            head[cases[i].receiver + (size_t)k] = (uint8_t)(cases[i].to >> 8 * k);
        CHECK_EQ(wg_expected(head, cases[i].len, index, n), cases[i].good);
        CHECK(!wg_expected(head, cases[i].len, index, 0));
        for (int k = 1; k < 4; k++) {
            head[k] = 1;
            CHECK(!wg_expected(head, cases[i].len, index, n));
            head[k] = 0;
        }
    }
}

TEST(silence_and_answers) {
    setup(0);
    connect(0);
    uint8_t m[64];
    CHECK(wg_seal(&w, m, sizeof(m), 0, 0));             // a keepalive needs no answer
    CHECK_EQ(wg_due(&w, 60000), WG_DUE_NOTHING);
    CHECK(wg_seal(&w, m, sizeof(m), 4, 60000));
    CHECK_EQ(wg_due(&w, 74999), WG_DUE_NOTHING);
    CHECK_EQ(wg_due(&w, 75000), WG_DUE_HANDSHAKE);
    connect(75000);
    CHECK(wg_seal(&w, m, sizeof(m), 4, 75000));
    CHECK_EQ(deliver(0, "", 80000), WG_RX_KEEPALIVE);
    CHECK_EQ(wg_due(&w, 95000), WG_DUE_NOTHING);
    CHECK_EQ(deliver(1, "data", 100000), WG_RX_DATA);   // ours to answer, within 10 s
    CHECK_EQ(wg_due(&w, 109999), WG_DUE_NOTHING);
    CHECK_EQ(wg_due(&w, 110000), WG_DUE_KEEPALIVE);
    CHECK(wg_seal(&w, m, sizeof(m), 0, 110000));
    CHECK_EQ(wg_due(&w, 115000), WG_DUE_NOTHING);
}

TEST(no_random_numbers) {
    setup(0);
    random_fails = true;
    CHECK(!wg_start(&w, 0, UNIX, 0));
    CHECK_EQ(wg_step(&w, 0), WG_STEP_NOTHING);
    CHECK_EQ(wg_due(&w, 100), WG_DUE_NOTHING);          // not again at once
    CHECK_EQ(wg_due(&w, 6000), WG_DUE_HANDSHAKE);
    uint8_t priv[32], pub[32];
    CHECK(!wg_make_key(fake_random, NULL, priv, pub));
}

TEST(unusable_peer_key) {
    uint8_t priv[32], zero[32] = {0};
    memset(priv, 0x11, sizeof(priv));
    CHECK(!wg_init(&w, priv, zero, NULL, 0, fake_random, NULL, 0));
    wg_t none;
    memset(&none, 0, sizeof(none));
    CHECK_MEM(w.priv, none.priv, 32);
}

// What Linux's own WireGuard answered to these keys and random numbers.
static bool vector_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    memset(out, WG_VECTOR_RANDOM, len);
    return true;
}

TEST(linux_vector) {
    uint8_t m[256];
    CHECK(wg_init(&w, vector_priv, vector_peer_pub, vector_psk, 0, vector_random, NULL, 0));
    CHECK(wg_start(&w, 0, UNIX, 0));
    CHECK_EQ(wg_step(&w, 0), WG_STEP_MORE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_SEND);
    CHECK_MEM(w.message, vector_initiation, sizeof(vector_initiation));
    memcpy(m, vector_response, sizeof(vector_response));
    CHECK_EQ(wg_receive(&w, m, sizeof(vector_response), 0, &inner, &inner_len), WG_RX_RESPONSE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_MORE);
    CHECK_EQ(wg_step(&w, 0), WG_STEP_UP);
    memcpy(m, vector_data, sizeof(vector_data));
    CHECK_EQ(wg_receive(&w, m, sizeof(vector_data), 0, &inner, &inner_len), WG_RX_DATA);
    CHECK_EQ(inner_len, 48);
    CHECK_MEM(inner + 28, "sent through Linux", 18);    // after the IP and ICMP headers
}

TEST_MAIN(RUN(handshake_and_data); RUN(padding_stops_at_the_buffer); RUN(replays_and_order);
          RUN(changed_packets_are_dropped); RUN(forged_response_leaves_the_real_one_welcome);
          RUN(other_preshared_key); RUN(initiations_from_the_peer_are_dropped); RUN(cookie);
          RUN(stamps_only_go_up); RUN(tries_and_giving_up); RUN(kept_up_without_end);
          RUN(rekey_when_used_and_old_packets); RUN(rekey_when_only_receiving);
          RUN(session_ends); RUN(keys_expire_without_the_timers);
          RUN(expected_messages); RUN(silence_and_answers); RUN(no_random_numbers);
          RUN(unusable_peer_key); RUN(linux_vector);)
