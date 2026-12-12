// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// H1, cuts (docs/design/ext4.md §9): a workload through lwext4's journal, cut after every block
// write. After each cut the volume is mounted with recovery, used, unmounted, and e2fsck -fn
// must find nothing.
//
// The workload runs once, its writes recorded in order. lwext4 is deterministic here (no clock,
// no randomness), so the card as a cut after write k leaves it is the formatted image plus the
// first k writes: each cut is rebuilt from the record, not run again. A write is one call to
// the block device (usually one file-system block): the cut falls between calls, not inside
// one.
//
//   test_ext4_cuts [--small] [--files N] [--stride S --offset O]
//
// --small: 1 KB blocks (ext4_format_small) instead of the default 4 KB. --files: entries in the
// big directory (2,000, as §9 asks). --stride/--offset: only the cuts k with k % S == O, so
// ctest runs the whole set as S cases side by side. Exit 1 on any damage; the first few are
// printed with e2fsck's report.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/ext4_shape.h"

#define MP "/mp/"
#define IMAGE_BYTES (32ull * 1024 * 1024)

typedef struct {
    uint64_t sector;
    uint32_t count;
    uint8_t *data;
} write_t;

static write_t *writes;
static size_t n_writes, cap_writes;

static void record(void *ctx, uint64_t sector, uint32_t count, const void *buf)
{
    (void)ctx;
    if (n_writes == cap_writes) {
        cap_writes = cap_writes ? 2 * cap_writes : 4096;
        writes = realloc(writes, cap_writes * sizeof *writes);
        if (!writes) {
            fprintf(stderr, "out of memory\n");
            exit(2);
        }
    }
    write_t *w = &writes[n_writes++];
    w->sector = sector;
    w->count = count;
    w->data = malloc((size_t)count * 512);
    if (!w->data) {
        fprintf(stderr, "out of memory\n");
        exit(2);
    }
    memcpy(w->data, buf, (size_t)count * 512);
}

static int failed_calls;

// A call in the workload: its failure is counted, not fatal (nothing should fail here).
#define DO(call) do {                                                                       \
        int r_ = (call);                                                                    \
        if (r_ != EOK) {                                                                    \
            failed_calls++;                                                                 \
            fprintf(stderr, "workload: %s: %d\n", #call, r_);                               \
        }                                                                                   \
    } while (0)

static void put(const char *path, const char *mode, size_t len, unsigned seed)
{
    ext4_file f;
    DO(ext4_fopen(&f, path, mode));
    uint8_t buf[4096];
    for (size_t at = 0; at < len;) {
        size_t n = len - at < sizeof buf ? len - at : sizeof buf;
        for (size_t i = 0; i < n; i++)
            buf[i] = (uint8_t)(seed + at + i);
        size_t done = 0;
        DO(ext4_fwrite(&f, buf, n, &done));
        at += n;
    }
    DO(ext4_fclose(&f));
}

// create, write, rename, replace, remove, mkdir, a big directory (§9, H1).
static void workload(unsigned files)
{
    char path[64], to[64];
    DO(ext4_dir_mk(MP "var"));
    DO(ext4_dir_mk(MP "var/d"));
    for (unsigned i = 0; i < 20; i++) {
        snprintf(path, sizeof path, MP "var/d/a%u", i);
        put(path, "wb", i * 10240 + i, i);
    }
    DO(ext4_frename(MP "var/d/a0", MP "var/b0"));
    // Replace: the new file over an old one in one transaction, the old one displaced and then
    // removed (lib/lwext4/SOS-CHANGES.md); one small, one over a truncation step.
    DO(ext4_dir_mk(MP "var/.displaced"));
    put(MP "var/d/a1.new", "wb", 5000, 99);
    DO(ext4_frename_replace(MP "var/d/a1.new", MP "var/d/a1", MP "var/.displaced/1"));
    DO(ext4_fremove(MP "var/.displaced/1"));
    put(MP "var/d/a2.new", "wb", 1500000, 98);
    DO(ext4_frename_replace(MP "var/d/a2.new", MP "var/d/a2", MP "var/.displaced/2"));
    DO(ext4_fremove(MP "var/.displaced/2"));
    for (unsigned i = 3; i < 6; i++) {
        snprintf(path, sizeof path, MP "var/d/a%u", i);
        DO(ext4_fremove(path));
    }
    ext4_file f;
    DO(ext4_fopen(&f, MP "var/d/a6", "r+b"));
    DO(ext4_ftruncate(&f, 1000));
    DO(ext4_fclose(&f));
    put(MP "var/d/a7", "ab", 20000, 7);
    DO(ext4_dir_mk(MP "var/d/sub"));
    put(MP "var/d/sub/x", "wb", 100, 1);
    DO(ext4_fremove(MP "var/d/sub/x"));
    DO(ext4_dir_rm(MP "var/d/sub"));
    DO(ext4_dir_mk(MP "var/many"));
    for (unsigned i = 0; i < files; i++) {
        snprintf(path, sizeof path, MP "var/many/file%05u.txt", i);
        put(path, "wb", 20 + i % 50, i);
    }
    for (unsigned i = 0; i < files; i += 2) {
        snprintf(path, sizeof path, MP "var/many/file%05u.txt", i);
        DO(ext4_fremove(path));
    }
    for (unsigned i = 1; i < files; i += 10) {
        snprintf(path, sizeof path, MP "var/many/file%05u.txt", i);
        snprintf(to, sizeof to, MP "var/many/moved%05u.txt", i);
        DO(ext4_frename(path, to));
    }
}

static char fsck_out[65536];

// The card after a cut: mounts with recovery, passes the shape check, takes a write, unmounts,
// and e2fsck finds nothing. Returns false (and says why) otherwise.
static bool survives(ramdisk_t *rd, const ext4_format_params_t *p, size_t k)
{
    char why[128] = "";
    ext4_shape_want_t want = ext4_format_want(p, rd->bytes);
    if (ext4_shape_check(&want, ramdisk_shape_read, rd, why, sizeof why) != EXT4_SHAPE_OK) {
        fprintf(stderr, "cut after write %zu: shape check: %s\n", k, why);
        return false;
    }
    int r;
    const char *step = "register";
    if ((r = ext4_device_register(&rd->bd, "sd")) == EOK) {
        step = "mount";
        if ((r = ext4_mount("sd", MP, false)) == EOK) {
            step = "recover";
            if ((r = ext4_recover(MP)) == EOK) {
                step = "journal start";
                if ((r = ext4_journal_start(MP)) == EOK) {
                    ext4_file f;
                    step = "a write";
                    r = ext4_fopen(&f, MP "after-cut", "wb");
                    if (r == EOK) {
                        size_t done;
                        r = ext4_fwrite(&f, "x", 1, &done);
                        ext4_fclose(&f);
                    }
                    int r2 = ext4_journal_stop(MP);
                    if (r == EOK && r2 != EOK) {
                        step = "journal stop";
                        r = r2;
                    }
                }
            }
            int r2 = ext4_umount(MP);
            if (r == EOK && r2 != EOK) {
                step = "unmount";
                r = r2;
            }
        }
        ext4_device_unregister("sd");
    }
    if (r != EOK) {
        fprintf(stderr, "cut after write %zu: %s failed: %d\n", k, step, r);
        return false;
    }
    int fsck = ramdisk_e2fsck(rd, fsck_out, sizeof fsck_out);
    if (fsck != 0) {
        fprintf(stderr, "cut after write %zu: e2fsck exit %d\n%s\n", k, fsck, fsck_out);
        return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    const ext4_format_params_t *p = &ext4_format_default;
    unsigned files = 2000;
    size_t stride = 1, offset = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--small"))
            p = &ext4_format_small;
        else if (!strcmp(argv[i], "--files") && i + 1 < argc)
            files = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--stride") && i + 1 < argc)
            stride = strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--offset") && i + 1 < argc)
            offset = strtoul(argv[++i], NULL, 10);
        else {
            fprintf(stderr, "usage: %s [--small] [--files N] [--stride S --offset O]\n",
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
    if (!ramdisk_open(&rd, IMAGE_BYTES) || ext4_format(&rd.bd, p, uuid) != EOK) {
        fprintf(stderr, "format failed\n");
        return 1;
    }
    uint8_t *formatted = malloc(IMAGE_BYTES);
    uint8_t *cut = malloc(IMAGE_BYTES);
    uint8_t *scratch = malloc(IMAGE_BYTES);
    if (!formatted || !cut || !scratch)
        return 2;
    memcpy(formatted, rd.image, IMAGE_BYTES);

    // The workload, once, recorded.
    rd.on_write = record;
    int r = ext4_device_register(&rd.bd, "sd");
    if (r == EOK) r = ext4_mount("sd", MP, false);
    if (r == EOK) r = ext4_recover(MP);
    if (r == EOK) r = ext4_journal_start(MP);
    if (r != EOK) {
        fprintf(stderr, "mount failed: %d\n", r);
        return 1;
    }
    workload(files);
    DO(ext4_journal_stop(MP));
    DO(ext4_umount(MP));
    ext4_device_unregister("sd");
    rd.on_write = NULL;
    if (failed_calls) {
        fprintf(stderr, "%d calls in the workload failed\n", failed_calls);
        return 1;
    }
    int fsck = ramdisk_e2fsck(&rd, fsck_out, sizeof fsck_out);
    if (fsck != 0) {
        fprintf(stderr, "after the whole workload: e2fsck exit %d\n%s\n", fsck, fsck_out);
        return 1;
    }

    // Every cut: the formatted image plus the first k writes.
    memcpy(cut, formatted, IMAGE_BYTES);
    size_t checked = 0, damaged = 0;
    for (size_t k = 0; k <= n_writes; k++) {
        if (k % stride == offset) {
            memcpy(scratch, cut, IMAGE_BYTES);
            ramdisk_t at;
            ramdisk_wrap(&at, scratch, IMAGE_BYTES);
            checked++;
            if (!survives(&at, p, k) && ++damaged >= 5) {
                fprintf(stderr, "stopping after %zu damaged cuts\n", damaged);
                break;
            }
        }
        if (k < n_writes)
            memcpy(cut + writes[k].sector * 512, writes[k].data, (size_t)writes[k].count * 512);
    }
    printf("%s blocks, %u files: %zu writes, %zu cuts checked (stride %zu, offset %zu), "
           "%zu damaged\n", p->block_size == 1024 ? "1 KB" : "4 KB", files, n_writes, checked,
           stride, offset, damaged);
    for (size_t i = 0; i < n_writes; i++)
        free(writes[i].data);
    free(writes);
    free(formatted);
    free(cut);
    free(scratch);
    ramdisk_close(&rd);
    return damaged ? 1 : 0;
}
