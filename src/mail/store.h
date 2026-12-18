// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The account files on the card: /var/conf/mail/<name> (mail/account.h has the format). Board glue
// over the file layer; the callers are the console's `mail add` and `mail remove` (which may write
// there: files/path.h protects the directory from everyone else) and any shell's reads.

#ifndef SOS_MAIL_STORE_H
#define SOS_MAIL_STORE_H

#include <stdbool.h>

#include "core/cardpaths.h"
#include "fs/fs.h"
#include "mail/account.h"

#define MAIL_DIR       CARD_MAIL            // the mail itself (docs/design/fs-layout.md §2)
#define MAIL_ACCTS_DIR CARD_MAIL_ACCOUNTS   // settings, under the protected /var/conf (root's)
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

// The calls that change the accounts directory (add, set_sent, remove) do it as `who`, the shell
// that asked (files_cred(): FS_ROOT, as only root's commands call them); the reads
// (load, exists, each) go as FS_SYSTEM, SOS reading its own settings for any shell's mail.

// Write a new account (with its sealed password) as `who`: the accounts directory is made if
// missing, the file is written under a temporary name and renamed into place, so a cut write
// never leaves a half account. Refuses an account that exists. NULL, or what's wrong.
const char *mail_store_add(const fs_cred_t *who, const mail_account_t *a);

// Change the account's sent= setting (append: the board APPENDs to Sent after a send; false:
// the server files its own copy). The file is rewritten through files/stage.h, so a power cut
// leaves the old file or the new one, as `who`. *changed: false if it already had that setting
// (nothing written). NULL, or what's wrong.
const char *mail_store_set_sent(const fs_cred_t *who, const char *name, bool append,
                                bool *changed);

// Remove the account file (not the mail under /var/mail/<name>) as `who`. NULL, or what's wrong.
const char *mail_store_remove(const fs_cred_t *who, const char *name);

// Each file in the accounts directory, in directory order, at most MAIL_ACCOUNTS_MAX: its name,
// and either the parsed account (err NULL) or why it doesn't parse. Returns NULL, or why the
// directory can't be read ("" if there is none yet: no accounts).
typedef void (*mail_store_fn)(const char *name, const mail_account_t *a, const char *err,
                              void *arg);
const char *mail_store_each(mail_store_fn fn, void *arg);

#endif
