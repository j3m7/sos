// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_STACKMON_H
#define SOS_STACKMON_H

#include <stddef.h>

// Core 0 stack high-water mark. stackmon_paint() fills the unused part of the stack with a
// pattern; call it first thing in main(). stackmon_peak() reports the deepest usage seen since.
// Interrupt handlers (including lwIP/cyw43 background processing) run on this same stack.
void stackmon_paint(void);
size_t stackmon_peak(void);
size_t stackmon_size(void);
// Bytes left between the caller's stack pointer and core 0's stack limit (MSPLIM, the guard that
// faults an overflow), for code that must not go deeper than the room left (an interrupt may
// still need its share of it). SIZE_MAX when called on another stack (core 1's).
size_t stackmon_room(void);

#endif
