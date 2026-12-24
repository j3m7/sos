// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `update` command (shell/shell.c lists it), on a board with update slots
// (docs/design/ota.md §7). Today it only shows what is in them.

#ifndef SOS_UPDATE_CMD_H
#define SOS_UPDATE_CMD_H

#include "shell/shell.h"

void update_command(shell_t *sh, char *args);

#endif
