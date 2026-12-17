// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/edit/fsterm.c, the terminal side of the editor and the pager: when it asks
// the terminal its size. KEY_RESIZED (an SSH window change, #670) asks again, as Ctrl-L does, once
// a burst of changes has settled; a question waiting for its answer isn't asked over.

#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "edit/fsterm.h"
#include "edit/screen.h"
#include "shell/keys.h"
#include "shell/shell.h"
#include "test.h"

// --- what fsterm.c uses besides ------------------------------------------------------------------

static uint64_t now;
uint64_t time_us_64(void) {
    return now;
}
int log_pending(void) {
    return 0;
}
void shell_term_flush(shell_t *sh) {
    (void)sh;
}
int shell_write_space(shell_t *sh) {
    (void)sh;
    return 4096;
}

static int nasked;                  // size questions written ("ESC [ 6 n")
static void out_write(void *ctx, const char *buf, int len) {
    (void)ctx;
    for (int i = 0; i + 3 < len; i++)
        if (!memcmp(buf + i, "\x1b[6n", 4))
            nasked++;
}
static const shell_io_t io = {.name = "ssh", .write = out_write};
static shell_t sh;
static fsterm_t term;

#define MS 1000u

// fsterm_enter() and the first question answered: the program is drawing.
static void setup(void) {
    memset(&sh, 0, sizeof(sh));
    sh.io = &io;
    nasked = 0;
    now = 1000 * MS;
    fsterm_enter(&sh, &term);
    int waiting = 0, rows, cols;
    fsterm_step(&sh, &term, &waiting);
    CHECK_EQ(nasked, 1);
    sh.in.keys.param[0] = 24;
    sh.in.keys.param[1] = 80;
    CHECK(fsterm_size_key(&sh, &term, KEY_CURSOR_POS, &rows, &cols));
    CHECK_EQ(rows, 24);
    nasked = 0;
}

static void step_at(uint64_t t) {
    int waiting = 0;
    now = t;
    fsterm_step(&sh, &term, &waiting);
}

// --- tests ---------------------------------------------------------------------------------------

// When it next has work without a key (fsterm_due(), wake-on-event.md §3.4): nothing once the
// size is answered; a resize's question when it settles; the question's wait and expiry; at once
// while a question waits to go out.
TEST(due_says_when_it_next_has_work) {
    setup();
    CHECK(fsterm_due(&sh, &term) == UINT64_MAX);
    uint64_t t0 = now;
    CHECK(fsterm_resized(&term, KEY_RESIZED));
    CHECK(fsterm_due(&sh, &term) == t0 + FSTERM_RESIZE_SETTLE_US);
    step_at(t0 + FSTERM_RESIZE_SETTLE_US);      // asked now: its wait, then its expiry
    CHECK_EQ(nasked, 1);
    CHECK(fsterm_due(&sh, &term) == now + 500 * MS);
    fsterm_ask_size(&term);                     // another, behind the one asked
    CHECK(fsterm_due(&sh, &term) == now + 500 * MS);
    uint64_t asked = now;
    step_at(asked + 600 * MS);                  // no answer: drawing goes on; its expiry is left
    CHECK(fsterm_due(&sh, &term) == asked + 3000 * MS);
    memset(&term, 0, sizeof(term));
    fsterm_ask_size(&term);                     // to send: work now
    CHECK(fsterm_due(&sh, &term) == 0);
}


TEST(other_keys_are_not_a_resize) {
    setup();
    CHECK(!fsterm_resized(&term, 'a'));
    CHECK(!fsterm_resized(&term, KEY_ATTACHED));
    step_at(now + 1000 * MS);
    CHECK_EQ(nasked, 0);
}

TEST(a_resize_asks_once_it_has_settled) {
    setup();
    uint64_t t0 = now;
    CHECK(fsterm_resized(&term, KEY_RESIZED));
    step_at(t0 + FSTERM_RESIZE_SETTLE_US - 1);
    CHECK_EQ(nasked, 0);
    step_at(t0 + FSTERM_RESIZE_SETTLE_US);
    CHECK_EQ(nasked, 1);
    step_at(t0 + 10 * FSTERM_RESIZE_SETTLE_US);
    CHECK_EQ(nasked, 1);
}

// Dragging a window's edge: a change every 20 ms for a second asks once FSTERM_RESIZE_MAX_US
// (0.5 s) in, and once more when the changes stop.
TEST(a_burst_asks_once_per_max_wait) {
    setup();
    uint64_t t0 = now;
    int rows, cols;
    for (uint64_t t = t0; t < t0 + 1000 * MS; t += 20 * MS) {
        now = t;
        fsterm_resized(&term, KEY_RESIZED);
        step_at(t);
        if (term.size_asked)                            // the terminal answers at once
            fsterm_size_key(&sh, &term, KEY_CURSOR_POS, &rows, &cols);
    }
    CHECK_EQ(nasked, 1);
    step_at(t0 + 1000 * MS + FSTERM_RESIZE_SETTLE_US);
    CHECK_EQ(nasked, 2);
}

// Many in the same pass (several window-changes in one SSH packet): one question.
TEST(many_at_once_ask_once) {
    setup();
    for (int i = 0; i < 50; i++)
        fsterm_resized(&term, KEY_RESIZED);
    step_at(now + FSTERM_RESIZE_SETTLE_US);
    step_at(now + FSTERM_RESIZE_SETTLE_US);
    CHECK_EQ(nasked, 1);
}

// A question waiting for its answer isn't asked over (the answer would be taken for the new
// one's); the new one goes once it is answered, or once it has expired.
TEST(a_question_waits_for_the_last_answer) {
    setup();
    int rows, cols;
    fsterm_ask_size(&term);                         // Ctrl-L
    step_at(now);
    CHECK_EQ(nasked, 1);
    fsterm_resized(&term, KEY_RESIZED);
    step_at(now + FSTERM_RESIZE_SETTLE_US);
    CHECK_EQ(nasked, 1);                            // still waiting for the Ctrl-L answer
    sh.in.keys.param[0] = 30;
    sh.in.keys.param[1] = 100;
    fsterm_size_key(&sh, &term, KEY_CURSOR_POS, &rows, &cols);
    CHECK_EQ(rows, 30);
    step_at(now);
    CHECK_EQ(nasked, 2);
    step_at(now + 3000 * MS);                       // unanswered: expires
    fsterm_ask_size(&term);
    step_at(now);
    CHECK_EQ(nasked, 3);
}

TEST_MAIN(
    RUN(other_keys_are_not_a_resize);
    RUN(a_resize_asks_once_it_has_settled);
    RUN(a_burst_asks_once_per_max_wait);
    RUN(many_at_once_ask_once);
    RUN(a_question_waits_for_the_last_answer);
    RUN(due_says_when_it_next_has_work);
)
