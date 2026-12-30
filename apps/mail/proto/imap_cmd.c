// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// IMAP commands (see imap.h): `tag NAME args CRLF` into the caller's buffer. What came from
// someone else (a folder name a server listed, a search term or user name a person typed) only
// ever goes in through imap_cmd_string(): a quoted string, or a literal for anything a quoted
// string can't carry, so no argument can end the command or start another (design §6).

#include "proto/imap.h"

#include <stdio.h>
#include <string.h>

static void put(imap_cmd_t *c, const char *s, size_t n) {
    if (c->bad)
        return;
    if (n > c->cap - c->len) {
        c->bad = true;
        return;
    }
    memcpy(c->buf + c->len, s, n);
    c->len += n;
}

static void put_c(imap_cmd_t *c, char ch) {
    put(c, &ch, 1);
}

static bool atom_word(const char *s) {
    if (!*s)
        return false;
    for (; *s; s++) {
        char ch = *s;
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
              ch == '.' || ch == '-'))
            return false;
    }
    return true;
}

void imap_cmd_start(imap_cmd_t *c, char *buf, size_t cap, bool literal_plus, const char *tag,
                    const char *name) {
    memset(c, 0, sizeof(*c));
    c->buf = buf;
    c->cap = cap >= 2 ? cap - 2 : 0;    // room kept for the CRLF
    c->literal_plus = literal_plus;
    if (!atom_word(tag) || !atom_word(name)) {
        c->bad = true;
        return;
    }
    put(c, tag, strlen(tag));
    put_c(c, ' ');
    put(c, name, strlen(name));
}

void imap_cmd_raw(imap_cmd_t *c, const char *s) {
    for (const char *q = s; *q; q++)
        if ((unsigned char)*q < 0x20 || (unsigned char)*q > 0x7e)
            c->bad = true;              // the client's own text: printable ASCII only
    put_c(c, ' ');
    put(c, s, strlen(s));
}

void imap_cmd_number(imap_cmd_t *c, uint32_t n) {
    char num[12];
    int k = snprintf(num, sizeof(num), "%u", (unsigned)n);
    put_c(c, ' ');
    put(c, num, (size_t)k);
}

void imap_cmd_string(imap_cmd_t *c, const char *s, size_t n) {
    bool quoted = true;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (ch == 0) {
            c->bad = true;              // no NUL in IMAP strings (not even in a literal)
            return;
        }
        if (ch < 0x20 || ch > 0x7e)
            quoted = false;             // CR, LF, other controls, 8-bit: a literal
    }
    put_c(c, ' ');
    if (quoted) {
        put_c(c, '"');
        for (size_t i = 0; i < n; i++) {
            if (s[i] == '"' || s[i] == '\\')
                put_c(c, '\\');
            put_c(c, s[i]);
        }
        put_c(c, '"');
        return;
    }
    char head[16];
    int k = snprintf(head, sizeof(head), c->literal_plus ? "{%zu+}" : "{%zu}", n);
    put(c, head, (size_t)k);
    put(c, "\r\n", 2);
    if (!c->literal_plus) {             // synchronizing: wait for "+" before the data
        if (c->waits == IMAP_CMD_WAITS) {
            c->bad = true;
            return;
        }
        if (!c->bad)
            c->wait_at[c->waits++] = c->len;
    }
    put(c, s, n);
}

size_t imap_cmd_end(imap_cmd_t *c) {
    if (c->bad)
        return 0;
    c->buf[c->len++] = '\r';            // room was kept at start
    c->buf[c->len++] = '\n';
    return c->len;
}
