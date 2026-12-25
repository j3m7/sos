// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See core1_wait.h.

#include "core/core1_wait.h"

#include "pico/time.h"

#include "core/core1.h"
#include "core/core1_tick.h"
#include "core/core1_user.h"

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
