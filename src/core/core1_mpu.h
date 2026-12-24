// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's memory protection (docs/design/lua-arena.md §5.5): while a boxed task's entry runs, core 1
// can read all memory and write only its stack, the task's block and arena, and core 1's statics
// (core/core1_statics.h). A write anywhere else in SRAM or the PSRAM pool is a hard fault, before
// it changes anything. Core 1's MPU is its own: core 0 isn't affected. Interrupts on core 1 are
// held to the same, and the hard fault handler isn't.
//
// Not covered: peripherals, and what they can be told to write (a DMA channel).

#ifndef SOS_CORE1_MPU_H
#define SOS_CORE1_MPU_H

#include <stdbool.h>
#include <stddef.h>

#include "core/core1_mem.h"
#include "core/core1_regions.h"

// The Plus 2 W only; release builds follow once test builds run quiet (§8).
#if defined(SOS_TEST_COMMANDS) && defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
#define CORE1_MPU 1
#endif

// Core 0, before the start: the table for a task with this stack and memory. False when it can't
// be made, which is a bug: the task must not start.
bool core1_mpu_plan(core1_regions_t *t, const void *stack, size_t stack_len, const core1_mem_t *mem);
// The runner, on core 1, around the entry.
void core1_mpu_on(const core1_regions_t *t);
void core1_mpu_off(void);

#endif
