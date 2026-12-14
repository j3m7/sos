// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "fs/fat/cardfs.h"

#include <string.h>

bool cardfs_usable(BYTE fs_type) {
    return fs_type == FS_EXFAT;
}

const char *cardfs_name(BYTE fs_type) {
    switch (fs_type) {
    case FS_FAT12: return "FAT12";
    case FS_FAT16: return "FAT16";
    case FS_FAT32: return "FAT32";
    case FS_EXFAT: return "exFAT";
    default:       return "?";
    }
}

void cardfs_mkfs_parm(MKFS_PARM *opt) {
    memset(opt, 0, sizeof(*opt));
    opt->fmt = FM_EXFAT;
    opt->n_fat = 1;
    opt->align = CARDFS_ALIGN_SECTORS;
}
