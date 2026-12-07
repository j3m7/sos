// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_PSHEAP_BOARD_H
#define SOS_PSHEAP_BOARD_H

#include <stdbool.h>

// Set the PSRAM pool (core/psheap.h) up over the board's PSRAM, once at boot, before anything
// asks for HEAP_BULK. Plus 2 W only (the Pico 2 W builds no pool). False, and no pool, when the
// SDK found no PSRAM: every HEAP_BULK request then goes to SRAM, counted as a fallback.
bool psheap_board_init(void);

#endif
