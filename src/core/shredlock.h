// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `shred lock`: the OTP bits after which a board never starts again (docs/security/shred.md §6). EVERY WRITE
// HERE IS PERMANENT, AND TOGETHER THEY END THE BOARD.
//
// In this order, each read back before the next, so that no power cut leaves a dead board that a
// cable or a probe still gets into:
//
//   1. the boot loader off, over USB (both ways) and UART
//   2. the debug port off
//   3. all four boot key slots invalid
//   4. secure boot on: with no valid key nothing starts
//
// No hardware in this file: unit tested on the host.

#ifndef SOS_SHREDLOCK_H
#define SOS_SHREDLOCK_H

#include <stdbool.h>
#include <stdint.h>

#include "core/keyburn.h"

// NULL when all of it took, as the chip counts the copies; else what didn't. Can be run again.
const char *shredlock_run(const keyburn_ops_t *ops);

// Could nothing start any more, by what OTP says now?
bool shredlock_dead(const keyburn_ops_t *ops);

bool shredlock_allowed(unsigned row, uint32_t old, uint32_t bits);

#endif
