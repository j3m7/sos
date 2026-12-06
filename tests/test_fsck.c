// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/fsck.c, the card checker. The images are made by FatFs itself
// (ff.c and ffunicode.c, built for the host over a sparse RAM disk), with the parameters `sd
// format` uses (n_fat = 1, align = 8192), so the checker is held to what the board writes.
// SOS uses exFAT cards only: FAT images are only made to be refused. Each damage case breaks
// one thing by writing the image directly and expects the exact report lines. Every case is
// checked twice: with the board's 16 KB window, and with a tiny window and one read per step,
// which takes many passes and stops between every read; both must give the same lines and
// summary.

#include <stdarg.h>
#include <stdlib.h>

#include "diskio.h"
#include "ff.h"
#include "files/fsck.h"
#include "files/namehash.h"
#include "fuzz/exfat_damage.h"
#include "fuzz/fsck_image.h"
#include "test.h"

// --- a sparse RAM disk ----------------------------------------------------------------------

// Sectors that were written with anything but zeros, in a hash table: an image of 128 GB costs
// only what its structures and files take.
typedef struct {
    uint64_t lba;
    uint8_t *data;
} slot_t;

typedef struct {
    uint64_t sectors;
    size_t cap, used;
    slot_t *slot;
} disk_t;

static disk_t *disk_new(uint64_t sectors) {
    disk_t *d = calloc(1, sizeof(*d));
    d->sectors = sectors;
    d->cap = 1024;
    d->slot = calloc(d->cap, sizeof(slot_t));
    return d;
}

static size_t disk_hash(const disk_t *d, uint64_t lba) {
    return (size_t)((lba * 0x9E3779B97F4A7C15ull) >> 24) & (d->cap - 1);
}

static uint8_t *disk_sector(disk_t *d, uint64_t lba, bool create);

static void disk_grow(disk_t *d) {
    slot_t *old = d->slot;
    size_t n = d->cap;
    d->cap *= 2;
    d->slot = calloc(d->cap, sizeof(slot_t));
    for (size_t i = 0; i < n; i++) {
        if (!old[i].data)
            continue;
        size_t j = disk_hash(d, old[i].lba);
        while (d->slot[j].data)
            j = (j + 1) & (d->cap - 1);
        d->slot[j] = old[i];
    }
    free(old);
}

static uint8_t *disk_sector(disk_t *d, uint64_t lba, bool create) {
    size_t i = disk_hash(d, lba);
    while (d->slot[i].data) {
        if (d->slot[i].lba == lba)
            return d->slot[i].data;
        i = (i + 1) & (d->cap - 1);
    }
    if (!create)
        return NULL;
    if (2 * (d->used + 1) > d->cap) {
        disk_grow(d);
        return disk_sector(d, lba, true);
    }
    d->slot[i].lba = lba;
    d->slot[i].data = calloc(1, 512);
    d->used++;
    return d->slot[i].data;
}

static void disk_get(disk_t *d, uint64_t lba, uint8_t *buf) {
    const uint8_t *s = disk_sector(d, lba, false);
    if (s)
        memcpy(buf, s, 512);
    else
        memset(buf, 0, 512);
}

static void disk_put(disk_t *d, uint64_t lba, const uint8_t *buf) {
    uint8_t *s = disk_sector(d, lba, false);
    if (!s) {
        static const uint8_t zero[512];
        if (!memcmp(buf, zero, 512))
            return;
        s = disk_sector(d, lba, true);
    }
    memcpy(s, buf, 512);
}

static disk_t *disk_copy(const disk_t *src) {
    disk_t *d = calloc(1, sizeof(*d));
    *d = *src;
    d->slot = calloc(d->cap, sizeof(slot_t));
    for (size_t i = 0; i < d->cap; i++) {
        d->slot[i].lba = src->slot[i].lba;
        if (src->slot[i].data) {
            d->slot[i].data = malloc(512);
            memcpy(d->slot[i].data, src->slot[i].data, 512);
        }
    }
    return d;
}

static void disk_free(disk_t *d) {
    for (size_t i = 0; i < d->cap; i++)
        free(d->slot[i].data);
    free(d->slot);
    free(d);
}

// --- FatFs's side: diskio, time, memory -----------------------------------------------------

static disk_t *cur;                 // the disk FatFs sees as drive 0

DSTATUS disk_initialize(BYTE pdrv) {
    return pdrv == 0 && cur ? 0 : STA_NOINIT;
}

DSTATUS disk_status(BYTE pdrv) {
    return pdrv == 0 && cur ? 0 : STA_NOINIT;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv || !cur || sector + count > cur->sectors)
        return RES_PARERR;
    for (UINT i = 0; i < count; i++)
        disk_get(cur, sector + i, buff + 512 * i);
    return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (pdrv || !cur || sector + count > cur->sectors)
        return RES_PARERR;
    for (UINT i = 0; i < count; i++)
        disk_put(cur, sector + i, buff + 512 * i);
    return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    if (pdrv || !cur)
        return RES_PARERR;
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = cur->sectors;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    }
    return RES_PARERR;
}

DWORD get_fattime(void) {
    return (DWORD)(46u << 25 | 11u << 21 | 27u << 16);     // 2026-11-27 00:00
}

void *ff_memalloc(UINT msize) {
    return malloc(msize);
}

void ff_memfree(void *mblock) {
    free(mblock);
}

// --- volumes: making, reading and damaging them ---------------------------------------------

// A volume's layout, from FatFs's FATFS once mounted.
typedef struct {
    disk_t *d;
    uint64_t vol, fatbase, database;
    uint32_t csize, count, fsize, nfats, root;
} vol_t;

static FATFS fs;
static uint8_t work[32768];

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

// Format a disk of `sectors` with f_mkfs (`sd format`'s alignment), mount it, and note its
// layout. It stays mounted for filling.
static vol_t make_volume(uint64_t sectors, BYTE fmt, BYTE n_fat, DWORD au) {
    vol_t v = {.d = disk_new(sectors)};
    cur = v.d;
    MKFS_PARM opt = {.fmt = fmt, .n_fat = n_fat, .align = 8192, .au_size = au};
    CHECK_EQ(f_mkfs("0:", &opt, work, sizeof(work)), FR_OK);
    CHECK_EQ(f_mount(&fs, "0:", 1), FR_OK);
    v.vol = fs.volbase;
    v.fatbase = fs.fatbase;
    v.database = fs.database;
    v.csize = fs.csize;
    v.count = fs.n_fatent - 2;
    v.fsize = fs.fsize;
    v.nfats = fs.n_fats;
    v.root = (uint32_t)fs.dirbase;
    return v;
}

static void unmount(void) {
    f_mount(NULL, "0:", 0);
    cur = NULL;
}

static void mkdir_ok(const char *path) {
    CHECK_EQ(f_mkdir(path), FR_OK);
}

static void sector_patch(const vol_t *v, uint64_t lba, uint32_t ofs, const void *bytes, size_t n) {
    uint8_t s[512];
    disk_get(v->d, lba, s);
    memcpy(s + ofs, bytes, n);
    disk_put(v->d, lba, s);
}

// --- running the checker --------------------------------------------------------------------

#define NO_FAIL UINT64_MAX
#define CHECK_STR(actual, expected) do {                                                    \
        const char *a_ = (actual), *e_ = (expected);                                        \
        test_checks++;                                                                      \
        if (strcmp(a_, e_)) {                                                               \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: %s == \"%s\", expected \"%s\"\n", __FILE__,       \
                    __LINE__, test_current, #actual, a_, e_);                               \
        }                                                                                   \
    } while (0)
#define LINES   64

typedef struct {
    disk_t *d;
    uint64_t fail_lba;          // the read of this sector fails
    uint32_t reads;
    int status;
    fsck_result_t res;
    unsigned n;
    char lines[LINES][FSCK_LINE_MAX];
    char frag_line[FSCK_LINE_MAX + 64];     // fsck_fragments_line() once done (#694)
} run_t;

static uint8_t mem[65536];
static bool subset_upcase;          // pass no upcase callback: fsck_upcase()'s subset

static bool read_cb(void *ctx, uint64_t lba, uint32_t count, uint8_t *buf) {
    run_t *r = ctx;
    r->reads += count;
    for (uint32_t i = 0; i < count; i++) {
        if (lba + i == r->fail_lba || lba + i >= r->d->sectors)
            return false;
        disk_get(r->d, lba + i, buf + 512 * i);
    }
    return true;
}

static void report_cb(void *ctx, const char *line) {
    run_t *r = ctx;
    CHECK(strlen(line) < FSCK_LINE_MAX);
    if (r->n < LINES)
        snprintf(r->lines[r->n++], FSCK_LINE_MAX, "%s", line);
}

static int cmp_line(const void *a, const void *b) {
    return strcmp(a, b);
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void run_check(run_t *r, disk_t *d, uint64_t sectors, size_t window, uint32_t budget,
                      uint64_t fail_lba) {
    memset(r, 0, sizeof(*r));
    r->d = d;
    r->fail_lba = fail_lba;
    fsck_io_t io = {read_cb, report_cb, NULL, r, sectors ? sectors : d->sectors,
                    subset_upcase ? NULL : ff_wtoupper};
    fsck_t *f = fsck_new(&io, mem, fsck_state_size() + window);
    CHECK(f != NULL);
    if (!f)
        return;
    for (uint64_t steps = 0;; steps++) {
        uint32_t before = r->reads;
        r->status = fsck_step(f, budget);
        test_checks++;
        if (r->reads - before > budget) {
            test_failures++;
            fprintf(stderr, "%s: a step read %u sectors, budget %u\n", test_current,
                    r->reads - before, budget);
        }
        if (r->status != FSCK_MORE || steps > 50000000) {
            CHECK(r->status != FSCK_MORE);
            break;
        }
    }
    r->res = *fsck_result(f);
    if (r->status == FSCK_DONE)
        fsck_fragments_line(f, r->frag_line, sizeof(r->frag_line));
    CHECK_EQ(fsck_step(f, 1), r->status);       // finished stays finished
    qsort(r->lines, r->n, sizeof(r->lines[0]), cmp_line);
}

// printf into one of a few rotating buffers, for expected lines.
__attribute__((format(printf, 1, 2)))
static const char *fmt(const char *format, ...) {
    static char pool[16][FSCK_LINE_MAX];
    static unsigned next;
    char *s = pool[next++ % 16];
    va_list ap;
    va_start(ap, format);
    vsnprintf(s, FSCK_LINE_MAX, format, ap);
    va_end(ap);
    return s;
}

static void show(const char *what, const run_t *r) {
    fprintf(stderr, "  %s (%s, %u passes):\n", what,
            r->status == FSCK_DONE ? r->res.summary : r->res.why ? r->res.why : "?",
            r->res.passes);
    for (unsigned i = 0; i < r->n; i++)
        fprintf(stderr, "    %s\n", r->lines[i]);
}

static run_t big, tiny;

// Check `d` twice, with the board's 16 KB window and a budget of 100 reads, and with a window
// of `tiny_window` bytes and one read per step. Both must give exactly the lines in `want`
// (NULL-terminated, any order) and end with `status`, and then `last` is the summary
// (FSCK_DONE) or the reason (FSCK_FAILED).
static void expect_full(disk_t *d, uint64_t sectors, size_t tiny_window, uint64_t fail_lba,
                        const char *const *want, int status, const char *last) {
    const char *sorted[LINES];
    unsigned nwant = 0;
    while (want[nwant] && nwant < LINES)
        sorted[nwant] = want[nwant], nwant++;
    qsort(sorted, nwant, sizeof(sorted[0]), cmp_str);
    run_check(&big, d, sectors, 16384, 100, fail_lba);
    run_check(&tiny, d, sectors, tiny_window, 1, fail_lba);
    const run_t *runs[2] = {&big, &tiny};
    for (int k = 0; k < 2; k++) {
        const run_t *r = runs[k];
        bool ok = r->status == status && r->n == nwant;
        for (unsigned i = 0; ok && i < nwant; i++)
            ok = !strcmp(r->lines[i], sorted[i]);
        const char *got = r->status == FSCK_DONE ? r->res.summary : r->res.why;
        ok = ok && got && !strcmp(got, last);
        test_checks++;
        if (!ok) {
            test_failures++;
            fprintf(stderr, "%s: %s window: wrong result\n  want (%s):\n", test_current,
                    k ? "tiny" : "16 KB", last);
            for (unsigned i = 0; i < nwant; i++)
                fprintf(stderr, "    %s\n", sorted[i]);
            show("got", r);
        }
    }
    CHECK_EQ(tiny.res.problems, big.res.problems);
    CHECK_EQ(tiny.res.notes, big.res.notes);
    CHECK_EQ(tiny.res.long_chains, big.res.long_chains);
    CHECK_EQ(tiny.res.reached_free, big.res.reached_free);
    CHECK_EQ(tiny.res.lost_clusters, big.res.lost_clusters);
    CHECK_EQ(tiny.res.cross_linked, big.res.cross_linked);
    CHECK_EQ(tiny.res.free_clusters, big.res.free_clusters);
    CHECK_EQ(tiny.res.files, big.res.files);
    CHECK_EQ(tiny.res.dirs, big.res.dirs);
    CHECK_EQ(tiny.res.fragmented, big.res.fragmented);   // the same whatever the window
    CHECK_EQ(tiny.res.max_fragments, big.res.max_fragments);
    CHECK_EQ(tiny.res.fat_chained, big.res.fat_chained);
    CHECK_STR(tiny.frag_line, big.frag_line);
    if (status == FSCK_DONE)
        CHECK(tiny.res.passes > big.res.passes);
}

#define LINES_OF(...) ((const char *const[]){__VA_ARGS__, NULL})
// Expect these lines (none: pass NULL) and this summary.
#define EXPECT(disk, summary, ...) \
    expect_full((disk), 0, 64, NO_FAIL, LINES_OF(__VA_ARGS__), FSCK_DONE, (summary))
#define EXPECT_FAIL(disk, why) \
    expect_full((disk), 0, 64, NO_FAIL, LINES_OF(NULL), FSCK_FAILED, (why))


// --- exFAT images ---------------------------------------------------------------------------

// exFAT images as `sd format` makes them (f_mkfs, n_fat 1, align 8192), filled by FatFs, and
// damaged with tests/fuzz/exfat_damage.h over this file's sparse disk.

static const char *const x_long = "A long file name, longer than thirty characters.txt";
static const char *const x_greek = "Ünïcödé ñame — ελληνικά.txt";
static const char *const x_emoji = "emoji \xF0\x9F\x98\x80 name.txt";
static const char *const x_last = "dir/many/file number 59 with a longer name.txt";

static void append_file(const char *path, uint32_t size) {
    FIL fp;
    CHECK_EQ(f_open(&fp, path, FA_WRITE | FA_OPEN_APPEND), FR_OK);
    uint8_t buf[4096];
    for (uint32_t done = 0; done < size;) {
        UINT n = size - done < sizeof(buf) ? size - done : sizeof(buf), wrote;
        memset(buf, 0x5A, n);
        CHECK_EQ(f_write(&fp, buf, n, &wrote), FR_OK);
        done += n;
    }
    CHECK_EQ(f_close(&fp), FR_OK);
}

// The tree of test_fsck_exfat.c: names in several scripts, a NoFatChain file and a
// fragmented (FAT-chained) one, directories three deep and one of two clusters.
static void fill_exfat(void) {
    mkdir_ok("dir");
    mkdir_ok("dir/sub");
    mkdir_ok("dir/sub/deeper");
    mkdir_ok("dir/many");
    append_file("README.txt", 100);
    append_file(x_long, 5000);
    append_file(x_greek, 3000);
    append_file("日本語のファイル.bin", 700);
    append_file(x_emoji, 10);
    append_file("dir/empty.txt", 0);
    append_file("dir/sub/contig.bin", 200000);      // one write: NoFatChain
    append_file("dir/frag.bin", 9000);              // then something after it,
    append_file("dir/other.bin", 9000);
    append_file("dir/frag.bin", 9000);              // then more: a FAT chain
    append_file("dir/sub/deeper/deep.txt", 1);
    for (int i = 0; i < 60; i++) {
        char p[80];
        snprintf(p, sizeof(p), "dir/many/file number %02d with a longer name.txt", i);
        append_file(p, (uint32_t)(i * 100));
    }
}

static vol_t xbase;

static uint8_t *x_sector(void *ctx, uint64_t lba) {
    return disk_sector(ctx, lba, true);
}

// A copy of the exFAT base image, opened for damage.
static disk_t *xcopy(exd_t *x) {
    disk_t *d = disk_copy(xbase.d);
    CHECK(exd_open(x, x_sector, d, xbase.vol, d->sectors));
    return d;
}

static exd_loc_t xfind(const exd_t *x, const char *p) {
    exd_loc_t l;
    memset(&l, 0, sizeof(l));
    bool found = exd_find(x, p, &l);
    if (!found)
        fprintf(stderr, "%s: %s not found\n", test_current, p);
    CHECK(found);
    return l;
}

// The clusters of a FAT chain (at most `max`).
static uint32_t xchain(const exd_t *x, uint32_t c, uint32_t *out, uint32_t max) {
    uint32_t n = 0;
    while (n < max && c >= 2 && c <= x->g.clusters + 1) {
        out[n++] = c;
        c = exd_fat(x, c);
    }
    return n;
}

// A run line as fsck.c prints it, with its size as fmt_size() gives it.
static const char *x_run(const char *what, uint32_t first, uint32_t n, uint32_t cbytes) {
    static const char *const units[] = {"bytes", "KB", "MB", "GB"};
    uint64_t b = (uint64_t)n * cbytes, div = 1;
    unsigned u = 0;
    while (u < 3 && b >= div * 1024)
        div *= 1024, u++;
    char size[64];
    if ((b % div) * 10 / div)
        snprintf(size, sizeof(size), "%llu.%llu %s", (unsigned long long)(b / div),
                 (unsigned long long)((b % div) * 10 / div), units[u]);
    else
        snprintf(size, sizeof(size), "%llu %s", (unsigned long long)(b / div), units[u]);
    if (n == 1)
        return fmt("%s: cluster %u (%s)", what, first, size);
    return fmt("%s: clusters %u-%u (%s)", what, first, first + n - 1, size);
}

// --- refusing FAT volumes -------------------------------------------------------------------

// SOS uses exFAT cards only: a FAT boot sector is refused, named by its type, and nothing is
// reported.
static void expect_refused(disk_t *d, const char *type) {
    EXPECT_FAIL(d, fmt("the card is %s; SOS uses exFAT cards only", type));
    const run_t *runs[2] = {&big, &tiny};
    for (int k = 0; k < 2; k++) {
        CHECK(runs[k]->res.not_exfat != NULL);
        if (runs[k]->res.not_exfat)
            CHECK_STR(runs[k]->res.not_exfat, type);
        CHECK_EQ(runs[k]->res.kind, FSCK_KIND_NONE);
        CHECK_EQ(runs[k]->res.passes, 0);
        CHECK_EQ(runs[k]->res.reported, 0);
    }
}

TEST(fat32_refused) {
    vol_t v = make_volume(1u << 20, FM_FAT32, 1, 4096);
    mkdir_ok("/dir");
    unmount();
    expect_refused(v.d, "FAT32");
    disk_free(v.d);
}

TEST(fat16_refused) {
    disk_t *d = disk_new(1u << 16);
    cur = d;
    MKFS_PARM opt = {.fmt = FM_FAT, .n_fat = 1, .align = 8192};
    CHECK_EQ(f_mkfs("0:", &opt, work, sizeof(work)), FR_OK);
    cur = NULL;
    expect_refused(d, "FAT16");
    disk_free(d);
}

// The exFAT volume found, its checks unchanged: the refusal is only for FAT.
TEST(exfat_not_refused) {
    disk_t *d = disk_copy(xbase.d);
    EXPECT(d, "no problems", NULL);
    CHECK(big.res.not_exfat == NULL && tiny.res.not_exfat == NULL);
    disk_free(d);
}

// --- finding the volume ---------------------------------------------------------------------

TEST(no_volume) {
    disk_t *d = disk_copy(xbase.d);
    uint8_t zero[512] = {0};
    disk_put(d, 0, zero);
    EXPECT_FAIL(d, "no FAT32 or exFAT volume");
    CHECK(big.res.not_exfat == NULL);
    disk_free(d);
}

// Sector 0 without 0x55AA: FatFs doesn't look at the partition table at all.
TEST(mbr_without_signature) {
    vol_t v = xbase;
    v.d = disk_copy(xbase.d);
    uint8_t z[2] = {0, 0};
    sector_patch(&v, 0, 510, z, 2);
    EXPECT_FAIL(v.d, "no FAT32 or exFAT volume");
    disk_free(v.d);
}

// The volume in the second entry, the first pointing at a sector that isn't a VBR.
TEST(mbr_second_entry) {
    disk_t *d = disk_copy(xbase.d);
    uint8_t s[512];
    disk_get(d, 0, s);
    memcpy(s + 446 + 16, s + 446, 16);
    wr32(s + 446 + 8, 1);
    disk_put(d, 0, s);
    EXPECT(d, "no problems", NULL);
    CHECK_EQ(big.res.volume_lba, xbase.vol);
    disk_free(d);
}

TEST(volume_larger_than_device) {
    disk_t *d = disk_copy(xbase.d);
    expect_full(d, d->sectors - 1, 64, NO_FAIL, LINES_OF(NULL), FSCK_FAILED,
                "volume larger than the device");
    disk_free(d);
}

// The volume reaches past its partition (#558): with another partition after it, a repair could
// write into that one. Refused before anything is read further, let alone written; the same
// volume in an entry whose size is 0 (nonsense) is bounded by the device as before.
TEST(volume_larger_than_its_partition) {
    disk_t *d = disk_copy(xbase.d);
    uint8_t s[512];
    disk_get(d, 0, s);
    uint32_t len = rd32(s + 446 + 12);
    CHECK(len > 1);
    wr32(s + 446 + 12, len - 1);                  // the next partition would start inside it
    disk_put(d, 0, s);
    EXPECT_FAIL(d, "volume larger than its partition");
    wr32(s + 446 + 12, 0);
    disk_put(d, 0, s);
    EXPECT(d, "no problems", NULL);
    disk_free(d);
}

TEST(read_error) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir");
    uint64_t lba = x.g.volume_lba + exd_cluster_sector(&x, l.set.first_cluster);
    expect_full(d, 0, 64, lba, LINES_OF(NULL), FSCK_FAILED,
                fmt("read error at sector %llu", (unsigned long long)lba));
    disk_free(d);
}

// --- fragments and paths --------------------------------------------------------------------

// Fragments (#694): /dir/frag.bin's chain of 5 clusters, in two runs, relinked 0, 2, 1, 3-4 is
// four runs, with no problem (the same clusters). The most is named.
TEST(fragments_counted) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir/frag.bin");
    CHECK(!l.set.no_fat_chain);
    uint32_t c[5];
    CHECK_EQ(xchain(&x, l.set.first_cluster, c, 5), 5);
    CHECK(c[1] == c[0] + 1 && c[2] == c[1] + 1 && c[3] != c[2] + 1 && c[4] == c[3] + 1);
    exd_set_fat(&x, c[0], c[2]);
    exd_set_fat(&x, c[2], c[1]);
    exd_set_fat(&x, c[1], c[3]);
    EXPECT(d, "no problems", NULL);
    CHECK_EQ(big.res.fragmented, 1);
    CHECK_EQ(big.res.max_fragments, 4);
    CHECK_STR(big.frag_line, "fragments: 1 file in more than one piece; 1 file not marked "
              "contiguous; the most pieces, 4: /dir/frag.bin");
    disk_free(d);
}

// A path of about 240 characters comes whole at the end of the fragments line (#694).
TEST(fragments_line_keeps_a_long_path) {
    vol_t v = make_volume(1u << 20, FM_EXFAT, 1, 4096);
    char p[300] = "";
    for (int i = 0; i < 3; i++) {
        size_t len = strlen(p);
        snprintf(p + len, sizeof(p) - len, "/%c", 'a' + i);
        len = strlen(p);
        memset(p + len, 'a' + i, 50);
        p[len + 50] = '\0';
        mkdir_ok(p);
    }
    size_t len = strlen(p);
    snprintf(p + len, sizeof(p) - len, "/%s.bin",
             "a file whose name is long enough to make a path of about 240 characters");
    CHECK(strlen(p) >= 230 && strlen(p) < 256);
    append_file(p, 5000);
    append_file("/between", 5000);
    append_file(p, 5000);                       // its second piece after /between's
    unmount();
    EXPECT(v.d, "no problems", NULL);
    const char *line = big.frag_line;
    CHECK(strlen(line) > 256);                  // past what shell_printf takes
    CHECK(strlen(line) >= strlen(p) && !strcmp(line + strlen(line) - strlen(p), p));
    CHECK_EQ(big.res.max_fragments, 2);
    disk_free(v.d);
}

// A path longer than the checker keeps ends in "...".
TEST(long_path_cut) {
    vol_t v = make_volume(131072, FM_EXFAT | FM_SFD, 1, 0);
    char p[400] = "", name[101];
    memset(name, 'a', 100);
    name[100] = 0;
    for (int i = 0; i < 3; i++) {
        strcat(p, "/");
        strcat(p, name);
        mkdir_ok(p);
    }
    strcat(p, "/f.txt");
    append_file(p, 10);
    unmount();
    exd_t x;
    CHECK(exd_open(&x, x_sector, v.d, 0, v.d->sectors));
    exd_loc_t f = xfind(&x, p + 1);
    exd_bad_set_checksum(&x, &f);
    run_check(&big, v.d, 0, 16384, 100, NO_FAIL);
    CHECK_EQ(big.n, 1);
    CHECK_EQ(big.res.problems, 1);
    char want[400];
    snprintf(want, sizeof(want), "/%s/%s/", name, name);
    CHECK(!strncmp(big.lines[0], want, strlen(want)));
    CHECK(strstr(big.lines[0], fmt("aaa...: set checksum 0x%04X, computed 0x%04X",
                                   (uint16_t)(f.set.sum_stored + 1), f.set.sum_stored)) != NULL);
    disk_free(v.d);
}

// --- clean exFAT volumes, and GPT ---------------------------------------------------------

TEST(exfat_clean) {
    disk_t *d = disk_copy(xbase.d);
    EXPECT(d, "no problems", NULL);
    CHECK_EQ(big.res.kind, FSCK_KIND_EXFAT);
    CHECK_EQ(big.res.volume_lba, xbase.vol);
    CHECK(xbase.vol > 0);
    CHECK_EQ(big.res.cluster_bytes, 4096);
    CHECK_EQ(big.res.files, 70);
    CHECK_EQ(big.res.dirs, 5);                     // the root, dir, sub, deeper, many
    CHECK(big.res.free_clusters > 0 && big.res.free_clusters < big.res.clusters);
    CHECK_EQ(big.res.fragmented, 1);               // dir/frag.bin, appended to after other.bin
    CHECK_EQ(big.res.max_fragments, 2);
    CHECK_EQ(big.res.fat_chained, 1);              // the only file FatFs reads through the FAT
    CHECK_STR(big.frag_line, "fragments: 1 file in more than one piece; 1 file not marked "
              "contiguous; the most pieces, 2: /dir/frag.bin");
    disk_free(d);
}

TEST(exfat_clean_no_partition_table) {
    vol_t v = make_volume(131072, FM_EXFAT | FM_SFD, 1, 0);
    fill_exfat();
    unmount();
    EXPECT(v.d, "no problems", NULL);
    CHECK_EQ(big.res.volume_lba, 0);
    disk_free(v.d);
}

// 300 MB: 32 KB clusters, as f_mkfs picks them for a bigger card.
TEST(exfat_clean_big_clusters) {
    vol_t v = make_volume(614400, FM_EXFAT | FM_SFD, 1, 0);
    fill_exfat();
    unmount();
    expect_full(v.d, 0, 64, NO_FAIL, LINES_OF(NULL), FSCK_DONE, "no problems");
    CHECK_EQ(big.res.cluster_bytes, 32768);
    disk_free(v.d);
}

// 128 GB: f_mkfs makes a GPT. The GPT cases below damage copies of it.
static vol_t xgpt;

TEST(exfat_clean_gpt) {
    xgpt = make_volume(0x10000000, FM_EXFAT, 1, 0);
    append_file("README.txt", 100);
    mkdir_ok("dir");
    append_file("dir/A long name in a GPT volume.bin", 100000);
    unmount();
    uint8_t s[512];
    disk_get(xgpt.d, 0, s);
    CHECK_EQ(s[446 + 4], 0xEE);
    expect_full(xgpt.d, 0, 4096, NO_FAIL, LINES_OF(NULL), FSCK_DONE, "no problems");
    CHECK_EQ(big.res.volume_lba, xgpt.vol);
}

TEST(gpt_header_crc_wrong) {
    vol_t v = xgpt;
    v.d = disk_copy(xgpt.d);
    uint8_t s[512];
    disk_get(v.d, 1, s);
    s[40] ^= 1;                                   // the first usable LBA, under the header CRC
    disk_put(v.d, 1, s);
    expect_full(v.d, 0, 4096, NO_FAIL, LINES_OF(NULL), FSCK_FAILED, "no FAT32 or exFAT volume");
    disk_free(v.d);
}

// The volume reaches past its GPT entry: the entry's last sector inside the volume.
TEST(gpt_volume_larger_than_its_partition) {
    vol_t v = xgpt;
    v.d = disk_copy(xgpt.d);
    uint8_t h[512], e[512];
    disk_get(v.d, 1, h);
    uint64_t entries = (uint64_t)rd32(h + 72) | (uint64_t)rd32(h + 76) << 32;
    disk_get(v.d, entries, e);                    // the first entry: the volume's
    uint64_t last = (uint64_t)rd32(e + 40) | (uint64_t)rd32(e + 44) << 32;
    CHECK(last > v.vol);
    wr32(e + 40, (uint32_t)(last - 1));
    wr32(e + 44, (uint32_t)((last - 1) >> 32));
    disk_put(v.d, entries, e);
    // The entry array's CRC no longer matches: said, and the check goes on to the volume.
    expect_full(v.d, 0, 4096, NO_FAIL, LINES_OF("GPT: the partition entry array's CRC is wrong"),
                FSCK_FAILED, "volume larger than its partition");
    disk_free(v.d);
}

TEST(gpt_entry_array_crc_wrong) {
    vol_t v = xgpt;
    v.d = disk_copy(xgpt.d);
    uint8_t b = 1;
    sector_patch(&v, 2, 3 * 128 + 40, &b, 1);     // an unused entry: FatFs doesn't care
    expect_full(v.d, 0, 4096, NO_FAIL, LINES_OF("GPT: the partition entry array's CRC is wrong"),
                FSCK_DONE, "1 problem; 0 bytes lost, 0 cross-linked");
    disk_free(v.d);
    disk_free(xgpt.d);
}

// --- exFAT damage ---------------------------------------------------------------------------

// Without FatFs's ff_wtoupper(), the checker's subset differs from the volume's table: a
// note. The names here are all inside the subset, so their hashes still agree.
TEST(exfat_subset_upcase) {
    disk_t *d = disk_copy(xbase.d);
    subset_upcase = true;
    run_check(&big, d, 0, 16384, 100, NO_FAIL);
    subset_upcase = false;
    CHECK_EQ(big.status, FSCK_DONE);
    CHECK_EQ(big.n, 1);
    CHECK_EQ(big.res.problems, 0);
    CHECK(!strncmp(big.lines[0], "note: the up-case table maps ", 29));
    disk_free(d);
}

TEST(exfat_refused) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_vol(&x, 0)[108] = 12;                       // 4096-byte sectors
    EXPECT_FAIL(d, "bytes per sector not 512");
    CHECK_EQ(big.res.kind, FSCK_KIND_EXFAT);
    disk_free(d);
}

TEST(exfat_set_checksum) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "README.txt");
    exd_bad_set_checksum(&x, &l);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("/README.txt: set checksum 0x%04X, computed 0x%04X",
               (uint16_t)(l.set.sum_stored + 1), l.set.sum_stored));
    disk_free(d);
}

TEST(exfat_name_hash) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, x_greek);
    exd_bad_name_hash(&x, &l);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("/%s: name hash 0x%04X, computed 0x%04X", x_greek,
               (uint16_t)(l.set.hash_stored + 1), l.set.hash_stored));
    disk_free(d);
}

TEST(exfat_secondary_count) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, x_long);                // a stream and 4 name entries
    exd_secondary_count(&x, &l, -1);
    // The path shows the name as far as the set holds it: 3 entries of 15 characters.
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           "/A long file name, longer than thirty characte: secondary count 4 doesn't fit a "
           "name of 51 characters (needs 5)");
    disk_free(d);

    // Under FatFs's minimum: only the stream entry is in the set, so it has no name.
    d = xcopy(&x);
    l = xfind(&x, "README.txt");
    exd_secondary_count(&x, &l, -1);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("/: file entry %u: secondary count 1 (FatFs reads 2 to 18)", l.index));
    disk_free(d);

    // One too many: the next set's File entry cuts it short.
    d = xcopy(&x);
    l = xfind(&x, "README.txt");
    exd_secondary_count(&x, &l, +1);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           "/README.txt: entry set ends after 2 of 3 secondary entries");
    disk_free(d);
}

TEST(exfat_name_length) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir/sub/deeper/deep.txt");
    exd_name_length(&x, &l, 16);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           "/dir/sub/deeper/deep.txt: secondary count 2 doesn't fit a name of 16 characters "
           "(needs 3)");
    disk_free(d);
}

TEST(exfat_valid_length) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir/frag.bin");
    exd_valid_over(&x, &l);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           "/dir/frag.bin: valid data length 18001 is larger than the data length 18000");
    disk_free(d);
}

// The last file written runs past the heap: its clusters up to the heap's end are reached
// but clear in the bitmap.
TEST(exfat_run_past_heap) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, x_last);
    CHECK(l.set.no_fat_chain);
    exd_run_past_heap(&x, &l, 3);
    uint32_t last = x.g.clusters + 1, first = l.set.first_cluster;
    uint32_t n = last - (first + l.set.clusters) + 1;
    EXPECT(d, fmt("2 problems; 0 bytes lost, 0 cross-linked"),
           fmt("/%s: contiguous clusters %u-%u run past the last cluster (%u)", x_last, first,
               last + 3, last),
           x_run("reached but free", first + l.set.clusters, n, 4096));
    CHECK_EQ(big.res.reached_free, n);
    disk_free(d);
}

TEST(exfat_bitmap_entries) {
    exd_t x;
    disk_t *d = xcopy(&x);
    CHECK(exd_no_bitmap(&x));
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked", "/: no allocation bitmap entry");
    disk_free(d);

    d = xcopy(&x);
    uint32_t idx;
    CHECK(exd_second_bitmap(&x, &idx));
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("/: allocation bitmap entry %u: a second allocation bitmap entry (FatFs uses the "
               "first)", idx));
    disk_free(d);
}

// The bitmap's chain doesn't end in 0xFFFFFFFF: FatFs refuses the volume.
TEST(exfat_bitmap_not_contiguous) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_dir_t root = {x.g.root_cluster, false};
    uint32_t i;
    CHECK(exd_find_type(&x, root, 0x81, &i));
    uint32_t bm = exd_le32(exd_at(&x, root, i) + 20);
    CHECK_EQ(exd_fat(&x, bm), 0xFFFFFFFF);
    exd_set_fat(&x, bm, 0xFFFFFFF8);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("the allocation bitmap's chain isn't contiguous at cluster %u (FatFs won't mount "
               "the volume)", bm));
    disk_free(d);
}

TEST(exfat_upcase_checksum) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_dir_t root = {x.g.root_cluster, false};
    uint32_t i;
    CHECK(exd_find_type(&x, root, 0x82, &i));
    uint32_t sum = exd_le32(exd_at(&x, root, i) + 4);
    CHECK(exd_bad_upcase_checksum(&x));
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("up-case table checksum 0x%08X, computed 0x%08X", sum + 1, sum));
    disk_free(d);
}

TEST(exfat_boot_region) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_bad_boot_checksum(&x);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked", "boot region checksum wrong (sector 11)");
    disk_free(d);

    d = xcopy(&x);
    exd_backup_differs(&x, 14);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           "backup boot region differs from the main one (sector 14)");
    disk_free(d);

    d = xcopy(&x);
    exd_dirty(&x);
    EXPECT(d, "no problems; volume flagged dirty",
           "note: the volume is flagged dirty (not unmounted cleanly)");
    CHECK(big.res.dirty);
    disk_free(d);
}

// A bit cleared under a file, and bits set for nothing, across a boundary of the tiny window
// (512 clusters a pass): still one run.
TEST(exfat_bitmap_bits) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir/sub/contig.bin");
    uint32_t c = l.set.first_cluster + 10;
    exd_bitmap_bit(&x, c, false);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked", x_run("reached but free", c, 1, 4096));
    CHECK_EQ(big.res.reached_free, 1);
    disk_free(d);

    d = xcopy(&x);
    uint32_t far = 2 + 512 * 20 - 1;
    for (uint32_t k = 0; k < 3; k++)
        exd_bitmap_bit(&x, far + k, true);
    EXPECT(d, "1 problem; 12 KB lost, 0 cross-linked", x_run("lost", far, 3, 4096));
    CHECK_EQ(big.res.lost_clusters, 3);
    disk_free(d);
}

TEST(exfat_unknown_critical) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir/sub");
    uint32_t idx;
    CHECK(exd_unknown_critical(&x, (exd_dir_t){l.set.first_cluster, l.set.no_fat_chain}, &idx));
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("/dir/sub: unknown critical entry type 0x84 (entry %u)", idx));
    disk_free(d);
}

// Two NoFatChain files made to share a cluster: the later one in the walk is named.
TEST(exfat_cross_link) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t a = xfind(&x, "dir/sub/contig.bin"), b = xfind(&x, "README.txt");
    CHECK(b.set.no_fat_chain);
    exd_put32(exd_set_entry(&x, &b, 1) + 20, a.set.first_cluster);
    exd_resum(&x, &b);
    EXPECT(d, "2 problems; 4 KB lost, 1 cross-linked",
           fmt("/README.txt: cross-linked with an earlier entry (at cluster %u)",
               a.set.first_cluster),
           x_run("lost", b.set.first_cluster, 1, 4096));
    disk_free(d);
}

// A later file made to start one cluster early, on an earlier file's last: they share a
// cluster, but not the later one's last, so no entry is named; the count is.
TEST(exfat_cross_link_unnamed) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t a = xfind(&x, x_greek), b = xfind(&x, "日本語のファイル.bin");
    CHECK(a.set.no_fat_chain && b.set.no_fat_chain);
    CHECK_EQ(a.set.clusters, 1);
    CHECK_EQ(b.set.first_cluster, a.set.first_cluster + 1);
    uint8_t *s = exd_set_entry(&x, &b, 1);
    exd_put32(s + 20, a.set.first_cluster);
    exd_put64(s + 24, 2 * 4096);
    exd_put64(s + 8, 2 * 4096);
    exd_resum(&x, &b);
    EXPECT(d, "1 problem; 0 bytes lost, 1 cross-linked", "1 cluster used by more than one entry");
    disk_free(d);
}

static void x_set_length(const exd_t *x, const exd_loc_t *l, uint64_t len) {
    uint8_t *s = exd_set_entry(x, l, 1);
    exd_put64(s + 24, len);
    exd_put64(s + 8, len);
    exd_resum(x, l);
}

TEST(exfat_size_against_chain) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir/frag.bin");
    CHECK(!l.set.no_fat_chain);
    x_set_length(&x, &l, 30000);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           "/dir/frag.bin: 8 clusters for 30000 bytes, chain has 5");
    disk_free(d);

    d = xcopy(&x);
    x_set_length(&x, &l, 5000);
    EXPECT(d, "no problems", "note: /dir/frag.bin: 2 clusters for 5000 bytes, chain has 5");
    CHECK_EQ(big.res.long_chains, 1);
    disk_free(d);
}

TEST(exfat_chain_damage) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir/frag.bin");
    uint32_t c[5];
    CHECK_EQ(xchain(&x, l.set.first_cluster, c, 5), 5);
    exd_set_fat(&x, c[4], c[0]);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked", "/dir/frag.bin: chain loops");
    disk_free(d);

    // Into a free cluster: the rest of the chain is lost.
    d = xcopy(&x);
    uint32_t free_c = x.g.clusters - 10;
    exd_set_fat(&x, c[0], free_c);
    CHECK_EQ(c[1], c[0] + 1);
    CHECK_EQ(c[2], c[1] + 1);
    CHECK_EQ(c[4], c[3] + 1);
    EXPECT(d, "3 problems; 16 KB lost, 0 cross-linked",
           fmt("/dir/frag.bin: chain reaches free cluster %u", free_c),
           x_run("lost", c[1], 2, 4096), x_run("lost", c[3], 2, 4096));
    disk_free(d);

    d = xcopy(&x);
    exd_set_fat(&x, c[0], x.g.clusters + 100);
    EXPECT(d, "3 problems; 16 KB lost, 0 cross-linked",
           fmt("/dir/frag.bin: bad cluster number %u after cluster %u", x.g.clusters + 100, c[0]),
           x_run("lost", c[1], 2, 4096), x_run("lost", c[3], 2, 4096));
    disk_free(d);
}

TEST(exfat_directory_loop) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t dir = xfind(&x, "dir"), deeper = xfind(&x, "dir/sub/deeper");
    exd_loc_t deep = xfind(&x, "dir/sub/deeper/deep.txt");
    exd_put32(exd_set_entry(&x, &deeper, 1) + 20, dir.set.first_cluster);
    exd_resum(&x, &deeper);
    uint32_t a = deeper.set.first_cluster, b = deep.set.first_cluster;
    CHECK(a + 1 != b && b + 1 != a);
    EXPECT(d, "3 problems; 8 KB lost, 0 cross-linked",
           "/dir/sub/deeper: directory loops back to /dir", x_run("lost", a, 1, 4096),
           x_run("lost", b, 1, 4096));
    disk_free(d);
}

// "file number 01 ..." renamed "FILE number 00 ...": the same name as an earlier one's, in
// another case. Its hash and checksum are made right, so only the repeat shows.
TEST(exfat_repeated_name) {
    exd_t x;
    disk_t *d = xcopy(&x);
    exd_loc_t l = xfind(&x, "dir/many/file number 01 with a longer name.txt");
    const char *nm = "FILE number 00 with a longer name.txt";
    uint16_t u[64];
    size_t n = exd_utf16(nm, nm + strlen(nm), u, 64);
    CHECK_EQ(n, l.set.name_len);
    for (size_t i = 0; i < n; i++)
        exd_put16(exd_set_entry(&x, &l, 2 + (uint32_t)(i / 15)) + 2 + 2 * (i % 15), u[i]);
    exd_put16(exd_set_entry(&x, &l, 1) + 4, fsck_exfat_name_hash(u, n, ff_wtoupper));
    exd_resum(&x, &l);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("/dir/many/%s: name repeated in the directory", nm));
    disk_free(d);
}

// Rename the file at `path` (in the base image's copy) to `nm`, of the same length, with its
// set's name hash and checksum made right.
static void x_rename(exd_t *x, const char *path, const char *nm) {
    exd_loc_t l = xfind(x, path);
    uint16_t u[64];
    size_t n = exd_utf16(nm, nm + strlen(nm), u, 64);
    CHECK_EQ(n, l.set.name_len);
    for (size_t i = 0; i < n; i++)
        exd_put16(exd_set_entry(x, &l, 2 + (uint32_t)(i / 15)) + 2 + 2 * (i % 15), u[i]);
    exd_put16(exd_set_entry(x, &l, 1) + 4, fsck_exfat_name_hash(u, n, ff_wtoupper));
    exd_resum(x, &l);
}

// The repeated-name check's key for an ASCII name (namehash() after FatFs's up-case).
static uint32_t check_hash(const char *nm) {
    uint32_t h = NAMEHASH_INIT;
    for (; *nm; nm++)
        h = namehash_step(h, (uint16_t)ff_wtoupper((uint8_t)*nm));
    return h;
}

static const char *many_name(int i) {
    return fmt("file number %02d with a longer name.txt", i);
}

// Repeats among the lowest and the highest hashes of dir/many: in the first range of hashes the
// check builds and in its last (several ranges in test_fsck_small), each reported once.
TEST(exfat_repeats_in_first_and_last_range) {
    int lo = 0, hi = 0;
    for (int i = 1; i < 60; i++) {
        if (check_hash(many_name(i)) < check_hash(many_name(lo)))
            lo = i;
        if (check_hash(many_name(i)) > check_hash(many_name(hi)))
            hi = i;
    }
    int a = lo == 10 || hi == 10 ? 11 : 10, b = lo == 20 || hi == 20 ? 21 : 20;
    char nlo[64], nhi[64];
    snprintf(nlo, sizeof(nlo), "%s", many_name(lo));
    snprintf(nhi, sizeof(nhi), "%s", many_name(hi));
    exd_t x;
    disk_t *d = xcopy(&x);
    x_rename(&x, fmt("dir/many/%s", many_name(a)), nlo);
    x_rename(&x, fmt("dir/many/%s", many_name(b)), nhi);
    EXPECT(d, "2 problems; 0 bytes lost, 0 cross-linked",
           fmt("/dir/many/%s: name repeated in the directory", nlo),
           fmt("/dir/many/%s: name repeated in the directory", nhi));
    CHECK_EQ(big.res.dup_unchecked, 0);
#ifdef FSCK_DUP_SMALL
    CHECK(big.res.dup_rereads >= 4);            // several ranges, then the two comparisons
#endif
    disk_free(d);
}

// Two different names with the same 32-bit key (a pair found by a search over random names):
// counted twice, then told apart by comparing them, so not reported.
TEST(exfat_equal_keys_different_names) {
    const char *n1 = "7xfzt1dqcy51aenjkagzge9tyxou7cbqf.txt";
    const char *n2 = "9pi9sh89khx5qbqat17xhs4ul9rilzhtm.txt";
    CHECK_EQ(check_hash(n1), check_hash(n2));
    CHECK(strcmp(n1, n2) != 0);
    exd_t x;
    disk_t *d = xcopy(&x);
    x_rename(&x, fmt("dir/many/%s", many_name(1)), n1);
    x_rename(&x, fmt("dir/many/%s", many_name(2)), n2);
    EXPECT(d, "no problems", NULL);
    CHECK(big.res.dup_rereads >= 2);            // a sweep counted the key twice, then a comparison
    disk_free(d);
}

// Three copies of one name: each later copy is reported once (the second isn't compared again,
// nor taken as the compared one).
TEST(exfat_three_copies_of_a_name) {
    char nm[64];
    snprintf(nm, sizeof(nm), "%s", many_name(0));
    exd_t x;
    disk_t *d = xcopy(&x);
    x_rename(&x, fmt("dir/many/%s", many_name(1)), nm);
    x_rename(&x, fmt("dir/many/%s", many_name(2)), nm);
    const char *line = fmt("/dir/many/%s: name repeated in the directory", nm);
    EXPECT(d, "2 problems; 0 bytes lost, 0 cross-linked", line, line);
    disk_free(d);
}

// A repeat whose key's first name is another name (the pair with equal keys): n1, n2, n2. The
// first comparison is with n1 and finds nothing; the next, with the first n2, finds the second.
TEST(exfat_repeat_after_another_name_on_its_key) {
    const char *n1 = "7xfzt1dqcy51aenjkagzge9tyxou7cbqf.txt";
    const char *n2 = "9pi9sh89khx5qbqat17xhs4ul9rilzhtm.txt";
    exd_t x;
    disk_t *d = xcopy(&x);
    x_rename(&x, fmt("dir/many/%s", many_name(1)), n1);
    x_rename(&x, fmt("dir/many/%s", many_name(2)), n2);
    x_rename(&x, fmt("dir/many/%s", many_name(3)), n2);
    EXPECT(d, "1 problem; 0 bytes lost, 0 cross-linked",
           fmt("/dir/many/%s: name repeated in the directory", n2));
    disk_free(d);
}

// More names on one key than can each be the compared one (fsck.c's DUP_KEYS, 32; 4 in
// test_fsck_small), here copies of one name: the copies are reported, then the directory is
// noted as not checked, since the names past DUP_KEYS weren't compared with each other.
TEST(exfat_too_many_names_on_one_key) {
#ifdef FSCK_DUP_SMALL
    enum { KEYS = 4 };
#else
    enum { KEYS = 32 };
#endif
    char nm[64];
    snprintf(nm, sizeof(nm), "%s", many_name(0));
    exd_t x;
    disk_t *d = xcopy(&x);
    for (int i = 1; i <= KEYS + 1; i++)                 // KEYS + 2 copies in all
        x_rename(&x, fmt("dir/many/%s", many_name(i)), nm);
    const char *want[KEYS + 3];
    char line[FSCK_LINE_MAX], note[FSCK_LINE_MAX];      // not fmt()'s: its buffers rotate
    snprintf(line, sizeof(line), "/dir/many/%s: name repeated in the directory", nm);
    snprintf(note, sizeof(note), "note: /dir/many: repeated names not checked (more than %d "
             "names share one hash)", KEYS + 1);
    for (int i = 0; i <= KEYS; i++)
        want[i] = line;
    want[KEYS + 1] = note;
    want[KEYS + 2] = NULL;
    expect_full(d, 0, 64, NO_FAIL, want, FSCK_DONE,
                fmt("%d problems; 0 bytes lost, 0 cross-linked; 1 directory not checked for "
                    "repeated names", KEYS + 1));
    CHECK_EQ(big.res.dup_unchecked, 1);
    disk_free(d);
    // KEYS + 1 copies: the last needs no turn as the compared one, so every pair was compared.
    d = xcopy(&x);
    for (int i = 1; i <= KEYS; i++)
        x_rename(&x, fmt("dir/many/%s", many_name(i)), nm);
    want[KEYS] = NULL;
    expect_full(d, 0, 64, NO_FAIL, want, FSCK_DONE,
                fmt("%d problems; 0 bytes lost, 0 cross-linked", KEYS));
    CHECK_EQ(big.res.dup_unchecked, 0);
    disk_free(d);
}

#ifdef FSCK_DUP_SMALL
// A directory too big for the check's work cap (a few hundred names with the tiny sizes, about
// 70,000 on the board): its repeats are noted as not checked, and the summary says so.
TEST(exfat_repeats_not_checked_past_the_cap) {
    vol_t v = make_volume(131072, FM_EXFAT, 1, 0);
    mkdir_ok("big");
    for (int i = 0; i < 400; i++)
        append_file(fmt("big/f%03d", i), 0);
    unmount();
    run_check(&big, v.d, 0, 16384, 100, NO_FAIL);
    run_t *r = &big;
    CHECK_EQ(r->status, FSCK_DONE);
    CHECK_STR(r->res.summary, "no problems found; 1 directory not checked for repeated names");
    CHECK_EQ(r->res.dup_unchecked, 1);
    CHECK_EQ(r->res.problems, 0);
    CHECK_EQ(r->n, 1);
    CHECK(!strncmp(r->lines[0], "note: /big: repeated names not checked (the check stopped after ",
                   64));
    run_check(&tiny, v.d, 0, 64, 1, NO_FAIL);   // the same, one read per step
    CHECK_STR(tiny.res.summary, big.res.summary);
    CHECK_STR(tiny.lines[0], big.lines[0]);
    disk_free(v.d);
}
#endif

TEST(exfat_nested_too_deep) {
    vol_t v = make_volume(131072, FM_EXFAT | FM_SFD, 1, 0);
    char p[256] = "";
    for (int i = 0; i < 65; i++) {
        strcat(p, "/n");
        mkdir_ok(p);
    }
    unmount();
    p[2 * 64] = 0;
    exd_t x;
    CHECK(exd_open(&x, x_sector, v.d, 0, v.d->sectors));
    exd_loc_t last = xfind(&x, "n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/"
                               "n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n/n");
    EXPECT(v.d, "2 problems; 4 KB lost, 0 cross-linked",
           fmt("%s: nested more than 63 levels deep: not read", p),
           x_run("lost", last.set.first_cluster, 1, 4096));
    disk_free(v.d);
}

// --- case folding ---------------------------------------------------------------------------

// FatFs's own image: the case folding agrees with ff_wtoupper() over the ranges it covers.
TEST(upcase_matches_fatfs) {
    unsigned bad = 0;
    for (uint32_t c = 0; c < 0x530; c++) {
        if (c >= 0x180 && c < 0x370)
            continue;
        if (fsck_upcase((uint16_t)c) != ff_wtoupper(c) && bad++ < 5)
            fprintf(stderr, "upcase %04X: %04X, FatFs %04X\n", c, fsck_upcase((uint16_t)c),
                    (unsigned)ff_wtoupper(c));
    }
    CHECK_EQ(bad, 0);
    CHECK_EQ(fsck_upcase(0x4E00), 0x4E00);
}

// --- the interface --------------------------------------------------------------------------

TEST(memory) {
    fsck_io_t io = {read_cb, NULL, NULL, NULL, 1000, NULL};
    CHECK(fsck_new(&io, mem, fsck_state_size() + FSCK_WINDOW_MIN - 1) == NULL);
    CHECK(fsck_new(&io, mem + 1, fsck_state_size() + FSCK_WINDOW_MIN + 7) != NULL);
    CHECK(fsck_new(&io, mem + 1, fsck_state_size() + FSCK_WINDOW_MIN + 6) == NULL);
    io.sectors = 0;
    CHECK(fsck_new(&io, mem, sizeof(mem)) == NULL);
    io.sectors = 1000;
    io.read = NULL;
    CHECK(fsck_new(&io, mem, sizeof(mem)) == NULL);
}

// More problems than FSCK_REPORT_MAX: the lines stop, the count doesn't.
TEST(report_limit) {
    exd_t x;
    disk_t *d = xcopy(&x);
    for (uint32_t i = 0; i < 60; i++) {           // 60 single lost clusters
        uint32_t c = 8000 + 2 * i;
        uint8_t mask, *b = exd_bitmap_byte(&x, c, &mask);
        CHECK(!(*b & mask));
        *b |= mask;
    }
    run_check(&big, d, 0, 16384, 100, NO_FAIL);
    CHECK_EQ(big.n, FSCK_REPORT_MAX);
    CHECK_EQ(big.res.reported, FSCK_REPORT_MAX);
    CHECK_EQ(big.res.problems, 60);
    CHECK_EQ(big.res.notes, 0);
    CHECK(!strcmp(big.res.summary, "60 problems; 240 KB lost, 0 cross-linked"));
    disk_free(d);
}

// The fuzz seeds (written by seeds.py, not FatFs) are clean volumes too.
TEST(fuzz_seeds) {
    static const char *const names[] = {"exfat", "exfat-mbr"};
    static fsck_image_t im;
    static uint8_t buf[16384];
    for (int i = 0; i < 2; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/seed-%s", FSCK_SEEDS_DIR, names[i]);
        FILE *fp = fopen(path, "rb");
        CHECK(fp != NULL);
        if (!fp)
            continue;
        size_t n = fread(buf, 1, sizeof(buf), fp);
        fclose(fp);
        CHECK(n > 1 && n < sizeof(buf));
        fsck_image_parse(&im, buf + 1, n - 1);    // after the fuzz target's selector byte
        fsck_io_t io = {fsck_image_read, NULL, NULL, &im, im.sectors, NULL};
        fsck_t *f = fsck_new(&io, mem, fsck_state_size() + 2048);
        int st;
        while ((st = fsck_step(f, 64)) == FSCK_MORE)
            ;
        const fsck_result_t *res = fsck_result(f);
        CHECK_EQ(st, FSCK_DONE);
        CHECK(!strcmp(res->summary, "no problems"));
        CHECK_EQ(res->notes, 0);
        CHECK_EQ(res->files, 6);
        CHECK_EQ(res->dirs, 2);
        CHECK_EQ(res->kind, FSCK_KIND_EXFAT);
        CHECK(res->passes > 1);
    }
}

TEST_MAIN(
    xbase = make_volume(131072, FM_EXFAT, 1, 0);   // 64 MB, with a partition table
    fill_exfat();
    unmount();
    RUN(fat32_refused);
    RUN(fat16_refused);
    RUN(exfat_not_refused);
    RUN(no_volume);
    RUN(mbr_without_signature);
    RUN(mbr_second_entry);
    RUN(volume_larger_than_device);
    RUN(volume_larger_than_its_partition);
    RUN(read_error);
    RUN(fragments_counted);
    RUN(fragments_line_keeps_a_long_path);
    RUN(long_path_cut);
    RUN(upcase_matches_fatfs);
    RUN(exfat_clean);
    RUN(exfat_clean_no_partition_table);
    RUN(exfat_clean_big_clusters);
    RUN(exfat_clean_gpt);
    RUN(gpt_header_crc_wrong);
    RUN(gpt_volume_larger_than_its_partition);
    RUN(gpt_entry_array_crc_wrong);
    RUN(exfat_subset_upcase);
    RUN(exfat_refused);
    RUN(exfat_set_checksum);
    RUN(exfat_name_hash);
    RUN(exfat_secondary_count);
    RUN(exfat_name_length);
    RUN(exfat_valid_length);
    RUN(exfat_run_past_heap);
    RUN(exfat_bitmap_entries);
    RUN(exfat_bitmap_not_contiguous);
    RUN(exfat_upcase_checksum);
    RUN(exfat_boot_region);
    RUN(exfat_bitmap_bits);
    RUN(exfat_unknown_critical);
    RUN(exfat_cross_link);
    RUN(exfat_cross_link_unnamed);
    RUN(exfat_size_against_chain);
    RUN(exfat_chain_damage);
    RUN(exfat_directory_loop);
    RUN(exfat_repeated_name);
    RUN(exfat_repeats_in_first_and_last_range);
    RUN(exfat_equal_keys_different_names);
    RUN(exfat_three_copies_of_a_name);
    RUN(exfat_repeat_after_another_name_on_its_key);
    RUN(exfat_too_many_names_on_one_key);
#ifdef FSCK_DUP_SMALL
    RUN(exfat_repeats_not_checked_past_the_cap);
#endif
    RUN(exfat_nested_too_deep);
    RUN(memory);
    RUN(report_limit);
    RUN(fuzz_seeds);
    disk_free(xbase.d);
)
