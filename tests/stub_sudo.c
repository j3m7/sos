// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// shell/sudo.h for tests that link the shell core but don't use `sudo` (test_shell_line.c does).

#include "shell/sudo.h"

#include <stddef.h>

const char *sudo_rest(const char *line) { (void)line; return NULL; }
bool sudo_typed(shell_t *sh, const char *rest) { (void)sh, (void)rest; return false; }
bool sudo_session_word(int argc, char **argv) { (void)argc, (void)argv; return false; }
void sudo_log_name(const shell_t *sh, const char *name) { (void)sh, (void)name; }
bool sudo_asking(const shell_t *sh) { (void)sh; return false; }
