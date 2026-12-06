// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// rm: delete files or empty directories, and with -r whole directory trees, as a shell job
// (#675; rm.c says what is refused and how errors are reported).

#ifndef SOS_RM_H
#define SOS_RM_H

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t rm_commands[];

// Why the directory `path` (resolved) mustn't go or move, or NULL: it is "/", this shell's
// working directory or above it, or holds another shell's, a running script's or a Lua
// script's (*who: whose). rm and mv ask before deleting or moving a directory.
const char *rm_cwd_refusal(shell_t *sh, const char *path, const char **who);

#endif
