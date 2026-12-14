// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's FatFs backend (docs/design/ext4.md §4.5; src/fs/README.md): SOS's exFAT card
// through FatFs, until phase 4 deletes it. The firmware gives it to fs_init() at start.

#ifndef SOS_FS_FS_FAT_H
#define SOS_FS_FS_FAT_H

#include "fs/fs_backend.h"

extern const fs_backend_t fs_fat_backend;

// The backend's name_fold (fs_name_fold()): FatFs's own up-case conversion, ff_wtoupper(), for a
// code point in the Basic Multilingual Plane (FatFs folds UTF-16 units; a surrogate has no case),
// one above it as itself. In a file of its own (fs_fat_fold.c), so that a host test of a caller
// that folds names but reads no card links it with FatFs's ffunicode.c alone.
uint32_t fs_fat_name_fold(uint32_t c);

#endif
