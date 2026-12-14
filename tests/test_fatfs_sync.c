// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A failed CTRL_SYNC reaches whoever closes or syncs a file (#494). The board's glue now returns
// the SD driver's sync() answer (src/fs/fat/disk_ioctl.c, __wrap_disk_ioctl); this checks the other
// half on FatFs itself: f_sync() and f_close() of a file with unsynced writes say FR_DISK_ERR
// when the disk refuses the sync, which is what files_sync_if_due() and the log writer's
// append() rely on to say "written".

#include <stdbool.h>
#include <string.h>

#include "ff.h"
#include "fsck_disk.h"
#include "test.h"

TEST(a_failed_sync_fails_f_sync_and_f_close) {
    fsck_disk_t *disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    FIL f;
    UINT n = 0;
    static const char text[] = "a line for the log\n";

    // As it was: a sync that works.
    CHECK_EQ(f_open(&f, "/ok.txt", FA_CREATE_ALWAYS | FA_WRITE), FR_OK);
    CHECK_EQ(f_write(&f, text, sizeof(text) - 1, &n), FR_OK);
    CHECK_EQ(f_sync(&f), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);

    // The driver's sync fails: written, but not known to be on the card.
    CHECK_EQ(f_open(&f, "/bad.txt", FA_CREATE_ALWAYS | FA_WRITE), FR_OK);
    CHECK_EQ(f_write(&f, text, sizeof(text) - 1, &n), FR_OK);
    fsck_disk_sync_fails = true;
    CHECK_EQ(f_sync(&f), FR_DISK_ERR);
    fsck_disk_sync_fails = false;
    CHECK_EQ(f_close(&f), FR_OK);

    // The log writer's way: append, then f_close() as the sync.
    CHECK_EQ(f_open(&f, "/log.txt", FA_OPEN_APPEND | FA_WRITE), FR_OK);
    CHECK_EQ(f_write(&f, text, sizeof(text) - 1, &n), FR_OK);
    fsck_disk_sync_fails = true;
    CHECK_EQ(f_close(&f), FR_DISK_ERR);
    fsck_disk_sync_fails = false;
    // ...and the file is let go all the same (src/fs/fat/fclose_wrap.c): FatFs alone keeps its
    // FF_FS_LOCK slot after a failed sync, and opening it to write again says FR_LOCKED.
    CHECK(f.obj.fs == NULL);
    CHECK_EQ(f_open(&f, "/log.txt", FA_OPEN_APPEND | FA_WRITE), FR_OK);
    CHECK_EQ(f_close(&f), FR_OK);
    // The same for the f_sync() failure above: that file's slot is still held (its FIL is
    // open), and its f_close() now writes nothing and succeeds.

    fsck_disk_unmount();
    fsck_disk_free(disk);
}

TEST_MAIN(
    RUN(a_failed_sync_fails_f_sync_and_f_close);
)
