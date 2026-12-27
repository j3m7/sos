// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `route` command (man/route.txt): root's own routes, saved with the network's settings.

#ifndef SOS_ROUTE_CMD_H
#define SOS_ROUTE_CMD_H

#include "shell/shell.h"

extern const shell_cmd_t route_commands[];
void route_help(shell_t *sh);
// Once, after settings_init() and before the network starts: use the saved routes.
void route_boot(void);
// Once a pass of the main loop: a change that is on trial goes back when its time is up, and routes
// that couldn't be read are used once they can.
void route_poll(void);
// None from now on: `config reset` made the board nobody's.
void route_forget(void);

// The tunnel's settings changed: say which routes into it they no longer allow.
void route_tunnel_note(shell_t *sh);

#endif
