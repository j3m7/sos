// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `mail list` shows of a message (#961): its Date, From and Subject, from the first
// MAIL_HDR_WINDOW bytes of the stored file. Pure C, host-tested and fuzzed.
//
// The fields come from a streaming scan (mail_hdr_scan_t), fed the message's bytes in pieces of
// any size: sync feeds it the bytes it writes while downloading, and `mail list` and the index
// backfill feed it a stored file a piece at a time. It captures each field exactly as
// mail_header_field() does on the same bytes (the first field of the name, unfolded, blanks at
// the ends dropped, cut to MAIL_HDR_FIELD - 1 bytes); fuzz_mail_summary checks that on every cut
// into pieces. A summary (mail_summary_t) is then what `mail list` makes of those fields before
// it cuts them to its columns: the time, the sender's display name decoded, the subject decoded.
// The same function makes it on every path, so the list's output can't depend on which path a
// message took (the index, or its file).

#ifndef SOS_MAIL_SUMMARY_H
#define SOS_MAIL_SUMMARY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAIL_HDR_WINDOW   (16u << 10)       // the header bytes looked at: `mail list`'s read
#define MAIL_HDR_FIELD    200               // a field as captured, its NUL included
#define MAIL_SUMMARY_FROM 64                // the decoded sender, its NUL included
#define MAIL_SUMMARY_SUBJ 96                // the decoded subject, its NUL included

enum { MAIL_HDR_DATE, MAIL_HDR_FROM, MAIL_HDR_SUBJECT, MAIL_HDR_N };

typedef struct {
    char field[MAIL_HDR_N][MAIL_HDR_FIELD]; // captured values (valid where got[] is set)
    bool got[MAIL_HDR_N];
    uint32_t fed;                           // bytes of the window taken so far
    uint8_t st;                             // where in a line the scan is (summary.c)
    uint8_t cur;                            // the field being captured, in a value
    uint8_t nlen;                           // bytes of the line's start held in name[]
    char name[8];                           // the line's first bytes: "Subject:" is the longest
    uint16_t o;                             // bytes captured into the current field
} mail_hdr_scan_t;

void mail_hdr_scan_init(mail_hdr_scan_t *s);
// The message's next n bytes. Past the window, or once the header has ended, they are ignored.
void mail_hdr_scan_feed(mail_hdr_scan_t *s, const char *buf, size_t n);
// The message (or the window) ends here: a field being captured ends with it.
void mail_hdr_scan_finish(mail_hdr_scan_t *s);
// True once nothing more can change the result (the header's empty line, or the window's end):
// a reader can stop.
bool mail_hdr_scan_done(const mail_hdr_scan_t *s);

typedef struct {
    bool has_date;                          // a Date field that parsed
    int64_t date;                           // UTC seconds (with has_date)
    char from[MAIL_SUMMARY_FROM];           // the sender's display name or address, decoded
    char subject[MAIL_SUMMARY_SUBJ];        // decoded
} mail_summary_t;

// From a finished scan.
void mail_summary_make(const mail_hdr_scan_t *s, mail_summary_t *out);

#endif
