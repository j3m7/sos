// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Two card paths compared as FatFs resolves them (#492): by the names the card stores, so another
// case, an 8.3 alias ("LONGNA~1") or a trailing dot or space name the same entry, as they do for
// FatFs. FatFs's f_rename() doesn't check that a directory is moved outside itself: renaming
// "/a" to "/a/b" registers the entry inside /a, removes the only reachable one and returns FR_OK,
// losing the tree. Every rename (mv, SFTP, sos.rename) asks samepath_move() first.
//
// Core 0 only (static buffers); FatFs must be mounted. Paths are absolute, as path_resolve()
// makes them.

#ifndef SOS_FILES_SAMEPATH_H
#define SOS_FILES_SAMEPATH_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    SAMEPATH_APART,         // another entry, not below the source (or the source doesn't exist)
    SAMEPATH_RESPELLED,     // the source itself under another spelling: a rename in place
    SAMEPATH_SAME,          // the source itself, its last name spelled as in src
    SAMEPATH_INSIDE,        // below the source directory (a file source: APART, FatFs refuses)
    SAMEPATH_TOO_LONG,      // a path, as stored, is longer than the buffers
} samepath_t;

// What renaming src to dst would be.
samepath_t samepath_move(const char *src, const char *dst);

// `path` as the card identifies its entries: each existing component replaced by its 8.3 name
// on FAT32 (which every entry has, unique in its directory; a long name or the alias typed in
// any case gives the same one) or its one name on exFAT; components from the first missing one
// on stay as given. Two paths to one entry give the same string. False if it doesn't fit in cap.
bool samepath_stored(const char *path, char *out, size_t cap);

// A message for a refused rename (SAME, INSIDE, TOO_LONG); NULL for APART and RESPELLED.
const char *samepath_refusal(samepath_t r);

#endif
