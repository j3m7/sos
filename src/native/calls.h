// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 0's side of a native program's file calls (docs/design/native.md §12.2, §12.3): the program's
// open files, and each request checked and served through the file layer with the starter's
// credential. The runner checked it before; nothing here relies on that. No pointer comes with a
// request. Pure but for the layer, tested on the host. Core 0 only.

#ifndef SOS_NATIVE_CALLS_H
#define SOS_NATIVE_CALLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"
#include "native/abi.h"

#define NATIVE_FILES 6                  // of the layer's 16, 12 of them for ordinary users
#define NATIVE_DIRS  2
#define NATIVE_GAP_MAX (1024u * 1024)   // the most a write may leave to fill behind it
#define NATIVE_PATH 512                 // a resolved path, as long as the card takes

typedef struct {
    fs_file_t f;
    int64_t pos;                        // the program's; never past what fits
    bool open, append;
} native_file_t;

typedef struct {
    fs_dir_t d;
    bool open;
} native_dir_t;

// One program's. It must not move while anything is open (fs_file_t).
typedef struct {
    fs_cred_t who;
    char cwd[NATIVE_PATH];
    native_file_t files[NATIVE_FILES];
    native_dir_t dirs[NATIVE_DIRS];
    char path[NATIVE_PATH], path2[NATIVE_PATH];     // work, too large for the stack
} native_calls_t;

// A request as the runner writes it: numbers, and `len` bytes of data (a path, two, or a write's).
//
//   open      flags, mode              path         mkdir, chmod  mode         path
//   close, closedir  number                         rename    bytes of the first path    both
//   read      number, bytes                         write     number                      the bytes
//   lseek     number, whence, offset low, high; the new offset is the answer's data (int64_t)
//   fstat, readdir   number, bytes                  stat      bytes            path
//   access    SOS_R_OK...              path         unlink, rmdir, opendir     path
typedef struct {
    uint32_t number;                    // SOS_CALL_*
    uint32_t arg[4];
    uint32_t len;
} native_req_t;

typedef struct {
    int32_t value;                      // the call's answer, or -SOS_E*
    uint32_t len;                       // bytes of data that go with it
} native_ans_t;

// False when `cwd` is too long. `who` is copied.
bool native_calls_begin(native_calls_t *c, const fs_cred_t *who, const char *cwd);

// Serve a request. `req` is a copy of core 0's own; `data` is SOS_IO_MAX bytes, the request's and
// then the answer's. A read is cut to that; a write's `len` over it is refused, since its bytes
// can't be there: cutting a program's write is the runner's. False: not finished, call it again
// with the same request on a later pass (a write behind a gap). Dropping such a request needs
// nothing. What the layer does in one call can take longer than moving 4 KB, as for the shell's
// commands: the end of a directory that once held very many names, removing or emptying a large
// file on a full card (docs/design/ext4.md).
bool native_calls_serve(native_calls_t *c, const native_req_t *req, uint8_t *data,
                        native_ans_t *ans);

// Close one thing the program left open, *err its close. False when nothing was open.
bool native_calls_close_one(native_calls_t *c, fs_err_t *err);

int32_t native_errno(fs_err_t err);     // 0 for FS_OK, else SOS_E*

#endif
