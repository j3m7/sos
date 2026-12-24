// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `irc setup`, `irc show` and `irc forget`: a user's saved settings (irc_store.h).

#ifndef SOS_IRC_SETUP_H
#define SOS_IRC_SETUP_H

#include "shell/shell.h"

void irc_setup(shell_t *sh);
void irc_show(shell_t *sh);
void irc_forget(shell_t *sh);

#endif
