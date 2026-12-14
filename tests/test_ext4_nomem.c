// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Allocation failures, by hand (docs/design/ext4.md §12, decision 32; not run by ctest): H1's
// workload through lwext4's journal, with the nth allocation failing, for every n the workload
// makes. The call that meets it should fail with ENOMEM; the workload stops there, the volume is
// let go with a normal unmount, mounted again with recovery, used, and checked with e2fsck -fn.
// On 2026-12-14 (4 KB blocks, 20 files) 502 of 19,832 cases ended damaged or with another error
// than ENOMEM, none with an assert: the paths decision 32 covers by dropping the cache and
// remounting after ENOMEM, rather than patching each.
//
//   test_ext4_nomem [--small] [--files N] [--all] [--stride S --offset O]
//
// As test_ext4_cuts: --small for 1 KB blocks, --files for the big directory, --stride/--offset
// for the n with n % S == O, so ctest runs the set as S cases side by side; --all goes on past
// the fifth bad case.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>

#include "ext4_ramdisk.h"
#include "ext4_workload.h"
#include "fs/ext4_format.h"
#include "fs/ext4_shape.h"

#define MP EXT4_WORKLOAD_MP
#define IMAGE_BYTES (32ull * 1024 * 1024)

static char fsck_out[65536];

static int mount(ramdisk_t *rd)
{
    int r = ext4_device_register(&rd->bd, "sd");
    if (r == EOK && (r = ext4_mount("sd", MP, false)) != EOK)
        ext4_device_unregister("sd");
    if (r == EOK && (r = ext4_recover(MP)) == EOK)
        r = ext4_journal_start(MP);
    return r;
}

static void let_go(void)
{
    ext4_journal_stop(MP);
    ext4_umount(MP);
    ext4_device_unregister("sd");
}

// Allocation n fails in the workload. Returns false (and says why) on damage.
static bool survives(ramdisk_t *rd, const ext4_format_params_t *p, unsigned files, uint64_t n,
                     bool *met)
{
    int r = mount(rd);
    if (r != EOK) {
        fprintf(stderr, "allocation %llu: mount failed: %d\n", (unsigned long long)n, r);
        return false;
    }
    ramdisk_allocs = 0;
    ramdisk_alloc_fail_at = n;
    ext4_workload_t w = {.files = files, .stop_on_fail = true};
    ext4_workload_run(&w);
    let_go();                           // may fail: the failure was before it, or in it
    bool reached = ramdisk_allocs >= n;
    ramdisk_alloc_fail_at = 0;
    *met = reached;
    if (w.failed && w.first_error != ENOMEM) {
        fprintf(stderr, "allocation %llu: %s gave %d, not ENOMEM\n", (unsigned long long)n,
                w.first_call, w.first_error);
        return false;
    }

    char why[128] = "";
    ext4_shape_want_t want = ext4_format_want(p, rd->bytes);
    if (ext4_shape_check(&want, ramdisk_shape_read, rd, why, sizeof why) != EXT4_SHAPE_OK) {
        fprintf(stderr, "allocation %llu: shape check: %s\n", (unsigned long long)n, why);
        return false;
    }
    if ((r = mount(rd)) != EOK) {
        fprintf(stderr, "allocation %llu: mount after: %d\n", (unsigned long long)n, r);
        return false;
    }
    ext4_file f;
    r = ext4_fopen(&f, MP "after", "wb");
    if (r == EOK) {
        size_t done;
        r = ext4_fwrite(&f, "x", 1, &done);
        int r2 = ext4_fclose(&f);
        if (r == EOK)
            r = r2;
    }
    int r2 = ext4_journal_stop(MP);
    int r3 = ext4_umount(MP);
    ext4_device_unregister("sd");
    if (r != EOK || r2 != EOK || r3 != EOK) {
        fprintf(stderr, "allocation %llu: use after: write %d, journal stop %d, unmount %d\n",
                (unsigned long long)n, r, r2, r3);
        return false;
    }
    int fsck = ramdisk_e2fsck(rd, fsck_out, sizeof fsck_out);
    if (fsck != 0) {
        fprintf(stderr, "allocation %llu (%s): e2fsck exit %d\n%s\n", (unsigned long long)n,
                w.first_call ? w.first_call : "-", fsck, fsck_out);
        return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    const ext4_format_params_t *p = &ext4_format_default;
    unsigned files = 200;
    uint64_t stride = 1, offset = 0;
    bool all = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--small"))
            p = &ext4_format_small;
        else if (!strcmp(argv[i], "--files") && i + 1 < argc)
            files = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--all"))
            all = true;
        else if (!strcmp(argv[i], "--stride") && i + 1 < argc)
            stride = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--offset") && i + 1 < argc)
            offset = strtoull(argv[++i], NULL, 10);
        else {
            fprintf(stderr, "usage: %s [--small] [--files N] [--all] [--stride S --offset O]\n",
                    argv[0]);
            return 2;
        }
    }
    if (stride == 0 || offset >= stride) {
        fprintf(stderr, "--offset must be below --stride\n");
        return 2;
    }
    if (!ramdisk_have_e2fsck()) {
        fprintf(stderr, "e2fsck not found (e2fsprogs)\n");
        return 1;
    }

    static const uint8_t uuid[16] = {0x53, 0x4f, 0x53, 0xc0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    ramdisk_t rd;
    if (!ramdisk_open(&rd, IMAGE_BYTES) || ext4_format(&rd.bd, p, uuid, NULL) != EOK) {
        fprintf(stderr, "format failed\n");
        return 1;
    }
    uint8_t *formatted = malloc(IMAGE_BYTES);
    if (!formatted)
        return 2;
    memcpy(formatted, rd.image, IMAGE_BYTES);

    // The workload once with no failure: how many allocations it makes.
    int r = mount(&rd);
    if (r != EOK) {
        fprintf(stderr, "mount failed: %d\n", r);
        return 1;
    }
    ramdisk_allocs = 0;
    ext4_workload_t w = {.files = files};
    ext4_workload_run(&w);
    uint64_t total = ramdisk_allocs;
    let_go();
    if (w.failed) {
        fprintf(stderr, "%d calls in the workload failed\n", w.failed);
        return 1;
    }

    uint64_t checked = 0, damaged = 0;
    for (uint64_t n = 1; n <= total; n++) {
        if ((n - 1) % stride != offset)
            continue;
        memcpy(rd.image, formatted, IMAGE_BYTES);
        bool met = false;
        checked++;
        if (!survives(&rd, p, files, n, &met) && ++damaged >= 5 && !all) {
            fprintf(stderr, "stopping after %llu failures\n", (unsigned long long)damaged);
            break;
        }
    }
    printf("%s blocks, %u files: %llu allocations, %llu failures checked (stride %llu, "
           "offset %llu), %llu bad\n", p->block_size == 1024 ? "1 KB" : "4 KB", files,
           (unsigned long long)total, (unsigned long long)checked, (unsigned long long)stride,
           (unsigned long long)offset, (unsigned long long)damaged);
    free(formatted);
    ramdisk_close(&rd);
    return damaged ? 1 : 0;
}
