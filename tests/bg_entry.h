// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A shell's background-job entries for the tests: allocated only while they hold a job.

#ifndef SOS_TESTS_BG_ENTRY_H
#define SOS_TESTS_BG_ENTRY_H

#include "shell/shell.h"

// Entry i, or an empty one (state 0, nothing held) when it is free.
static inline const shell_bg_t *bg_at(const shell_t *s, int i) {
    static const shell_bg_t none;
    return s->jobs.tab[i] ? s->jobs.tab[i] : &none;
}

#endif
