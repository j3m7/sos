// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/pwrbtn.c: when a press of the shutdown button counts, and what
// it and the LED do then.
#include "core/pwrbtn.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "core/poweroff.h"
#include "test.h"

// Readings every `every` ms for `ms`, all `down`; returns how many said "held", and the time of the
// last one in *at.
static unsigned run(pwrbtn_hold_t *h, uint32_t *now, bool down, uint32_t ms, uint32_t every,
                    uint32_t *at) {
    unsigned n = 0;
    for (uint32_t end = *now + ms; *now != end; *now += every)
        if (pwrbtn_hold(h, down, *now)) {
            n++;
            if (at)
                *at = *now;
        }
    return n;
}

TEST(a_hold_counts_once_at_three_seconds) {
    pwrbtn_hold_t h = {0};
    uint32_t now = 1000, at = 0;
    CHECK_EQ(run(&h, &now, false, 200, 100, NULL), 0);
    uint32_t start = now;
    CHECK_EQ(run(&h, &now, true, 20000, 100, &at), 1);
    CHECK_EQ(at - start, PWRBTN_HOLD_MS);
    CHECK_EQ(run(&h, &now, false, 100, 100, NULL), 0);     // up, and a second hold counts again
    CHECK_EQ(run(&h, &now, true, 4000, 100, NULL), 1);
}

TEST(shorter_presses_dont_count_or_add_up) {
    pwrbtn_hold_t h = {0};
    uint32_t now = 0;
    run(&h, &now, false, 100, 100, NULL);
    for (int i = 0; i < 5; i++) {
        CHECK_EQ(run(&h, &now, true, 2900, 100, NULL), 0);
        CHECK_EQ(run(&h, &now, false, 100, 100, NULL), 0);
    }
}

TEST(a_button_down_since_boot_counts_only_after_it_was_up) {
    pwrbtn_hold_t h = {0};
    uint32_t now = 5000;
    CHECK_EQ(run(&h, &now, true, 60000, 100, NULL), 0);
    CHECK_EQ(run(&h, &now, false, 100, 100, NULL), 0);
    CHECK_EQ(run(&h, &now, true, 4000, 100, NULL), 1);
}

// A long pass of the main loop: two presses with a gap nobody saw are not one hold.
TEST(readings_too_far_apart_start_the_hold_again) {
    pwrbtn_hold_t h = {0};
    CHECK(!pwrbtn_hold(&h, false, 0));
    CHECK(!pwrbtn_hold(&h, true, 100));
    CHECK(!pwrbtn_hold(&h, true, 4000));
    uint32_t now = 4100, at = 0;
    CHECK_EQ(run(&h, &now, true, 5000, 100, &at), 1);
    CHECK_EQ(at, 4000 + PWRBTN_HOLD_MS);
    // At the limit it is still one press.
    h = (pwrbtn_hold_t){0};
    now = 0;
    run(&h, &now, false, 500, 500, NULL);
    CHECK_EQ(run(&h, &now, true, 3500, PWRBTN_GAP_MS, NULL), 1);
}

TEST(the_clock_may_wrap) {
    pwrbtn_hold_t h = {0};
    uint32_t now = (uint32_t)-1500, at = 0;
    run(&h, &now, false, 100, 100, NULL);
    uint32_t start = now;
    CHECK_EQ(run(&h, &now, true, 5000, 100, &at), 1);
    CHECK_EQ((uint32_t)(at - start), PWRBTN_HOLD_MS);
}

// --- the shutdown: core/poweroff.c's steps are stubs here ---

static struct {
    bool busy;                          // another one is under way
    unsigned begun, stepped;
    poweroff_state_t next;
    char logged[1024];
} p;

unsigned poweroff_begin(bool halt, uint64_t now_us) {
    (void)now_us;
    CHECK(halt);
    p.begun++;
    return p.busy ? 0 : 7;
}
static bool damaged;
const char *poweroff_warning(void) { return damaged ? "the firmware is damaged" : NULL; }
poweroff_state_t poweroff_step(unsigned id, uint64_t now_us, char *text, size_t len) {
    (void)now_us;
    CHECK_EQ(id, 7);
    p.stepped++;
    snprintf(text, len, "%s", p.next == POWEROFF_REFUSED ? "refused: why" :
                              p.next == POWEROFF_READY_LOST ? "lost some" : "");
    return p.next;
}
void log_msg(int pri, const char *fmt, ...) {
    (void)pri;
    size_t n = strlen(p.logged);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p.logged + n, sizeof(p.logged) - n, fmt, ap);
    va_end(ap);
}

static pwrbtn_t b;
static uint64_t us;
static bool trial;

// A button that was up, then held until the LED goes on; its first pass only lights the LED.
static void hold(void) {
    b = (pwrbtn_t){0};
    memset(&p, 0, sizeof(p));
    trial = damaged = false;
    us = 5000000;
    bool on;
    CHECK_EQ(pwrbtn_step(&b, false, trial, us), PWRBTN_SLEEP);
    for (int i = 0; i < 30; i++) {
        us += 100000;
        CHECK_EQ(pwrbtn_step(&b, true, trial, us), PWRBTN_SLEEP);
        CHECK(!pwrbtn_shows(&b, &on));
    }
    us += 100000;
    CHECK_EQ(pwrbtn_step(&b, true, trial, us), PWRBTN_AGAIN);
    CHECK(pwrbtn_shows(&b, &on) && on);
    CHECK_EQ(p.begun, 0);
}

// How long the LED now stays `want`, in ms, the button still held.
static unsigned led_ms(bool want) {
    bool on;
    uint64_t t0 = us;
    while (pwrbtn_shows(&b, &on) && on == want && us - t0 < 60000000) {
        us += 50000;
        CHECK(pwrbtn_step(&b, true, trial, us) != PWRBTN_HALT);
    }
    return (unsigned)((us - t0) / 1000);
}

static void shows_a_refusal(void) {
    unsigned lit = led_ms(true), dark = led_ms(false);
    bool on;
    CHECK(lit >= PWRBTN_LIT_MS && lit <= PWRBTN_LIT_MS + 100);
    CHECK(dark >= PWRBTN_DARK_MS && dark <= PWRBTN_DARK_MS + 100);
    CHECK(!pwrbtn_shows(&b, &on));
}

TEST(it_waits_with_the_led_on_then_halts) {
    hold();
    p.next = POWEROFF_WAITING;
    bool on;
    CHECK_EQ(pwrbtn_step(&b, false, trial, us), PWRBTN_AGAIN);
    for (int i = 0; i < 50; i++) {
        us += 100000;
        CHECK_EQ(pwrbtn_step(&b, false, trial, us), PWRBTN_SLEEP);
        CHECK(pwrbtn_shows(&b, &on) && on);
    }
    p.next = POWEROFF_READY;
    CHECK_EQ(pwrbtn_step(&b, false, trial, us), PWRBTN_HALT);
    CHECK(strstr(p.logged, "from the shutdown button") != NULL);
}

TEST(lost_writes_are_said_before_it_halts) {
    hold();
    p.next = POWEROFF_READY_LOST;
    pwrbtn_step(&b, true, trial, us);
    CHECK_EQ(pwrbtn_step(&b, true, trial, us), PWRBTN_HALT);
    CHECK(strstr(p.logged, "shutdown button: lost some") != NULL);
}

TEST(every_refusal_shows_on_the_led_and_in_the_log) {
    hold();
    p.next = POWEROFF_REFUSED;                  // a card job, at once
    shows_a_refusal();
    CHECK(strstr(p.logged, "shutdown button: refused: why") != NULL);
    hold();
    p.busy = true;
    shows_a_refusal();
    CHECK_EQ(p.stepped, 0);
    hold();
    trial = true;
    shows_a_refusal();
    CHECK_EQ(p.begun, 0);
    CHECK(strstr(p.logged, "on trial") != NULL);
}

// Damaged firmware is on trial for good: the log has the warning, and it shuts down.
TEST(damaged_firmware_is_warned_of_not_refused) {
    hold();
    trial = damaged = true;
    p.next = POWEROFF_READY;
    CHECK_EQ(pwrbtn_step(&b, true, trial, us), PWRBTN_AGAIN);
    CHECK_EQ(pwrbtn_step(&b, true, trial, us), PWRBTN_HALT);
    CHECK_EQ(p.begun, 1);
    CHECK(strstr(p.logged, "shutdown button: the firmware is damaged") != NULL);
    CHECK(strstr(p.logged, "refused") == NULL);
    damaged = false;
}

TEST(after_a_refusal_it_takes_a_new_press) {
    hold();
    p.next = POWEROFF_REFUSED;
    shows_a_refusal();
    for (int i = 0; i < 100; i++, us += 100000)         // never let go: no second try
        CHECK_EQ(pwrbtn_step(&b, true, trial, us), PWRBTN_SLEEP);
    CHECK_EQ(p.begun, 1);
    pwrbtn_step(&b, false, trial, us);
    p.next = POWEROFF_READY;
    bool halted = false;
    for (int i = 0; i < 40 && !halted; i++, us += 100000)
        halted = pwrbtn_step(&b, true, trial, us) == PWRBTN_HALT;
    CHECK(halted);
}

TEST_MAIN(
    RUN(it_waits_with_the_led_on_then_halts);
    RUN(lost_writes_are_said_before_it_halts);
    RUN(every_refusal_shows_on_the_led_and_in_the_log);
    RUN(damaged_firmware_is_warned_of_not_refused);
    RUN(after_a_refusal_it_takes_a_new_press);
    RUN(a_hold_counts_once_at_three_seconds);
    RUN(shorter_presses_dont_count_or_add_up);
    RUN(a_button_down_since_boot_counts_only_after_it_was_up);
    RUN(readings_too_far_apart_start_the_hold_again);
    RUN(the_clock_may_wrap);
)
