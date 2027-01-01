// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The open files of what core 1 runs, on core 0: a native program's (docs/design/native.md §12.2, §12.3)
// or a script's. Each request is checked and served through the file layer with the credential given at
// the start. Whoever passes a request on may have checked it; nothing here relies on that. No pointer
// comes with one, and no mailbox, core or shell is known here. Pure but for the layer, tested on the host.
// Core 0 only.

#ifndef SOS_FILES_OPENFILES_H
#define SOS_FILES_OPENFILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "files/holds.h"
#include "files/openfiles_abi.h"
#include "fs/fs.h"

#define OPENFILES_FILES 6               // of the layer's 16, 12 of them for ordinary users
#define OPENFILES_DIRS  2
#define OPENFILES_MARKS 4
#define OPENFILES_GAP_MAX (1024u * 1024)   // the most a write may leave to fill behind it
#define OPENFILES_PATH 512                 // a resolved path, as long as the card takes

typedef struct {
    fs_file_t f;
    int64_t pos;                        // the program's; never past what fits
    files_hold_t hold;                  // while it is open
    bool open, append;
} openfile_t;

typedef struct {
    fs_dir_t d;
    files_hold_t hold;
    bool open;
} opendir_t;

// Paths. Apart from the rest because a program's lie in PSRAM (native/run.h): nothing here says what may be done.
typedef struct {
    char cwd[OPENFILES_PATH];
    char path[OPENFILES_PATH], path2[OPENFILES_PATH], asked[OPENFILES_PATH];      // work, too large for the stack
} openfiles_paths_t;

typedef void openfiles_told_t(void *of, const char *path);     // openfiles_t's `changes`
typedef bool openfiles_busy_t(void *of, const char *path);     // ... and `busy`

// A file made with SOS_O_UNFINISHED. Its path only says where to look, the identity decides.
typedef struct {
    fs_id_t id;
    fs_card_t card;
    bool on;
} openfiles_mark_t;
typedef char openfiles_mark_path_t[OPENFILES_PATH];

// One program's. It must not move while anything is open (fs_file_t).
typedef struct {
    const fs_cred_t *who;
    openfiles_paths_t *paths;           // the caller's, as long as this is used
    openfile_t files[OPENFILES_FILES];
    opendir_t dirs[OPENFILES_DIRS];
    fs_err_t err;                       // of the call being served
    openfiles_told_t *changes;    // told before a call changes what is at `path`, or tries to; NULL: nobody
    openfiles_busy_t *busy;       // does somebody work in the directory `path` or below it, so that it can't go or move? NULL: never
    void *changes_of;                   // of both. These are the caller's to set after openfiles_begin(), and this:
    openfiles_mark_path_t *mark_paths;  // OPENFILES_MARKS of them, where such paths may lie. NULL: no SOS_O_UNFINISHED
    openfiles_mark_t marks[OPENFILES_MARKS];
    const char *left;                   // openfiles_close_one() with an error: the unfinished file that it couldn't remove, or NULL
} openfiles_t;

// A request as the runner writes it: numbers, and `len` bytes of data (a path, two, or a write's).
//
//   open      flags, mode              path         mkdir, chmod  mode         path
//   close, closedir  number                         rename    bytes of the first path    both
//   read      number, bytes                         write     number                      the bytes
//   lseek     number, whence, offset low, high; the new offset is the answer's data (int64_t)
//   fstat, readdir   number, bytes                  stat      bytes            path
//   access    SOS_R_OK...              path         unlink, rmdir, opendir     path
//   fsync     number                                utimens   seconds, nanoseconds        path
//   fsetattr  number, mode, seconds, nanoseconds
//   keep      0 or 1                   path         mkdir_stat    mode, bytes             path
//   rename_as bytes of the first path, SOS_RENAME_*   both
//   setattr_if   bytes of the path     the path, a sos_attr_if_t
typedef struct {
    uint32_t number;                    // SOS_CALL_*
    uint32_t arg[4];
    uint32_t len;
} openfiles_req_t;

typedef struct {
    int32_t value;                      // the call's answer, or -SOS_E*
    uint32_t len;                       // bytes of data that go with it
    fs_err_t err;                       // value < 0: the file layer's error for it, which says more than the
                                        // number (no card, a damaged one); FS_OK when it has none (a
                                        // number that isn't open, flags that aren't known)
    bool end;                           // a read that got all there is, without an error: a short one alone
                                        // may be a failure, which the next read says
} openfiles_ans_t;

// False when `cwd` is too long. `who` is kept, not copied: one of files.h's
// records, which change in place, so every call goes by the rights of that moment.
bool openfiles_begin(openfiles_t *c, openfiles_paths_t *paths, const fs_cred_t *who, const char *cwd);

// Serve a request. `req` is a copy of core 0's own; `data` is SOS_IO_MAX bytes, the request's and
// then the answer's. A read is cut to that; a write's `len` over it is refused, since its bytes
// can't be there: cutting a program's write is the runner's. False: not finished, call it again
// with the same request on a later pass (a write behind a gap). Dropping such a request needs
// nothing. What the layer does in one call can take longer than moving 4 KB, as for the shell's
// commands: the end of a directory that once held very many names, removing or emptying a large
// file on a full card (docs/design/ext4.md).
bool openfiles_serve(openfiles_t *c, const openfiles_req_t *req, uint8_t *data, openfiles_ans_t *ans);

// At the program's end: close one thing it left open, *err its close, then remove one unfinished file (`left`). False when
// nothing is left to do.
bool openfiles_close_one(openfiles_t *c, fs_err_t *err);

int32_t openfiles_errno(fs_err_t err);  // 0 for FS_OK, else SOS_E*

#endif
