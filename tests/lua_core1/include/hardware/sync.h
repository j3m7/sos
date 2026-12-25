// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The barriers and events of core 1's side of a script, for test_lua_core1.c. Core 0 is a function
// call away (fake_core0.h): it answers a request in core1_wake(), and does the rest when core 1 waits.

#pragma once
#include <stdint.h>
void fake_core0_waited_for(void);
static inline void __dmb(void) {}
static inline void __sev(void) {}
static inline void __wfe(void) { fake_core0_waited_for(); }
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t s) { (void)s; }
