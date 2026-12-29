// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's tick and sleep: see core1_tick.h.

#include "core/core1_tick.h"

#include "hardware/irq.h"
#include "hardware/sync.h"
#include "hardware/timer.h"

#include "core/core1_statics.h"
#include "core/core1_user.h"

// Written by core 0 at boot, and by the runner before the task it is for.
static uint alarm_no;
static void (*tick_fn)(void);

// Privileged code's own: the handler sets the alarm from it, so a task without privilege must not
// be able to write it (docs/design/script-box.md §3).
CORE1_PRIV static core1_tick_t tick;

static uint irq_no(void) {
    return timer_hardware_alarm_get_irq_num(timer_hw, alarm_no);
}

// Interrupts are off, or this is the handler. A time that passed before it was written would fire
// only when the timer's low word comes round to it, 71 minutes on: core 0's flash pause can come
// between any two lines here. So the time is looked at again once it is written.
static void arm(uint32_t at) {
    timer_hw->alarm[alarm_no] = at;                     // writing arms it
    if ((int32_t)(at - timer_hw->timerawl) <= 0)
        irq_set_pending(irq_no());
}

void core1_tick_nothing(void) {}

#ifdef CORE1_USER
// For a task without privilege the tick's function is the task's own next code, not a call from here
// (docs/design/script-box.md §3.1): the handler needs its own EXC_RETURN for that, and may leave
// with another.
uint32_t core1_tick_irq(uint32_t exc_return);       // for the assembly below
uint32_t __attribute__((used)) core1_tick_irq(uint32_t exc_return) {
    timer_hw->intr = 1u << alarm_no;
    uint32_t at;
    bool due = core1_tick_due(&tick, timer_hw->timerawl, &at);
    arm(at);
    if (due && core1_user_ticks())
        return core1_user_tick(exc_return);
    if (due)
        tick_fn();
    return exc_return;
}

static void __attribute__((naked, no_instrument_function)) handler(void) {
    __asm volatile("push {r4, lr}\n"
                   "mov r0, lr\n"
                   "bl core1_tick_irq\n"
                   "pop {r4, lr}\n"
                   "bx r0\n");
}
#else
static void handler(void) {
    timer_hw->intr = 1u << alarm_no;
    uint32_t at;
    bool due = core1_tick_due(&tick, timer_hw->timerawl, &at);
    arm(at);
    if (due)
        tick_fn();
}
#endif

void core1_tick_init(void) {
    alarm_no = (uint)hardware_alarm_claim_unused(true);
    // Both cores use one vector table; which core takes the interrupt is each core's own setting.
    irq_set_exclusive_handler(irq_no(), handler);
    hw_set_bits(&timer_hw->inte, 1u << alarm_no);
}

void core1_tick_start(void (*fn)(void)) {
    tick_fn = fn;
    tick.sleeping = false;
    tick.tick_at = timer_hw->timerawl;                  // due now
    timer_hw->intr = 1u << alarm_no;
    irq_set_enabled(irq_no(), true);                    // on this core, core 1
    irq_set_pending(irq_no());                          // the handler arms the alarm
}

#define FAR_US (1u << 30)               // well within half the low word's wrap
void core1_tick_at(uint64_t at, void (*fn)(void)) {
    uint32_t irqs = save_and_disable_interrupts();
    uint64_t now = time_us_64();
    tick_fn = fn;
    tick.sleeping = false;
    tick.tick_at = (uint32_t)(at > now + FAR_US ? now + FAR_US : at < now ? now : at);
    timer_hw->intr = 1u << alarm_no;
    irq_set_enabled(irq_no(), true);
    arm(tick.tick_at);
    restore_interrupts(irqs);
}

void core1_tick_off(void) {
    timer_hw->armed = 1u << alarm_no;                   // write 1 to disarm
    timer_hw->intr = 1u << alarm_no;
}

void core1_tick_stop(void) {
    irq_set_enabled(irq_no(), false);
    core1_tick_off();
}

void core1_sleep(uint64_t until_us) {
    uint64_t now = time_us_64();
    if (now >= until_us)
        return;
    if (until_us - now < CORE1_TICK_US) {               // else a tick comes first
        uint32_t irqs = save_and_disable_interrupts();
        tick.sleep_at = (uint32_t)until_us;
        tick.sleeping = true;
        if ((int32_t)(tick.sleep_at - tick.tick_at) < 0)
            arm(tick.sleep_at);
        restore_interrupts(irqs);
    }
    // The alarm's interrupt sets this core's event register, so one that came just before this
    // doesn't leave it waiting.
    __wfe();
    tick.sleeping = false;
}
