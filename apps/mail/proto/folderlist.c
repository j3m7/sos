// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The saved folder list (see folderlist.h).

#include "proto/folderlist.h"

#include <string.h>

#include "proto/imap.h"

_Static_assert(MAIL_FLIST_LINE_MAX == 8 + IMAP_TOKEN_MAX + 1, "a line holds the longest name");
_Static_assert(IMAP_TOKEN_MAX <= UINT8_MAX, "mail_flist_item_t.len holds a name's length");
_Static_assert(MAIL_FLIST_FILE_MAX <= UINT16_MAX, "mail_flist_item_t.off reaches every name");
// The attributes' bits are the file's format: a change to imap.h's needs another header.
_Static_assert(IMAP_LIST_NOSELECT == 1 && IMAP_LIST_NONEXISTENT == 1u << 4 &&
               IMAP_LIST_ALL == 1u << 5 && IMAP_LIST_ARCHIVE == 1u << 6 &&
               IMAP_LIST_DRAFTS == 1u << 7 && IMAP_LIST_FLAGGED == 1u << 8 &&
               IMAP_LIST_JUNK == 1u << 9 && IMAP_LIST_SENT == 1u << 10 &&
               IMAP_LIST_TRASH == 1u << 11, "the saved folder list's attribute bits");

#define HEADER_LEN (sizeof(MAIL_FLIST_HEADER) - 1)
#define PREFIX_LEN 8                            // "aaaa dd "

static bool control(char c) {
    unsigned char u = (unsigned char)c;
    return u < 0x20 || u == 0x7f;
}

static void put_hex(char *out, unsigned v, unsigned digits) {
    static const char hex[] = "0123456789abcdef";
    while (digits) {
        out[--digits] = hex[v & 15];
        v >>= 4;
    }
}

static bool get_hex(const char *in, unsigned digits, unsigned *v) {
    *v = 0;
    for (unsigned i = 0; i < digits; i++) {
        char c = in[i];
        if (c >= '0' && c <= '9')
            *v = *v << 4 | (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f')
            *v = *v << 4 | (unsigned)(c - 'a' + 10);
        else
            return false;
    }
    return true;
}

size_t mail_flist_line(char out[MAIL_FLIST_LINE_MAX], unsigned attrs, char delim,
                       const char *name, size_t n) {
    if (n == 0 || n > IMAP_TOKEN_MAX)
        return 0;
    for (size_t i = 0; i < n; i++)
        if (control(name[i]))
            return 0;
    put_hex(out, attrs & 0xffff, 4);
    out[4] = ' ';
    put_hex(out + 5, (unsigned char)delim, 2);
    out[7] = ' ';
    memcpy(out + PREFIX_LEN, name, n);
    out[PREFIX_LEN + n] = '\n';
    return PREFIX_LEN + n + 1;
}

bool mail_flist_scan(mail_flist_scan_t *s, const char *line, size_t len, mail_flist_item_t *it) {
    it->len = 0;
    if (!s->header) {
        s->header = len == HEADER_LEN - 1 && !memcmp(line, MAIL_FLIST_HEADER, len);
        return s->header;
    }
    if (s->more)
        return false;                               // the mark is the last line
    if (len == 1 && line[0] == MAIL_FLIST_MORE[0]) {
        s->more = true;
        return true;
    }
    unsigned attrs, delim;
    if (len <= PREFIX_LEN || len > PREFIX_LEN + IMAP_TOKEN_MAX || s->n == MAIL_FLIST_MAX ||
        s->names + (len - PREFIX_LEN) > MAIL_FLIST_NAMES_MAX || !get_hex(line, 4, &attrs) ||
        line[4] != ' ' || !get_hex(line + 5, 2, &delim) || line[7] != ' ')
        return false;
    for (size_t i = PREFIX_LEN; i < len; i++)
        if (control(line[i]))
            return false;
    s->n++;
    s->names += len - PREFIX_LEN;
    *it = (mail_flist_item_t){.off = PREFIX_LEN, .len = (uint8_t)(len - PREFIX_LEN),
                              .delim = (char)delim, .attrs = (uint16_t)attrs};
    return true;
}

int mail_flist_parse(const char *text, size_t n, mail_flist_item_t items[MAIL_FLIST_MAX],
                     bool *more) {
    mail_flist_scan_t s = {0};
    *more = false;
    if (n > MAIL_FLIST_FILE_MAX)
        return -1;
    for (size_t at = 0; at < n;) {
        const char *line = text + at, *end = memchr(line, '\n', n - at);
        mail_flist_item_t it;
        if (!end || !mail_flist_scan(&s, line, (size_t)(end - line), &it))
            return -1;
        if (it.len) {
            it.off = (uint16_t)(it.off + at);
            items[s.n - 1] = it;
        }
        at += (size_t)(end - line) + 1;
    }
    *more = s.more;
    return s.header ? (int)s.n : -1;
}
