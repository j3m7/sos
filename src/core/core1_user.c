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

// The runner's own, on core 1: in no region of the task's.
CORE1_PRIV static volatile uint32_t ended;
CORE1_PRIV static core1_user_stats_t stats;
CORE1_PRIV static core1_span_t priv_at;     // the privileged part of the stack while such a task has it
CORE1_PRIV static box_regs_t regs;          // the task's, while it stands still
CORE1_PRIV static volatile bool marked;     // core 0: the task is to be left

// The tick of a task without privilege (docs/design/script-box.md §3.1), and its wait for a line.
// The runner's and the alarm handler's, both on core 1; core 0 reads `in_line` and, with core 1
// held, clears `on`.
CORE1_PRIV static struct {
    void (*fn)(void);                   // the kind's tick, which the task runs itself; NULL: it has none to run
    core1_span_t stack;                 // the task's part of the stack
    volatile bool on;                   // such a task runs: a tick that is due comes here
    volatile bool busy;                 // its tick's function runs, or is about to: one at a time
    volatile bool noted;                // a tick came while the runner had the core: before the task goes on
    uint32_t psp, exc_return;           // what the tick interrupted: where, and the frame's kind
    uint32_t was[BOX_FRAME_BASIC / 4];  // ... and that frame's own words, as the hardware wrote them
    uint32_t line;                      // the last line the task was told of (the kind's `line`)
    volatile bool in_line;
} tk;

const core1_user_stats_t *core1_user_stats(void) {
    return &stats;
}

core1_user_end_t core1_user_ended(void) {
    return (core1_user_end_t)ended;
}

void core1_user_say(core1_user_end_t e) {
    __dmb();
    ended = e;
    __dsb();
    core1_wake();
}

void core1_user_leave(void) {
    marked = true;
    box_ring();
}

void core1_user_forget(void) {
    ended = CORE1_USER_FINE;
    marked = false;
    tk.on = tk.in_line = false;         // a task that was cut off left them as they were
    priv_at = (core1_span_t){0};        // ... and one that core 0 reset without a cut, this
}

bool core1_user_in_line(void) {
    return tk.in_line;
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

// --- the runner --------------------------------------------------------------------------------------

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

// Core 0, with core 1 held or reset: the runner never got to the end. How
// deep the privileged part went is still there to read: a fault's handler runs on it too.
void core1_user_cut(void) {
    if (priv_at.end)
        stats.stack_priv = deepest(priv_at);
    priv_at = (core1_span_t){0};
}

// --- the tick (§3.1) -----------------------------------------------------------------------------------

// The task runs the kind's tick next, on a frame of its own below the one at `psp`, and comes back by
// tick_done's call. The handler, or the runner for a tick it noted. 0: skipped (rule 2), nothing is
// changed. What was interrupted is kept here, not on the task's stack (rule 3): its frame's words are
// the task's to write while the function runs.
static uint32_t tick_enter(uint32_t psp, uint32_t exc_return) {
    uint32_t to = core1_user_tick_at(tk.stack, psp, exc_return);
    if (!to) {
        stats.ticks_skipped++;
        return 0;
    }
    tk.busy = true;
    tk.psp = psp;
    tk.exc_return = exc_return;
    memcpy(tk.was, (const void *)(uintptr_t)psp, sizeof tk.was);
    uint32_t *frame = (uint32_t *)(uintptr_t)to;
    memset(frame, 0, BOX_FRAME_BASIC);
    frame[5] = (uint32_t)(uintptr_t)tick_done | 1u;     // lr
    frame[6] = (uint32_t)(uintptr_t)tk.fn & ~1u;
    frame[7] = 1u << 24;                                // Thumb, and nothing else (rule 6)
    stats.ticks++;
    return to;
}

bool core1_user_ticks(void) {
    return tk.on;
}

// From the alarm's handler, for a tick that is due. Only a tick that interrupted the task itself is
// delivered from here (rule 1): thread mode on the process stack, by the handler's own return value,
// which the hardware made. Anything else is the runner serving a call, or the switch between the two.
uint32_t core1_user_tick(uint32_t exc_return) {
    core1_user_tick_way_t way = core1_user_tick_way(tk.fn != NULL, tk.busy, exc_return);
    if (way == CORE1_USER_TICK_NOTE)
        tk.noted = true;
    if (way != CORE1_USER_TICK_ENTER)
        return exc_return;
    uint32_t psp;
    __asm volatile("mrs %0, psp" : "=r"(psp));
    uint32_t to = tick_enter(psp, exc_return);
    if (!to)
        return exc_return;
    __asm volatile("msr psp, %0" : : "r"(to));
    return BOX_EXC_BASIC;               // the new frame holds no floating point registers
}

// The task waits for core 0: until `*at` is `n` (ASK), or isn't any more (ROOM, which a stop ends too). An
// event left from before only makes it look once more.
static void wait_for(const volatile uint32_t *at, uint32_t n, bool room) {
    while (!marked && (*at == n) == room && !(room && core1_stop_asked()))
        __wfe();
}

core1_user_end_t CORE1_FAST(core1_user_run)(const core1_kind_t *k, void *arg, core1_span_t stack,
                                core1_span_t stack_priv, const core1_mem_t *mem) {
    void (*entry)(void *) = k->entry;
    stats = (core1_user_stats_t){0};
    if (!box_sau_ok(NULL))
        return CORE1_USER_BAD_CHIP;

    // What the last user of the arena left: the task could read it. The beats say that it goes on.
    uint64_t t0 = time_us_64();
    for (size_t at = 0; at < mem->arena_len; at += CLEAR_STEP) {
        size_t n = mem->arena_len - at;
        memset(mem->arena + at, 0, n < CLEAR_STEP ? n : CLEAR_STEP);
        core1_pulse.beats++;
    }
    stats.clear_us = (uint32_t)(time_us_64() - t0);

    paint_below(stack_priv);
    priv_at = stack_priv;
    // This stack is the runner's and the handlers' from here on. Below its part is the task's, which
    // privileged code may write: a limit, so that going too deep is a fault and not a write there.
    uint32_t limit;                     // the whole stack's, since core 1's launch: for the next task again
    __asm volatile("mrs %0, msplim" : "=r"(limit));
    __asm volatile("msr msplim, %0" : : "r"(stack_priv.start));
    box_switch_init(true);

    // All of its registers start at zero but r0.
    uint32_t *frame = (uint32_t *)(uintptr_t)(stack.end - BOX_FRAME_BASIC);
    memset(frame, 0, BOX_FRAME_BASIC);
    frame[0] = (uint32_t)(uintptr_t)arg;
    frame[5] = (uint32_t)(uintptr_t)leave | 1u;         // lr
    frame[6] = (uint32_t)(uintptr_t)entry & ~1u;
    frame[7] = 1u << 24;                                // Thumb
    regs = (box_regs_t){.psp = (uint32_t)(uintptr_t)frame, .exc_return = BOX_EXC_BASIC, .psplim = stack.start};
    tk.fn = k->tick == core1_tick_nothing ? NULL : k->tick;
    tk.stack = stack;
    tk.busy = tk.noted = tk.in_line = false;
    tk.line = 0;
    tk.on = true;
    if (k->tick)
        core1_tick_start(k->tick);      // its first tick comes at once, and is noted
    core1_user_end_t end = CORE1_USER_FINE;
    while (end == CORE1_USER_FINE) {
        uint32_t rings = box_rings();                   // before the look at the mark
        if (marked) {
            end = CORE1_USER_CUT;
            break;
        }
        // A tick that came while this code had the core: the task runs its function first.
        if (tk.noted && !tk.busy) {
            tk.noted = false;
            uint32_t to = tick_enter(regs.psp, regs.exc_return);
            if (to) {
                regs.psp = to;
                regs.exc_return = BOX_EXC_BASIC;
            }
        }
        box_back_t back = box_go(&regs, rings);
        if (back == BOX_LOOK)           // it has asked for nothing: on it goes, unless it is marked
            continue;
        if (back == BOX_FAULT) {
            end = CORE1_USER_FAULTED;
            break;
        }
        // Its stack pointer is its own to set: the frame is read only once it is known to lie in
        // the stack part.
        if (!box_frame(stack, regs.psp, regs.exc_return)) {
            end = CORE1_USER_BAD_STACK;
            break;
        }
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
        } else if (what == CALL_TICK_DONE && tk.busy) {
            // Back to what the tick interrupted, with the frame's words as the hardware left them
            // (rule 4): the task could write them meanwhile, the program counter and the status word
            // too. The registers a function keeps are the ones the call's way in has just saved.
            memcpy((void *)(uintptr_t)tk.psp, tk.was, sizeof tk.was);
            regs.psp = tk.psp;
            regs.exc_return = tk.exc_return;
            tk.busy = false;
        } else if (what == CALL_LINE && k->line) {
            // The wait for a line is this code's, so core 0 can believe it (§3): the task runs
            // nothing while `in_line` is set. The call's own event is taken first, as for a sleep;
            // core 0 writes its word and then wakes this core, so the look after a wake sees it.
            // A stop doesn't end it: at a prompt core 0 answers a stop with "leave", as it always did.
            tk.in_line = true;
            core1_wake();                       // core 0 may hold a line back until this is set
            __wfe();
            for (;;) {
                bool leave = false;
                uint32_t line = k->line(mem, &leave);
                if (line != tk.line || leave) {
                    tk.line = line;
                    break;
                }
                if (marked)                     // the ring woke this core; seen above
                    break;
                __wfe();
            }
            tk.in_line = false;
        } else if (what == CALL_WAKE) {
            core1_wake();
        } else if (what == CALL_ASK && k->answered) {
            core1_wake();
            wait_for(k->answered(mem), frame[0], false);
        } else if (what == CALL_ROOM && k->taken) {
            wait_for(k->taken(mem), frame[0], true);
        } else {
            end = CORE1_USER_BAD_CALL;          // a tick's return with no tick among them (rule 5)
        }
    }
    // However it ended.
    if (k->tick)
        core1_tick_stop();
    tk.on = tk.in_line = false;
    __asm volatile("msr msplim, %0" : : "r"(limit));
    stats.stack_priv = deepest(stack_priv);
    priv_at = (core1_span_t){0};
    return end;
}

#endif
