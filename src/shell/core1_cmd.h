// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// TEST BUILDS ONLY: `core1 resets`, `core1 box` and `core1 user`. What runs on core 1 is `ps`'s to say.

#ifndef SOS_SHELL_CORE1_CMD_H
#define SOS_SHELL_CORE1_CMD_H

#include "shell/shell.h"

void core1_command(shell_t *sh, int argc, char **argv);

#endif
