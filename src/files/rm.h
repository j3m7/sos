// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// rm: delete files or empty directories, and with -r whole directory trees, as a shell job
// (#675; rm.c says what is refused and how errors are reported).

#ifndef SOS_RM_H
#define SOS_RM_H

#include "fs/fs.h"
#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t rm_commands[];

// Why the directory `path` (resolved) mustn't go or move, or NULL: it is "/", this shell's
// working directory or above it, or holds another shell's, a running script's or a Lua
// script's (*who: whose). rm and mv ask before deleting or moving a directory.
// (rm_cwd.c, not rm.c: files.c's mv asks too.)
const char *rm_cwd_refusal(shell_t *sh, const char *path, const char **who);

// The same without this shell's own: looked up as `cred`, and `sh`'s directory doesn't count (NULL: every shell's does). For a
// native program's calls, which have no shell of their own to ask for.
const char *rm_cwd_used(const fs_cred_t *cred, const shell_t *sh, const char *path, const char **who);

// Is `path` `top` itself or below it, as the card names them (samepath.h), looked up as `who`
// (the asking shell's credential)? A path too long to compare counts as inside.
bool rm_cwd_within(const fs_cred_t *who, const char *top, const char *path);

#endif
