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

#ifdef SOS_STACK_TRACE
#include <stdbool.h>
#include <stdint.h>

// Attribution of the peak (-DSOS_STACK_TRACE=ON, test builds): the image is compiled with
// -finstrument-functions, and on core 0 every function's entry and exit keep a list of the calls
// open. Each time a function's entry finds the stack deeper than ever before, the list is copied:
// the snapshot is the chain of calls, interrupt handlers included, at the deepest point any
// instrumented function reached. A second snapshot is kept the same way for entries made with no
// interrupt active, so one run says whether the deepest point was a path of its own or an
// interrupt on top of one. Code built without the hooks (newlib, libgcc, the boot ROM) isn't in
// them: the paint peak (stackmon_peak()) can be deeper, by what such code used below its last
// instrumented caller, and by the hooks' own few bytes. `mem stack trace` prints both;
// tools/stack-attrib.py names the addresses from the ELF.
typedef enum {
    STACK_TRACE_ANY,        // the deepest entry, in an interrupt or not
    STACK_TRACE_THREAD,     // the deepest entry with no interrupt active (IPSR 0)
} stack_trace_kind_t;

typedef struct {
    uintptr_t fn;       // the function entered
    uintptr_t site;     // where it was called from (a return address; EXC_RETURN in a handler)
    size_t depth;       // core 0's stack in use when it was entered, its own frame included
} stack_trace_frame_t;

typedef struct {
    size_t depth;       // the snapshot's deepest point; 0: none since the last reset
    size_t frames;      // calls in the snapshot, outermost first
    bool truncated;     // the chain was longer than the list: its innermost calls are missing
    bool same;          // both snapshots were taken at one entry (no interrupt active there)
} stack_trace_info_t;

// The snapshots don't change while frozen, so that they can be printed in several calls.
void stack_trace_freeze(bool frozen);
stack_trace_info_t stack_trace_info(stack_trace_kind_t kind);
bool stack_trace_frame(stack_trace_kind_t kind, size_t i, stack_trace_frame_t *out);
// Forget the snapshots: the next deepest points are taken from here on (stackmon_repaint() does
// it, so `mem stack reset` and `mem stack sync` clear them with the paint).
void stack_trace_reset(void);
#endif

#endif
