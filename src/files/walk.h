// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A directory tree on the card, depth first, a step at a time (#675, #680): for the commands that
// walk a whole tree as a shell job (`rm -r`, `du`), so a tree of any size never holds the main
// loop. Through the file layer (src/fs/fs.h), as the cred walk_start() is given; host tested on
// the card in memory and over ext4 (tests/test_rm.c, tests/test_du.c).
//
// Each walk_next() does at most one fs_readdir() (and the fs_opendir() or fs_closedir() around
// it), so a caller bounds its pass by counting calls or time. The state is one struct, in the
// caller's job allocation, the open directory handles included (§4.6 rule 7 of
// docs/design/ext4.md); nothing is allocated here. A handle must not move while it is open, so
// neither may the walk_t between walk_start() and walk_stop().
//
// Open directories: FatFs counts each open DIR in its lock table (FF_FS_LOCK 16, shared by every
// job, SFTP and the log writer), so the walk keeps at most WALK_OPEN of them open. Going deeper
// closes the outermost open level; coming back to it opens it again and reads past the entries it
// already gave, one per call (docs/design/archives.md §6.7 has the same rule for `tar c`). The
// depth is bounded only by the path: WALK_PATH_LEN, as the file commands' PATH_LEN.
//
// Changing the tree while walking it: the caller may delete the entry it was just given (a file
// at WALK_FILE, a directory at its WALK_LEAVE) and must then call walk_removed(), so that a level
// opened again doesn't read past an entry that is gone. FatFs marks a deleted entry's slots free
// in place; ext4's handle resumes after the hash key of the last entry it gave, which a deletion
// doesn't change. The open directory's position stays valid either way (tests/test_rm.c checks
// it on the card in memory and over ext4).
// Anything else that changes a directory during the walk (another shell, SFTP) may make a
// reopened level miss or repeat an entry, as with `tar c`.
//
// FatFs doesn't lock an open directory against removal: FF_FS_LOCK registers a DIR under its own
// first cluster, and f_unlink() checks the entry's place in its parent, so they never match. A
// walk that deletes can free a directory another reader has open (ls, `tar c`, an SFTP listing,
// another walk); that reader then gets FR_INT_ERR (FS_CORRUPT) or reads freed clusters, until it
// closes it.
// Nothing outside the tree being deleted is touched. `rm -r` refuses to start on a tree that
// overlaps another `rm -r`'s, and on one holding a shell's working directory; other readers
// aren't tracked.
//
//     walk_t *w = &job->walk;          // in the job's allocation, zeroed (heap_zalloc)
//     walk_start(w, files_cred(sh), "/review");
//     for (;;) {                       // a few per pass
//         fs_stat_t st;
//         int err;
//         walk_event_t e = walk_next(w, &st, &err);
//         ... walk_path(w) is the entry's path
//     }
//     walk_stop(w);                    // at the end, however it ends: closes what is open

#ifndef SOS_WALK_H
#define SOS_WALK_H

#include <stdbool.h>
#include <stdint.h>

#include "fs/fs.h"

#define WALK_PATH_LEN 256               // absolute paths on the card, '\0' included
#define WALK_LEVELS   (WALK_PATH_LEN / 2)   // "/x" per level: deeper doesn't fit the path
#define WALK_OPEN     4                 // directories open at a time

// walk_next()'s error beyond the layer's codes (fs_err_t): a name that doesn't fit WALK_PATH_LEN
// after its directory's path (walk_path() is the directory; the fs_stat_t the entry).
#define WALK_TOO_LONG 100

typedef enum {
    WALK_FILE,      // a file: walk_path(), its fs_stat_t (anything not a directory: over FatFs
                    // there is nothing else)
    WALK_ENTER,     // a directory, whose entries follow: walk_path(), its fs_stat_t (the start
                    // path's from fs_stat(); "/" isn't looked up: zeroed but for FS_KIND_DIR)
    WALK_LEAVE,     // that directory's entries are all given: walk_path() is it again, its
                    // handle closed (it may be deleted now). No fs_stat_t.
    WALK_ERROR,     // *err (fs_err_t or WALK_TOO_LONG): walk_path() couldn't be opened, read or
                    // named. A directory that fails gets no WALK_LEAVE: its entries not given are
                    // skipped, and the walk goes on with the next entry of its parent. The start
                    // path missing is an error too (FS_NOENT or FS_NOPATH), then WALK_END.
    WALK_MORE,      // a step taken with nothing to give (an entry read past, ".", ".."): call
                    // again
    WALK_END,       // all done (walk_stop() still due)
} walk_event_t;

typedef struct {
    uint32_t read;          // entries given from this directory and still there
    uint32_t skip;          // opened again: entries still to read past
    uint16_t len;           // the length of its path in `path`
    int8_t slot;            // its open handle in `dir`, or -1 (closed: opened again when needed)
} walk_level_t;

typedef struct {
    char path[WALK_PATH_LEN];
    const fs_cred_t *who;   // who walks: every lookup and open is made as it
    fs_dir_t dir[WALK_OPEN];
    bool used[WALK_OPEN];
    walk_level_t level[WALK_LEVELS];
    int depth;              // levels being walked
    uint8_t state;          // (walk.c)
} walk_t;

// Start at `path` (absolute, normalized: path_resolve()), as `who` (never NULL; files_cred() for
// a shell). False if it doesn't fit. `w` is zeroed or stopped (walk_stop()): starting again over
// a walk with directories open would leak them.
bool walk_start(walk_t *w, const fs_cred_t *who, const char *path);

// The next event (see above). `st` gets the entry's fs_stat_t where the event has one, `err` the
// error for WALK_ERROR.
walk_event_t walk_next(walk_t *w, fs_stat_t *st, int *err);

// The entry walk_next() just gave: its absolute path. Valid until the next walk_next().
const char *walk_path(const walk_t *w);

// Directories entered and not yet left (0 before the start and after the end).
int walk_depth(const walk_t *w);

// Right after a WALK_ENTER: the directory's recorded size, from its open handle (fs_dir_size():
// exFAT records the clusters it holds; fs_stat_t gives 0 for every directory over FatFs). 0 for
// the root and at any other time.
uint64_t walk_dir_size(const walk_t *w);

// The entry just given was deleted by the caller: a WALK_FILE, or the directory of a WALK_LEAVE.
void walk_removed(walk_t *w);

// Close every directory the walk has open. Safe to call more than once, and on a zeroed walk_t.
void walk_stop(walk_t *w);

#endif
