// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A task on core 1 waits until a time: a script's sleep and a native program's.

#ifndef SOS_CORE1_WAIT_H
#define SOS_CORE1_WAIT_H

#include <stdbool.h>
#include <stdint.h>

// Core 1, a task that ticks now (core1_tick.h): sleep until the clock (time_us_64()) says `until`. False
// once a stop is asked before that. (Not looked at when `until` has passed already.)
bool core1_wait_until(uint64_t until);
// time_us_64() for code that runs in a task: one whose entry runs without privilege
// (core/core1_user.h) can't read the timer, and gets it from the runner.
uint64_t core1_now_us(void);

#endif
