// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A console command that runs on behind the console's lock (#701). When the console locks
// itself (idle, or the USB terminal gone) while a command runs or asks a question, the command
// isn't ended: the console's shell keeps it, and only its channel changes.
//
// - The console's shell is bound to a holding channel: nothing typed reaches it, and its output
//   goes into a bounded buffer (holdbuf.h). Its write space is the room left (none for a
//   full-screen program), so a job that waits for room pauses once the buffer is full, and
//   nothing of its output is lost. Output that doesn't wait (the prompt after it ends, a status
//   line, a "^C") can overflow the buffer: then the oldest goes, and the replay says how much.
//   Its channel has no terminal (columns -1): no progress line is drawn into the buffer.
// - A second shell, allocated for the purpose, takes the real console channel and asks for the
//   password there (shell/login.c): keys typed, Ctrl-C included, go to that shell only.
// - After the right password (and the greeting), console_resume() writes out what was held, then
//   binds the console's shell back to the console: a full-screen program redraws
//   (KEY_ATTACHED), a prompt or a question is drawn again. The second shell draws nothing more,
//   and is freed on the next pass. The buffer is wiped before it is freed.
// - Messages (wall, chat) and log lines are not delivered to a locked console: they wait, as
//   on any locked console, and never go into the buffer.
// Without the memory for the second shell and the buffer (about 7 KB) the command is ended as
// before, and the console says why.

#ifndef SOS_CONSOLE_HOLD_H
#define SOS_CONSOLE_HOLD_H

#include <stdbool.h>
#include <stddef.h>

#include "shell/shell.h"

#define CONSOLE_HOLD_BUF 4096       // output held while locked
#define CONSOLE_HOLD_KEEP 256       // of it, kept for output that doesn't wait (prompts, notes)

// At boot, after the console's shell is bound: its channel, restored on resume.
void console_hold_init(shell_t *console, const shell_io_t *io, void *ctx);

// The login hooks (login_hooks_t.hold and .resume).
shell_t *console_hold(shell_t *console);
void console_resume(shell_t *console);

// From the main loop, after the console's shell: runs the password shell while there is one,
// and frees it once the console is back.
void console_hold_poll(void);

// Is the console's shell on the holding channel?
bool console_held(void);

#endif
