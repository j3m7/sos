// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The ext4 build's card (fs/ext4_card.h).

#include "fs/ext4_card.h"

#include <errno.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/rand.h"
#include "pico/time.h"

#include <ext4_blockdev.h>
#include <ext4_errno.h>

#include "core/heaptag.h"
#include "core/log.h"
#include "core/memlimit.h"
#include "files/sdcard.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/fs_ext4.h"

#define SECTOR 512u

// lwext4's cache threshold, read at mount and format (config/lwext4/generated/ext4_config.h).
unsigned ext4_cache_blocks = MEMLIMIT_EXT4_CACHE_DEFAULT;

static struct {
    uint64_t start, count;              // the partition, in sectors of the volume
} part;

static uint8_t ph_buf[SECTOR];          // lwext4's physical-block buffer; sector 0 at attach

static int bd_open(struct ext4_blockdev *bd) {
    (void)bd;
    return EOK;
}

static int bd_close(struct ext4_blockdev *bd) {
    (void)bd;
    return sdcard_volume_sync() ? EOK : EIO;
}

static bool inside(uint64_t blk, uint32_t cnt) {
    if (cnt && blk >= part.start && blk - part.start <= part.count &&
        cnt <= part.count - (blk - part.start))
        return true;
    // Not from core 1 (`sd format`'s card job reaches the volume there): log_msg() is core 0's.
    if (get_core_num() == 0)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "ext4: sectors %llu+%lu outside the partition",
                (unsigned long long)blk, (unsigned long)cnt);
    return false;
}

static int bd_bread(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt) {
    (void)bd;
    if (!inside(blk, cnt))
        return EIO;
    return sdcard_volume_read(blk, cnt, buf) ? EOK : EIO;
}

static int bd_bwrite(struct ext4_blockdev *bd, const void *buf, uint64_t blk, uint32_t cnt) {
    (void)bd;
    if (!inside(blk, cnt))
        return EIO;
    return sdcard_volume_write(blk, cnt, buf) ? EOK : EIO;
}

static struct ext4_blockdev_iface iface = {
    .open = bd_open,
    .bread = bd_bread,
    .bwrite = bd_bwrite,
    .close = bd_close,
    .ph_bsize = SECTOR,
    .ph_bbuf = ph_buf,
};

static struct ext4_blockdev bdev = {.bdif = &iface};

// The shape check's reader (fs/ext4_shape.h): bytes from the partition's start.
static bool shape_read(void *ctx, uint64_t off, void *buf, size_t len) {
    (void)ctx;
    uint8_t *out = buf;
    while (len) {
        uint64_t lba = off / SECTOR;
        size_t at = (size_t)(off % SECTOR), n = SECTOR - at < len ? SECTOR - at : len;
        ext4_block_forget(&bdev);               // ph_buf is filled past lwext4
        if (bd_bread(&bdev, ph_buf, part.start + lba, 1) != EOK)
            return false;
        memcpy(out, ph_buf + at, n);
        out += n;
        off += n;
        len -= n;
    }
    return true;
}

// A format's UUID and directory hash seed (decision §12, patch 5).
static void random_fill(void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        uint64_t v = get_rand_64();
        size_t k = n < sizeof v ? n : sizeof v;
        memcpy(p, &v, k);
        p += k;
        n -= k;
    }
}

// A group's age clock: milliseconds since boot, wrapping after 49 days (the backend takes
// differences).
static uint32_t ticks_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

void ext4_card_group_apply(const sos_config_t *c) {
    fs_ext4_group_t g = ext4_card_group(c);
    fs_ext4_group_set(&g);
}

// The parameters the attached device formats with. ext4_card_format_prepare() sets them for
// each format: ext4_format_default, with the inode ratio `sd format` was given. They stay so
// until the next format, which is the only reader of the ratio: the mount's shape check reads
// only the block size and journal, so a card of any ratio mounts.
static ext4_format_params_t params;

bool ext4_card_attach(fs_why_t *why) {
    uint64_t volume = sdcard_volume_sectors();
    if (!volume) {
        *why = (fs_why_t){ fs_ext4_backend.no_card.words, fs_ext4_backend.no_card.code };
        return false;
    }
    ext4_block_forget(&bdev);               // ph_buf is filled past lwext4
    if (!sdcard_volume_read(0, 1, ph_buf)) {
        *why = (fs_why_t){ "the card's first sector can't be read", EIO };
        return false;
    }
    ext4_part_find(ph_buf, volume, &part.start, &part.count);
    iface.ph_bcnt = part.start + part.count;
    bdev.part_offset = part.start * SECTOR;
    bdev.part_size = part.count * SECTOR;
    if (!params.block_size)                 // the first attach: no format has set a ratio
        params = ext4_format_default;
    bool psram = heap_pool_ready(HEAP_POOL_PSRAM);
    ext4_cache_blocks = memlimit_for(MEMLIMIT_EXT4_CACHE, psram);
    ext4_mem_set_budget(memlimit_for(MEMLIMIT_EXT4_BUDGET, psram));
    fs_ext4_device_t d = {
        .bd = &bdev,
        .params = &params,
        .bytes = part.count * SECTOR,
        .read = shape_read,
        .read_ctx = NULL,
        .random = random_fill,
        .now = fs_now,
        .ticks_ms = ticks_ms,
        .flush = sdcard_volume_sync,
    };
    fs_ext4_attach(&d);
    return true;
}

bool ext4_card_format_prepare(uint32_t inode_kb, fs_why_t *why) {
    params = ext4_format_default;
    if (inode_kb)
        params.bytes_per_inode = inode_kb << 10;
    uint64_t volume = sdcard_volume_sectors(), start, count;
    if (!volume) {
        *why = (fs_why_t){ fs_ext4_backend.no_card.words, fs_ext4_backend.no_card.code };
        return false;
    }
    uint32_t disk_id;
    random_fill(&disk_id, sizeof disk_id);
    ext4_block_forget(&bdev);               // ph_buf is filled, and the card written, past lwext4
    if (!ext4_part_table(ph_buf, volume, disk_id, &start, &count)) {
        // sd format refused a card too small before its question; the volume's size is 32 bits.
        *why = (fs_why_t){ "the card is too small", EINVAL };
        return false;
    }
    if (!sdcard_volume_write(0, 1, ph_buf)) {
        *why = (fs_why_t){ "the partition table can't be written", EIO };
        return false;
    }
    // The partition's first 4 KB: whatever another file system left before ext4's superblock
    // (an exFAT boot sector) goes, so nothing reads the volume as both.
    // The volume's last sector too: a computer's backup GPT header there would have tools
    // see a second table.
    memset(ph_buf, 0, sizeof ph_buf);
    for (uint64_t i = 0; i < 8; i++)
        if (!sdcard_volume_write(start + i, 1, ph_buf)) {
            *why = (fs_why_t){ "the partition's start can't be written", EIO };
            return false;
        }
    if (!sdcard_volume_write(volume - 1, 1, ph_buf)) {
        *why = (fs_why_t){ "the partition's end can't be written", EIO };
        return false;
    }
    // Reads the table back, as a mount will, and sets the cache threshold and the budget: the
    // format runs within the mount's budget (ext4_mkfs() holds the cache, a superblock and a
    // block: it doesn't grow with the card), so a runaway fails with FS_NOMEM.
    return ext4_card_attach(why);
}
