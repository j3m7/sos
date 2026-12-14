// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Directory tables (#1008, docs/design/dir-table.md §9.3): the differential test's driver fed by
// bytes. Two RAM disks are mounted at once, "0:" with the tables on and "1:" with them off; each
// operation runs on both and must give the same result, and the two images must be equal at the
// end. The host FatFs has SOS_DIRTABLE_VERIFY, so every table answer, hint and cluster map jump
// is also checked against a scan (a difference aborts). The first byte picks the cluster size
// (512 B: maps with many entries and a doubled stride; 4 KB; 32 KB) and the budget.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "files/dirtable.h"
#include "fs/fat/dirtable_ff.h"
#include "fs/fat/ffx.h"
#include "fsck_disk.h"
#include "fuzz.h"

#define NDIRS 3

static const char *const dname[NDIRS] = {"a", "b", "c"};

static void *e_alloc(size_t n) { return malloc(n); }
static void e_release(void *p) { free(p); }
static size_t e_largest(void) { return (size_t)1 << 30; }
static size_t e_reserve(void) { return 0; }
static uint32_t now;
static uint32_t e_now(void) { return now += 1000; }    // the idle release runs now and then
static const dirtable_env_t env = {e_alloc, e_release, e_largest, e_reserve, e_now, NULL, false};
static fsck_disk_t *disk[2];

static void path_of(char *out, size_t cap, int vol, int d, const char *name) {
    if (name) snprintf(out, cap, "%d:/%s/%s", vol, dname[d], name);
    else snprintf(out, cap, "%d:/%s", vol, dname[d]);
}

// Names that share their first units (one NameHash bucket, §6) and long ones (several entries).
// Bytes 0xC0 and up give non-ASCII names in pairs that differ only in case as FatFs up-cases them
// (Latin-1, Greek, Cyrillic), and two with characters that are their own upper case, ß and CJK
// (#1035): one of a pair finds, and refuses as new, the other.
static void name_of(char *out, size_t cap, unsigned b, unsigned long_name) {
    static const char *const pair[8] = {"\u00e9t\u00e9", "\u00c9T\u00c9", "\u03c9\u03bc\u03b5\u03b3\u03b1",
        "\u03a9\u039c\u0395\u0393\u0391", "\u0436\u0443\u043a", "\u0416\u0423\u041a", "stra\u00dfe", "\u4e2d\u6587"};
    if (b >= 0xC0) snprintf(out, cap, "%s-%u%s", pair[b % 8], (b - 0xC0) / 8,
                            long_name ? "-and-a-longer-tail-that-takes-entries" : "");
    else if (long_name) snprintf(out, cap, "%03u-a-longer-name-that-takes-a-few-entries-%u", b, b * 7);
    else snprintf(out, cap, "n%u", b);
}

static void differ(const char *what, FRESULT r0, FRESULT r1) {
    fprintf(stderr, "fuzz_dirtable: %s gave %d with tables, %d without\n", what, r0, r1);
    abort();
}

static FRESULT both_create(int d, const char *name, BYTE mode, unsigned size) {
    FRESULT r[2];
    for (int v = 0; v < 2; v++) {
        char p[320];
        path_of(p, sizeof p, v, d, name);
        FIL f;
        r[v] = f_open(&f, p, mode | FA_WRITE);
        if (r[v] == FR_OK) {
            static const char buf[64] = "data";
            UINT bw;
            FRESULT w = f_write(&f, buf, size, &bw);
            FRESULT c = f_close(&f);
            if (w != FR_OK) r[v] = w;
            else if (c != FR_OK) r[v] = c;
        }
    }
    if (r[0] != r[1]) differ("create", r[0], r[1]);
    return r[0];
}

static FRESULT both_path(FRESULT (*fn)(const TCHAR *), int d, const char *name, const char *what) {
    FRESULT r[2];
    for (int v = 0; v < 2; v++) {
        char p[320];
        path_of(p, sizeof p, v, d, name);
        r[v] = fn(p);
    }
    if (r[0] != r[1]) differ(what, r[0], r[1]);
    return r[0];
}

static FRESULT stat_path(const TCHAR *p) {
    FILINFO fi;
    return f_stat(p, &fi);
}

static void both_rename(int d, const char *from, int d2, const char *to) {
    FRESULT r[2];
    for (int v = 0; v < 2; v++) {
        char p[320], q[320];
        path_of(p, sizeof p, v, d, from);
        path_of(q, sizeof q, v, d2, to);
        r[v] = f_rename(p, q);
    }
    if (r[0] != r[1]) differ("rename", r[0], r[1]);
}

// Lists d on both volumes, from the start, or (seek >= 0) from ffx_dir_seek(seek) (#1036): the
// cluster map's jump and the chain's walk must land alike, and the first entry after the seek must
// be the first whose set starts at or after `seek`, as reading up to it finds. FR_INT_ERR (past
// the end): both rewind and list from the start.
static void both_list(int d, long seek) {
    DIR dir[2];
    FRESULT r[2];
    char p[2][16];
    for (int v = 0; v < 2; v++) {
        path_of(p[v], sizeof p[v], v, d, NULL);
        r[v] = f_opendir(&dir[v], p[v]);
    }
    if (r[0] != r[1]) differ("opendir", r[0], r[1]);
    if (r[0] != FR_OK) return;
    if (seek >= 0) {
        for (int v = 0; v < 2; v++) r[v] = ffx_dir_seek(&dir[v], (DWORD)seek);
        if (r[0] != r[1]) differ("seek", r[0], r[1]);
        if (seek % 32 && r[0] != FR_INVALID_PARAMETER) differ("seek unaligned", r[0], FR_INVALID_PARAMETER);
        if (r[0] == FR_OK) {                            // the read-up's answer, on volume 1's own DIR
            DIR up;
            FILINFO fu, fs;
            if (f_opendir(&up, p[1]) != FR_OK) abort();
            while (f_readdir(&up, &fu) == FR_OK && fu.fname[0] && up.blk_ofs < (DWORD)seek) {}
            f_closedir(&up);
            DIR at = dir[1];                            // a copy: the listing below goes on from the seek
            FRESULT ra = f_readdir(&at, &fs);
            if (ra != FR_OK || strcmp(fs.fname, fu.fname)) differ("seek vs read-up", ra, FR_INT_ERR);
        } else {
            for (int v = 0; v < 2; v++) r[v] = f_rewinddir(&dir[v]);
            if (r[0] != r[1]) differ("rewind", r[0], r[1]);
            if (r[0] != FR_OK) return;
        }
    }
    for (;;) {
        FILINFO fi[2];
        for (int v = 0; v < 2; v++) r[v] = f_readdir(&dir[v], &fi[v]);
        if (r[0] != r[1]) differ("readdir", r[0], r[1]);
        if (r[0] != FR_OK || !fi[0].fname[0]) break;
        if (strcmp(fi[0].fname, fi[1].fname)) differ("readdir name", FR_OK, FR_INT_ERR);
    }
    for (int v = 0; v < 2; v++) f_closedir(&dir[v]);
}

// Deletes everything in d (files and the subdirectories' contents), then d itself, then makes d
// again with its first cluster after `near` (FatFs allocates onward from last_clst): at its old
// start cluster (a stale map keyed by it would send FatFs to the old clusters) or in free space,
// where empty files then grow it contiguous until data files interleave (§4.7).
static void both_remake(int d, int at_old) {
    char p[16], inner[FF_LFN_BUF + 4];
    path_of(p, sizeof p, 0, d, NULL);
    DIR dir;
    if (f_opendir(&dir, p) != FR_OK) return;
    DWORD old = dir.obj.sclust;
    f_closedir(&dir);
    static char names[256][FF_LFN_BUF + 1];
    for (unsigned n = 1; n;) {                      // in batches, until it is empty
        if (f_opendir(&dir, p) != FR_OK) return;
        FILINFO fi;
        n = 0;
        while (n < 256 && f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) snprintf(names[n++], sizeof names[0], "%s", fi.fname);
        f_closedir(&dir);
        for (unsigned i = 0; i < n; i++) {
            snprintf(inner, sizeof inner, "%.*s/x", (int)sizeof inner - 3, names[i]);   // what subdirectories hold
            both_path(f_unlink, d, inner, "unlink inner");
            if (both_path(f_unlink, d, names[i], "unlink") != FR_OK) return;
        }
    }
    if (both_path(f_unlink, d, NULL, "rmdir") != FR_OK) return;
    DWORD near = at_old ? old - 1 : fsck_disk_fs()->n_fatent / 4 * 3;
    fsck_disk_fs()->last_clst = near;                // the same on both: the images stay equal
    fsck_disk_fs1()->last_clst = near;
    both_path(f_mkdir, d, NULL, "mkdir");
}

static void run(const uint8_t *data, size_t size) {
    static const DWORD au[3] = {512, 4096, 32768};
    // Images about as small as each cluster size allows, 2.5 MB for 512 B and 4 KB (exFAT's
    // smallest is just over 2 MB) and 16 MB for 32 KB: about 600 to 5,000 clusters. Formatting and
    // comparing the images is most of an input's time. 64-sector alignment, as `sd format`'s
    // 8192 would leave no room for the data.
    static const uint64_t sectors[3] = {5120, 5120, 1u << 15};
    static const size_t budget[3] = {DT_BUDGET, 6 * 1024, 4 * 1024};
    uint8_t setup = fuzz_byte(&data, &size);
    dirtable_init(&env);                                // a fresh module for every input
    dirtable_set_budget(budget[setup / 3 % 3]);
    for (int v = 0; v < 2; v++) {
        disk[v] = fsck_disk_format_aligned(sectors[setup % 3], FM_EXFAT, 1, au[setup % 3], 64);
        if (!disk[v]) abort();
    }
    if (!fsck_disk_mount(disk[0]) || !fsck_disk_mount1(disk[1])) abort();
    dirtable_ff_enable(0, 1);
    dirtable_ff_enable(1, 0);
    for (int d = 0; d < NDIRS; d++) both_path(f_mkdir, d, NULL, "mkdir");
    char name[96], other[112];
    unsigned ops = 0;
    while (size && ops++ < 400) {
        uint8_t op = fuzz_byte(&data, &size), a = fuzz_byte(&data, &size);
        int d = a % NDIRS;
        name_of(name, sizeof name, fuzz_byte(&data, &size), a & 0x80);
        switch (op % 12) {
        case 0: case 1:                                 // create (new, or over one)
            both_create(d, name, (a & 8) ? FA_CREATE_ALWAYS : FA_CREATE_NEW, a & 0x40 ? 0 : 37);
            break;
        case 2:                                         // grow: many empty files (no clusters)
            for (unsigned i = 0; i < 4u + (a & 0x1F); i++) {
                snprintf(other, sizeof other, "%s-%u", name, i);
                both_create(d, other, FA_CREATE_NEW, 0);
            }
            break;
        case 3: case 4:
            both_path(stat_path, d, name, "stat");
            break;
        case 5:
            both_path(f_unlink, d, name, "unlink");
            break;
        case 6: {                                       // rename, in place or to another dir
            name_of(other, sizeof other, fuzz_byte(&data, &size), a & 0x20);
            both_rename(d, name, (a >> 2) % NDIRS, other);
            break;
        }
        case 7:                                         // a subdirectory, sometimes holding x
            if (both_path(f_mkdir, d, name, "mkdir") == FR_OK && (a & 0x10)) {
                snprintf(other, sizeof other, "%s/x", name);
                both_create(d, other, FA_CREATE_NEW, 5);
            }
            break;
        case 8: {                                       // a listing; with 0x10 from a seek
            long seek = -1;
            if (a & 0x10) {
                seek = (long)fuzz_byte(&data, &size) << 8 | fuzz_byte(&data, &size);
                seek = (a & 0x20) ? seek : seek & ~31L;     // mostly aligned
            }
            both_list(d, seek);
            break;
        }
        case 9:                                         // unmount and mount (hook 7)
            fsck_disk_unmount();
            fsck_disk_unmount1();
            if (!fsck_disk_mount(disk[0]) || !fsck_disk_mount1(disk[1])) abort();
            break;
        case 10:
            both_remake(d, a & 0x40);
            break;
        case 11:                                        // pressure, the idle release, a poll
            dirtable_pressure();
            dirtable_poll();
            break;
        }
    }
    fsck_disk_unmount();
    fsck_disk_unmount1();
    if (!fsck_disk_equal(disk[0], disk[1])) {
        fprintf(stderr, "fuzz_dirtable: the images differ\n");
        abort();
    }
    for (int v = 0; v < 2; v++) fsck_disk_free(disk[v]);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    dirtable_ff_verify(1);
    run(data, size);
    return 0;
}
