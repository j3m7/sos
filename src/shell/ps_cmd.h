// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `ps`: what runs, for the whole board (docs/design/ps-kill.md §2, §4).

#ifndef SOS_PS_CMD_H
#define SOS_PS_CMD_H

#include "core/core1.h"
#include "shell/shell.h"

const char *ps_user(const core1_row_t *r);      // who started it, never empty
void ps_command(shell_t *sh, int argc, char **argv);
// `kill <id>...` by the number `ps` gives, from any session; `kill %<n>` is the shell's own (shell_kill_command()).
void kill_command(shell_t *sh, int argc, char **argv);

#endif
