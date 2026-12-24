// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `update` command (shell/shell.c lists it), on a board with update slots
// (docs/design/ota.md §7). It shows what is in them; with
// SOS_UPDATE_INSTALL, `update install <file>` writes an image into the idle one.

#ifndef SOS_UPDATE_CMD_H
#define SOS_UPDATE_CMD_H

#include "shell/shell.h"

void update_command(shell_t *sh, int argc, char **argv);

#ifdef SOS_UPDATE_INSTALL
#define UPDATE_FLAGS SHELL_PATH         // Tab completes the file
void update_install(shell_t *sh, const char *name);      // update_install.c
#else
#define UPDATE_FLAGS 0
#endif

#endif
