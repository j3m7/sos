// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The ext4 build's card (fs/ext4_card.h).

#include "fs/ext4_card.h"

#include <errno.h>
#include <string.h>
#include <time.h>

#include "pico.h"
#include "pico/rand.h"

#include <ext4_blockdev.h>
#include <ext4_errno.h>

#include "core/log.h"
#include "core/memlimit.h"
#include "core/wdog.h"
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
    log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "ext4: sectors %llu+%lu outside the partition",
            (unsigned long long)blk, (unsigned long)cnt);
    return false;
}

// A recovery inside the mount, and a format, are one long call: every block is progress.
static void fed(void) {
    if (get_core_num() == 0)
        wdog_feed();
}

static int bd_bread(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt) {
    (void)bd;
    fed();
    if (!inside(blk, cnt))
        return EIO;
    return sdcard_volume_read(blk, cnt, buf) ? EOK : EIO;
}

static int bd_bwrite(struct ext4_blockdev *bd, const void *buf, uint64_t blk, uint32_t cnt) {
    (void)bd;
    fed();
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

static int64_t now(void) {
    return (int64_t)time(NULL);
}

static uint32_t le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

bool ext4_card_attach(fs_why_t *why) {
    uint64_t volume = sdcard_volume_sectors();
    if (!volume) {
        *why = (fs_why_t){ fs_ext4_backend.no_card.words, fs_ext4_backend.no_card.code };
        return false;
    }
    if (!sdcard_volume_read(0, 1, ph_buf)) {
        *why = (fs_why_t){ "the card's first sector can't be read", EIO };
        return false;
    }
    part.start = 0;
    part.count = volume;
    const uint8_t *e = ph_buf + 446;
    if (ph_buf[510] == 0x55 && ph_buf[511] == 0xAA && e[4] != 0) {
        uint64_t s = le32(e + 8), n = le32(e + 12);
        if (s > 0 && n > 0 && s < volume && n <= volume - s) {
            part.start = s;
            part.count = n;
        }
    }
    iface.ph_bcnt = part.start + part.count;
    bdev.part_offset = part.start * SECTOR;
    bdev.part_size = part.count * SECTOR;
    ext4_cache_blocks = memlimit_get(MEMLIMIT_EXT4_CACHE);
    ext4_mem_set_budget(memlimit_get(MEMLIMIT_EXT4_BUDGET));
    fs_ext4_device_t d = {
        .bd = &bdev,
        .params = &ext4_format_default,
        .bytes = part.count * SECTOR,
        .read = shape_read,
        .read_ctx = NULL,
        .random = random_fill,
        .now = now,
    };
    fs_ext4_attach(&d);
    return true;
}
