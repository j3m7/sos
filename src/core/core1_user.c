// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A task's entry without privilege: see core1_user.h.

#include "core/core1_user.h"

#ifdef CORE1_USER

#include <string.h>

#include "hardware/regs/addressmap.h"
#include "hardware/sync.h"
#include "pico/time.h"

#include "core/core1.h"
#include "core/core1_box.h"
#include "core/core1_clear.h"
#include "core/core1_statics.h"

#define STACK_PATTERN 0x5a5aa5a5u
#define CLEAR_STEP (64 * 1024u)

enum {
    CALL_END = CORE1_USER_CALL_END,
    CALL_NOW = CORE1_USER_CALL_NOW,
    CALL_SLEEP = CORE1_USER_CALL_SLEEP,
    CALL_TICK_DONE = CORE1_USER_CALL_TICK_DONE,
    CALL_LINE = CORE1_USER_CALL_LINE,
    CALL_WAKE = CORE1_USER_CALL_WAKE,
    CALL_ASK = CORE1_USER_CALL_ASK,
    CALL_ROOM = CORE1_USER_CALL_ROOM,
};

const char *core1_user_end_text(core1_user_end_t e) {
    switch (e) {
    case CORE1_USER_BAD_STACK: return "it asked the runner for something with its stack pointer outside its stack";
    case CORE1_USER_BAD_CALL: return "it asked the runner for something the runner doesn't know";
    case CORE1_USER_LEFT: return "it ended by itself, before core 0 was done with it";
    case CORE1_USER_BAD_CHIP: return "core 1's security settings aren't as SOS expects";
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

void core1_user_line(void) {
    call(0, 0, CALL_LINE);
}

void core1_user_wake(void) {
    call(0, 0, CALL_WAKE);
}

void core1_user_ask(uint32_t number) {
    call(number, 0, CALL_ASK);
}

void core1_user_room(uint32_t taken) {
    call(taken, 0, CALL_ROOM);
}

// Where a tick's function returns to.
static void __attribute__((naked, noreturn, no_instrument_function)) tick_done(void) {
    __asm volatile("mov r12, #%c[done]\n"
                   "svc #0\n"
                   "b .\n"
                   : : [done] "i"(CALL_TICK_DONE));
}

// Where the entry returns to.
static void __attribute__((naked, noreturn, no_instrument_function)) leave(void) {
    __asm volatile("mov r12, #%c[end]\n"
                   "svc #0\n"
                   "b .\n"
                   : : [end] "i"(CALL_END));
}

// --- core 0 -------------------------------------------------------------------------------------------

static core1_span_t span(const uint8_t *p, size_t len) {
    uint32_t at = (uint32_t)(uintptr_t)p;
    return p ? (core1_span_t){at, at + (uint32_t)len} : (core1_span_t){0};
}

// The statics that a task of this kind writes.
static core1_span_t statics_of(int vars) {
    const char *from = vars == CORE1_VARS_LUA ? __core1_common_start : __core1_statics_start;
    const char *to = vars == CORE1_VARS_PYTHON ? __core1_common_end : __core1_statics_end;
    return (core1_span_t){(uint32_t)(uintptr_t)from, (uint32_t)(uintptr_t)to};
}

#define KEPT_AT ((sizeof(core1_user_t) + 7) & ~(size_t)7)

size_t core1_user_priv(void) {
    return KEPT_AT + (size_t)(__core1_statics_end - __core1_statics_start) + CORE1_DOUBLES_WORDS * sizeof(uint32_t);
}

void core1_user_vars(core1_place_t *p, const core1_mem_t *mem, int vars) {
    p->vars = statics_of(vars);
    p->kept = (uint32_t *)(void *)(mem->priv + KEPT_AT);
    size_t len = p->vars.end - p->vars.start;
    p->doubles_kept = p->kept + len / sizeof(uint32_t);
    memset(p->kept, 0, len + CORE1_DOUBLES_WORDS * sizeof(uint32_t));
}

void *core1_user_var(const core1_place_t *p, const void *var) {
    return (uint8_t *)p->kept + ((uint32_t)(uintptr_t)var - p->vars.start);
}

// The image, the code in RAM, the statics a task reads, the statics core 1 writes, and its own memory's parts.
bool core1_user_table(core1_regions_t *t, const core1_mem_t *mem, int vars) {
    extern char __flash_binary_end;
    core1_user_mem_t m = {
        .image = {XIP_BASE, ((uint32_t)(uintptr_t)&__flash_binary_end + CORE1_REGION_STEP - 1) &
                            ~(CORE1_REGION_STEP - 1)},
        .code = {(uint32_t)(uintptr_t)__core1_reads_start, (uint32_t)(uintptr_t)__core1_reads_data},
        .reads = {(uint32_t)(uintptr_t)__core1_reads_data, (uint32_t)(uintptr_t)__core1_reads_end},
        .no_statics = vars == CORE1_VARS_NONE,
        .statics = vars == CORE1_VARS_NONE ? (core1_span_t){0} : statics_of(vars),
        .stack = span(mem->stack, mem->stack_len),
        .told = span(mem->told, mem->told_len),
        .block = span(mem->block, mem->block_len),
        .arena = span(mem->arena, mem->arena_len),
        .priv = {(uint32_t)(uintptr_t)__core1_priv_start, (uint32_t)(uintptr_t)__core1_statics_start},
        .mem_priv = span(mem->priv, mem->priv_len),
    };
    return core1_user_plan(t, &m);
}

#ifdef SOS_BOX_TEST
CORE1_PRIV core1_user_stats_t core1_user_last;
#endif

// --- the runner --------------------------------------------------------------------------------------

size_t core1_user_stack_peak(const core1_mem_t *mem) {
    const uint32_t *p = (const uint32_t *)(const void *)mem->stack, *top = p + mem->stack_len / 4;
    while (p < top && *p == STACK_PATTERN)
        p++;
    return (size_t)((uintptr_t)top - (uintptr_t)p);
}

static core1_span_t stack_of(const core1_user_t *u) {
    uint32_t low = (uint32_t)(uintptr_t)u->mem->stack;
    return (core1_span_t){low, low + (uint32_t)u->mem->stack_len};
}

// The tick (docs/design/script-box.md §3.1): a function that the task runs itself, wherever it stands. When it is due and
// at a stop core 1 comes back here from the task's code (core1_place_go()), and the function is what it goes on with, on a frame of its own below the
// one at its stack pointer. It comes back by tick_done's call. Skipped when there is no room (rule 2). What
// was interrupted is kept here, not on the task's stack (rule 3): its frame's words are
// the task's to write while the function runs.
static void tick_enter(core1_user_t *u) {
    uint32_t to = core1_user_tick_at(stack_of(u), u->regs.psp, u->regs.exc_return);
    if (!to) {
        u->stats.ticks_skipped++;
        return;
    }
    u->busy = true;
    u->psp = u->regs.psp;
    u->exc_return = u->regs.exc_return;
    memcpy(u->was, (const void *)(uintptr_t)u->psp, sizeof u->was);
    uint32_t *frame = (uint32_t *)(uintptr_t)to;
    memset(frame, 0, BOX_FRAME_BASIC);
    frame[5] = (uint32_t)(uintptr_t)tick_done | 1u;     // lr
    frame[6] = (uint32_t)(uintptr_t)u->tick & ~1u;
    frame[7] = 1u << 24;                                // Thumb, and nothing else (rule 6)
    u->stats.ticks++;
    u->regs.psp = to;
    u->regs.exc_return = BOX_EXC_BASIC;                 // the new frame holds no floating point registers
}

// Before the task goes on: is a tick due? A stop it hasn't been told of makes one, unless its last one still runs.
static void CORE1_FAST(tick_look)(core1_place_t *p, core1_user_t *u) {
    bool stop = p->stop;
    if (!stop)
        p->stop_seen = false;           // the last one was taken back (core1_place_stop_clear())
    if (!u->tick) {
        p->stop_seen = stop;            // it looks for itself
        return;
    }
    uint64_t now = time_us_64();
    if (now < p->look_at && stop == p->stop_seen)
        return;
    p->stop_seen = stop;
    p->look_at = now + (stop ? CORE1_USER_STOP_US : CORE1_USER_TICK_US);
    if (!u->busy)
        tick_enter(u);
}

static void CORE1_FAST(waits)(core1_place_t *p, uint8_t what) {
    p->waits++;
    __dmb();
    p->waiting = what;
}

// The task waits for core 0: until `*at` is `n` (ASK), or isn't any more (ROOM, which a stop ends too).
static void CORE1_FAST(wait_for)(core1_place_t *p, const volatile uint32_t *at, uint32_t n, bool room) {
    waits(p, room ? CORE1_WAIT_OUTPUT : CORE1_WAIT_CORE0);
    __dmb();                            // the word that it waits, before the look: core 0 rings for one that waits
    while (!p->mark && (*at == n) == room && !(room && p->stop))
        core1_place_wait(p, UINT64_MAX);
    p->waiting = CORE1_WAIT_NONE;
}

// A stop ends the sleep, and one asked before it is looked for by the task.
static void CORE1_FAST(sleep_to)(core1_place_t *p, uint64_t until) {
    waits(p, CORE1_WAIT_SLEEP);
    while (!p->mark && !p->stop && time_us_64() < until)
        core1_place_wait(p, until);
    p->waiting = CORE1_WAIT_NONE;
}

// The wait for a line is this code's, so core 0 can believe it (§3): the task runs nothing meanwhile. A stop doesn't end
// it: at a prompt core 0 answers a stop with "leave".
static void wait_for_line(core1_place_t *p, core1_user_t *u) {
    waits(p, CORE1_WAIT_LINE);
    core1_wake();                       // core 0 may hold a line back until it reads that
    __dmb();
    while (!p->mark) {
        bool leave = false;
        uint32_t line = u->line(u->mem, &leave);
        if (line != u->line_told || leave) {
            u->line_told = line;
            break;
        }
        core1_place_wait(p, UINT64_MAX);
    }
    p->waiting = CORE1_WAIT_NONE;
}

// One call of the task's, whose frame has been checked.
static core1_user_end_t CORE1_FAST(serve)(core1_place_t *p, core1_user_t *u, uint32_t *frame) {
    uint32_t what = frame[4];                           // r12
    if (u->serves && what != CALL_WAKE && what != CALL_ROOM)
        return CORE1_USER_BAD_CALL;     // it could sleep for ever, and core 0 would take that for others' turns
    if (what == CALL_NOW) {
        uint64_t now = time_us_64();
        frame[0] = (uint32_t)now;
        frame[1] = (uint32_t)(now >> 32);
    } else if (what == CALL_SLEEP) {
        sleep_to(p, (uint64_t)frame[1] << 32 | frame[0]);
    } else if (what == CALL_TICK_DONE && u->busy) {
        // Back to what the tick interrupted, with the frame's words as the hardware left them
        // (rule 4): the task could write them meanwhile, the program counter and the status word
        // too. The registers a function keeps are the ones the call's way in has just saved.
        memcpy((void *)(uintptr_t)u->psp, u->was, sizeof u->was);
        u->regs.psp = u->psp;
        u->regs.exc_return = u->exc_return;
        u->busy = false;
    } else if (what == CALL_LINE && u->line) {
        wait_for_line(p, u);
    } else if (what == CALL_WAKE) {
        u->stats.wakes++;               // first: at the wake core 0 goes by it
        __dmb();
        core1_wake();
    } else if (what == CALL_ASK && u->answered) {
        uint32_t n = frame[0];
        core1_wake();
        wait_for(p, u->answered(u->mem), n, false);
    } else if (what == CALL_ROOM && u->taken) {
        u->room_after = frame[0];
        __dmb();
        wait_for(p, u->taken(u->mem), frame[0], true);
    } else {
        return CORE1_USER_BAD_CALL;     // a tick's return with no tick among them (rule 5)
    }
    return CORE1_USER_FINE;
}

// The task runs, from call to call. This, and what a call and a wait go through, is in RAM (core1_statics.h).
static core1_user_end_t __attribute__((noinline)) CORE1_FAST(goes)(core1_place_t *p, core1_user_t *u, core1_span_t stack) {
    tick_look(p, u);
    for (;;) {
        // After a call only a stop, or one taken back, needs the look here: core1_place_go() comes back when the time is over.
        if (p->stop || p->stop_seen)
            tick_look(p, u);
        switch (core1_place_go(p, &u->regs)) {
        case BOX_LOOK:                  // it has asked for nothing: on it goes, unless it is marked
            if (p->mark)
                return CORE1_USER_CUT;
            tick_look(p, u);
            continue;
        case BOX_FAULT:
            u->fault = fault_taken();   // before another place's turn
            return CORE1_USER_FAULTED;
        case BOX_CALL:
            break;
        }
        // Its stack pointer is its own to set: the frame is read only once it is known to lie in
        // the stack.
        if (!box_frame(stack, u->regs.psp, u->regs.exc_return))
            return CORE1_USER_BAD_STACK;
        uint32_t *frame = (uint32_t *)(uintptr_t)u->regs.psp;
        u->stats.calls++;
        if (frame[4] == CALL_END) {
            u->stats.status = frame[0];
            return u->serves ? CORE1_USER_LEFT : CORE1_USER_FINE;
        }
        core1_user_end_t end = serve(p, u, frame);
        if (end != CORE1_USER_FINE)
            return end;
    }
}

static core1_user_end_t run(core1_place_t *p, core1_user_t *u) {
    const core1_mem_t *mem = u->mem;
    core1_span_t stack = stack_of(u);
    if (!box_sau_ok(NULL) || !box_faults_ok())
        return CORE1_USER_BAD_CHIP;

    // What the last user of the arena left: the task could read it. The beats say that it goes on.
    uint64_t t0 = time_us_64();
    for (size_t at = 0; at < mem->arena_len; at += CLEAR_STEP) {
        size_t n = mem->arena_len - at;
        core1_clear(mem->arena + at, n < CLEAR_STEP ? n : CLEAR_STEP);
        p->beats++;
        if (p->mark)
            return CORE1_USER_CUT;
        core1_place_pause(p);
    }
    u->stats.clear_us = (uint32_t)(time_us_64() - t0);
    for (uint32_t *w = (uint32_t *)(uintptr_t)stack.start; w < (uint32_t *)(uintptr_t)stack.end; w++)
        *w = STACK_PATTERN;             // (what was there is gone with it)
    u->painted = true;

    // All of its registers start at zero but r0.
    uint32_t *frame = (uint32_t *)(uintptr_t)(stack.end - BOX_FRAME_BASIC);
    memset(frame, 0, BOX_FRAME_BASIC);
    frame[0] = (uint32_t)(uintptr_t)u->arg;
    frame[5] = (uint32_t)(uintptr_t)leave | 1u;         // lr
    frame[6] = (uint32_t)(uintptr_t)u->entry & ~1u;
    frame[7] = 1u << 24;                                // Thumb
    u->regs = (box_regs_t){.psp = (uint32_t)(uintptr_t)frame, .exc_return = BOX_EXC_BASIC, .psplim = stack.start};
    if (u->tick)
        p->look_at = time_us_64() + CORE1_USER_TICK_US;
    return goes(p, u, stack);
}

void core1_user_entry(core1_place_t *p) {
    core1_user_t *u = p->arg;
    u->end = run(p, u);
#ifdef SOS_BOX_TEST
    core1_user_last = u->stats;
#endif
}

#endif
