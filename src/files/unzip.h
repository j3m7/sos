// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// unzip: .zip archives on the card listed and extracted, as a shell job
// (docs/design/archives.md §11).

#ifndef SOS_UNZIP_H
#define SOS_UNZIP_H

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t unzip_commands[];
void unzip_help(shell_t *sh);

#endif
