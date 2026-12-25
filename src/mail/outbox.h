// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `mail send` does on the card (docs/design/email-send.md §4, §5.2, §7): build the outgoing
// message from a draft file, stream it to the SMTP engine bound to the bytes the person confirmed,
// and settle the files once the outcome is known. Pure C over the file layer (src/fs) and
// wolfCrypt's SHA-256, host tested on a RAM card with the fake SMTP server; the shell side
// (questions, TLS) is mail_send.c.
//
// The build, a bounded amount per step for the main loop:
//   1. the draft read and parsed once (draft.h), its shape and envelope digested (SHA-256);
//   2. the message's headers written (message.h) into /var/mail/_out/<account>/<id>.eml, staged
//      (files/stage.h), its bytes hashed as they're written;
//   3. the draft read again, its body written through the builder; its digest must equal the
//      first (the draft didn't change in a way the headers depend on), the stage committed.
// One draft_t serves both parses. What it leaves is an outbox_env_t: the envelope (from, the
// recipients for RCPT TO, the subject and the body's first lines to show), the .eml's path, size
// and SHA-256. The confirmation is shown from it, and RCPT TO comes from it: nothing of the
// envelope is read from the card again.
//
// Every file call goes through the layer as the `who` each call is given: the cred of the shell
// that started the send (files_cred(), taken once by mail_send.c when the work starts). All of it
// is mail data in /var/mail (and stage.h's /var/tmp).
//
// The send: outbox_source_t hands the .eml to smtp_send() and hashes it as it goes; its check
// (before the final dot) refuses if the bytes aren't the confirmed ones: size or SHA-256.
//
// Afterwards (outbox_settle()): sent, the draft (and any "maybe" mark) removed, the .eml removed
// unless it is to be appended to Sent; not sent, the .eml removed, the draft kept; maybe sent,
// both kept and the draft marked (<draft>.maybe) so `mail drafts` says so.

#ifndef SOS_MAIL_OUTBOX_H
#define SOS_MAIL_OUTBOX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "fs/fs.h"
#include "mail/draft.h"
#include "mail/message.h"
#include "mail/session.h"
#include "mail/smtp.h"

#define OUTBOX_PATH_MAX    128
#define OUTBOX_PREVIEW_MAX 400          // bytes of the body shown before the question
#define OUTBOX_PREVIEW_LINES 5
#define OUTBOX_STEP_READ   2048         // draft bytes read per step at most

typedef struct {
    char from[DRAFT_ADDR_MAX + 1];
    char rcpt[DRAFT_RCPT_MAX][DRAFT_ADDR_MAX + 1];
    uint8_t kind[DRAFT_RCPT_MAX];       // draft_kind_t
    unsigned nrcpt;
    char subject[DRAFT_SUBJECT_MAX + 1];
    char preview[OUTBOX_PREVIEW_MAX + 1];   // the body's first lines (UTF-8, LF-ended)
    bool preview_cut;                   // there's more body than shown
    char message_id[MAIL_MSG_ID_MAX + 1];
    char in_reply_to[DRAFT_IDS_MAX + 1];    // the draft's ("" if none): a reply mark must match
    char eml[OUTBOX_PATH_MAX];          // the built message
    uint32_t size;
    uint8_t hash[WC_SHA256_DIGEST_SIZE]; // its SHA-256
    // The draft as it was built (#526, F046): a draft that differs at the settle was edited
    // meanwhile and is kept. Its modification time is fs_stat()'s, to the second: an edit
    // within it keeping the size isn't seen.
    uint32_t draft_size;
    int64_t draft_mtime;
    // The "maybe sent" mark (#526, F038): made by outbox_mark_inflight() before the message goes
    // out, so a reset while waiting for the server's answer leaves it; mark_before: the draft
    // already carried one from an earlier attempt (it stays, whatever this one's outcome).
    bool mark_made, mark_before;
} outbox_env_t;

typedef enum {
    OUTBOX_RUNNING,
    OUTBOX_DONE,
    OUTBOX_FAILED,
} outbox_result_t;

typedef struct outbox_build outbox_build_t;

size_t outbox_build_size(void);

// Begin building draft_path into out_dir (made if missing) as `o` says (from, date, random), every
// file call of the build as `who` (kept in b).
// The envelope is filled as the build goes; valid once outbox_build_step() says DONE. False, with
// outbox_build_error(), if it can't begin (a path that doesn't fit, the draft can't be opened).
bool outbox_build_start(outbox_build_t *b, const fs_cred_t *who, const char *draft_path,
                        const char *out_dir, const mail_msg_opts_t *o, outbox_env_t *env);
outbox_result_t outbox_build_step(outbox_build_t *b);
const char *outbox_build_error(const outbox_build_t *b);
// Give up (Ctrl-C, the session ended): files closed, the stage removed. Safe after DONE/FAILED.
void outbox_build_end(outbox_build_t *b);

// The message to SMTP, checked against env, read as `who`. Opened before smtp_send(); body() for
// it.
typedef struct outbox_source outbox_source_t;
size_t outbox_source_size(void);
bool outbox_source_open(outbox_source_t *s, const fs_cred_t *who, const outbox_env_t *env);
smtp_body_t outbox_source_body(outbox_source_t *s);
// The same for IMAP APPEND (mail_session_append()): the same reading, hashing and check. Open a
// fresh source for each use: the hash covers one pass over the file.
mail_source_t outbox_source_literal(outbox_source_t *s);
// The file is closed, and its files hold given back, as soon as a read finds its end: the check
// needs only the hash, and the wait for the server's answer then holds nothing of the card
// (#941). True while the file is still open: the message is still being read.
bool outbox_source_reading(const outbox_source_t *s);
// Closes what is open. Safe on a zeroed source never opened (allocate with heap_zalloc: a
// failure before outbox_source_open() still ends in this close, #481) and on one already closed.
void outbox_source_close(outbox_source_t *s);

// Before smtp_send(): the draft gets its "maybe sent" mark now (env->mark_made, and
// env->mark_before if it had one), so a reset before the outcome is known leaves the warning
// (#526). On the card when this returns, not within the group's age (ext4.md §16, #1578): the
// server's copy won't wait for it. Only a heap too short for a commit leaves it for the group's.
// False if the mark can't be written: then don't send. As `who`.
bool outbox_mark_inflight(const fs_cred_t *who, outbox_env_t *env, const char *draft_path);

// The files after the outcome, changed as `who`. keep_copy: sent=append, the .eml stays for APPEND.
// NULL, or what couldn't be done (the outcome stands: this only says what's left on the card).
// Close the source first: the layer refuses to remove a file that is open (FS_BUSY).
//   sent: the draft removed, then its mark (only once the draft is gone: a draft open elsewhere
//         keeps both, F039); a draft edited since the build is kept, and said so (F046).
//   not sent: the .eml removed; the mark too, if this attempt made it (one from before stays).
//   maybe sent: the mark kept (made again if it had gone).
const char *outbox_settle(const fs_cred_t *who, const outbox_env_t *env, const char *draft_path,
                          smtp_outcome_t outcome, bool keep_copy);

// Whether draft_path carries the "maybe sent" mark, looked at as `who`.
bool outbox_maybe_sent(const fs_cred_t *who, const char *draft_path);
// A new draft of this name is made: the mark of one no longer there isn't its own.
void outbox_unmark(const fs_cred_t *who, const char *draft_path);

#endif
