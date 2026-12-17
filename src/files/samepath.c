// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Paths compared as FatFs resolves them (samepath.h).

#include "files/samepath.h"

#include <string.h>

#include "fs/fs.h"

#define SAMEPATH_MAX 256                // as the file commands' paths (FatFs long names: 255)

// samepath_stored(), and what it found of the entry (st, if not NULL): its fs_stat_t when every
// component exists. The root is found, a directory, without a lookup.
static bool stored_stat(const char *path, char *out, size_t cap, samepath_stat_t *st) {
    size_t in = 0, len = 0;
    bool found = true;                  // every component so far exists
    if (st) {
        memset(st, 0, sizeof(*st));
        st->found = true;
        st->st.kind = FS_KIND_DIR;
    }
    if (cap < 2 || path[0] != '/')
        return false;
    out[len++] = '/';
    out[len] = '\0';
    while (path[in]) {
        while (path[in] == '/')
            in++;
        size_t n = strcspn(path + in, "/");
        if (n == 0)
            break;
        if (len > 1)
            out[len++] = '/';
        if (len + n >= cap)
            return false;
        memcpy(out + len, path + in, n);
        out[len + n] = '\0';
        in += n;
        // The fs_stat_t goes straight into st: the last component's stays there when every one
        // was found. A directory named by itself ("." or "..") is answered unnamed: f_stat()
        // refused it, and it stays as given, not found, as then. The lookups are FS_USER's: the
        // layer checks no reads yet, and the caller renames with its own cred afterwards; the
        // user model gives samepath the caller's.
        fs_stat_t scratch;
        fs_stat_t *entry = st ? &st->st : &scratch;
        if (found && fs_stat(&FS_USER, out, entry) == FS_OK && entry->name[0]) {
            // The entry's identity: its one name as stored (exFAT keeps no 8.3 name).
            size_t m = strlen(entry->name);
            if (len + m >= cap)
                return false;
            memcpy(out + len, entry->name, m + 1);
            n = m;
        } else {
            found = false;
        }
        len += n;
    }
    if (st)
        st->found = found;
    return true;
}

bool samepath_stored(const char *path, char *out, size_t cap) {
    return stored_stat(path, out, cap, NULL);
}

// The last component of an absolute path.
static const char *last_name(const char *path) {
    const char *end = path + strlen(path);
    while (end > path + 1 && end[-1] == '/')
        end--;
    const char *p = end;
    while (p > path && p[-1] != '/')
        p--;
    return p;
}

// The length of the last component (up to a trailing '/').
static size_t name_len(const char *name) {
    return strcspn(name, "/");
}

samepath_t samepath_move_stat(const char *src, const char *dst, samepath_stat_t *ss,
                              samepath_stat_t *ds) {
    // The one scratch pair (samepath.h: used only inside this call; core 0, never re-entered).
    static char s[SAMEPATH_MAX], d[SAMEPATH_MAX];
    samepath_stat_t own;                // src's, when the caller doesn't want it
    samepath_stat_t *sst = ss ? ss : &own;
    if (ds)
        memset(ds, 0, sizeof(*ds));
    if (!stored_stat(src, s, sizeof(s), sst) || !stored_stat(dst, d, sizeof(d), ds)) {
        memset(sst, 0, sizeof(*sst));   // not looked at in full: nothing found
        if (ds)
            memset(ds, 0, sizeof(*ds));
        return SAMEPATH_TOO_LONG;
    }
    if (!strcmp(s, "/"))
        return SAMEPATH_INSIDE;         // everything is below the root
    // The walk above stat'ed every component of s: the last one's fs_stat_t is the entry's, by
    // the same names the card stores (no second lookup).
    if (!sst->found)
        return SAMEPATH_APART;          // no source: the rename says so
    if (!strcmp(s, d)) {
        // One entry. The same last name as typed for both: nothing to rename.
        const char *ns = last_name(src), *nd = last_name(dst);
        size_t n = name_len(ns);
        return n == name_len(nd) && !memcmp(ns, nd, n) ? SAMEPATH_SAME : SAMEPATH_RESPELLED;
    }
    size_t n = strlen(s);
    // Below a file isn't a place: f_rename() says so (FR_NO_PATH), not "into itself".
    if (sst->st.kind == FS_KIND_DIR && !strncmp(s, d, n) && d[n] == '/')
        return SAMEPATH_INSIDE;
    return SAMEPATH_APART;
}

samepath_t samepath_move(const char *src, const char *dst) {
    return samepath_move_stat(src, dst, NULL, NULL);
}

const char *samepath_refusal(samepath_t r) {
    switch (r) {
    case SAMEPATH_SAME:
        return "source and destination are the same";
    case SAMEPATH_INSIDE:
        return "can't move a directory into itself";
    case SAMEPATH_TOO_LONG:
        return "path too long";
    case SAMEPATH_APART:
    case SAMEPATH_RESPELLED:
        break;
    }
    return NULL;
}
