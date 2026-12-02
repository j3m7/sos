// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `clear` (#671, man/clear.txt): clear the screen and the terminal's scrollback, as `clear` does
// on Linux: ESC[H ESC[2J ESC[3J. It is Ctrl-L as a command, so a pasted or recalled line can
// clear too, and it also drops the scrollback, so something sensitive shown before is really
// gone. Terminals that don't know ESC[3J ignore it.

#ifndef SOS_CLEAR_CMD_H
#define SOS_CLEAR_CMD_H

#include "shell/shell.h"

// The sequence it sends.
#define CLEAR_SEQ "\x1b[H\x1b[2J\x1b[3J"

// No arguments. Sends nothing without a terminal (ssh -T, a detached session) and, through
// shell_term_ctl(), nothing into a pipe or a file.
void clear_command(shell_t *sh, char *args);

#endif
