// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `more <file>` and `<command> | more`: text a screen at a time, printed below what is there. Space shows
// the next screen, Enter a line, q or Ctrl-C ends; no other key does anything. There is no way back and no
// search: the terminal keeps what was read, and `less` is a program (apps/base).

#ifndef SOS_MORE_H
#define SOS_MORE_H

#include "shell/shell.h"

#include <stdbool.h>
#include <stddef.h>

void more_command(shell_t *sh, int argc, char **argv);

// `len` bytes of `text`, a HEAP_EDIT block that is more's from here on (freed at its end, or at once if it
// can't start): a command's output once the command has ended (shell_page()).
void more_text(shell_t *sh, const char *name, char *text, size_t len);

// The output of a command that still runs (shell_page_growing()): more steps the command through
// shell_pipe_feed(), and the block is the shell's until that says the command has ended. False, after saying
// why, if it can't start.
bool more_growing(shell_t *sh, const char *name, char *text, size_t len);

#endif
