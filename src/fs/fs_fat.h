// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's FatFs backend (docs/design/ext4.md §4.5; src/fs/README.md): SOS's exFAT card
// through FatFs, until phase 4 deletes it. The firmware gives it to fs_init() at start.

#ifndef SOS_FS_FS_FAT_H
#define SOS_FS_FS_FAT_H

#include "fs/fs_backend.h"

extern const fs_backend_t fs_fat_backend;

#endif
