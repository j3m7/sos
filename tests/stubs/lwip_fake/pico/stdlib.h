// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The Pico SDK for pico-sshd's server.c under the fake lwIP (tests/fuzz/fake_lwip.c): fake time,
// and sleep_us(), which moves it and is a point where queued lwIP callbacks run.
#pragma once

#include <stdarg.h>                     // as the SDK's stdlib.h brings in
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef unsigned int uint;
typedef uint64_t absolute_time_t;

uint64_t time_us_64(void);
void sleep_us(uint64_t us);
static inline absolute_time_t get_absolute_time(void) { return time_us_64(); }
static inline uint64_t to_us_since_boot(absolute_time_t t) { return t; }
static inline uint get_core_num(void) { return 0; }
