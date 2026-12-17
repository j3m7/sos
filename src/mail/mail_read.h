// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `mail` subcommands that read only the card (docs/design/email-sync.md §6): no network.
//   mail list <account> [<folder>]       the folder's messages, newest first, numbered 1, 2, ...
//   mail read [-r] <account> <n> [<folder>]   message n of that list, decoded (mime_view.h), in
//                                        the pager; -r: as stored
// The folder is INBOX unless named (as the server names it, or as `mail folders` shows it).

#ifndef SOS_MAIL_READ_H
#define SOS_MAIL_READ_H

#include <stdbool.h>
#include <stddef.h>

#include "fs/fs.h"
#include "shell/shell.h"

// Where a folder is, as `mail list` finds it (the mail reader opens a folder the same way): from
// what the user typed (INBOX, the server's name in modified UTF-7, or the name as shown, with '/'
// or '.' between levels), the folder's card name into `mapped` ("" for INBOX) and its state file
// into `state`, as `who`. False if none of those spellings has been synced. Keep the name as it
// was typed for anything sent to the server (`mail sync`'s folder argument accepts the server's
// name, the shown name or INBOX, mail_cmd.c only_matches()), not `mapped`, which is the card's.
bool mail_folder_resolve(const fs_cred_t *who, const char *account, const char *folder,
                         char *mapped, size_t cap, char *state, size_t state_cap);
// The folder's Maildir ("/var/mail/<account>[/<mapped>]") from the account and `mapped`. False
// if it doesn't fit in `cap`.
bool mail_folder_maildir(const char *account, const char *mapped, char *out, size_t cap);

void mail_list_cmd(shell_t *sh, const char *account, const char *folder);
void mail_read_cmd(shell_t *sh, const char *account, const char *number, const char *folder,
                   bool raw);

// The stored file of message <number> (as `mail list` numbers it) of the folder: its full Maildir
// path (/var/mail/<account>[/<folder>]/cur/<name>) into out, and whether only its header is
// stored. The folder's state is loaded and freed again at once. False after saying why (and
// shell_job_failed()). The caller holds the mail lock (docs/design/email-mime.md §8).
bool mail_msg_path(shell_t *sh, const char *cmd, const char *account, const char *number,
                   const char *folder, char *out, size_t cap, bool *header_only);

// 2d (email-sync.md §6a): changes made here, pushed at the next sync. Each takes the board's
// mail lock (mail_lock_take()) for its few card operations.
//   mail flag <account> <n> seen|unseen|flagged|unflagged [<folder>]
//   mail delete <account> <n> [<folder>]      (in Trash: permanent, after a question)
void mail_flag_cmd(shell_t *sh, const char *account, const char *number, const char *what,
                   const char *folder);
void mail_delete_cmd(shell_t *sh, const char *account, const char *number, const char *folder);
// `mail move`'s local half, once mail_cmd.c has checked the target against LIST and given it
// its index in the account's targets file (the caller holds the lock). False after saying why.
bool mail_move_local(shell_t *sh, const char *account, const char *number, const char *folder,
                     unsigned target);

#endif
