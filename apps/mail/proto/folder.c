// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Folder names on the card (see folder.h).

#include "proto/folder.h"

#include <stdint.h>
#include <string.h>

#include "files/path.h"
#include "proto/imap.h"
#include "proto/mutf7.h"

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

// What Maildir++ and the path need written as %XX: '.' (the level separator), '/' (a path's),
// '%' itself (so the mapping reads back), and control bytes. Any other byte is a name's own on
// ext4 (decision 25).
static bool must_escape(unsigned char c) {
    return c < 0x20 || c == 0x7f || c == '%' || c == '.' || c == '/';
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
            if (must_escape(c))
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
        bad = path_remote_name_check(out);
    if (bad && cap)
        out[0] = '\0';
    return bad;
}

static int hex_value(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

bool mail_folder_unmap(const char *mapped, char *out, size_t cap) {
    if (cap == 0)
        return false;
    out[0] = '\0';
    buf_t b = {out, cap, 0, false};
    if (!mapped[0]) {
        for (const char *p = "INBOX"; *p; p++)
            put(&b, *p);
    } else if (mapped[0] != '.') {
        return false;
    }
    bool level = false;                         // the level so far has a character
    for (const char *p = mapped[0] ? mapped + 1 : mapped; *p; p++) {
        if (*p == '.') {
            if (!level)
                break;
            put(&b, '/');
            level = false;
            continue;
        }
        char c = *p;
        if (c == '%') {
            int hi = hex_value(p[1]), lo = hi < 0 ? -1 : hex_value(p[2]);
            if (lo < 0 || (hi | lo) == 0) {     // not two digits, or a NUL
                level = false;
                break;
            }
            c = (char)(hi << 4 | lo);
            p += 2;
        }
        put(&b, c);
        level = true;
    }
    if (b.full || (mapped[0] && !level)) {
        out[0] = '\0';
        return false;
    }
    return true;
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
