// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The shells' list and their open questions, for tests that link src/shell/question.c (the one
// question at a time, docs/design/users.md §8.1) and have a stand-in shell of their own: the test
// puts its shells in the list (nth_bind()), and a question is open when a shell's ask.fn is the
// function asked about (a test whose stand-in keeps its questions elsewhere defines
// NTH_OWN_PENDING and its own shell_question_pending(); the real shell_question_pending() also looks in stopped jobs; the shell
// tests cover that). Include once per test program.

#ifndef SOS_TESTS_SHELL_NTH_STUB_H
#define SOS_TESTS_SHELL_NTH_STUB_H

#include <stdio.h>

#include "shell/shell.h"

static shell_t *nth_list[SHELL_MAX_SHELLS];
static unsigned nth_count;

static inline void nth_clear(void) { nth_count = 0; }

static inline void nth_bind(shell_t *sh) {
    for (unsigned i = 0; i < nth_count; i++)
        if (nth_list[i] == sh)
            return;
    if (nth_count < SHELL_MAX_SHELLS)
        nth_list[nth_count++] = sh;
}

shell_t *shell_nth(unsigned i) { return i < nth_count ? nth_list[i] : NULL; }

// The clock the question's idle time is read from (a test moves it on), and the cancel of a
// question: its callback hears NULL, and what the holder's terminal was told is kept for the test.
static uint64_t nth_now_us;
static char nth_told[256];
#ifndef NTH_OWN_NOW
uint64_t shell_now_us(void) { return nth_now_us; }
#endif

#ifndef NTH_OWN_CANCEL
bool shell_question_cancel(shell_t *sh, shell_answer_fn fn, const char *note) {
    if (!fn || sh->ask.fn != fn)
        return false;
    snprintf(nth_told, sizeof(nth_told), "%s", note);
    shell_answer_fn f = sh->ask.fn;
    void *arg = sh->ask.arg;
    sh->ask = (shell_question_t){0};
    f(sh, NULL, arg);
    return true;
}
#endif

uint64_t shell_question_started_us(const shell_t *sh, shell_answer_fn fn) {
    (void)fn;
    return sh->ask.started_us;
}

bool shell_question_is_root(const shell_t *sh, shell_answer_fn fn) {
    (void)fn;
    return sh->io && (sh->ask.elevated || shell_user_is_root(shell_login_uid(sh)));
}

bool shell_question_shown(const shell_t *sh, shell_answer_fn fn) { return sh->ask.fn == fn; }

#ifndef NTH_OWN_PENDING
bool shell_question_pending(const shell_t *sh, shell_answer_fn fn) {
    return sh->ask.fn == fn;
}
#endif

#endif
