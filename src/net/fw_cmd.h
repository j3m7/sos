// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `fw` command (man/fw.txt): the filter for incoming traffic.

#ifndef SOS_FW_CMD_H
#define SOS_FW_CMD_H

#include "shell/shell.h"

extern const shell_cmd_t fw_commands[];
void fw_help(shell_t *sh);
// Once, after settings_init() and before the network starts: use the saved rules.
void fw_boot(void);
// Once a pass of the main loop: a change that is on trial goes back when its time is up, and rules
// that couldn't be read are used once they can.
void fw_poll(void);
// Back to the defaults at once: `config reset` made the board nobody's.
void fw_forget(void);

#endif
