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

int main(void) {
    RUN(protected_directories_have_no_unprotected_alias_on_fat32);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
