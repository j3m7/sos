// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

// The `timectl` and `nts` commands (shell/shell.c lists them).

#ifndef SOS_TIME_CMD_H
#define SOS_TIME_CMD_H

#include "shell/shell.h"

void timectl_command(shell_t *sh, char *args);     // `timectl ...`
void nts_command(shell_t *sh, char *args);      // `nts ...`
extern const shell_word_t timectl_words[];         // what Tab offers after `timectl`
extern const shell_word_t nts_words[];          // and after `nts`

// The NTS servers the board knows, for Tab: the build's default and the one set with
// `timectl server` (also offered by `ping`).
void time_nts_servers(shell_value_fn fn, void *arg);

#endif
