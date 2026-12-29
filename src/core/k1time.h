// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_K1TIME_H
#define SOS_K1TIME_H

#include "shell/shell.h"

// `k1time [<times>]`, test builds only (-DSOS_TEST_COMMANDS=ON): what making a firmware signing key,
// its public half, a signature and its check cost this board (docs/design/signing.md §9): the longest
// time core 0 was held, the heap, the stack. The key is a throwaway.
void k1time_command(shell_t *sh, int argc, char **argv);

#endif
