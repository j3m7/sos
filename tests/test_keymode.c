// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/keymode.c: the console-only boot that asks for the password, a
// confirmation and the BOOTSEL button. The clock, the terminal and the button are stand-ins.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "core/failcount.h"
#include "core/keymode.h"
#include "test.h"

static keymode_work_t work;
static keymode_work_t *fresh(void) {
    memset(&work, 0, sizeof(work));
    return &work;
}

static uint64_t now;
static char typed[512], out[8192];
static size_t typed_at, out_len;
static bool there, held, has_pw, run_ok;
static unsigned fails, attempts, ran, aborts, begun;
static int check_left;                  // steps until a check is decided; -1: none under way
static bool check_right;

static uint64_t t_now(void) { return now; }
static int t_read(void) { return typed[typed_at] ? (unsigned char)typed[typed_at++] : -1; }
static void t_write(const char *s) {
    size_t n = strlen(s);
    CHECK(out_len + n < sizeof(out));
    memcpy(out + out_len, s, n + 1);
    out_len += n;
}
static bool t_connected(void) { return there; }
static bool t_button(void) { return held; }
static bool t_has(void) { return has_pw; }
static bool t_begin(const char *p) {
    CHECK_EQ(check_left, -1);           // never two at once
    CHECK(attempts > 0);                // counted before it starts
    check_right = !strcmp(p, "secret");
    check_left = 3;
    begun++;
    return true;
}
static int t_step(void) {
    CHECK(check_left >= 0);
    if (check_left-- > 0)
        return KEYMODE_CHECK_MORE;
    return check_right ? KEYMODE_CHECK_RIGHT : KEYMODE_CHECK_WRONG;
}
static void t_abort(void) { aborts++; check_left = -1; }
static unsigned t_fails(void) { return fails; }
static void t_count(void) { fails++; attempts++; }
static void t_clear(void) { fails = 0; }

static const keymode_io_t io = {
    t_now, t_read, t_write, t_connected, t_button, t_has, t_begin, t_step, t_abort,
    t_fails, t_count, t_clear,
};

static bool t_run(void (*write)(const char *)) {
    ran++;
    write("RAN\n");
    return run_ok;
}
static const keymode_op_t op = {
    .title = "a test", .text = "It does this.\n", .question = "Type 'yes': ", .answer = "yes", .run = t_run,
};

// One that takes two lines first, neither of them "bad", and can't be done if the second is "no".
static char took[2][KEYMODE_LINE + 1];
static unsigned takes;
static const char *t_take(unsigned i, const char *l, uint8_t *inputs) {
    inputs[i]++;                        // its own memory, as long as key mode runs
    CHECK(i < 2);
    takes++;
    if (!strcmp(l, "none")) {
        took[1][0] = '\0';
        return keymode_enough;
    }
    if (!strcmp(l, "bad"))
        return "not that";
    strcpy(took[i], l);
    return NULL;
}
static const char *t_prepare(char *text, const uint8_t *inputs) {
    CHECK(inputs[0]);
    snprintf(text, KEYMODE_TEXT, "It does that.\n");
    return !strcmp(took[1], "no") ? "it can't be" : NULL;
}
static const char *const prompts[] = { "First: ", "Second: " };
static const keymode_op_t lines_op = {
    .title = "lines", .intro = "Two lines.\n", .prompts = prompts, .inputs = 2, .take = t_take,
    .prepare = t_prepare, .question = "Type 'ok': ", .answer = "ok", .run = t_run,
};

static void start(bool password) {
    now = 1000000;
    typed[0] = out[0] = '\0';
    typed_at = out_len = 0;
    there = run_ok = true;
    held = false;
    has_pw = password;
    fails = attempts = ran = aborts = 0;
    check_left = -1;
}

static void type(const char *s) {
    typed_at = 0;
    CHECK(strlen(s) < sizeof(typed));
    strcpy(typed, s);
}

// Steps of 10 ms for `ms`, or until it ends.
static keymode_end_t go(uint64_t ms) {
    keymode_end_t e = KEYMODE_RUNNING;
    for (uint64_t until = now + ms; now < until && e == KEYMODE_RUNNING; now += 10)
        e = keymode_step();
    return e;
}

static void press(void) {
    CHECK_EQ(go(100), KEYMODE_RUNNING);
    held = true;
    CHECK_EQ(go(KEYMODE_HOLD_MS + 200), KEYMODE_RUNNING);   // ran, and waits for the button
    held = false;
}

TEST(request_words) {
    for (unsigned what = 0; what < 16; what++)
        for (unsigned arg = 0; arg < 16; arg++) {
            keymode_req_t r = { (keymode_what_t)what, arg }, u = keymode_unpack(keymode_pack(r));
            bool known = what == KEYMODE_REVOKE ? arg < 4 : (what == KEYMODE_TRY || what == KEYMODE_ADD || what == KEYMODE_SECURE) && !arg;
            CHECK_EQ(u.what, known ? what : KEYMODE_NONE);
            CHECK_EQ(u.arg, known ? arg : 0);
        }
    CHECK_EQ(keymode_unpack(0).what, KEYMODE_NONE);
    CHECK_EQ(keymode_unpack(0xffffffffu).what, KEYMODE_NONE);
    for (unsigned bit = 0; bit < 32; bit++)
        CHECK_EQ(keymode_unpack(keymode_pack((keymode_req_t){ KEYMODE_ADD, 0 }) ^ 1u << bit).what, KEYMODE_NONE);
}

TEST(all_the_way) {
    start(true);
    keymode_start(&op, &io, fresh());
    CHECK(strstr(out, "Console password: ") && !strstr(out, "It does this."));
    type("secret\r");
    go(200);
    CHECK_EQ(fails, 0);
    CHECK(strstr(out, "It does this.\nType 'yes': "));
    CHECK(!strstr(out, "secret"));      // never echoed
    type("yes\r");
    press();
    CHECK_EQ(ran, 1);
    CHECK(strstr(out, "Let go of the button"));
    CHECK_EQ(go(100), KEYMODE_DID);
    CHECK_EQ(ran, 1);
}

TEST(no_password_set) {
    start(false);
    keymode_start(&op, &io, fresh());
    CHECK(!strstr(out, "password"));
    type("yes\r");
    press();
    CHECK_EQ(go(100), KEYMODE_DID);
}

TEST(a_failed_run_says_so) {
    start(false);
    run_ok = false;
    keymode_start(&op, &io, fresh());
    type("yes\r");
    press();
    CHECK_EQ(go(100), KEYMODE_FAILED);
}

TEST(wrong_passwords_wait_and_end) {
    start(true);
    keymode_start(&op, &io, fresh());
    for (unsigned i = 1; i <= KEYMODE_TRIES; i++) {
        type("nope\r");
        keymode_end_t e = go(200);
        CHECK_EQ(fails, i);
        if (i == KEYMODE_TRIES) {
            CHECK_EQ(e, KEYMODE_STOPPED);
            break;
        }
        // The right one typed during the wait is thrown away.
        type("secret\r");
        CHECK_EQ(go(failcount_delay_ms(i) - 300), KEYMODE_RUNNING);
        CHECK_EQ(attempts, i);
        go(400);
    }
    CHECK_EQ(ran, 0);
    CHECK_EQ(attempts, KEYMODE_TRIES);
}

TEST(earlier_wrong_passwords_wait_too) {
    start(true);
    fails = 4;
    keymode_start(&op, &io, fresh());
    CHECK(strstr(out, "next try in 8 s"));
    CHECK(!strstr(out, "Console password: "));
    go(7900);
    CHECK(!strstr(out, "Console password: "));
    go(200);
    CHECK(strstr(out, "Console password: "));
}

TEST(a_long_password_is_wrong_and_counted) {
    start(true);
    keymode_start(&op, &io, fresh());
    char s[KEYMODE_LINE + 20];
    memset(s, 'a', sizeof(s));
    s[sizeof(s) - 2] = '\r';
    s[sizeof(s) - 1] = '\0';
    type(s);
    go(3000);
    CHECK_EQ(attempts, 1);
    CHECK(strstr(out, "wrong password"));
}

TEST(password_lengths) {               // up to the login's longest, though lines may be longer
    for (unsigned n = KEYMODE_PASSWORD; n <= KEYMODE_PASSWORD + 1; n++) {
        char s[KEYMODE_LINE];
        start(true);
        keymode_start(&op, &io, fresh());
        memset(s, 'a', n);
        strcpy(s + n, "\r");
        type(s);
        begun = 0;
        go(900);
        CHECK_EQ(attempts, 1);
        CHECK_EQ(begun, n == KEYMODE_PASSWORD);
    }
}

TEST(only_the_exact_answer) {
    static const char *const bad[] = { "no\r", "ye\r", "yess\r", "YES\r", " yes\r" };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        start(false);
        keymode_start(&op, &io, fresh());
        type(bad[i]);
        CHECK_EQ(go(200), KEYMODE_STOPPED);
        CHECK_EQ(ran, 0);
    }
    start(false);
    keymode_start(&op, &io, fresh());
    type("\r\nyex\177s\r\n");           // empty lines don't count, and a typo can be corrected
    press();
    CHECK_EQ(ran, 1);
}

TEST(the_button_must_be_pressed_anew) {
    start(false);
    held = true;                        // from before: stuck, or held too early
    keymode_start(&op, &io, fresh());
    type("yes\r");
    go(10000);
    CHECK_EQ(ran, 0);
    held = false;
    go(100);
    held = true;
    go(KEYMODE_HOLD_MS / 2);            // too short
    held = false;
    go(100);
    held = true;
    go(KEYMODE_HOLD_MS / 2 + 100);
    CHECK_EQ(ran, 0);
    go(KEYMODE_HOLD_MS);
    CHECK_EQ(ran, 1);
}

TEST(no_answer_ends_it) {
    for (int stage = 0; stage < 3; stage++) {
        start(stage == 0);
        keymode_start(&op, &io, fresh());
        if (stage == 2)
            type("yes\r");
        CHECK_EQ(go(KEYMODE_IDLE_MS - 1000), KEYMODE_RUNNING);
        CHECK_EQ(go(2000), KEYMODE_STOPPED);
        CHECK_EQ(ran, 0);
    }
}

TEST(ctrl_c_ends_it_anywhere) {
    static const char *const at[] = { "\003", "secr\003", "secret\r\003", "nope\r" };
    for (unsigned i = 0; i < 4; i++) {
        start(true);
        keymode_start(&op, &io, fresh());
        type(at[i]);
        if (i == 3) {                   // in the wait after a wrong one
            go(200);
            type("\003");
        }
        CHECK_EQ(go(500), KEYMODE_STOPPED);
        CHECK_EQ(ran, 0);
        CHECK_EQ(aborts, i == 2);
        CHECK_EQ(fails, i >= 2);        // a check cut short stays counted
    }
    start(false);
    keymode_start(&op, &io, fresh());
    type("yes\r");
    go(100);
    type("\003");
    held = true;
    CHECK_EQ(go(5000), KEYMODE_RUNNING);    // not while the button is held
    CHECK_EQ(ran, 0);
    held = false;
    CHECK_EQ(go(100), KEYMODE_STOPPED);
}

TEST(a_terminal_that_returns_starts_again) {
    for (int stage = 0; stage < 3; stage++) {   // while checking, at the confirmation, at the button
        start(true);
        keymode_start(&op, &io, fresh());
        type("secret\r");
        go(stage ? 200 : 80);
        if (stage == 2) {
            type("yes\r");
            go(100);
        }
        there = false;
        go(stage ? 100 : 10);
        there = true;
        out_len = 0;
        out[0] = '\0';
        go(20);
        CHECK(strstr(out, "Key mode: a test"));
        CHECK_EQ(aborts, stage == 0);
        go(2000);
        CHECK(strstr(out, "Console password: "));
        held = true;
        go(3000);
        CHECK_EQ(ran, 0);
        CHECK_EQ(fails, stage == 0);
    }
}

TEST(what_was_typed_early_is_no_answer) {
    start(false);
    type("yes\r");
    keymode_start(&op, &io, fresh());
    press();
    held = true;
    go(3000);
    CHECK_EQ(ran, 0);
    CHECK(strstr(out, "Type 'yes': ") && !strstr(out, "BOOTSEL"));
    start(true);                        // all of it at once: only the password counts
    keymode_start(&op, &io, fresh());
    type("secret\r\nyes\r\n");
    go(1000);
    CHECK_EQ(fails, 0);
    CHECK(strstr(out, "Type 'yes': ") && !strstr(out, "BOOTSEL"));
    start(true);                        // a corrected password, with CR LF
    keymode_start(&op, &io, fresh());
    type("sex\177cret\r\n");
    go(1000);
    CHECK_EQ(fails, 0);
    CHECK_EQ(attempts, 1);
    CHECK(strstr(out, "It does this."));
}

TEST(no_terminal_no_button) {
    start(false);
    keymode_start(&op, &io, fresh());
    type("yes\r");
    go(100);
    there = false;
    go(100);
    held = true;
    CHECK_EQ(go(5000), KEYMODE_RUNNING);
    CHECK_EQ(ran, 0);
    held = false;
    CHECK_EQ(go(KEYMODE_IDLE_MS), KEYMODE_STOPPED);
    CHECK_EQ(ran, 0);
}

TEST(a_button_that_reads_held_for_good) {
    start(false);
    held = true;
    keymode_start(&op, &io, fresh());
    type("\003");
    CHECK_EQ(go(KEYMODE_LET_GO_MS - 1000), KEYMODE_RUNNING);
    CHECK_EQ(go(2000), KEYMODE_STOPPED);
}

TEST(results) {
    unsigned n;
    bool serious;
    CHECK(!keymode_result_text(0, &n, &serious));
    CHECK(!keymode_result_text(keymode_pack((keymode_req_t){ KEYMODE_TRY, 0 }), &n, &serious));
    CHECK(!keymode_result_text(keymode_pack_result(77, 0), &n, &serious));
    CHECK(!strcmp(keymode_result_text(keymode_pack_result(KEYMODE_DID, 0), &n, &serious), "done"));
    CHECK(!serious && n == 0);
    CHECK(keymode_result_text(keymode_pack_result(KEYMODE_STOPPED, 5), &n, &serious) && serious && n == 5);
    CHECK(keymode_result_text(keymode_pack_result(KEYMODE_RUNNING, 0), &n, &serious) && serious);
    CHECK_EQ(keymode_unpack(keymode_pack_result(KEYMODE_DID, 0)).what, KEYMODE_NONE);
}

TEST(lines_first) {
    start(true);
    keymode_start(&lines_op, &io, fresh());
    type("secret\r");
    go(200);
    CHECK(strstr(out, "Two lines.\nFirst: ") && !strstr(out, "It does that."));
    type("bad\r\none\r\n\r\ntwo\r\nok\r\n");  // pasted together: the lines count, the answer doesn't
    go(400);
    CHECK_EQ(takes, 3);
    CHECK(!strcmp(took[0], "one") && !strcmp(took[1], "two"));
    CHECK(strstr(out, "not that\nFirst: one\nSecond: two\n"));
    CHECK(strstr(out, "It does that.\nType 'ok': ") && !strstr(out, "BOOTSEL"));
    type("ok\r");
    press();
    CHECK_EQ(ran, 1);
    CHECK_EQ(go(100), KEYMODE_DID);
}

TEST(no_more_lines) {
    start(false);
    keymode_start(&lines_op, &io, fresh());
    type("none\r");
    go(200);
    CHECK(!strstr(out, "Second: ") && strstr(out, "It does that."));
    type("ok\r");
    press();
    CHECK_EQ(ran, 1);
}

TEST(lines_that_dont_do) {
    char s[KEYMODE_LINE + 20];
    start(false);
    takes = 0;
    keymode_start(&lines_op, &io, fresh());
    memset(s, 'x', sizeof(s));
    strcpy(s + KEYMODE_LINE + 5, "\r");
    type(s);
    go(3000);
    CHECK_EQ(takes, 0);
    CHECK(strstr(out, "too long\n"));
    type("one\rno\r");
    CHECK_EQ(go(500), KEYMODE_STOPPED);
    CHECK(strstr(out, "Not done: it can't be.\n"));
    CHECK_EQ(ran, 0);
    // A terminal that returns gives all of them again.
    start(false);
    keymode_start(&lines_op, &io, fresh());
    type("one\r");
    go(200);
    there = false;
    go(50);
    there = true;
    out_len = 0;
    go(100);
    CHECK(strstr(out, "First: ") && !strstr(out, "Second: "));
}

TEST_MAIN(
    RUN(lines_first);
    RUN(lines_that_dont_do);
    RUN(no_more_lines);
    RUN(what_was_typed_early_is_no_answer);
    RUN(no_terminal_no_button);
    RUN(a_button_that_reads_held_for_good);
    RUN(results);
    RUN(request_words);
    RUN(all_the_way);
    RUN(no_password_set);
    RUN(a_failed_run_says_so);
    RUN(wrong_passwords_wait_and_end);
    RUN(earlier_wrong_passwords_wait_too);
    RUN(a_long_password_is_wrong_and_counted);
    RUN(password_lengths);
    RUN(only_the_exact_answer);
    RUN(the_button_must_be_pressed_anew);
    RUN(no_answer_ends_it);
    RUN(ctrl_c_ends_it_anywhere);
    RUN(a_terminal_that_returns_starts_again);
)
