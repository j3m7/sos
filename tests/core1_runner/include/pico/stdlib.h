// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For test_core1_runner.c.

#pragma once
#include <stdint.h>
uint64_t time_us_64(void);
static inline void tight_loop_contents(void) {}
void panic(const char *fmt, ...) __attribute__((noreturn));
// What the linker gives on a board (core/core1_statics.h).
extern char __core1_reads_start[], __core1_reads_data[], __core1_reads_end[], __core1_priv_start[];
extern char __core1_statics_start[], __core1_statics_end[], __core1_common_start[], __core1_common_end[];
