// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/loophold.c: which part held the main loop.
#include "core/loophold.h"

#include <string.h>

#include "test.h"

static loophold_t h;
static uint32_t now;
static char line[LOOPHOLD_LINE];

// The end of a pass as main.c has it.
static bool end_pass(loophold_t *l, uint32_t now_us, uint32_t now_min, char *text) {
    return loophold_end(l, now_us) && loophold_line(l, now_min, text);
}

// A pass whose console part takes `console_ms` and whose sshd part `sshd_ms`.
static bool pass(uint32_t console_ms, uint32_t sshd_ms, uint32_t min) {
    line[0] = '\0';
    loophold_begin(&h, now);
    loophold_mark(&h, LOOP_WIFI, now += 10);
    loophold_mark(&h, LOOP_CONSOLE, now += 200);
    loophold_mark(&h, LOOP_SSHD, now += console_ms * 1000);
    loophold_mark(&h, LOOP_LED, now += sshd_ms * 1000);
    return end_pass(&h, now += 50, min, line);
}

static void fresh(void) {
    memset(&h, 0, sizeof(h));
    now = 0xfffff000u;                  // the timer's low word wraps in the first pass
}

TEST(a_long_pass_is_logged_with_its_part) {
    fresh();
    CHECK(!pass(5, 300, 1));
    CHECK(!pass(1000, 999, 1));         // just under the limit, with the rest of the pass
    CHECK_EQ(h.count, 0);
    CHECK(pass(3400, 200, 1));
    CHECK(!strcmp(line, "main loop held for 3.6 s, 3.4 s of it by console"));
    CHECK(pass(900, 1500, 1));          // no part over the limit, the pass is: the longest is named
    CHECK(!strcmp(line, "main loop held for 2.4 s, 1.5 s of it by sshd"));
    CHECK_EQ(h.count, 2);
}

TEST(one_line_a_part_in_five_minutes_with_the_count) {
    fresh();
    CHECK(pass(2500, 0, 0));
    CHECK(!pass(2500, 0, 0));
    CHECK(!pass(2500, 0, 4));
    CHECK(pass(0, 2500, 4));            // another part has its own
    CHECK(pass(2500, 0, 5));
    CHECK(!strcmp(line, "main loop held for 2.5 s, 2.5 s of it by console (and 2 times since its last line)"));
    CHECK(pass(2500, 0, 10));
    CHECK(!strstr(line, "times"));
    CHECK_EQ(h.count, 6);
    h.untold[LOOP_TIMESYNC_START] = UINT16_MAX;         // the longest line fits
    h.told = 0;
    loophold_begin(&h, 0);
    loophold_mark(&h, LOOP_TIMESYNC_START, 0);
    h.part_card = (loophold_card_t){ UINT32_MAX, UINT32_MAX, UINT32_MAX };
    CHECK(end_pass(&h, UINT32_MAX, 20, line));
    CHECK(strstr(line, "(and 65535 times since its last line)") != NULL);
}

TEST(a_part_that_holds_it_on_purpose_does_not_count) {
    fresh();
    loophold_begin(&h, now);
    loophold_mark(&h, LOOP_CONSOLE, now);
    loophold_expected(&h);
    loophold_mark(&h, LOOP_SSHD, now += 30000000);
    CHECK(!end_pass(&h, now += 1000, 1, line));
    CHECK_EQ(h.count, 0);
    loophold_begin(&h, now);            // the part after it still does
    loophold_mark(&h, LOOP_CONSOLE, now);
    loophold_expected(&h);
    loophold_mark(&h, LOOP_SSHD, now += 30000000);
    CHECK(end_pass(&h, now += 2100000, 1, line));
    CHECK(!strcmp(line, "main loop held for 2.1 s, 2.1 s of it by sshd"));
    for (int first = 0; first < 2; first++) {           // unless something failed in it
        loophold_begin(&h, now);
        loophold_mark(&h, LOOP_SDCARD, now);
        if (first)
            loophold_fault(&h);
        loophold_expected(&h);
        if (!first)
            loophold_fault(&h);
        loophold_mark(&h, LOOP_LOGFILE, now += 2500000);
        uint32_t count = h.count;
        end_pass(&h, now, 1, line);
        CHECK_EQ(h.count, count + 1);
        CHECK_EQ(h.last_part, LOOP_SDCARD);
    }
    loophold_expected(&h);              // between passes: the next one isn't excused
    CHECK(pass(2500, 0, 1));
}

// A pass with the card's calls, all in one part or none.
static bool card_pass(const uint32_t *ms, unsigned n, uint32_t rest_ms, uint32_t min) {
    line[0] = '\0';
    loophold_begin(&h, now);
    loophold_mark(&h, LOOP_SSHD, now += 100);
    for (unsigned i = 0; i < n; i++) {
        now += ms[i] * 1000;
        loophold_card(&h, ms[i] * 1000);
    }
    loophold_mark(&h, LOOP_LED, now += rest_ms * 1000);
    return end_pass(&h, now, min, line);
}

TEST(the_line_has_the_cards_time) {
    fresh();
    CHECK(card_pass((const uint32_t[]){ 2600 }, 1, 100, 0));                    // one slow call
    CHECK(!strcmp(line, "main loop held for 2.7 s, 2.7 s of it by sshd; card: 2.6 s in 1 call, longest 2.6 s"));
    CHECK(card_pass((const uint32_t[]){ 900, 1900, 0, 1200 }, 4, 500, 10));     // several, the longest in the middle
    CHECK(!strcmp(line, "main loop held for 4.5 s, 4.5 s of it by sshd; card: 4.0 s in 4 calls, longest 1.9 s"));
    CHECK(card_pass((const uint32_t[]){ 30, 65 }, 2, 2500, 20));                // the card wasn't it
    CHECK(!strcmp(line, "main loop held for 2.5 s, 2.5 s of it by sshd; card: 0.0 s in 2 calls, longest 0.0 s"));
    CHECK(card_pass(NULL, 0, 2500, 30));                                        // no call: no word of the card
    CHECK(!strcmp(line, "main loop held for 2.5 s, 2.5 s of it by sshd"));
    CHECK(!card_pass((const uint32_t[]){ 2600 }, 1, 0, 31));
    CHECK(card_pass((const uint32_t[]){ 2600 }, 1, 0, 40));             // before the count of those without a line
    CHECK(!strcmp(line, "main loop held for 2.6 s, 2.6 s of it by sshd; card: 2.6 s in 1 call, longest 2.6 s"
                        " (and 1 times since its last line)"));
}

TEST(the_cards_time_starts_again_each_pass) {
    fresh();
    CHECK(!card_pass((const uint32_t[]){ 1900 }, 1, 0, 0));     // a pass too short for a line
    loophold_card(&h, 5000000);                                 // between passes
    CHECK(card_pass((const uint32_t[]){ 100 }, 1, 2000, 0));
    CHECK(!strcmp(line, "main loop held for 2.1 s, 2.1 s of it by sshd; card: 0.1 s in 1 call, longest 0.1 s"));
}

TEST(the_cards_time_is_of_all_parts_that_count) {
    fresh();
    for (int fault = 0; fault < 2; fault++) {
        now = 0;
        loophold_begin(&h, now);
        loophold_mark(&h, LOOP_CONSOLE, now);
        loophold_card(&h, 9000000);
        loophold_expected(&h);                                  // on purpose: neither its time nor its card's
        if (fault)
            loophold_fault(&h);                                 // ... unless something failed
        loophold_mark(&h, LOOP_SSHD, now += 9500000);
        loophold_card(&h, 1200000);
        loophold_mark(&h, LOOP_LOGFILE, now += 1300000);
        loophold_card(&h, 1000000);
        CHECK(end_pass(&h, now += 1000000, 1, line));
        CHECK(!strcmp(line, fault
            ? "main loop held for 11.8 s, 9.5 s of it by console; card: 11.2 s in 3 calls, longest 9.0 s"
            : "main loop held for 2.3 s, 1.3 s of it by sshd; card: 2.2 s in 2 calls, longest 1.2 s"));
    }
}

TEST(health_warns_for_ten_minutes) {
    fresh();
    uint32_t ago;
    CHECK(!loophold_recent(&h, 0, &ago));
    pass(2500, 0, 7);
    CHECK(loophold_recent(&h, 7, &ago) && ago == 0);
    CHECK(loophold_recent(&h, 16, &ago) && ago == 9);
    CHECK(!loophold_recent(&h, 17, &ago));
    CHECK_EQ(h.last_part, LOOP_CONSOLE);
    CHECK_EQ(h.last_ms, 2500);
}

// The numbers stay: another image may read the word after a reset.
TEST(the_word_kept_over_a_reset) {
    CHECK(!strcmp(loophold_kept(LOOPHOLD_WORD(LOOP_SSHD)), "sshd"));
    CHECK(!strcmp(loophold_kept(LOOPHOLD_WORD(LOOP_PARTS)), "?"));
    CHECK(loophold_kept(0) == NULL);
    CHECK(loophold_kept(0x50f70100u) == NULL);          // a crash record's head
    static const char *const were[] = {     // add at the end; change none
        "its start", "wifi", "wg", "sshd-start", "timesync-start", "sensors", "health", "rngkeys",
        "update", "glitchdet", "timesync", "nts", "tls-tick", "console", "console-hold", "usb-state",
        "login", "chat", "sshd", "httpd", "lua", "native", "card job", "core1", "cron", "log", "sdcard",
        "logfile", "memhold", "pwrbtn", "led", "restart", "its sleep",
    };
    CHECK(LOOP_PARTS >= sizeof(were) / sizeof(were[0]));
    for (unsigned i = 0; i < sizeof(were) / sizeof(were[0]); i++)
        CHECK(!strcmp(loophold_name(i), were[i]));
    for (unsigned i = 0; i < LOOP_PARTS; i++)
        CHECK(strlen(loophold_name(i)) <= 14);      // health's text has room for no more
}

TEST_MAIN(
    RUN(a_long_pass_is_logged_with_its_part);
    RUN(one_line_a_part_in_five_minutes_with_the_count);
    RUN(a_part_that_holds_it_on_purpose_does_not_count);
    RUN(the_line_has_the_cards_time);
    RUN(the_cards_time_starts_again_each_pass);
    RUN(the_cards_time_is_of_all_parts_that_count);
    RUN(health_warns_for_ten_minutes);
    RUN(the_word_kept_over_a_reset);
)
