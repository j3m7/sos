// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A task's entry without privilege: see core1_user.h.

#include "core/core1_user.h"

#ifdef CORE1_USER

#include <string.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/core1.h"
#include "core/core1_box.h"
#include "core/core1_statics.h"
#include "core/core1_tick.h"

#define STACK_PATTERN 0x5a5aa5a5u       // core1.c's
#define CLEAR_STEP (64 * 1024u)

enum { CALL_END = CORE1_USER_CALL_END, CALL_NOW = CORE1_USER_CALL_NOW, CALL_SLEEP = CORE1_USER_CALL_SLEEP };

static bool on = true;                  // core 0's
// The runner's own, on core 1: in no region of the task's.
CORE1_PRIV static volatile uint32_t ended;
CORE1_PRIV static core1_user_stats_t stats;

void core1_user_set(bool to) {
    on = to;
}

bool core1_user_on(void) {
    return on;
}

const core1_user_stats_t *core1_user_stats(void) {
    return &stats;
}

core1_user_end_t core1_user_ended(void) {
    return (core1_user_end_t)ended;
}

void core1_user_forget(void) {
    ended = CORE1_USER_FINE;
}

const char *core1_user_end_text(core1_user_end_t e) {
    switch (e) {
    case CORE1_USER_BAD_STACK: return "it asked the runner for something with its stack pointer outside its stack";
    case CORE1_USER_BAD_CALL: return "it asked the runner for something the runner doesn't know";
    case CORE1_USER_BAD_CHIP: return "core 1's security attribution isn't as SOS expects";
    default: return "nothing";
    }
}

// --- the task's side: code of the image, run without privilege -----------------------------------------

// r0, r1: the arguments, and the answer.
static uint64_t __attribute__((naked, noinline, no_instrument_function)) call(uint32_t a, uint32_t b, uint32_t what) {
    (void)a, (void)b, (void)what;
    __asm volatile("mov r12, r2\n"
                   "svc #0\n"
                   "bx lr\n");
}

uint64_t core1_user_now(void) {
    return call(0, 0, CALL_NOW);
}

void core1_user_sleep(uint64_t until_us) {
    call((uint32_t)until_us, (uint32_t)(until_us >> 32), CALL_SLEEP);
}

// Where the entry returns to.
static void __attribute__((naked, noreturn, no_instrument_function)) leave(void) {
    __asm volatile("mov r12, #%c[end]\n"
                   "svc #0\n"
                   "b .\n"
                   : : [end] "i"(CALL_END));
}

// --- the runner --------------------------------------------------------------------------------------

// Core 0 resets core 1 from here and tells whoever started the task (core1_poll()).
static void __attribute__((noreturn)) stop_at(core1_user_end_t why) {
    ended = why;
    __dsb();
    core1_wake();
    for (;;)
        __wfe();
}

// The runner painted the stack from further up, for a task that has all of it: again from here, so
// that the figure is what the privileged part is used for from now on. An interrupt meanwhile only
// writes below this frame, which is painted over once it is over.
static void __attribute__((noinline)) paint_below(core1_span_t s) {
    uint32_t here;
    uint32_t *limit = (uint32_t *)(((uintptr_t)&here - 64) & ~3u);
    for (uint32_t *p = (uint32_t *)(uintptr_t)s.start; p < limit; p++)
        *p = STACK_PATTERN;
}

static uint32_t deepest(core1_span_t s) {
    const uint32_t *p = (const uint32_t *)(uintptr_t)s.start, *top = (const uint32_t *)(uintptr_t)s.end;
    while (p < top && *p == STACK_PATTERN)
        p++;
    return (uint32_t)((uintptr_t)top - (uintptr_t)p);
}

void core1_user_run(void (*entry)(void *), void *arg, core1_span_t stack, core1_span_t stack_priv,
                    const core1_mem_t *mem) {
    stats = (core1_user_stats_t){0};
    if (!box_sau_ok(NULL))
        stop_at(CORE1_USER_BAD_CHIP);

    // What the last user of the arena left: the task could read it. The beats say that it goes on.
    uint64_t t0 = time_us_64();
    for (size_t at = 0; at < mem->arena_len; at += CLEAR_STEP) {
        size_t n = mem->arena_len - at;
        memset(mem->arena + at, 0, n < CLEAR_STEP ? n : CLEAR_STEP);
        core1_pulse.beats++;
    }
    stats.clear_us = (uint32_t)(time_us_64() - t0);

    paint_below(stack_priv);
    // This stack is the runner's and the handlers' from here on. Below its part is the task's, which
    // privileged code may write: a limit, so that going too deep is a fault and not a write there.
    __asm volatile("msr msplim, %0" : : "r"(stack_priv.start));
    box_switch_init(true);

    // On this stack, which is in no region of the task's. All of its registers start at zero but r0.
    box_regs_t regs;
    uint32_t *frame = (uint32_t *)(uintptr_t)(stack.end - BOX_FRAME_BASIC);
    memset(frame, 0, BOX_FRAME_BASIC);
    frame[0] = (uint32_t)(uintptr_t)arg;
    frame[5] = (uint32_t)(uintptr_t)leave | 1u;         // lr
    frame[6] = (uint32_t)(uintptr_t)entry & ~1u;
    frame[7] = 1u << 24;                                // Thumb
    regs = (box_regs_t){.psp = (uint32_t)(uintptr_t)frame, .exc_return = BOX_EXC_BASIC, .psplim = stack.start};
    for (;;) {
        box_go(&regs);
        // Its stack pointer is its own to set: the frame is read only once it is known to lie in
        // the stack part.
        if (!box_frame(stack, regs.psp, regs.exc_return))
            stop_at(CORE1_USER_BAD_STACK);
        frame = (uint32_t *)(uintptr_t)regs.psp;
        uint32_t what = frame[4];                       // r12
        stats.calls++;
        if (what == CALL_END) {
            stats.status = frame[0];
            break;
        }
        if (what == CALL_NOW) {
            uint64_t now = time_us_64();
            frame[0] = (uint32_t)now;
            frame[1] = (uint32_t)(now >> 32);
        } else if (what == CALL_SLEEP) {
            // The call's own way in set this core's event register, which would end the wait at
            // once: taken first. A wake that comes after it is kept, and a stop asked before it is
            // looked for here.
            uint64_t until = (uint64_t)frame[1] << 32 | frame[0];
            __wfe();
            if (!core1_stop_asked())
                core1_sleep(until);
        } else {
            stop_at(CORE1_USER_BAD_CALL);
        }
    }
    __asm volatile("msr msplim, %0" : : "r"(0));
    stats.stack_priv = deepest(stack_priv);
}

#endif
