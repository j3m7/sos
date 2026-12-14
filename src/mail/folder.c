// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Folder names on the card (see folder.h).

#include "mail/folder.h"

#include <stdint.h>
#include <string.h>

#include "files/path.h"
#include "fs/fs.h"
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

static bool pickable(const mail_list_entry_t *e) {
    return e->len && !(e->attrs & (IMAP_LIST_NOSELECT | IMAP_LIST_NONEXISTENT)) &&
           !memchr(e->name, '\r', e->len) && !memchr(e->name, '\n', e->len) &&
           !memchr(e->name, '\0', e->len);
}

static int named(const mail_list_entry_t *list, unsigned n, const char *name) {
    size_t k = strlen(name);
    for (unsigned i = 0; i < n; i++)
        if (list[i].len == k && !memcmp(list[i].name, name, k) && pickable(&list[i]))
            return (int)i;
    return -1;
}

void mail_folder_pick(const mail_list_entry_t *list, unsigned n, const char *const *wanted,
                      unsigned nwanted, int *trash, bool *trash_marked, int *targets) {
    *trash = -1;
    *trash_marked = false;
    for (unsigned i = 0; i < n && *trash < 0; i++)
        if ((list[i].attrs & IMAP_LIST_TRASH) && pickable(&list[i])) {
            *trash = (int)i;
            *trash_marked = true;
        }
    if (*trash < 0)
        *trash = named(list, n, "Trash");
    if (*trash < 0)
        *trash = named(list, n, "[Gmail]/Trash");
    for (unsigned i = 0; i < nwanted; i++)
        targets[i] = wanted[i] ? named(list, n, wanted[i]) : -1;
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

// The next character of a UTF-8 string as the card compares names: folded by fs_name_fold(),
// over FatFs a code point in the BMP through ff_wtoupper() (ffunicode.c, the table exFAT's
// up-case table is made from), one above it as itself (FatFs folds UTF-16 units; a surrogate has
// no case). *s moves past it. The mapped names are valid UTF-8 (path_name_check()), but a stray
// byte is taken as itself, and folded as the code point of its value.
static uint32_t next_folded(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t c = p[0];
    size_t len = 1;
    if (c >= 0xc0 && c < 0xe0 && (p[1] & 0xc0) == 0x80) {
        c = (c & 0x1f) << 6 | (p[1] & 0x3f);
        len = 2;
    } else if (c >= 0xe0 && c < 0xf0 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) {
        c = (c & 0x0f) << 12 | (uint32_t)(p[1] & 0x3f) << 6 | (p[2] & 0x3f);
        len = 3;
    } else if (c >= 0xf0 && c < 0xf8 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80 &&
               (p[3] & 0xc0) == 0x80) {
        c = (c & 0x07) << 18 | (uint32_t)(p[1] & 0x3f) << 12 | (uint32_t)(p[2] & 0x3f) << 6 |
            (p[3] & 0x3f);
        len = 4;
    }
    *s += len;
    return fs_name_fold(c);
}

bool mail_folder_same(const char *a, const char *b) {
    while (*a && *b)
        if (next_folded(&a) != next_folded(&b))
            return false;
    return *a == *b;
}
