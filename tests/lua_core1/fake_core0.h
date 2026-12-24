// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0 for core 1's side of a script (src/lua/lua_core1.c), in one thread: every request is answered
// inside core1_wake(), from a card, a web server and a shell that are made up here, and written to a
// record. What the record holds is what core 1 may not change without somebody deciding it: each
// request with the fields its kind uses and its payload, the output, what core 1 says it waits for, its
// beats and wakes, and what the script leaves.
//
// Each event (a request, a tick's sleep, a wait for room in the output) has a number, and one of
// them can be made to go wrong.

#ifndef SOS_TEST_FAKE_CORE0_H
#define SOS_TEST_FAKE_CORE0_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    WRONG_NOTHING,
    WRONG_FAILS,            // the request fails, with a text
    WRONG_NOT_FOUND,        // ... with SCRIPT_REQ_NOT_FOUND
    WRONG_REMOVED,          // ... with SCRIPT_REQ_RENAME_REMOVED
    WRONG_EMPTY,            // it is answered with nothing: result 0, len 0
    WRONG_GARBLED,          // a table comes with bytes that are no table; others as WRONG_EMPTY
    WRONG_STOP,             // the stop is asked, and the request answered as ever
    WRONG_STOP_FAILS,       // ... and the request answered "interrupted", as core 0's slow ones are
    WRONG_KINDS
} wrong_t;

typedef struct {
    const char *path;               // a script of the card, or NULL
    const char *code;               // or `lua -e`'s
    const char *const *lines;       // or the prompt's lines, up to a NULL ("\t<name>": Tab; "\x03": Ctrl-C)
    const char *home;               // "": none
    const char *zone;               // the time zone's rule; NULL: UTC
    uint32_t limit;                 // its memory; 0: 128 KB
    const char *arg;                // a word after a file's name, or NULL
} fake_job_t;

// Run a job to its end with event `at` (from 1; 0: none) going `wrong`. Returns how many events
// there were. The record is fake_core0_record(), good until the next run.
unsigned fake_core0_run(const fake_job_t *job, wrong_t wrong, unsigned at);
const char *fake_core0_record(size_t *len);
const char *fake_core0_wrong_name(wrong_t wrong);
// Something the rules of the mailbox forbid happened in a run since the start: what, else NULL.
const char *fake_core0_broken(void);

#endif
