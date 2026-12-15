// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The ext4 build's card (SOS_FS_EXT4; docs/design/ext4.md §5.3 to §5.5): lwext4's block device
// over the card layer's volume (files/sdcard.h, sdcard_volume_*()), handed to the backend
// (fs/fs_ext4.h) with this board's format parameters, cache threshold and budget.
//
// The device covers the volume's first partition when sector 0 holds a partition table with one
// inside the volume (`sd format`'s, §5.6), else the whole volume. Every call's sectors must lie
// inside it, else EIO and a log line. The watchdog isn't fed here: the card's code feeds it from
// the layer through the calls that are long by nature (a recovery inside the mount, §5.5).

#ifndef SOS_FS_EXT4_CARD_H
#define SOS_FS_EXT4_CARD_H

#include <stdbool.h>

#include "fs/fs_backend.h"

// Attaches the device over the card the layer has open (before fs_mount()): reads
// sector 0 for the partition, and sets the cache threshold and the budget from core/memlimit.h.
// False with why when the volume can't be read.
bool ext4_card_attach(fs_why_t *why);

// `sd format` in the ext4 build (§5.6), on the card the layer has started for it (plain, or
// encrypted with its new key): writes the partition table (ext4_part_table()) and clears the
// partition's first 4 KB and the volume's last sector, then attaches the device over the
// partition, with the mount's cache threshold and budget. fs_format() then makes ext4 inside it.
// False with why when the card is too small (sd format refuses that before its question) or
// can't be written.
bool ext4_card_format_prepare(fs_why_t *why);

#endif
