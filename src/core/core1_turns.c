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
CORE1_PRIV core1_place_t *volatile core1_slot[CORE1_SLOTS];
CORE1_PRIV volatile uint32_t core1_slots_to;
CORE1_PRIV static core1_stand_t loop;           // core1_places_run(), while a place has its turn
CORE1_PRIV static core1_place_t *turn;          // whose it is
CORE1_PRIV static core1_place_t *ready;         // whose table the MPU has, and the fault handler its bounds
CORE1_PRIV static core1_place_t *loaded;        // whose values the variables have (`vars`); NULL: nobody's who goes on
CORE1_PRIV static core1_place_t *computes;      // ... and whose state is in the double coprocessor
CORE1_PRIV static uint64_t turn_from;
CORE1_PRIV static const core1_place_t *counts;  // whose turn is going on, for core 0; NULL: nobody's
CORE1_PRIV static volatile uint32_t changes;    // of that and of `used`: odd while they are made
CORE1_PRIV static enum { OFF, FOR_IDLE, FOR_TURN } alarm;       // what core 1's timer is on for
CORE1_PRIV static uint64_t turn_ends;           // FOR_TURN: when it rings, and the program that runs is left
#define ALARM_FAR_US (1u << 29)
CORE1_PRIV static volatile bool may_leave;      // core 0's

#ifdef SOS_BOX_TEST
volatile uint32_t core1_turns;
#endif

// From one stack to the other, thread mode, privileged. No limit while the pointer moves: an interrupt could come in
// between. The rest of the registers is the caller's to lose.
static void __attribute__((naked, noinline, no_instrument_function)) CORE1_FAST(core1_turn)(core1_stand_t *from,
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

static void CORE1_FAST(to_loop)(core1_place_t *p, bool idle) {
    p->idle = idle;
    core1_turn(&p->stand, &loop);
    p->news = false;                    // before the look for what it waits for
    __dmb();
}

// Where a place begins. That it is over the loop says (ended()): this stack and the record may be freed then.
static void __attribute__((noreturn)) first(void) {
    core1_place_t *p = turn;
    p->entry(p);
    p->waiting = CORE1_WAIT_NONE;
    p->over = true;
    to_loop(p, false);
    __builtin_unreachable();
}

void CORE1_FAST(core1_place_wait)(core1_place_t *p, uint64_t until) {
    p->until = until;
    to_loop(p, true);
}

static bool CORE1_FAST(has_program)(const core1_place_t *q) {
    int st = q->state;
    return st == CORE1_START || st == CORE1_RUNNING;
}

// It waits, and what it waits for may be there: core 0 has news, or its time is over.
static bool CORE1_FAST(may_go_on)(const core1_place_t *q) {
    return q->idle && (q->news || q->until <= time_us_64());
}

// When `q`, another place, is to have its turn although `p` could go on. One that begins or is to be left
// has it at once; one whose wait is over (a stop is news too) once `p` has had a moment, so that many short waits don't take all of
// core 1. One that computes has it by what each has had (`had`), when `p` is half a turn's length ahead: that makes turns
// of a whole one, and nobody comes too short, however the rest work and wait.
static uint64_t CORE1_FAST(due)(const core1_place_t *p, const core1_place_t *q) {
    if (!has_program(q))
        return UINT64_MAX;
    if (q->state == CORE1_START || q->mark)
        return 0;
    if (!q->idle) {
        uint64_t to = q->had + CORE1_TURN_US / 2, more = to > p->had ? to - p->had : 0;
        return turn_from + (more > CORE1_LEAST_US ? more : CORE1_LEAST_US);
    }
    uint64_t at = q->news ? 0 : q->until;
    return at > turn_from + CORE1_LEAST_US ? at : turn_from + CORE1_LEAST_US;
}

static uint64_t CORE1_FAST(other_due)(const core1_place_t *p) {
    uint64_t at = UINT64_MAX;
    for (unsigned i = 0, to = core1_slots_to; i < to; i++) {
        const core1_place_t *q = core1_slot[i];     // one look: core 0 may fill it
        uint64_t t = !q || q == p ? UINT64_MAX : due(p, q);
        if (t < at)
            at = t;
    }
    return at;
}

static bool CORE1_FAST(other_is_due)(const core1_place_t *p) {
    return time_us_64() >= other_due(p);
}

static void CORE1_FAST(alarm_off)(void) {
    if (alarm != OFF)
        core1_tick_stop();
    alarm = OFF;
}

// Its own code wants core 1 back from what it runs.
static bool CORE1_FAST(own_look)(const core1_place_t *p, uint64_t now) {
    return p->mark || (p->stays && p->stop && !p->stop_seen) || now >= p->look_at;
}

// The timer takes the program out when the other one's sleep ends or its turn comes, just as core 0's bell does, and
// when its own code is to look.
static void CORE1_FAST(set_turns_end)(const core1_place_t *p, uint64_t at, uint64_t now) {
    if (p->look_at < at)
        at = p->look_at;
    if (at == UINT64_MAX) {
        alarm_off();
        return;
    }
    // One that is on and comes no later will do: too early a ring only makes this code look once more, and set the next.
    if (alarm == FOR_TURN && turn_ends > now && turn_ends <= at)
        return;
    if (at > now + ALARM_FAR_US)        // the timer's own limit is above this, so `turn_ends` is when it rings
        at = now + ALARM_FAR_US;
    alarm = FOR_TURN;
    turn_ends = at;
    core1_tick_at(at, box_ring_own);
}

static void CORE1_FAST(copy)(uint32_t *to, const uint32_t *from, uint32_t bytes) {
    const uint32_t *end = from + bytes / 4;
    while (from != end)
        __asm volatile("ldmia %0!, {r3-r6, r8-r10, r12}\n"
                       "stmia %1!, {r3-r6, r8-r10, r12}\n"
                       : "+r"(from), "+r"(to) : : "r3", "r4", "r5", "r6", "r8", "r9", "r10", "r12", "memory");
}
_Static_assert(CORE1_REGION_STEP == 32, "copy() moves whole lines of a region");

// `p`'s variables, if another one's are in place. Only here do they change owner, in thread mode: a flash write that
// stops core 1 in between goes on where it was.
static void CORE1_FAST(vars_in)(core1_place_t *p) {
    if (!p->kept || loaded == p)
        return;
    core1_place_t *was = loaded;
    loaded = NULL;
    if (was)
        copy(was->kept, (const uint32_t *)(uintptr_t)was->vars.start, was->vars.end - was->vars.start);
    copy((uint32_t *)(uintptr_t)p->vars.start, p->kept, p->vars.end - p->vars.start);
    loaded = p;
}

// The double coprocessor's state, likewise and on its own: a program has that and no variables. It may be half way through an
// operation. Privileged code may use the coprocessor while it is closed to the others.
static void CORE1_FAST(doubles_out)(void) {
    core1_place_t *was = computes;
    computes = NULL;
    if (was)
        box_doubles_out(was->doubles_kept);
}
static void CORE1_FAST(doubles_in)(core1_place_t *p) {
    if (!p->doubles || computes == p)
        return;
    doubles_out();
    box_doubles_in(p->doubles_kept);    // also over what the last one left that is over
    computes = p;
}

void core1_place_table(core1_place_t *p) {
    if (ready == p)                     // else it is loaded with the next turn
        core1_mpu_box(&p->table);
}

void core1_place_pause(core1_place_t *p) {
    if (other_is_due(p))
        to_loop(p, false);
}

box_back_t CORE1_FAST(core1_place_go)(core1_place_t *p, box_regs_t *regs) {
    for (;;) {
        uint32_t rings = box_rings();   // before the looks at what they are for
        // One look at the clock and at the others: each call of a script's comes through here.
        uint64_t now = time_us_64();
        if (own_look(p, now))
            return BOX_LOOK;
        uint64_t other = other_due(p);
        if (now >= other) {
            to_loop(p, false);
            continue;
        }
        set_turns_end(p, other, now);
        if (ready != p) {
            fault_contain((const void *)(uintptr_t)p->frames.start, p->frames.end - p->frames.start, true, true, p->stays);
            core1_mpu_box(&p->table);
            box_doubles(p->doubles);
            vars_in(p);
            doubles_in(p);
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

static void put_on_stack(core1_place_t *p) {
    uint32_t low = p->stack;
    uint32_t *sp = (uint32_t *)(uintptr_t)(low + CORE1_PLACE_STACK) - STAND_WORDS;
    memset(sp, 0, STAND_WORDS * sizeof *sp);
    sp[STAND_WORDS - 1] = (uint32_t)(uintptr_t)first | 1u;
    p->stand = (core1_stand_t){.sp = (uint32_t)(uintptr_t)sp, .limit = low};
    p->waiting = core1_pulse.waiting = CORE1_WAIT_NONE;
    p->idle = p->stop_seen = p->over = false;
    p->look_at = UINT64_MAX;
    p->used = 0;
    p->had = 0;                         // even with the one that has had most
    for (unsigned i = 0; i < core1_slots_to; i++) {
        const core1_place_t *q = core1_slot[i];
        if (q && q != p && q->state == CORE1_RUNNING && q->had > p->had)
            p->had = q->had;
    }
    __dmb();
    p->state = CORE1_RUNNING;
}

// Nothing to do until core 0 wakes this core, or the first of those who sleep is due. A wake that came since the places
// had their turns is kept, and ends the wait at once.
static void CORE1_FAST(idle)(uint8_t waiting, uint64_t until) {
    core1_pulse.waiting = waiting;
    if (until == UINT64_MAX) {
        // What is on for a turn stays on: a program that asks core 0 is back before that in most cases. One that has rung
        // goes off here, or it would ring again every CORE1_TICK_US for as long as they all wait.
        if (alarm == FOR_IDLE || (alarm == FOR_TURN && time_us_64() >= turn_ends))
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

// One that waited for long may not take as much now: two turns' length at most. One that computes keeps all it is
// short of.
static void CORE1_FAST(turn_begins)(core1_place_t *p) {
    for (unsigned i = 0; p->idle && i < core1_slots_to; i++) {
        const core1_place_t *q = core1_slot[i];
        if (q && q != p && q->state == CORE1_RUNNING && q->had > p->had + 2 * CORE1_TURN_US)
            p->had = q->had - 2 * CORE1_TURN_US;
    }
    changes++;
    __dmb();
    turn_from = time_us_64();
    counts = p;
    __dmb();
    changes++;
}

static void CORE1_FAST(turn_is_over)(core1_place_t *p) {
    uint64_t us = time_us_64() - turn_from;
    p->had += us;
    p->left_at = turn_from + us;
    changes++;
    __dmb();
    p->used += us;
    counts = NULL;
    __dmb();
    changes++;
}

// Whose turn is next, of those that can go on; NULL: none can. The order is due()'s; of several whose wait is over it is
// the one that had its last turn longest ago. After the turn of one that waits again it is one that computes, for its
// moment: else short waits could follow each other for ever.
static core1_place_t *CORE1_FAST(next)(void) {
    core1_place_t *works = NULL, *woke = NULL;
    for (unsigned i = 0; i < core1_slots_to; i++) {
        core1_place_t *p = core1_slot[i];
        if (!p)
            continue;
        if (p->state == CORE1_START) {
            __dmb();
            put_on_stack(p);
            return p;
        }
        if (p->state != CORE1_RUNNING)
            continue;
        if (p->mark)
            return p;
        if (!p->idle && (!works || p->had < works->had))
            works = p;
        if (may_go_on(p) && (!woke || p->left_at < woke->left_at))
            woke = p;
    }
    return woke && !(works && turn && turn->idle) ? woke : works;
}

// Its own code has returned, and this is the loop's stack. Nothing here keeps the place, and nothing touches it once its slot is
// empty: core 0 frees its memory then, or starts another one in it.
static void ended(core1_place_t *p) {
    if (ready == p) {                   // its table goes before its memory: what was code there is read-only for this core too
        core1_mpu_own();
        ready = NULL;
        fault_contain(NULL, 0, false, false, false);    // else they are another's, which goes on with them
    }
    if (loaded == p)
        loaded = NULL;
    if (computes == p)
        computes = NULL;
    turn = NULL;
    __dmb();
    p->state = CORE1_DONE;
    for (unsigned i = 0; i < CORE1_SLOTS; i++)
        if (core1_slot[i] == p) {
            __dmb();
            core1_slot[i] = NULL;
            break;
        }
    core1_wake();
}

static void CORE1_FAST(have_turn)(core1_place_t *p) {
#ifdef SOS_BOX_TEST
    core1_turns += turn != p;
#endif
    turn = p;
    turn_begins(p);
    core1_turn(&loop, &p->stand);
    turn_is_over(p);
    if (p->over)
        ended(p);
}

// A turn has no end while its program computes alone, so the one that is going on counts too. Core 1 may change turns
// meanwhile: then once more. A few times only, as it can have been reset in between: then without the turn.
uint64_t core1_place_used(const core1_place_t *p) {
    uint64_t used = 0;
    if (p->state == CORE1_START)        // what is there is the last one's
        return 0;
    for (unsigned n = 0; n < 10; n++) {
        uint32_t before = changes;
        __dmb();
        used = p->used;
        uint64_t since = turn_from;
        bool on = counts == p && p->state == CORE1_RUNNING;
        __dmb();
        if (before == changes && !(before & 1))
            return on ? used + (time_us_64() - since) : used;
    }
    return used;
}

void CORE1_FAST(core1_places_run)(void *stack) {
    uint32_t low = (uint32_t)(uintptr_t)stack, limit;
    core1_tick_stop();                  // core 1's loop has just started it
    box_switch_init(false);
    turn = ready = loaded = computes = NULL;
    counts = NULL;
    changes = 0;
    alarm = OFF;
    __asm volatile("mrs %0, msplim" : "=r"(limit));     // the whole stack's, since core 1's launch
    __asm volatile("msr msplim, %0" : : "r"(low + CORE1_PLACES * CORE1_PLACE_STACK));
    for (;;) {
        core1_place_t *p = next();
        if (p) {
            have_turn(p);
            continue;
        }
        // All wait, for core 0's word (`news`) or for a time. The word that comes after next() has looked wakes this core
        // at once, as core 0 gives it before its __sev().
        bool any = false;
        uint8_t waiting = CORE1_WAIT_CORE0;
        uint64_t until = UINT64_MAX;
        for (unsigned i = 0; i < core1_slots_to; i++) {
            p = core1_slot[i];
            if (!p || p->state != CORE1_RUNNING)
                continue;
            if (!any)
                waiting = p->waiting;
            any = true;
            if (p->until < until)
                until = p->until;
        }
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
