// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The in-memory block device for lwext4's host tests (ext4_ramdisk.h).

#define _GNU_SOURCE
#include "ext4_ramdisk.h"

#include "files/fscheck.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <ext4_errno.h>

#include "fs/ext4_mem.h"

// The tests' backend for src/fs/ext4_mem.c: the C library's heap, with a failure on request.
uint64_t ramdisk_allocs;
uint64_t ramdisk_alloc_fail_at, ramdisk_alloc_fail_also;

size_t ramdisk_heap, ramdisk_heap_used, ramdisk_heap_reserve = 64 * 1024;
unsigned ramdisk_heap_runs, ramdisk_heap_bigs;

static size_t heap_left(void)
{
    return ramdisk_heap > ramdisk_heap_used ? ramdisk_heap - ramdisk_heap_used : 0;
}

void *ext4_mem_raw_alloc(size_t n, bool big, bool reserve)
{
    // A failure on request lasts through the allocator's own tries, the last from the reserve.
    static bool failing;
    if (!failing)
        failing = ++ramdisk_allocs == ramdisk_alloc_fail_at ||
                  ramdisk_allocs == ramdisk_alloc_fail_also;
    if (failing) {
        failing = !reserve;
        return NULL;
    }
    if (ramdisk_heap && heap_left() < n + (big && !reserve ? ramdisk_heap_reserve : 0))
        return NULL;
    if (big && ramdisk_heap_runs && ramdisk_heap_bigs >= ramdisk_heap_runs)
        return NULL;
    size_t *p = malloc(n + 2 * sizeof *p);      // its size and kind in front, 16 bytes aligned
    if (!p)
        return NULL;
    p[0] = n;
    p[1] = big;
    ramdisk_heap_used += n;
    ramdisk_heap_bigs += big;
    return p + 2;
}

void *ext4_mem_raw_try(size_t n, bool big)
{
    return ext4_mem_raw_alloc(n, big, true);
}

void ext4_mem_raw_try_done(void *p)
{
    ext4_mem_raw_free(p);
}

void ext4_mem_raw_free(void *q)
{
    if (!q)
        return;
    size_t *p = (size_t *)q - 2;
    ramdisk_heap_used -= p[0];
    ramdisk_heap_bigs -= (unsigned)p[1];
    free(p);
}

bool ext4_mem_raw_room(size_t big, size_t small)
{
    return (!ramdisk_heap || heap_left() >= big + small) && !ramdisk_heap_runs;
}

// As a board without PSRAM (0, the default): every big block would land in SRAM, unless a test
// gives the pool's free bytes.
size_t ramdisk_pool_free;

size_t ext4_mem_raw_sram(size_t big, size_t pool_taken)
{
    return ext4_mem_pool_short(big, ramdisk_pool_free, ramdisk_pool_free, pool_taken);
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
    if (!cnt || !in_range(rd, blk, cnt))
        return EIO;
    memcpy(buf, rd->image + blk * 512, (size_t)cnt * 512);
    return EOK;
}

static int rd_bwrite(struct ext4_blockdev *bd, const void *buf, uint64_t blk, uint32_t cnt)
{
    ramdisk_t *rd = of(bd);
    rd->writes++;
    if (!cnt || !in_range(rd, blk, cnt))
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

// A larger card than this is mapped: memory only for the pages written, and none promised for the rest.
#define SPARSE (4ull << 30)

bool ramdisk_open(ramdisk_t *rd, uint64_t bytes)
{
    uint8_t *image;
    if (bytes > SPARSE) {
        image = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (image == MAP_FAILED)
            return false;
    } else {
        image = calloc(1, (size_t)bytes);
        if (!image)
            return false;
    }
    ramdisk_wrap(rd, image, bytes);
    return true;
}

void ramdisk_close(ramdisk_t *rd)
{
    if (rd->image && rd->bytes > SPARSE)
        munmap(rd->image, (size_t)rd->bytes);
    else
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

static int run_e2fsck(const ramdisk_t *rd, char *out, size_t out_len)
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

typedef struct {
    const ramdisk_t *rd;
    char *out;
    size_t len, at;
} check_ctx_t;

static bool check_read(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf)
{
    const ramdisk_t *rd = ((check_ctx_t *)ctx)->rd;
    if (!in_range(rd, lba, n))
        return false;
    memcpy(buf, rd->image + lba * 512, (size_t)n * 512);
    return true;
}

static void check_line(void *ctx, const char *text)
{
    check_ctx_t *c = ctx;
    if (c->at < c->len) {
        int n = snprintf(c->out + c->at, c->len - c->at, "%s\n", text);
        c->at += n > 0 ? (size_t)n : 0;
    }
}

bool ramdisk_check_light;

int ramdisk_check(const ramdisk_t *rd, bool force, char *out, size_t out_len)
{
    static fscheck_t c;
    static fscheck_buf_t buf;
    check_ctx_t ctx = {rd, out, out ? out_len : 0, 0};
    if (out && out_len)
        out[0] = '\0';
    memset(&c, 0xA5, sizeof c);                  // what it doesn't reset, it mustn't use
    c.read = check_read;
    c.stop = NULL;
    c.beat = NULL;
    c.line = check_line;
    c.ctx = &ctx;
    c.buf = &buf;
    c.volume_sectors = rd->bytes / 512;
    c.force = force;
    c.tables = NULL;
    c.tables_len = 0;
    if (!ramdisk_check_light) {
        size_t need = fscheck_tables_bytes(&c);
        c.tables = need ? malloc(need) : NULL;
        if (c.tables)
            memset(c.tables, 0xA5, need);
        c.tables_len = c.tables ? need : 0;
    }
    fscheck_result_t r = fscheck_run(&c);
    free(c.tables);
    if (r == FSCHECK_REFUSED)
        check_line(&ctx, c.why);
    return r == FSCHECK_DONE ? (int)c.problems : -1;
}

int ramdisk_e2fsck(const ramdisk_t *rd, char *out, size_t out_len)
{
    int status = run_e2fsck(rd, out, out_len);
    if (status != 0)
        return status;
    char said[1024];
    // With `force`: e2fsck -fn doesn't replay the journal either. A refusal agrees only on 1 KB
    // blocks (log size 0), which the check doesn't take.
    int n = ramdisk_check(rd, true, said, sizeof said);
    if (n == 0 || (n < 0 && rd->image[1024 + 0x18] == 0))
        return 0;
    if (out)
        snprintf(out, out_len, "e2fsck finds nothing, SOS's own check does:\n%s", said);
    return RAMDISK_CHECK_DISAGREES;
}

bool ramdisk_shape_read(void *ctx, uint64_t off, void *buf, size_t len)
{
    const ramdisk_t *rd = ctx;
    if (off > rd->bytes || len > rd->bytes - off)
        return false;
    memcpy(buf, rd->image + off, len);
    return true;
}
