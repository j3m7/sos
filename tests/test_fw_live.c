// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/fw_live.c: the filter's rules in use, and changes on trial.

#include "test.h"

#include "net/fw_live.h"

#define S 1000000ull

static const fw_who_t console = {.console = true};
static const fw_who_t me = {.from = 0xc0a80109, .interface = FW_WIFI, .since_us = 5 * S};

static fw_set_t with(const char *rule) {
    fw_set_t s = *fw_live();
    CHECK(!fw_rule_parse(&s.rule[s.rules++], rule));
    return s;
}

static void back_to_defaults(void) {
    fw_set_t s = fw_live_defaults();
    fw_live_poll(~0ull / 2);
    CHECK_EQ(fw_live_change(&s, &console, 0), FW_LIVE_DONE);
}

TEST(defaults) {
    CHECK_EQ(fw_live()->rules, 0);
    CHECK(fw_live()->open[FW_WIFI] && fw_live()->open[FW_WG]);
    CHECK_EQ(fw_live_left(0), 0);
    CHECK(!fw_live_poll(0));
    CHECK(fw_live_keep(&console, 0));               // nothing to keep
}

TEST(changes_that_stay) {
    back_to_defaults();
    fw_set_t s = with("drop http");
    CHECK_EQ(fw_live_change(&s, &me, 10 * S), FW_LIVE_DONE);
    s = with("drop ssh from 10.0.0.0/8");           // others'
    CHECK_EQ(fw_live_change(&s, &me, 11 * S), FW_LIVE_DONE);
    s = with("drop ssh on wg");
    CHECK_EQ(fw_live_change(&s, &me, 12 * S), FW_LIVE_DONE);
    CHECK_EQ(fw_live()->rules, 3);
    CHECK(!fw_live_poll(1000 * S));
    CHECK_EQ(fw_live()->rules, 3);
    s = with("drop any");                           // the console is never filtered
    CHECK_EQ(fw_live_change(&s, &console, 13 * S), FW_LIVE_DONE);
    CHECK(!fw_live_poll(1000 * S));
}

TEST(goes_back) {
    static const char *const rules[] = {"drop ssh", "reject tcp 22", "drop any from 192.168.1.0/24",
                                        "reject tcp on wifi"};
    for (unsigned i = 0; i < 4; i++) {
        back_to_defaults();
        fw_set_t s = with(rules[i]);
        CHECK_EQ(fw_live_change(&s, &me, 100 * S), FW_LIVE_TRIAL);
        CHECK_EQ(fw_live()->rules, 1);              // in use at once
        CHECK_EQ(fw_live_left(101 * S), 59 * S);
        CHECK(!fw_live_poll(160 * S - 1));
        CHECK_EQ(fw_live()->rules, 1);
        CHECK(fw_live_poll(160 * S));
        CHECK_EQ(fw_live()->rules, 0);
        CHECK(!fw_live_poll(161 * S));              // told once
    }
    back_to_defaults();
    fw_set_t s = *fw_live();
    s.open[FW_WIFI] = false;                        // a policy does it too
    CHECK_EQ(fw_live_change(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK(fw_live_poll(200 * S));
    CHECK(fw_live()->open[FW_WIFI]);
}

TEST(one_at_a_time) {
    back_to_defaults();
    fw_set_t s = with("drop ssh"), other = with("allow ping");
    CHECK_EQ(fw_live_change(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK_EQ(fw_live_change(&other, &console, 110 * S), FW_LIVE_BUSY);
    CHECK_EQ(fw_live()->rule[0].verdict, FW_DROP);
    CHECK(fw_live_poll(160 * S));
    CHECK_EQ(fw_live()->rules, 0);
}

TEST(who_may_keep) {
    fw_who_t later = me;
    back_to_defaults();
    fw_set_t s = with("drop ssh");
    CHECK_EQ(fw_live_change(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK(fw_live_keep(&me, 110 * S));              // the one that made it proves nothing
    later.since_us = 100 * S;
    CHECK(fw_live_keep(&later, 110 * S));
    later.since_us = 105 * S;
    CHECK(!fw_live_keep(&later, 110 * S));
    CHECK_EQ(fw_live_left(110 * S), 0);
    CHECK(!fw_live_poll(300 * S));
    CHECK_EQ(fw_live()->rules, 1);
    back_to_defaults();
    s = with("drop ssh");
    CHECK_EQ(fw_live_change(&s, &me, 400 * S), FW_LIVE_TRIAL);
    CHECK(!fw_live_keep(&console, 410 * S));
    CHECK_EQ(fw_live()->rules, 1);
    back_to_defaults();
    s = with("drop ssh");
    CHECK_EQ(fw_live_change(&s, &me, 500 * S), FW_LIVE_TRIAL);
    CHECK(fw_live_keep(&console, 560 * S));         // too late, if the main loop was too
    CHECK(fw_live_poll(560 * S));
    CHECK_EQ(fw_live()->rules, 0);
}

TEST_MAIN(RUN(defaults); RUN(changes_that_stay); RUN(goes_back); RUN(one_at_a_time);
          RUN(who_may_keep);)
