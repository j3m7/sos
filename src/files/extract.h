// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An archive's entries made into files and directories on the card, for the commands that read
// one (`tar x`, files/tar.c; `unzip`, files/unzip.c): docs/design/archives.md §6.3 to §6.5. The archive comes from
// elsewhere, so what an entry may do is decided here, once: its name, what is in its way, its
// .part file, its date and its mode. Reading the archive, listing it and the job are the caller's.
//
// A run: the extract_t zeroed in the caller's job, its fields up to the line filled in, and
// extract_init(). For each entry that is a file or a directory: `entry` filled in, then
// extract_entry(), and extract_entry_more() for as long as `placing` is set, a piece of work each;
// if out_open is then set the entry is a file to write: extract_write() for each
// piece of its data, then extract_file_end() and again extract_entry_more() while `placing` is set,
// or extract_file_drop() if the data was bad.
// extract_skip() says and counts an entry the caller won't extract. At the end, or a stop:
// extract_end(), extract_summary(), extract_free().

#ifndef SOS_EXTRACT_H
#define SOS_EXTRACT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/memlimit.h"
#include "files/files.h"
#include "files/tar_parse.h"
#include "fs/fs.h"
#include "shell/progline.h"
#include "shell/shell.h"

// An entry's path on the card: up to 511 bytes, the file layer's longest (FS_EXT4_PATH_MAX), and
// its NUL (#1427). The archive and the target directory are typed, so 255 bytes at most.
#define EXTRACT_PATH_LEN  512
#define EXTRACT_TYPED_LEN 256
#define EXTRACT_LINE_MAX  (2 * TAR_NAME_MAX + 96)
// The most directories a path may have, from the card's root on, the target's own included.
// So what is extracted is within the reach of the tree walk (walk.h: `rm -r`, `du`), started at
// `/` too: a walk enters its start and WALK_LEVELS - 1 (127) directories below it, and an entry
// has at most these 32 below `/` (extract.c holds the two together).
#define EXTRACT_DEPTH_MAX 32
// Directories dated after the last entry: a pool of 4,352 bytes (4.2 KB of the job: what sixteen
// records with a whole path took until #1427), a directory after the other with no gap. Each takes
// EXTRACT_DATE_HEAD bytes (its date, mode, length and identity) and its path below the target,
// without a NUL: 87 directories whose paths below the target are 30 bytes, 16 at 252, 15 at 260,
// 8 at the longest (510). One that doesn't fit in what is left is dated as it is made.
#define EXTRACT_DATES_POOL 4352
#define EXTRACT_DATE_HEAD  20
// A stopped run is not stepped again, so what its end does it does in one pass of the main loop.
// It gives their date and mode to this many of the waiting directories, no more: the 16 the
// list held before the pool (#1427), three calls each at most (a look at the directory, its date,
// its mode), and to each one past them that needs its mode two (the look, the mode) (#1748). The
// others stay as they were made (extract.c, stop_dirs()).
#define EXTRACT_STOP_DIRS  16
// Hashes of created paths per block (4 KB), each block taken when needed and never moved (#687).
#define EXTRACT_SEEN_BLOCK  MEMLIMIT_TAR_PATHS_STEP
// The most blocks: the board's default (memlimit.h; on the Pico 2 W 8 blocks, 4096 hashes, 32 KB,
// so the heap is kept for TLS and mail during a long run, #687; on the Plus 2 W 32 blocks, 16,384
// hashes, 128 KB of PSRAM, #1171). A run takes its count from `mem limit tar` when it starts; a
// test build sizes the array for the limit's ceiling (core/memlimit.h): 128 pointers, 512 bytes of
// the job.
#ifdef SOS_TEST_COMMANDS
#define EXTRACT_SEEN_BLOCKS (MEMLIMIT_TAR_PATHS_MAX / EXTRACT_SEEN_BLOCK)
#else
#define EXTRACT_SEEN_BLOCKS (MEMLIMIT_TAR_PATHS_DEFAULT / EXTRACT_SEEN_BLOCK)
#endif

// What the next extract_entry_more() does: one change to the card, or one question to it. Each
// walks a deep path from the root several times, so two in a pass would hold the main loop.
typedef enum {
    EXTRACT_PLACE,                  // the directories above the entry, then the entry itself
    // The file's data is written and its .part closed, with its mode (fs_close_as()). Until it
    // has its name, a stop deletes it. A temporary in the target directory (`far`) is closed
    // private and stays so there: the file gets its mode under its own name, in the pass that
    // renames it.
    EXTRACT_MOVE,                   // the .part to its name, if that is free
    EXTRACT_LOOK,                   // it wasn't: may what is there be replaced?
    EXTRACT_REPLACE,                // the .part in place of the file there, in one step
    EXTRACT_DROP,                   // skipped, and said why: the .part deleted
    EXTRACT_DIR,                    // a directory the pool has no room for: its date and mode
} extract_stage_t;

// An entry, as its archive has it.
typedef struct {
    const char *name;               // kept by the caller until the entry's end
    bool dir;                       // a directory, else a regular file
    bool dated;                     // mtime is known (UTC seconds); else the extraction's time
    int64_t mtime;
    uint16_t mode;                  // bits of 07777: the caller's default if the archive has none
} extract_entry_t;

typedef struct {
    bool force, verbose;
    // tar's: with `force`, the entry takes the place of whatever has its name, as GNU tar's x does:
    // a file where it has a directory, an empty directory where it has a file. Without `force`
    // (tar -k) what is there stays: a file entry then counts as failed, a directory entry doesn't.
    bool tar;
    char arc[EXTRACT_TYPED_LEN];    // the archive, absolute; "" from a pipe
    char target[EXTRACT_TYPED_LEN]; // the directory to extract into: absolute, and it exists
    files_hold_t hold;              // the files hold (files.h) of the caller's job
    uint64_t start_us;              // when the job started, for the summary's time and rate
    progline_t prog;                // on a terminal, without `verbose` (#679)
    // --- the caller sets what is above. Below, it sets `entry`, reads the counts and out_open,
    // and may use the counts, `rel` and `line` itself in a run that only lists.
    const char *cmd;                // the command's name, for messages
    const char *force_flag;         // the option that replaces existing files, for messages
    extract_entry_t entry;          // the current entry, set before extract_entry()
    unsigned files, dirs, skipped;
    uint64_t bytes;                 // file data written
    uint64_t wrote;                 // of it, the current file's
    bool placing;                   // more is to do for the current entry: extract_entry_more()
    extract_stage_t stage;          // and what (while `placing`)
    bool cleared;                   // something in its way was removed: not a second time
    size_t parent_at;               // and where in dest its directories are known to exist up to
    bool out_open;                  // the current entry's .part is open
    bool replace;                   // and it may replace an existing file at its end
    bool said_strip, said_seen;     // "removing leading /" and the hashes' limit said once
    bool failed;                    // an entry couldn't be extracted: at its end the command fails
    bool said_dates;                // a directory didn't fit the pool, logged once
    bool said_undated;              // an entry with no readable date extracted, said once
    bool far;                       // the current file's temporary is in the target directory
    fs_file_t out;                  // the current .part
    char dest[EXTRACT_PATH_LEN];    // the current entry's path
    // A directory known to exist (a file's parent, last time): its path's hash under seen_key,
    // and (known_len) its length. 0: none yet.
    uint64_t known_hash;
    // A scratch path: extract_entry()'s dest resolved, the directory make_parents() is at, and
    // at the end the directory being dated, put together from the target and the pool.
    char work[EXTRACT_PATH_LEN];
    char rel[TAR_NAME_MAX];         // the current entry's name, cleaned (tar_name_clean())
    uint16_t known_len;
    // The current file's date and mode, set as it is put in place; or those of the directory
    // being given them (EXTRACT_DIR, and each of the pool's at the end).
    int64_t mtime;
    bool dated;                     // the entry gave the date (else the extraction's stays)
    uint16_t mode;                  // under the mask (made_mode())
    // Hashes of the paths created, and for a directory made with no record in `dates` a second
    // one, of its path with its identity (extract.c, seen_made()): blocks, each one sorted.
    uint64_t *seen[EXTRACT_SEEN_BLOCKS];
    size_t seen_blocks;             // the most this run takes (`mem limit tar`, at its start)
    uint64_t seen_key[2];           // the hash's key, drawn for the run
    size_t seen_n;                  // hashes kept, the last block's filling first
    uint16_t dates_used, dates_at;  // the pool's bytes in use; where extract_end()'s next starts
    uint64_t synced_at;
    uint8_t dates[EXTRACT_DATES_POOL];  // directories made from an entry, dated at the end
    // The identity of the temporary made in the target directory (`far`), from its open: only
    // the file this run wrote is renamed into place from there, or deleted. For a directory
    // entry, and at the end: the identity of the directory to finish, from its making or its
    // record, and only that directory gets its date and mode (dir_still()).
    fs_id_t id;
    // The current file's temporary. Its whole path is never over 253 bytes (partname.h's rule):
    // beside the file when that fits, else in the target directory (`far`).
    char part[EXTRACT_TYPED_LEN];
    bool said_other;                // a directory was no longer the one made, logged once
    char line[EXTRACT_LINE_MAX];    // a message, or the caller's listing line
} extract_t;

void extract_init(extract_t *x, const char *cmd, const char *force_flag);

// The entry x->entry: decided, and for a file its .part opened (out_open). Anything refused is
// said and counted. What takes more than one change to the card isn't done at once: `placing` stays
// set, and each extract_entry_more() does one more (extract_stage_t).
void extract_entry(shell_t *sh, extract_t *x);
void extract_entry_more(shell_t *sh, extract_t *x);

// A piece of the open file's data. NULL, or why the run must stop.
const char *extract_write(extract_t *x, const void *data, size_t n);

// The open file's data is all written: closed and dated. With `placing` then set, as it is unless
// the run is over, extract_entry_more() puts it in place, or skips it, saying why.
void extract_file_end(shell_t *sh, extract_t *x);

// The open file's data is bad: closed and deleted, and the entry skipped, saying why.
void extract_file_drop(shell_t *sh, extract_t *x, const char *why);

// Why the entry at `path` (no '/' at its start) isn't extracted, or NULL: it has more directories
// than EXTRACT_DEPTH_MAX, its own counted if it is one.
const char *extract_too_deep(const char *path, bool dir);

// "<cmd>: <name>: <why>", and the entry counted as skipped: it was to be extracted and isn't, so
// the command fails at its end (x->failed). extract_pass() is the same without that, for a skip
// the archive or the user chose (a link, an existing file without the force flag).
void extract_skip(shell_t *sh, extract_t *x, const char *name, const char *why);
void extract_pass(shell_t *sh, extract_t *x, const char *name, const char *why);

// The end, clean or not: an open .part deleted, the directories given their dates and modes, one a
// call; true once all are done. `now` (the job is being stopped): this call is the last, and it
// gives them to EXTRACT_STOP_DIRS directories at most; the others stay as they were made.
bool extract_end(shell_t *sh, extract_t *x, bool now);

// Whether an extract_end() with `now` would leave directories as they were made: more wait than
// EXTRACT_STOP_DIRS. Then a stop is one for the user too, also during the end.
bool extract_stop_leaves(const extract_t *x);

// Whether directories that extract_end() still had to date are out of reach: the card was changed.
bool extract_dates_lost(const extract_t *x);

// The counts, sizes, time and rate (#679), and one log line. `packed`: what was read of a
// compressed archive, 0 for one that isn't. `why`: what stopped the run, or NULL.
void extract_summary(shell_t *sh, extract_t *x, uint64_t packed, const char *why);

// " from <size>" for a summary, or "" for 0, in buf.
const char *extract_from(char *buf, size_t n, uint64_t packed);

// The progress line, when due: `read` of the archive's `size` bytes (0: not known, no percentage).
void extract_draw(shell_t *sh, extract_t *x, uint64_t read, uint64_t size);

void extract_free(extract_t *x);

// Append `s` to x->line at *len, a name's control characters shown as '?'.
void extract_add(extract_t *x, size_t *len, const char *s, bool name);

// The kind of what is at `path`, asked as `who`: FS_OK and *kind, or why not.
fs_err_t extract_kind_at(const fs_cred_t *who, const char *path, uint8_t *kind);

#endif
