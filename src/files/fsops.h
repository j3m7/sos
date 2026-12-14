// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FatFs removal trace's board side (SOS_FSOPS_LOG, test builds only; fs/fat/fsops_ff.h is
// what is recorded and checked): the records go to /sys/log/fsops.log (preallocated, see
// fsops_command()) from the main loop, a
// MISMATCH is logged at once and latches the card read-only (files/sdcard.c refuses every
// write), and `sd fsops` prints the counters and the records still in RAM.
//
// FSOPS_OWNER() and FSOPS_LINE() say who calls FatFs next: the main loop names each poller,
// the shell its command line. Without SOS_HAVE_FSOPS they compile to nothing.

#ifndef SOS_FSOPS_H
#define SOS_FSOPS_H

#include <stdbool.h>

// The trace's calls for SOS (src/fs/fat/fsops_ff.c), in every build that links it: who is
// calling FatFs, the owner (a poller's name, set by the main loop; clears the line) and the line
// (a command line, set by the shell), copied into each record (cut to 15 and 23 bytes), never
// pointed to; and whether a MISMATCH latched the card read-only.
void fsops_owner(const char *owner);
void fsops_line(const char *line);
bool fsops_latched(void);

#if defined(SOS_HAVE_FSOPS) && SOS_HAVE_FSOPS   // host builds of shell and cron: none

#include "shell/shell.h"

#define FSOPS_OWNER(o) fsops_owner(o)
#define FSOPS_LINE(l) fsops_line(l)

// The main loop: new records into /sys/log/fsops.log (about once a second, all that wait), or
// the next zeros of `sd fsops prealloc`.
void fsops_poll(void);
// `sd fsops [all]`: the counters, the log file's state and the last 20 records (all: every one
// still in RAM). `sd fsops prealloc <MB>` (console only): make the log file, that many MB of
// zeros, written in the background; the records then overwrite it in place, so the trace
// allocates no clusters while a soak runs. Without the file the records stay in RAM only.
void fsops_command(shell_t *sh, const char *arg, const char *arg2);

#else

#define FSOPS_OWNER(o) ((void)0)
#define FSOPS_LINE(l) ((void)0)

#endif

#endif
