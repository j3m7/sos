// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwext4 on the board's card (fs/ext4_board.h).

#include "fs/ext4_board.h"

#include <stdio.h>
#include <string.h>

#include "pico/time.h"

#include <ext4_bcache.h>
#include <ext4_blockdev.h>
#include <ext4_debug.h>
#include <ext4_errno.h>

#include "core/fault.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/wdog.h"
#include "files/sdcard.h"
#include "fs/ext4_mem.h"

#define SECTOR      512u
#define BOUNCE      4096u               // the SRAM buffer for PSRAM buffers (ext4.md §5.3)

// --- lwext4's asserts ---------------------------------------------------------------------------

// A failed assert is a bug or damage lwext4 didn't expect: the fatal path, which records it and
// resets (ext4.md §5.2, 1). The card's state is whatever reached it; the journal replays at the
// next mount.
void ext4_assert_failed(const char *file, int line) {
    sos_panic("lwext4: assert failed at %s:%d", file, line);
}

// --- the allocator's backend (fs/ext4_mem.h) ----------------------------------------------------

static bool big_in_sram;

void ext4_board_big_in_sram(bool sram) {
    big_in_sram = sram;
}

void *ext4_mem_raw_alloc(size_t n, bool big) {
    // Big blocks are the cache's and the journal's block buffers: no keys (ext4.md §5.4).
    return heap_alloc_in(HEAP_FILES, big && !big_in_sram ? HEAP_BULK : HEAP_FAST, n);
}

void ext4_mem_raw_free(void *p) {
    heap_release(HEAP_FILES, p);
}

// --- the block device ---------------------------------------------------------------------------

static struct {
    bool open;
    uint64_t volume;                    // the layer's sectors
    uint64_t start, count;              // the partition, in sectors of the volume
    uint8_t *bounce;                    // BOUNCE bytes of SRAM
    ext4_board_io_t io;
} dev;

static uint8_t ph_buf[SECTOR];

static int bd_open(struct ext4_blockdev *bd) {
    (void)bd;
    return dev.open ? EOK : EIO;
}

static int bd_close(struct ext4_blockdev *bd) {
    (void)bd;
    return sdcard_ext4_test_sync() ? EOK : EIO;
}

static bool inside(uint64_t blk, uint32_t cnt) {
    if (cnt && blk >= dev.start && blk - dev.start <= dev.count &&
        cnt <= dev.count - (blk - dev.start))
        return true;
    dev.io.refused++;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "ext4: sectors %llu+%lu outside the partition",
            (unsigned long long)blk, (unsigned long)cnt);
    return false;
}

static bool in_psram(const void *p) {
    return heap_pool_ready(HEAP_POOL_PSRAM) && heap_pool_of(p) == HEAP_POOL_PSRAM;
}

static int bd_bread(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt) {
    (void)bd;
    wdog_feed();
    if (!inside(blk, cnt))
        return EIO;
    uint64_t t0 = time_us_64();
    bool ok = true;
    if (!in_psram(buf)) {
        ok = sdcard_ext4_test_read(blk, cnt, buf);
    } else {
        dev.io.bounced++;
        uint8_t *out = buf;
        for (uint32_t done = 0; ok && done < cnt;) {
            uint32_t n = cnt - done < BOUNCE / SECTOR ? cnt - done : BOUNCE / SECTOR;
            ok = sdcard_ext4_test_read(blk + done, n, dev.bounce);
            if (ok)
                memcpy(out + (size_t)done * SECTOR, dev.bounce, (size_t)n * SECTOR);
            done += n;
        }
    }
    uint32_t us = (uint32_t)(time_us_64() - t0);
    dev.io.reads++;
    dev.io.read_sectors += cnt;
    dev.io.read_us += us;
    if (us > dev.io.longest_read_us)
        dev.io.longest_read_us = us;
    if (!ok)
        dev.io.failed++;
    return ok ? EOK : EIO;
}

static int bd_bwrite(struct ext4_blockdev *bd, const void *buf, uint64_t blk, uint32_t cnt) {
    (void)bd;
    wdog_feed();
    if (!inside(blk, cnt))
        return EIO;
    uint64_t t0 = time_us_64();
    bool ok = true;
    if (!in_psram(buf)) {
        ok = sdcard_ext4_test_write(blk, cnt, buf);
    } else {
        dev.io.bounced++;
        const uint8_t *in = buf;
        for (uint32_t done = 0; ok && done < cnt;) {
            uint32_t n = cnt - done < BOUNCE / SECTOR ? cnt - done : BOUNCE / SECTOR;
            memcpy(dev.bounce, in + (size_t)done * SECTOR, (size_t)n * SECTOR);
            ok = sdcard_ext4_test_write(blk + done, n, dev.bounce);
            done += n;
        }
    }
    uint32_t us = (uint32_t)(time_us_64() - t0);
    dev.io.writes++;
    dev.io.write_sectors += cnt;
    dev.io.write_us += us;
    if (us > dev.io.longest_write_us)
        dev.io.longest_write_us = us;
    if (!ok)
        dev.io.failed++;
    return ok ? EOK : EIO;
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

static uint32_t le32(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

struct ext4_blockdev *ext4_board_open(char *why, size_t why_len) {
    if (dev.open) {
        snprintf(why, why_len, "already open");
        return NULL;
    }
    memset(&dev.io, 0, sizeof dev.io);
    // DMA target: the card's sectors (psram.md §3.2)
    dev.bounce = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, BOUNCE);
    if (!dev.bounce) {
        snprintf(why, why_len, "no memory");
        return NULL;
    }
    if (!sdcard_ext4_test_begin(&dev.volume, why, why_len)) {
        heap_release(HEAP_FILES, dev.bounce);
        dev.bounce = NULL;
        return NULL;
    }
    dev.open = true;
    // The first partition, if sector 0 holds a table with one inside the volume (sd format's
    // own, ext4.md §5.6); else the whole volume.
    dev.start = 0;
    dev.count = dev.volume;
    if (!sdcard_ext4_test_read(0, 1, dev.bounce)) {
        snprintf(why, why_len, "sector 0 can't be read");
        ext4_board_close();
        return NULL;
    }
    const uint8_t *e = dev.bounce + 446;
    if (dev.bounce[510] == 0x55 && dev.bounce[511] == 0xAA && e[4] != 0) {
        uint64_t s = le32(e + 8), n = le32(e + 12);
        if (s > 0 && n > 0 && s < dev.volume && n <= dev.volume - s) {
            dev.start = s;
            dev.count = n;
        }
    }
    iface.ph_bcnt = dev.start + dev.count;
    bdev.part_offset = dev.start * SECTOR;
    bdev.part_size = dev.count * SECTOR;
    return &bdev;
}

void ext4_board_close(void) {
    if (!dev.open)
        return;
    sdcard_ext4_test_end();
    dev.open = false;
    heap_release(HEAP_FILES, dev.bounce);
    dev.bounce = NULL;
}

uint64_t ext4_board_bytes(void) {
    return dev.count * SECTOR;
}

bool ext4_board_limit(uint64_t bytes) {
    if (!dev.open || bytes % 4096 || bytes < (64u << 20) || bytes / SECTOR > dev.count)
        return false;
    dev.count = bytes / SECTOR;
    iface.ph_bcnt = dev.start + dev.count;
    bdev.part_size = dev.count * SECTOR;
    return true;
}

uint64_t ext4_board_start(void) {
    return dev.start;
}

void ext4_board_io(ext4_board_io_t *out) {
    *out = dev.io;
}

void ext4_board_io_reset(void) {
    memset(&dev.io, 0, sizeof dev.io);
}

uint32_t ext4_board_cache_high(struct ext4_blockdev *bd) {
    return bd && bd->bc ? bd->bc->max_ref_blocks : 0;
}
