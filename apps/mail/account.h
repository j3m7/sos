// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An account and its server: the settings as they are on the card (settings.h), the login, and a sync of its folders
// (sync.h). The password is the user's secret, which core 0 sends: the program never has it. One at a time; each call
// opens the connection and closes it, however it ends.

#ifndef MAIL_APP_ACCOUNT_H
#define MAIL_APP_ACCOUNT_H

#include <stdbool.h>
#include <stddef.h>

#include "conn.h"
#include "settings.h"

// `home`: /var/mail/<uid>. False from each of these: account_error() says why, safe for a terminal.
bool account_settings(const char *home, const char *name, settings_t *s);
// Logs in and out. *folders: how many the server has.
bool account_check(const char *home, const char *name, const account_ui_t *ui, settings_t *s, unsigned *folders);
// `only`: this folder, as the server has it or as it is shown. NULL: INBOX and the one marked as Sent. The server's list of its
// folders is saved too (mail/folderlist.h).
bool account_sync(const char *home, const char *name, const char *only, const account_ui_t *ui);
// A message that was sent into the server's Sent, for an account whose server doesn't do that itself.
typedef struct { const char *text; size_t n, at; } account_copy_t;
bool account_keep_sent(const char *home, const char *name, const settings_t *s, account_copy_t *copy, const account_ui_t *ui);
const char *account_error(void);
void account_progress(char *out, size_t cap);   // where a sync is, in a few words: for `wait`

// Somebody else's text, without what a terminal would act on; good until the next call.
const char *plain(const char *text);

#endif
