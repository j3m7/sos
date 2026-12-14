// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `psram` (test builds on the Plus 2 W only, console only): the phase 0 measurements of
// docs/design/psram.md §8, and core 1 loads for measuring the rest of the system by hand.
//
//   psram                      the PSRAM's size and set-up state, and core 1's load
//   psram test <m1|m2|m3|m4|all>  run measurements; one line per figure (core/psramtest.h)
//   psram load <stream|chase|off>  keep core 1 streaming or chasing pointers in PSRAM (M4's
//                              half measured from outside: an SSH transfer, `load`)
//
// Core 1 must be free (no task running, core/core1.h); the tool then holds it as one task of the
// core 1 runner for a whole test or load, so no script starts meanwhile. The command blocks the
// main loop for one bounded step at a time and feeds the watchdog; SSH sessions and the network
// wait during each step. Not for a board in use.

#ifndef SOS_PSRAMTEST_BOARD_H
#define SOS_PSRAMTEST_BOARD_H

#include "shell/shell.h"

void psram_command(shell_t *sh, char *args);

#endif
