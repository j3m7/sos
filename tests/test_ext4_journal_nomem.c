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
// - Starting the journal with each of its allocations failed in turn: it fails before writing
//   anything (the flush's buffer is allocated there, decision 33). The stop allocates nothing.
// - A call failing inside its transaction (a directory's removal, each allocation failed in
//   turn), then the mount let go with ext4_umount_drop(): nothing written, nothing freed twice,
//   and the next mount's recovery leaves a clean volume.
// - Checkpoint writes that fail (decision 34): three writes failed (the RAM disk's write
//   faults) while a file is written and a directory made and removed, the window moved over
//   their writes. The journal's stop succeeds, or fails with the needs-recovery flag kept, and
//   the next mount's recovery leaves a clean volume. The test fails if no window failed the
//   stop. The flush at the stop isn't reached: with write-back off every checkpointed block is
//   written as its transaction commits (lib/lwext4/SOS-CHANGES.md).
// - One write failed, the log's among them, and the power cut after any later one: the next
//   mount's recovery leaves a clean volume. The test fails if no failure stopped the writes.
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
// The journal's start with each of its allocations failed in turn: it fails before writing
// anything, and the volume is as it was. Then its stop, which allocates nothing (the flush's
// buffer is the start's): checked, so that a change that adds one is seen.
static bool start_and_stop(const uint8_t *formatted, unsigned *starts_failed)
{
    uint8_t *img = malloc(IMAGE_BYTES);
    if (!img)
        exit(2);
    for (uint64_t n = 1;; n++) {
        memcpy(img, formatted, IMAGE_BYTES);
        ramdisk_t rd;
        ramdisk_wrap(&rd, img, IMAGE_BYTES);
        int r = mount_only(&rd);
        if (r == EOK)
            r = ext4_recover(MP);
        if (r != EOK) {
            fprintf(stderr, "start: mount failed: %d\n", r);
            free(img);
            return false;
        }
        uint64_t w0 = rd.writes;
        ramdisk_allocs = 0;
        ramdisk_alloc_fail_at = n;
        r = ext4_journal_start(MP);
        bool reached = ramdisk_allocs >= n;
        ramdisk_alloc_fail_at = 0;
        if (r != EOK) {
            ++*starts_failed;
            if (rd.writes != w0) {
                fprintf(stderr, "start, allocation %llu: failed (%d) after writing %llu "
                        "blocks\n", (unsigned long long)n, r,
                        (unsigned long long)(rd.writes - w0));
                free(img);
                return false;
            }
            let_go();
            if (!recovers_clean(&rd, "start, allocation", (size_t)n)) {
                free(img);
                return false;
            }
            continue;
        }
        if (!reached) {
            // Started with every allocation it made: now the stop, after the workload.
            ext4_workload_t w = {.files = FILES};
            ext4_workload_run(&w);
            ramdisk_allocs = 0;
            r = ext4_journal_stop(MP);
            let_go();
            if (w.failed || r != EOK || ramdisk_allocs) {
                fprintf(stderr, "stop: %d workload calls failed, the stop gave %d and made "
                        "%llu allocations (none expected)\n", w.failed, r,
                        (unsigned long long)ramdisk_allocs);
                free(img);
                return false;
            }
            break;
        }
        ext4_journal_stop(MP);
        let_go();
    }
    free(img);
    return true;
}

// A call that fails inside its transaction, then the mount let go without writing
// (ext4_umount_drop()): the removal of a directory and its files, with each of its allocations
// failed in turn. Write-back is on throughout, so the earlier transactions are still in memory, sharing
// block records with the one that fails; a failed rollback must leave them intact (ASan). Then
// the next mount's recovery leaves a clean volume.
static bool aborts(const uint8_t *formatted, unsigned *calls_failed, unsigned *refusing)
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
        if (r == EOK)
            r = ext4_dir_mk(MP "d");
        for (int i = 0; r == EOK && i < 8; i++) {
            char path[64];
            ext4_file f;
            snprintf(path, sizeof path, MP "d/f%d", i);
            if ((r = ext4_fopen(&f, path, "wb")) == EOK) {
                r = ext4_fwrite(&f, "xyz", 3, NULL);
                ext4_fclose(&f);
            }
        }
        if (r != EOK) {
            fprintf(stderr, "aborts: setup failed: %d\n", r);
            free(img);
            return false;
        }
        ramdisk_allocs = 0;
        ramdisk_alloc_fail_at = n;
        r = ext4_cache_write_back(MP, true);
        for (int i = 0; r == EOK && i < 8; i++) {
            char path[64];
            snprintf(path, sizeof path, MP "d/f%d", i);
            r = ext4_fremove(path);
        }
        if (r == EOK)
            r = ext4_dir_rm(MP "d");
        int wb = ext4_cache_write_back(MP, false);
        if (r == EOK)
            r = wb;
        bool reached = ramdisk_allocs >= n;
        ramdisk_alloc_fail_at = 0;
        // A call can return EOK after a change it made was refused (lwext4 drops some
        // results, a flush's among them); the backend reads the device's refusal after each
        // call, as here.
        if (r == EOK && !rd.bd.write_error) {
            ext4_journal_stop(MP);
            let_go();
        } else {
            ++*calls_failed;
            if (rd.bd.write_error)
                ++*refusing;
            if (!drop(&rd, "aborts, allocation", n)) {
                free(img);
                return false;
            }
        }
        if (!recovers_clean(&rd, "aborts, allocation", (size_t)n)) {
            free(img);
            return false;
        }
        if (!reached)
            break;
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

// One write failed while a file and a directory are made, a block of the log among them, and the
// power cut after any write from there on: the next mount's recovery leaves a clean volume. A
// block that didn't reach the log mustn't be followed by its commit. *refused counts the failures
// after which the device took no more writes.
#define LOG_FAULT_WRITES 40u
static bool log_write_faults(const uint8_t *formatted, uint8_t *cut, uint8_t *scratch,
                             unsigned *refused)
{
    uint8_t *img = malloc(IMAGE_BYTES);
    if (!img)
        exit(2);
    const size_t kept = n_writes;               // the workload's record, put back at the end
    bool ok = true;
    for (uint64_t n = 1; ok && n <= LOG_FAULT_WRITES; n++) {
        memcpy(img, formatted, IMAGE_BYTES);
        ramdisk_t rd;
        ramdisk_wrap(&rd, img, IMAGE_BYTES);
        int r = mount_only(&rd);
        if (r == EOK && (r = ext4_recover(MP)) == EOK)
            r = ext4_journal_start(MP);
        // Transactions in the log's first blocks before it is written from its start again: what
        // a block that failed leaves there is an older transaction's.
        for (int i = 0; r == EOK && i < 6; i++)
            if ((r = ext4_dir_mk(MP "old")) == EOK)
                r = ext4_dir_rm(MP "old");
        if (r == EOK && (r = ext4_journal_stop(MP)) == EOK)
            r = ext4_journal_start(MP);
        if (r != EOK) {
            fprintf(stderr, "log write faults: setup: %d\n", r);
            free(img);
            return false;
        }
        memcpy(cut, img, IMAGE_BYTES);
        rd.on_write = record;
        const uint64_t rd_at = rd.writes + n;
        rd.fail_write_from = rd_at;
        rd.fail_write_count = 1;
        ext4_file f;
        if (ext4_fopen(&f, MP "file", "wb") == EOK) {
            size_t done;
            ext4_fwrite(&f, "x", 1, &done);
            ext4_fclose(&f);
        }
        ext4_dir_mk(MP "dir");
        rd.on_write = NULL;
        rd.fail_write_from = 0;
        const bool reached = rd.writes >= rd_at;
        if (reached && !rd.bd.write_error) {
            fprintf(stderr, "log write faults: write %llu failed and the device takes more\n",
                    (unsigned long long)n);
            ok = false;
        }
        *refused += rd.bd.write_error != 0;
        ok = drop(&rd, "log write faults, write", n) && ok;
        for (size_t k = kept; ok && k < n_writes; k++) {
            memcpy(cut + writes[k].sector * 512, writes[k].data, (size_t)writes[k].count * 512);
            if (k + 1 - kept < n)
                continue;
            memcpy(scratch, cut, IMAGE_BYTES);
            ramdisk_t after;
            ramdisk_wrap(&after, scratch, IMAGE_BYTES);
            if (!recovers_clean(&after, "log write faults, cut after write", k + 1 - kept)) {
                fprintf(stderr, "  (write %llu failed)\n", (unsigned long long)n);
                ok = false;
            }
        }
        while (n_writes > kept)
            free(writes[--n_writes].data);
    }
    free(img);
    return ok;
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
    unsigned starts_failed = 0, calls_failed = 0, refusing = 0, stops_failed = 0;
    if (ok)
        ok = hook_refuses(formatted);
    if (ok)
        ok = start_and_stop(formatted, &starts_failed);
    if (ok)
        ok = aborts(formatted, &calls_failed, &refusing);
    if (ok && (!starts_failed || !calls_failed || !refusing)) {
        fprintf(stderr, "no allocation failed the journal's start (%u) or a removal (%u), or "
                "none left the device refusing writes (%u)\n", starts_failed, calls_failed,
                refusing);
        ok = false;
    }
    if (ok)
        ok = write_faults(formatted, &stops_failed);
    if (ok && !stops_failed) {
        fprintf(stderr, "no window of write faults failed the journal's stop: a failed "
                "checkpoint write is untested\n");
        ok = false;
    }
    unsigned refused = 0;
    if (ok)
        ok = log_write_faults(formatted, cut, scratch, &refused);
    if (ok && !refused) {
        fprintf(stderr, "no failed write left the device refusing writes\n");
        ok = false;
    }
    printf("%zu writes, %u cuts recovered with failures (%u recoveries failed cleanly); "
           "start: %u failed, writing nothing; removal: %u failed and let go (%u refusing writes); "
           "write faults: %u "
           "stops failed with the flag kept; refusals at transaction start: %s\n", n_writes,
           sampled, failed_runs, starts_failed, calls_failed, refusing, stops_failed,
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
