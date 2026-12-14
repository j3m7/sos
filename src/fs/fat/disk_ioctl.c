// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// FatFs's CTRL_SYNC, with the driver's answer. The library's glue (lib/sdcard/src/glue.c,
// v3.6.2) calls sync() and returns RES_OK whatever it said, so a failed stop of an open
// multi-block write (CMD25) never reached FatFs: f_sync() and f_close() said FR_OK for bytes the
// card may not have (#494). The link wraps disk_ioctl (CMakeLists.txt) and this answers
// CTRL_SYNC itself, from sdcard_sync(); everything else goes to the library's. SOS has one
// drive, 0.

#include "diskio.h"

#include "files/sdcard.h"

DRESULT __real_disk_ioctl(BYTE pdrv, BYTE cmd, void *buff);
DRESULT __wrap_disk_ioctl(BYTE pdrv, BYTE cmd, void *buff);
DRESULT __wrap_disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    if (cmd != CTRL_SYNC)
        return __real_disk_ioctl(pdrv, cmd, buff);
    if (pdrv != 0)
        return RES_PARERR;
    return sdcard_sync() ? RES_OK : RES_ERROR;
}
