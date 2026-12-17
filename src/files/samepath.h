// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Two card paths compared as FatFs resolves them (#492): by the names the card stores, so another
// case or a trailing dot or space name the same entry, as they do for FatFs. FatFs's f_rename()
// doesn't check that a directory is moved outside itself: renaming "/a" to "/a/b" registers the
// entry inside /a, removes the only reachable one and returns FR_OK, losing the tree. Every
// rename (mv, SFTP, sos.rename) asks samepath_move() first.
//
// Core 0 only (static buffers); the card must be mounted. Paths are absolute, as path_resolve()
// makes them. The lookups go through the file layer (fs_stat()).

#ifndef SOS_FILES_SAMEPATH_H
#define SOS_FILES_SAMEPATH_H

#include <stdbool.h>
#include <stddef.h>

#include "fs/fs.h"

typedef enum {
    SAMEPATH_APART,         // another entry, not below the source (or the source doesn't exist)
    SAMEPATH_RESPELLED,     // the source itself under another spelling: a rename in place
    SAMEPATH_SAME,          // the source itself, its last name spelled as in src
    SAMEPATH_INSIDE,        // below the source directory (a file source: APART, FatFs refuses)
    SAMEPATH_TOO_LONG,      // a path, as stored, is longer than the buffers
} samepath_t;

// What renaming src to dst would be.
samepath_t samepath_move(const char *src, const char *dst);

// What the lookups of a path found (#1011): in a large directory each lookup scans it, so a
// caller that would look the same path up again takes this instead.
typedef struct {
    bool found;                 // every component exists: st is the entry's (the root: a directory)
    fs_stat_t st;
} samepath_stat_t;

// samepath_move(), and what it found of src (ss) and dst (ds), either may be NULL: no lookup
// beyond the ones samepath_move() makes. Both are filled whatever the answer; nothing is found
// on SAMEPATH_TOO_LONG. They are the caller's copies: samepath.c's own scratch (the stored
// names) is used only inside one call, and no pointer into it is ever returned.
samepath_t samepath_move_stat(const char *src, const char *dst, samepath_stat_t *ss,
                              samepath_stat_t *ds);

// `path` as the card identifies its entries: each existing component replaced by its name as
// stored (exFAT keeps one name an entry, matched in any case); components from the first
// missing one on stay as given. Two paths to one entry give the same string. False if it
// doesn't fit in cap.
bool samepath_stored(const char *path, char *out, size_t cap);

// A message for a refused rename (SAME, INSIDE, TOO_LONG); NULL for APART and RESPELLED.
const char *samepath_refusal(samepath_t r);

#endif
