// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Key mode (core/keymode.h) on the board: the request, kept in a register over the restart, and the
// loop that runs instead of the main loop.

#ifndef SOS_KEYMODE_BOARD_H
#define SOS_KEYMODE_BOARD_H

#include "core/keymode.h"
#include "shell/shell.h"

// Leave a request and restart into it. The caller has checked who asks, and logged it. Returns
// only if there is no terminal on USB: key mode isn't on the UART console, where a terminal that
// goes away can't be noticed.
void keymode_request(keymode_req_t req);

// At boot, first: take the request, so that it counts for this start only.
void keymode_boot(void);

// The OTP pages this boot's operation writes, a bit each: 0 in every other boot. For otplock_boot().
uint64_t keymode_pages(void);

// Once the log is there: how the key mode before this start ended, if that is what it was.
void keymode_report(void);

// Is this boot for key mode? Never on an update's trial.
bool keymode_wanted(void);

// Run it on the console, then restart. Once the settings are loaded and before anything else is started.
void keymode_run(const shell_io_t *console) __attribute__((noreturn));

#endif
