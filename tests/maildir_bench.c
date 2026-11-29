// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Email phase 0 (docs/design/email.md §7, §9.2): what one Maildir folder of many messages
// costs FatFs, on FAT32 and on exFAT, counted in card sectors read and written per operation.
// The host has no card timing; the board's `mdbench` gives real times for the same steps on the
// card it has, and the two together estimate the format the board doesn't have.
//
//     maildir_bench [count [size]]        default 5000 messages of 4096 bytes
//
// Each message is delivered as a sync would: created in tmp/, written, closed, moved to cur/,
// then renamed for a flag change (";2," -> ";2,S"). Then cur/ is listed, names are looked up,
// and every message is deleted. Not a ctest: a measuring tool, run by hand.

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "fsck_disk.h"

#define BUCKET 500                       // ops averaged together at the start and the end
#define CARD_SECTORS 62333952ull         // 29.7 GiB, the size of dev-1's card

typedef struct {
    const char *name;
    uint64_t n;
    uint64_t rd, wr;                     // sectors, all ops
    uint64_t first_rd, first_wr;         // the first BUCKET ops
    uint64_t last_rd, last_wr;           // the last BUCKET ops
    uint64_t max_rd, max_wr;
} phase_t;

static unsigned count = 5000, size = 4096;
static uint8_t data[65536];

static void msg_name(char *out, size_t cap, const char *dir, unsigned i, const char *flags) {
    snprintf(out, cap, "/m/%s/%u.M%06uP0.U%u.sos;2,%s", dir, 1764400000u + i, i, i + 1, flags);
}

static void begin(void) {
    memset(&fsck_disk_io, 0, sizeof(fsck_disk_io));
}

static void end(phase_t *p, unsigned i, unsigned total) {
    uint64_t r = fsck_disk_io.read_sectors, w = fsck_disk_io.write_sectors;
    p->n++;
    p->rd += r;
    p->wr += w;
    if (i < BUCKET) {
        p->first_rd += r;
        p->first_wr += w;
    }
    if (i + BUCKET >= total) {
        p->last_rd += r;
        p->last_wr += w;
    }
    if (r > p->max_rd)
        p->max_rd = r;
    if (w > p->max_wr)
        p->max_wr = w;
}

static void report(const phase_t *p, unsigned total) {
    unsigned b = total < BUCKET ? total : BUCKET;
    printf("  %-8s %6" PRIu64 " ops  sectors/op read %8.1f (first %u: %8.1f, last %u: %8.1f, "
           "max %6" PRIu64 ")  write %5.1f (max %3" PRIu64 ")\n",
           p->name, p->n, (double)p->rd / (double)p->n, b, (double)p->first_rd / b, b,
           (double)p->last_rd / b, p->max_rd, (double)p->wr / (double)p->n, p->max_wr);
}

static int fail(const char *what, const char *path, FRESULT fr) {
    fprintf(stderr, "%s %s: FatFs error %d\n", what, path, (int)fr);
    return 1;
}

static int run(BYTE fmt) {
    fsck_disk_t *d = fsck_disk_format(CARD_SECTORS, fmt, 1, 0);
    if (!d || !fsck_disk_mount(d)) {
        fprintf(stderr, "format/mount failed\n");
        return 1;
    }
    FATFS *fs = fsck_disk_fs();
    printf("%s, %.1f GiB, clusters of %u KB, %u messages of %u bytes\n",
           fmt == FM_EXFAT ? "exFAT" : "FAT32", (double)CARD_SECTORS * 512 / (1u << 30),
           (unsigned)fs->csize * 512 / 1024, count, size);
    f_mkdir("/m");
    f_mkdir("/m/tmp");
    f_mkdir("/m/cur");

    phase_t create = {.name = "create"}, move = {.name = "move"}, flag = {.name = "flag"},
            stat = {.name = "stat"}, del = {.name = "delete"}, list = {.name = "list"};
    char a[128], b[128];
    FRESULT fr;
    for (unsigned i = 0; i < count; i++) {
        FIL f;
        UINT bw;
        msg_name(a, sizeof(a), "tmp", i, "");
        begin();
        if ((fr = f_open(&f, a, FA_CREATE_NEW | FA_WRITE)) != FR_OK)
            return fail("create", a, fr);
        if ((fr = f_write(&f, data, size, &bw)) != FR_OK || bw != size)
            return fail("write", a, fr);
        if ((fr = f_close(&f)) != FR_OK)
            return fail("close", a, fr);
        end(&create, i, count);
        msg_name(b, sizeof(b), "cur", i, "");
        begin();
        if ((fr = f_rename(a, b)) != FR_OK)
            return fail("move", a, fr);
        end(&move, i, count);
    }
    for (unsigned i = 0; i < count; i++) {
        msg_name(a, sizeof(a), "cur", i, "");
        msg_name(b, sizeof(b), "cur", i, "S");
        begin();
        if ((fr = f_rename(a, b)) != FR_OK)
            return fail("flag", a, fr);
        end(&flag, i, count);
    }
    DIR dir;
    FILINFO fi;
    unsigned seen = 0;
    begin();
    if ((fr = f_opendir(&dir, "/m/cur")) != FR_OK)
        return fail("opendir", "/m/cur", fr);
    while (f_readdir(&dir, &fi) == FR_OK && fi.fname[0])
        seen++;
    f_closedir(&dir);
    end(&list, 0, 1);
    unsigned looks = count < BUCKET ? count : BUCKET;
    for (unsigned k = 0; k < looks; k++) {
        unsigned i = (unsigned)((uint64_t)k * count / looks);
        msg_name(a, sizeof(a), "cur", i, "S");
        begin();
        if ((fr = f_stat(a, &fi)) != FR_OK)
            return fail("stat", a, fr);
        end(&stat, k, looks);
    }
    for (unsigned i = 0; i < count; i++) {
        msg_name(a, sizeof(a), "cur", i, "S");
        begin();
        if ((fr = f_unlink(a)) != FR_OK)
            return fail("delete", a, fr);
        end(&del, i, count);
    }
    report(&create, count);
    report(&move, count);
    report(&flag, count);
    report(&stat, looks);
    report(&del, count);
    printf("  list     %u entries: %" PRIu64 " sectors read\n", seen, list.rd);
    fsck_disk_unmount();
    fsck_disk_free(d);
    return seen == count ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc > 1)
        count = (unsigned)strtoul(argv[1], NULL, 10);
    if (argc > 2)
        size = (unsigned)strtoul(argv[2], NULL, 10);
    if (!count || size > sizeof(data)) {
        fprintf(stderr, "usage: maildir_bench [count [size<=65536]]\n");
        return 2;
    }
    memset(data, 'x', sizeof(data));
    return run(FM_FAT32) | run(FM_EXFAT);
}
