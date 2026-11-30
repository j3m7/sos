// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// MIME encoders for what the board sends (docs/design/email-send.md §4, §8): base64 (SASL
// credentials for IMAP and SMTP, and inside RFC 2047 words), quoted-printable for message
// bodies, RFC 2047 encoded words for header text that isn't ASCII. The decoders are phase 3's
// (mime.h). Pure C, host-tested and fuzzed (fuzz_mime_enc).

#ifndef SOS_MAIL_MIME_ENC_H
#define SOS_MAIL_MIME_ENC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The base64 length of n bytes (RFC 4648, padded), without a terminator.
#define MIME_B64_LEN(n) ((((n) + 2) / 3) * 4)

// Base64 of n bytes into out (standard alphabet, '=' padding, no line breaks), NUL-terminated.
// The length written, or 0 (out holding "") if it doesn't fit in cap bytes with the NUL.
size_t mime_b64_encode(const uint8_t *in, size_t n, char *out, size_t cap);

// --- quoted-printable (RFC 2045 §6.7) ---
//
// Text in, a line at a time, as the draft parser hands it on: bytes, then eol at a line end.
// Out: printable ASCII but '=' as it is; '=' and every other byte as =XX (upper-case hex); a
// space or tab at a line's end as =20 / =09; lines of at most 76 characters, longer ones split
// with a soft break ("=" CRLF) that never cuts an =XX; line ends as CRLF.

typedef void (*mime_out_fn)(void *ctx, const char *s, size_t n);

typedef struct {
    mime_out_fn out;
    void *ctx;
    unsigned col;                       // characters on the output line so far
    char ws;                            // a space or tab held back: its line may end next
} mime_qp_enc_t;

#define MIME_QP_LINE 76

void mime_qp_enc_init(mime_qp_enc_t *e, mime_out_fn out, void *ctx);
void mime_qp_enc_feed(mime_qp_enc_t *e, const char *s, size_t n, bool eol);
// The end of the text (a last line without its line end is ended softly: no CRLF is added).
void mime_qp_enc_end(mime_qp_enc_t *e);

// --- header text (RFC 2047, RFC 5322) ---

// True if s (n bytes) is printable ASCII: it goes into a header as it is.
bool mime_hdr_ascii(const char *s, size_t n);

// True if s can go into a header as it is: printable ASCII with no "=?" in it. Text that looks
// like an encoded word would be decoded by the recipient's reader into something the person
// confirming never saw (RFC 2047 §5 forbids writing it), so it goes as words itself.
bool mime_hdr_plain(const char *s, size_t n);

// UTF-8 text (n bytes, whole characters) as RFC 2047 "B" words, =?UTF-8?B?...?=, each at most 75
// characters, never splitting a character, separated by CRLF SP so a header line stays within
// 78: `col` is the column the first word starts at (after "Subject: ", say), at most
// MIME_2047_COL_MAX so the first word holds any character. NUL-terminated into out; the length,
// or 0 if it doesn't fit cap or col is past that.
#define MIME_2047_COL_MAX 58
size_t mime_2047_encode(const char *s, size_t n, size_t col, char *out, size_t cap);

// A display name for a From/To/Cc header: as it is when it's ASCII atoms, quoted ("...") when it's
// ASCII with an RFC 5322 special in it, RFC 2047 words otherwise (and when it holds "=?": quotes
// don't stop readers decoding). The draft parser has already
// refused '"' and '\' in names, so quoting needs no escapes. NUL-terminated; length or 0.
size_t mime_name_encode(const char *s, size_t n, size_t col, char *out, size_t cap);

#endif
