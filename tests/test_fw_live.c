// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/fw_live.c: the filter's rules in use, and changes on trial.

#include <string.h>

#include "test.h"

#include "net/fw_live.h"

#define S 1000000ull

static const net_who_t console = {.console = true};
static const net_who_t me = {.from = 0xc0a80109, .interface = FW_WIFI, .since_us = 5 * S};

static settings_network_t flash;           // what is saved
static int saves;
static const char *broken;
static const char *save(const fw_set_t *s) {
    if (broken)
        return broken;
    fw_live_put(s, &flash);
    saves++;
    return NULL;
}
static const char *why;
#define CHANGE(s, who, at) fw_live_change(s, who, at, save, &why)
#define KEEP(who, at) fw_live_keep(who, at, save)

// A trial's end, as fw_cmd.c does it.
static bool back(uint64_t now) {
    return fw_live_over(now) && fw_live_load(&flash);
}

static fw_set_t with(const char *rule) {
    fw_set_t s = *fw_live();
    CHECK(!fw_rule_parse(&s.rule[s.rules++], rule));
    return s;
}

static void back_to_defaults(void) {
    fw_set_t s = fw_live_defaults();
    back(~0ull / 2);
    CHECK_EQ(CHANGE(&s, &console, 0), FW_LIVE_DONE);
}

TEST(defaults) {
    CHECK(!fw_live()->open[FW_WIFI] && !fw_live()->open[FW_WG]);    // before anything is read
    CHECK(fw_live_load(&flash));                                    // never saved
    CHECK_EQ(fw_live()->rules, 0);
    CHECK(fw_live()->open[FW_WIFI] && fw_live()->open[FW_WG]);
    CHECK_EQ(fw_live_left(0), 0);
    CHECK(!back(0));
    CHECK(KEEP(&console, 0));               // nothing to keep
}

TEST(changes_that_stay) {
    back_to_defaults();
    fw_set_t s = with("drop http");
    CHECK_EQ(CHANGE(&s, &me, 10 * S), FW_LIVE_DONE);
    s = with("drop ssh from 10.0.0.0/8");           // others'
    CHECK_EQ(CHANGE(&s, &me, 11 * S), FW_LIVE_DONE);
    s = with("drop ssh on wg");
    CHECK_EQ(CHANGE(&s, &me, 12 * S), FW_LIVE_DONE);
    CHECK_EQ(fw_live()->rules, 3);
    CHECK(!back(1000 * S));
    CHECK_EQ(fw_live()->rules, 3);
    s = with("drop any");                           // the console is never filtered
    CHECK_EQ(CHANGE(&s, &console, 13 * S), FW_LIVE_DONE);
    CHECK(!back(1000 * S));
}

TEST(goes_back) {
    static const char *const rules[] = {"drop ssh", "reject tcp 22", "drop any from 192.168.1.0/24",
                                        "reject tcp on wifi"};
    for (unsigned i = 0; i < 4; i++) {
        back_to_defaults();
        fw_set_t s = with(rules[i]);
        CHECK_EQ(CHANGE(&s, &me, 100 * S), FW_LIVE_TRIAL);
        CHECK_EQ(fw_live()->rules, 1);              // in use at once
        CHECK_EQ(fw_live_left(101 * S), 59 * S);
        CHECK(!back(160 * S - 1));
        CHECK_EQ(fw_live()->rules, 1);
        CHECK(back(160 * S));
        CHECK_EQ(fw_live()->rules, 0);
        CHECK(!back(161 * S));              // told once
    }
    back_to_defaults();
    fw_set_t s = *fw_live();
    s.open[FW_WIFI] = false;                        // a policy does it too
    CHECK_EQ(CHANGE(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK(back(200 * S));
    CHECK(fw_live()->open[FW_WIFI]);
}

TEST(one_at_a_time) {
    back_to_defaults();
    fw_set_t s = with("drop ssh"), other = with("allow ping");
    CHECK_EQ(CHANGE(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK_EQ(CHANGE(&other, &console, 110 * S), FW_LIVE_BUSY);
    CHECK_EQ(fw_live()->rule[0].verdict, FW_DROP);
    CHECK(back(160 * S));
    CHECK_EQ(fw_live()->rules, 0);
}

TEST(who_may_keep) {
    net_who_t later = me;
    back_to_defaults();
    fw_set_t s = with("drop ssh");
    CHECK_EQ(CHANGE(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK(KEEP(&me, 110 * S));              // the one that made it proves nothing
    later.since_us = 100 * S;
    CHECK(KEEP(&later, 110 * S));
    later.since_us = 105 * S;
    CHECK(!KEEP(&later, 110 * S));
    CHECK_EQ(fw_live_left(110 * S), 0);
    CHECK(!back(300 * S));
    CHECK_EQ(fw_live()->rules, 1);
    back_to_defaults();
    s = with("drop ssh");
    CHECK_EQ(CHANGE(&s, &me, 400 * S), FW_LIVE_TRIAL);
    CHECK(!KEEP(&console, 410 * S));
    CHECK_EQ(fw_live()->rules, 1);
    back_to_defaults();
    s = with("drop ssh");
    CHECK_EQ(CHANGE(&s, &me, 500 * S), FW_LIVE_TRIAL);
    CHECK(KEEP(&console, 560 * S));         // too late, if the main loop was too
    CHECK(back(560 * S));
    CHECK_EQ(fw_live()->rules, 0);
}

// What a restart finds: the last rules that are there to stay, never those on trial.
TEST(after_a_restart) {
    back_to_defaults();
    CHECK(!flash.rules && !flash.policies);
    fw_set_t s = with("drop http from 10.0.0.0/8 on wg");
    s.open[FW_WG] = false;
    CHECK_EQ(CHANGE(&s, &me, 10 * S), FW_LIVE_DONE);
    CHECK(flash.rules == 1 && flash.policies == 1);
    s = with("allow ping");
    CHECK_EQ(CHANGE(&s, &me, 10 * S), FW_LIVE_DONE);
    fw_set_t kept = *fw_live();
    int n = saves;
    s = with("drop ssh");
    s.open[FW_WIFI] = false;
    CHECK_EQ(CHANGE(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK_EQ(saves, n);
    CHECK(fw_live_load(&flash));                    // the power went
    CHECK_EQ(fw_live_left(101 * S), 0);
    CHECK(fw_live()->rules == 2 && !memcmp(fw_live()->rule, kept.rule, 2 * sizeof(kept.rule[0])));
    CHECK(fw_live()->open[FW_WIFI] && !fw_live()->open[FW_WG]);
    CHECK(fw_live()->ssh_port == FW_SSH_PORT && fw_live()->http_port == FW_HTTP_PORT);
    s = with("drop ssh");
    s.open[FW_WIFI] = false;
    CHECK_EQ(CHANGE(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK(!KEEP(&console, 101 * S));
    CHECK_EQ(saves, n + 1);
    CHECK(fw_live_load(&flash));
    CHECK(fw_live()->rules == 3 && !fw_live()->open[FW_WIFI]);
    back_to_defaults();
    CHECK(!flash.rules && !flash.policies && !flash.rule[0][8]);    // nothing old left behind
}

// A policy root chose is saved also when it is the default.
TEST(a_chosen_policy) {
    back_to_defaults();
    fw_set_t s = *fw_live();
    s.chosen[FW_WG] = true;
    CHECK_EQ(CHANGE(&s, &me, 10 * S), FW_LIVE_DONE);
    CHECK(flash.policies == 1 && flash.policy[0][0] == FW_WG && flash.policy[0][1] == 1);
    CHECK(fw_live_load(&flash));
    CHECK(fw_live()->open[FW_WG] && fw_live()->chosen[FW_WG] && !fw_live()->chosen[FW_WIFI]);
}

TEST(not_saved) {
    back_to_defaults();
    broken = "no";
    fw_set_t s = with("drop http");
    CHECK_EQ(CHANGE(&s, &me, 10 * S), FW_LIVE_NOT_SAVED);
    CHECK(why == broken && !fw_live()->rules);
    s = with("drop ssh");
    CHECK_EQ(CHANGE(&s, &me, 100 * S), FW_LIVE_TRIAL);
    CHECK(KEEP(&console, 110 * S) == broken);
    CHECK_EQ(fw_live_left(110 * S), 50 * S);        // the trial goes on
    broken = NULL;
    CHECK(back(160 * S));
    CHECK(!fw_live()->rules && !flash.rules);
}

// Not read, or not understood: closed, without a rule that might open something.
TEST(closed) {
    settings_network_t net = {.rules = 2, .policies = 1, .policy = {{FW_WIFI, 1}}};
    fw_rule_t r;
    CHECK(!fw_rule_parse(&r, "allow any"));
    fw_rule_save(&r, net.rule[0]);
    fw_rule_save(&r, net.rule[1]);
    CHECK(fw_live_load(&net));
    for (int i = 0; i < 4; i++) {
        settings_network_t bad = net;
        if (i == 1)
            bad.rule[1][0] = 99;
        if (i == 2)
            bad.policy[0][0] = FW_INTERFACES;
        if (i == 3)
            bad.rules = FW_RULES + 1;
        CHECK(!fw_live_load(i ? &bad : NULL));
        CHECK(!fw_live()->rules && !fw_live()->open[FW_WIFI] && !fw_live()->open[FW_WG]);
        CHECK(!fw_live_lets_in(fw_live(), &me) && fw_live_lets_in(fw_live(), &console));
    }
    net.policy[0][1] = 0;
    CHECK(fw_live_load(&net) && !fw_live()->open[FW_WIFI] && fw_live()->open[FW_WG]);
    fw_live_forget();
    CHECK(fw_live()->open[FW_WIFI] && !fw_live()->rules);
}

TEST_MAIN(RUN(defaults); RUN(changes_that_stay); RUN(goes_back); RUN(one_at_a_time);
          RUN(who_may_keep);
          RUN(after_a_restart); RUN(a_chosen_policy); RUN(not_saved); RUN(closed);)
