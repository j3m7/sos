// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The full-screen reader (docs/design/mail-program.md §7): a folder's messages as a list (box.h), a message in the pager over
// it, and the changes that are a key each. The keys are the firmware's reader's (docs/design/mail-reader.md).

#ifndef MAIL_APP_READER_H
#define MAIL_APP_READER_H

// The account's INBOX, until the person leaves. NULL, or why it couldn't go on. `home`: /var/mail/<uid>.
const char *reader_run(const char *home, const char *account);

#endif
