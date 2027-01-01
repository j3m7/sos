// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tar and unzip as programs (apps/tar) in a host test, over the test's card: see tar_program.c.

#ifndef TAR_PROGRAM_H
#define TAR_PROGRAM_H

#include <stdbool.h>

#include "shell/shell.h"

// The program at `module` (tests/CMakeLists.txt), run to its end as `sh`'s user in its directory: its exit status, or -1 if it was
// stopped. What it prints goes to shell_write() and shell_ewrite().
int tar_program_run(const char *module, shell_t *sh, int argc, char **argv);

extern unsigned tar_program_calls;              // it has made, or with the last run
// Before each call is served: another user's turn. true: it isn't served, SOS ends the program there, as after a Ctrl-C.
extern bool (*tar_program_before)(int number, const char *path);
extern bool tar_program_write_fails;            // nobody reads its output any more
extern bool tar_program_terminal;               // it has one for a progress line
extern bool tar_program_cut;                    // it said that its output isn't whole
extern unsigned tar_program_lines;              // progress lines drawn

#endif
