// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The temporary name a writer fills before putting a file in place (#556): "<path>.part". FatFs
// allows a name of 255 UTF-16 units (FF_MAX_LFN), so for a last component of 251-255 units the
// ".part" wouldn't fit: that component is cut to 250 units first, on a character boundary (never
// inside a UTF-8 sequence; a character outside the BMP is 2 units and is kept or cut whole), and
// the temporary goes beside the file all the same. Every writer (cp, gzip/gunzip, tar x, tar c's
// archive, fetch, sos.http.download) takes its name from here and keeps it for its cleanup, and
// opens it with FA_CREATE_NEW: one already there, a long name's cut one too, is someone's file.
// The name an existing file is moved aside to while the new one takes its place, "<path>.old",
// is cut the same way (old_name(), #883).
// Header-only: no FatFs, so it builds wherever its writers do.

#ifndef SOS_PARTNAME_H
#define SOS_PARTNAME_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define PARTNAME_SUFFIX ".part"
#define PARTNAME_UNITS  255     // FatFs's longest name, in UTF-16 units (FF_MAX_LFN)

// Bytes in the UTF-8 sequence starting with `c` (1 for a stray continuation or invalid byte).
static inline size_t partname_seq(unsigned char c) {
    return c >= 0xF0 && c < 0xF8 ? 4 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xC0 && c < 0xE0 ? 2 : 1;
}

// `path` with `suffix` after it into out[cap], its last component first cut on a character
// boundary to `room` units if longer. False if it doesn't fit.
static inline bool partname_with(char *out, size_t cap, const char *path, const char *suffix,
                                 size_t room) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    size_t units = 0, keep = strlen(path), slen = strlen(suffix);
    const char *cut = NULL;
    for (const char *p = base; *p;) {
        size_t n = partname_seq((unsigned char)*p), k = 1;
        while (k < n && p[k])
            k++;                            // a sequence cut short by the end: what is there
        size_t u = n == 4 ? 2 : 1;          // outside the BMP: a surrogate pair
        if (!cut && units + u > room)
            cut = p;                        // the first character that wouldn't fit
        units += u;
        p += k;
    }
    if (units > room)
        keep = (size_t)(cut - path);
    if (keep + slen + 1 > cap)
        return false;
    memcpy(out, path, keep);
    memcpy(out + keep, suffix, slen + 1);
    return true;
}

// ASCII case folded, as FAT compares names: `a` and `b` name the same file.
static inline bool partname_same(const char *a, const char *b) {
    for (;; a++, b++) {
        unsigned char x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'a' && x <= 'z')
            x -= 32;
        if (y >= 'a' && y <= 'z')
            y -= 32;
        if (x != y)
            return false;
        if (!x)
            return true;
    }
}

// `path` + `suffix`, cut to fit in FatFs's 255 units. A cut name can come out as `path` itself
// (a 255-unit name ending in the suffix): then it is cut one unit more, which makes it shorter
// than `path` and so a different name.
static inline bool partname_side(char *out, size_t cap, const char *path, const char *suffix) {
    size_t room = PARTNAME_UNITS - strlen(suffix);
    if (!partname_with(out, cap, path, suffix, room))
        return false;
    return !partname_same(out, path) || partname_with(out, cap, path, suffix, room - 1);
}

// The temporary name for `path` into out[cap]: false if it doesn't fit.
static inline bool part_name(char *out, size_t cap, const char *path) {
    return partname_side(out, cap, path, PARTNAME_SUFFIX);
}

// Where files_install_part() moves an existing `path` aside while the new file takes its place:
// "<path>.old", cut like the temporary (#883). False if it doesn't fit.
static inline bool old_name(char *out, size_t cap, const char *path) {
    return partname_side(out, cap, path, ".old");
}

#endif
