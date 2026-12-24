// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `irc`: the IRC client as a command (irc_cmd.c).

#ifndef SOS_IRC_CMD_H
#define SOS_IRC_CMD_H

#include "shell/shell.h"

extern const shell_cmd_t irc_commands[];
void irc_help(shell_t *sh);

#endif
