// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// path_is_protected() against the names FatFs itself keeps on a FAT32 card: a directory entry
// has its long name and an 8.3 short name, and FatFs opens a path by either. A protected
// directory whose name isn't 8.3 gets a short alias ("~1.ACC" for ".accounts") that names the
// same directory but isn't the protected name (#400 review). Every protected directory is made
// on a real FAT32 image, and every name FatFs reports for it must be protected.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "files/path.h"
#include "fsck_disk.h"

#include "test.h"

// The entry `name` in `dir` (a FatFs path): both its names, joined to `parent` (the SOS path),
// are protected; with `tree`, so is a path below it by the short name (/var and /mail protect
// only themselves, not all that's in them).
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

TEST(protected_directories_have_no_unprotected_alias_on_fat32) {
    fsck_disk_t *disk = fsck_disk_fat32(1);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    CHECK(f_mkdir("/" PATH_PROTECTED_DIR) == FR_OK);
    CHECK(f_mkdir("/" PATH_LOG_PARENT) == FR_OK);
    CHECK(f_mkdir("/" PATH_LOG_PARENT "/" PATH_LOG_DIR) == FR_OK);
    CHECK(f_mkdir("/" PATH_MAIL_PARENT) == FR_OK);
    CHECK(f_mkdir("/" PATH_MAIL_PARENT "/" PATH_MAIL_ACCOUNTS) == FR_OK);
    CHECK(fsck_disk_put_file("/" PATH_MAIL_PARENT "/" PATH_MAIL_ACCOUNTS "/work", 100, 1));

    both_names_protected("/", "", PATH_PROTECTED_DIR, true);
    both_names_protected("/", "", PATH_LOG_PARENT, false);
    both_names_protected("/" PATH_LOG_PARENT, "/" PATH_LOG_PARENT, PATH_LOG_DIR, true);
    both_names_protected("/", "", PATH_MAIL_PARENT, false);
    both_names_protected("/" PATH_MAIL_PARENT, "/" PATH_MAIL_PARENT, PATH_MAIL_ACCOUNTS,
                         true);

    // The trap itself: a dot-name gets an alias that opens the same directory, and the alias
    // isn't the protected name. (This is why the accounts aren't kept in "/mail/.accounts".)
    CHECK(f_mkdir("/mail/.accounts") == FR_OK);
    DIR d;
    FILINFO fi;
    char alias[16] = "";
    CHECK(f_opendir(&d, "/mail") == FR_OK);
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        if (!strcmp(fi.fname, ".accounts"))
            snprintf(alias, sizeof(alias), "%s", fi.altname);
    f_closedir(&d);
    CHECK(!strcmp(alias, "~1.ACC"));
    char p[64];
    snprintf(p, sizeof(p), "/mail/%s/work", alias);
    CHECK(fsck_disk_put_file(p, 10, 2));            // reaches it by the alias
    CHECK(f_stat("/mail/.accounts/work", &fi) == FR_OK);
    CHECK(!path_is_protected("/mail/~1.ACC/work"));     // which the check can't know
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

int main(void) {
    RUN(protected_directories_have_no_unprotected_alias_on_fat32);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
