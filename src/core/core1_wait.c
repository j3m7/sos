// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See core1_wait.h.

#include "core/core1_wait.h"

#include "hardware/sync.h"
#include "pico/time.h"

#include "core/core1.h"
#include "core/core1_tick.h"
#include "core/core1_user.h"
#include "core/loopwake.h"

// A task without privilege reaches neither the timer nor its alarm: it asks the runner.
uint64_t core1_now_us(void) {
#ifdef CORE1_USER
    if (core1_is_user())
        return core1_user_now();
#endif
    return time_us_64();
}

static void nap(uint64_t until) {
#ifdef CORE1_USER
    if (core1_is_user()) {
        core1_user_sleep(until);
        return;
    }
#endif
    core1_sleep(until);
}

bool core1_wait_until(uint64_t until) {
    bool came = true;
    core1_pulse.waiting = CORE1_WAIT_SLEEP;     // not busy: the load accounting (core/load.h)
    while (core1_now_us() < until) {            // a tick's length at a time, however long (#897)
        if (core1_stop_asked()) {
            came = false;
            break;
        }
        core1_pulse.beats++;
        nap(until);
    }
    core1_pulse.waiting = CORE1_WAIT_NONE;
    return came;
}

void core1_say(void) {
    __dmb();                            // what is said, before the word that it is
#ifdef CORE1_USER
    if (core1_is_user()) {
        core1_user_wake();
        return;
    }
#endif
    core1_wake();
}

// Without privilege the wait is the runner's, which goes by the kind's own address and not by `at`.
void core1_ask(const volatile uint32_t *at, uint32_t n) {
#ifdef CORE1_USER
    if (core1_is_user()) {
        __dmb();
        core1_user_ask(n);
        __dmb();
        return;
    }
#endif
    core1_say();
    while (*at != n)
        __wfe();
    __dmb();
}

void core1_room(const volatile uint32_t *at, uint32_t n) {
#ifdef CORE1_USER
    if (core1_is_user()) {
        core1_user_room(n);
        __dmb();
        return;
    }
#endif
    while (*at == n && !core1_stop_asked())
        __wfe();
    __dmb();
}
