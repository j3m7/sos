// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `wg` command (man/wg.txt).

#ifndef SOS_WG_CMD_H
#define SOS_WG_CMD_H

#include "shell/shell.h"

extern const shell_cmd_t wg_commands[];
void wg_help(shell_t *sh);
// `net`'s line on the tunnel: its address and state. Nothing while it is off.
void wg_net_line(shell_t *sh);

#endif
