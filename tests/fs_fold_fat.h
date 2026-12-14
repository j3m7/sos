// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer with only the FatFs backend's case fold (fs_fat_name_fold()), for a host test or
// fuzzer of code that compares names as the card does but reads no card (mail_folder_same()):
// fs_name_fold() then answers as in the firmware. Link FS_LAYER_SRC, src/fs/fs_fat_fold.c and
// FatFs's ffunicode.c (fatfs_host has it). Deleted with the folding in phase 4 (ext4.md §6).

#ifndef SOS_TESTS_FS_FOLD_FAT_H
#define SOS_TESTS_FS_FOLD_FAT_H

#include "fs/fs_fat.h"

static fs_card_t fs_fold_fat_card(void) {
    return 0;                           // fs_init() asks; nothing else here is called
}

static inline void fs_fold_fat_init(void) {
    static const fs_backend_t fold_only = {.card_id = fs_fold_fat_card,
                                           .name_fold = fs_fat_name_fold};
    fs_init(&fold_only);
}

#endif
