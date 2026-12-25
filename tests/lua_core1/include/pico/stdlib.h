// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The clock of test_lua_core1.c: it moves only when a request is answered or a sleep ends.

#pragma once
#include <stdint.h>
uint64_t time_us_64(void);
static inline void tight_loop_contents(void) {}
