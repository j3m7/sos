// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Which card file systems SOS uses, and how `sd format` makes one (docs/design/exfat-only.md):
// exFAT only. FatFs mounts FAT12/16/32 as well (no setting removes them), so the refusal is
// SOS's own, in mount() (src/files/sdcard.c) after f_mount() and before anything is written.
// Kept apart from sdcard.c so the host tests can run the rule over real FatFs images.

#ifndef SOS_CARDFS_H
#define SOS_CARDFS_H

#include <stdbool.h>

#include "ff.h"

// The refusal, for mount(), `sd info` and `sd check` alike (design §7, 3); `%s` is
// cardfs_name() of the card's format.
#define CARDFS_REFUSED_FMT "sd: the card is %s; SOS uses exFAT cards only: 'sd format' on the " \
                           "console erases and formats it, or format it as exFAT on a computer"

// Does SOS use a volume FatFs mounted as `fs_type` (FATFS.fs_type: FS_FAT12 ... FS_EXFAT)?
bool cardfs_usable(BYTE fs_type);

// "FAT12", "FAT16", "FAT32", "exFAT", or "?": names a refused card too.
const char *cardfs_name(BYTE fs_type);

// `sd format`'s f_mkfs() parameters: exFAT, one FAT, aligned to 4 MB (a multiple of the card's
// allocation unit). No FM_SFD: f_mkfs writes a partition table with one partition over the card.
#define CARDFS_ALIGN_SECTORS 8192
void cardfs_mkfs_parm(MKFS_PARM *opt);

#endif
