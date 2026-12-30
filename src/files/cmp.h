// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// cmp: whether two files have the same bytes, as a shell job.

#ifndef SOS_CMP_H
#define SOS_CMP_H

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t cmp_commands[];

#endif
