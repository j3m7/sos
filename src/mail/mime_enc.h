// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// MIME encoders for what the board sends (docs/design/email-send.md §4, §8): base64 now (SASL
// credentials for IMAP and SMTP); quoted-printable and RFC 2047 words come with phase 4b. The
// decoders are phase 3's (mime_b64.c, mime_qp.c, mime_hdr.c). Pure C, host-tested.

#ifndef SOS_MAIL_MIME_ENC_H
#define SOS_MAIL_MIME_ENC_H

#include <stddef.h>
#include <stdint.h>

// The base64 length of n bytes (RFC 4648, padded), without a terminator.
#define MIME_B64_LEN(n) ((((n) + 2) / 3) * 4)

// Base64 of n bytes into out (standard alphabet, '=' padding, no line breaks), NUL-terminated.
// The length written, or 0 (out holding "") if it doesn't fit in cap bytes with the NUL.
size_t mime_b64_encode(const uint8_t *in, size_t n, char *out, size_t cap);

#endif
