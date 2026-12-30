// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The saved settings on the card, irc.conf in the user's home, and the commands on them: `irc setup`, `irc show`, `irc forget`.

#ifndef IRC_SETUP_H
#define IRC_SETUP_H

#include <stdio.h>

#include "irc_conf.h"

// What `irc` alone connects with. False: there is none, and it has said why. *old: the file is the
// built-in client's, with a password that no program can open.
bool setup_load(irc_conf_t *c, bool *old);
#define SETUP_OLD_PASSWORD "irc: the password saved by the built-in irc can't be carried over\n"

// How the account's password is stored, as `mail add` says it. `other`: there is a secret of that name for another server.
void setup_how_to_add(FILE *to, const irc_conf_t *c, bool other);

// Each is the program's exit status.
int setup_ask(void);
int setup_show(void);
int setup_forget(void);

#endif
