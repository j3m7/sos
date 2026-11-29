// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Reading a stored message's header for `mail list` (docs/design/email-sync.md §6): one field by
// name, unfolded, and the Date field as a time. Pure C, host-tested and fuzzed. What comes out is
// the sender's bytes (RFC 2047 words are phase 3): the caller filters it before showing it.

#ifndef SOS_MAIL_HEADER_H
#define SOS_MAIL_HEADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The first field `name` (case-insensitive, without the ':') of the header in hdr (n bytes; it
// ends at the first empty line or at n), unfolded (each line break before a space or tab becomes
// nothing, RFC 5322 §2.2.3), leading and trailing blanks and any NUL bytes dropped, cut to fit
// out (cap bytes, at least 1). False if there's no such field.
bool mail_header_field(const char *hdr, size_t n, const char *name, char *out, size_t cap);

// An RFC 5322 date ("Tue, 29 Nov 2026 12:34:56 -0800", the day name and seconds optional, the
// old zone names UT, GMT, EST/EDT, CST/CDT, MST/MDT, PST/PDT accepted, comments after it
// ignored) as seconds since 1970, UTC. False if it isn't one.
bool mail_date_parse(const char *s, int64_t *t);

#endif
