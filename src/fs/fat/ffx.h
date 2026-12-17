// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The few ff.c internals SOS's FatFs glue uses, exported by SOS's changes to lib/fatfs/source/ff.c
// (lib/fatfs/SOS-CHANGES.md) as thin wrappers around its static functions (built when
// SOS_HAVE_DIRTABLE or SOS_HAVE_FSOPS is set): fs/fat/dirtable_ff.c and fs/fat/fsops_ff.c.

#ifndef SOS_FFX_H
#define SOS_FFX_H

#include "ff.h"

FRESULT ffx_dir_sdi(DIR *dp, DWORD ofs);
FRESULT ffx_dir_next(DIR *dp, int stretch);
FRESULT ffx_dir_read_file(DIR *dp);          // DIR_READ_FILE()
FRESULT ffx_move_window(FATFS *fs, LBA_t sect);
WORD ffx_xname_sum(const WCHAR *name);
DWORD ffx_get_fat(FFOBJID *obj, DWORD clst);
// The removal trace's change, SOS_HAVE_FSOPS only: load_obj_xdir(), an open object's entry set into
// fs->dirbuf.
FRESULT ffx_load_obj_xdir(DIR *dp, const FFOBJID *obj);

// The directory seek (#1036), always built (not behind an option): a public call, unlike the
// wrappers above. Moves an open directory to the entry at byte offset `ofs` (a multiple of 32, else
// FR_INVALID_PARAMETER) by its cluster chain, not by reading the entries before it. FR_INT_ERR:
// `ofs` is at or past the directory's last cluster; rewind the DIR (f_rewinddir()) before reading
// it again. The file layer's FatFs backend seeks a directory with it (src/fs/fs_fat.c,
// fs_dir_seek()), as Lua listings reopen a directory at their place (#1036).
FRESULT ffx_dir_seek(DIR *dp, DWORD ofs);

#endif
