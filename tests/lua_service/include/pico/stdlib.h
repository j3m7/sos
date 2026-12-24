// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
#pragma once
#include <stdint.h>
uint64_t time_us_64(void);
// Core 0 waits for core 1 (the names for Tab).
void fake_core1_waited_for(void);
static inline void tight_loop_contents(void) { fake_core1_waited_for(); }
