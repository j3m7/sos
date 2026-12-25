// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See core1_wait.h.

#include "core/core1_wait.h"

#include "pico/time.h"

#include "core/core1.h"
#include "core/core1_tick.h"

bool core1_wait_until(uint64_t until) {
    bool came = true;
    core1_pulse.waiting = CORE1_WAIT_SLEEP;     // not busy: the load accounting (core/load.h)
    while (time_us_64() < until) {              // a tick's length at a time, however long (#897)
        if (core1_stop_asked()) {
            came = false;
            break;
        }
        core1_pulse.beats++;
        core1_sleep(until);
    }
    core1_pulse.waiting = CORE1_WAIT_NONE;
    return came;
}
