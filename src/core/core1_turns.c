// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's side of core/core1_places.h: whose turn it is.
//
// The loop that gives the turns stays on core 1's own stack. A place's code runs on the place's small one, from its start
// to its end, with its waits as loops. Between the two there is one switch, core1_turn(). Interrupts come on whichever
// stack is in use; the program's own is never one of them.

#include "core/core1_places.h"

#ifdef CORE1_MPU

#include <string.h>

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/core1_statics.h"
#include "core/core1_tick.h"
#include "core/fault.h"

CORE1_PRIV core1_place_t core1_place[CORE1_PLACES];
CORE1_PRIV static core1_stand_t loop;           // core1_places_run(), while a place has its turn
CORE1_PRIV static core1_place_t *turn;          // whose it is
CORE1_PRIV static core1_place_t *ready;         // whose table the MPU has, and the fault handler its bounds
CORE1_PRIV static uint64_t turn_from;
CORE1_PRIV static enum { OFF, FOR_IDLE, FOR_TURN } alarm;       // what core 1's timer is on for
CORE1_PRIV static uint64_t turn_ends;           // FOR_TURN: the program that runs is left then, for the other one
CORE1_PRIV static volatile bool may_leave;      // core 0's

#ifdef SOS_BOX_TEST
volatile uint32_t core1_turns;
#endif

// From one stack to the other, thread mode, privileged. No limit while the pointer moves: an interrupt could come in
// between. The rest of the registers is the caller's to lose.
static void __attribute__((naked, noinline, no_instrument_function)) core1_turn(core1_stand_t *from,
                                                                                const core1_stand_t *to) {
    (void)from, (void)to;
    __asm volatile(
        "push {r3-r11, lr}\n"           // r3: keeps the stack on 8 bytes
        "vpush {s16-s31}\n"
        "mrs r2, msplim\n"
        "mov r3, sp\n"
        "stmia r0, {r2, r3}\n"
        "ldmia r1, {r2, r3}\n"
        "movs r0, #0\n"
        "msr msplim, r0\n"
        "mov sp, r3\n"
        "msr msplim, r2\n"
        "vpop {s16-s31}\n"
        "pop {r3-r11, pc}\n");
}
_Static_assert(offsetof(core1_stand_t, limit) == 0 && offsetof(core1_stand_t, sp) == 4, "the assembly's offsets");

#define STAND_WORDS 26u                 // s16-s31, r3-r11, pc

// --- a place's own code -------------------------------------------------------------------------------

static void to_loop(core1_place_t *p, bool idle) {
    p->idle = idle;
    core1_turn(&p->stand, &loop);
    p->news = false;                    // before the look for what it waits for
    __dmb();
}

// Where a place begins. It says itself that it is over, and nothing after it: core 0 may free its memory then, and start
// another program in it, which the loop alone puts onto this stack.
static void __attribute__((noreturn)) first(void) {
    core1_place_t *p = turn;
    p->entry(p);
    p->waiting = CORE1_WAIT_NONE;
    if (ready == p) {                   // its table goes before its memory: what was code there is read-only for this core too
        core1_mpu_own();
        ready = NULL;
    }
    __dmb();
    p->state = CORE1_DONE;
    core1_wake();
    to_loop(p, false);
    __builtin_unreachable();
}

void core1_place_wait(core1_place_t *p, uint64_t until) {
    p->until = until;
    to_loop(p, true);
}

static bool has_program(const core1_place_t *q) {
    int st = q->state;
    return st == CORE1_START || st == CORE1_RUNNING;
}

// Whether the other place is to have its turn before `p` goes on. One that begins, that core 0 wants to end, or whose
// wait is over has it at once; one that was going on when it gave way, after `p` has had its time.
static bool other_is_due(const core1_place_t *p) {
    uint64_t now = time_us_64();
    for (const core1_place_t *q = core1_place; q < core1_place + CORE1_PLACES; q++) {
        if (q == p || !has_program(q))
            continue;
        if (q->state == CORE1_START || core1_place_leaves(q))
            return true;
        if (q->idle ? q->news || now >= q->until : now - turn_from >= CORE1_TURN_US)
            return true;
    }
    return false;
}

static void alarm_off(void) {
    if (alarm != OFF)
        core1_tick_stop();
    alarm = OFF;
}

// The timer takes the program out when the other one's sleep ends or its turn comes, just as core 0's bell does.
static void set_turns_end(const core1_place_t *p) {
    uint64_t at = UINT64_MAX;
    for (const core1_place_t *q = core1_place; q < core1_place + CORE1_PLACES; q++) {
        if (q == p || !has_program(q))
            continue;
        uint64_t due = q->idle ? q->until : turn_from + CORE1_TURN_US;
        if (due < at)
            at = due;
    }
    if (at == UINT64_MAX) {
        alarm_off();
        return;
    }
    if (alarm == FOR_TURN && turn_ends == at)
        return;
    alarm = FOR_TURN;
    turn_ends = at;
    core1_tick_at(at, box_ring_own);
}

void core1_place_pause(core1_place_t *p) {
    if (other_is_due(p))
        to_loop(p, false);
}

box_back_t core1_place_go(core1_place_t *p, box_regs_t *regs) {
    for (;;) {
        uint32_t rings = box_rings();   // before the looks at what they are for
        if (p->mark)
            return BOX_LOOK;
        if (other_is_due(p)) {
            to_loop(p, false);
            continue;
        }
        set_turns_end(p);
        if (ready != p) {
            fault_contain((const void *)(uintptr_t)p->frames.start, p->frames.end - p->frames.start, true, true);
            core1_mpu_box(&p->table);
            meter_core1_is(p->line);
            ready = p;
        }
        core1_pulse.waiting = CORE1_WAIT_NONE;
        box_back_t back = box_go(regs, rings);
        if (back != BOX_LOOK)
            return back;
        turn_ends = 0;                  // a ring: it has asked for nothing, and goes on if it may. The timer may be used up
    }
}

// --- the loop -----------------------------------------------------------------------------------------

static void put_on_stack(core1_place_t *p, uint32_t low) {
    uint32_t *sp = (uint32_t *)(uintptr_t)(low + CORE1_PLACE_STACK) - STAND_WORDS;
    memset(sp, 0, STAND_WORDS * sizeof *sp);
    sp[STAND_WORDS - 1] = (uint32_t)(uintptr_t)first | 1u;
    p->stand = (core1_stand_t){.sp = (uint32_t)(uintptr_t)sp, .limit = low};
    p->waiting = core1_pulse.waiting = CORE1_WAIT_NONE;
    p->idle = false;
    __dmb();
    p->state = CORE1_RUNNING;
}

// Nothing to do until core 0 wakes this core, or the first of those who sleep is due. A wake that came since the places
// had their turns is kept, and ends the wait at once.
static void idle(uint8_t waiting, uint64_t until) {
    core1_pulse.waiting = waiting;
    if (until == UINT64_MAX) {
        alarm_off();
        __wfe();
        return;
    }
    if (alarm != FOR_IDLE)
        core1_tick_start(core1_tick_nothing);
    alarm = FOR_IDLE;
    core1_pulse.beats++;
    core1_sleep(until);
}

void core1_places_run(void *stack) {
    uint32_t low = (uint32_t)(uintptr_t)stack, limit;
    core1_tick_stop();                  // core 1's loop has just started it
    box_switch_init(false);
    turn = ready = NULL;
    alarm = OFF;
    __asm volatile("mrs %0, msplim" : "=r"(limit));     // the whole stack's, since core 1's launch
    __asm volatile("msr msplim, %0" : : "r"(low + CORE1_PLACES * CORE1_PLACE_STACK));
    for (;;) {
        bool busy = false, any = false;
        uint8_t waiting = CORE1_WAIT_CORE0;
        uint64_t until = UINT64_MAX;
        for (unsigned i = 0; i < CORE1_PLACES; i++) {
            core1_place_t *p = &core1_place[i];
            if (p->state == CORE1_START) {
                __dmb();
                put_on_stack(p, low + i * CORE1_PLACE_STACK);
            }
            if (p->state != CORE1_RUNNING)
                continue;
#ifdef SOS_BOX_TEST
            core1_turns += turn != p;
#endif
            turn = p;
            turn_from = time_us_64();
            core1_turn(&loop, &p->stand);
            if (p->state != CORE1_RUNNING || !p->idle) {
                busy = true;
                continue;
            }
            if (!any)
                waiting = p->waiting;
            any = true;
            if (p->until < until)
                until = p->until;
        }
        if (busy)
            continue;
        if (!any && may_leave)
            break;
        idle(waiting, until);
    }
    alarm_off();
    core1_mpu_own();
    __asm volatile("msr msplim, %0" : : "r"(limit));
}

void core1_places_leave(bool leave) {
    may_leave = leave;
    __dmb();
    __sev();
}

#endif
