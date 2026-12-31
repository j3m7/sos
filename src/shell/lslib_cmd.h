// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `lslib`: what programs share in memory, and who uses it (docs/design/shared-code.md §10).

#ifndef SOS_LSLIB_CMD_H
#define SOS_LSLIB_CMD_H

#include "shell/shell.h"

void lslib_command(shell_t *sh, int argc, char **argv);

#endif
