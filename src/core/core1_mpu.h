// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1's memory protection unit (docs/design/script-box.md §3, docs/design/native.md): while a
// task's entry runs without privilege, core 1's MPU holds the table its kind planned, and the entry
// can touch only what that lists. Core 1's MPU is its own: core 0 isn't affected. Privileged code
// on core 1, the runner and its interrupts, keeps the default map under it. The rest of the time, and on
// both boards, core 1 has the table for SOS's own code, as core 0 has (core/memguard.h).
//
// Not covered: what a peripheral can be told to write (a DMA channel), which no such task can reach.

#ifndef SOS_CORE1_MPU_H
#define SOS_CORE1_MPU_H

#include <stdbool.h>
#include <stddef.h>

#include "core/core1_mem.h"
#include "core/core1_regions.h"

#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2         // a script has an arena, and a box, only there
#define CORE1_MPU 1
#endif

// The runner, on core 1: a boxed task's table, around its entry; and SOS's own, first of all and
// after such a task.
void core1_mpu_box(const core1_regions_t *t);
void core1_mpu_own(void);

// Core 1's MPU has a box's table: a fault can then have harmed only the task. That the MPU is on says
// nothing about it. In RAM: the fault handler asks.
#ifdef CORE1_MPU
bool core1_mpu_boxed(void);
#else
static inline __attribute__((always_inline)) bool core1_mpu_boxed(void) { return false; }
#endif

#endif
