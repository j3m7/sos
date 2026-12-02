// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// du: the size of directory trees on the card, bytes and space used, as a shell job over the tree
// walker (#680; du.c says how a directory's own space is counted).

#ifndef SOS_DU_H
#define SOS_DU_H

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t du_commands[];

#endif
