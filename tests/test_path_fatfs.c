// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// path_is_protected() against the names FatFs itself keeps on a FAT32 card: a directory entry
// has its long name and an 8.3 short name, and FatFs opens a path by either. A protected
// directory whose name isn't 8.3 gets a short alias ("~1.ACC" for ".accounts") that names the
// same directory but isn't the protected name (#400 review; docs/design/fs-layout.md §3). Every protected directory is made
// on a real FAT32 image, and every name FatFs reports for it must be protected.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "files/path.h"
#include "fsck_disk.h"

#include "test.h"

// The entry `name` in `dir` (a FatFs path): both its names, joined to `parent` (the SOS path),
// are protected; with `tree`, so is a path below it by the short name (/var protects only
// itself, not all that's in it).
static void both_names_protected(const char *dir, const char *parent, const char *name,
                                 bool tree) {
    DIR d;
    FILINFO fi;
    int seen = 0;
    CHECK(f_opendir(&d, dir) == FR_OK);
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {
        if (strcmp(fi.fname, name) != 0)
            continue;
        seen++;
        char p[300];
        snprintf(p, sizeof(p), "%s/%s", parent, fi.fname);
        CHECK(path_is_protected(p));
        snprintf(p, sizeof(p), "%s/%s", parent, fi.altname);
        if (!path_is_protected(p))
            printf("  %s: the short name %s isn't protected\n", name, fi.altname);
        CHECK(path_is_protected(p));
        snprintf(p, sizeof(p), "%s/%s/x", parent, fi.altname);
        CHECK(!tree || path_is_protected(p));
    }
    f_closedir(&d);
    CHECK_EQ(seen, 1);
}

// The short name FatFs gave `name` in `dir`.
static void alias_of(const char *dir, const char *name, char *out, size_t cap) {
    DIR d;
    FILINFO fi;
    out[0] = '\0';
    CHECK(f_opendir(&d, dir) == FR_OK);
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        if (!strcmp(fi.fname, name))
            snprintf(out, cap, "%s", fi.altname);
    f_closedir(&d);
}

TEST(protected_directories_have_no_unprotected_alias_on_fat32) {
    fsck_disk_t *disk = fsck_disk_fat32(1);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    CHECK(f_mkdir("/" PATH_SYS_DIR) == FR_OK);
    CHECK(f_mkdir("/" PATH_SYS_DIR "/log") == FR_OK);
    CHECK(f_mkdir("/" PATH_VAR_DIR) == FR_OK);
    CHECK(f_mkdir("/" PATH_VAR_DIR "/" PATH_CONF_DIR) == FR_OK);
    CHECK(f_mkdir("/" PATH_VAR_DIR "/" PATH_CONF_DIR "/mail") == FR_OK);
    CHECK(fsck_disk_put_file("/" PATH_VAR_DIR "/" PATH_CONF_DIR "/mail/work", 100, 1));

    both_names_protected("/", "", PATH_SYS_DIR, true);
    both_names_protected("/", "", PATH_VAR_DIR, false);
    both_names_protected("/" PATH_VAR_DIR, "/" PATH_VAR_DIR, PATH_CONF_DIR, true);

    // Below a protected directory a long name is fine: its alias is under the same protected
    // directory, so the rule covers it too.
    CHECK(fsck_disk_put_file("/var/conf/mail/a-long-account", 10, 3));
    char alias[16];
    alias_of("/var/conf/mail", "a-long-account", alias, sizeof(alias));
    CHECK(alias[0] != '\0');
    char p[64];
    snprintf(p, sizeof(p), "/var/conf/mail/%s", alias);
    CHECK(path_is_protected(p));
    CHECK(f_mkdir("/sys/a-long-directory") == FR_OK);
    alias_of("/sys", "a-long-directory", alias, sizeof(alias));
    snprintf(p, sizeof(p), "/sys/%s/x", alias);
    CHECK(path_is_protected(p));

    // The trap itself, why every protected name is 8.3: a dot-name gets an alias that opens the
    // same directory, and the alias isn't the name. A protected ".conf" would be open by
    // "~1.CON". Shown on an unprotected directory, where it's harmless.
    CHECK(f_mkdir("/var/.accounts") == FR_OK);
    alias_of("/var", ".accounts", alias, sizeof(alias));
    CHECK(!strcmp(alias, "~1.ACC"));
    snprintf(p, sizeof(p), "/var/%s/work", alias);
    CHECK(fsck_disk_put_file(p, 10, 2));            // reaches it by the alias
    FILINFO fi;
    CHECK(f_stat("/var/.accounts/work", &fi) == FR_OK);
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

// On FAT32 a name is also matched by its 8.3 form, which FatFs makes through the code page's
// upper-case table. Every one-letter spelling that FatFs resolves to a protected directory is
// protected; on exFAT there is none (names are compared by their long form only).
TEST(folded_8_3_spellings_of_protected_directories_are_protected) {
    fsck_disk_t *disk = fsck_disk_fat32(1);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    CHECK_EQ(every_respelling_protected(), 7);      // y: U+00FF; a: U+00E0-E2; o: U+00F2-F4
    CHECK(path_is_protected("/v\xc3\xa0r/c\xc3\xb4nf/tls/roots.pem"));   // two letters at once
    CHECK(path_is_protected("/S\xc3\xbfS/log"));
    CHECK(!path_is_protected("/s\xc3\xbds/log"));   // U+00FD: no ASCII 8.3 form
    CHECK(!path_is_protected("/var/m\xc3\xa0il"));
    fsck_disk_unmount();
    fsck_disk_free(disk);

    // A card with no /sys yet: a directory made by such a spelling gets the short name SYS,
    // which /sys then opens: making it is refused as /sys is.
    disk = fsck_disk_fat32(1);
    CHECK(fsck_disk_mount(disk));
    CHECK(f_mkdir("/s\xc3\xbfs") == FR_OK);
    FILINFO fi;
    CHECK(f_stat("/" PATH_SYS_DIR, &fi) == FR_OK);
    CHECK(path_is_protected("/s\xc3\xbfs"));
    fsck_disk_unmount();
    fsck_disk_free(disk);

    disk = fsck_disk_format(64 * 2048, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    CHECK_EQ(every_respelling_protected(), 0);
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

int main(void) {
    RUN(protected_directories_have_no_unprotected_alias_on_fat32);
    RUN(folded_8_3_spellings_of_protected_directories_are_protected);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
