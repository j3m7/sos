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

// The temporary name for `path` into out[cap]: false if it doesn't fit.
static inline bool part_name(char *out, size_t cap, const char *path) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const size_t room = PARTNAME_UNITS - (sizeof(PARTNAME_SUFFIX) - 1);    // 250
    size_t units = 0, keep = strlen(path);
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
    if (keep + sizeof(PARTNAME_SUFFIX) > cap)
        return false;
    memcpy(out, path, keep);
    memcpy(out + keep, PARTNAME_SUFFIX, sizeof(PARTNAME_SUFFIX));
    return true;
}

#endif
