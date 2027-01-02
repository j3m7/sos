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
// Open directories: each takes one of the layer's handle records (FS_HANDLES, 32, shared by every
// job, SFTP and the log writer; the rule dates from FatFs's lock table of 16), so the walk keeps
// at most WALK_OPEN of them open. Going deeper
// closes the outermost open level; coming back to it opens it again and reads past the entries it
// already gave, one per call (docs/design/archives.md §6.7 has the same rule for `tar c`).
//
// How far it reaches (#1427): an entry whose absolute path is up to 511 bytes (WALK_PATH_LEN with
// its NUL: the file layer's own longest, FS_EXT4_PATH_MAX), whatever the commands take as a typed
// path (255 bytes; a tree gets longer paths when a directory in it is renamed or moved deeper).
// And WALK_LEVELS directories deep, the start counted: the level records are most of the walk's
// size, so the depth has a limit of its own, which short names meet before the path's
// ("/t/a/a/a/..."). An entry past either is given as a WALK_ERROR, left alone, and the walk goes
// on.
//
// Changing the tree while walking it: the caller may delete the entry it was just given (a file
// at WALK_FILE, a directory at its WALK_LEAVE) and must then call walk_removed(), so that a level
// opened again doesn't read past an entry that is gone. The open directory's handle resumes after
// the hash key of the last entry it gave, which a deletion doesn't change, so its position stays
// valid (tests/test_rm.c checks it on the card in memory and over ext4).
// Anything else that changes a directory during the walk (another shell, SFTP) may make a
// reopened level miss or repeat an entry, as with `tar c`.
//
// The layer doesn't lock an open directory against removal (its table holds only files). A walk
// that deletes can remove a directory another reader has open (ls, `tar c`, an SFTP listing,
// another walk); that reader's handle then says FS_STALE and reads nothing more.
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

#define WALK_PATH_LEN 512               // absolute paths on the card, '\0' included
#define WALK_LEVELS   128               // directories being walked at once: the start, and 127
                                        // levels below it
#ifndef WALK_OPEN                       // a program may have 2 in all (openfiles.h)
#define WALK_OPEN     4                 // directories open at a time
#endif

// walk_next()'s errors beyond the layer's codes (fs_err_t), worded by walk_strerror():
// a name that doesn't fit WALK_PATH_LEN after its directory's path (walk_path() is the directory;
// the fs_stat_t the entry),
#define WALK_TOO_LONG 100
// and a directory WALK_LEVELS below the start (the 129th counting the start): not entered,
// nothing in it given (walk_path() is the directory, the fs_stat_t its own).
#define WALK_TOO_DEEP 101

typedef enum {
    WALK_FILE,      // a file: walk_path(), its fs_stat_t (anything not a directory: a link,
                    // a device file)
    WALK_ENTER,     // a directory, whose entries follow: walk_path(), its fs_stat_t (the start
                    // path's from fs_stat(); "/" isn't looked up: zeroed but for FS_KIND_DIR)
    WALK_LEAVE,     // that directory's entries are all given: walk_path() is it again, its
                    // handle closed (it may be deleted now). No fs_stat_t.
    WALK_ERROR,     // *err (fs_err_t, WALK_TOO_LONG or WALK_TOO_DEEP): walk_path() couldn't be
                    // opened, read, named or entered. A directory that fails gets no
                    // WALK_LEAVE: its entries not given are skipped, and the walk goes on with
                    // the next entry of its parent. The start path missing is an error too
                    // (FS_NOENT or FS_NOPATH), then WALK_END.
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
    // NULL, or called when a directory about to be entered can't be opened for want of a right
    // (FS_ACCES), with its path and fs_stat_t: true after changing what may let it be opened, and
    // it is tried once more. Set after walk_start(). chmod -R's (modes.c).
    bool (*locked)(void *ctx, const char *path, fs_stat_t *st);
    void *locked_ctx;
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

// Directories entered and not yet left (0 before the start and after the end; WALK_LEVELS at
// most).
int walk_depth(const walk_t *w);

// The words for a WALK_ERROR's *err: "path too long", "too many directories deep", else the
// layer's own (fs_strerror()).
const char *walk_strerror(int err);

// Right after a WALK_ENTER: the directory's recorded size, from its open handle (fs_dir_size():
// the blocks it holds). 0 for the root and at any other time.
uint64_t walk_dir_size(const walk_t *w);

// The entry just given was deleted by the caller: a WALK_FILE, or the directory of a WALK_LEAVE.
void walk_removed(walk_t *w);

// Right after a WALK_ENTER: that directory isn't walked. No WALK_LEAVE for it; the walk goes on after it.
void walk_prune(walk_t *w);

// Close every directory the walk has open. Safe to call more than once, and on a zeroed walk_t.
void walk_stop(walk_t *w);

#endif
