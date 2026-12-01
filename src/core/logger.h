// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `logger`'s line into the log (the command's words are parsed in shell.c): the user facility,
// tagged with the shell it came from, at most LOGGER_PER_SEC lines a second from ALL shells
// together (#493). One limit per shell let three sessions put 30 lines a second into the 4 KB
// history, which holds about 25, and push a login out before it reached auth.log.

#ifndef SOS_LOGGER_H
#define SOS_LOGGER_H

#include <stdbool.h>

#define LOGGER_PER_SEC 10

// Log `msg` at `level` from the shell `io` ("console", "ssh"), with `name` (the session's key
// comment, as `who` shows it) when there is one. False, nothing logged, if the shells together
// are past LOGGER_PER_SEC this second; the next line logged says how many were refused.
bool logger_line(int level, const char *io, const char *name, const char *msg);

#endif
