// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What `mail list` shows of a message (see summary.h).
//
// The scan follows mail_header_field() (header.c) byte for byte, for three names at once. Lines
// end at '\n'. At a line's start an empty line ('\n', or "\r\n") ends the header; otherwise the
// line's first bytes are held until they can be compared with "Date:", "From:" and "Subject:"
// (case-insensitive; a name already captured is not looked for again: mail_header_field() takes
// the first). A matching line's value is captured up to a line break ('\r', '\n' or "\r\n") that
// isn't followed by a space or tab (a fold, which goes on with the blank); a line that doesn't
// match is skipped to its '\n'. A field's own folded lines start with a blank, so they could
// never match a name or end the header: the other names' scans would skip them too, and one
// scan serves all three.

#include "proto/summary.h"

#include <string.h>

#include "proto/header.h"
#include "proto/mime.h"

enum {
    ST_LINE,                                // at a line's start
    ST_LINE_CR,                             // a line that starts with '\r': "\r\n" ends the header
    ST_NAME,                                // the line's first bytes, held in name[]
    ST_SKIP,                                // the rest of a line that didn't match
    ST_VALUE,                               // a field's value
    ST_VALUE_CR,                            // a value's '\r': a fold if a blank follows
    ST_VALUE_CRLF,                          // a value's "\r\n"
    ST_VALUE_LF,                            // a value's '\n'
    ST_END,                                 // the header has ended, or the window has
};

static const char *const names[MAIL_HDR_N] = {"date", "from", "subject"};

static bool blank(char c) {
    return c == ' ' || c == '\t';
}

static char lower(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

void mail_hdr_scan_init(mail_hdr_scan_t *s) {
    memset(s, 0, sizeof(*s));
    s->st = ST_LINE;
}

static void value_end(mail_hdr_scan_t *s) {
    char *out = s->field[s->cur];
    size_t o = s->o;
    while (o && blank(out[o - 1]))
        o--;
    out[o] = '\0';
    s->got[s->cur] = true;
}

static void value_byte(mail_hdr_scan_t *s, char c) {
    // As mail_header_field(): a NUL is dropped, leading blanks too, the rest cut to fit.
    if (c && s->o + 1u < MAIL_HDR_FIELD && !(s->o == 0 && blank(c)))
        s->field[s->cur][s->o++] = c;
    s->st = ST_VALUE;
}

// Does the held line start name `k` and its ':'?
static bool names_match(const mail_hdr_scan_t *s, unsigned k) {
    size_t len = strlen(names[k]);
    if (s->got[k] || s->nlen != len + 1 || s->name[len] != ':')
        return false;
    for (size_t i = 0; i < len; i++)
        if (lower(s->name[i]) != names[k][i])
            return false;
    return true;
}

static void line_byte(mail_hdr_scan_t *s, char c);

static void name_byte(mail_hdr_scan_t *s, char c) {
    if (c == '\n') {                        // the line ended before any name could match
        s->st = ST_LINE;
        return;
    }
    s->name[s->nlen++] = c;
    for (unsigned k = 0; k < MAIL_HDR_N; k++)
        if (names_match(s, k)) {
            s->cur = (uint8_t)k;
            s->o = 0;
            s->st = ST_VALUE;
            return;
        }
    s->st = s->nlen < sizeof(s->name) ? ST_NAME : ST_SKIP;
}

static void line_byte(mail_hdr_scan_t *s, char c) {
    if (c == '\n') {
        s->st = ST_END;                     // an empty line
    } else if (c == '\r') {
        s->st = ST_LINE_CR;
    } else {
        s->nlen = 0;
        name_byte(s, c);
    }
}

static void skip_byte(mail_hdr_scan_t *s, char c) {
    s->st = c == '\n' ? ST_LINE : ST_SKIP;
}

static void step(mail_hdr_scan_t *s, char c) {
    switch (s->st) {
    case ST_LINE:
        line_byte(s, c);
        break;
    case ST_LINE_CR:                        // "\r\n" is an empty line; a '\r' can't start a name
        if (c == '\n')
            s->st = ST_END;
        else
            skip_byte(s, c);
        break;
    case ST_NAME:
        name_byte(s, c);
        break;
    case ST_SKIP:
        skip_byte(s, c);
        break;
    case ST_VALUE:
        if (c == '\r')
            s->st = ST_VALUE_CR;
        else if (c == '\n')
            s->st = ST_VALUE_LF;
        else
            value_byte(s, c);
        break;
    case ST_VALUE_CR:
        if (c == '\n') {
            s->st = ST_VALUE_CRLF;
        } else if (blank(c)) {
            value_byte(s, c);               // folded
        } else {
            value_end(s);                   // a lone '\r' ends the value, not the line
            skip_byte(s, c);
        }
        break;
    case ST_VALUE_CRLF:
    case ST_VALUE_LF:
        if (blank(c)) {
            value_byte(s, c);               // folded
        } else {
            value_end(s);
            line_byte(s, c);                // c starts the next line
        }
        break;
    case ST_END:
    default:
        break;
    }
}

void mail_hdr_scan_feed(mail_hdr_scan_t *s, const char *buf, size_t n) {
    for (size_t i = 0; i < n && s->st != ST_END; i++) {
        if (s->fed >= MAIL_HDR_WINDOW) {
            mail_hdr_scan_finish(s);
            return;
        }
        s->fed++;
        step(s, buf[i]);
    }
    if (s->fed >= MAIL_HDR_WINDOW)
        mail_hdr_scan_finish(s);
}

void mail_hdr_scan_finish(mail_hdr_scan_t *s) {
    if (s->st == ST_VALUE || s->st == ST_VALUE_CR || s->st == ST_VALUE_CRLF ||
        s->st == ST_VALUE_LF)
        value_end(s);
    s->st = ST_END;
}

bool mail_hdr_scan_done(const mail_hdr_scan_t *s) {
    if (s->st == ST_END)
        return true;
    // All three found and none being captured: nothing later can change them.
    return s->got[MAIL_HDR_DATE] && s->got[MAIL_HDR_FROM] && s->got[MAIL_HDR_SUBJECT];
}

// "Ann Smith <ann@example.com>" -> "Ann Smith"; a bare address as it is.
static void sender(char *from) {
    char *lt = strchr(from, '<');
    if (lt && lt > from) {
        *lt = '\0';
        size_t n = strlen(from);
        while (n && (from[n - 1] == ' ' || from[n - 1] == '"'))
            from[--n] = '\0';
        if (from[0] == '"')
            memmove(from, from + 1, strlen(from));
    }
}

void mail_summary_make(const mail_hdr_scan_t *s, mail_summary_t *out) {
    memset(out, 0, sizeof(*out));
    int64_t t;
    if (s->got[MAIL_HDR_DATE] && mail_date_parse(s->field[MAIL_HDR_DATE], &t)) {
        out->has_date = true;
        out->date = t;
    }
    if (s->got[MAIL_HDR_FROM]) {
        char field[MAIL_HDR_FIELD];
        memcpy(field, s->field[MAIL_HDR_FROM], sizeof(field));
        sender(field);
        mime_hdr_decode(field, out->from, sizeof(out->from));    // RFC 2047 (D10)
    }
    if (s->got[MAIL_HDR_SUBJECT])
        mime_hdr_decode(s->field[MAIL_HDR_SUBJECT], out->subject, sizeof(out->subject));
}
