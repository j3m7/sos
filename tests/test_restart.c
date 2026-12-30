// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/restart.c: a restart that a command asked for comes after the SSH sessions
// have closed, or after RESTART_CLOSE_US if a client doesn't, with the watchdog fed meanwhile.
#include "core/restart.h"

#include <stdint.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/wdog.h"
#include "ssh/sshd.h"
#include "test.h"

static uint64_t now, fed_at, longest_unfed, restarted_at;
static uint64_t closed_at;              // when the last client has closed
static unsigned ended, restarts, others;
static bool pending_in_it;

uint64_t time_us_64(void) { return now; }
void sleep_ms(uint32_t ms) { now += ms * 1000u; }
void wdog_feed(void) {
    if (now - fed_at > longest_unfed)
        longest_unfed = now - fed_at;
    fed_at = now;
}
void sshd_end_all(const char *why) {
    CHECK(!strcmp(why, "the board is restarting"));
    CHECK_EQ(restarts, 0);
    ended++;
}
bool sshd_ending(void) {
    CHECK_EQ(ended, 1);
    return now < closed_at;
}

static unsigned tunnel_polls;
static void tunnel(void) { tunnel_polls++; }

static void restart(void) {             // one that fails, or it would not return
    restarts++;
    restarted_at = now;
    pending_in_it = restart_pending();
}
static void other(void) { others++; }

static void start(uint64_t close_us) {
    now = fed_at = 1000000;
    closed_at = now + close_us;
    longest_unfed = restarted_at = 0;
    ended = restarts = others = tunnel_polls = 0;
}

TEST(nothing_happens_unasked) {
    start(0);
    restart_poll(tunnel);
    CHECK(!restart_pending());
    CHECK_EQ(ended, 0);
    CHECK_EQ(now, 1000000);
}

TEST(it_waits_for_the_clients_and_no_longer) {
    start(200000);
    restart_request(restart);
    CHECK(restart_pending());
    CHECK_EQ(restarts, 0);              // not inside the command
    restart_poll(tunnel);
    CHECK_EQ(ended, 1);
    CHECK_EQ(restarts, 1);
    CHECK(tunnel_polls > 10);
    CHECK(restarted_at >= closed_at && restarted_at < closed_at + 20000);
}

TEST(with_no_session_it_is_at_once) {
    start(0);
    restart_request(restart);
    restart_poll(NULL);
    CHECK_EQ(restarts, 1);
    CHECK_EQ(restarted_at, 1000000);
}

TEST(a_client_that_does_not_close_does_not_stop_it) {
    start(3600000000u);
    restart_request(restart);
    restart_poll(tunnel);
    CHECK_EQ(restarts, 1);
    CHECK(restarted_at >= 1000000 + RESTART_CLOSE_US);
    CHECK(restarted_at < 1000000 + RESTART_CLOSE_US + 20000);
    CHECK(longest_unfed < 100000);
}

TEST(the_first_one_asked_for_is_done_and_a_failed_one_is_over) {
    start(0);
    restart_request(restart);
    restart_request(other);
    restart_poll(tunnel);
    CHECK_EQ(restarts, 1);
    CHECK_EQ(others, 0);
    CHECK(pending_in_it);
    CHECK(!restart_pending());          // the command's job sees that it failed
    restart_poll(tunnel);
    CHECK_EQ(restarts, 1);
    restart_request(other);             // and it can be asked for again
    ended = restarts = 0;
    restart_poll(tunnel);
    CHECK_EQ(others, 1);
}

TEST_MAIN(
    RUN(nothing_happens_unasked);
    RUN(it_waits_for_the_clients_and_no_longer);
    RUN(with_no_session_it_is_at_once);
    RUN(a_client_that_does_not_close_does_not_stop_it);
    RUN(the_first_one_asked_for_is_done_and_a_failed_one_is_over);
)
