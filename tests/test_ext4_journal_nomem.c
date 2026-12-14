// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The journal under allocation failure (docs/design/ext4.md §5.2, patch 2; decision 32): the
// asserts an allocation failure could reach now return an error, so a board doesn't reset.
//
// - Recovery: the cards H1's workload leaves when cut after a sample of its writes (as
//   test_ext4_cuts.c rebuilds them), recovered with each of the recovery's allocations failed
//   in turn. ext4_recover() fails (ENOMEM) instead of asserting; mounted again with memory, the
//   recovery finishes and e2fsck finds nothing.
// - Stopping the journal: after the workload, each allocation of ext4_journal_stop() failed in
//   turn. No assert; if the stop fails, the needs-recovery flag is still set, and the next
//   mount's recovery leaves a clean volume.
// - Checkpoint writes that fail (decision 34): three writes failed (the RAM disk's write
//   faults) while a file is written and a directory made and removed, the window moved over
//   their writes. The journal's stop succeeds, or fails with the needs-recovery flag kept, and
//   the next mount's recovery leaves a clean volume. The test fails if no window failed the
//   stop. The flush at the stop isn't reached: with write-back off every checkpointed block is
//   written as its transaction commits (lib/lwext4/SOS-CHANGES.md).
//
// - The budget's hook (decision 33): while ext4_trans_start_hook refuses, every writing call
//   returns its code and nothing is written; reads go on. Once it allows again, the volume
//   takes writes and e2fsck finds it clean, without the refused changes.
//
//   test_ext4_journal_nomem [--cuts N] [--stop-only]   N cuts sampled (default 64)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>

#include "ext4_ramdisk.h"
#include "ext4_workload.h"
#include "fs/ext4_format.h"

#define MP EXT4_WORKLOAD_MP
#define IMAGE_BYTES (32ull * 1024 * 1024)
#define FILES 20
#define INCOMPAT_RECOVER 0x0004u

typedef struct {
    uint64_t sector;
    uint32_t count;
    uint8_t *data;
} write_t;

static write_t *writes;
static size_t n_writes, cap_writes;
static char fsck_out[65536];
static const uint8_t uuid[16] = {0x53, 0x4f, 0x53, 0xc1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};

static void record(void *ctx, uint64_t sector, uint32_t count, const void *buf)
{
    (void)ctx;
    if (n_writes == cap_writes) {
        cap_writes = cap_writes ? cap_writes * 2 : 4096;
        writes = realloc(writes, cap_writes * sizeof *writes);
        if (!writes)
            exit(2);
    }
    write_t *w = &writes[n_writes++];
    w->sector = sector;
    w->count = count;
    w->data = malloc((size_t)count * 512);
    if (!w->data)
        exit(2);
    memcpy(w->data, buf, (size_t)count * 512);
}

static int mount_only(ramdisk_t *rd)
{
    int r = ext4_device_register(&rd->bd, "sd");
    if (r == EOK && (r = ext4_mount("sd", MP, false)) != EOK)
        ext4_device_unregister("sd");
    return r;
}

static void let_go(void)
{
    ext4_umount(MP);
    ext4_device_unregister("sd");
}

// The mount let go after a failed stop (ext4_umount_drop()): nothing written. False if it
// wrote.
static bool drop(ramdisk_t *rd, const char *what, uint64_t k)
{
    uint64_t w0 = rd->writes;
    int r = ext4_umount_drop(MP);
    ext4_device_unregister("sd");
    if (r != EOK || rd->writes != w0) {
        fprintf(stderr, "%s %llu: the drop gave %d and wrote %llu blocks\n", what,
                (unsigned long long)k, r, (unsigned long long)(rd->writes - w0));
        return false;
    }
    return true;
}

// Mounted with recovery and memory, used, unmounted, and e2fsck finds nothing.
static bool recovers_clean(ramdisk_t *rd, const char *what, size_t k)
{
    int r = mount_only(rd);
    if (r == EOK && (r = ext4_recover(MP)) == EOK && (r = ext4_journal_start(MP)) == EOK) {
        ext4_file f;
        if ((r = ext4_fopen(&f, MP "after", "wb")) == EOK) {
            size_t done;
            r = ext4_fwrite(&f, "x", 1, &done);
            int r2 = ext4_fclose(&f);
            if (r == EOK)
                r = r2;
        }
        int r2 = ext4_journal_stop(MP);
        if (r == EOK)
            r = r2;
    }
    let_go();
    if (r != EOK) {
        fprintf(stderr, "%s %zu: recovery with memory: %d\n", what, k, r);
        return false;
    }
    int fsck = ramdisk_e2fsck(rd, fsck_out, sizeof fsck_out);
    if (fsck != 0) {
        fprintf(stderr, "%s %zu: e2fsck exit %d\n%s\n", what, k, fsck, fsck_out);
        return false;
    }
    return true;
}

static uint32_t incompat(const ramdisk_t *rd)
{
    const uint8_t *p = rd->image + 1024 + 0x60;
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// The card cut after write k, recovered with allocation n failing, for every n the recovery
// makes. False on an error other than ENOMEM or damage afterwards.
static bool recovery_cut(uint8_t *cut, uint8_t *scratch, size_t k, unsigned *failed_runs)
{
    for (uint64_t n = 1;; n++) {
        memcpy(scratch, cut, IMAGE_BYTES);
        ramdisk_t rd;
        ramdisk_wrap(&rd, scratch, IMAGE_BYTES);
        int r = mount_only(&rd);
        if (r != EOK) {
            fprintf(stderr, "cut %zu: mount: %d\n", k, r);
            return false;
        }
        ramdisk_allocs = 0;
        ramdisk_alloc_fail_at = n;
        r = ext4_recover(MP);
        bool reached = ramdisk_allocs >= n;
        ramdisk_alloc_fail_at = 0;
        let_go();
        if (!reached)
            return true;                // every allocation of the recovery has been failed
        if (r != EOK && r != ENOMEM) {
            fprintf(stderr, "cut %zu, allocation %llu: recovery gave %d, not ENOMEM\n", k,
                    (unsigned long long)n, r);
            return false;
        }
        if (r == ENOMEM)
            ++*failed_runs;
        if (!recovers_clean(&rd, "cut", k)) {
            fprintf(stderr, "  (the first recovery: allocation %llu failed, gave %d)\n",
                    (unsigned long long)n, r);
            return false;
        }
    }
}

// After the workload, the stop and the unmount with allocation n failing, for every n.
static bool stop_fails(const uint8_t *formatted, unsigned *flag_kept)
{
    uint8_t *img = malloc(IMAGE_BYTES);
    if (!img)
        exit(2);
    for (uint64_t n = 1;; n++) {
        memcpy(img, formatted, IMAGE_BYTES);
        ramdisk_t rd;
        ramdisk_wrap(&rd, img, IMAGE_BYTES);
        int r = mount_only(&rd);
        if (r == EOK && (r = ext4_recover(MP)) == EOK)
            r = ext4_journal_start(MP);
        ext4_workload_t w = {.files = FILES};
        if (r == EOK)
            ext4_workload_run(&w);
        if (r != EOK || w.failed) {
            fprintf(stderr, "stop: the workload failed: %d, %d calls\n", r, w.failed);
            free(img);
            return false;
        }
        ramdisk_allocs = 0;
        ramdisk_alloc_fail_at = n;
        int rs = ext4_journal_stop(MP);
        bool reached = ramdisk_allocs >= n;
        ramdisk_alloc_fail_at = 0;
        if (rs == EOK)
            let_go();
        else if (!drop(&rd, "stop, allocation", n)) {
            free(img);
            return false;
        }
        if (!reached)
            break;
        if (rs != EOK) {
            if (!(incompat(&rd) & INCOMPAT_RECOVER)) {
                fprintf(stderr, "stop, allocation %llu: failed (%d) but cleared the "
                        "needs-recovery flag\n", (unsigned long long)n, rs);
                free(img);
                return false;
            }
            ++*flag_kept;
        }
        if (!recovers_clean(&rd, "stop, allocation", (size_t)n)) {
            free(img);
            return false;
        }
    }
    free(img);
    return true;
}

// One window of failed writes over a file's writes, then the journal's stop. Returns the
// stop's result, or -1 if the volume couldn't be mounted; *flag says whether the
// needs-recovery flag is set after it.
static int write_fault_case(uint8_t *img, const uint8_t *formatted, uint64_t from, bool *flag)
{
    memcpy(img, formatted, IMAGE_BYTES);
    ramdisk_t rd;
    ramdisk_wrap(&rd, img, IMAGE_BYTES);
    int r = mount_only(&rd);
    if (r == EOK && (r = ext4_recover(MP)) == EOK)
        r = ext4_journal_start(MP);
    if (r != EOK)
        return -1;
    ext4_file f;
    if (ext4_fopen(&f, MP "warm", "wb") == EOK)
        ext4_fclose(&f);
    rd.fail_write_from = rd.writes + from;
    rd.fail_write_count = 3;
    if (ext4_fopen(&f, MP "file", "wb") == EOK) {
        static uint8_t buf[40000];
        memset(buf, 0x5a, sizeof buf);
        size_t done;
        ext4_fwrite(&f, buf, sizeof buf, &done);
        ext4_fclose(&f);
    }
    if (ext4_dir_mk(MP "dir") == EOK)
        ext4_dir_rm(MP "dir");
    rd.fail_write_from = 0;
    int rs = ext4_journal_stop(MP);
    if (rs == EOK)
        let_go();
    else if (!drop(&rd, "write faults, window", from))
        return -2;
    *flag = incompat(&rd) & INCOMPAT_RECOVER;
    return rs;
}

// Checkpoint writes that fail (decision 34): wherever the window of failed writes falls, the
// journal's stop either succeeds or fails with the needs-recovery flag kept, and the next
// mount's recovery leaves a clean volume.
static bool write_faults(const uint8_t *formatted, unsigned *stops_failed)
{
    uint8_t *img = malloc(IMAGE_BYTES);
    if (!img)
        exit(2);
    for (uint64_t from = 1; from <= 60; from++) {
        bool flag;
        int rs = write_fault_case(img, formatted, from, &flag);
        if (rs < 0) {
            if (rs == -1)
                fprintf(stderr, "write faults, window %llu: mount failed\n",
                        (unsigned long long)from);
            free(img);
            return false;
        }
        if (rs != EOK) {
            if (!flag) {
                fprintf(stderr, "write faults, window %llu: the stop failed (%d) but cleared "
                        "the needs-recovery flag\n", (unsigned long long)from, rs);
                free(img);
                return false;
            }
            ++*stops_failed;
        }
        ramdisk_t rd;
        ramdisk_wrap(&rd, img, IMAGE_BYTES);
        if (!recovers_clean(&rd, "write faults, window", (size_t)from)) {
            fprintf(stderr, "  (the stop gave %d)\n", rs);
            free(img);
            return false;
        }
    }
    free(img);
    return true;
}

static int refuse(void)
{
    return ENOSPC;
}

#define HOOK_CHECK(call)                                                                   \
    do {                                                                                   \
        int r_ = (call);                                                                   \
        if (r_ != ENOSPC) {                                                                \
            fprintf(stderr, "hook: %s gave %d while refused\n", #call, r_);                \
            ok = false;                                                                    \
        }                                                                                  \
    } while (0)

static bool hook_refuses(const uint8_t *formatted)
{
    ramdisk_t rd;
    if (!ramdisk_open(&rd, IMAGE_BYTES))
        return false;
    memcpy(rd.image, formatted, IMAGE_BYTES);
    int r = mount_only(&rd);
    if (r == EOK && (r = ext4_recover(MP)) == EOK)
        r = ext4_journal_start(MP);
    ext4_file keep;
    size_t done;
    if (r == EOK && (r = ext4_fopen(&keep, MP "keep", "wb")) == EOK) {
        r = ext4_fwrite(&keep, "kept", 4, &done);
        ext4_fclose(&keep);
    }
    if (r == EOK)
        r = ext4_fopen(&keep, MP "keep", "r+");
    if (r != EOK) {
        fprintf(stderr, "hook: setup: %d\n", r);
        ramdisk_close(&rd);
        return false;
    }

    bool ok = true;
    uint64_t w0 = rd.writes;
    ext4_trans_start_hook = refuse;
    ext4_file f;
    char got[4];
    HOOK_CHECK(ext4_dir_mk(MP "d"));
    HOOK_CHECK(ext4_fopen(&f, MP "new", "wb"));
    HOOK_CHECK(ext4_fwrite(&keep, "more", 4, &done));
    HOOK_CHECK(ext4_ftruncate(&keep, 0));
    HOOK_CHECK(ext4_frename(MP "keep", MP "k2"));
    HOOK_CHECK(ext4_fremove(MP "keep"));
    if (ext4_fseek(&keep, 0, SEEK_SET) != EOK || ext4_fread(&keep, got, 4, &done) != EOK ||
        done != 4 || memcmp(got, "kept", 4)) {
        fprintf(stderr, "hook: the read while refused failed\n");
        ok = false;
    }
    ext4_trans_start_hook = NULL;
    if (rd.writes != w0) {
        fprintf(stderr, "hook: %llu blocks written while refused\n",
                (unsigned long long)(rd.writes - w0));
        ok = false;
    }
    ext4_fclose(&keep);
    if ((r = ext4_dir_mk(MP "d")) != EOK) {
        fprintf(stderr, "hook: mkdir once allowed: %d\n", r);
        ok = false;
    }
    if ((r = ext4_journal_stop(MP)) != EOK) {
        fprintf(stderr, "hook: stop: %d\n", r);
        ok = false;
    }
    let_go();
    int fsck = ramdisk_e2fsck(&rd, fsck_out, sizeof fsck_out);
    if (fsck != 0) {
        fprintf(stderr, "hook: e2fsck exit %d\n%s\n", fsck, fsck_out);
        ok = false;
    }
    if (ok && mount_only(&rd) == EOK) {
        uint64_t size = 0;
        if (ext4_fopen(&f, MP "new", "rb") == EOK) {
            fprintf(stderr, "hook: a refused create is on the volume\n");
            ext4_fclose(&f);
            ok = false;
        }
        if (ext4_fopen(&f, MP "keep", "rb") != EOK ||
            (size = ext4_fsize(&f), ext4_fclose(&f), size != 4)) {
            fprintf(stderr, "hook: keep is gone or %llu bytes\n", (unsigned long long)size);
            ok = false;
        }
        let_go();
    }
    ramdisk_close(&rd);
    return ok;
}

int main(int argc, char **argv)
{
    size_t cuts = 64;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--stop-only"))
            cuts = 0;
        else if (!strcmp(argv[i], "--cuts") && i + 1 < argc)
            cuts = strtoul(argv[++i], NULL, 10);
        else {
            fprintf(stderr, "usage: %s [--cuts N]\n", argv[0]);
            return 2;
        }
    }
    if (!ramdisk_have_e2fsck()) {
        fprintf(stderr, "e2fsck not found (e2fsprogs)\n");
        return 1;
    }
    ramdisk_t rd;
    if (!ramdisk_open(&rd, IMAGE_BYTES) ||
        ext4_format(&rd.bd, &ext4_format_default, uuid, NULL) != EOK) {
        fprintf(stderr, "format failed\n");
        return 1;
    }
    uint8_t *formatted = malloc(IMAGE_BYTES);
    uint8_t *cut = malloc(IMAGE_BYTES);
    uint8_t *scratch = malloc(IMAGE_BYTES);
    if (!formatted || !cut || !scratch)
        return 2;
    memcpy(formatted, rd.image, IMAGE_BYTES);

    // The workload once, its writes recorded.
    rd.on_write = record;
    int r = mount_only(&rd);
    if (r == EOK && (r = ext4_recover(MP)) == EOK)
        r = ext4_journal_start(MP);
    if (r != EOK) {
        fprintf(stderr, "mount failed: %d\n", r);
        return 1;
    }
    ext4_workload_t w = {.files = FILES};
    ext4_workload_run(&w);
    ext4_journal_stop(MP);
    let_go();
    rd.on_write = NULL;
    if (w.failed) {
        fprintf(stderr, "%d calls in the workload failed\n", w.failed);
        return 1;
    }

    bool ok = true;
    unsigned failed_runs = 0, sampled = 0;
    size_t stride = cuts && n_writes / cuts ? n_writes / cuts : 1;
    memcpy(cut, formatted, IMAGE_BYTES);
    for (size_t k = 0; ok && cuts && k < n_writes; k++) {
        memcpy(cut + writes[k].sector * 512, writes[k].data, (size_t)writes[k].count * 512);
        if ((k + 1) % stride == 0) {
            sampled++;
            ok = recovery_cut(cut, scratch, k + 1, &failed_runs);
        }
    }
    unsigned flag_kept = 0, stops_failed = 0;
    if (ok)
        ok = hook_refuses(formatted);
    if (ok)
        ok = stop_fails(formatted, &flag_kept);
    if (ok)
        ok = write_faults(formatted, &stops_failed);
    if (ok && !stops_failed) {
        fprintf(stderr, "no window of write faults failed the journal's stop: a failed "
                "checkpoint write is untested\n");
        ok = false;
    }
    printf("%zu writes, %u cuts recovered with failures (%u recoveries failed cleanly); "
           "stop: %u failed with the flag kept; write faults: %u stops failed with the flag "
           "kept; refusals at transaction start: %s\n", n_writes, sampled, failed_runs, flag_kept, stops_failed,
           ok ? "ok" : "FAILED");
    for (size_t i = 0; i < n_writes; i++)
        free(writes[i].data);
    free(writes);
    free(formatted);
    free(cut);
    free(scratch);
    ramdisk_close(&rd);
    return ok ? 0 : 1;
}
