// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Into an unprivileged program on core 1 and back (docs/design/native.md §4, §5). The runner calls
// box_go(): the program runs from where box_regs_t says until its next supervisor call, and box_go()
// returns with the program's registers in the same place. The runner is then privileged, in thread
// mode, on the main stack; the program stands still.
//
// A fault or a stop ends the program without box_go() returning: core 1 is reset (core/core1.h).
//
// It belongs to no kind of task: a runner of any kind uses it, with the two checks below, which are
// built for the host too (core1_box_frame.c, core1_box_sau.c).

#ifndef SOS_CORE1_BOX_H
#define SOS_CORE1_BOX_H

#include <stdbool.h>
#include <stdint.h>

#include "core/core1_regions.h"

// What a call must preserve, and where the rest is: in the exception frame at psp. The assembly in
// core1_box.c knows the offsets.
typedef struct {
    uint32_t r4_r11[8];
    uint32_t psp;                       // the program's frame: r0-r3, r12, lr, pc, xpsr (+ s0-s15...)
    uint32_t exc_return;                // the frame's kind: BOX_EXC_BASIC at the start
    uint32_t psplim;                    // the lowest address its stack may reach
    uint32_t runner_exc;                // box_go()'s own
    uint32_t s16_s31[16];
} box_regs_t;

// Return to thread mode, Secure, process stack, a frame without floating point registers.
#define BOX_EXC_BASIC 0xfffffffdu

// Core 1, once per task, before the first box_go(): the vector, the coprocessors closed to the
// program but for the floating point unit, its registers saved at once and not late, and the
// Non-secure state closed. `doubles`: the double coprocessor (4) is open to it too, with nothing in it
// of whoever used it before (docs/design/script-box.md §5); no privileged code on core 1 may then use
// doubles until the task is over.
void box_switch_init(bool doubles);
void box_go(box_regs_t *regs);

#define BOX_FRAME_BASIC 32u             // r0-r3, r12, lr, pc, xpsr
#define BOX_FRAME_FP    104u            // and s0-s15, fpscr, one word unused

// The exception frame at psp after box_go(): its size, or 0 when it isn't one the program's own call
// can have left in `within`, the memory its stack may be in. Checked before the frame is read. Pure.
uint32_t box_frame(core1_span_t within, uint32_t psp, uint32_t exc_return);

// Core 1's own attribution unit as the ROM leaves it, everything Secure but the boot ROM, or off with
// everything Secure: either way Non-secure code reaches neither SRAM nor flash nor PSRAM. On core 1, before a program starts. *seen,
// unless NULL: its control word, and above bit 8 the regions that are on.
bool box_sau_ok(uint32_t *seen);

#endif
