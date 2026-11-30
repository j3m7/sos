// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The `mail` command (docs/design/email-sync.md; man/mail.txt): accounts so far (phase 2a):
//   mail accounts          the accounts on the card (never their passwords)
//   mail add <name>        console only: asks for the server, user, From and app password, logs
//                          in to check them, then seals the password and saves the account
//   mail check <name>      log in with the stored password and out again
//   mail folders <name>    the account's folders (LIST, STATUS), and which can't be kept on the card
//   mail remove <name>     console only: delete the account file (the mail on the card stays)

#ifndef SOS_MAIL_CMD_H
#define SOS_MAIL_CMD_H

#include "shell/shell.h"

extern const shell_cmd_t mail_commands[];

// The board's one mail lock (a sync, a login, a local change): false if it is taken.
bool mail_lock_take(void);
void mail_lock_release(void);
void mail_help(shell_t *sh);

#endif
