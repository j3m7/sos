// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_DIRTABLE_BOARD_H
#define SOS_DIRTABLE_BOARD_H

#include "shell/shell.h"

// SOS's side of the directory tables (#1008, docs/design/dir-table.md §3.5, §9.4), in a build with
// SOS_FEATURE_DIRTABLE: the module's environment (HEAP_DIRTABLE, the heap's reserve, the clock),
// what the self-check does on a mismatch, and `sd dirtable` in test builds.

// Before the first mount (sdcard.c's driver_init()).
void dirtable_board_init(void);
// From the main loop (sdcard_poll()), never inside a FatFs call: the pressure drop, the idle
// release, the "no memory" marks' expiry (dirtable_poll()).
void dirtable_board_poll(void);
// The layer went off (crypt_off(): unmount, card lost, format, a refused card): every table goes.
void dirtable_board_card_off(void);

#ifdef SOS_TEST_COMMANDS
// `sd dirtable on|off|stats` (§12 decision 15): A/B timing and the soak's counters.
void dirtable_board_command(shell_t *sh, const char *arg);
#endif

#endif
