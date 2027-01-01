// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's side of a native program: privileged, between the program's calls. See run.h. Each wait is a turn for the
// program in the other place (core/core1_places.h).

#include "native/run.h"

#include <string.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/core1.h"
#include "core/core1_clear.h"
#include "core/core1_mem.h"
#include "core/core1_places.h"
#include "core/fault.h"

// load_fix(), alone in its section, and in it the call it returns to (load_fix.c).
extern const uint8_t __start_native_fix[], __stop_native_fix[];
extern const uint8_t native_fix_back[];
#define CLEAR_STEP (64 * 1024u)

core1_span_t native_fix_at(void) {
    return (core1_span_t){ (uint32_t)(uintptr_t)__start_native_fix, (uint32_t)(uintptr_t)__stop_native_fix };
}

// Until core 0 has done something, or asks for a stop.
static bool wait_for(core1_place_t *p, const native_task_t *t, native_stage_t stage) {
    p->waits++;
    p->waiting = CORE1_WAIT_CORE0;
    __dmb();                            // before the look: core 0 rings only for one that waits
    while (t->stage != stage && !core1_place_leaves(p))
        core1_place_wait(p, UINT64_MAX);
    p->waiting = CORE1_WAIT_NONE;
    __dmb();
    return t->stage == stage;
}

// Not now: `out` is full, or holds what went to the other file.
static bool must_wait(const native_task_t *t, bool err) {
    uint32_t used = t->head - t->tail;
    return used == NATIVE_OUT || (used && err != t->err);
}

// All of it, waiting for room; false when a stop came.
static bool print(core1_place_t *p, native_task_t *t, const char *s, uint32_t n, bool err) {
    while (n) {
        if (must_wait(t, err)) {
            p->waits++;
            p->waiting = CORE1_WAIT_OUTPUT;
            __dmb();                    // (as above)
            while (must_wait(t, err) && !core1_place_leaves(p))
                core1_place_wait(p, UINT64_MAX);
            p->waiting = CORE1_WAIT_NONE;
            if (core1_place_leaves(p))
                return false;
            continue;
        }
        uint32_t room = NATIVE_OUT - (t->head - t->tail);
        if (room > n)
            room = n;
        t->err = err;
        __dmb();                        // core 0's reads of what was there ended before its `tail`
        for (uint32_t i = 0; i < room; i++)
            t->aside->out[(t->head + i) % NATIVE_OUT] = s[i];
        __dmb();
        t->head += room;
        core1_wake();
        s += room;
        n -= room;
    }
    return true;
}

// Core 0's answer to a call, its data where the program wants it; false when a stop came.
static bool ask(core1_place_t *p, native_task_t *t, native_look_t *w) {
    uint8_t *to = t->aside->data;
    for (int i = 0; i < 2; i++) {       // their sum is at most SOS_IO_MAX (native_look())
        if (w->in[i].len)
            memcpy(to, (const void *)(uintptr_t)w->in[i].at, w->in[i].len);
        to += w->in[i].len;
    }
    t->req = w->req;
    __dmb();
    t->mail = NATIVE_ASKED;
    p->waits++;
    p->waiting = CORE1_WAIT_CORE0;
    loop_wake(native_file_call(&w->req) ? WAKE_FILE_CALL : WAKE_CORE1);
    __dmb();                            // (as above)
    while (t->mail != NATIVE_ANSWERED && !core1_place_leaves(p))
        core1_place_wait(p, UINT64_MAX);
    p->waiting = CORE1_WAIT_NONE;
    if (t->mail != NATIVE_ANSWERED)
        return false;                   // core 0 may be at it: neither is touched again
    __dmb();
    w->value = t->ans.value;
    if (t->ans.len > w->out.len)
        w->value = -SOS_EIO;            // never: core 0 was told how much
    else if (t->ans.len)
        memcpy((void *)(uintptr_t)w->out.at, t->aside->data, t->ans.len);
    t->mail = NATIVE_NO_MAIL;
    return true;
}

static bool nap(core1_place_t *p, uint64_t us) {
    uint64_t now = time_us_64(), until = us < UINT64_MAX - now ? now + us : UINT64_MAX;
    bool came = true;
    p->waiting = CORE1_WAIT_SLEEP;
    while (time_us_64() < until) {
        if (core1_place_leaves(p)) {
            came = false;
            break;
        }
        core1_place_wait(p, until);
    }
    p->waiting = CORE1_WAIT_NONE;
    return came;
}

// Registers for a start at `entry` with the stack at `top`: all zero but `a`, r0 to r3, lr and r9.
static void begin(native_task_t *t, uint32_t entry, uint32_t top, uint32_t back, const uint32_t a[4],
                  uint32_t r9) {
    uint32_t *frame = (uint32_t *)(uintptr_t)(top - BOX_FRAME_BASIC);
    memset(frame, 0, BOX_FRAME_BASIC);
    memcpy(frame, a, 4 * sizeof *a);
    frame[5] = back;                    // lr
    frame[6] = entry & ~1u;
    frame[7] = 1u << 24;                // Thumb
    t->regs = (box_regs_t){ .psp = (uint32_t)(uintptr_t)frame, .exc_return = BOX_EXC_BASIC,
                            .psplim = t->at.stack_low };
    t->regs.r4_r11[9 - 4] = r9;
}

// The program goes on until its next call. False: it is over, and *end says how.
static bool go(core1_place_t *p, native_task_t *t, native_end_t *end) {
    switch (core1_place_go(p, &t->regs)) {
    case BOX_FAULT:
        t->fault = fault_taken();
        *end = NATIVE_FAULTED;
        return false;
    case BOX_LOOK:                      // marked: core 0 wants it gone
        *end = NATIVE_CUT;
        return false;
    case BOX_CALL:
        break;
    }
    *end = NATIVE_BAD_STACK;
    // Anywhere in its memory but where it may not go itself. (The chip's limit keeps a program's stack above stack_low: begin().)
    const uint32_t frame = box_frame(t->at.mem.data, t->regs.psp, t->regs.exc_return);
    return frame && box_may(&t->at.mem, t->regs.psp, frame, true);
}

// Zeros from `at` to `end`, whose length the program's file may choose: in steps, each with a turn for the others after it.
// The beats say that it goes on. Whole lines go past the cache (core1_clear()), the odd bytes at both ends on their own.
// False when a stop came.
static bool clear(core1_place_t *p, uint32_t at, uint32_t end) {
    while (at < end) {
        uint32_t n = end - at, odd = at % CORE1_MEM_ALIGN;
        if (odd)
            n = n < CORE1_MEM_ALIGN - odd ? n : CORE1_MEM_ALIGN - odd;
        else if (n > CLEAR_STEP)
            n = CLEAR_STEP;
        else if (n > CORE1_MEM_ALIGN)
            n -= n % CORE1_MEM_ALIGN;
        core1_clear((void *)(uintptr_t)at, n);
        at += n;
        core1_pulse.beats++;
        p->beats++;
        if (core1_place_leaves(p))
            return false;
        core1_place_pause(p);
    }
    return true;
}

// What isn't cleared yet, up to `to` at least: zeros first, then the program may go there. In steps of CLEAR_STEP, as it will ask
// again. False when a stop came: it never runs again then.
static bool open_up(core1_place_t *p, native_task_t *t, uint32_t to) {
    load_t *l = &t->at;
    const uint32_t from = l->mem.gap.start, end = l->mem.gap.end;
    if (from >= end || to <= from)
        return true;
    const uint32_t steps = (to - from - 1) / CLEAR_STEP + 1;
    to = steps > (end - from) / CLEAR_STEP ? end : from + steps * CLEAR_STEP;
    if (!clear(p, from, to))
        return false;
    __dmb();
    l->mem.gap = to < end ? (core1_span_t){ to, end } : (core1_span_t){0};
    if (!box_regions(&p->table, &l->mem, (core1_span_t){0}))
        return false;                   // never: it needs no more regions than before
    core1_place_table(p);
    return true;
}

// The addresses are in: the program itself, from its first instruction to its end.
static native_end_t run_program(core1_place_t *p, native_task_t *t, uint32_t r9) {
    native_end_t end;
    load_t *l = &t->at;
    if (!box_regions(&p->table, &l->mem, (core1_span_t){0}))
        return NATIVE_BAD_CHIP;         // never: the last one had one more
    core1_place_table(p);
    if (!clear(p, l->stack_low, l->stack_top))
        return NATIVE_STOPPED;

    begin(t, l->entry, l->stack_top, 0, (uint32_t[4]){ t->argc, t->argv, t->envp, p->doubles ? SOS_HAS_DOUBLES : 0 }, r9);
    for (;;) {
        if (core1_place_leaves(p))
            return NATIVE_STOPPED;
        if (!go(p, t, &end))
            return end;
        uint32_t *frame = (uint32_t *)(uintptr_t)t->regs.psp;
        uint32_t was[BOX_FRAME_BASIC / 4];      // r0 to r3, r12, lr, pc, xPSR
        memcpy(was, frame, sizeof was);
        if (t->regs.psp >= l->stack_low && t->regs.psp < (t->low_sp ? t->low_sp : l->stack_top))    // it may have a stack elsewhere
            t->low_sp = t->regs.psp;
        native_use_copy(&l->mem, t->use_at, &t->use);
        native_look_t w = native_look(&l->mem, was[4], was);
        if (w.what == NATIVE_EXIT) {
            t->status = w.value;
            return NATIVE_EXITED;
        }
        bool stopped = false;
        switch (w.what) {
        case NATIVE_PRINT:
            stopped = !print(p, t, (const char *)(uintptr_t)w.at, w.len, w.value == 2);
            w.value = (int32_t)w.len;
            break;
        case NATIVE_ASK:
            stopped = !ask(p, t, &w);
            break;
        case NATIVE_TTY:
            w.value = (uint32_t)w.value < 3 && t->tty[w.value];
            break;
        case NATIVE_CLOCK: {
            int64_t now = (int64_t)time_us_64();
            memcpy((void *)(uintptr_t)w.at, &now, sizeof now);
            break;
        }
        case NATIVE_HEAP:
            memcpy((void *)(uintptr_t)w.at, (uint32_t[2]){ t->at.heap, t->at.stack_low }, 2 * sizeof(uint32_t));
            if (w.use)
                t->use_at = w.use;
            if (w.value)
                w.value = (int32_t)(l->mem.gap.start ? l->mem.gap.start : l->stack_low);
            else
                stopped = !open_up(p, t, l->stack_low);     // one that knows nothing of it: as it always was
            break;
        case NATIVE_HEAP_TO:
            if (w.at > l->stack_low) {
                if (w.at > t->refused)
                    t->refused = w.at;
                w.value = -SOS_ENOMEM;
                break;
            }
            stopped = !open_up(p, t, w.at);
            w.value = (int32_t)(l->mem.gap.start ? l->mem.gap.start : l->stack_low);
            break;
        case NATIVE_SAYS_CUT:
            t->output_cut = true;
            break;
        case NATIVE_SLEEP:
            stopped = !nap(p, w.us);
            break;
        case NATIVE_ANSWER:
        case NATIVE_EXIT:
            break;
        }
        if (stopped)
            return NATIVE_STOPPED;
        // All of it again: the program may have had the answer put over it, for a pc and xPSR of its choice.
        was[0] = (uint32_t)w.value;
        memcpy(frame, was, sizeof was);
    }
}

#ifdef SOS_SHARED_LIBS
// As below, for a program with libraries: link_fix() finds the names and puts all addresses in.
static native_end_t run_linked(core1_place_t *p, native_task_t *t) {
    native_end_t end;
    load_t *l = &t->at;
    uint32_t top = (l->stack_top - sizeof(link_fix_t)) & ~7u;
    link_fix_t *f = (link_fix_t *)(uintptr_t)top;
    link_fixes(f, l, &t->aside->libs);
    if (l->mem.gap.start)
        f->heap_end = l->mem.gap.start;
    begin(t, (uint32_t)(uintptr_t)link_fix, top, (uint32_t)(uintptr_t)native_fix_back | 1, (uint32_t[4]){ top }, 0);
    if (!go(p, t, &end))
        return end;
    // All of this is the box's word, each read once. It can only choose words, its own r9, and how much of its memory it does without.
    uint32_t bad = *(volatile uint32_t *)(uintptr_t)t->regs.psp, r9 = f->module[0].r9;
    uint32_t module = *(volatile uint32_t *)&f->at, name = *(volatile uint32_t *)&f->name, heap = *(volatile uint32_t *)&f->heap;
    t->module = module <= t->aside->libs.n ? module : 0;
    if (bad == LINK_MISSING) {
        uint32_t n = 0;
        for (; n < NATIVE_NAME - 1 && box_may(&l->mem, name + n, 1, false); n++)
            if (!(t->aside->data[n] = *(const uint8_t *)(uintptr_t)(name + n)))
                break;
        t->aside->data[n] = 0;
        return NATIVE_MISSING;
    }
    if (bad)
        return bad == LINK_NOT_OURS ? NATIVE_NOT_OUR_TWO : bad == LINK_NO_ROOM ? NATIVE_NO_ROOM : NATIVE_DAMAGED;
    if (heap % 8 || heap < l->heap || heap > (l->mem.gap.start ? l->mem.gap.start : l->stack_low))
        return NATIVE_DAMAGED;
    l->heap = heap;
    return run_program(p, t, r9);
}
#endif

static native_end_t run(core1_place_t *p, native_task_t *t) {
    native_end_t end;
    load_t *l = &t->at;
    if (!box_sau_ok(NULL) || !box_faults_ok())
        return NATIVE_BAD_CHIP;
    // What the last user left. The code region is core 0's to clear.
    const core1_span_t later = native_gap(l, t->cleared);
    if (!clear(p, l->mem.data.start, later.start ? later.start : l->mem.data.end) || (later.start && !clear(p, later.end, l->mem.data.end)))
        return NATIVE_STOPPED;
    __dmb();
    t->stage = NATIVE_READY;
    core1_wake();
    if (!wait_for(p, t, NATIVE_LOADED))
        return NATIVE_STOPPED;

    // Exactly what wasn't cleared above, whatever the layout says by now. Nothing was loaded there: load_apart().
    l->mem.gap = later;
    // Now it is known where the code lies. This code can't write there from here on.
    if (!box_regions(&p->table, &l->mem, native_fix_at()))
        return NATIVE_BAD_CHIP;         // never: the loader laid it out for this
    core1_place_table(p);

    __dsb();
    __isb();                            // the code was written as data

#ifdef SOS_SHARED_LIBS
    if (t->aside->libs.n)
        return run_linked(p, t);
#endif
    // The addresses, put in by load_fix() as the program would run. Its description lies on the stack,
    // and the first call is its end: the program's own code hasn't run. The program never sees the routine's region.
    uint32_t top = (l->stack_top - sizeof(load_fix_t)) & ~7u;
    load_fix_t *f = (load_fix_t *)(uintptr_t)top;
    *f = load_fixes(l, (uint8_t *)(uintptr_t)l->mem.code.start);
    begin(t, (uint32_t)(uintptr_t)load_fix, top, (uint32_t)(uintptr_t)native_fix_back | 1, (uint32_t[4]){ top }, 0);
    if (!go(p, t, &end))
        return end;
    uint32_t bad = *(uint32_t *)(uintptr_t)t->regs.psp;     // which of the two only chooses the words
    if (bad)
        return bad == 2 ? NATIVE_NOT_OUR_TWO : NATIVE_DAMAGED;
    uint32_t r9 = f->r9;                // the box may have written anything here: a register of its own, which nothing else reads
    return run_program(p, t, r9);
}

void native_entry(core1_place_t *p) {
    native_task_t *t = p->arg;
    native_end_t end = run(p, t);
    // However it ended, its memory is still there, and nobody else's.
    if (native_use_copy(&t->at.mem, t->use_at, &t->use))
        t->stack_used = end == NATIVE_FAULTED && (t->fault.cfsr & CFSR_STKOF) ? t->at.stack_top - t->at.stack_low
                                                                             : native_stack_used(&t->at, t->low_sp);
    __dmb();
    t->end = end;
}
