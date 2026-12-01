// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Paths compared as FatFs resolves them (samepath.h).

#include "files/samepath.h"

#include <string.h>

#include "ff.h"

#define SAMEPATH_MAX 256                // as the file commands' paths (FatFs long names: 255)

bool samepath_stored(const char *path, char *out, size_t cap) {
    size_t in = 0, len = 0;
    bool found = true;                  // every component so far exists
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
        FILINFO fi;
        fi.altname[0] = '\0';          // FatFs sets it; the tests' card doubles don't
        if (found && f_stat(out, &fi) == FR_OK) {
            // The entry's identity: on FAT32 its 8.3 name, unique in its directory (fname is
            // whichever name the lookup matched: the long name, or the alias if that was typed);
            // exFAT keeps one name, and no 8.3 name (altname empty).
            const char *id = fi.altname[0] ? fi.altname : fi.fname;
            size_t m = strlen(id);
            if (len + m >= cap)
                return false;
            memcpy(out + len, id, m + 1);
            n = m;
        } else {
            found = false;
        }
        len += n;
    }
    return true;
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

samepath_t samepath_move(const char *src, const char *dst) {
    static char s[SAMEPATH_MAX], d[SAMEPATH_MAX];
    if (!samepath_stored(src, s, sizeof(s)) || !samepath_stored(dst, d, sizeof(d)))
        return SAMEPATH_TOO_LONG;
    if (!strcmp(s, "/"))
        return SAMEPATH_INSIDE;         // everything is below the root
    FILINFO fi;
    if (f_stat(s, &fi) != FR_OK)
        return SAMEPATH_APART;          // no source: f_rename() says so
    if (!strcmp(s, d)) {
        // One entry. The same last name as typed for both: nothing to rename.
        const char *ns = last_name(src), *nd = last_name(dst);
        size_t n = name_len(ns);
        return n == name_len(nd) && !memcmp(ns, nd, n) ? SAMEPATH_SAME : SAMEPATH_RESPELLED;
    }
    size_t n = strlen(s);
    // Below a file isn't a place: f_rename() says so (FR_NO_PATH), not "into itself".
    if ((fi.fattrib & AM_DIR) && !strncmp(s, d, n) && d[n] == '/')
        return SAMEPATH_INSIDE;
    return SAMEPATH_APART;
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
