// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The host's pico/time.h for test_mail_cmd (#516): the clock is the test's own
// (tests/test_mail_cmd.c), so jobs see time move only when the test moves it.

#ifndef SOS_TEST_STUB_PICO_TIME_H
#define SOS_TEST_STUB_PICO_TIME_H

#include <stdint.h>

typedef uint64_t absolute_time_t;

uint64_t time_us_64(void);
static inline absolute_time_t get_absolute_time(void) { return time_us_64(); }
static inline uint32_t to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000); }

#endif
