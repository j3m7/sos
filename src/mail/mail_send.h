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

// The most time the message's file is read for one transfer (#941): over SMTP, from its opening
// before MAIL FROM to its last byte; over IMAP APPEND, the copy to Sent, the same again. The file
// holds the card meanwhile (`sd unmount` waits), and each accepted write resets the servers'
// silence limits, so without it the server's reading pace alone set the time. The largest message
// is a 256 KB body (DRAFT_BODY_MAX) in quoted-printable, at most about 3.1 times that: about
// 830 KB with its header. The board uploads at 250-300 KB/s (files.md), so it takes seconds;
// 10 minutes is enough at 1.4 KB/s, 70 times slower than that. Once the last byte is read the
// file is closed (outbox_source_reading()), so the limit never falls after the final dot: a
// message it stops is not sent, and a copy it stops isn't in Sent.
#define MAIL_SEND_TIME_LIMIT_MS (10u * 60 * 1000)
#define MAIL_SEND_LIMIT_WHY     "the server took the message too slowly (the send's time limit)"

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
