// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/sudocheck.c over the real count (src/core/failcount.c) on a fake sector: when an answer
// to `sudo` is checked, and how wrong ones are counted. The check itself is a stand-in that takes
// three steps.

#include <stdlib.h>
#include <string.h>

#include "core/failcount.h"
#include "core/failflash.h"
#include "core/settings.h"
#include "core/sudocheck.h"
#include "test.h"

static uint64_t now_us;
uint64_t time_us_64(void);
uint64_t time_us_64(void) { return now_us; }

static uint8_t flash[FAILCOUNT_SECTOR];
static bool flash_works, sector_usable;
static const uint8_t *f_read(void *ctx) { (void)ctx; return flash; }
static bool f_program(void *ctx, unsigned page, const uint8_t *data) {
    (void)ctx;
    for (unsigned i = 0; flash_works && i < FAILCOUNT_PAGE; i++)
        flash[page * FAILCOUNT_PAGE + i] &= data[i];
    return flash_works;
}
static bool f_erase(void *ctx) {
    (void)ctx;
    if (flash_works)
        memset(flash, 0xff, sizeof(flash));
    return flash_works;
}
static const failcount_store_t store = { NULL, f_read, f_program, f_erase };
bool failflash_usable(void) { return sector_usable; }
unsigned failflash_sudo_count(void) { return failcount_sudo_get(); }
bool failflash_sudo_attempt(void) { return failcount_sudo_attempt(); }
void failflash_sudo_clear(void) { failcount_sudo_clear(); }

struct settings_check { int left; bool right; };
static bool has_password, memory;
static int checks;                      // allocated now
static unsigned counted_at_start;       // the count when the check first said anything
bool settings_console_has_password(void) { return has_password; }
bool settings_console_password_unknown(void) { return false; }
static uint64_t password_id = 77;
uint64_t settings_console_password_id(void) { return password_id; }
settings_check_t *settings_check_new(const char *password) {
    settings_check_t *c = memory ? malloc(sizeof(*c)) : NULL;
    if (c) {
        *c = (settings_check_t){ 3, !strcmp(password, "right") };
        checks++;
    }
    return c;
}
int settings_check_step(settings_check_t *c) {
    counted_at_start = failcount_sudo_get();
    return --c->left ? 0 : c->right ? 1 : -1;
}
void settings_check_free(settings_check_t *c) {
    checks -= c != NULL;
    free(c);
}

static char why[SUDOCHECK_WHY_MAX];
static bool refused_for(const char *text) {
    const char *no = sudocheck_refused(why);
    return no && strstr(no, text);
}
static void later(unsigned ms) { now_us += ms * 1000ull; }

// Every test starts with nothing under way and a wait that is over.
static void fresh(void) {
    sudocheck_abort();
    memset(flash, 0xff, sizeof(flash));
    flash_works = sector_usable = has_password = memory = true;
    failcount_init(&store);
    later(60000);
}
static int answer(const char *text) {
    if (sudocheck_begin(text, why))
        return 0;
    int r;
    while (!(r = sudocheck_step()))
        ;
    return r;
}

TEST(a_right_answer_clears_the_count) {
    fresh();
    CHECK(!sudocheck_refused(why));
    CHECK_EQ(answer("wrong"), -1);
    CHECK_EQ(failcount_sudo_get(), 1);
    later(1000);
    CHECK_EQ(answer("right"), 1);
    CHECK_EQ(counted_at_start, 2);                  // counted before it was known
    CHECK_EQ(failcount_sudo_get(), 0);
    CHECK_EQ(answer("right"), 1);                   // and nothing to wait for
    CHECK_EQ(checks, 0);
    CHECK_EQ(sudocheck_step(), -1);                 // none under way is never a right one
}

TEST(a_wrong_answer_makes_the_board_wait) {
    fresh();
    static const unsigned wait_s[] = {1, 2, 4, 8, 16, 30, 30};
    for (unsigned i = 0; i < sizeof(wait_s) / sizeof(wait_s[0]); i++) {
        CHECK_EQ(answer("wrong"), -1);
        later(wait_s[i] * 1000 - 1);
        CHECK(refused_for("try again in 1 s"));
        CHECK_EQ(answer("right"), 0);               // neither checked nor counted
        CHECK_EQ(failcount_sudo_get(), i + 1);
        later(1);
    }
}

TEST(ten_in_a_row_turn_it_off_until_the_console) {
    fresh();
    for (unsigned i = 0; i < SUDOCHECK_TRIES; i++) {
        CHECK_EQ(answer("wrong"), -1);
        later(30000);
    }
    CHECK(refused_for("until someone logs in at the console"));
    CHECK_EQ(answer("right"), 0);
    later(3600 * 1000);
    failcount_init(&store);                         // a restart doesn't help
    CHECK_EQ(answer("right"), 0);
    CHECK_EQ(failcount_sudo_get(), SUDOCHECK_TRIES);
    failcount_sudo_clear();                         // failflash_clear(), the console's right answer
    CHECK_EQ(answer("right"), 1);
}

// Several sessions had the question open: the tenth wrong answer of one stops the others'.
TEST(the_limit_holds_when_the_answer_comes) {
    fresh();
    for (unsigned i = 0; i < SUDOCHECK_TRIES - 1; i++) {
        CHECK_EQ(answer("wrong"), -1);
        later(30000);
    }
    CHECK(!sudocheck_refused(why));                 // two sessions are asked now
    CHECK_EQ(answer("wrong"), -1);
    later(30000);
    CHECK_EQ(answer("right"), 0);
}

TEST(one_check_at_a_time_and_a_dropped_one_counts) {
    fresh();
    CHECK(!sudocheck_begin("right", why));
    CHECK(refused_for("another session's"));
    CHECK(sudocheck_begin("right", why) != NULL);
    CHECK_EQ(failcount_sudo_get(), 1);
    CHECK_EQ(sudocheck_step(), 0);
    sudocheck_abort();
    CHECK_EQ(checks, 0);
    CHECK_EQ(sudocheck_step(), -1);
    CHECK_EQ(failcount_sudo_get(), 1);
    CHECK(refused_for("too soon"));
}

TEST(nothing_is_checked_that_cant_be_counted) {
    fresh();
    flash_works = false;
    CHECK(sudocheck_begin("right", why) != NULL);
    CHECK_EQ(checks, 0);
    CHECK_EQ(sudocheck_step(), -1);
    CHECK_EQ(failcount_sudo_get(), 1);              // in RAM, all the same
    fresh();
    sector_usable = false;
    CHECK(refused_for("can't be kept"));
    fresh();
    has_password = false;
    CHECK(refused_for("no console password is set"));
    fresh();
    memory = false;
    CHECK(sudocheck_begin("right", why) != NULL);
    CHECK_EQ(failcount_sudo_get(), 0);              // nothing was tried
}

// What a right answer is remembered with: another password ends it, and `sudo` going off for good,
// though the console clears the count. One wrong answer doesn't.
TEST(the_stamp_changes_with_the_password_and_when_it_goes_off) {
    fresh();
    uint64_t was = sudocheck_stamp();
    CHECK(!sudocheck_off());
    for (unsigned i = 0; i < SUDOCHECK_TRIES - 1; i++) {
        CHECK_EQ(answer("wrong"), -1);
        CHECK(sudocheck_refused(why) && !sudocheck_off());      // the wait holds up only an answer
        later(30000);
    }
    CHECK(sudocheck_stamp() == was);
    CHECK(!sudocheck_begin("wrong", why));
    CHECK(!sudocheck_off() && refused_for("another session's"));   // the tenth may be right
    CHECK(sudocheck_stamp() == was);
    sudocheck_abort();                                          // the tenth, cut short
    CHECK(sudocheck_off() != NULL);
    CHECK(sudocheck_stamp() != was);
    failcount_sudo_clear();
    CHECK(!sudocheck_off());
    CHECK(sudocheck_stamp() != was);
    was = sudocheck_stamp();
    password_id = 78;
    CHECK(sudocheck_stamp() != was);
    has_password = false;
    CHECK(sudocheck_off() != NULL);
}

TEST_MAIN(
    RUN(a_right_answer_clears_the_count);
    RUN(a_wrong_answer_makes_the_board_wait);
    RUN(ten_in_a_row_turn_it_off_until_the_console);
    RUN(the_limit_holds_when_the_answer_comes);
    RUN(one_check_at_a_time_and_a_dropped_one_counts);
    RUN(nothing_is_checked_that_cant_be_counted);
    RUN(the_stamp_changes_with_the_password_and_when_it_goes_off);
)
