// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For test_core1_runner.c.

#pragma once
#include <stdbool.h>
#include <stdint.h>
#define NUM_SPIN_LOCKS 32u
bool is_spin_locked(unsigned lock);
static inline unsigned spin_lock_instance(unsigned n) { return n; }
static inline void __dmb(void) {}
static inline void __sev(void) {}
static inline void __wfe(void) {}
static inline uint32_t save_and_disable_interrupts(void) { return 0; }
static inline void restore_interrupts(uint32_t s) { (void)s; }
