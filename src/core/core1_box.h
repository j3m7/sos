// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Into an unprivileged program on core 1 and back (docs/design/native.md §4, §5). The runner calls
// box_go(): the program runs from where box_regs_t says until its next supervisor call, and box_go()
// returns with the program's registers in the same place. The runner is then privileged, in thread
// mode, on the main stack; the program stands still.
//
// A program can also be left without a call of its own: after a fault (docs/design/program-end.md), and when
// core 0 has rung (docs/design/two-programs.md §3). box_go() says which. The bell only says "look": what there
// is to see lies elsewhere, and is the runner's to know.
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
// Core 1, between two programs: whether the next one may use the double coprocessor. What is in it stays.
void box_doubles(bool open);
void box_doubles_new(void);             // nothing in it of whoever used it before
// Its whole state, six words, a half-done operation's too, while it is open. After the first nothing is in it.
void box_doubles_out(uint32_t *to);
void box_doubles_in(const uint32_t *from);
typedef enum {
    BOX_CALL,                           // its supervisor call: *regs is where it stands
    BOX_FAULT,                          // it faulted (fault_taken(), core/fault.h). It can't go on
    BOX_LOOK,                           // core 0 rang. It stands between two of its instructions, or wasn't entered,
                                        // and has asked for nothing: *regs is good for the next box_go() as it is
} box_back_t;
// `rings` is what box_rings() said before the runner looked at whatever core 0 rings for: with a ring since, the
// program isn't entered.
box_back_t box_go(box_regs_t *regs, uint32_t rings);
uint32_t box_rings(void);               // core 1: how often it was rung for

// Core 0, after it has written what core 1 is to see. Core 1 leaves the program it is in; a wait of the
// runner's (__wfe()) ends. A ring too many does no harm.
void box_ring(void);
void box_ring_own(void);                // core 1 for itself, in an interrupt: its timer's
void box_ring_init(void);               // core 0, at boot
void box_ring_listen(void);             // core 1, each time it is launched
// For exception handlers written in assembly: out of the program that runs, `back` is box_go()'s answer.
void box_leave(uint32_t back);

#define BOX_FRAME_BASIC 32u             // r0-r3, r12, lr, pc, xpsr
#define BOX_FRAME_FP    104u            // and s0-s15, fpscr, one word unused

// The exception frame at psp after box_go(): its size, or 0 when it isn't one the program's own call
// can have left in `within`, the memory its stack may be in. Checked before the frame is read. Pure.
uint32_t box_frame(core1_span_t within, uint32_t psp, uint32_t exc_return);

// Core 1's own attribution unit as the ROM leaves it, everything Secure but the boot ROM, or off with
// everything Secure: either way Non-secure code reaches neither SRAM nor flash nor PSRAM. On core 1, before a program starts. *seen,
// unless NULL: its control word, and above bit 8 the regions that are on.
bool box_sau_ok(uint32_t *seen);
// Faults are the Secure state's, as box_switch_init() has set it. On core 1, before a program starts: it isn't
// started otherwise.
bool box_faults_ok(void);

#endif
