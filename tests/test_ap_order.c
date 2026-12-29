// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/ap_order.h: when the board's own network starts beside a joined one, with a clock and a station
// of the test's own.

#include "test.h"

#include "net/ap_order.h"

// The station from a start on: joining until `join_ms` (0: never), its first round over at `round_ms`
// (0: never), then looking again for 5 s of every 20.
typedef struct {
    uint32_t join_ms, round_ms;
    bool alone, none;                       // `join off`; no saved networks
} story_t;

static ap_station_t at(const story_t *s, uint32_t ms) {
    ap_station_t is = {.networks = !s->alone && !s->none};
    if (!is.networks)
        return is;
    is.joined = s->join_ms && ms >= s->join_ms;
    is.round_failed = !is.joined && s->round_ms && ms >= s->round_ms;
    is.busy = !is.joined && !(is.round_failed && (ms - s->round_ms) % 20000 < 15000);
    return is;
}

static ap_order_t started(const story_t *s, uint32_t *ms) {
    for (*ms = 0; *ms < 300000; *ms += 100) {
        ap_station_t is = at(s, *ms);
        ap_order_t o = ap_order(&is, s->alone, *ms);
        CHECK(!is.busy || o == AP_ORDER_WAIT);
        CHECK(o != AP_ORDER_JOINED_CHANNEL || is.joined);
        if (o != AP_ORDER_WAIT)
            return o;
    }
    return AP_ORDER_WAIT;
}

TEST(starts) {
    static const struct { story_t s; ap_order_t how; uint32_t ms; } is[] = {
        {{.join_ms = 5000}, AP_ORDER_JOINED_CHANNEL, 5000},             // in time
        {{.round_ms = 12000}, AP_ORDER_OWN_CHANNEL, 12000},             // none in reach
        {{.join_ms = 70000}, AP_ORDER_JOINED_CHANNEL, 70000},           // late, and at it all the time
        {{.join_ms = 90000, .round_ms = 12000}, AP_ORDER_OWN_CHANNEL, 12000},
        {{.alone = true}, AP_ORDER_OWN_CHANNEL, 0},
        {{.none = true}, AP_ORDER_OWN_CHANNEL, 0},
        {{0}, AP_ORDER_WAIT, 300000},                                   // a join that never ends
    };
    for (unsigned i = 0; i < sizeof(is) / sizeof(is[0]); i++) {
        uint32_t ms;
        CHECK_EQ(started(&is[i].s, &ms), is[i].how);
        CHECK_EQ(ms, is[i].ms);
    }
}

// Idle between two tries before the first round is over: only after a while.
TEST(between_two_tries) {
    ap_station_t s = {.networks = true};
    CHECK_EQ(ap_order(&s, false, AP_ORDER_FIRST_MS - 1), AP_ORDER_WAIT);
    CHECK_EQ(ap_order(&s, false, AP_ORDER_FIRST_MS), AP_ORDER_OWN_CHANNEL);
    s.busy = true;
    CHECK_EQ(ap_order(&s, false, UINT32_MAX), AP_ORDER_WAIT);
}

// One saved network that isn't there: tries of 30 s and a second between them, as wifi.c does.
TEST(one_that_is_not_there) {
    uint32_t ms = 0;
    ap_station_t s = {.networks = true, .busy = true};
    for (; ms < 200000 && ap_order(&s, false, ms) == AP_ORDER_WAIT; ms += 100)
        s.busy = ms % 31000 < 30000;
    CHECK(ms > 30000 && ms < 31000);
}

TEST(scans) {
    ap_station_t s = {.joined = true, .networks = true, .scanning = true};
    CHECK_EQ(ap_order(&s, false, 0), AP_ORDER_WAIT);
    CHECK_EQ(ap_order(&s, false, AP_ORDER_SCAN_MS - 1), AP_ORDER_WAIT);
    CHECK_EQ(ap_order(&s, false, AP_ORDER_SCAN_MS), AP_ORDER_JOINED_CHANNEL);    // one that never was
    s = (ap_station_t){.scanning = true};
    CHECK_EQ(ap_order(&s, true, 0), AP_ORDER_WAIT);
}

TEST_MAIN(RUN(starts); RUN(between_two_tries); RUN(one_that_is_not_there); RUN(scans);)
