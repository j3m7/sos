// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SOS's own results carried in FatFs's FRESULT (#674), inside the FatFs backend: the log
// readers' wraps (logreaders.c) return one from a FatFs call, and fs_fat.c maps both to the
// layer's codes (FILES_FULL to FS_NOSPC, FILES_ROTATED to FS_REVOKED).
//
// FatFs's f_write() returns FR_OK with fewer bytes written when the card is full: FILES_FULL
// carries that as a result of its own.

#ifndef SOS_FS_FAT_FRESULT_H
#define SOS_FS_FAT_FRESULT_H

#include "ff.h"

// A value of FRESULT's own, so every variable and function that carries a result keeps its type
// (a value outside the enum would be a cast the static analyzer rightly refuses): FatFs gives
// FR_MKFS_ABORTED only from f_mkfs(), which the backend's fs_format() (fs_fat_vol.c) alone
// calls and words itself (FRESULT_str()).
#define FILES_FULL FR_MKFS_ABORTED  // a write came up short: the card is full
// A log file's reader whose file was rotated (fs/fat/logreaders.c). FR_TIMEOUT comes only with
// FF_FS_REENTRANT, which is off.
#if defined(FF_FS_REENTRANT) && FF_FS_REENTRANT
#error "FILES_ROTATED reuses FR_TIMEOUT, which FatFs gives with FF_FS_REENTRANT"
#endif
#define FILES_ROTATED FR_TIMEOUT    // the log file was rotated under its reader: open it again

#endif
