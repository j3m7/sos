// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `pkg`: packages installed, updated, removed and listed, as a shell job (docs/design/packages.md §5, §6).

#ifndef SOS_PKGCMD_H
#define SOS_PKGCMD_H

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t pkg_commands[];
void pkg_help(shell_t *sh);

#endif
