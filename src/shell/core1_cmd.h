// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `core1`: what core 1 runs, whatever kind of task it is (core/core1.h), and `core1 stop`.

#ifndef SOS_SHELL_CORE1_CMD_H
#define SOS_SHELL_CORE1_CMD_H

#include "shell/shell.h"

void core1_command(shell_t *sh, int argc, char **argv);

#endif
