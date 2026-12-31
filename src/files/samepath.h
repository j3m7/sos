// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Two card paths compared by what they name (#492): a name is its bytes on the card (ext4), so two
// paths name one entry when they are the same path, or when the card gives both the same inode
// (fs_stat_t.id: a file with two names, made on a computer). Another case or a trailing dot is
// another name. A directory moved into itself would lose the tree on a file system that doesn't
// check (FatFs's f_rename() didn't), and the layer's own refusal says less: every rename (mv,
// SFTP, a script) asks samepath_move() first.
//
// Core 0 only (static buffers); the card must be mounted. Paths are absolute, as path_resolve()
// makes them. The lookups go through the file layer (fs_stat()), one a path.

#ifndef SOS_FILES_SAMEPATH_H
#define SOS_FILES_SAMEPATH_H

#include <stdbool.h>
#include <stddef.h>

#include "fs/fs.h"

typedef enum {
    SAMEPATH_APART,         // another entry, not below the source (or the source doesn't exist)
    SAMEPATH_SAME,          // the source itself: the same path, or the same inode
    SAMEPATH_INSIDE,        // below the source directory (a file source: APART, the card refuses)
    SAMEPATH_TOO_LONG,      // a path, as stored, is longer than the buffers
} samepath_t;

// What renaming src to dst would be, looked up as `who`: the caller's credential, the one the
// rename is made with (docs/design/permissions.md §8), never a fixed one.
samepath_t samepath_move(const fs_cred_t *who, const char *src, const char *dst);

// What the lookup of a path found (#1011): a caller that would look the same path up again takes
// this instead.
typedef struct {
    bool found;                 // every component exists: st is the entry's (the root: a directory)
    fs_stat_t st;
} samepath_stat_t;

// samepath_move(), and what it found of src (ss) and dst (ds), either may be NULL: no lookup
// beyond the ones samepath_move() makes. Both are filled whatever the answer; nothing is found
// on SAMEPATH_TOO_LONG. They are the caller's copies: samepath.c's own scratch (the paths) is
// used only inside one call, and no pointer into it is ever returned.
samepath_t samepath_move_stat(const fs_cred_t *who, const char *src, const char *dst,
                              samepath_stat_t *ss, samepath_stat_t *ds);

// `path` as the card names it: separators single, none at the end (a name is its bytes, so
// nothing else changes; no lookup). Two spellings of one path give the same string. False if it
// doesn't fit in cap.
bool samepath_stored(const char *path, char *out, size_t cap);

// A message for a refused rename (SAME, INSIDE, TOO_LONG); NULL for APART.
const char *samepath_refusal(samepath_t r);

// What `path` is now against `made`, the identity fs_file_id() gave for a file.
typedef enum {
    MADE_SAME,              // that file
    MADE_GONE,              // no such name
    MADE_OTHER,             // something else
    MADE_UNKNOWN,           // the look failed: *err is why
} samepath_made_t;

samepath_made_t samepath_made(const fs_cred_t *who, const char *path, const fs_id_t *made,
                              fs_err_t *err);

// NULL while `path` is still the file `made`, else why not (static text). Ask in the same pass as
// the change made by that name. (files_open_new(), files.h, makes such a file.)
const char *files_not_made(const fs_cred_t *who, const char *path, const fs_id_t *made);

#endif
