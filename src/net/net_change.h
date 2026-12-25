// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `fw` and `route` have in common as commands: who is asking, and what is said of the trial
// (net/net_trial.h) they share.

#ifndef SOS_NET_CHANGE_H
#define SOS_NET_CHANGE_H

#include "net/net_trial.h"
#include "shell/shell.h"

// "<command>: <why>", and the command has failed.
void net_change_failed(shell_t *sh, const char *command, const char *why);
// Who is asking. False after saying why not: a change needs somebody who can be locked out, or
// can't be, and who is there: a script or `watch` would do it again each time it went back.
bool net_change_who(shell_t *sh, const char *command, net_who_t *w);
// If a change is on trial, whosever: how long it still lasts and what keeps it.
void net_change_trial(shell_t *sh);
// Refused, as another change is on trial.
void net_change_busy(shell_t *sh, const char *command);
// The words from argv[from] on, as one line. False: too long, or there are none.
bool net_change_words(char *out, size_t cap, int argc, char **argv, int from);

#endif
