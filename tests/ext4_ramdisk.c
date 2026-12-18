// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The in-memory block device for lwext4's host tests (ext4_ramdisk.h).

#define _GNU_SOURCE
#include "ext4_ramdisk.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ext4_errno.h>

#include "fs/ext4_mem.h"

// The tests' backend for src/fs/ext4_mem.c: the C library's heap, with a failure on request.
uint64_t ramdisk_allocs;
uint64_t ramdisk_alloc_fail_at, ramdisk_alloc_fail_also;

void *ext4_mem_raw_alloc(size_t n, bool big)
{
    (void)big;
    if (++ramdisk_allocs == ramdisk_alloc_fail_at || ramdisk_allocs == ramdisk_alloc_fail_also)
        return NULL;
    return malloc(n);
}

void ext4_mem_raw_free(void *p)
{
    free(p);
}

// As a board without PSRAM (0, the default): every big block would land in SRAM, unless a test
// gives the pool's free bytes.
size_t ramdisk_pool_free;

size_t ext4_mem_raw_sram(size_t big, size_t pool_taken)
{
    size_t avail = ramdisk_pool_free > pool_taken ? ramdisk_pool_free - pool_taken : 0;
    return big > avail ? big - avail : 0;
}

static ramdisk_t *of(struct ext4_blockdev *bd)
{
    return bd->bdif->p_user;
}

static int rd_open(struct ext4_blockdev *bd)
{
    (void)bd;
    return EOK;
}

static int rd_close(struct ext4_blockdev *bd)
{
    (void)bd;
    return EOK;
}

static bool in_range(const ramdisk_t *rd, uint64_t blk, uint32_t cnt)
{
    return blk <= rd->bytes / 512 && cnt <= rd->bytes / 512 - blk;
}

static int rd_bread(struct ext4_blockdev *bd, void *buf, uint64_t blk, uint32_t cnt)
{
    ramdisk_t *rd = of(bd);
    rd->reads++;
    if (!in_range(rd, blk, cnt))
        return EIO;
    memcpy(buf, rd->image + blk * 512, (size_t)cnt * 512);
    return EOK;
}

static int rd_bwrite(struct ext4_blockdev *bd, const void *buf, uint64_t blk, uint32_t cnt)
{
    ramdisk_t *rd = of(bd);
    rd->writes++;
    if (!in_range(rd, blk, cnt))
        return EIO;
    if (rd->fail_write_from && rd->writes >= rd->fail_write_from &&
        rd->writes - rd->fail_write_from < rd->fail_write_count)
        return EIO;
    if (rd->on_write)
        rd->on_write(rd->on_write_ctx, blk, cnt, buf);
    memcpy(rd->image + blk * 512, buf, (size_t)cnt * 512);
    return EOK;
}

void ramdisk_wrap(ramdisk_t *rd, uint8_t *image, uint64_t bytes)
{
    memset(rd, 0, sizeof *rd);
    rd->image = image;
    rd->bytes = bytes;
    rd->iface = (struct ext4_blockdev_iface){
        .open = rd_open,
        .bread = rd_bread,
        .bwrite = rd_bwrite,
        .close = rd_close,
        .ph_bsize = 512,
        .ph_bcnt = bytes / 512,
        .ph_bbuf = rd->ph_buf,
        .p_user = rd,
    };
    rd->bd.bdif = &rd->iface;
    rd->bd.part_offset = 0;
    rd->bd.part_size = bytes;
}

bool ramdisk_open(ramdisk_t *rd, uint64_t bytes)
{
    uint8_t *image = calloc(1, (size_t)bytes);
    if (!image)
        return false;
    ramdisk_wrap(rd, image, bytes);
    return true;
}

void ramdisk_close(ramdisk_t *rd)
{
    free(rd->image);
    rd->image = NULL;
}

bool ramdisk_have_e2fsck(void)
{
    return system("e2fsck -V >/dev/null 2>&1") == 0;
}

// The image to a sparse file: only the 4 KB pieces that aren't all zero are written.
static bool save(const ramdisk_t *rd, int fd)
{
    static const uint8_t zero[4096];
    if (ftruncate(fd, (off_t)rd->bytes) != 0)
        return false;
    for (uint64_t at = 0; at < rd->bytes; at += sizeof zero) {
        size_t n = rd->bytes - at < sizeof zero ? (size_t)(rd->bytes - at) : sizeof zero;
        if (!memcmp(rd->image + at, zero, n))
            continue;
        if (pwrite(fd, rd->image + at, n, (off_t)at) != (ssize_t)n)
            return false;
    }
    return true;
}

int ramdisk_e2fsck(const ramdisk_t *rd, char *out, size_t out_len)
{
    const char *dir = getenv("TMPDIR");
    char path[256];
    snprintf(path, sizeof path, "%s/sos-ext4-XXXXXX", dir && *dir ? dir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0)
        return -1;
    bool saved = save(rd, fd);
    close(fd);
    int status = -1;
    if (saved) {
        char cmd[320];
        snprintf(cmd, sizeof cmd, "e2fsck -fn '%s' 2>&1", path);
        FILE *p = popen(cmd, "r");
        if (p) {
            size_t at = 0;
            char line[256];
            while (fgets(line, sizeof line, p)) {
                size_t n = strlen(line);
                if (out && at + n < out_len) {
                    memcpy(out + at, line, n);
                    at += n;
                }
            }
            if (out && out_len)
                out[at < out_len ? at : out_len - 1] = '\0';
            int w = pclose(p);
            status = WIFEXITED(w) ? WEXITSTATUS(w) : -1;
        }
    }
    unlink(path);
    return status;
}

bool ramdisk_shape_read(void *ctx, uint64_t off, void *buf, size_t len)
{
    const ramdisk_t *rd = ctx;
    if (off > rd->bytes || len > rd->bytes - off)
        return false;
    memcpy(buf, rd->image + off, len);
    return true;
}
