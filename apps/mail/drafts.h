// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An account's drafts: /var/mail/<uid>/_drafts/<account>/<name>, each a text (mail/draft.h). Beside a reply's draft, <name>.re names the
// message it answers (mail/reply.h), and <name>.maybe says that it may have been sent (send.h). Plain C over the C library's files.

#ifndef MAIL_APP_DRAFTS_H
#define MAIL_APP_DRAFTS_H

#include <stdbool.h>
#include <stddef.h>

#include "proto/draft.h"

#define DRAFTS_MAX  99
#define DRAFTS_NAME 33                  // with its zero

typedef enum { DRAFT_NEW, DRAFT_REPLY, DRAFT_REPLY_ALL, DRAFT_FORWARD } draft_make_t;

bool drafts_name_ok(const char *name);  // a-z, 0-9, '-' and '_', 32 at most
void drafts_path(const char *home, const char *account, const char *name, char *out, size_t cap);

// A new draft. `message`: the file of the one that is answered or passed on, of whose text there is only the header with
// `header_only`; `self`: the account's own addresses, which a reply doesn't go to. *note: what the person should know, or "".
// NULL, or why there is none.
const char *drafts_make(const char *home, const char *account, draft_make_t what, const char *message, bool header_only,
                        const char *const self[2], char name[DRAFTS_NAME], char *note, size_t cap);

typedef struct {
    char name[DRAFTS_NAME];
    bool maybe;                         // it may have been sent
    unsigned more;                      // recipients beside the first
    char to[DRAFT_ADDR_MAX + 1];        // "": none that can be read
    char subject[DRAFT_SUBJECT_MAX + 1];
} drafts_row_t;

// Those there are, `cap` at most, the ones that are numbered by their number. Below 0: errno.
int drafts_list(const char *home, const char *account, drafts_row_t *to, unsigned cap);
bool drafts_remove(const char *path);   // with what is beside it. False: errno, and all of it stays

// The draft was sent: the message it answers is marked so, here; the next sync tells the server. `in_reply_to`: the sent
// message's, which has to be the one that is named. NULL: done, or it is no reply; or why not.
const char *drafts_answered(const char *home, const char *account, const char *path, const char *in_reply_to);

#endif
