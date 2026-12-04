// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The account files on the card: /var/conf/mail/<name> (mail/account.h has the format). Board
// glue over FatFs; the callers are the console's `mail add` and `mail remove` (which may write
// there: files/path.h protects the directory from everyone else) and any shell's reads.

#ifndef SOS_MAIL_STORE_H
#define SOS_MAIL_STORE_H

#include <stdbool.h>

#include "core/cardpaths.h"
#include "mail/account.h"

#define MAIL_DIR       CARD_MAIL            // the mail itself (docs/design/fs-layout.md §2)
#define MAIL_ACCTS_DIR CARD_MAIL_ACCOUNTS   // settings, under the console-only /var/conf
#define MAIL_STATE_DIR CARD_MAIL_STATE      // sync state: <this>/<account>/<folder>.state
#define MAIL_ACCOUNTS_MAX 16                // files mail_store_each() reports at most (adding has
                                            // no limit: email-sync.md §2)

// Read the account `name`. NULL and *a filled, or what's wrong ("no such account", a parse
// error, no card).
const char *mail_store_load(const char *name, mail_account_t *a);

// What these return when their working space can't be had: compared by address.
extern const char mail_store_oom[];

// True if a file named `name` is in the accounts directory (valid or not).
bool mail_store_exists(const char *name);

// Write a new account (with its sealed password): the accounts directory is made if missing, the
// file is written under a temporary name and renamed into place, so a cut write never leaves a
// half account. Refuses an account that exists. NULL, or what's wrong.
const char *mail_store_add(const mail_account_t *a);

// Change the account's sent= setting (append: the board APPENDs to Sent after a send; false:
// the server files its own copy). The file is rewritten through files/stage.h, so a power cut
// leaves the old file or the new one. *changed: false if it already had that setting (nothing
// written). NULL, or what's wrong.
const char *mail_store_set_sent(const char *name, bool append, bool *changed);

// Remove the account file (not the mail under /var/mail/<name>). NULL, or what's wrong.
const char *mail_store_remove(const char *name);

// Each file in the accounts directory, in directory order, at most MAIL_ACCOUNTS_MAX: its name,
// and either the parsed account (err NULL) or why it doesn't parse. Returns NULL, or why the
// directory can't be read ("" if there is none yet: no accounts).
typedef void (*mail_store_fn)(const char *name, const mail_account_t *a, const char *err,
                              void *arg);
const char *mail_store_each(mail_store_fn fn, void *arg);

#endif
