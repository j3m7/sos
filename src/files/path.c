// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "files/path.h"

#include <stdint.h>
#include <string.h>

static bool is_sep(char c) {
    return c == '/';
}

// path_resolve(), with ".." going up (dotdot_up) or staying where it is (as FatFs read it on
// exFAT, whose directories have no ".." entry: path_is_protected() still takes both readings).
static bool resolve(const char *cwd, const char *path, char *out, size_t n, bool dotdot_up) {
    if (n < 2)
        return false;
    size_t len = 0;                         // out holds "" for "/" while building
    // '/' alone separates: '\' is a byte of a name, as the card (ext4) reads it. No ".." is
    // left in the result (#299). Relative paths start from cwd, absolute ones from the root.
    for (int pass = is_sep(path[0]) ? 1 : 0; pass < 2; pass++) {
        const char *p = pass == 0 ? cwd : path;
        while (*p) {
            while (is_sep(*p))
                p++;
            const char *start = p;
            while (*p && !is_sep(*p))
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
    return resolve(cwd, path, out, n, true);
}

const char *path_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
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
    size_t len = strlen(path);
    for (size_t i = 0; i < len; i++) {
        char c = path[i];
        if (c == ':')
            return true;                        // never a name's (decision 25): refuse
        // Nor a control character (FatFs ended the path there: "/sys\x01" was "/sys" to it).
        if ((unsigned char)c < 0x20 || c == 0x7f)
            return true;
    }
    // ".." both ways: as path_resolve() follows it (to the parent) and as FatFs did on exFAT,
    // whose directories have no ".." entry (it stayed: "/var/conf/../x" was /var/conf/x there). A
    // caller that resolved the path first has no ".." left; one that didn't is checked both
    // ways, which refuses more, never less (#299).
    for (int up = 0; up < 2; up++) {
        // norm zeroed: what's read always ends in a NUL, whatever resolve() leaves.
        char norm[512] = {0};
        if (!resolve("/", path, norm, sizeof(norm), up))
            return true;                        // too long to check: refuse
        if (norm_is_protected(norm))
            return true;
    }
    return false;
}

bool path_is_root_only(const char *path) {
    if (path[0] != '/')
        return false;
    for (const char *c = path; *c; c++)
        if (*c == ':' || (unsigned char)*c < 0x20 || *c == 0x7f)
            return false;                       // never a name's (decision 25)
    for (int up = 0; up < 2; up++) {            // ".." both ways (above)
        char norm[512] = {0};
        if (!resolve("/", path, norm, sizeof(norm), up))
            return false;
        const char *first = norm + 1;
        size_t first_len = strcspn(first, "/");
        const char *second = first[first_len] ? first + first_len + 1 : "";
        size_t second_len = strcspn(second, "/");
        bool in_sys = name_is(first, first_len, PATH_SYS_DIR);
        bool in_conf = name_is(first, first_len, PATH_VAR_DIR) && second_len &&
                       name_is(second, second_len, PATH_CONF_DIR);
        if (!in_sys && !in_conf)
            return false;
    }
    return true;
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
        if (!resolve("/", path, norm, sizeof(norm), up))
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
    size_t units = 0;                           // UTF-16 code units, as FatFs counted
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f)
            return "has control characters";
        if (c == '/')
            return "has a / or \\";
        if (c == ':')
            return "has a character FAT doesn't allow (\"*:<>?|)";
        size_t n = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3
                 : (c & 0xf8) == 0xf0 ? 4 : 0;
        if (n == 0 || i + n > len)
            return "not valid UTF-8";
        uint32_t cp = n == 1 ? c : n == 2 ? c & 0x1fu : n == 3 ? c & 0x0fu : c & 0x07u;
        for (size_t k = 1; k < n; k++) {
            unsigned char cc = (unsigned char)name[i + k];
            if ((cc & 0xc0) != 0x80)
                return "not valid UTF-8";
            cp = (cp << 6) | (cc & 0x3fu);
        }
        static const uint32_t min[5] = {0, 0, 0x80, 0x800, 0x10000};
        if (cp < min[n] || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
            return "not valid UTF-8";           // overlong, out of range, or a surrogate
        if (cp >= 0x80 && cp < 0xa0)
            return "has control characters";    // C1, UTF-8-encoded
        units += cp >= 0x10000 ? 2 : 1;
        i += n;
    }
    if (units > 255)
        return "too long";
    return NULL;
}
