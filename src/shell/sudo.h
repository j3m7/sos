// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sudo <command line>` (docs/design/sudo.md): one line as root, from a session whose key may, after
// the console password. The shell core calls these for a line typed at the prompt; it runs the line.

#ifndef SOS_SUDO_H
#define SOS_SUDO_H

#include <stdbool.h>

#include "shell/shell.h"

// What follows `sudo` if `line` starts with that word as typed (unquoted), else NULL.
const char *sudo_rest(const char *line);

// `sudo <rest>` was typed. True: run it as root now (a root login's own, or the password was right in
// this session within the last minute). False: refused, saying why, or the password is asked, and the
// line runs once it was right. `sudo -k` ends the minute.
bool sudo_typed(shell_t *sh, const char *rest);

// Is this command the session's own, which `sudo` never runs (fg, cd, logout without a number)?
bool sudo_session_word(int argc, char **argv);

// A command's name was a pattern, which the line's own log entry has: logs what the line's commands are.
void sudo_log_name(const shell_t *sh, const char *name);

// Does the shell's foreground ask for the password, or check it?
bool sudo_asking(const shell_t *sh);

// `sudo` where it isn't a line's first word, or alone: how it is used.
void sudo_command(shell_t *sh, int argc, char **argv);

#endif
