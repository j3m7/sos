// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// mail_folder_same() against FatFs itself (#419 review): two folder names FAT would take for one
// directory must be "the same", and two it keeps apart must not be. For every code point of the
// Basic Multilingual Plane that FatFs's table gives a case partner, and for neighbours that
// aren't partners, both names are made as directories on real FAT32 and exFAT images: FatFs
// refuses the second (FR_EXIST) exactly when mail_folder_same() says they are one.

#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "fsck_disk.h"
#include "mail/folder.h"

#include "test.h"

static size_t utf8(uint32_t c, char *out) {
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xc0 | c >> 6);
        out[1] = (char)(0x80 | (c & 0x3f));
        return 2;
    }
    out[0] = (char)(0xe0 | c >> 12);
    out[1] = (char)(0x80 | (c >> 6 & 0x3f));
    out[2] = (char)(0x80 | (c & 0x3f));
    return 3;
}

static void name(uint32_t c, char out[16]) {
    out[0] = '.';
    out[1] = 'x';
    out[2 + utf8(c, out + 2)] = '\0';
}

static unsigned pairs, apart, skipped, mismatches;

// Make a, then b; does FatFs take them for one directory? Then compare with mail_folder_same().
static void compare(uint32_t ca, uint32_t cb) {
    char a[16], b[16], pa[24], pb[24];
    name(ca, a);
    name(cb, b);
    snprintf(pa, sizeof(pa), "/m/%s", a);
    snprintf(pb, sizeof(pb), "/m/%s", b);
    if (f_mkdir(pa) != FR_OK) {
        skipped++;                              // a name FatFs won't make at all
        return;
    }
    FRESULT fr = f_mkdir(pb);
    bool fat_same = fr == FR_EXIST;
    if (fr != FR_OK && fr != FR_EXIST) {
        f_unlink(pa);
        skipped++;
        return;
    }
    if (fat_same != mail_folder_same(a, b)) {
        if (mismatches++ < 10)
            printf("  U+%04X U+%04X: FatFs %s, mail_folder_same %s\n", (unsigned)ca,
                   (unsigned)cb, fat_same ? "one" : "two", fat_same ? "two" : "one");
    }
    fat_same ? pairs++ : apart++;
    if (!fat_same)
        f_unlink(pb);
    f_unlink(pa);
}

static void run_on(BYTE fmt) {
    fsck_disk_t *d = fmt == FM_EXFAT ? fsck_disk_format(1u << 18, FM_EXFAT, 1, 0)
                                     : fsck_disk_fat32(1);
    CHECK(d != NULL);
    CHECK(fsck_disk_mount(d));
    CHECK(f_mkdir("/m") == FR_OK);
    pairs = apart = skipped = mismatches = 0;
    for (uint32_t c = 0x41; c <= 0xffff; c++) {
        if (c >= 0xd800 && c <= 0xdfff)
            continue;
        uint32_t up = ff_wtoupper(c);
        if (up != c)
            compare(c, up);                     // a case pair
        else if (c % 97 == 0 && c + 1 <= 0xffff && !(c + 1 >= 0xd800 && c + 1 <= 0xdfff))
            compare(c, c + 1);                  // neighbours, a sample: kept apart
    }
    printf("  %s: %u pairs one directory, %u apart, %u names FatFs won't make\n",
           fmt == FM_EXFAT ? "exFAT" : "FAT32", pairs, apart, skipped);
    CHECK_EQ(mismatches, 0);
    CHECK(pairs > 800);                         // 879 with FatFs R0.15
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(case_pairs_match_fatfs_on_fat32) {
    run_on(FM_FAT32);
}

TEST(case_pairs_match_fatfs_on_exfat) {
    run_on(FM_EXFAT);
}

int main(void) {
    RUN(case_pairs_match_fatfs_on_fat32);
    RUN(case_pairs_match_fatfs_on_exfat);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
