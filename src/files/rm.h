// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// rm: delete a file or an empty directory, and with -r a whole directory tree as a shell job
// (#675; rm.c says what is refused and how errors are reported).

#ifndef SOS_RM_H
#define SOS_RM_H

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t rm_commands[];

#endif
