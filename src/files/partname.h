// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The temporary name a writer fills before putting a file in place (#556): "<path>.part". The
// temporary must be one SOS can still address, so `rm` and `mv` can deal with one left behind
// (#882, the user's decision of 2026-12-05). Its last component is cut, on a character boundary
// (never inside a UTF-8 sequence; a character outside the BMP is 2 units and is kept or cut
// whole), until all three hold:
// - the name with ".part" is at most 255 UTF-16 units (FatFs's FF_MAX_LFN);
// - ...and at most 255 bytes of UTF-8, what f_readdir returns whole (FF_LFN_BUF; a longer one
//   lists as "?");
// - the whole path with ".part" fits in a typed `rm <path>` line: the line editor takes
//   LINEEDIT_MAX (256) bytes, so 256 - 3 = 253 bytes (PARTNAME_PATH_BYTES; the user's choice of
//   2026-12-05, so a left-over temporary can always be removed at the prompt). That is also
//   within PATH_LEN's 255 (files.c, rm.c, walk.c). A path that needs quotes (a space) takes 2
//   more: docs/files.md gives the Lua way, sos.remove(), which takes 255 bytes.
// When the directory's path leaves no room for even one character of the name, there is no such
// temporary: false, and the write is refused up front ("path too long"). Every writer (cp,
// gzip/gunzip, tar x, tar c's archive, fetch, sos.http.download) takes its name from here and
// keeps it for its cleanup, and opens it with FA_CREATE_NEW: one already there, a long name's
// cut one too, is someone's file. The name an existing file is moved aside to while the new one
// takes its place, "<path>.old", is cut the same way (old_name(), #883).
// Header-only: no FatFs, so it builds wherever its writers do.

#ifndef SOS_PARTNAME_H
#define SOS_PARTNAME_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "shell/shell.h"

#define PARTNAME_SUFFIX     ".part"
#define PARTNAME_UNITS      255     // FatFs's longest name, in UTF-16 units (FF_MAX_LFN)
#define PARTNAME_NAME_BYTES 255     // the longest name f_readdir returns whole (FF_LFN_BUF)
#define PARTNAME_TYPED      "rm "   // the line that must hold the whole path
// The longest whole path: a typed line, less "rm ".
#define PARTNAME_PATH_BYTES (LINEEDIT_MAX - (sizeof(PARTNAME_TYPED) - 1))

// The line editor's limit is the shell's line (its buffers hold SHELL_LINE_MAX + '\0').
_Static_assert(LINEEDIT_MAX == SHELL_LINE_MAX, "a typed line is SHELL_LINE_MAX bytes");
_Static_assert(PARTNAME_PATH_BYTES == SHELL_LINE_MAX - 3, "rm <path> fits a typed line");
_Static_assert(PARTNAME_PATH_BYTES <= PARTNAME_NAME_BYTES, "within PATH_LEN's 255 bytes too");

// Bytes in the UTF-8 sequence starting with `c` (1 for a stray continuation or invalid byte).
static inline size_t partname_seq(unsigned char c) {
    return c >= 0xF0 && c < 0xF8 ? 4 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xC0 && c < 0xE0 ? 2 : 1;
}

// `path` with `suffix` after it into out[cap], its last component first cut on a character
// boundary so that the name with the suffix is at most `room` units and at most
// PARTNAME_NAME_BYTES - `less` bytes, and the whole path at most PARTNAME_PATH_BYTES - `less`
// bytes. False if not even one character of the name fits, or the result doesn't fit in `cap`.
static inline bool partname_with(char *out, size_t cap, const char *path, const char *suffix,
                                 size_t room, size_t less) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    size_t slen = strlen(suffix), dir = (size_t)(base - path);
    if (dir + slen + less >= PARTNAME_PATH_BYTES || slen + less >= PARTNAME_NAME_BYTES)
        return false;                       // no byte left for the name
    size_t bytes_room = PARTNAME_PATH_BYTES - less - dir - slen;
    if (bytes_room > PARTNAME_NAME_BYTES - less - slen)
        bytes_room = PARTNAME_NAME_BYTES - less - slen;         // a path with no directory
    size_t units = 0, bytes = 0, keep = strlen(path);
    const char *cut = NULL;
    for (const char *p = base; *p;) {
        size_t n = partname_seq((unsigned char)*p), k = 1;
        while (k < n && p[k])
            k++;                            // a sequence cut short by the end: what is there
        size_t u = n == 4 ? 2 : 1;          // outside the BMP: a surrogate pair
        if (!cut && (units + u > room || bytes + k > bytes_room))
            cut = p;                        // the first character that wouldn't fit
        units += u;
        bytes += k;
        p += k;
    }
    if (cut) {
        if (cut == base)
            return false;                   // not one character of the name fits
        keep = (size_t)(cut - path);
    }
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

// `path` + `suffix`, cut as partname_with() says. A cut name can come out as `path` itself (a
// name at the limit ending in the suffix): then one character more is cut (one unit and one byte
// less room, whichever bound cut it), which makes it shorter than `path` and so a different name.
static inline bool partname_side(char *out, size_t cap, const char *path, const char *suffix) {
    size_t room = PARTNAME_UNITS - strlen(suffix);
    if (!partname_with(out, cap, path, suffix, room, 0))
        return false;
    return !partname_same(out, path) || partname_with(out, cap, path, suffix, room - 1, 1);
}

// The temporary name for `path` into out[cap]: false if there is none SOS can address, or it
// doesn't fit in `cap`.
static inline bool part_name(char *out, size_t cap, const char *path) {
    return partname_side(out, cap, path, PARTNAME_SUFFIX);
}

// Where files_install_part() moves an existing `path` aside while the new file takes its place:
// "<path>.old", cut like the temporary (#883). False if it doesn't fit.
static inline bool old_name(char *out, size_t cap, const char *path) {
    return partname_side(out, cap, path, ".old");
}

#endif
