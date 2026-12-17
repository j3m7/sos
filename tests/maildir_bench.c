// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Directory tables (#1008, docs/design/dir-table.md §9.2): what one large directory costs FatFs
// per operation with the tables and without, counted in sectors read. Revived from #342's bench
// (commit 75802742) on the host FatFs, which has the tables; dirtable_ff_enable() switches them
// per run and the self-check is off, so the counts are what the board would read.
//
//     maildir_bench [count...]        default 500 2000 5000 6500
//
// Each directory is filled as `tar xf` fills one (each file written as <name>.part, then renamed:
// src/files/tar.c), with dev-1's 37-character names. Then, with the tables off and on (after a
// mount, so the first operation builds the table): a lookup of a missing name, of an existing one,
// a create, a rename in place, a move from tmp/ to cur/, a delete, a full listing, and `rm -r`'s
// deletes in directory order. Under each row, the FAT sectors among those reads (cluster chain
// walks, which the cluster map of §4.7 removes). Not a ctest: a measuring tool, run by hand.

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "files/dirtable.h"
#include "fs/fat/dirtable_ff.h"
#include "fsck_disk.h"

#define DISK_SECTORS (8ull << 20)       // 4 GiB: 32 KB clusters, as on dev-1's card
#define K 64                            // operations averaged per row

static void name_of(char *out, size_t cap, const char *dir, unsigned i) {
    snprintf(out, cap, "/m/%s/%u.M%06uP1005.sosdev1.2S%03u", dir, 1764970000u + i, i, i % 997);
}

static uint64_t reads(void) {
    return fsck_disk_sectors_read[0];
}

// Reads of FAT sectors, apart: the cluster chain walks the map removes (§4.7).
static uint64_t fat_reads;
static void count_fat(LBA_t sec) {
    const FATFS *fs = fsck_disk_fs();
    if (sec >= fs->fatbase && sec < fs->fatbase + fs->fsize) fat_reads++;
}

static void must(FRESULT r, const char *what, const char *path) {
    if (r != FR_OK) {
        fprintf(stderr, "%s %s: FatFs error %d\n", what, path, (int)r);
        exit(1);
    }
}

static void put(const char *path) {
    FIL f;
    UINT bw;
    must(f_open(&f, path, FA_CREATE_NEW | FA_WRITE), "create", path);
    must(f_write(&f, "x", 1, &bw), "write", path);
    must(f_close(&f), "close", path);
}

static void fill(unsigned n) {
    char name[96], part[104];
    must(f_mkdir("/m"), "mkdir", "/m");
    must(f_mkdir("/m/cur"), "mkdir", "/m/cur");
    must(f_mkdir("/m/tmp"), "mkdir", "/m/tmp");
    for (unsigned i = 0; i < n; i++) {
        name_of(name, sizeof name, "cur", i);
        snprintf(part, sizeof part, "%s.part", name);
        put(part);
        must(f_rename(part, name), "rename", part);
    }
}

typedef struct {
    double miss, hit, create, rename, move, del, list, rmr;
    double fat[6];                      // FAT sectors per op: miss, hit, create, rename, move, del
    uint64_t build;
    size_t bytes;
} row_t;

static unsigned rnd_state = 1;
static unsigned rnd(unsigned n) {
    rnd_state = rnd_state * 1103515245u + 12345u;
    return (rnd_state >> 8) % n;
}

static void measure(fsck_disk_t *disk, unsigned n, bool tables, row_t *r) {
    char a[96], b[96], c[FF_LFN_BUF * 3 + 16];
    FILINFO fi;
    uint64_t t;
    dirtable_ff_enable(0, tables);
    fsck_disk_unmount();                        // a mount: no tables yet
    rnd_state = 7;
    if (!fsck_disk_mount(disk))
        exit(1);
    // The first lookup: with the tables, it builds the directory's table (one scan).
    name_of(a, sizeof a, "cur", n + 999999);
    t = reads();
    f_stat(a, &fi);
    r->build = reads() - t;
    r->bytes = dirtable_stats().bytes;
    fat_reads = 0;
    fsck_disk_on_read = count_fat;
    t = reads();
    for (unsigned k = 0; k < K; k++) {
        name_of(a, sizeof a, "cur", n + 1000 + k);
        f_stat(a, &fi);
    }
    r->miss = (double)(reads() - t) / K;
    r->fat[0] = (double)fat_reads / K;
    fat_reads = 0;
    t = reads();
    for (unsigned k = 0; k < K; k++) {
        name_of(a, sizeof a, "cur", rnd(n));
        must(f_stat(a, &fi), "stat", a);
    }
    r->hit = (double)(reads() - t) / K;
    r->fat[1] = (double)fat_reads / K;
    fat_reads = 0;
    t = reads();
    for (unsigned k = 0; k < K; k++) {
        name_of(a, sizeof a, "cur", n + 2000 + k);
        put(a);
    }
    r->create = (double)(reads() - t) / K;
    r->fat[2] = (double)fat_reads / K;
    fat_reads = 0;
    t = reads();
    for (unsigned k = 0; k < K; k++) {
        name_of(a, sizeof a, "cur", n + 2000 + k);
        name_of(b, sizeof b, "cur", n + 3000 + k);
        must(f_rename(a, b), "rename", a);
    }
    r->rename = (double)(reads() - t) / K;
    r->fat[3] = (double)fat_reads / K;
    fat_reads = 0;
    uint64_t moving = 0, fat_moving = 0;
    for (unsigned k = 0; k < K; k++) {
        name_of(a, sizeof a, "tmp", n + 4000 + k);
        name_of(b, sizeof b, "cur", n + 4000 + k);
        put(a);
        t = reads();
        uint64_t f0 = fat_reads;
        must(f_rename(a, b), "move", a);
        moving += reads() - t;
        fat_moving += fat_reads - f0;
    }
    r->move = (double)moving / K;
    r->fat[4] = (double)fat_moving / K;
    fat_reads = 0;
    t = reads();
    for (unsigned k = 0; k < K; k++) {
        name_of(a, sizeof a, "cur", n + 3000 + k);
        must(f_unlink(a), "unlink", a);
    }
    r->del = (double)(reads() - t) / K;
    r->fat[5] = (double)fat_reads / K;
    fsck_disk_on_read = NULL;
    DIR d;
    t = reads();
    must(f_opendir(&d, "/m/cur"), "opendir", "/m/cur");
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {}
    f_closedir(&d);
    r->list = (double)(reads() - t);
    // rm -r: every file deleted in directory order (a listing pass, then each f_unlink()).
    t = reads();
    unsigned deleted = 0;
    for (;;) {
        must(f_opendir(&d, "/m/cur"), "opendir", "/m/cur");
        FRESULT fr = f_readdir(&d, &fi);
        f_closedir(&d);
        if (fr != FR_OK || !fi.fname[0]) break;
        snprintf(c, sizeof c, "/m/cur/%s", fi.fname);
        must(f_unlink(c), "unlink", c);
        if (++deleted == 400) break;            // 400 is enough for the average
    }
    r->rmr = deleted ? (double)(reads() - t) / deleted : 0;
}

int main(int argc, char **argv) {
    static const unsigned def[] = {500, 2000, 5000, 6500};
    unsigned counts[16], nc = 0;
    for (int i = 1; i < argc && nc < 16; i++) counts[nc++] = (unsigned)strtoul(argv[i], NULL, 10);
    if (!nc)
        for (; nc < 4; nc++) counts[nc] = def[nc];
    dirtable_ff_verify(0);
    printf("sectors read per operation in /m/cur, dev-1's names (37 characters), %d ops each\n", K);
    printf("%6s %-7s %7s %8s %8s %8s %8s %8s %8s %8s %8s %7s\n", "files", "tables", "build",
           "miss", "hit", "create", "rename", "move", "delete", "list", "rm -r/f", "KB");
    for (unsigned c = 0; c < nc; c++) {
        fsck_disk_t *disk = fsck_disk_format(DISK_SECTORS, FM_EXFAT, 1, 0);
        if (!disk || !fsck_disk_mount(disk)) return 1;
        dirtable_ff_enable(0, 0);
        fill(counts[c]);
        fsck_disk_unmount();
        fsck_disk_snapshot(disk);
        fsck_disk_attach(disk);
        for (int on = 0; on < 2; on++) {
            row_t r;
            memset(&r, 0, sizeof r);
            fsck_disk_restore(disk);
            if (!fsck_disk_mount(disk)) return 1;
            measure(disk, counts[c], on, &r);
            printf("%6u %-7s %7" PRIu64 " %8.2f %8.2f %8.2f %8.2f %8.2f %8.2f %8.0f %8.2f %7.1f\n",
                   counts[c], on ? "on" : "off", r.build, r.miss, r.hit, r.create, r.rename,
                   r.move, r.del, r.list, r.rmr, (double)r.bytes / 1024);
            printf("%6s %-7s %7s %8.2f %8.2f %8.2f %8.2f %8.2f %8.2f\n", "", "  FAT", "", r.fat[0],
                   r.fat[1], r.fat[2], r.fat[3], r.fat[4], r.fat[5]);
            fsck_disk_unmount();
            dirtable_drop_all();
        }
        fsck_disk_free(disk);
    }
    dirtable_ff_stats_t st = dirtable_ff_stats();
    printf("tables: %u lookups, %u absent, %u found, %u key collisions (%.2f%% of lookups), "
           "%u stale\n", st.lookups, st.absent, st.hits, st.collisions,
           st.lookups ? 100.0 * st.collisions / st.lookups : 0.0, st.stale);
    return 0;
}
