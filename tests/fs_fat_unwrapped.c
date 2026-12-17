// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the file layer's FatFs backend (src/fs/fs_fat.c) needs in a host test on real FatFs
// (tests/fsck_disk.c) that doesn't link FatFs's calls through the firmware's wraps. fs_fat.c
// calls logreaders.c and fattime.c, whose wrappers call FatFs through __real_f_open() and the
// rest, which only -Wl,--wrap gives. Here each __real_ is the plain call, weak, so that a test
// built with some of the wraps would get the linker's instead (none is since step 2's
// test_logreaders_cmds moved to the card in memory);
// their __wrap_ functions are then never called, and FatFs runs as the test had it before. A
// close with a time is then dated by the clock, not the time asked: only fattime.c's wrap of
// get_fattime() reads the pinned date.
//
// Also freecount.c's watchdog, weak too for a test that has its own.

#include <stdint.h>

#include "ff.h"

#include "core/wdog.h"

#define WEAK __attribute__((weak))

FRESULT __real_f_open(FIL *fp, const TCHAR *path, BYTE mode);
FRESULT __real_f_close(FIL *fp);
FRESULT __real_f_unlink(const TCHAR *path);
FRESULT __real_f_rename(const TCHAR *path_old, const TCHAR *path_new);
FRESULT __real_f_truncate(FIL *fp);
FRESULT __real_f_read(FIL *fp, void *buff, UINT btr, UINT *br);
FRESULT __real_f_lseek(FIL *fp, FSIZE_t ofs);
TCHAR *__real_f_gets(TCHAR *buff, int len, FIL *fp);
uint32_t __real_get_fattime(void);

WEAK FRESULT __real_f_open(FIL *fp, const TCHAR *path, BYTE mode) {
    return f_open(fp, path, mode);
}

WEAK FRESULT __real_f_close(FIL *fp) {
    return f_close(fp);
}

WEAK FRESULT __real_f_unlink(const TCHAR *path) {
    return f_unlink(path);
}

WEAK FRESULT __real_f_rename(const TCHAR *path_old, const TCHAR *path_new) {
    return f_rename(path_old, path_new);
}

WEAK FRESULT __real_f_truncate(FIL *fp) {
    return f_truncate(fp);
}

WEAK FRESULT __real_f_read(FIL *fp, void *buff, UINT btr, UINT *br) {
    return f_read(fp, buff, btr, br);
}

WEAK FRESULT __real_f_lseek(FIL *fp, FSIZE_t ofs) {
    return f_lseek(fp, ofs);
}

WEAK TCHAR *__real_f_gets(TCHAR *buff, int len, FIL *fp) {
    return f_gets(buff, len, fp);
}

WEAK uint32_t __real_get_fattime(void) {
    return get_fattime();
}

WEAK void wdog_feed(void) {
}
