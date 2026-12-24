// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the runner believes of a native program (docs/design/native.md §4, §5): the MPU table it runs
// under, and the checks of the addresses and the stack pointer it gives. Pure, tested on the host.

#ifndef SOS_BOX_CHECK_H
#define SOS_BOX_CHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1_regions.h"

// A program's memory: code and constants, then data, heap and stack, side by side in its arena.
typedef struct {
    core1_span_t code;                  // read and run
    core1_span_t data;                  // read and write, not run
} box_mem_t;

// The table: these two and nothing else, so that unprivileged code reaches nothing else. False when it
// can't be made: the program must not start.
bool box_regions(core1_regions_t *t, const box_mem_t *m);

// May the program read (or write) all of these bytes? None at all is fine, wherever they are.
bool box_may(const box_mem_t *m, uint32_t at, uint32_t len, bool write);

#define BOX_FRAME_BASIC 32u             // r0-r3, r12, lr, pc, xpsr
#define BOX_FRAME_FP    104u            // and s0-s15, fpscr, one word unused

// The exception frame at psp: its size, or 0 when it isn't one the program's own call can have left.
uint32_t box_frame(const box_mem_t *m, uint32_t psp, uint32_t exc_return);

#endif
