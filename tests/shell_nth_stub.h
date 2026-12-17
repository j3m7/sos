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

#ifndef NTH_OWN_PENDING
bool shell_question_pending(const shell_t *sh, shell_answer_fn fn) {
    return sh->ask.fn == fn;
}
#endif

#endif
