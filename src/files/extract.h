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

#define EXTRACT_PATH_LEN  256       // a path of up to 255 bytes, and its NUL
#define EXTRACT_LINE_MAX  (2 * TAR_NAME_MAX + 96)
// The most directories a path may have, from the card's root on, the target's own included.
#define EXTRACT_DEPTH_MAX 32
// Directories dated after the last entry: 16 paths and dates, 264 bytes each (4.2 KB of the job).
// Past them, a directory is dated as it is made.
#define EXTRACT_DIR_DATES 16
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
    // The file's data is written and its .part closed. Until it has its name, a stop deletes it.
    EXTRACT_MODE,                   // the .part given its mode
    EXTRACT_MOVE,                   // the .part to its name, if that is free
    EXTRACT_LOOK,                   // it wasn't: may what is there be replaced?
    EXTRACT_REPLACE,                // the .part in place of the file there, in one step
    EXTRACT_DROP,                   // skipped, and said why: the .part deleted
    EXTRACT_DIR,                    // a directory past EXTRACT_DIR_DATES: its date, then its mode
} extract_stage_t;

typedef struct {
    int64_t mtime;
    bool dated;                     // mtime is the entry's (else the extraction's stays)
    uint16_t mode;                  // the entry's mode under the mask (made_mode()), set at the end
    char path[EXTRACT_PATH_LEN];
} extract_dir_t;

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
    char arc[EXTRACT_PATH_LEN];     // the archive, absolute; "" from a pipe
    char target[EXTRACT_PATH_LEN];  // the directory to extract into: absolute, and it exists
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
    size_t parent_at;               // and where in dest its directories are known to exist up to
    bool out_open;                  // the current entry's .part is open
    bool replace;                   // and it may replace an existing file at its end
    bool said_strip, said_seen;     // "removing leading /" and the hashes' limit said once
    bool too_deep;                  // an entry was, and is skipped: at its end the command fails
    bool said_dates;                // EXTRACT_DIR_DATES passed, logged once
    bool said_undated;              // an entry with no readable date extracted, said once
    fs_file_t out;                  // the current .part
    char dest[EXTRACT_PATH_LEN];    // the current entry's path
    char part[EXTRACT_PATH_LEN + sizeof(".part")];
    char known_dir[EXTRACT_PATH_LEN];   // a directory known to exist (a file's parent, last time)
    char rel[TAR_NAME_MAX];         // the current entry's name, cleaned (tar_name_clean())
    char work[EXTRACT_PATH_LEN];    // extract_entry(): dest resolved
    int64_t mtime;                  // the current file's date
    bool dated;                     // and whether its entry gave one
    uint16_t mode;                  // and its mode, under the mask (made_mode())
    uint64_t *seen[EXTRACT_SEEN_BLOCKS];    // hashes of the paths created: blocks, each one sorted
    size_t seen_blocks;             // the most this run takes (`mem limit tar`, at its start)
    uint64_t seen_key[2];           // the hash's key, drawn for the run
    size_t seen_n;                  // hashes kept, the last block's filling first
    uint64_t synced_at;
    extract_dir_t dates[EXTRACT_DIR_DATES]; // directories made from an entry, dated at the end
    size_t dates_n, dates_done;     // and how many of them extract_end() has dated
    extract_dir_t late;             // EXTRACT_DIR's
    bool dir_mode;                  // the directory being finished has its date, not its mode yet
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

// "<cmd>: <name>: <why>", and the entry counted as skipped.
void extract_skip(shell_t *sh, extract_t *x, const char *name, const char *why);

// The end, clean or not: an open .part deleted, the directories given their dates and modes, one a
// call; true once all are done. `now` (the job is being stopped): all of them in this call.
bool extract_end(shell_t *sh, extract_t *x, bool now);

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
