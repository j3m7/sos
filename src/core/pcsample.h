// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sample` (test builds with -DSOS_SAMPLER=ON only, root's): where both cores are, about every so many
// microseconds, for finding the hot code (docs/design/code-placement.md §3).
//
//   sample <us> [<count>]   start: up to <count> samples of each core (4000)
//   sample                  how many there are
//   sample dump             stop, and print them: lines of a core (A is core 0, B core 1) and addresses in
//                           hex, as tools/hot-code.py profile reads them
//   sample off              stop, and give the memory back
//
// A timer interrupt of each core's own, on the second timer, which nothing else uses, notes the
// address it interrupted. The time between two varies by a quarter either way, so that it can't keep step with
// the code. On core 1 that includes programs and scripts without privilege: the interrupt runs privileged
// whatever it interrupts, and the frame with the address is on the stack the hardware says.
//
// Not seen: code that runs with interrupts off, and the switch from one program to another (a supervisor
// call, of the same priority). A sample due then is taken right after, so the next instructions get it. Each interrupt
// also wakes a core that waits: an idle core looks busier than it is.

#ifndef SOS_PCSAMPLE_H
#define SOS_PCSAMPLE_H

#include "shell/shell.h"

// Core 1, each time it starts: it takes its interrupt from here on.
void pcsample_core1(void);

void sample_command(shell_t *sh, char *args);

#endif
