// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Where a script runs on core 1, for script_host.c, all of it on core 0. On the Plus 2 W it is a place
// (core/core1_places.h), beside programs and without privilege (core/core1_user.h); on the Pico 2 W it is core 1's only
// task (core/core1.h). script_run.c has both.

#ifndef SOS_SCRIPT_RUN_H
#define SOS_SCRIPT_RUN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1.h"
#include "core/core1_mem.h"
#include "script/script_bridge.h"
#if SCRIPT_IN_PIECE
#include "core/core1_places.h"
#include "core/core1_user.h"
#endif

// So many scripts at once: on the Plus 2 W as many as there are places, which they share with programs.
#if SCRIPT_IN_PIECE
#define SCRIPT_RUNS CORE1_PLACES
#else
#define SCRIPT_RUNS 1u
#endif

typedef struct script_run {
    const core1_kind_t *kind;           // the language's, from script_run_start() to script_run_give()
#if SCRIPT_IN_PIECE
    core1_place_t *place;               // from script_run_take() to script_run_give()
    core1_place_kind_t as;              // the language's kind as a place has it
    bool end_noted;                     // script_run_state() has said how it was ended
#endif
} script_run_t;

// Why no script can start now, whatever the memory; NULL: one can.
const char *script_run_refusal(const core1_kind_t *k);
// Core 1's stack, first: what is asked of the heap then is what is left beside it. False: no memory for it.
bool script_run_stack(void);
// The script's memory, all of it cleared but its stack and arena, which are cleared on core 1; NULL: it can't be had. script_run_give() frees
// it, whether the script ran and is over or never started; core 1's stack too if nothing else needs it.
const core1_mem_t *script_run_take(script_run_t *r, const core1_mem_want_t *want);
void script_run_give(script_run_t *r);
// Once `told` is filled in. `name` is the script's, for messages, and stays until script_run_give(). NULL, or why not.
const char *script_run_start(script_run_t *r, const core1_kind_t *k, const char *name, script_told_t *told);

// CORE1_IDLE without a script, else its state (core/core1.h). One that didn't end by its own code: the kind's `cut` is
// called with why, before this says CORE1_DONE.
int script_run_state(script_run_t *r);
void script_run_stop(script_run_t *r);
bool script_run_stopping(const script_run_t *r);
void script_run_stop_clear(script_run_t *r);        // at a prompt: it was for the line before
// Its own code runs, whatever it says of itself: it isn't in the runner's wait for a line. False where that isn't known.
bool script_run_not_in_line(const script_run_t *r);
// All `len` bytes at an address the script gave are its own.
bool script_run_owns(const script_run_t *r, const void *p, size_t len);
// Core 0 has answered it, taken of its output or sent it a line.
void script_run_news(script_run_t *r);
// The most it has used of its stack, and that stack's size; 0: not known here (core1_stack_use()).
size_t script_run_stack_peak(const script_run_t *r, size_t *size);

#endif
