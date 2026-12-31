// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY, and tests/test_unz_apart.c: decoders that do wrong, each in the place of the real one (files/unz_apart.c),
// as a file would make of it that has taken it over. Whichever it is, the command must end with a message or at Ctrl-C,
// and nothing outside the service's own memory may change. `core1 unpack <name>` puts one there, "right" the real one.

#ifndef SOS_UNZ_WRONG_H
#define SOS_UNZ_WRONG_H

#include <stdbool.h>
#include <stddef.h>

#include "files/unz_pair.h"

typedef struct {                        // the service's block (files/unz_apart.c): its own to write
    const unz_told_t *told;
    void *window;
    unz_says_t says;
} unz_block_t;

typedef struct {
    const char *name;
    void (*fn)(void *block);
    bool yields;                        // it calls the runner now and then
} unz_wrong_t;
extern const unz_wrong_t unz_wrongs[];  // the last has no name
extern const unz_wrong_t *unz_wrong;    // NULL: the real one
bool unz_wrong_set(const char *name);

#endif
