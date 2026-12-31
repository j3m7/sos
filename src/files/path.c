// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "files/path.h"

#include <string.h>

static bool is_sep(char c) {
    return c == '/';
}

// path_resolve(), with ".." going up (dotdot_up) or staying where it is (the reading FatFs gave
// it on exFAT, which had no ".." entries: path_is_protected() still takes both, to refuse more).
static bool resolve(const char *cwd, const char *path, size_t plen, char *out, size_t n,
                    bool dotdot_up) {
    if (n < 2)
        return false;
    size_t len = 0;                         // out holds "" for "/" while building
    // '/' alone separates: '\' is a byte of a name, as the card (ext4) reads it. No ".." is
    // left in the result (#299). Relative paths start from cwd, absolute ones from the root.
    for (int pass = is_sep(path[0]) ? 1 : 0; pass < 2; pass++) {
        const char *p = pass == 0 ? cwd : path;
        const char *end = p + (pass == 0 ? strlen(cwd) : plen);
        while (p < end) {
            while (p < end && is_sep(*p))
                p++;
            const char *start = p;
            while (p < end && !is_sep(*p))
                p++;
            size_t clen = (size_t)(p - start);
            if (clen == 0 || (clen == 1 && start[0] == '.'))
                continue;
            if (clen == 2 && start[0] == '.' && start[1] == '.') {
                if (!dotdot_up)
                    continue;
                while (len > 0 && out[len - 1] != '/')
                    len--;
                if (len > 0)
                    len--;                  // drop the '/' too
                continue;
            }
            if (len + 1 + clen + 1 > n)
                return false;
            out[len++] = '/';
            memcpy(out + len, start, clen);
            len += clen;
        }
    }
    if (len == 0)
        out[len++] = '/';
    out[len] = '\0';
    return true;
}

bool path_resolve(const char *cwd, const char *path, char *out, size_t n) {
    return resolve(cwd, path, strlen(path), out, n, true);
}

bool path_resolve_n(const char *cwd, const char *path, size_t len, char *out, size_t n) {
    return resolve(cwd, path, len, out, n, true);
}

bool path_ends_in_dots(const char *path) {
    size_t end = strlen(path);
    while (end && is_sep(path[end - 1]))
        end--;
    size_t at = end;
    while (at && !is_sep(path[at - 1]))
        at--;
    size_t n = end - at;
    return (n == 1 || n == 2) && !memcmp(path + at, "..", n);
}

bool path_names_dir(const char *path) {
    size_t n = strlen(path);
    return (n && is_sep(path[n - 1])) || path_ends_in_dots(path);
}

const char *path_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

size_t path_name_at(const char *path, size_t kept) {
    size_t at = (size_t)(path_basename(path) - path);
    return at < kept ? at : kept;
}

// The card (ext4) splits a path on '/' alone and takes a name as its bytes: case counts, and
// dots and spaces at its end are part of it. "." and ".." are only those exactly.

// Is the component c[0..n) the name `want`, byte for byte?
static bool name_is(const char *c, size_t n, const char *want) {
    return strlen(want) == n && !memcmp(c, want, n);
}

// Is the resolved path `norm` protected? The first two components count: /sys and what's in it;
// /var itself (renaming or removing it would take /var/conf along); /var/conf and what's in it.
// The rest of /var isn't.
static bool norm_is_protected(const char *norm) {
    const char *first = norm + 1;
    size_t first_len = strcspn(first, "/");
    const char *second = first[first_len] ? first + first_len + 1 : NULL;
    size_t second_len = second ? strcspn(second, "/") : 0;
    if (name_is(first, first_len, PATH_SYS_DIR))
        return true;
    if (name_is(first, first_len, PATH_VAR_DIR))
        return !second || !second_len || name_is(second, second_len, PATH_CONF_DIR);
    return false;
}

bool path_is_protected(const char *path) {
    // ".." both ways: as path_resolve() and ext4 follow it (to the parent) and as staying where
    // it is ("/var/conf/../x" as /var/conf/x, the reading FatFs gave it on exFAT, which had no
    // ".." entries). Kept to be conservative: a caller that resolved the path first has no ".."
    // left; one that didn't is checked both ways, which refuses more, never less (#299).
    for (int up = 0; up < 2; up++) {
        // norm zeroed: what's read always ends in a NUL, whatever resolve() leaves.
        char norm[512] = {0};
        if (!resolve("/", path, strlen(path), norm, sizeof(norm), up))
            return true;                        // too long to check: refuse
        if (norm_is_protected(norm))
            return true;
    }
    return false;
}

// /sys/log/<name>, the first two components as name_is() compares them, a third non-empty one.
static bool norm_is_in_log_dir(const char *norm) {
    const char *first = norm + 1;
    size_t first_len = strcspn(first, "/");
    if (!first[first_len] || !name_is(first, first_len, PATH_SYS_DIR))
        return false;
    const char *second = first + first_len + 1;
    size_t second_len = strcspn(second, "/");
    if (!second[second_len] || !name_is(second, second_len, "log"))
        return false;
    return second[second_len + 1] != '\0';
}

bool path_is_in_log_dir(const char *path) {
    for (int up = 0; up < 2; up++) {        // ".." both ways (path_is_protected)
        char norm[512] = {0};
        if (!resolve("/", path, strlen(path), norm, sizeof(norm), up))
            return false;
        if (norm_is_in_log_dir(norm))
            return true;
    }
    return false;
}

bool path_join(const char *dir, const char *name, char *out, size_t n) {
    size_t dlen = strcmp(dir, "/") ? strlen(dir) : 0;
    size_t nlen = strlen(name);
    if (dlen + 1 + nlen + 1 > n)
        return false;
    memcpy(out, dir, dlen);
    out[dlen] = '/';
    memcpy(out + dlen + 1, name, nlen + 1);
    return true;
}

const char *path_name_check(const char *name) {
    size_t len = strlen(name);
    if (len == 0)
        return "empty name";
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return "not a file name";
    if (strchr(name, '/'))
        return "has a /";
    if (len > 255)
        return "too long";                      // ext4's limit: 255 bytes (FS_NAMETOOLONG)
    return NULL;
}

const char *path_remote_name_check(const char *name) {
    unsigned more = 0;                          // bytes a UTF-8 sequence still wants
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        bool c1 = *p >= 0x80 && *p < 0xa0;
        // C0 and DEL; C1 as UTF-8 (C2 80 to C2 9F) or as a byte in no sequence.
        if (*p < 0x20 || *p == 0x7f || (c1 && (!more || p[-1] == 0xc2)))
            return "has control characters";
        if ((*p & 0xc0) == 0x80)
            more -= more > 0;
        else
            more = *p > 0xf4 ? 0 : *p >= 0xf0 ? 3 : *p >= 0xe0 ? 2 : *p >= 0xc2 ? 1 : 0;
    }
    return path_name_check(name);
}
