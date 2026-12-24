// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The barriers and events of core 0's side of the Lua service: each is a moment at which the other core
// may have written, so the fake core 1 gets its turn there.

#pragma once
#include <stdint.h>
void fake_core1_turn(void);
static inline void __dmb(void) { fake_core1_turn(); }
static inline void __sev(void) { fake_core1_turn(); }
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t s) { (void)s; }
