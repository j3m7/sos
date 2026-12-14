// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SOS's own results carried in FatFs's FRESULT (#674), for code that keeps a FatFs result and
// words it later (files_error(), mail's fr_text()).
//
// FatFs's f_write() returns FR_OK with fewer bytes written when the card is full; SOS used to turn
// that into FR_DENIED, which FatFs also gives for a read-only entry, a directory that isn't empty
// and a directory that can't take another entry, so the message had to name every cause.
// FILES_FULL says it: the card is full. Header only: FatFs-only modules (mail, stage.c) use it
// without the file commands.

#ifndef SOS_FILES_FRESULT_H
#define SOS_FILES_FRESULT_H

#include "ff.h"

// A value of FRESULT's own, so every variable and function that carries a result keeps its type
// (a value outside the enum would be a cast the static analyzer rightly refuses): FatFs gives
// FR_MKFS_ABORTED only from f_mkfs(), which `sd format` alone calls and words itself
// (FRESULT_str()), never through files_error().
#define FILES_FULL FR_MKFS_ABORTED  // a write came up short: the card is full
// A log file's reader whose file was rotated (fs/fat/logreaders.c). FR_TIMEOUT comes only with
// FF_FS_REENTRANT, which is off.
#if defined(FF_FS_REENTRANT) && FF_FS_REENTRANT
#error "FILES_ROTATED reuses FR_TIMEOUT, which FatFs gives with FF_FS_REENTRANT"
#endif
#define FILES_ROTATED FR_TIMEOUT    // the log file was rotated under its reader: open it again

#endif
