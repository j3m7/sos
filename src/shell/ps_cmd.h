// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `ps`: what runs, for the whole board (docs/design/ps-kill.md §2, §4).

#ifndef SOS_PS_CMD_H
#define SOS_PS_CMD_H

#include "shell/shell.h"

void ps_command(shell_t *sh, int argc, char **argv);

#endif
