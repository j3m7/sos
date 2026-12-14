// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The FatFs backend's volume (fs/fs_vol.h; #1198 part 2): what src/files/sdcard.c did with
// FatFs itself before. The card's code opens the card (initialization, its kind, the
// encryption layer) and says what happened; this mounts, unmounts and formats FatFs's one
// volume, "0:", and keeps its FATFS (decision Q3 (a): no longer in the SD driver's sd_card_t).
//
// - Mount: f_mount() and the exFAT-only rule (fat/cardfs.c, docs/design/exfat-only.md). A failed
//   or refused volume is unregistered at once, so no later path call mounts a card behind the
//   card's code (#445). A mount counts as a new card (sdcard_count_mount()) before it returns.
// - Words: FatFs's own, FRESULT_str() and the FRESULT, as sdcard.c printed them.
// - Volume: the clusters, and the free ones through freecount_get() (the watchdog fed).
// - Card events: the directory tables' (fat/dirtable_board.c) memory and pressure.

#include "fs/fs_fat_int.h"

#include <stdio.h>

#include "f_util.h"
#include "files/sdcard.h"
#include "fs/fat/cardfs.h"
#include "fs/fat/freecount.h"
#include "fs/fs_fat.h"
#if SOS_HAVE_DIRTABLE
#include "fs/fat/dirtable_board.h"
#endif

#define DRIVE "0:"                      // FF_STR_VOLUME_ID 0: the SD card, physical drive 0

static FATFS fatfs;

static fs_err_t failed(fs_why_t *why, FRESULT fr) {
    if (why)
        *why = (fs_why_t){ FRESULT_str(fr), (int)fr };
    return fs_fat_map(fr);
}

fs_mount_t fs_fat_mount(fs_why_t *why, const char **kind, const char **refusal) {
    FRESULT fr = f_mount(&fatfs, DRIVE, 1);
    if (fr != FR_OK) {
        f_unmount(DRIVE);               // unregister the failed volume
        failed(why, fr);
        return FS_MOUNT_FAILED;
    }
    if (!cardfs_usable(fatfs.fs_type)) {
        // Unregistered: nothing was written (f_mount() only reads).
        *refusal = cardfs_name(fatfs.fs_type);
        f_unmount(DRIVE);
        return FS_MOUNT_REFUSED;
    }
    sdcard_count_mount();               // the layer reads the new card id as this returns
    *kind = cardfs_name(fatfs.fs_type);
    return FS_MOUNTED;
}

void fs_fat_unmount(void) {
    f_unmount(DRIVE);
}

// exFAT over the whole card, a new partition table with one partition (no FM_SFD).
fs_err_t fs_fat_format(void *work, size_t work_len, fs_why_t *why) {
    f_unmount(DRIVE);
    MKFS_PARM opt;
    cardfs_mkfs_parm(&opt);
    FRESULT fr = f_mkfs(DRIVE, &opt, work, (UINT)work_len);
    return fr == FR_OK ? FS_OK : failed(why, fr);
}

// With the free count, FatFs is asked first (freecount_get(), as `sd info` asked f_getfree()):
// a card FatFs saw go uninitialized is remounted there, or gives FatFs's own result. Without
// it, nothing reads the card: the volume as last mounted.
static void describe(fs_volume_t *v, const FATFS *fs) {
    snprintf(v->kind, sizeof(v->kind), "%s", cardfs_name(fs->fs_type));
    v->unit = (uint32_t)fs->csize * FF_MIN_SS;
    v->total = (uint64_t)(fs->n_fatent - 2) * v->unit;
}

fs_err_t fs_fat_volume(fs_volume_t *v, unsigned flags, fs_why_t *why) {
    if (flags & FS_VOLUME_FREE) {
        DWORD free_clusters;
        FATFS *fs;
        FRESULT fr = freecount_get(DRIVE, &free_clusters, &fs);
        if (fr != FR_OK)
            return failed(why, fr);
        describe(v, fs);
        v->free_bytes = (uint64_t)free_clusters * v->unit;
        return FS_OK;
    }
    if (!fatfs.fs_type)                 // nothing mounted: as FatFs says it
        return failed(why, FR_NOT_ENABLED);
    describe(v, &fatfs);
    return FS_OK;
}

void fs_fat_card_event(fs_card_event_t e) {
#if SOS_HAVE_DIRTABLE
    switch (e) {
    case FS_CARD_UP:   dirtable_board_init();     break;
    case FS_CARD_OFF:  dirtable_board_card_off(); break;
    case FS_CARD_POLL: dirtable_board_poll();     break;
    }
#else
    (void)e;
#endif
}

#ifdef SOS_TEST_COMMANDS
uint32_t fs_fat_root_sector(void) {
    if (!fatfs.fs_type)
        return 0;
    return (uint32_t)(fatfs.database + (LBA_t)(fatfs.dirbase - 2) * fatfs.csize);
}
#endif
