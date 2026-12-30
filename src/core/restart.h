// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A restart that someone asked for in a shell (`reboot`, `update install`, `update back`). The command
// only asks: the main loop restarts once the pass is over, so that what the command printed is sent
// and the SSH sessions are closed as `logout` closes them, instead of going silent. A restart after a
// fault, or one the board decides on itself, doesn't come through here: it calls wdog_reboot().
//
// Core 0, from the main loop. Host tested (tests/test_restart.c).

#ifndef SOS_RESTART_H
#define SOS_RESTART_H

#include <stdbool.h>

// The longest the sessions' clients may take to close; well within SOS_WATCHDOG_MS.
#define RESTART_CLOSE_US 3000000u

// `how` restarts the board, at the end of this pass. It returns only if it couldn't. The first one
// asked for is the one that is done.
void restart_request(void (*how)(void));

// Asked for, and not done yet. False again once `how` has returned: the board runs on.
bool restart_pending(void);

// At the end of each pass. With a restart asked for: ends the SSH sessions, waits for their clients
// (RESTART_CLOSE_US at most) and restarts. Holds the main loop meanwhile, so no command starts;
// `tunnel` (or NULL) is polled, as a session may come through WireGuard.
void restart_poll(void (*tunnel)(void));

#endif
