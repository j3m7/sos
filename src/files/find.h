// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// find: the paths in directory trees on the card, by name and kind, as a shell job over the tree
// walker (walk.h).

#ifndef SOS_FIND_H
#define SOS_FIND_H

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t find_commands[];

#endif
