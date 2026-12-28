// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// EXPERIMENT (docs/design/multitasking.md §4), in no image: core 0 calls one function without privilege.
// The function sees only the regions it is given, on a stack of its own, and ends in one of four ways.

#ifndef BOXCALL_H
#define BOXCALL_H

#include <stdbool.h>
#include <stdint.h>

#include "core/core1_regions.h"

typedef enum { BOXCALL_OK, BOXCALL_FAULT, BOXCALL_TIMEOUT, BOXCALL_BAD } boxcall_end_t;

typedef struct {
    core1_regions_t regions;            // what it may touch: its code and its stack among them
    core1_span_t stack;
    uint32_t us;                        // how long it may take
} boxcall_t;

typedef struct {
    boxcall_end_t end;
    uint32_t value;                     // what the function returned (BOXCALL_OK): believe nothing of it
    uint32_t cfsr, addr, pc;            // BOXCALL_FAULT; pc 0: its frame couldn't be read
} boxcall_result_t;

void boxcall_init(void);                // the three handlers, their priorities, the Non-secure state closed
boxcall_result_t boxcall(const boxcall_t *c, uint32_t (*fn)(uint32_t, uint32_t, uint32_t),
                         uint32_t a, uint32_t b, uint32_t d);

// The clock's interrupt calls it, `now` in microseconds.
void boxcall_tick(uint32_t now);
extern volatile uint32_t boxcall_now;

// Not a boxed function's fault: the test's.
void boxcall_fatal(const char *what, uint32_t exc_return, uint32_t cfsr);

#endif
