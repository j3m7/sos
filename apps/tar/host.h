// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Between host.c and card.c: see there.

#ifndef SOS_TAR_HOST_H
#define SOS_TAR_HOST_H

#include <stdint.h>

#include "pico/stdlib.h"
#include "shell/shell.h"

#define SYNC_EVERY_US 1000000u          // files.c's SYNC_US

int sos(int number, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d);      // a call as it is
void say_all(shell_t *sh, ...) __attribute__((sentinel));       // the words in one message, and a line's end

void clock_fresh(void);                 // the next look at the clock is none of a moment ago
void card_begin(void);                  // card.c: which card it is
bool card_serves(void);                 // gzip's: SOS has the calls that it can't do without

#endif
