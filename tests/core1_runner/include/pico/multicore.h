// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For test_core1_runner.c.

#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
void multicore_reset_core1(void);
void multicore_launch_core1_with_stack(void (*entry)(void), uint32_t *stack, size_t len);
bool multicore_lockout_ready(void);
