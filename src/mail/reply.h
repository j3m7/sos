// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `mail reply`'s draft (docs/design/email-send.md §3, §8): who it goes to, the subject, the
// message ids, the attribution line and the quoted text, made from a stored message's header
// fields and phase 3's text-only render. Pure C, host-tested and fuzzed. The header fields are
// someone else's bytes: every address that comes out passes draft_addr_ok(), every name and the
// subject are decoded (mime_hdr_decode) and kept to what the draft grammar takes, every message
// id passes draft_ids_ok(). Whatever doesn't is left out and counted, never written half-made.
//
// The reply mark: a small file beside the draft (<draft>.re) naming the message answered (its
// folder's mapped name, UID, UIDVALIDITY and Message-ID). After a send, `mail send` sets
// \Answered on that message (mail/change.h) only if the mark parses, its Message-ID is the
// draft's In-Reply-To, and the folder's UIDVALIDITY is still the mark's. The mark is in
// _drafts, which SFTP can write: it is input to check, like the draft.

#ifndef SOS_MAIL_REPLY_H
#define SOS_MAIL_REPLY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mail/draft.h"
#include "mail/folder.h"

// --- addresses -----------------------------------------------------------------------------------

typedef struct {
    char name[DRAFT_NAME_MAX + 1];      // decoded, without < > " , ; \ (made blanks); "" if none
    char addr[DRAFT_ADDR_MAX + 1];      // as written, comments and blanks removed (maybe cut)
    bool ok;                            // addr passes draft_addr_ok()
    char raw[512];                      // mail_addr_next()'s scratch: the name before cleaning
} mail_addr_t;

// The next address of an RFC 5322 address-list (an unfolded header value) at *p, which moves past
// it. Display names as atoms or quoted strings (RFC 2047 words decoded), comments dropped (one
// after a bare address is its name), groups ("Team: a@x.org, b@y.org;") give their members, an
// obsolete route ("<@relay:a@x.org>") its last address. False at the end of the list.
bool mail_addr_next(const char **p, mail_addr_t *a);

// --- the draft's head ----------------------------------------------------------------------------

typedef struct {
    // The original's fields, unfolded (mail_header_field()), NULL or "" if absent.
    const char *from, *reply_to, *to, *cc, *subject, *date, *message_id, *references;
    const char *self[2];                // the account's own addresses (from=, user), NULL if none
    bool all;                           // -a: everyone it went to, in Cc
} mail_reply_src_t;

typedef struct {
    unsigned taken;                     // recipients written
    unsigned left_out;                  // addresses not taken: not draft grammar, past 20, or
                                        // past the header block's room
    char first_left_out[DRAFT_ADDR_MAX + 1];    // the first of them (to say which), "" if none
    bool no_id;                         // the original has no usable Message-ID: no
                                        // In-Reply-To or References, and no mark
    char message_id[DRAFT_ID_MAX + 1];  // the original's, as In-Reply-To has it ("" if no_id)
    bool oom;                           // mail_reply_head() returned 0 for want of memory
} mail_reply_info_t;

// Room for the head: a draft's header block at its largest plus the attribution line.
#define MAIL_REPLY_HEAD_MAX (DRAFT_HEADER_MAX + 512)

// The draft's head into out (cap >= MAIL_REPLY_HEAD_MAX): its header block (To, Cc, Bcc,
// Subject, In-Reply-To, References: within DRAFT_HEADER_MAX), the empty line, an empty line to
// write on, and "On <date>, <who> wrote:" (or "<who> wrote:" without a date). The quote follows
// it (mail_quote_*). Returns the length (out NUL-terminated), 0 if cap is too small or its
// working space (about 16 KB, HEAP_MAIL, only during the call) can't be had: info->oom then.
//   To:  Reply-To's addresses, else From's; for a message the account sent itself (From is one
//        of self, no Reply-To) the original's To.
//   Cc:  with `all`, the original's To and Cc, without self and without those already in To.
//   Subject: the original's, decoded, with "Re: " before it unless it starts with "Re:".
//   References: the original's ids, then its Message-ID; middle ids dropped to fit 998 bytes.
size_t mail_reply_head(const mail_reply_src_t *src, char *out, size_t cap,
                       mail_reply_info_t *info);
// That working space's bytes (HEAP_BULK), for the caller's admission.
size_t mail_reply_head_size(void);

// --- the quote -----------------------------------------------------------------------------------

typedef void (*mail_quote_write_fn)(void *ctx, const char *data, size_t n);

typedef struct {
    mail_quote_write_fn write;
    void *ctx;
    size_t limit;                       // bytes of quote at most, the cut note included
    size_t used;
    bool bol;                           // at a line's start: its prefix not yet written
    bool cut;
    uint8_t cont;                       // continuation bytes still due (their room is kept)
} mail_quote_t;

#define MAIL_QUOTE_NOTE "> [the rest isn't quoted: a draft opens in the editor up to 128 KB]\n"

// Quote text (UTF-8, LF line ends: the render's TEXT_ONLY output) fed in pieces of any size:
// "> " before each line (">" before an empty line or one starting with '>'), CR and control
// bytes but tab dropped. At most `limit` bytes come out (at least 128): past it the quote stops
// at a character boundary, ends its line, and adds MAIL_QUOTE_NOTE.
void mail_quote_init(mail_quote_t *q, size_t limit, mail_quote_write_fn write, void *ctx);
void mail_quote_feed(mail_quote_t *q, const char *data, size_t n);
// Ends the last line if it had no LF. True if the text was cut.
bool mail_quote_end(mail_quote_t *q);

// --- the mark ------------------------------------------------------------------------------------

typedef struct {
    char folder[MAIL_FOLDER_MAX + 1];   // the mapped name ("" for INBOX, else ".Name...")
    uint32_t uid, uidvalidity;
    char message_id[DRAFT_ID_MAX + 1];
} mail_reply_mark_t;

#define MAIL_REPLY_MARK_MAX (MAIL_FOLDER_MAX + DRAFT_ID_MAX + 64)

// The folder, UID and UIDVALIDITY of a stored message from its path as mail_msg_path() gives it:
// <mail_dir>/<account>[/<folder>]/cur/<uid>.<uv>.sos... (the message id is left as it was).
// False if the path isn't of that form.
bool mail_reply_mark_of_path(const char *mail_dir, const char *account, const char *path,
                             mail_reply_mark_t *m);

// The mark's text ("v 1", "folder", "uid", "uv", "id" lines). 0 if the mark isn't valid.
size_t mail_reply_mark_format(const mail_reply_mark_t *m, char *out, size_t cap);
// Back from text (n bytes). False unless it is exactly what mail_reply_mark_format() writes for
// a valid mark: a folder that is "" or one Maildir++ component, nonzero numbers, one message id.
bool mail_reply_mark_parse(const char *text, size_t n, mail_reply_mark_t *m);

#endif
