// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// files_hold() and files_release() (src/files/holds.h) for one test program: the holds out, which must
// each come back as they were given. Included by the program's one C file.

#ifndef SOS_TESTS_HOLDS_COUNT_H
#define SOS_TESTS_HOLDS_COUNT_H

#include <stdlib.h>

#include "files/holds.h"

#define HOLDS_CARD 41u                  // the card every hold here is of

static int holds_out;

files_hold_t files_hold(void) {
    holds_out++;
    return HOLDS_CARD;
}

void files_release(files_hold_t hold) {
    if (hold != HOLDS_CARD || --holds_out < 0)
        abort();                        // not a hold, or given back twice
}

#endif
