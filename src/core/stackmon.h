// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_STACKMON_H
#define SOS_STACKMON_H

#include <stdbool.h>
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

#ifdef SOS_TEST_COMMANDS
// Test builds (`mem stack reset`, #918): paint again the unused stack below the caller, as at
// boot, so that stackmon_peak() then reports the deepest point reached from here on. Returns the
// peak before. Interrupts are off while it paints.
size_t stackmon_repaint(void);
// `mem stack sync` (docs/design/ext4.md §12, decision 27): a one-shot request that the next
// `mail sync` repaints the stack when its login is done (stackmon_repaint()), so that the peak it
// prints at its end is the sync's own, without the TLS login's. stackmon_arm() asks; the sync's
// command takes the request with stackmon_take_arm() (true once, then false until armed again).
void stackmon_arm(void);
bool stackmon_take_arm(void);
#endif

#endif
