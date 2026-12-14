// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Inside the FatFs backend only: what fs_fat.c and fs_fat_vol.c share. FatFs's types are here,
// so nothing outside src/fs includes this.

#ifndef SOS_FS_FS_FAT_INT_H
#define SOS_FS_FS_FAT_INT_H

#include <stdbool.h>
#include <stddef.h>

#include "ff.h"
#include "fs/fs.h"
#include "fs/fs_vol.h"

// FRESULT to fs_err_t (fs_fat.c, ext4.md §4.2).
fs_err_t fs_fat_map(FRESULT fr);

// The volume (fs_fat_vol.c): the backend table's mount, unmount, format, volume and card_event.
fs_mount_t fs_fat_mount(fs_why_t *why, const char **kind, const char **refusal);
void fs_fat_unmount(void);
fs_err_t fs_fat_format(void *work, size_t work_len, fs_why_t *why);
fs_err_t fs_fat_volume(fs_volume_t *v, unsigned flags, fs_why_t *why);
void fs_fat_card_event(fs_card_event_t e);

#endif
