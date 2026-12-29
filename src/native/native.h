// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `native <file> [<arg>...]`: a program compiled from C, run on core 1 with no way out of its own memory
// (docs/design/native.md §12.4). Core 0 only.

#ifndef SOS_NATIVE_H
#define SOS_NATIVE_H

#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

void native_command(shell_t *sh, int argc, char **argv);
// The main loop: loads a program that was started, and collects one whose shell has gone.
void native_poll(void);
// The shell is going: its program is stopped.
void native_forget(shell_t *sh);
// `user del`: stop the user's program. True if they have one running.
bool native_stop_user(uint16_t uid);
// A program that was told to stop, or whose shell has let go of it, hasn't ended yet: it may still hold its files.
bool native_stopping(void);
// Programs have core 1, and another could start beside them, if the memory is enough.
bool native_has_room(void);

#endif
