// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SMTP replies as a client reads them (RFC 5321 §4.2, docs/design/email-send.md §5.1): a
// three-digit code, then ' ' (the last line) or '-' (more lines follow), then text, each line
// ending in CRLF (a bare LF is taken as a line end too). Pure C, fed in pieces of any size
// (any split of the input gives the same replies), bounded, host-tested and fuzzed.
//
// Limits: a line of at most SMTP_LINE_MAX bytes (RFC 5321 §4.5.3.1.5's 512, CRLF included), at
// most SMTP_REPLY_LINES lines in one reply, every line of a reply with the same code. Anything
// else is a protocol error: the parser fails and reads nothing more.
//
// The text kept (the reply's first line, for messages) is printable ASCII: any other byte becomes
// '?'. Each line is also handed to an optional callback as it ends (EHLO's keywords), with the
// same filtering.

#ifndef SOS_MAIL_SMTP_REPLY_H
#define SOS_MAIL_SMTP_REPLY_H

#include <stdbool.h>
#include <stddef.h>

#define SMTP_LINE_MAX    512            // bytes per line, CRLF included
#define SMTP_REPLY_LINES 32             // lines per reply
#define SMTP_TEXT_MAX    159            // bytes of text kept

// A line of a reply as it ends: its code, its text (filtered, cut at SMTP_LINE_MAX), and
// whether it is the reply's last.
typedef void (*smtp_line_fn)(void *ctx, unsigned code, const char *text, bool last);

typedef struct {
    smtp_line_fn line_fn;
    void *ctx;
    char line[SMTP_LINE_MAX];           // the line being read, without its line end
    size_t len;
    unsigned lines;                     // lines of the reply so far
    unsigned code;                      // the reply's code (from its first line)
    bool complete;                      // a whole reply has been read: see smtp_reply_take()
    char text[SMTP_TEXT_MAX + 1];       // the first line's text
    bool failed;
    const char *why;
} smtp_reply_t;

void smtp_reply_init(smtp_reply_t *r, smtp_line_fn fn, void *ctx);

// Feed n bytes. Stops right after the byte that completes a reply, or at an error, and returns
// the bytes used: the caller takes the reply (smtp_reply_take()) and feeds the rest. A failed
// parser uses nothing more.
size_t smtp_reply_feed(smtp_reply_t *r, const char *data, size_t n);

// The completed reply's code (and text in r->text), and the parser ready for the next one. 0 if
// no reply is complete.
unsigned smtp_reply_take(smtp_reply_t *r);

#endif
