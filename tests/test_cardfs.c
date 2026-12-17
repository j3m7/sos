// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/fs/fat/cardfs.c over real FatFs (#969, docs/design/exfat-only.md): SOS uses exFAT cards only.
// A FAT32 card (and FAT16) mounts in FatFs but is refused by the rule mount() applies, with the
// sentence of the design's §7, 3, and mounting it to find that out writes nothing. `sd format`'s
// parameters then make an exFAT card of it, with a partition table, which the rule accepts.

#include <stdio.h>
#include <string.h>

#include "ff.h"

#include "fs/fat/cardfs.h"
#include "fsck_disk.h"
#include "test.h"

#define CHECK_STR(a, b) CHECK(!strcmp((a), (b)))

// Mount `d` as mount() does (f_mount, then the rule) and unmount it again; the volume's type.
// Nothing written meanwhile: the disk's contents are the same afterwards.
static BYTE mount_type(fsck_disk_t *d) {
    fsck_disk_snapshot(d);
    CHECK(fsck_disk_mount(d));
    BYTE t = fsck_disk_fs() ? fsck_disk_fs()->fs_type : 0;
    fsck_disk_unmount();
    uint64_t changed[4];
    CHECK_EQ(fsck_disk_changed(d, changed, 4), 0);
    return t;
}

static void a_fat32_card_is_refused_with_the_sentence(void) {
    fsck_disk_t *d = fsck_disk_fat32(1);
    CHECK(d != NULL);
    BYTE t = mount_type(d);
    CHECK_EQ(t, FS_FAT32);
    CHECK(!cardfs_usable(t));
    char line[256];
    snprintf(line, sizeof(line), CARDFS_REFUSED_FMT, cardfs_name(t));
    CHECK_STR(line, "sd: the card is FAT32; SOS uses exFAT cards only: 'sd format' on the "
                    "console erases and formats it, or format it as exFAT on a computer");
    fsck_disk_free(d);
}

static void a_fat16_card_is_refused_too(void) {
    fsck_disk_t *d = fsck_disk_format(1u << 17, FM_FAT, 1, 0);     // 64 MB: FatFs makes FAT16
    CHECK(d != NULL);
    BYTE t = mount_type(d);
    CHECK_EQ(t, FS_FAT16);
    CHECK(!cardfs_usable(t));
    CHECK_STR(cardfs_name(t), "FAT16");
    fsck_disk_free(d);
}

static uint8_t work[32768];             // as `sd format`'s work area (32 KB)

// The refused FAT32 card through `sd format`'s f_mkfs: exFAT, one partition, accepted.
static void sd_format_makes_a_refused_card_usable(void) {
    fsck_disk_t *d = fsck_disk_fat32(1);
    CHECK(d != NULL);
    CHECK(!cardfs_usable(mount_type(d)));
    MKFS_PARM opt;
    cardfs_mkfs_parm(&opt);
    CHECK_EQ(opt.fmt, FM_EXFAT);
    fsck_disk_attach(d);
    CHECK_EQ(f_mkfs("0:", &opt, work, sizeof(work)), FR_OK);
    fsck_disk_attach(NULL);
    BYTE t = mount_type(d);
    CHECK_EQ(t, FS_EXFAT);
    CHECK(cardfs_usable(t));
    CHECK_STR(cardfs_name(t), "exFAT");
    // A partition table (no FM_SFD) with the one exFAT partition.
    uint8_t mbr[512];
    fsck_disk_get(d, 0, mbr);
    CHECK_EQ(mbr[510], 0x55);
    CHECK_EQ(mbr[511], 0xAA);
    CHECK_EQ(mbr[446 + 4], 0x07);       // exFAT's partition type
    // And files work on it.
    CHECK(fsck_disk_mount(d));
    CHECK(fsck_disk_put_file("/after-format", 5000, 1));
    fsck_disk_unmount();
    fsck_disk_free(d);
}

static void the_names(void) {
    CHECK_STR(cardfs_name(FS_FAT12), "FAT12");
    CHECK_STR(cardfs_name(FS_FAT32), "FAT32");
    CHECK_STR(cardfs_name(0), "?");
    CHECK(!cardfs_usable(0));
}

TEST_MAIN(
    RUN(a_fat32_card_is_refused_with_the_sentence);
    RUN(a_fat16_card_is_refused_too);
    RUN(sd_format_makes_a_refused_card_usable);
    RUN(the_names);
)
