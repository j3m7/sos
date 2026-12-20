// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `mail owner <user>/<name> <user>` (root's): an account given to another user
// (docs/design/permissions.md §9). It takes the board's one mail session and is refused while that
// is busy. In order:
//   1. the new owner's account file is written, its password sealed again for them (opened with the
//      old seal, which binds the old owner, and sealed with the new: the password is never asked
//      for), and marked as arriving (store.h);
//   2. the account's files are given: every file and directory under its five trees (the Maildir,
//      _state, _drafts, _out and _saved of the old owner's /var/mail/<uid>) written one inode at a
//      time, as a card job whose count is shown;
//   3. the five directories are renamed into the new owner's /var/mail/<uid>;
//   4. the old account file and the mark are removed.
// Run again after a power cut or a Ctrl-C it finds the mark and goes on; without the mark it is
// refused if the user has an account of that name, or mail kept under it. A mail reader that has
// the account open holds paths, not a lock: its next act finds them gone and says so.

#ifndef SOS_MAIL_OWNER_H
#define SOS_MAIL_OWNER_H

#include "shell/shell.h"

void mail_owner_cmd(shell_t *sh, const char *spec, const char *user);

#endif
