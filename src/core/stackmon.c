// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/stackmon.h"

#include <stdint.h>

#ifdef SOS_TEST_COMMANDS
#include "hardware/sync.h"
#endif
#ifdef SOS_STACK_TRACE
#include "hardware/regs/addressmap.h"
#include "hardware/regs/sio.h"
#endif

#define PATTERN 0x5a5aa5a5u

extern uint32_t __StackBottom[], __StackTop[];   // the region's ends (linker script)

#ifdef SOS_STACK_TRACE
static void trace_arm(void);
#endif

void __attribute__((noinline)) stackmon_paint(void) {
    uint32_t here;
    // Leave a margin below the current frame for this function and anything an interrupt pushes.
    uint32_t *limit = (uint32_t *)(((uintptr_t)&here - 256) & ~3u);
    for (uint32_t *p = __StackBottom; p < limit; p++)
        *p = PATTERN;
#ifdef SOS_STACK_TRACE
    trace_arm();
#endif
}

#ifdef SOS_TEST_COMMANDS
size_t __attribute__((noinline)) stackmon_repaint(void) {
    size_t before = stackmon_peak();
    uint32_t here;
    // The same margin as at boot, below this frame. With interrupts off nothing else uses the
    // stack below it while it is painted; an interrupt taken afterwards counts in the new peak,
    // as it should.
    uint32_t *limit = (uint32_t *)(((uintptr_t)&here - 256) & ~3u);
    uint32_t saved = save_and_disable_interrupts();
    for (uint32_t *p = __StackBottom; p < limit; p++)
        *p = PATTERN;
    restore_interrupts(saved);
#ifdef SOS_STACK_TRACE
    stack_trace_reset();
#endif
    return before;
}

static bool armed;                          // `mem stack sync`: the next mail sync's request

void stackmon_arm(void) {
    armed = true;
}

bool stackmon_take_arm(void) {
    bool was = armed;
    armed = false;
    return was;
}
#endif

size_t stackmon_peak(void) {
    const uint32_t *p = __StackBottom;
    while (p < __StackTop && *p == PATTERN)
        p++;
    return (size_t)((uintptr_t)__StackTop - (uintptr_t)p);
}

size_t stackmon_size(void) {
    return (size_t)((uintptr_t)__StackTop - (uintptr_t)__StackBottom);
}

size_t stackmon_room(void) {
    uintptr_t sp, lim;
    __asm volatile("mov %0, sp" : "=r"(sp));
    __asm volatile("mrs %0, msplim" : "=r"(lim));
    if (sp < (uintptr_t)__StackBottom || sp > (uintptr_t)__StackTop)
        return SIZE_MAX;                    // not core 0's stack
    if (!lim)
        lim = (uintptr_t)__StackBottom;     // no guard set: the region's end
    return sp > lim ? (size_t)(sp - lim) : 0;
}

#ifdef SOS_STACK_TRACE
// --- attribution (stackmon.h, SOS_STACK_TRACE) ------------------------------------------------
//
// The hooks run on every call of every instrumented function, on both cores, in interrupts and
// while flash is off (a flash write runs from RAM with XIP disabled): so they and what they touch
// are in RAM, they call nothing (no memcpy: the copies are loops the compiler is told not to turn
// into calls), and they do nothing until stackmon_paint() has armed them, on core 1, or on any
// stack but core 0's main one (the fault handler's own stack, for one). Interrupts are off for
// the few instructions that change the list, so an interrupt's calls go on top of the thread's.

#define TRACE_MAX 96
#define TRACE_ARMED 0x57ac7aceu
#define TRACE_RAM __attribute__((no_instrument_function, noinline, used, \
                                 section(".time_critical.stacktrace"), \
                                 optimize("no-tree-loop-distribute-patterns")))
#define TRACE_TRAMPOLINE __attribute__((naked, no_instrument_function, used, \
                                        section(".time_critical.stacktrace")))

typedef struct {
    uintptr_t fn, site, sp;
} trace_entry_t;

typedef struct {
    trace_entry_t e[TRACE_MAX];
    unsigned n;
    bool truncated;
    uintptr_t sp;                           // its deepest stack pointer; UINTPTR_MAX: none yet
} trace_snap_t;

static trace_entry_t live[TRACE_MAX];       // the calls open now, outermost first
static unsigned live_n;
// Calls open now below the list's last entry that it had no room for: their exits pop nothing.
static unsigned live_dropped;
static trace_snap_t snaps[2];               // by stack_trace_kind_t
// The thread snapshot was taken at the same entry as the "any" one: the deepest point had no
// interrupt active. Not a comparison of depths: an interrupt can reach a depth first and thread
// code the same depth later, and their chains differ.
static bool snaps_same;
static volatile bool frozen;
// A value, not a flag: nothing before main() can leave it set by chance.
static volatile uint32_t trace_armed;

#define CORE_NUM (*(volatile const uint32_t *)(SIO_BASE + SIO_CPUID_OFFSET))

static inline __attribute__((always_inline, no_instrument_function)) uint32_t trace_lock(void) {
    uint32_t pm;
    __asm volatile("mrs %0, primask\n cpsid i" : "=r"(pm) : : "memory");
    return pm;
}

static inline __attribute__((always_inline, no_instrument_function)) void trace_unlock(uint32_t pm) {
    __asm volatile("msr primask, %0" : : "r"(pm) : "memory");
}

// The stack pointer first: the bounds are addresses the linker gave, so nothing is read for a
// call on another stack. A script's interpreter on core 1 runs without privilege on the Plus 2 W
// (core/core1_user.h) and may read neither the word below nor the core's number.
static inline __attribute__((always_inline, no_instrument_function)) bool trace_ours(uintptr_t sp) {
    return sp >= (uintptr_t)__StackBottom && sp <= (uintptr_t)__StackTop &&
           trace_armed == TRACE_ARMED && CORE_NUM == 0;
}

static inline __attribute__((always_inline, no_instrument_function))
void trace_take(trace_snap_t *s, unsigned n, bool truncated, uintptr_t sp) {
    for (unsigned i = 0; i < n; i++) {
        s->e[i].fn = live[i].fn;
        s->e[i].site = live[i].site;
        s->e[i].sp = live[i].sp;
    }
    s->n = n;
    s->truncated = truncated;
    s->sp = sp;
}

void stack_trace_enter(void *fn, void *site, uintptr_t sp);
void stack_trace_exit(void *fn, uintptr_t sp);

// GCC calls these in each instrumented function: the entry after its prologue, the exit before
// its epilogue, so the stack pointer is the function's, its frame included. The trampolines pass
// it on unchanged, with the return address left for the C half.
TRACE_TRAMPOLINE void __cyg_profile_func_enter(void *fn, void *site) {
    (void)fn;
    (void)site;
    __asm volatile("mov r2, sp\n"
                   "b stack_trace_enter\n");
}

TRACE_TRAMPOLINE void __cyg_profile_func_exit(void *fn, void *site) {
    (void)fn;
    (void)site;
    __asm volatile("mov r1, sp\n"
                   "b stack_trace_exit\n");
}

TRACE_RAM void stack_trace_enter(void *fn, void *site, uintptr_t sp) {
    if (!trace_ours(sp))
        return;
    uint32_t ipsr;
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    uint32_t pm = trace_lock();
    unsigned n = live_n;
    // A call above this one that left without its exit (a longjmp past it) is no longer open:
    // its stack pointer is below this one's. An equal one is a function inlined into its
    // caller, which shares the caller's frame. What this misses: a longjmp out of g back into its
    // caller f leaves g's entry, and f's next call h prunes it only if h's frame is smaller than
    // g's. Otherwise g stays in the chain between f and h (as if inlined into f there, when the
    // frames are equal) until an entry above it. Only Lua longjmps, and it runs on core 1.
    if (n && live[n - 1].sp < sp) {
        do
            n--;
        while (n && live[n - 1].sp < sp);
        live_dropped = 0;                   // they were below the last entry, so gone too
    }
    // The same function at the same stack pointer as the top can't be open twice (a call needs
    // a frame; a function isn't inlined into itself): the top is a leftover whose exit didn't
    // come, and this entry takes its place.
    if (n && live[n - 1].fn == (uintptr_t)fn && live[n - 1].sp == sp)
        n--;
    bool kept = n < TRACE_MAX;
    if (kept) {
        live[n].fn = (uintptr_t)fn;
        live[n].site = (uintptr_t)site;
        live[n].sp = sp;
        n++;
    } else {
        live_dropped++;
    }
    live_n = n;
    if (!frozen) {
        bool any = sp < snaps[STACK_TRACE_ANY].sp;
        bool thread = !(ipsr & 0x1ffu) && sp < snaps[STACK_TRACE_THREAD].sp;
        if (any)
            trace_take(&snaps[STACK_TRACE_ANY], n, !kept, sp);
        if (thread)
            trace_take(&snaps[STACK_TRACE_THREAD], n, !kept, sp);
        if (any || thread)
            snaps_same = any && thread;
    }
    trace_unlock(pm);
}

TRACE_RAM void stack_trace_exit(void *fn, uintptr_t sp) {
    if (!trace_ours(sp))
        return;
    uint32_t pm = trace_lock();
    unsigned n = live_n;
    if (live_dropped) {
        // While calls the list had no room for are open, they are the innermost: the exit is
        // one of theirs.
        live_dropped--;
    } else {
        // GCC calls the exit hook either before the epilogue (the stack pointer as at entry) or
        // as a tail call after it (the caller's, above it): the function's own entry is the most
        // recent one of it at or below this stack pointer. What is above it was called from it
        // and is over too, though some of it never ran its exit (a handler left another way).
        bool found = false;
        for (unsigned i = n; i-- > 0;) {
            if (live[i].fn == (uintptr_t)fn && live[i].sp <= sp) {
                live_n = i;
                found = true;
                break;
            }
            if (live[i].sp > sp)
                break;                      // past its level: it isn't in the list
        }
        // Its own, with the stack lower at its exit (alloca).
        if (!found && n && live[n - 1].fn == (uintptr_t)fn && sp < live[n - 1].sp)
            live_n = n - 1;
    }
    // Anything else (a call entered before the hooks were armed) leaves the list as it is.
    trace_unlock(pm);
}

static void __attribute__((no_instrument_function)) trace_arm(void) {
    live_n = 0;
    live_dropped = 0;
    for (int k = 0; k < 2; k++) {
        snaps[k].n = 0;
        snaps[k].sp = UINTPTR_MAX;
    }
    trace_armed = TRACE_ARMED;
}

void stack_trace_freeze(bool f) {
    frozen = f;
}

stack_trace_info_t stack_trace_info(stack_trace_kind_t kind) {
    uint32_t pm = trace_lock();
    const trace_snap_t *s = &snaps[kind];
    stack_trace_info_t info = {
        .depth = s->sp == UINTPTR_MAX ? 0 : (size_t)((uintptr_t)__StackTop - s->sp),
        .frames = s->n,
        .truncated = s->truncated,
        .same = snaps_same,
    };
    trace_unlock(pm);
    return info;
}

bool stack_trace_frame(stack_trace_kind_t kind, size_t i, stack_trace_frame_t *out) {
    uint32_t pm = trace_lock();
    const trace_snap_t *s = &snaps[kind];
    bool ok = i < s->n;
    if (ok) {
        out->fn = s->e[i].fn;
        out->site = s->e[i].site;
        out->depth = (size_t)((uintptr_t)__StackTop - s->e[i].sp);
    }
    trace_unlock(pm);
    return ok;
}

void stack_trace_reset(void) {
    uint32_t pm = trace_lock();
    for (int k = 0; k < 2; k++) {
        snaps[k].n = 0;
        snaps[k].truncated = false;
        snaps[k].sp = UINTPTR_MAX;
    }
    snaps_same = false;
    trace_unlock(pm);
}
#endif
