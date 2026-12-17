// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tests/test_fs_layer.c's hooks over the FatFs backend (src/fs/fs_fat.c), for test_fs_layer_fatfs:
// an exFAT RAM disk formatted as `sd format` does (tests/fsck_disk.c), FatFs with the firmware's
// link-time wraps (logreaders.c, fclose_wrap.c, fattime.c), and the backend under the layer.
//
//   - setup(): the disk as it was just formatted (the RAM disk's snapshot put back), mounted
//     again, which is a new card id, as every mount is (sdcard_generation(), below).
//   - Files in and out (hook_put(), hook_get()) through FatFs itself, beside the layer.
//   - A card change: unmounted and mounted again, the same disk or a fresh one.
//   - The clock: the date FatFs stamps from (get_fattime(), fsck_disk_fattime).
//   - Failures and counts: FatFs has no way to fail its nth call, so the six backend calls the
//     tests name are wrapped (hooked below): each counts, and the one set to fail returns its
//     error without calling FatFs, except a close, which closes and then says the error, as
//     f_close()'s wrap does when the sync fails (fclose_wrap.c, #494).
//   - The hooks are inline, so test_fs_fat.c may include this file and use only some of them.
//   - Space: the card's is in clusters, not bytes: HOOK_BYTE_SPACE 0 compiles out the two tests
//     that set a capacity in bytes (card_full, space); test_fs_fat.c has their FatFs versions.

#include <stdio.h>
#include <stdlib.h>

#include "ff.h"

#include "core/wdog.h"
#include "files/sdcard.h"
#include "fs/fs_backend.h"
#include "fs/fs_fat.h"
#include "fsck_disk.h"
#include "time/timeconv.h"

#define HOOK_BYTE_SPACE 0
#define HOOK_VOLUME 0                   // the backend's volume calls come in #1198 part 2's C2

static fsck_disk_t *hook_disk;
static uint32_t hook_generation = 1;

uint32_t sdcard_generation(void) {
    return hook_generation;
}

// freecount_get() feeds the watchdog while it counts.
void wdog_feed(void) {
}

typedef enum {
    HOOK_OPEN,
    HOOK_READ,
    HOOK_STAT,
    HOOK_KEY_OF,
    HOOK_MKDIR,
    HOOK_CLOSE,
    HOOK_OPS,
} hook_op_t;

static unsigned hook_count[HOOK_OPS];
static unsigned hook_fail_at[HOOK_OPS];
static fs_err_t hook_fail_err[HOOK_OPS];

static bool hook_hit(hook_op_t op, fs_err_t *err) {
    hook_count[op]++;
    if (hook_fail_at[op] && hook_count[op] == hook_fail_at[op]) {
        hook_fail_at[op] = 0;
        *err = hook_fail_err[op];
        return true;
    }
    return false;
}

static fs_err_t hooked_open(fs_file_store_t *f, const char *path, unsigned flags, fs_key_t *key) {
    fs_err_t err;
    return hook_hit(HOOK_OPEN, &err) ? err : fs_fat_backend.open(f, path, flags, key);
}

static fs_err_t hooked_read(fs_file_store_t *f, void *buf, size_t n, size_t *got) {
    fs_err_t err;
    return hook_hit(HOOK_READ, &err) ? err : fs_fat_backend.read(f, buf, n, got);
}

static fs_err_t hooked_stat(const char *path, fs_stat_t *st) {
    fs_err_t err;
    return hook_hit(HOOK_STAT, &err) ? err : fs_fat_backend.stat(path, st);
}

static fs_err_t hooked_key_of(const char *path, fs_key_t *key) {
    fs_err_t err;
    return hook_hit(HOOK_KEY_OF, &err) ? err : fs_fat_backend.key_of(path, key);
}

static fs_err_t hooked_mkdir(const char *path) {
    fs_err_t err;
    return hook_hit(HOOK_MKDIR, &err) ? err : fs_fat_backend.mkdir(path);
}

static fs_err_t hooked_close(fs_file_store_t *f, const int64_t *mtime) {
    fs_err_t err;
    bool fail = hook_hit(HOOK_CLOSE, &err);
    fs_err_t closed = fs_fat_backend.close(f, mtime);
    return fail ? err : closed;
}

static fs_backend_t hooked;

static void hook_mount(void) {
    if (!fsck_disk_mount(hook_disk)) {
        fprintf(stderr, "fs_layer_fat_hooks: the RAM disk doesn't mount\n");
        exit(1);
    }
    hook_generation++;
}

static void setup(void) {
    if (!hook_disk) {
        hook_disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
        if (!hook_disk) {
            fprintf(stderr, "fs_layer_fat_hooks: f_mkfs failed\n");
            exit(1);
        }
        fsck_disk_snapshot(hook_disk);
    } else {
        fsck_disk_unmount();
        fsck_disk_restore(hook_disk);
    }
    fsck_disk_fattime = 0;
    hook_mount();
    memset(hook_count, 0, sizeof hook_count);
    memset(hook_fail_at, 0, sizeof hook_fail_at);
    hooked = fs_fat_backend;
    hooked.open = hooked_open;
    hooked.read = hooked_read;
    hooked.stat = hooked_stat;
    hooked.key_of = hooked_key_of;
    hooked.mkdir = hooked_mkdir;
    hooked.close = hooked_close;
    fs_init(&hooked);
}

static inline bool hook_own_lock(void) {
    return fs_fat_backend.own_lock;
}

// Each directory on the way made if missing, then the file written whole.
static inline fs_err_t hook_put(const char *path, const void *data, size_t n) {
    char dir[1024];
    size_t len = strlen(path);
    if (len >= sizeof dir)
        return FS_NAMETOOLONG;
    for (size_t i = 1; i < len; i++) {
        if (path[i] != '/')
            continue;
        memcpy(dir, path, i);
        dir[i] = 0;
        FRESULT fr = f_mkdir(dir);
        if (fr != FR_OK && fr != FR_EXIST)
            return FS_IO;
    }
    FIL f;
    if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
        return FS_IO;
    UINT bw = 0;
    FRESULT fr = f_write(&f, data, (UINT)n, &bw);
    FRESULT closed = f_close(&f);
    return fr == FR_OK && bw == n && closed == FR_OK ? FS_OK : FS_IO;
}

static inline fs_err_t hook_get(const char *path, void *buf, size_t cap, size_t *n) {
    *n = 0;
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK)
        return FS_NOENT;
    UINT br = 0;
    FRESULT fr = f_read(&f, buf, (UINT)cap, &br);
    *n = f_size(&f);
    f_close(&f);
    return fr == FR_OK ? FS_OK : FS_IO;
}

// The same card mounted again, or a fresh one (the disk as formatted).
static inline void hook_card_change(bool keep_files) {
    fsck_disk_unmount();
    if (!keep_files)
        fsck_disk_restore(hook_disk);
    hook_mount();
}

static inline void hook_set_time(int64_t t) {
    WORD fdate, ftime;
    fsck_disk_fattime = timeconv_to_fat(t, &fdate, &ftime) ? (DWORD)fdate << 16 | ftime : 0;
}

static inline void hook_fail(hook_op_t op, unsigned nth, fs_err_t err) {
    hook_fail_at[op] = nth ? hook_count[op] + nth : 0;
    hook_fail_err[op] = err;
}

static inline unsigned hook_calls(hook_op_t op) {
    return hook_count[op];
}
