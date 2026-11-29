// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_MDBENCH_H
#define SOS_MDBENCH_H

#include "shell/shell.h"

// `mdbench <new dir> [count [size]]` and `mdbench clean <dir>`, test builds only
// (SOS_TEST_COMMANDS): time Maildir operations on the card (email phase 0, mdbench.c).
void mdbench_command(shell_t *sh, int argc, char **argv);

#endif
