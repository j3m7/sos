// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// path_is_protected() against the names FatFs itself matches on an exFAT card, the only format
// SOS mounts (docs/design/exfat-only.md): every name FatFs reports for a protected directory is
// protected, and no spelling with a non-ASCII letter opens one (FatFs compares exFAT names
// through ff_wtoupper(), which folds nothing to ASCII), so path.c's ASCII comparison misses none.
//
// Also SOS's fix to FatFs's dir_next() (#1083, lib/fatfs/SOS-CHANGES.md): a name that stretches
// an exFAT directory by two clusters, judged by the directory's size and `sd check`'s checker.
// The checker's part of the judge goes with the checker (phase 4's step 3); the case goes with
// this file in step 5.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "files/fsck.h"
#include "files/path.h"
#include "fsck_disk.h"

#include "test.h"

// The entry `name` in `dir` (a FatFs path) as FatFs reports it, joined to `parent` (the SOS
// path), is protected; with `tree`, so is a path below it (/var protects only itself).
static void name_protected(const char *dir, const char *parent, const char *name, bool tree) {
    DIR d;
    FILINFO fi;
    int seen = 0;
    CHECK(f_opendir(&d, dir) == FR_OK);
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        if (strcmp(fi.fname, name) != 0)
            continue;
        seen++;
        CHECK(fi.altname[0] == '\0');                  // exFAT has no 8.3 name
        char p[300];
        snprintf(p, sizeof(p), "%s/%s", parent, fi.fname);
        CHECK(path_is_protected(p));
        snprintf(p, sizeof(p), "%s/%s/x", parent, fi.fname);
        CHECK(!tree || path_is_protected(p));
    }
    f_closedir(&d);
    CHECK_EQ(seen, 1);
}

TEST(protected_directories_are_protected_by_the_names_fatfs_reports) {
    fsck_disk_t *disk = fsck_disk_format(64 * 2048, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    CHECK(f_mkdir("/" PATH_SYS_DIR) == FR_OK);
    CHECK(f_mkdir("/" PATH_SYS_DIR "/log") == FR_OK);
    CHECK(f_mkdir("/" PATH_VAR_DIR) == FR_OK);
    CHECK(f_mkdir("/" PATH_VAR_DIR "/" PATH_CONF_DIR) == FR_OK);
    name_protected("/", "", PATH_SYS_DIR, true);
    name_protected("/", "", PATH_VAR_DIR, false);
    name_protected("/" PATH_VAR_DIR, "/" PATH_VAR_DIR, PATH_CONF_DIR, true);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// `c` as UTF-8 into out (BMP, no surrogates); its length.
static size_t utf8(unsigned c, char *out) {
    if (c < 0x800) {
        out[0] = (char)(0xC0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    out[0] = (char)(0xE0 | c >> 12);
    out[1] = (char)(0x80 | (c >> 6 & 0x3F));
    out[2] = (char)(0x80 | (c & 0x3F));
    return 3;
}

// Every spelling of `path` with one letter of its component at [at, at + len) replaced by a
// non-ASCII BMP character: whenever FatFs opens it (it is the same entry), it is protected.
// Returns how many FatFs opened.
static int respellings_protected(const char *path, size_t at, size_t len) {
    int found = 0;
    for (size_t i = at; i < at + len; i++)
        for (unsigned c = 0x80; c < 0x10000; c++) {
            if (c >= 0xD800 && c < 0xE000)
                continue;
            char p[64];
            memcpy(p, path, i);
            size_t n = utf8(c, p + i);
            snprintf(p + i + n, sizeof(p) - i - n, "%s", path + i + 1);
            FILINFO fi;
            if (f_stat(p, &fi) != FR_OK)
                continue;
            found++;
            if (!path_is_protected(p))
                printf("  U+%04X: resolves to %s, not protected\n", c, path);
            CHECK(path_is_protected(p));
        }
    return found;
}

static int every_respelling_protected(void) {
    CHECK(f_mkdir("/" PATH_SYS_DIR) == FR_OK || f_stat("/" PATH_SYS_DIR, NULL) == FR_OK);
    CHECK(f_mkdir("/" PATH_SYS_DIR "/log") == FR_OK);
    CHECK(f_mkdir("/" PATH_VAR_DIR) == FR_OK);
    CHECK(f_mkdir("/" PATH_VAR_DIR "/" PATH_CONF_DIR) == FR_OK);
    CHECK(fsck_disk_put_file("/" PATH_SYS_DIR "/log/auth.log", 100, 1));
    int found = respellings_protected("/" PATH_SYS_DIR "/log/auth.log", 1, strlen(PATH_SYS_DIR));
    found += respellings_protected("/" PATH_VAR_DIR, 1, strlen(PATH_VAR_DIR));
    found += respellings_protected("/" PATH_VAR_DIR "/" PATH_CONF_DIR,
                                   2 + strlen(PATH_VAR_DIR), strlen(PATH_CONF_DIR));
    return found;
}

// No one-letter non-ASCII spelling of a protected name opens it on exFAT, where FatFs compares
// names through ff_wtoupper() (no non-ASCII letter folds to ASCII): path.c's ASCII-only comparison
// misses nothing. A directory made by such a spelling is another directory, not protected.
TEST(no_non_ascii_spelling_opens_a_protected_directory) {
    fsck_disk_t *disk = fsck_disk_format(64 * 2048, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    CHECK_EQ(every_respelling_protected(), 0);
    CHECK(f_mkdir("/s\xc3\xbfs") == FR_OK);
    FILINFO fi;
    CHECK(f_stat("/s\xc3\xbfs", &fi) == FR_OK);
    CHECK(!path_is_protected("/s\xc3\xbfs"));
    CHECK(path_is_protected("/S\x59S/log"));       // ASCII, in any case
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

// ---------------------------------------------------------------- #1083: dir_next()'s stretch

// sd check's problem lines, so a failure says what it found.
static void fsck_line(void *ctx, const char *line) {
    (void)ctx;
    if (strncmp(line, "note: ", 6)) fprintf(stderr, "sd check: %s\n", line);
}

// sd check's checker on an unmounted image: no problems.
static void check_clean(fsck_disk_t *dk) {
    static uint8_t mem[64 * 1024];
    fsck_io_t io = {fsck_disk_read, fsck_line, NULL, dk, fsck_disk_sectors(dk), ff_wtoupper};
    fsck_t *f = fsck_new(&io, mem, sizeof mem);
    CHECK(f != NULL);
    int st = FSCK_MORE;
    while (f && (st = fsck_step(f, 4096)) == FSCK_MORE) {}
    CHECK_EQ(st, FSCK_DONE);
    if (f) CHECK_EQ(fsck_result(f)->problems, 0);
}

// #1083: with 512 B clusters (16 entries), a full directory and a 255-character name (an entry
// set of 19) stretch the directory by two clusters. Unfixed FatFs (R0.15, and R0.16) failed in two
// ways: a contiguous directory or the root gave FR_INT_ERR and lost a cluster (the root's chain
// then reached a free cluster), and a fragmented one grew by one cluster, its set's last entries
// past its size (sd check: a cut set). The size is the one f_opendir() loads from the directory's
// entry in its parent, as other systems read it.
static void long_name_in(const char *dir, unsigned clusters) {
    char p[300];
    size_t n = (size_t)snprintf(p, sizeof p, "%s/", dir);
    for (unsigned i = 0; i < 255; i++) p[n + i] = (char)('a' + i % 26);
    p[n + 255] = 0;
    FIL f;
    CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
    f_close(&f);
    FILINFO fi;
    CHECK_EQ(f_stat(p, &fi), FR_OK);
    if (clusters) {
        DIR d;
        CHECK_EQ(f_opendir(&d, dir), FR_OK);
        CHECK_EQ(d.obj.objsize, clusters * 512);
        CHECK_EQ(d.obj.stat & 4, 0);
        f_closedir(&d);
    }
}

// The shape of a directory's chain as its entry says: 2 contiguous (no FAT chain), 0 FAT chain.
static int chain_shape(const char *dir) {
    DIR d;
    CHECK_EQ(f_opendir(&d, dir), FR_OK);
    int st = d.obj.stat;
    f_closedir(&d);
    return st;
}

// 16 sets of 3 entries: three clusters, full.
static void fill_three_clusters(const char *dir) {
    char p[32];
    for (unsigned i = 0; i < 16; i++) {
        snprintf(p, sizeof p, "%s/f%02u", dir, i);
        FIL f;
        CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
        f_close(&f);
    }
    DIR d;
    CHECK_EQ(f_opendir(&d, dir), FR_OK);
    CHECK_EQ(d.obj.objsize, 3 * 512);
    f_closedir(&d);
}

TEST(a_name_that_stretches_a_directory_by_two_clusters) {
    fsck_disk_t *dk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 512);
    CHECK(dk != NULL);
    CHECK(fsck_disk_mount(dk));
    char p[32];
    // Contiguous: nothing else was allocated while /d grew.
    CHECK_EQ(f_mkdir("/d"), FR_OK);
    fill_three_clusters("/d");
    CHECK_EQ(chain_shape("/d"), 2);
    long_name_in("/d", 5);                      // 48 + 19 entries: five clusters, not four
    // Fragmented: a file's cluster after each of /e's.
    CHECK_EQ(f_mkdir("/e"), FR_OK);
    for (unsigned i = 0; i < 16; i++) {
        snprintf(p, sizeof p, "/e/f%02u", i);
        FIL f;
        CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
        f_close(&f);
        if (i % 5 == 4) {                       // 15 of 16 used: the next set needs a cluster
            snprintf(p, sizeof p, "/x%u", i);
            UINT bw;
            CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
            CHECK_EQ(f_write(&f, p, 1, &bw), FR_OK);
            f_close(&f);
        }
    }
    CHECK_EQ(chain_shape("/e"), 0);
    long_name_in("/e", 5);
    // The root (no size of its own, one cluster when made): sets of 3 until 2 or fewer entries
    // are free at the end of its last cluster, which a long name's 19 leave two clusters short of.
    // The end is where f_readdir() stops: the first never-used entry.
    for (unsigned i = 0;; i++) {
        DIR d;
        FILINFO fi;
        CHECK_EQ(f_opendir(&d, "/"), FR_OK);
        while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {}
        unsigned at = d.dptr / 32 % 16;         // entries used in the last cluster
        f_closedir(&d);
        if (at == 0 || at >= 14) break;
        snprintf(p, sizeof p, "/r%u", i);
        FIL f;
        CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
        f_close(&f);
    }
    long_name_in("", 0);
    fsck_disk_unmount();
    check_clean(dk);
    fsck_disk_free(dk);
}

int main(void) {
    RUN(protected_directories_are_protected_by_the_names_fatfs_reports);
    RUN(no_non_ascii_spelling_opens_a_protected_directory);
    RUN(a_name_that_stretches_a_directory_by_two_clusters);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
