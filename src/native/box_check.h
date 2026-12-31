// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the runner believes of a native program (docs/design/native.md §4, §5): the MPU table it runs
// under, and the checks of the addresses it gives. Pure, tested on the host.

#ifndef SOS_BOX_CHECK_H
#define SOS_BOX_CHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1_regions.h"

// A program's memory: code and constants, then data, heap and stack. Side by side in its arena, or the code apart, where
// other copies of the program read it too.
typedef struct {
    core1_span_t code;                  // read and run
    core1_span_t data;                  // read and write, not run
} box_mem_t;

// The table: these two and nothing else, so that unprivileged code reaches nothing else. During a start `routine` too, code
// that it may read and run; else it is empty. False when it can't be made: the program must not start.
bool box_regions(core1_regions_t *t, const box_mem_t *m, core1_span_t routine);
// While it is loaded, and nothing of it runs: its data alone. Where its code will be may not be known yet.
bool box_regions_loading(core1_regions_t *t, const box_mem_t *m);

// May the program read (or write) all of these bytes? None at all is fine, wherever they are.
bool box_may(const box_mem_t *m, uint32_t at, uint32_t len, bool write);

// (The frame a call leaves is core/core1_box.h's box_frame(), asked with `data`: a program's stack is
// anywhere in it.)

#endif
