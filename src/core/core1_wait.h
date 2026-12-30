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
// Core 0 has something new to look at, which this task wrote before the call.
void core1_say(void);
// ... a request: say so, and wait until core 0 has answered the one numbered `n`. `at` is where it writes that
// number. A stop doesn't end the wait: core 0 answers. After core1_say() a task may go on and ask later.
void core1_ask(const volatile uint32_t *at, uint32_t n);
// No room for more output, which core 0 has been told of: wait until the count at `at` isn't `n` any more, or a
// stop is asked.
void core1_room(const volatile uint32_t *at, uint32_t n);

#endif
