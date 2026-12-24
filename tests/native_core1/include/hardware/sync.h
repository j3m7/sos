// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For test_native_core1.c.

#pragma once
#include <stdint.h>
void core0_turn(void);                  // core 1 waits: core 0's loop goes round
static inline void __dmb(void) {}
static inline void __dsb(void) {}
static inline void __isb(void) {}
static inline void __wfe(void) { core0_turn(); }
static inline void __sev(void) {}
