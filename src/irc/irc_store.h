// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A user's IRC settings on the card: ~/irc.conf, theirs and private (0600); root, who has no home,
// has /var/conf/irc.conf. Read and written as the user (files_cred()). And the password in them,
// sealed with this board's key where there is one (a build with mail, whose key it is:
// mail/mailkey.h).

#ifndef SOS_IRC_STORE_H
#define SOS_IRC_STORE_H

#include "irc/irc_conf.h"
#include "shell/shell.h"

// NULL, or what went wrong. *found is false, with no error, when there are no settings.
const char *irc_store_load(shell_t *sh, irc_conf_t *c, bool *found);
// Over what is there, or not at all.
const char *irc_store_save(shell_t *sh, const irc_conf_t *c);
const char *irc_store_forget(shell_t *sh, bool *found);

// NULL if a password can be kept now, else why not.
const char *irc_store_no_secrets(void);
// Seal the password for *c into it; false if it can't be.
bool irc_store_seal(irc_conf_t *c, const char *pw, size_t n);
// c's password into out (IRC_PASS_MAX + 1 bytes), which the caller wipes.
bool irc_store_open(const irc_conf_t *c, char *out);

#endif
