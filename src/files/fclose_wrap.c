// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// f_close() that always lets go of the file (#494). FatFs's f_close() syncs first and releases
// the file's FF_FS_LOCK slot only if the sync succeeded. Since CTRL_SYNC reports the SD
// driver's answer (src/files/sdcard.c), a sync can fail, and nearly every caller drops its FIL
// after f_close() whatever it returned: each failure would hold one of the 16 slots until the
// card is mounted again, and the file couldn't be opened for writing meanwhile (FR_LOCKED).
// A failed sync has already cleared the file's "modified" flag, so a second f_close() normally
// writes nothing and releases the slot. The first result is returned: the caller still learns
// that its data may not be on the card. Linked with -Wl,--wrap=f_close (CMakeLists.txt, and
// tests/CMakeLists.txt for test_fatfs_sync).

#include "ff.h"

#include "files/logreaders.h"

FRESULT __real_f_close(FIL *fp);
FRESULT __wrap_f_close(FIL *fp);

FRESULT __wrap_f_close(FIL *fp) {
    if (logreaders_close(fp))                // a log file's reader: holds no slot (logreaders.c)
        return FR_OK;
    FRESULT r = __real_f_close(fp);
    if (r != FR_OK && r != FR_INVALID_OBJECT && fp->obj.fs)
        (void)__real_f_close(fp);           // still open: once more, to release it
    return r;
}
