// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SOS's one addition to FatFs's calls, made in lib/fatfs/source/ff.c (lib/fatfs/SOS-CHANGES.md).

#ifndef SOS_FFX_H
#define SOS_FFX_H

#include "ff.h"

// The directory seek (#1036). Moves an open directory to the entry at byte offset `ofs` (a
// multiple of 32, else FR_INVALID_PARAMETER) by its cluster chain, not by reading the entries
// before it. FR_INT_ERR: `ofs` is at or past the directory's last cluster; rewind the DIR
// (f_rewinddir()) before reading it again. The file layer's FatFs backend seeks a directory with it (src/fs/fs_fat.c,
// fs_dir_seek()), as Lua listings reopen a directory at their place (#1036).
FRESULT ffx_dir_seek(DIR *dp, DWORD ofs);

#endif
