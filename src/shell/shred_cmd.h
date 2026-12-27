// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `shred` command (docs/security/shred.md §3).

#ifndef SOS_SHRED_CMD_H
#define SOS_SHRED_CMD_H

#include "shell/shell.h"

void shred_command(shell_t *sh, char *args);

#endif
