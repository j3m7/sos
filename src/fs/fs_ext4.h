// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The file layer's lwext4 backend (docs/design/ext4.md §4.5, §5, §15; #1267). Callers use fs.h;
// what is here is for the card's code (attaching the device it opened) and the tests. No lwext4
// header: the device is a forward-declared struct.

#ifndef SOS_FS_FS_EXT4_H
#define SOS_FS_FS_EXT4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/ext4_format.h"
#include "fs/ext4_shape.h"
#include "fs/fs_backend.h"

struct ext4_blockdev;

extern const fs_backend_t fs_ext4_backend;

// What the backend mounts and formats, given by the card's code before fs_mount() or
// fs_format(): the block device over the card it opened, the parameters `sd format` makes a
// volume with (and the shape check accepts), the volume's size, and the shape check's reader.
// `random` fills a format's UUID and directory hash seed (NULL: fixed values, for tests); `now`
// is the clock in UTC seconds (NULL: 0). The device's read and write calls are wrapped so the
// backend can tell a card that failed (FS_IO) from damage lwext4 found (FS_CORRUPT).
typedef struct {
    struct ext4_blockdev *bd;
    const ext4_format_params_t *params;
    uint64_t bytes;
    ext4_shape_read_fn read;
    void *read_ctx;
    void (*random)(void *buf, size_t n);
    int64_t (*now)(void);
} fs_ext4_device_t;

// Copied; NULL lets go of the device (fs_mount() then fails with the no-card words). Call it
// while nothing is mounted.
void fs_ext4_attach(const fs_ext4_device_t *dev);

// Why the card is read-only until the next mount (decisions 32 and 34), for `sd info` and the
// log line the card's code writes (the layer never writes the log, §4.6).
typedef enum {
    FS_EXT4_WRITABLE,
    FS_EXT4_RO_WRITE_ERROR,             // a transaction failed partway, or the journal did
    FS_EXT4_RO_REFUSED_PARTWAY,         // the budget refused a later transaction of a call
    FS_EXT4_RO_DAMAGE,                  // damage found inside a call that writes
} fs_ext4_ro_t;
fs_ext4_ro_t fs_ext4_read_only(void);

// What the last mount found (`sd check`, design §7): a log in the journal that it replayed (the
// board reset or the card came out while writing), and, as read before lwext4 changed it, the
// superblock's
// error flag (set by Linux or a computer's check after damage; lwext4 keeps it as it finds it,
// lib/lwext4/SOS-CHANGES.md).
typedef struct {
    bool recovered;
    bool error_flag;
} fs_ext4_mount_info_t;
fs_ext4_mount_info_t fs_ext4_mount_info(void);

// Blocks of changes dropped unwritten while read-only, since the mount (kept after the unmount,
// until the next): the first time a read needs room in the cache while read-only, the whole
// cache goes, unwritten, and from then on it matches the card (decision 32). The card's code
// logs it when it moves from 0.
uint32_t fs_ext4_dropped(void);
bool fs_ext4_drained(void);             // the cache was emptied so (the log line's trigger)

// A removal step (decision 29): a file whose blocks reach past it is removed in the background,
// by fs_background(), which cuts this much from it each call. lwext4's truncation step too.
#define FS_EXT4_STEP (1024u * 1024u)

// fs_background()'s steps refused in a row since the last that went through (0 then): by the
// budget at a step's start (decision 33), or by the card. Each refusal doubles the calls let
// pass before the next try, up to 64. The card's code logs it once when it moves from 0.
uint32_t fs_ext4_removal_refused(void);

// The reserve the budget keeps for one transaction (decision 33): a transaction starts only
// while the bytes lwext4 holds plus this stay within the budget (ext4_mem.h). Measured over
// the host workload (tests/test_fs_ext4.c, `--reserve`); see the figure's comment there.
#define FS_EXT4_RESERVE (24u * 1024u)

// The longest path the backend takes, its terminator included: one longer is FS_NAMETOOLONG.
#define FS_EXT4_PATH_MAX 512

#endif
