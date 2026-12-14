// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Why FatFs said FR_DENIED (#674, #357 §5): one code for several causes, told apart by a look
// at the path after the call failed, and turned into an fs_err_t. Shared by the file layer's FatFs
// backend (fs_fat.c) and the host tests' backend over their FatFs stand-ins
// (tests/fs_stub_backend.c), which can't link fs_fat.c; inline for that, until the stand-ins go.
// Core 0, the card mounted.

#ifndef SOS_FS_FS_FAT_DENIED_H
#define SOS_FS_FS_FAT_DENIED_H

#include <stdbool.h>
#include <string.h>

#include "ff.h"

typedef enum {
    FS_FAT_DENIED_READONLY,             // the entry is read-only
    FS_FAT_DENIED_NOTEMPTY,             // a directory to remove still has entries
    FS_FAT_DENIED_ISDIR,                // a file was to be made or written: a directory is there
    FS_FAT_DENIED_NOROOM,               // the card is full, or the directory can't take an entry
    FS_FAT_DENIED_UNKNOWN,              // a removal, and the entry isn't there to look at
} fs_fat_denied_t;

// The cause of an FR_DENIED that a call gave for `path`: `removing` for f_unlink(path); else a
// call that makes or writes path (f_open() to write, f_mkdir(), f_rename() onto it). One f_stat(),
// never a count of free space: the two causes of NOROOM both read as a full card in the layer
// (docs/design/ext4.md §12, 16).
static inline fs_fat_denied_t fs_fat_denied(bool removing, const char *path) {
    FILINFO fi;
    bool there = strcmp(path, "/") && f_stat(path, &fi) == FR_OK;
    if (removing) {                     // f_unlink(): read-only first, as FatFs checks
        if (there && (fi.fattrib & AM_RDO))
            return FS_FAT_DENIED_READONLY;
        if (there && (fi.fattrib & AM_DIR))
            return FS_FAT_DENIED_NOTEMPTY;
        return FS_FAT_DENIED_UNKNOWN;
    }
    if (there && (fi.fattrib & AM_DIR))
        return FS_FAT_DENIED_ISDIR;
    if (there && (fi.fattrib & AM_RDO))
        return FS_FAT_DENIED_READONLY;
    return FS_FAT_DENIED_NOROOM;
}

#endif
