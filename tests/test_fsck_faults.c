// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Self-tests for the card checker's fault-injection harness (tests/fsck_disk.c,
// tests/fsck_faults.c, tests/fsck_damage.c; docs/design/sd-check.md §10.4). Repair doesn't exist
// yet: these hold the harness to what it claims, with toy repairs and host FatFs as the judge.

#define _GNU_SOURCE                 // open_memstream
#include <stdlib.h>

#include "fsck_damage.h"
#include "fsck_disk.h"
#include "fsck_faults.h"
#include "test.h"

#define SECTOR 512u

static void fill(uint8_t *buf, uint8_t v) {
    memset(buf, v, SECTOR);
}

static uint8_t first_byte(const fsck_disk_t *d, uint64_t lba) {
    uint8_t s[SECTOR];
    fsck_disk_get(d, lba, s);
    return s[0];
}

// --- the fault layer ------------------------------------------------------------------------

TEST(fault_layer_counts) {
    fsck_disk_t *d = fsck_disk_new(100);
    fault_disk_t f;
    fault_init(&f, d);
    fault_arm(&f, FAULT_OFF, 0);
    fsck_io_t io = fault_io(&f);
    static uint8_t buf[3 * SECTOR];
    memset(buf, 7, sizeof(buf));
    CHECK(io.write(io.ctx, 10, 3, buf));
    CHECK(io.write(io.ctx, 20, 1, buf));
    CHECK(io.write(io.ctx, 10, 1, buf));
    CHECK(io.read(io.ctx, 10, 2, buf));
    CHECK(!io.read(io.ctx, 99, 2, buf));            // past the end
    CHECK(!io.write(io.ctx, 100, 1, buf));
    CHECK_EQ(io.sectors, 100);
    CHECK_EQ(f.writes, 5);
    CHECK_EQ(f.applied, 5);
    CHECK_EQ(f.reads, 4);
    CHECK_EQ(fault_writes_of(&f, 10), 2);
    CHECK_EQ(fault_writes_of(&f, 12), 1);
    CHECK_EQ(fault_writes_of(&f, 13), 0);
    CHECK_EQ(fault_reads_of(&f, 11), 1);
    CHECK_EQ(fault_reads_of(&f, 20), 0);
    CHECK_EQ(f.log_len, 5);
    static const uint64_t order[] = {10, 11, 12, 20, 10};
    for (size_t i = 0; i < 5; i++) {
        CHECK_EQ(f.log[i].lba, order[i]);
        CHECK_EQ(f.log[i].seq, i + 1);
        CHECK(f.log[i].applied);
    }
    CHECK_EQ(first_byte(d, 12), 7);
    CHECK(!f.cut && !f.failed);
    fault_arm(&f, FAULT_OFF, 0);                    // arming clears everything
    CHECK_EQ(f.writes, 0);
    CHECK_EQ(f.log_len, 0);
    CHECK_EQ(fault_writes_of(&f, 10), 0);
    fault_free(&f);
    fsck_disk_free(d);
}

TEST(fault_layer_cut) {
    fsck_disk_t *d = fsck_disk_new(100);
    fault_disk_t f;
    fault_init(&f, d);
    uint8_t buf[SECTOR];
    fault_arm(&f, FAULT_CUT, 2);
    for (uint8_t i = 1; i <= 4; i++) {
        fill(buf, i);
        CHECK(fault_write(&f, i, 1, buf));          // a cut write still reports success
    }
    CHECK_EQ(first_byte(d, 1), 1);
    CHECK_EQ(first_byte(d, 2), 2);
    CHECK_EQ(first_byte(d, 3), 0);
    CHECK_EQ(first_byte(d, 4), 0);
    CHECK(f.cut);
    CHECK_EQ(f.applied, 2);
    CHECK_EQ(f.dropped, 2);
    CHECK(f.log[1].applied && !f.log[2].applied);

    // A call of several sectors is cut in the middle.
    static uint8_t three[3 * SECTOR];
    memset(three, 9, sizeof(three));
    fault_arm(&f, FAULT_CUT, 2);
    CHECK(fault_write(&f, 50, 3, three));
    CHECK_EQ(first_byte(d, 50), 9);
    CHECK_EQ(first_byte(d, 51), 9);
    CHECK_EQ(first_byte(d, 52), 0);

    // Cut after 0: nothing lands; cut after more than are written: no cut.
    fault_arm(&f, FAULT_CUT, 0);
    CHECK(fault_write(&f, 60, 1, buf));
    CHECK_EQ(first_byte(d, 60), 0);
    CHECK(f.cut);
    fault_arm(&f, FAULT_CUT, 5);
    CHECK(fault_write(&f, 61, 1, buf));
    CHECK_EQ(first_byte(d, 61), 4);
    CHECK(!f.cut);
    fault_free(&f);
    fsck_disk_free(d);
}

TEST(fault_layer_fail_write) {
    fsck_disk_t *d = fsck_disk_new(100);
    fault_disk_t f;
    fault_init(&f, d);
    uint8_t buf[SECTOR];
    fault_arm(&f, FAULT_FAIL_WRITE, 2);
    fill(buf, 1);
    CHECK(fault_write(&f, 1, 1, buf));
    fill(buf, 2);
    CHECK(!fault_write(&f, 2, 1, buf));
    CHECK(f.failed);
    CHECK_EQ(f.failed_at, 2);
    CHECK_EQ(first_byte(d, 2), 0);                  // nothing applied
    CHECK_EQ(f.writes_after_failure, 0);
    fill(buf, 3);
    CHECK(!fault_write(&f, 3, 1, buf));             // after the failure: refused, counted
    CHECK_EQ(first_byte(d, 3), 0);
    CHECK_EQ(f.writes_after_failure, 1);
    CHECK(f.log[2].after_failure && !f.log[2].applied);
    CHECK_EQ(first_byte(d, 1), 1);

    // The whole call holding write N writes nothing.
    static uint8_t three[3 * SECTOR];
    memset(three, 9, sizeof(three));
    fault_arm(&f, FAULT_FAIL_WRITE, 2);
    CHECK(!fault_write(&f, 50, 3, three));
    CHECK_EQ(first_byte(d, 50), 0);
    CHECK_EQ(f.writes, 3);
    CHECK_EQ(f.applied, 0);
    fault_free(&f);
    fsck_disk_free(d);
}

TEST(fault_layer_fail_read) {
    fsck_disk_t *d = fsck_disk_new(100);
    fault_disk_t f;
    fault_init(&f, d);
    static uint8_t buf[2 * SECTOR];
    fault_arm(&f, FAULT_FAIL_READ, 3);
    CHECK(fault_read(&f, 1, 1, buf));
    CHECK(!fault_read(&f, 2, 2, buf));              // reads 2 and 3: 3 fails
    CHECK(f.failed);
    CHECK_EQ(f.failed_at, 3);
    CHECK(fault_read(&f, 4, 1, buf));               // later reads work, and are counted
    CHECK_EQ(f.reads_after_failure, 1);
    CHECK(!fault_write(&f, 5, 1, buf));
    CHECK_EQ(f.writes_after_failure, 1);
    CHECK_EQ(first_byte(d, 5), 0);
    fault_free(&f);
    fsck_disk_free(d);
}

// --- the disk and its snapshot --------------------------------------------------------------

// A populated exFAT image (128 MB, 1 KB clusters, a partition table), with files grown in
// turns so that FatFs gives them FAT chains (the populated tree's files, each written at once,
// are NoFatChain), and NoFatChain files with free clusters after them (a file between them
// deleted), as every damage kind needs one or the other.
static fsck_disk_t *base;
static fsck_fp_t base_fp;
static damage_catalog_t base_cat;

#define GROWN_FILES 6

// Append `size` bytes of the pattern to `path`.
static bool append(const char *path, uint32_t size) {
    FIL fp;
    uint8_t buf[SECTOR];
    if (f_open(&fp, path, FA_WRITE | FA_OPEN_APPEND) != FR_OK)
        return false;
    bool ok = true;
    for (uint32_t done = 0; ok && done < size;) {
        UINT n = size - done < sizeof(buf) ? size - done : (UINT)sizeof(buf), wrote = 0;
        for (UINT i = 0; i < n; i++)
            buf[i] = fsck_disk_pattern(path, 0, (uint32_t)f_tell(&fp) + i);
        ok = f_write(&fp, buf, n, &wrote) == FR_OK && wrote == n;
        done += n;
    }
    return f_close(&fp) == FR_OK && ok;
}

static fsck_disk_t *make_base(void) {
    fsck_disk_t *d = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 1024);
    CHECK(d != NULL);
    if (!d)
        exit(1);
    CHECK(fsck_disk_mount(d));
    CHECK(fsck_disk_populate());
    CHECK_EQ(f_mkdir("/frag"), FR_OK);
    for (unsigned round = 0; round < 4; round++)
        for (unsigned i = 0; i < GROWN_FILES; i++) {
            char path[40];
            snprintf(path, sizeof(path), "/frag/grown in turns %u.bin", i);
            CHECK(append(path, 1500 + 200 * i));
        }
    CHECK_EQ(f_mkdir("/gaps"), FR_OK);
    char path[40];
    for (unsigned i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), i % 2 ? "/gaps/hole %u.bin" : "/gaps/kept %u.bin", i);
        CHECK(fsck_disk_put_file(path, 2000 + 500 * i, 0));
    }
    for (unsigned i = 1; i < 8; i += 2) {
        snprintf(path, sizeof(path), "/gaps/hole %u.bin", i);
        CHECK_EQ(f_unlink(path), FR_OK);
    }
    fsck_disk_unmount();
    return d;
}

TEST(builder) {
    damage_exfat_t g;
    CHECK(damage_exfat_parse(base, &g));
    CHECK_EQ(g.spc, 2);
    CHECK(g.count > 100000);
    CHECK(g.vol > 0);                               // MBR: a partition table
    // FatFs agrees with the parse.
    CHECK(fsck_disk_mount(base));
    FATFS *fs = fsck_disk_fs();
    CHECK_EQ(fs->fs_type, FS_EXFAT);
    CHECK_EQ(fs->fatbase, g.fatbase);
    CHECK_EQ(fs->database, g.heap);
    CHECK_EQ(fs->n_fatent - 2, g.count);
    CHECK_EQ(fs->dirbase, g.root);
    fsck_disk_unmount();
    // The tree is all there, and reads as written.
    CHECK(base_fp.n >= 40);
    int i = damage_catalog_find(&base_cat, "/var/log/messages");
    CHECK(i >= 0);
    if (i >= 0)
        CHECK_EQ(base_cat.e[i].size, 70000);
    CHECK(damage_catalog_find(&base_cat, "/dir/sub/caf\xc3\xa9 \xc3\xbcn\xc3\xaf" "code.txt") >= 0);
    CHECK(damage_catalog_find(&base_cat, "/dir/emptydir") >= 0);
    size_t bad = 0;
    for (size_t k = 0; k < base_fp.n; k++)
        bad += !base_fp.e[k].read_ok;
    CHECK_EQ(bad, 0);
    // Both kinds of file: the grown ones FAT-chained, the rest NoFatChain.
    unsigned chained = 0, contig = 0;
    for (size_t k = 0; k < base_cat.n; k++)
        if (!base_cat.e[k].dir && base_cat.e[k].clust)
            *(base_cat.e[k].contig ? &contig : &chained) += 1;
    CHECK_EQ(chained, GROWN_FILES);
    CHECK(contig > 30);
    CHECK(damage_catalog_find(&base_cat, "/gaps/kept 0.bin") >= 0);
}

TEST(snapshot_restore_exact) {
    fsck_disk_t *copy = fsck_disk_copy(base);
    CHECK(fsck_disk_equal(copy, base));
    fsck_disk_snapshot(base);
    uint8_t buf[SECTOR];
    uint64_t rng = 12345;
    for (unsigned round = 0; round < 3; round++) {
        for (unsigned i = 0; i < 500; i++) {
            rng = rng * 6364136223846793005ull + 1442695040888963407ull;
            uint64_t lba = (rng >> 33) % (fsck_disk_sectors(base) / 64);    // old and new sectors
            fill(buf, (uint8_t)(i | 1));
            fsck_disk_put(base, lba, buf);
        }
        CHECK(!fsck_disk_equal(copy, base));
        uint64_t lbas[4];
        CHECK(fsck_disk_changed(base, lbas, 4) > 0);
        fsck_disk_restore(base);
        CHECK(fsck_disk_equal(copy, base));
        CHECK_EQ(fsck_disk_changed(base, lbas, 4), 0);
    }
    // Writing a sector with what it already holds isn't a change.
    fsck_disk_get(base, 0, buf);
    fsck_disk_put(base, 0, buf);
    uint64_t lba;
    CHECK_EQ(fsck_disk_changed(base, &lba, 1), 0);
    fill(buf, 0x5A);
    fsck_disk_put(base, 3, buf);
    CHECK_EQ(fsck_disk_changed(base, &lba, 1), 1);
    CHECK_EQ(lba, 3);
    fsck_disk_restore(base);
    CHECK(fsck_disk_equal(copy, base));
    fsck_disk_free(copy);
}

// --- the runner, with toy repairs -----------------------------------------------------------

static const uint64_t toy_seq[] = {100, 101, 102, 100, 103, 104};
#define TOY_N (sizeof(toy_seq) / sizeof(toy_seq[0]))

typedef struct {
    bool nondeterministic;      // every other run writes in another order
    bool keep_going;            // ignores failures and writes on
    bool claim_success;         // returns 0 even after a failure
    unsigned runs;
} toy_t;

// Write i (from 1) fills toy_seq[i - 1] with i; each write reads its sector first.
static int toy_repair(const fsck_io_t *io, void *ctx) {
    toy_t *t = ctx;
    uint8_t buf[SECTOR];
    bool failed = false;
    t->runs++;
    for (size_t i = 0; i < TOY_N; i++) {
        size_t k = i;
        if (t->nondeterministic && t->runs % 2 && (i == 1 || i == 2))
            k = 3 - i;                  // odd runs swap writes 2 and 3
        if (!io->read(io->ctx, toy_seq[k], 1, buf)) {
            failed = true;
            if (!t->keep_going)
                break;
        }
        fill(buf, (uint8_t)(k + 1));
        if (!io->write(io->ctx, toy_seq[k], 1, buf)) {
            failed = true;
            if (!t->keep_going)
                break;
        }
    }
    return failed && !t->claim_success ? 1 : 0;
}

static unsigned after_calls, clean_calls;

// Fails exactly when writes 1-3 have landed and write 4 hasn't.
static bool toy_after(fsck_disk_t *d, void *ctx, FILE *out) {
    (void)ctx;
    after_calls++;
    bool bad = first_byte(d, 102) == 3 && first_byte(d, 100) == 1;
    if (bad && out)
        fprintf(out, "  toy: the state after write 3\n");
    return !bad;
}

static bool toy_clean(fsck_disk_t *d, void *ctx, FILE *out) {
    (void)ctx;
    (void)out;
    clean_calls++;
    return first_byte(d, 100) == 4 && first_byte(d, 101) == 2 && first_byte(d, 102) == 3 &&
           first_byte(d, 103) == 5 && first_byte(d, 104) == 6;
}

static bool always(fsck_disk_t *d, void *ctx, FILE *out) {
    (void)d;
    (void)ctx;
    (void)out;
    return true;
}

TEST(runner_visits_every_n) {
    fsck_disk_t *d = fsck_disk_new(1000);
    toy_t t = {0};
    fault_run_t r = {.name = "toy", .seed = 1, .disk = d, .repair = toy_repair, .repair_ctx = &t,
                     .after = always, .clean = toy_clean};
    fault_result_t res;
    CHECK(fault_dry_run(&r, &res));
    CHECK_EQ(res.total_writes, TOY_N);
    CHECK_EQ(res.total_reads, TOY_N);
    CHECK_EQ(first_byte(d, 100), 0);                // the dry run is undone

    clean_calls = 0;
    CHECK_EQ(fault_run(&r, FAULT_CUT, &res), 0);
    CHECK_EQ(res.cases, TOY_N + 1);                 // N = 0 … 6
    CHECK_EQ(clean_calls, 1 + TOY_N + 1);           // the dry run, then once per case
    CHECK_EQ(fault_run(&r, FAULT_FAIL_WRITE, &res), 0);
    CHECK_EQ(res.cases, TOY_N);
    CHECK_EQ(fault_run(&r, FAULT_FAIL_READ, &res), 0);
    CHECK_EQ(res.cases, TOY_N);
    CHECK_EQ(fault_run_all(&r, &res), 0);
    CHECK_EQ(res.cases, 3 * TOY_N + 1);
    CHECK_EQ(first_byte(d, 100), 0);
    fsck_disk_free(d);
}

static char *capture_buf;
static size_t capture_len;

TEST(runner_catches_and_reports) {
    fsck_disk_t *d = fsck_disk_new(1000);
    toy_t t = {0};
    FILE *out = open_memstream(&capture_buf, &capture_len);
    fault_run_t r = {.name = "toy", .seed = 1234, .disk = d, .repair = toy_repair,
                     .repair_ctx = &t, .after = toy_after, .clean = toy_clean, .out = out};
    fault_result_t res;
    after_calls = 0;
    CHECK_EQ(fault_run(&r, FAULT_CUT, &res), 1);
    CHECK_EQ(res.first_failure, 3);
    CHECK_EQ(after_calls, TOY_N + 1);
    // A failed write 4 or read 4 leaves the same state.
    CHECK_EQ(fault_run(&r, FAULT_FAIL_WRITE, &res), 1);
    CHECK_EQ(res.first_failure, 4);
    CHECK_EQ(fault_run(&r, FAULT_FAIL_READ, &res), 1);
    CHECK_EQ(res.first_failure, 4);
    fclose(out);
    CHECK(strstr(capture_buf, "fault run toy, seed 1234: cut after N=3 (of 6)") != NULL);
    CHECK(strstr(capture_buf, "toy: the state after write 3") != NULL);
    CHECK(strstr(capture_buf, "    #3 lba 102\n    #4 lba 100 (dropped)") != NULL);
    CHECK(strstr(capture_buf, "fail write N=4 (of 6)") != NULL);
    CHECK(strstr(capture_buf, "fail read N=4 (of 6)") != NULL);
    free(capture_buf);

    // Repair that isn't deterministic, writes after a failure, or claims success.
    out = open_memstream(&capture_buf, &capture_len);
    r.out = out;
    r.after = always;
    t = (toy_t){.nondeterministic = true};
    CHECK(fault_run(&r, FAULT_CUT, &res) > 0);
    t = (toy_t){.keep_going = true};
    CHECK_EQ(fault_run(&r, FAULT_FAIL_WRITE, &res), TOY_N - 1);    // all but the last write
    t = (toy_t){.claim_success = true};
    CHECK_EQ(fault_run(&r, FAULT_FAIL_READ, &res), TOY_N);
    fclose(out);
    CHECK(strstr(capture_buf, "isn't deterministic") != NULL);
    CHECK(strstr(capture_buf, "repair wrote after a failed read or write") != NULL);
    CHECK(strstr(capture_buf, "(after the failure)") != NULL);
    CHECK(strstr(capture_buf, "repair reported success after a failed read or write") != NULL);
    free(capture_buf);
    fsck_disk_free(d);
}

// --- fingerprints ---------------------------------------------------------------------------

static uint64_t cluster_lba(const damage_exfat_t *g, uint32_t c) {
    return g->heap + (uint64_t)(c - 2) * g->spc;
}

static void flip(fsck_disk_t *d, uint64_t lba, uint32_t ofs) {
    uint8_t s[SECTOR];
    fsck_disk_get(d, lba, s);
    s[ofs] ^= 0x40;
    fsck_disk_put(d, lba, s);
}

TEST(fingerprints) {
    damage_exfat_t g;
    CHECK(damage_exfat_parse(base, &g));
    fsck_fp_t again, changed;
    CHECK(fsck_fp_take(base, &again));
    CHECK_EQ(fsck_fp_diff(&base_fp, &again, NULL, 0, NULL), 0);
    CHECK_EQ(fsck_fnv1a64(FSCK_FNV1A64_INIT, "a", 1), 0xAF63DC4C8601EC8Cull);   // the FNV vector

    // One byte of a file: that file differs, and nothing else.
    const char *path = "/dir/sub/deep.bin";
    int i = damage_catalog_find(&base_cat, path);
    CHECK(i >= 0);
    if (i < 0)
        return;
    fsck_disk_snapshot(base);
    flip(base, cluster_lba(&g, base_cat.e[i].clust) + 1, 17);
    CHECK(fsck_fp_take(base, &changed));
    FILE *out = open_memstream(&capture_buf, &capture_len);
    CHECK_EQ(fsck_fp_diff(&base_fp, &changed, NULL, 0, out), 1);
    fclose(out);
    CHECK(!strcmp(capture_buf, "  /dir/sub/deep.bin: bytes differ\n"));
    free(capture_buf);
    const char *ex[] = {path};
    CHECK_EQ(fsck_fp_diff(&base_fp, &changed, ex, 1, NULL), 0);
    const char *ex_dir[] = {"/dir/"};
    CHECK_EQ(fsck_fp_diff(&base_fp, &changed, ex_dir, 1, NULL), 0);
    const char *ex_other[] = {"/di"};
    CHECK_EQ(fsck_fp_diff(&base_fp, &changed, ex_other, 1, NULL), 1);
    fsck_fp_free(&changed);
    fsck_disk_restore(base);

    // Bytes no file holds: the slack after a file's end, a free cluster.
    i = damage_catalog_find(&base_cat, "/README.TXT");          // 100 bytes in a 1 KB cluster
    CHECK(i >= 0);
    if (i < 0)
        return;
    flip(base, cluster_lba(&g, base_cat.e[i].clust), 200);
    flip(base, cluster_lba(&g, g.count), 5);
    CHECK(fsck_fp_take(base, &changed));
    CHECK_EQ(fsck_fp_diff(&base_fp, &changed, NULL, 0, NULL), 0);
    fsck_fp_free(&changed);
    fsck_disk_restore(base);

    // The write probe adds one file, and only that.
    CHECK(fsck_fp_write_probe(base, "/probe.bin", 5000));
    CHECK(fsck_fp_take(base, &changed));
    CHECK_EQ(fsck_fp_diff(&base_fp, &changed, NULL, 0, NULL), 1);
    const char *ex_probe[] = {"/probe.bin"};
    CHECK_EQ(fsck_fp_diff(&base_fp, &changed, ex_probe, 1, NULL), 0);
    fsck_fp_free(&changed);
    fsck_disk_restore(base);
    fsck_fp_free(&again);
}

// --- random damage --------------------------------------------------------------------------

#define SEEDS 300

static bool same_fault(const damage_fault_t *x, const damage_fault_t *y) {
    return x->kind == y->kind && x->file[0] == y->file[0] && x->file[1] == y->file[1] &&
           x->n_clusters == y->n_clusters && x->value[0] == y->value[0] &&
           x->value[1] == y->value[1] &&
           !memcmp(x->clusters, y->clusters, sizeof(x->clusters)) && !strcmp(x->what, y->what);
}

TEST(damage_random_seeds) {
    unsigned seen[DAMAGE_EXFAT_KINDS] = {0}, faults[DAMAGE_FAULTS_MAX + 1] = {0};
    fsck_disk_snapshot(base);
    for (uint64_t seed = 1; seed <= SEEDS; seed++) {
        static damage_t dm, again;
        fsck_disk_restore(base);
        CHECK(damage_random(base, &base_cat, damage_exfat_kinds, DAMAGE_EXFAT_KINDS, seed, &dm));
        CHECK(dm.n >= 1 && dm.n <= DAMAGE_FAULTS_MAX);
        CHECK(dm.f[0].kind->repairable);
        if (dm.n <= DAMAGE_FAULTS_MAX)
            faults[dm.n]++;
        for (unsigned i = 0; i < dm.n; i++)
            seen[dm.f[i].kind - damage_exfat_kinds]++;
        fsck_disk_t *first = fsck_disk_copy(base);

        // The same seed, the same damage.
        fsck_disk_restore(base);
        CHECK(damage_random(base, &base_cat, damage_exfat_kinds, DAMAGE_EXFAT_KINDS, seed,
                            &again));
        CHECK_EQ(again.n, dm.n);
        for (unsigned i = 0; i < dm.n && i < again.n; i++)
            CHECK(same_fault(&dm.f[i], &again.f[i]));
        CHECK(fsck_disk_equal(first, base));
        fsck_disk_free(first);

        // FatFs mounts it, and the files it didn't break read the same.
        fsck_fp_t fp;
        const char *broken[2 * DAMAGE_FAULTS_MAX];
        size_t nb = damage_broken_paths(&dm, &base_cat, broken, 2 * DAMAGE_FAULTS_MAX);
        CHECK(fsck_fp_take(base, &fp));
        size_t diffs = fsck_fp_diff(&base_fp, &fp, broken, nb, stderr);
        CHECK_EQ(diffs, 0);
        if (diffs)
            damage_print(&dm, stderr);
        fsck_fp_free(&fp);
    }
    fsck_disk_restore(base);
    for (unsigned k = 0; k < DAMAGE_EXFAT_KINDS; k++)
        CHECK(seen[k] > 0);
    for (unsigned n = 1; n <= DAMAGE_FAULTS_MAX; n++)
        CHECK(faults[n] > 0);
    // Another seed, other damage.
    static damage_t x, y;
    CHECK(damage_random(base, &base_cat, damage_exfat_kinds, DAMAGE_EXFAT_KINDS, 1, &x));
    fsck_disk_restore(base);
    CHECK(damage_random(base, &base_cat, damage_exfat_kinds, DAMAGE_EXFAT_KINDS, 3, &y));
    fsck_disk_restore(base);
    CHECK(x.n != y.n || !same_fault(&x.f[0], &y.f[0]));
}

// --- the whole loop, with a toy repair over random damage -----------------------------------

// A stand-in repair that knows the damage: each lost run's bits cleared, one sector per write,
// stopping at the first error (§10.2). `zero_first` makes it wrong: it first writes the FAT
// entry of a FAT-chained file's first cluster as free, and puts it back at the end.
typedef struct {
    const damage_t *dm;
    damage_exfat_t g;
    const damage_entry_t *victim;
    bool zero_first;
} lost_repair_t;

static bool set_entry(const fsck_io_t *io, uint64_t lba, uint32_t ofs, uint32_t v) {
    uint8_t s[SECTOR];
    if (!io->read(io->ctx, lba, 1, s))
        return false;
    for (unsigned i = 0; i < 4; i++)
        s[ofs + i] = (uint8_t)(v >> (8 * i));
    return io->write(io->ctx, lba, 1, s);
}

static uint32_t fat_read(const fsck_io_t *io, const damage_exfat_t *g, uint32_t c, bool *ok) {
    uint8_t s[SECTOR];
    *ok = io->read(io->ctx, g->fatbase + c / 128, 1, s);
    const uint8_t *e = s + 4 * (c % 128);
    return *ok ? (uint32_t)e[0] | (uint32_t)e[1] << 8 | (uint32_t)e[2] << 16 |
                 (uint32_t)e[3] << 24 : 0;
}

// Clear cluster `c`'s bit; a bit already clear (an earlier run, cut short, cleared it) isn't
// written.
static bool clear_bit(const fsck_io_t *io, const damage_exfat_t *g, uint32_t c) {
    uint8_t s[SECTOR];
    uint32_t bit = c - 2;
    uint64_t lba = g->bitmap + bit / 4096;
    if (!io->read(io->ctx, lba, 1, s))
        return false;
    uint8_t m = (uint8_t)(1u << (bit % 8));
    if (!(s[bit / 8 % SECTOR] & m))
        return true;
    s[bit / 8 % SECTOR] = (uint8_t)(s[bit / 8 % SECTOR] & ~m);
    return io->write(io->ctx, lba, 1, s);
}

static bool is_lost(const damage_fault_t *f) {
    return f->kind->apply == damage_exfat_kinds[DAMAGE_X_LOST_RUN].apply;
}

static int lost_repair(const fsck_io_t *io, void *ctx) {
    const lost_repair_t *t = ctx;
    const damage_exfat_t *g = &t->g;
    uint32_t keep = 0, c = t->victim ? t->victim->clust : 0;
    bool ok = true;
    if (t->zero_first) {
        keep = fat_read(io, g, c, &ok);
        if (!ok || !set_entry(io, g->fatbase + c / 128, 4 * (c % 128), 0))
            return 1;
    }
    for (unsigned i = 0; i < t->dm->n; i++) {
        const damage_fault_t *f = &t->dm->f[i];
        if (!is_lost(f))
            continue;
        for (uint32_t k = 0; k < f->n_clusters; k++)
            if (!clear_bit(io, g, f->clusters[k]))
                return 1;
    }
    if (t->zero_first && !set_entry(io, g->fatbase + c / 128, 4 * (c % 128), keep))
        return 1;
    return 0;
}

typedef struct {
    const fsck_fp_t *before;            // before the damage
    const char *broken[2 * DAMAGE_FAULTS_MAX];
    size_t n_broken;
    const lost_repair_t *repair;
} lost_props_t;

static bool files_same(fsck_disk_t *d, void *ctx, FILE *out) {
    const lost_props_t *p = ctx;
    fsck_fp_t fp;
    if (!fsck_fp_take(d, &fp)) {
        if (out)
            fprintf(out, "  host FatFs can't mount the image\n");
        return false;
    }
    size_t diffs = fsck_fp_diff(p->before, &fp, p->broken, p->n_broken, out);
    fsck_fp_free(&fp);
    return diffs == 0;
}

static bool lost_freed(fsck_disk_t *d, void *ctx, FILE *out) {
    const lost_props_t *p = ctx;
    const damage_exfat_t *g = &p->repair->g;
    for (unsigned i = 0; i < p->repair->dm->n; i++) {
        const damage_fault_t *f = &p->repair->dm->f[i];
        if (!is_lost(f))
            continue;
        for (uint32_t k = 0; k < f->n_clusters; k++)
            if (damage_bit_get(d, g, f->clusters[k])) {
                if (out)
                    fprintf(out, "  cluster %u still marked in use\n", (unsigned)f->clusters[k]);
                return false;
            }
    }
    return files_same(d, ctx, out) && fsck_fp_write_probe(d, "/after repair.bin", 3000);
}

TEST(runner_over_random_damage) {
    // A table of a few kinds: its entries are copies, so a kind is known by its apply().
    const damage_kind_t table[] = {
        damage_exfat_kinds[DAMAGE_X_LOST_RUN],
        damage_exfat_kinds[DAMAGE_X_CROSS_LINK],
        damage_exfat_kinds[DAMAGE_X_SIZE_LARGER],
    };
    uint32_t cases = 0;
    for (uint64_t seed = 1; seed <= 8; seed++) {
        fsck_disk_t *d = fsck_disk_copy(base);
        static damage_t dm;
        CHECK(damage_random(d, &base_cat, table, 3, seed, &dm));
        lost_repair_t rep = {.dm = &dm};
        CHECK(damage_exfat_parse(d, &rep.g));
        lost_props_t props = {.before = &base_fp, .repair = &rep};
        props.n_broken = damage_broken_paths(&dm, &base_cat, props.broken,
                                             2 * DAMAGE_FAULTS_MAX);
        fault_run_t r = {.name = "lost runs", .seed = seed, .disk = d, .repair = lost_repair,
                         .repair_ctx = &rep, .after = files_same, .clean = lost_freed,
                         .prop_ctx = &props};
        fault_result_t res;
        CHECK_EQ(fault_run_all(&r, &res), 0);
        cases += res.cases;
        if (res.failures)
            damage_print(&dm, stderr);
        fsck_disk_free(d);
    }
    CHECK(cases > 30);

    // The wrong order is caught: cut after write 1, a file's chain breaks at its first cluster.
    fsck_disk_t *d = fsck_disk_copy(base);
    static const damage_t none = {.n = 0};
    int v = damage_catalog_find(&base_cat, "/frag/grown in turns 0.bin");
    CHECK(v >= 0 && !base_cat.e[v].contig);
    if (v < 0) {
        fsck_disk_free(d);
        return;
    }
    lost_repair_t rep = {.dm = &none, .zero_first = true, .victim = &base_cat.e[v]};
    CHECK(damage_exfat_parse(d, &rep.g));
    lost_props_t props = {.before = &base_fp, .repair = &rep};
    FILE *out = open_memstream(&capture_buf, &capture_len);
    fault_run_t r = {.name = "wrong order", .disk = d, .repair = lost_repair,
                     .repair_ctx = &rep, .after = files_same, .clean = lost_freed,
                     .prop_ctx = &props, .out = out};
    fault_result_t res;
    CHECK(fault_run(&r, FAULT_CUT, &res) > 0);
    CHECK_EQ(res.first_failure, 1);
    fclose(out);
    CHECK(strstr(capture_buf, "/frag/grown in turns 0.bin") != NULL);
    free(capture_buf);
    fsck_disk_free(d);
}

// The base image, its fingerprints and catalogue, shared by the tests below. A test that
// changes the base image takes a snapshot and restores it, or works on a copy.
static void setup(void) {
    base = make_base();
    CHECK(fsck_fp_take(base, &base_fp));
    CHECK(damage_catalog(base, &base_cat));
}

static void teardown(void) {
    fsck_fp_free(&base_fp);
    damage_catalog_free(&base_cat);
    fsck_disk_free(base);
}

TEST_MAIN(
    RUN(fault_layer_counts);
    RUN(fault_layer_cut);
    RUN(fault_layer_fail_write);
    RUN(fault_layer_fail_read);
    setup();
    RUN(builder);
    RUN(snapshot_restore_exact);
    RUN(runner_visits_every_n);
    RUN(runner_catches_and_reports);
    RUN(fingerprints);
    RUN(damage_random_seeds);
    RUN(runner_over_random_damage);
    teardown();
)
