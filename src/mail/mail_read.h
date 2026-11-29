// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `mail` subcommands that read only the card (docs/design/email-sync.md §6): no network.
//   mail list <account> [<folder>]       the folder's messages, newest first, numbered 1, 2, ...
//   mail read <account> <n> [<folder>]   message n of that list, in the pager
// The folder is INBOX unless named (as the server names it, or as `mail folders` shows it).

#ifndef SOS_MAIL_READ_H
#define SOS_MAIL_READ_H

#include "shell/shell.h"

void mail_list_cmd(shell_t *sh, const char *account, const char *folder);
void mail_read_cmd(shell_t *sh, const char *account, const char *number, const char *folder);

#endif
