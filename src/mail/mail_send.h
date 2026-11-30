// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail compose, mail drafts, mail send, mail reply (docs/design/email-send.md §1): board glue over outbox.h,
// smtp.h and the editor. Dispatched from mail_cmd.c.

#ifndef SOS_MAIL_SEND_H
#define SOS_MAIL_SEND_H

#include <stdbool.h>

#include "shell/shell.h"

#define MAIL_DRAFT_NAME_MAX 32

// A draft's name: 1-32 of a-z, 0-9, '-' and '_' (never a path, never "x.maybe").
bool mail_draft_name_ok(const char *name);

void mail_compose_cmd(shell_t *sh, const char *account, const char *draft);
void mail_drafts_cmd(shell_t *sh, const char *account);
void mail_send_cmd(shell_t *sh, const char *account, const char *draft);

// mail reply [-a] <account> <n> [<folder>]: a draft answering message n of `mail list` (-a: and
// everyone it went to), with its text quoted, opened in the editor (email-send.md §8).
void mail_reply_cmd(shell_t *sh, const char *account, const char *number, const char *folder,
                    bool all);

#endif
