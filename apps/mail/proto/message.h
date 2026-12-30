// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The message `mail send` builds from a draft (docs/design/email-send.md §4): RFC 5322 headers
// the builder writes itself from the parsed draft, never copied from it, then the body as 7bit
// (ASCII, lines of at most 998) or quoted-printable UTF-8, CRLF line ends throughout. Pure C:
// the bytes go to a writer callback (on the board, the staged .eml file and its SHA-256), so it
// is host-tested and fuzzed with the draft parser.
//
// Use: parse the draft once (draft.h) to learn its body's shape; mail_msg_begin() with that parse
// writes the headers (the transfer encoding depends on the shape); parse the draft again with
// mail_msg_body() as the body callback; mail_msg_end(); then mail_draft_same(first, second). If
// the draft changed between the two parses in a way the headers depend on, the build is refused.
// What the person confirms is then taken from the second parse and the built bytes (whose hash
// the send is bound to, email-send.md §7), never from the first parse.
//
// Headers: Date (the given time, UTC, +0000), From (the account's address), To and Cc (one
// address per line, display names as atoms, quoted, or RFC 2047 words), Subject (as it is when
// ASCII, else RFC 2047 words), Message-ID (<32 hex digits from the given random bytes @ the From
// domain>), In-Reply-To and References (one id per line), MIME-Version, Content-Type text/plain
// UTF-8, Content-Transfer-Encoding. Bcc is never written. No line passes 998 bytes; header lines
// stay within 78 where the content allows.

#ifndef SOS_MAIL_MESSAGE_H
#define SOS_MAIL_MESSAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "proto/draft.h"
#include "proto/mime_enc.h"

#define MAIL_MSG_ID_MAX (2 + 32 + 1 + 253)  // <hex@domain>

typedef void (*mail_msg_write_fn)(void *ctx, const char *s, size_t n);

typedef struct {
    const char *from;                   // the account's From address (an address draft_addr_ok
                                        // takes, or the build refuses)
    int64_t date;                       // seconds since 1970, UTC
    int32_t utc_offset;                 // the sender's zone at `date`, seconds east of UTC: the
                                        // Date: header is local time with it (#672)
    uint8_t random[16];                 // for the Message-ID
} mail_msg_opts_t;

typedef struct {
    mail_msg_write_fn w;
    void *ctx;
    bool qp;                            // quoted-printable (else 7bit)
    mime_qp_enc_t q;
    bool mid_line;                      // the body's last piece didn't end its line
    char message_id[MAIL_MSG_ID_MAX + 1];
    char error[96];
} mail_msg_t;

// Write the headers and the empty line for draft d (as parsed and confirmed). False, with
// m->error, if the From address isn't one this sends from or a header can't be encoded.
bool mail_msg_begin(mail_msg_t *m, const mail_msg_opts_t *o, const draft_t *d,
                    mail_msg_write_fn w, void *ctx);

// The body, a piece at a time: a draft_body_fn (ctx is the mail_msg_t).
void mail_msg_body(void *ctx, const char *data, size_t n, bool eol);

// The end of the body: the last line ended with CRLF.
void mail_msg_end(mail_msg_t *m);

// True if two parses of a draft agree on everything the message and its envelope are made of:
// recipients, subject, ids, and the body's length, longest line and whether it's ASCII.
bool mail_draft_same(const draft_t *a, const draft_t *b);

// The date header's value for t in a zone utc_offset seconds east of UTC ("Mon, 30 Nov 2026
// 05:48:12 +0100", RFC 5322 3.3) into out (at least 32 bytes). An offset that isn't whole minutes,
// or is a day or more, can't be written there: UTC and +0000 then, the same instant.
void mail_msg_date(int64_t t, int32_t utc_offset, char *out, size_t cap);

#endif
