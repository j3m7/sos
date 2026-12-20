// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A sent reply's \Answered mark on its original (#915). `mail send` applies it once the SMTP
// connection is closed. When it can't for a reason a later try may get past (memory, a card
// error: the user's decision D6, 2026-12-05), the mark is kept here and the account's next
// `mail sync` applies it before logging in, into the folder's pending changes that the sync then
// pushes. A final reason (the folder reset, the message gone) drops it.
//
// Kept marks: /var/mail/<uid>/_state/<account>/answered/<uidvalidity>-<uid>-<folder hash>.re, each the
// mark's own text (mail/reply.h). The name is made of numbers only (the folder's name is hashed,
// never written into it), one file per message.
//
// Every card call goes through the file layer (src/fs) as `who`, the cred of the shell or job
// that started the mail work (`mail send`'s, `mail sync`'s, `mail add`'s: files_cred()); the
// files are under /var/mail, which isn't protected.

#ifndef SOS_MAIL_ANSWERED_H
#define SOS_MAIL_ANSWERED_H

#include <stdbool.h>
#include <stddef.h>

#include "fs/fs.h"
#include "mail/mailpath.h"
#include "mail/reply.h"
#include "mail/sync.h"

#define MAIL_ANSWERED_MAX       2000    // kept marks per account; past it one more is dropped
#define MAIL_ANSWERED_PER_SYNC  4       // applied by one sync (each loads its folder's state)

// \Answered on m's message, queued in its folder's pending changes (mail_change_flag(), with the
// mark's UIDVALIDITY). NULL when done (or already so), else why not.
const char *mail_answered_apply(const fs_cred_t *who, const mail_ref_t *ref,
                                const mail_reply_mark_t *m);
// Whether why (from mail_answered_apply()) is final: the mark can never apply.
bool mail_answered_final(const char *why);

// mail_answered_keep()'s working space: the caller's, taken before memory ran short (mail send's
// job holds one), so keeping a mark never needs memory of its own.
typedef struct {
    fs_dir_t d;
    fs_stat_t st;
    char dir[MAIL_SYNC_PATH_MAX], to[MAIL_SYNC_PATH_MAX];
} mail_answered_work_t;

// Keeps the mark file at `mark` (already checked against its draft; m is its content) for the
// next sync: moved into the account's directory. NULL when kept; else why it is lost, and the
// file at `mark` is removed.
const char *mail_answered_keep(const fs_cred_t *who, const mail_ref_t *ref, const char *mark,
                               const mail_reply_mark_t *m, mail_answered_work_t *w);

typedef struct {
    unsigned applied;       // \Answered queued; their files removed
    unsigned dropped;       // final, or not a valid mark: removed (each logged)
    unsigned left;          // still kept (memory or the card again, or past MAIL_ANSWERED_PER_SYNC)
} mail_answered_result_t;

// The account's next sync, before it logs in: up to MAIL_ANSWERED_PER_SYNC kept marks applied.
// Each flush starts past the marks the last one left in place for a reason that may pass, so a few
// such marks can't hold back the rest.
// NULL, or why none could be looked at (r then says nothing was done).
const char *mail_answered_flush(const fs_cred_t *who, const mail_ref_t *ref,
                                mail_answered_result_t *r);

// The account's mailbox changed (mail add found another one's sync state): its kept marks are
// for the old one and go. The caller's work space: a directory handle, an fs_stat_t and a path
// buffer.
unsigned mail_answered_drop_all(const fs_cred_t *who, const mail_ref_t *ref, fs_dir_t *d,
                                fs_stat_t *st, char *path, size_t cap);

#endif
