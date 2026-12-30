// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Small commands people know from Linux: free, uname, date, sleep and, with a card, df.

#ifndef SOS_INFO_CMDS_H
#define SOS_INFO_CMDS_H

#include "shell/shell.h"

// The commands, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t info_commands[];

#endif
