// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Modified UTF-7 (RFC 3501 §5.1.3), the encoding of IMAP folder names: printable ASCII as itself
// ("&" as "&-"), anything else as "&" + base64 of UTF-16 (',' for '/') + "-". The decoder is
// strict: what doesn't round-trip (a non-shortest form, ASCII inside a shift, leftover bits, an
// unpaired surrogate) is refused, so one name has one spelling. Pure C, host-tested and fuzzed.

#ifndef SOS_MAIL_MUTF7_H
#define SOS_MAIL_MUTF7_H

#include <stdbool.h>
#include <stddef.h>

// UTF-8 to modified UTF-7. Returns the length written (out NUL-terminated), or 0 if `in` isn't
// valid UTF-8, holds a NUL, or the result doesn't fit in cap bytes.
size_t mutf7_encode(const char *in, size_t n, char *out, size_t cap);

// Modified UTF-7 to UTF-8. Returns the length written (out NUL-terminated), or 0 if `in` isn't
// strict modified UTF-7 or the result doesn't fit. An empty name gives 0 too.
size_t mutf7_decode(const char *in, size_t n, char *out, size_t cap);

#endif
