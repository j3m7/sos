// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tests/test_fs_layer.c's hooks over the lwext4 backend (src/fs/fs_ext4.c), for
// test_fs_layer_ext4: an ext4 RAM disk (tests/ext4_ramdisk.c) formatted as `sd format` does,
// and the backend under the layer.
//
//   - setup(): the image of the last test is let go and checked with `e2fsck -fn` (a test that
//     leaves it damaged fails there), then the image as it was just formatted is put back and
//     mounted, which is a new card id, as every mount is.
//   - Files in and out (hook_put(), hook_get()) through lwext4 itself, beside the layer.
//   - A card change: unmounted and mounted again, the same image or a fresh one.
//   - The clock: what the backend reads (fs_ext4_device_t.now).
//   - Failures and counts: the seven backend calls the tests name are wrapped.
//   - HOOK_BYTE_SPACE 0 and HOOK_VOLUME 0: space in blocks, and the volume calls are
//     test_fs_ext4.c's.

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <ext4.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs_backend.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#define HOOK_BYTE_SPACE 0
#define HOOK_VOLUME 0
#define HOOK_IMAGE_BYTES (32u << 20)

static ramdisk_t hook_rd;
static uint8_t *hook_formatted;         // the image just after the format
static fs_time_t hook_clock;
static const char *hook_test = "(none)";   // the test the image is from

static fs_time_t hook_now(void) {
    return hook_clock;
}

typedef enum {
    HOOK_OPEN,
    HOOK_READ,
    HOOK_STAT,
    HOOK_KEY_OF,
    HOOK_MKDIR,
    HOOK_CLOSE,
    HOOK_FSTAT,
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

static fs_err_t hooked_open(fs_file_store_t *f, const fs_cred_t *who, const char *path,
                            unsigned flags, fs_key_t *key) {
    fs_err_t err;
    return hook_hit(HOOK_OPEN, &err) ? err : fs_ext4_backend.open(f, who, path, flags, key);
}

static fs_err_t hooked_read(fs_file_store_t *f, void *buf, size_t n, size_t *got) {
    fs_err_t err;
    return hook_hit(HOOK_READ, &err) ? err : fs_ext4_backend.read(f, buf, n, got);
}

static fs_err_t hooked_stat(const fs_cred_t *who, const char *path, fs_stat_t *st) {
    fs_err_t err;
    return hook_hit(HOOK_STAT, &err) ? err : fs_ext4_backend.stat(who, path, st);
}

static fs_err_t hooked_key_of(const fs_cred_t *who, const char *path, unsigned want, fs_key_t *key) {
    fs_err_t err;
    return hook_hit(HOOK_KEY_OF, &err) ? err : fs_ext4_backend.key_of(who, path, want, key);
}

static fs_err_t hooked_mkdir(const fs_cred_t *who, const char *path, unsigned flags) {
    fs_err_t err;
    return hook_hit(HOOK_MKDIR, &err) ? err : fs_ext4_backend.mkdir(who, path, flags);
}

static fs_err_t hooked_close(fs_file_store_t *f, const fs_time_t *mtime, unsigned mode) {
    fs_err_t err;
    bool fail = hook_hit(HOOK_CLOSE, &err);
    // A close that fails gives the file no mode, as the memory backend's.
    fs_err_t closed = fs_ext4_backend.close(f, mtime, fail ? FS_CLOSE_KEEPS_MODE : mode);
    return fail ? err : closed;
}

static fs_err_t hooked_fstat(const fs_file_store_t *f, fs_stat_t *st) {
    fs_err_t err;
    return hook_hit(HOOK_FSTAT, &err) ? err : fs_ext4_backend.fstat(f, st);
}

static fs_backend_t hooked;

static void hook_mount(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_ext4_backend.mount(&why, &kind, &refusal) != FS_MOUNTED) {
        fprintf(stderr, "fs_layer_ext4_hooks: the RAM disk doesn't mount: %s (%d) %s\n",
                why.words ? why.words : "", why.code, refusal);
        exit(1);
    }
}

// The image let go, and e2fsck's word on it (0: clean, or no e2fsck here): every test must
// leave a clean volume.
static int hook_check_image(void) {
    fs_ext4_backend.unmount();
    if (!ramdisk_have_e2fsck())
        return 0;
    static char out[4096];
    int status = ramdisk_e2fsck(&hook_rd, out, sizeof out);
    if (status != 0)
        fprintf(stderr, "fs_layer_ext4_hooks: after %s, e2fsck -fn says %d:\n%s\n",
                hook_test, status, out);
    return status;
}

// The last test's image: test.h's count is final by now, so a damaged image fails the run here.
static void hook_at_exit(void) {
    if (hook_check_image() != 0)
        _exit(1);
}

static void setup(void) {
    if (!hook_formatted) {
        if (!ramdisk_open(&hook_rd, HOOK_IMAGE_BYTES)) {
            fprintf(stderr, "fs_layer_ext4_hooks: no memory for the RAM disk\n");
            exit(1);
        }
        fs_ext4_device_t dev = {
            .bd = &hook_rd.bd,
            .params = &ext4_format_default,
            .bytes = HOOK_IMAGE_BYTES,
            .read = ramdisk_shape_read,
            .read_ctx = &hook_rd,
            .now = hook_now,
        };
        fs_ext4_attach(&dev);
        fs_why_t why = { 0 };
        if (fs_ext4_backend.format(NULL, 0, &why) != FS_OK) {
            fprintf(stderr, "fs_layer_ext4_hooks: the format failed: %s (%d)\n",
                    why.words ? why.words : "", why.code);
            exit(1);
        }
        hook_formatted = malloc(HOOK_IMAGE_BYTES);
        if (!hook_formatted)
            exit(1);
        memcpy(hook_formatted, hook_rd.image, HOOK_IMAGE_BYTES);
        atexit(hook_at_exit);
    } else {
        CHECK_EQ(hook_check_image(), 0);
        memcpy(hook_rd.image, hook_formatted, HOOK_IMAGE_BYTES);
    }
    hook_clock = (fs_time_t){ 0 };
    hook_mount();
    hook_test = test_current;
    memset(hook_count, 0, sizeof hook_count);
    memset(hook_fail_at, 0, sizeof hook_fail_at);
    hooked = fs_ext4_backend;
    hooked.open = hooked_open;
    hooked.read = hooked_read;
    hooked.stat = hooked_stat;
    hooked.key_of = hooked_key_of;
    hooked.mkdir = hooked_mkdir;
    hooked.close = hooked_close;
    hooked.fstat = hooked_fstat;
    fs_init(&hooked);
}

// Each directory on the way made if missing, then the file written whole, by lwext4 itself.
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
        if (ext4_inode_exist(dir, EXT4_DE_DIR) != EOK && ext4_dir_mk(dir) != EOK)
            return FS_IO;
    }
    ext4_file f;
    if (ext4_fopen(&f, path, "wb") != EOK)
        return FS_IO;
    size_t wc = 0;
    int r = ext4_fwrite(&f, data, n, &wc);
    ext4_fclose(&f);
    return r == EOK && wc == n ? FS_OK : FS_IO;
}

static inline fs_err_t hook_get(const char *path, void *buf, size_t cap, size_t *n) {
    *n = 0;
    ext4_file f;
    if (ext4_fopen(&f, path, "rb") != EOK)
        return FS_NOENT;
    size_t rc = 0;
    int r = ext4_fread(&f, buf, cap, &rc);
    *n = ext4_fsize(&f);
    ext4_fclose(&f);
    return r == EOK ? FS_OK : FS_IO;
}

// The same card mounted again, or a fresh one (the image as formatted).
static inline void hook_card_change(bool keep_files) {
    fs_ext4_backend.unmount();
    if (!keep_files)
        memcpy(hook_rd.image, hook_formatted, HOOK_IMAGE_BYTES);
    hook_mount();
}

static inline void hook_set_clock(fs_time_t t) {
    hook_clock = t;
}

static inline void hook_set_time(int64_t t) {
    hook_clock = fs_time_s(t);
}

static inline void hook_fail(hook_op_t op, unsigned nth, fs_err_t err) {
    hook_fail_at[op] = nth ? hook_count[op] + nth : 0;
    hook_fail_err[op] = err;
}

static inline unsigned hook_calls(hook_op_t op) {
    return hook_count[op];
}
