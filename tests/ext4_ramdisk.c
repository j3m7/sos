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
uint64_t ramdisk_alloc_fail_at;

size_t ramdisk_heap, ramdisk_heap_used, ramdisk_heap_reserve = 64 * 1024;
unsigned ramdisk_heap_runs, ramdisk_heap_bigs;

static size_t heap_left(void)
{
    return ramdisk_heap > ramdisk_heap_used ? ramdisk_heap - ramdisk_heap_used : 0;
}

size_t ramdisk_refuse;

bool ramdisk_heap_closes;
static bool ramdisk_heap_closed;

void *ext4_mem_raw_alloc(size_t n, bool big, bool reserve)
{
    if (ramdisk_refuse && n == ramdisk_refuse)
        return NULL;
    // A failure on request lasts through the allocator's own tries, the last from the reserve.
    static bool failing;
    if (!failing)
        failing = ++ramdisk_allocs == ramdisk_alloc_fail_at;
    if (failing) {
        failing = !reserve;
        return NULL;
    }
    if (ramdisk_heap_closes && ext4_mem_admitted != ramdisk_heap_closed) {
        ramdisk_heap_closed = ext4_mem_admitted;
        ramdisk_heap = ramdisk_heap_closed ? ramdisk_heap_used + 1 : 0;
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

void ext4_mem_raw_free(void *q)
{
    if (!q)
        return;
    size_t *p = (size_t *)q - 2;
    ramdisk_heap_used -= p[0];
    ramdisk_heap_bigs -= (unsigned)p[1];
    free(p);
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
    rd->open_at = 0;
    if (!cnt || !in_range(rd, blk, cnt))
        return EIO;
    if (rd->fail_read_from && rd->reads >= rd->fail_read_from &&
        rd->reads - rd->fail_read_from < rd->fail_read_count)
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
    if (cnt == 1 || rd->open_at != blk)
        rd->commands++;
    rd->open_at = cnt == 1 ? 0 : blk + cnt;
    if (rd->fail_write_from && rd->writes >= rd->fail_write_from &&
        rd->writes - rd->fail_write_from < rd->fail_write_count)
        return EIO;
    if (rd->on_write)
        rd->on_write(rd->on_write_ctx, blk, cnt, buf);
    if (rd->written)
        for (uint64_t piece = blk / 8; piece <= (blk + cnt - 1) / 8; piece++)
            rd->written[piece / 8] |= (uint8_t)(1u << (piece % 8));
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
    if (rd->kept) {
        free(rd->kept);
        free(rd->written);
        free(rd->mark);
        free(rd->marked);
        free(rd->mark_whole);
        close(rd->kept_fd);
        rd->kept = rd->written = rd->mark = rd->marked = rd->mark_whole = NULL;
    }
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

// A new file for an image, in $TMPDIR or /tmp: its descriptor, or -1.
static int image_file(char *path, size_t len)
{
    const char *dir = getenv("TMPDIR");
    snprintf(path, len, "%s/sos-ext4-XXXXXX", dir && *dir ? dir : "/tmp");
    return mkstemp(path);
}

#define PIECE 4096u

static bool is_written(const ramdisk_t *rd, uint64_t piece)
{
    return rd->written[piece / 8] >> (piece % 8) & 1;
}

static void verify_failed(const char *what, uint64_t piece)
{
    fprintf(stderr, "ramdisk: SOS_RAMDISK_VERIFY: %s at byte %llu\n", what,
            (unsigned long long)(piece * PIECE));
    abort();
}

// Is SOS_RAMDISK_VERIFY set?
static bool verifying(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("SOS_RAMDISK_VERIFY") != NULL;
    return on;
}

// SOS_RAMDISK_VERIFY: no piece differs from the kept image unless it is noted as written and,
// with `file`, e2fsck's file is the image.
static void verify(const ramdisk_t *rd, bool file)
{
    if (!verifying())
        return;
    uint8_t got[PIECE];
    for (uint64_t piece = 0; piece < rd->bytes / PIECE; piece++) {
        const uint8_t *now = rd->image + piece * PIECE;
        if (!is_written(rd, piece) && memcmp(now, rd->kept + piece * PIECE, PIECE))
            verify_failed("a piece changed that no write was noted for", piece);
        if (file && (pread(rd->kept_fd, got, PIECE, (off_t)(piece * PIECE)) != (ssize_t)PIECE ||
                     memcmp(got, now, PIECE)))
            verify_failed("e2fsck's file isn't the image", piece);
    }
}

// The noted pieces to e2fsck's file, from the image or (`back`) from the kept one.
static bool pieces_to_file(const ramdisk_t *rd, bool back)
{
    const uint8_t *from = back ? rd->kept : rd->image;
    for (uint64_t piece = 0; piece < rd->bytes / PIECE; piece++) {
        if (!rd->written[piece / 8]) {
            piece |= 7;                         // none of these eight
            continue;
        }
        if (is_written(rd, piece) && pwrite(rd->kept_fd, from + piece * PIECE, PIECE,
                                            (off_t)(piece * PIECE)) != (ssize_t)PIECE)
            return false;
    }
    return true;
}

bool ramdisk_keep(ramdisk_t *rd)
{
    char path[256];
    if (rd->kept || rd->bytes % (8 * PIECE) || rd->bytes > SPARSE)
        return false;
    rd->kept = malloc((size_t)rd->bytes);
    rd->written = calloc(1, (size_t)(rd->bytes / PIECE / 8));
    // The file has no name from here on: nothing is left behind however the test ends. e2fsck
    // is given it as /proc/self/fd/<n>, the descriptor it inherits.
    rd->kept_fd = rd->kept && rd->written ? image_file(path, sizeof path) : -1;
    if (rd->kept_fd >= 0)
        unlink(path);
    if (rd->kept_fd < 0 || !save(rd, rd->kept_fd)) {
        if (rd->kept_fd >= 0)
            close(rd->kept_fd);
        free(rd->kept);
        free(rd->written);
        rd->kept = rd->written = NULL;
        return false;
    }
    memcpy(rd->kept, rd->image, (size_t)rd->bytes);
    return true;
}

void ramdisk_put_back(ramdisk_t *rd)
{
    verify(rd, false);
    if (!pieces_to_file(rd, true)) {
        fprintf(stderr, "ramdisk: e2fsck's file can't be written\n");
        abort();
    }
    for (uint64_t piece = 0; piece < rd->bytes / PIECE; piece++) {
        if (!rd->written[piece / 8]) {
            piece |= 7;
            continue;
        }
        if (is_written(rd, piece))
            memcpy(rd->image + piece * PIECE, rd->kept + piece * PIECE, PIECE);
    }
    memset(rd->written, 0, (size_t)(rd->bytes / PIECE / 8));
    rd->mark_good = false;
}

bool ramdisk_mark(ramdisk_t *rd)
{
    size_t bits = (size_t)(rd->bytes / PIECE / 8);
    if (!rd->kept)
        return false;
    if (!rd->mark) {
        rd->mark = malloc((size_t)rd->bytes);
        rd->marked = calloc(1, bits);
        if (!rd->mark || !rd->marked) {
            free(rd->mark);
            free(rd->marked);
            rd->mark = rd->marked = NULL;
            return false;
        }
        memcpy(rd->mark, rd->kept, (size_t)rd->bytes);
    }
    verify(rd, false);
    // The mark is the kept image but in its `marked` pieces: those of the last mark go back to
    // the kept image unless written now, and the written ones are taken from the image.
    for (uint64_t piece = 0; piece < rd->bytes / PIECE; piece++) {
        if (!rd->written[piece / 8] && !rd->marked[piece / 8]) {
            piece |= 7;
            continue;
        }
        if (is_written(rd, piece))
            memcpy(rd->mark + piece * PIECE, rd->image + piece * PIECE, PIECE);
        else if (rd->marked[piece / 8] >> (piece % 8) & 1)
            memcpy(rd->mark + piece * PIECE, rd->kept + piece * PIECE, PIECE);
    }
    memcpy(rd->marked, rd->written, bits);
    if (verifying()) {
        if (!rd->mark_whole && !(rd->mark_whole = malloc((size_t)rd->bytes)))
            return false;
        memcpy(rd->mark_whole, rd->image, (size_t)rd->bytes);
    }
    rd->mark_good = true;
    return true;
}

void ramdisk_to_mark(ramdisk_t *rd)
{
    if (!rd->mark_good) {
        fprintf(stderr, "ramdisk: no mark to go back to\n");
        abort();
    }
    verify(rd, false);
    // Where nothing was written since ramdisk_keep(), the image and the mark are the kept one.
    for (uint64_t piece = 0; piece < rd->bytes / PIECE; piece++) {
        if (!rd->written[piece / 8]) {
            piece |= 7;
            continue;
        }
        if (is_written(rd, piece))
            memcpy(rd->image + piece * PIECE, rd->mark + piece * PIECE, PIECE);
    }
    if (verifying() && memcmp(rd->image, rd->mark_whole, (size_t)rd->bytes)) {
        fprintf(stderr, "ramdisk: SOS_RAMDISK_VERIFY: the image isn't the one at the mark\n");
        abort();
    }
}

// Why there is no word of e2fsck's, for the caller to print: a full or over-quota $TMPDIR is the
// usual reason.
static int not_run(char *out, size_t out_len, const char *what, int err)
{
    const char *dir = getenv("TMPDIR");
    if (out)
        snprintf(out, out_len, "e2fsck wasn't run: %s in %s: %s\n", what,
                 dir && *dir ? dir : "/tmp", strerror(err));
    return -1;
}

static int run_e2fsck(const ramdisk_t *rd, char *out, size_t out_len)
{
    char path[256];
    int fd = -1;
    bool saved;
    if (out && out_len)
        out[0] = '\0';                          // never the last run's report
    errno = 0;
    if (rd->kept) {
        verify(rd, false);
        saved = pieces_to_file(rd, false);
        verify(rd, saved);
        snprintf(path, sizeof path, "/proc/self/fd/%d", rd->kept_fd);
    } else {
        fd = image_file(path, sizeof path);
        if (fd < 0)
            return not_run(out, out_len, "no file for the image", errno);
        saved = save(rd, fd);
        int err = errno;
        close(fd);
        errno = err;
    }
    int status = -1;
    if (!saved) {
        not_run(out, out_len, "the image can't be written", errno ? errno : ENOSPC);
    } else {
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
            if (status < 0 && out && at < out_len)
                snprintf(out + at, out_len - at, "e2fsck didn't exit: wait status %#x\n",
                         (unsigned)w);
        } else {
            not_run(out, out_len, "no process for it", errno);
        }
    }
    if (fd >= 0)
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
