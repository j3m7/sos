// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// path_is_protected() against the names FatFs itself matches on an exFAT card, the only format
// SOS mounts (docs/design/exfat-only.md): every name FatFs reports for a protected directory is
// protected, and no spelling with a non-ASCII letter opens one (exFAT compares names through its
// up-case table, which folds nothing to ASCII), so path.c's plain ASCII comparison misses none.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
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

// No one-letter non-ASCII spelling of a protected name opens it on exFAT, which compares names
// through its up-case table (no non-ASCII letter folds to ASCII): path.c's ASCII-only comparison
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

int main(void) {
    RUN(protected_directories_are_protected_by_the_names_fatfs_reports);
    RUN(no_non_ascii_spelling_opens_a_protected_directory);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
