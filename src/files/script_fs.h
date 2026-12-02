// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sh <file>`: shell scripts from the SD card (shell/script.h has how they run).

#ifndef SOS_SCRIPT_FS_H
#define SOS_SCRIPT_FS_H

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t script_commands[];

#endif
