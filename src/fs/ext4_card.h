// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's card as ext4 (docs/design/ext4.md §5.3 to §5.5): lwext4's block device
// over the card layer's volume (files/sdcard.h, sdcard_volume_*()), handed to the backend
// (fs/fs_ext4.h) with this board's format parameters, cache threshold, budget and write-grouping
// settings.
//
// The device covers the volume's first partition when sector 0 holds a partition table with one
// inside the volume (`sd format`'s, §5.6), else the whole volume. Every call's sectors must lie
// inside it, else EIO and a log line. The watchdog isn't fed here: the card's code feeds it from
// the layer through the calls that are long by nature (a recovery inside the mount, §5.5).

#ifndef SOS_FS_EXT4_CARD_H
#define SOS_FS_EXT4_CARD_H

#include <stdbool.h>

#include "core/config.h"
#include "fs/fs_backend.h"
#include "fs/fs_ext4.h"

// Attaches the device over the card the layer has open (before fs_mount()): reads
// sector 0 for the partition, and sets the cache threshold and the budget from core/memlimit.h.
// False with why when the volume can't be read.
bool ext4_card_attach(fs_why_t *why);

// `sd format` in the ext4 build (§5.6), on the card the layer has started for it (plain, or
// encrypted with its new key): writes the partition table (ext4_part_table()) and clears the
// partition's first 4 KB and the volume's last sector, then attaches the device over the
// partition, with the mount's cache threshold and budget. fs_format() then makes ext4 inside it,
// with one inode per `inode_kb` KB of the partition (`sd format inodes <KB>`, in
// EXT4_INODE_RATIO_MIN_KB to _MAX_KB), or ext4_format_default's ratio for 0.
// False with why when the card is too small (sd format refuses that before its question) or
// can't be written.
bool ext4_card_format_prepare(uint32_t inode_kb, fs_why_t *why);

// Write grouping's settings (docs/design/ext4.md §16, decisions 36 to 39 and 42). The block
// limit is the one default that differs by board: the changed blocks a group holds come out of
// lwext4's budget, 512 KB on the Plus 2 W and 64 KB on the Pico 2 W (core/memlimit.h).
// SOS_BOARD_PLUS2 is 0 or 1 on every firmware source; the host builds take the Pico 2 W's.
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
#define EXT4_CARD_GROUP_BLOCKS 16u
#else
#define EXT4_CARD_GROUP_BLOCKS 8u
#endif

// The backend's settings from the configuration's fields: an unset field (0) is this board's
// default. Pure, for the host tests and for `sd group`, which shows them.
static inline fs_ext4_group_t ext4_card_group(const sos_config_t *c) {
    return (fs_ext4_group_t){
        .mode = c->ext4_group_mode == CONFIG_EXT4_GROUP_OFF     ? FS_EXT4_GROUP_OFF
                : c->ext4_group_mode == CONFIG_EXT4_GROUP_CLOSE ? FS_EXT4_GROUP_CLOSE
                                                                : FS_EXT4_GROUP_SYNC,
        .kb = c->ext4_group_kb ? c->ext4_group_kb : FS_EXT4_GROUP_KB,
        .ms = c->ext4_group_ms ? c->ext4_group_ms : FS_EXT4_GROUP_MS,
        .blocks = c->ext4_group_blocks ? c->ext4_group_blocks : EXT4_CARD_GROUP_BLOCKS,
    };
}
_Static_assert(CONFIG_EXT4_GROUP_KB_MIN == FS_EXT4_GROUP_KB_MIN &&
               CONFIG_EXT4_GROUP_KB_MAX == FS_EXT4_GROUP_KB_MAX &&
               CONFIG_EXT4_GROUP_MS_MIN == FS_EXT4_GROUP_MS_MIN &&
               CONFIG_EXT4_GROUP_MS_MAX == FS_EXT4_GROUP_MS_MAX &&
               CONFIG_EXT4_GROUP_BLOCKS_MIN == FS_EXT4_GROUP_BLOCKS_MIN &&
               CONFIG_EXT4_GROUP_BLOCKS_MAX == FS_EXT4_GROUP_BLOCKS_MAX,
               "the configuration's ranges are the backend's");

// Gives the backend the configuration's settings: at each attach, and when `sd group` changes
// one (the backend reads them when a call joins, so no remount is needed).
void ext4_card_group_apply(const sos_config_t *c);

#endif
