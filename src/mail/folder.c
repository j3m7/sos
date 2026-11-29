// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Folder names on the card (see folder.h).

#include "mail/folder.h"

#include <stdint.h>
#include <string.h>

#include "files/path.h"
#include "mail/imap.h"
#include "mail/mutf7.h"

static bool is_inbox(const char *s, size_t n) {
    static const char inbox[] = "INBOX";
    if (n != 5)
        return false;
    for (size_t i = 0; i < 5; i++) {
        char c = s[i];
        if (c >= 'a' && c <= 'z')
            c = (char)(c - 'a' + 'A');
        if (c != inbox[i])
            return false;
    }
    return true;
}

static bool must_escape(unsigned char c) {
    return c < 0x20 || c == 0x7f || c == '%' || c == '.' || strchr("\\/:*?\"<>|", c) != NULL;
}

typedef struct {
    char *out;
    size_t cap, len;
    bool full;
} buf_t;

static void put(buf_t *b, char c) {
    if (b->len + 1 >= b->cap) {
        b->full = true;
        return;
    }
    b->out[b->len++] = c;
    b->out[b->len] = '\0';
}

static void put_escaped(buf_t *b, unsigned char c) {
    static const char hex[] = "0123456789ABCDEF";
    put(b, '%');
    put(b, hex[c >> 4]);
    put(b, hex[c & 15]);
}

const char *mail_folder_map(const char *name, size_t n, char delim, char *out, size_t cap) {
    if (cap)
        out[0] = '\0';
    if (n == 0)
        return "the server sent an empty name";
    if (is_inbox(name, n))
        return NULL;                            // the Maildir itself
    char utf8[IMAP_TOKEN_MAX * 3 + 1];          // decoding at most triples the bytes
    size_t u = mutf7_decode(name, n, utf8, sizeof(utf8));
    if (u == 0)
        return "the name isn't valid modified UTF-7";
    buf_t b = {out, cap, 0, false};
    put(&b, '.');
    size_t start = 0;
    for (size_t i = 0; i <= u; i++) {
        if (i < u && !(delim && utf8[i] == delim))
            continue;
        // utf8[start..i) is one level.
        if (i == start) {
            if (cap)
                out[0] = '\0';
            return "the name has an empty level";
        }
        if (start)
            put(&b, '.');
        for (size_t k = start; k < i; k++) {
            unsigned char c = (unsigned char)utf8[k];
            bool edge_space = c == ' ' && (k == start || k + 1 == i);
            if (must_escape(c) || edge_space)
                put_escaped(&b, c);
            else
                put(&b, (char)c);
        }
        start = i + 1;
    }
    const char *bad = NULL;
    if (b.full || b.len > MAIL_FOLDER_MAX)
        bad = "the name is too long for the card";
    else
        bad = path_name_check(out);
    if (bad && cap)
        out[0] = '\0';
    return bad;
}

bool mail_folder_display(const char *name, size_t n, char *out, size_t cap) {
    if (cap == 0)
        return false;
    if (n && mutf7_decode(name, n, out, cap))
        return true;
    size_t k = n < cap - 1 ? n : cap - 1;
    memcpy(out, name, k);
    out[k] = '\0';
    return false;
}

// The next character of a UTF-8 string, case-folded where folder.h says; *s moves past it.
static uint32_t next_folded(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = p[0];
    if (c >= 'A' && c <= 'Z') {
        (*s)++;
        return c + 32;
    }
    if ((c & 0xe0) == 0xc0 && (p[1] & 0xc0) == 0x80) {
        c = (c & 0x1f) << 6 | (p[1] & 0x3f);
        *s += 2;
        if ((c >= 0xc0 && c <= 0xde && c != 0xd7) || (c >= 0x391 && c <= 0x3a9 && c != 0x3a2) ||
            (c >= 0x410 && c <= 0x42f))
            return c + 32;                      // Latin-1, Greek, Cyrillic capitals
        if (c >= 0x400 && c <= 0x40f)
            return c + 80;                      // Cyrillic Ѐ..Џ
        // Latin Extended-A: capital and small in pairs. Capitals are even in 0x100..0x137 and
        // 0x14a..0x177, odd in 0x139..0x148 and 0x179..0x17e; Ÿ (0x178) pairs with ÿ (0xff).
        if ((c >= 0x100 && c <= 0x137 && c != 0x130 && c != 0x131) || (c >= 0x14a && c <= 0x177))
            return c | 1;
        if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17e))
            return (c & 1) ? c + 1 : c;
        if (c == 0x178)
            return 0xff;
        return c;
    }
    (*s)++;
    return c;                                   // any other byte as itself
}

bool mail_folder_same(const char *a, const char *b) {
    while (*a && *b)
        if (next_folded(&a) != next_folded(&b))
            return false;
    return *a == *b;
}
