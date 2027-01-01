// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/ap_refused.c: which WPA3 clients are sent away once more, and when, with the order of events and
// the times that two Pico 2 W had.

#include "test.h"

#include <string.h>

#include "net/ap_refused.h"

#define NEVER UINT32_MAX

static const uint8_t A[6] = {2, 0, 0, 0, 0, 1}, B[6] = {2, 0, 0, 0, 0, 2};

// Looks every 100 ms, as the main loop does at least, from `from` for `ms`: when A was due, after `from`.
static uint32_t due(ap_refused_t *r, uint32_t from, uint32_t ms) {
    uint32_t at = NEVER;
    for (uint32_t t = 0; t < ms; t += 100) {
        uint8_t m[6];
        while (ap_refused_due(r, m, from + t)) {
            CHECK(!memcmp(m, A, 6));
            CHECK_EQ(at, NEVER);            // once
            at = t;
        }
    }
    return at;
}

// An SOS client: refused, in without keys, associated again and sent away, its real login.
static uint32_t sos(ap_refused_t *r, uint32_t t) {
    ap_refused_assoc(r, A, 53, t);
    ap_refused_assoc(r, A, 0, t + 200);
    CHECK_EQ(due(r, t + 200, 1700), NEVER);
    ap_refused_again(r, A, t + 1900);
    CHECK_EQ(due(r, t + 1900, 6700), NEVER);
    ap_refused_assoc(r, A, 0, t + 8600);
    return due(r, t + 8600, 50000);
}

TEST(an_sos_client) {
    ap_refused_t r = {0};
    CHECK_EQ(sos(&r, 1000), AP_REFUSED_LOGIN_MS);
}

TEST(the_clock_wraps) {
    for (uint32_t before = 0; before < 15000; before += 100) {
        ap_refused_t r = {0};
        CHECK_EQ(sos(&r, 0u - before), AP_REFUSED_LOGIN_MS);
    }
}

TEST(one_that_logs_in_right_after_the_refusal) {
    ap_refused_t r = {0};
    ap_refused_assoc(&r, A, 53, 1000);
    ap_refused_assoc(&r, A, 0, 1700);
    CHECK_EQ(due(&r, 1700, 60000), AP_REFUSED_LOGIN_MS);
}

TEST(nobody_else) {
    ap_refused_t r = {0};
    ap_refused_assoc(&r, A, 0, 1000);       // a usual login
    CHECK_EQ(due(&r, 1000, 10000), NEVER);
    ap_refused_again(&r, A, 11000);         // after a restart of the network, with WPA2
    ap_refused_assoc(&r, A, 0, 12000);
    CHECK_EQ(due(&r, 12000, 10000), NEVER);
    ap_refused_assoc(&r, A, 30, 23000);     // refused for another reason
    ap_refused_assoc(&r, A, 0, 24000);
    CHECK_EQ(due(&r, 24000, 10000), NEVER);
    ap_refused_assoc(&r, B, 53, 35000);     // somebody else was refused
    ap_refused_assoc(&r, A, 0, 36000);
    CHECK_EQ(due(&r, 36000, 10000), NEVER);
}

TEST(a_refusal_of_long_ago) {
    ap_refused_t r = {0};
    ap_refused_assoc(&r, A, 53, 1000);
    ap_refused_assoc(&r, A, 0, 1000 + AP_REFUSED_MS);
    CHECK_EQ(due(&r, 1000 + AP_REFUSED_MS, 10000), NEVER);
}

// One that comes with its old key each time it is sent away.
TEST(not_in_circles) {
    ap_refused_t r = {0};
    unsigned n = 0;
    for (uint32_t t = 0; t < 180000; t += 5000) {
        ap_refused_assoc(&r, A, 53, t);
        ap_refused_assoc(&r, A, 0, t + 200);
        n += due(&r, t + 200, 4800) != NEVER;
    }
    CHECK_EQ(n, 3);
}

TEST(more_than_fit) {
    ap_refused_t r = {0};
    uint8_t m[6];
    unsigned n = 0;
    memcpy(m, A, 6);
    for (unsigned i = 0; i <= AP_REFUSED_N; i++) {
        m[5] = (uint8_t)i;
        ap_refused_assoc(&r, m, 53, 1000 + i);
    }
    for (unsigned i = 0; i <= AP_REFUSED_N; i++) {
        m[5] = (uint8_t)i;
        ap_refused_assoc(&r, m, 0, 2000);
    }
    while (ap_refused_due(&r, m, 2000 + AP_REFUSED_LOGIN_MS)) {
        CHECK(m[5] != 0);                   // the oldest lost its place
        n++;
    }
    CHECK_EQ(n, AP_REFUSED_N);
}

TEST_MAIN(RUN(an_sos_client); RUN(the_clock_wraps); RUN(one_that_logs_in_right_after_the_refusal);
          RUN(nobody_else); RUN(a_refusal_of_long_ago); RUN(not_in_circles); RUN(more_than_fit);)
