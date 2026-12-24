// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// ls: list directories and files on the SD card, laid out as GNU ls does (ls.c).

#ifndef SOS_LS_H
#define SOS_LS_H

#include <stdint.h>

#include "shell/shell.h"

// The command, for shell_execute() and Tab (a table as shell.h describes).
extern const shell_cmd_t ls_commands[];

// The clock `ls -l` tells a recent date from an old one by (UTC seconds). Weak: a test has its own.
int64_t ls_now(void);

#endif
