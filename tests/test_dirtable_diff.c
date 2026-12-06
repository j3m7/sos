// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Differential test of the directory tables (#1008, docs/design/dir-table.md §9.3): a seeded
// sequence of FatFs operations applied to two identical RAM disks mounted at once, "0:" with the
// tables on and "1:" with them off, comparing every result, every FILINFO and every listing after
// each step, then the two images byte for byte and `sd check`'s checker on the result. The host
// FatFs runs with SOS_DIRTABLE_VERIFY, so each table answer is also checked against a scan.
//
// Built twice. test_dirtable_diff links the patched FatFs (fatfs_host); dirtable_diff_plain
// (DT_DIFF_PLAIN) links FatFs without the patch (fatfs_host_plain), runs the same seeds on one
// volume and writes each final image's digest to the file it's given. test_dirtable_diff, given
// that file, checks its two volumes against it: a disabled table means unpatched FatFs.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "fsck_disk.h"
#include "test.h"

#ifndef DT_DIFF_PLAIN
#include "files/dirtable.h"
#include "files/dirtable_ff.h"
#include "files/fsck.h"
#endif

#define SEEDS     4
#define STEPS     3000
#define NDIRS     4             // /a /b /c /d; /b grows large, /c holds subdirectories
#define MAXN      2200          // names per directory in the model
#define NAMEMAX   256

typedef struct {
    char *name[MAXN];
    unsigned char is_dir[MAXN];
    unsigned n;
} mdir_t;

static mdir_t md[NDIRS];
static const char *const dname[NDIRS] = {"a", "b", "c", "d"};
static int nvol;                // 2 (patched), 1 (plain)
static unsigned rng;

static unsigned rnd(unsigned n) {
    rng = rng * 1103515245u + 12345u;
    return (rng >> 8) % n;
}

static void path_of(char *out, size_t cap, int vol, int d, const char *name) {
    if (name) snprintf(out, cap, "%d:/%s/%s", vol, dname[d], name);
    else snprintf(out, cap, "%d:/%s", vol, dname[d]);
}

// ---------------------------------------------------------------- names

static void gen_name(char *out, unsigned seq) {
    static const char al[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.";
    switch (rnd(6)) {
    case 0:                     // one counter: many shared NameHash values (§6)
        snprintf(out, NAMEMAX, "file%06u.txt", seq);
        break;
    case 1:                     // SOS mail names
        snprintf(out, NAMEMAX, "%u.%u.sos;2,%s", 1000 + seq, 7777u, rnd(2) ? "S" : "RS");
        break;
    case 2: {                   // a length on a name entry's boundary (15 units), +-1
        unsigned len = 15 * (1 + rnd(4)) + rnd(3) - 1;
        for (unsigned i = 0; i < len; i++) out[i] = al[rnd(sizeof al - 1)];
        out[len] = 0;
        if (out[len - 1] == '.') out[len - 1] = 'x';
        break;
    }
    case 3: {                   // long, now and then the longest
        unsigned len = rnd(8) ? 30 + rnd(40) : 200 + rnd(56);
        for (unsigned i = 0; i < len; i++) out[i] = al[rnd(52)];
        out[len] = 0;
        break;
    }
    default:                    // short
        snprintf(out, NAMEMAX, "%c%u", 'a' + rnd(26), seq % 977);
        break;
    }
}

// The same name in other case, as a lookup may spell it.
static void other_case(char *out, const char *in) {
    size_t i = 0;
    for (; in[i]; i++) {
        char c = in[i];
        if (rnd(2)) c = (char)(c >= 'a' && c <= 'z' ? c - 32 : c >= 'A' && c <= 'Z' ? c + 32 : c);
        out[i] = c;
    }
    out[i] = 0;
}

static int find_name(int d, const char *name) {
    for (unsigned i = 0; i < md[d].n; i++)
        if (!strcasecmp(md[d].name[i], name)) return (int)i;
    return -1;
}

static void model_add(int d, const char *name, int is_dir) {
    if (md[d].n >= MAXN) return;
    md[d].is_dir[md[d].n] = (unsigned char)is_dir;
    md[d].name[md[d].n++] = strdup(name);
}

static void model_del(int d, int i) {
    free(md[d].name[i]);
    md[d].n--;
    md[d].name[i] = md[d].name[md[d].n];
    md[d].is_dir[i] = md[d].is_dir[md[d].n];
}

// ---------------------------------------------------------------- operations on every volume

static FRESULT res0;            // volume 0's result of the last operation
static unsigned mismatches;

static void same(FRESULT r, int vol, const char *what, const char *name) {
    if (vol == 0) {
        res0 = r;
        return;
    }
    if (r != res0) {
        mismatches++;
        fprintf(stderr, "%s \"%s\": volume 0 gave %d, volume %d gave %d\n", what, name, res0, vol,
                r);
        CHECK_EQ(r, res0);
    }
}

static FRESULT op_create(int d, const char *name, BYTE mode, unsigned size) {
    for (int v = 0; v < nvol; v++) {
        char p[300];
        path_of(p, sizeof p, v, d, name);
        FIL f;
        FRESULT r = f_open(&f, p, mode | FA_WRITE);
        if (r == FR_OK) {
            char buf[128];
            for (unsigned i = 0; i < size && i < sizeof buf; i++) buf[i] = (char)((unsigned)(unsigned char)name[0] + i);
            UINT bw;
            FRESULT w = f_write(&f, buf, size < sizeof buf ? size : sizeof buf, &bw);
            FRESULT c = f_close(&f);
            if (w != FR_OK) r = w;
            else if (c != FR_OK) r = c;
        }
        same(r, v, "create", name);
    }
    return res0;
}

static FRESULT op_stat(int d, const char *name) {
    FILINFO fi0;
    memset(&fi0, 0, sizeof fi0);
    for (int v = 0; v < nvol; v++) {
        char p[300];
        path_of(p, sizeof p, v, d, name);
        FILINFO fi;
        memset(&fi, 0, sizeof fi);
        FRESULT r = f_stat(p, &fi);
        same(r, v, "stat", name);
        if (v == 0) {
            fi0 = fi;
        } else if (r == FR_OK && (fi.fsize != fi0.fsize || fi.fattrib != fi0.fattrib ||
                                  fi.fdate != fi0.fdate || fi.ftime != fi0.ftime ||
                                  strcmp(fi.fname, fi0.fname))) {
            mismatches++;
            CHECK(!"FILINFO differs between the volumes");
        }
    }
    return res0;
}

static FRESULT op_rename(int d, const char *from, int d2, const char *to) {
    for (int v = 0; v < nvol; v++) {
        char p[300], q[300];
        path_of(p, sizeof p, v, d, from);
        path_of(q, sizeof q, v, d2, to);
        same(f_rename(p, q), v, "rename", from);
    }
    return res0;
}

static FRESULT op_unlink(int d, const char *name) {
    for (int v = 0; v < nvol; v++) {
        char p[300];
        path_of(p, sizeof p, v, d, name);
        same(f_unlink(p), v, "unlink", name);
    }
    return res0;
}

static FRESULT op_mkdir(int d, const char *name) {
    for (int v = 0; v < nvol; v++) {
        char p[300];
        path_of(p, sizeof p, v, d, name);
        same(f_mkdir(p), v, "mkdir", name);
    }
    return res0;
}

// A listing of directory d on every volume, entry by entry.
static void op_list(int d) {
    DIR dir[2];
    FRESULT r[2];
    for (int v = 0; v < nvol; v++) {
        char p[300];
        path_of(p, sizeof p, v, d, NULL);
        r[v] = f_opendir(&dir[v], p);
        same(r[v], v, "opendir", dname[d]);
    }
    if (r[0] != FR_OK) return;
    for (;;) {
        FILINFO fi[2];
        for (int v = 0; v < nvol; v++) {
            r[v] = f_readdir(&dir[v], &fi[v]);
            same(r[v], v, "readdir", dname[d]);
        }
        if (r[0] != FR_OK || !fi[0].fname[0]) break;
        if (nvol == 2 && (strcmp(fi[0].fname, fi[1].fname) || fi[0].fsize != fi[1].fsize)) {
            mismatches++;
            CHECK(!"listings differ between the volumes");
            break;
        }
    }
    for (int v = 0; v < nvol; v++) f_closedir(&dir[v]);
}

// ---------------------------------------------------------------- the cluster map (§4.7)

// Volume 0's view of directory d, as FatFs opens it: its start cluster and whether its chain is
// contiguous (exFAT's NoFatChain, obj.stat 2).
static void dir_info(int d, DWORD *sclust, int *contiguous) {
    char p[32];
    path_of(p, sizeof p, 0, d, NULL);
    DIR dir;
    *sclust = 0;
    *contiguous = 0;
    if (f_opendir(&dir, p) != FR_OK) return;
    *sclust = dir.obj.sclust;
    *contiguous = dir.obj.stat == 2;
    f_closedir(&dir);
}

// Deletes what a subdirectory of d holds (the model doesn't track it), on every volume.
static void empty_subdir(int d, const char *name) {
    char p[300];
    snprintf(p, sizeof p, "0:/%s/%s", dname[d], name);
    DIR dir;
    if (f_opendir(&dir, p) != FR_OK) return;
    static char inner[64][NAMEMAX];
    unsigned n = 0;
    FILINFO fi;
    while (n < 64 && f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) snprintf(inner[n++], NAMEMAX, "%.*s", NAMEMAX - 1, fi.fname);
    f_closedir(&dir);
    for (unsigned i = 0; i < n; i++) {
        char rel[2 * NAMEMAX + 2];
        snprintf(rel, sizeof rel, "%.*s/%.*s", NAMEMAX - 1, name, NAMEMAX - 1, inner[i]);
        op_unlink(d, rel);
    }
}

static unsigned same_cluster, conversions, regrowths;

// Points every volume's next allocation just past cluster c (FatFs allocates onward from
// last_clst). The same on each volume, so the images stay equal.
static void allocate_after(DWORD c) {
    fsck_disk_fs()->last_clst = c;
    if (nvol == 2) fsck_disk_fs1()->last_clst = c;
}

// Directory d emptied, deleted (hook 6) and made again with its first cluster after `near`.
static void remake(int d, DWORD near) {
    while (md[d].n) {
        char nm[NAMEMAX];
        snprintf(nm, sizeof nm, "%s", md[d].name[0]);
        if (md[d].is_dir[0]) empty_subdir(d, nm);
        op_unlink(d, nm);
        CHECK_EQ(res0, FR_OK);
        model_del(d, 0);
    }
    for (int v = 0; v < nvol; v++) {
        char p[32];
        path_of(p, sizeof p, v, d, NULL);
        same(f_unlink(p), v, "rmdir", dname[d]);
    }
    allocate_after(near);
    for (int v = 0; v < nvol; v++) {
        char p[32];
        path_of(p, sizeof p, v, d, NULL);
        same(f_mkdir(p), v, "mkdir", dname[d]);
    }
}

// n files in d; empty ones take no cluster, so they leave d's chain contiguous. A miss every 50
// builds the table (and its map) once d is large enough.
static unsigned fill_seq, step_seq;     // names: each seed starts them again (run_seed())

static void fill(int d, unsigned n, unsigned size) {
    char name[NAMEMAX];
    for (unsigned i = 0; i < n; i++) {
        snprintf(name, sizeof name, "filled-%u-file-with-a-longer-name", 900000 + fill_seq++);
        if (op_create(d, name, FA_CREATE_NEW, size) == FR_OK) model_add(d, name, 0);
        if (i % 50 == 49) op_stat(d, "not-there");
    }
}

// /b, mapped by now, deleted and made again at the same start cluster: a stale map keyed by that
// cluster would send FatFs to the old directory's clusters (§4.7, hook 6).
static void remake_b(void) {
    DWORD before, after;
    int contiguous;
    dir_info(1, &before, &contiguous);
    remake(1, before - 1);
    dir_info(1, &after, &contiguous);
    same_cluster += before > 2 && after == before;
    fill(1, 200, 0);
}

// /d made again in the disk's empty upper half and grown contiguous with its table and map, then
// given files with data, which interleave with its clusters: its next stretch turns the chain
// into a FAT chain under the map (fill_first_frag(), §4.7).
static void remake_d(void) {
    DWORD scl;
    int contiguous;
    remake(3, fsck_disk_fs()->n_fatent / 4 * 3);
    fill(3, 400, 0);
    dir_info(3, &scl, &contiguous);
    if (!contiguous) return;
#ifndef DT_DIFF_PLAIN
    uint32_t at, c;                     // its table has a map now
    if (!dirtable_cluster(fsck_disk_fs()->id, scl, 1, &at, &c)) return;
#endif
    regrowths++;
    for (unsigned i = 0; i < 40 && contiguous; i++) {
        fill(3, 50, 10);
        dir_info(3, &scl, &contiguous);
    }
    conversions += !contiguous;
}

// ---------------------------------------------------------------- the run

static fsck_disk_t *disk[2];

static void mount_all(void) {
    CHECK(fsck_disk_mount(disk[0]));
    if (nvol == 2) CHECK(fsck_disk_mount1(disk[1]));
}

static void unmount_all(void) {
    fsck_disk_unmount();
    if (nvol == 2) fsck_disk_unmount1();
}

static uint64_t digest(const fsck_disk_t *dk) {
    uint64_t h = 1469598103934665603ull;
    uint8_t buf[512];
    for (uint64_t s = 0; s < fsck_disk_sectors(dk); s++) {
        fsck_disk_get(dk, s, buf);
        for (unsigned i = 0; i < sizeof buf; i++) h = (h ^ buf[i]) * 1099511628211ull;
    }
    return h;
}

static void one_step(unsigned step) {
    char name[NAMEMAX], other[NAMEMAX];
    int d = rnd(10) < 6 ? 1 : (int)rnd(NDIRS);          // /b most of the time: it grows large
    unsigned op = rnd(100);
    bool grow = (step / 400) % 3 != 2;                  // two phases of growth, one of shrinking
    if (op < (grow ? 40u : 15u)) {                      // create a new name
        gen_name(name, step_seq++);
        if (op_create(d, name, FA_CREATE_NEW, rnd(100)) == FR_OK) model_add(d, name, 0);
    } else if (op < 45 && md[d].n) {                    // create over an existing name
        int i = (int)rnd(md[d].n);
        other_case(other, md[d].name[i]);
        op_create(d, other, rnd(2) ? FA_CREATE_NEW : FA_CREATE_ALWAYS, rnd(60));
    } else if (op < 60) {                               // stat: present (any case) or missing
        if (md[d].n && rnd(2)) {
            other_case(other, md[d].name[rnd(md[d].n)]);
            op_stat(d, other);
        } else {
            gen_name(name, 100000 + rnd(100000));
            op_stat(d, name);
        }
    } else if (op < (grow ? 70u : 80u) && md[d].n) {     // rename, in place or across
        int i = (int)rnd(md[d].n);
        int d2 = rnd(3) ? d : (int)rnd(NDIRS);
        unsigned how = rnd(10);
        if (how == 0) other_case(name, md[d].name[i]);                  // same name, other case
        else if (how == 1 && md[d2].n) strcpy(name, md[d2].name[rnd(md[d2].n)]);   // onto one
        else gen_name(name, step_seq++);
        char from[NAMEMAX];
        strcpy(from, md[d].name[i]);
        int is_dir = md[d].is_dir[i];
        if (op_rename(d, from, d2, name) == FR_OK) {
            model_del(d, i);
            int j = find_name(d2, name);
            if (j >= 0) model_del(d2, j);
            model_add(d2, name, is_dir);
        }
    } else if (op < 88 && md[d].n) {                    // delete
        int i = (int)rnd(md[d].n);
        char nm[NAMEMAX];
        strcpy(nm, md[d].name[i]);
        if (op_unlink(d, nm) == FR_OK) model_del(d, i);
    } else if (op < 91) {                               // a directory: make one, or delete one
        d = 2;
        int i = md[d].n ? (int)rnd(md[d].n) : -1;
        if (i >= 0 && md[d].is_dir[i] && rnd(2)) {
            char nm[NAMEMAX];
            strcpy(nm, md[d].name[i]);
            if (op_unlink(d, nm) == FR_OK) {
                model_del(d, i);
                snprintf(name, sizeof name, "%s", nm);  // its cluster reused at once (§5.3)
                if (op_mkdir(d, name) == FR_OK) model_add(d, name, 1);
            }
        } else {
            snprintf(name, sizeof name, "sub%u", step_seq++);
            if (op_mkdir(d, name) == FR_OK) {
                model_add(d, name, 1);
                char inner[NAMEMAX + 32];               // something in it, now and then
                snprintf(inner, sizeof inner, "%s/inside%u", name, step_seq);
                if (rnd(2) && op_create(d, inner, FA_CREATE_NEW, 3) != FR_OK) CHECK(0);
            }
        }
    } else if (op < 97) {
        op_list(d);
    } else if (op < 98) {                               // unmount and mount (hook 7)
        unmount_all();
        mount_all();
    }
    if (step == STEPS / 3) remake_d();
    if (step == STEPS * 2 / 3) remake_b();
}

static void model_clear(void) {
    for (int d = 0; d < NDIRS; d++)
        while (md[d].n) model_del(d, 0);
}

#ifndef DT_DIFF_PLAIN
static void *e_alloc(size_t n) { return malloc(n); }
static void e_release(void *p) { free(p); }
static size_t e_largest(void) { return (size_t)1 << 30; }
static size_t e_reserve(void) { return 0; }
static uint32_t now_ms;
static uint32_t e_now(void) { return now_ms; }
static const dirtable_env_t env = {e_alloc, e_release, e_largest, e_reserve, e_now, NULL};
static const char *plain_file;
#endif

static uint64_t digests[SEEDS][2];

static void run_seed(unsigned seed) {
    rng = seed * 2654435761u;
    fill_seq = step_seq = 0;
    model_clear();
#ifndef DT_DIFF_PLAIN
    dirtable_init(&env);
    static const size_t budgets[SEEDS] = {DT_BUDGET, 6 * 1024, 12 * 1024, DT_BUDGET};
#endif
    // 4 KB clusters (FatFs's default at this size), and 32 KB as on dev-1's card: maps of many
    // entries (the stride doubling) and of few.
    static const DWORD au[SEEDS] = {0, 32768, 0, 32768};
#ifndef DT_DIFF_PLAIN
    dirtable_set_budget(budgets[seed % SEEDS]);
    dirtable_ff_enable(0, 1);
    dirtable_ff_enable(1, 0);
#endif
    for (int v = 0; v < nvol; v++) {
        disk[v] = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, au[seed % SEEDS]);
        CHECK(disk[v] != NULL);
    }
    mount_all();
    for (int d = 0; d < NDIRS; d++) {
        for (int v = 0; v < nvol; v++) {
            char p[32];
            path_of(p, sizeof p, v, d, NULL);
            same(f_mkdir(p), v, "mkdir", dname[d]);
        }
    }
    int failures0 = test_failures;
    for (unsigned step = 0; step < STEPS && test_failures == failures0; step++) {
        one_step(step);
#ifndef DT_DIFF_PLAIN
        now_ms += 50;
        if (step % 200 == 0) dirtable_poll();
        if (step % 777 == 0) dirtable_pressure();
#endif
    }
    unmount_all();
    for (int v = 0; v < nvol; v++) digests[seed][v] = digest(disk[v]);
#ifndef DT_DIFF_PLAIN
    CHECK(fsck_disk_equal(disk[0], disk[1]));
    // sd check's checker on the result: no problems.
    static uint8_t mem[64 * 1024];
    fsck_io_t io = {fsck_disk_read, NULL, NULL, disk[0], fsck_disk_sectors(disk[0]), ff_wtoupper};
    fsck_t *f = fsck_new(&io, mem, sizeof mem);
    CHECK(f != NULL);
    int st = FSCK_MORE;
    while (f && (st = fsck_step(f, 4096)) == FSCK_MORE) {}
    CHECK_EQ(st, FSCK_DONE);
    if (f) CHECK_EQ(fsck_result(f)->problems, 0);
#endif
    for (int v = 0; v < nvol; v++) fsck_disk_free(disk[v]);
}

#ifndef DT_DIFF_PLAIN
// Every seed (both cluster sizes), compared with the tables-off volume and with unpatched FatFs's
// images. With the self-check on (as in Debug images), each answer the table gives is repeated by a
// scan and the scan's is used; with it off (Release), the volume runs on the table's own answers,
// so only the comparison with the other volume and the images can catch a wrong one.
static void differential(int verify) {
    dirtable_ff_verify(verify);
    mismatches = same_cluster = conversions = regrowths = 0;
    dirtable_ff_stats_t before = dirtable_ff_stats();
    dirtable_stats_t mod = {0};
    for (unsigned s = 0; s < SEEDS; s++) {
        run_seed(s);
        dirtable_stats_t m = dirtable_stats();
        mod.kept += m.kept;
        mod.evictions += m.evictions;
        mod.drops += m.drops;
    }
    dirtable_ff_stats_t st = dirtable_ff_stats();
    printf("self-check %s; tables: %u lookups (%u absent, %u found, %u stale), %u hints, %u checked by a scan; "
           "%u kept, %u evicted, %u dropped; %u mismatches between the volumes\n",
           verify ? "on" : "off", st.lookups - before.lookups, st.absent - before.absent, st.hits - before.hits,
           st.stale - before.stale, st.hints - before.hints, st.verified - before.verified,
           mod.kept, mod.evictions, mod.drops, mismatches);
    printf("cluster maps: %u jumps; /b remade at its old cluster %u of %u times; /d contiguous with "
           "a map %u times, then FAT-chained %u times\n",
           st.seeks - before.seeks, same_cluster, SEEDS, regrowths, conversions);
    CHECK_EQ(mismatches, 0);
    if (verify)
        CHECK(st.verified - before.verified > 1000);
    else
        CHECK_EQ(st.verified - before.verified, 0);
    // The tables were really used: answers of each kind, and allocation hints.
    CHECK(st.absent - before.absent > 1000);
    CHECK(st.hits - before.hits > 1000);
    CHECK(st.hints - before.hints > 500);
    CHECK(mod.kept > 10);
    // And the maps (§4.7): jumps, each compared with a walk; a mapped directory deleted and made
    // again at the same cluster; contiguous directories with maps turned into FAT chains.
    CHECK(st.seeks - before.seeks > 1000);
    CHECK_EQ(same_cluster, SEEDS);
    CHECK_EQ(regrowths, SEEDS);
    CHECK_EQ(conversions, SEEDS);
    if (plain_file) {
        FILE *fp = fopen(plain_file, "r");
        CHECK(fp != NULL);
        for (unsigned s = 0; fp && s < SEEDS; s++) {
            unsigned long long want = 0;
            CHECK_EQ(fscanf(fp, "%llx", &want), 1);
            CHECK(digests[s][0] == want);       // tables on: the same image as unpatched FatFs
            CHECK(digests[s][1] == want);       // tables off: the same
        }
        if (fp) fclose(fp);
    }
    dirtable_ff_verify(1);
}

TEST(the_tables_answer_as_plain_fatfs_does) { differential(1); }

TEST(the_tables_answer_alone_as_plain_fatfs_does) { differential(0); }

TEST(every_result_falls_in_a_group_of_hook_8) {
    // §5.4: the refusals FatFs gives before changing anything keep the tables; FR_DENIED drops
    // them only after a write; everything else always drops them.
    static const FRESULT keep[] = {FR_OK, FR_NO_FILE, FR_NO_PATH, FR_INVALID_NAME, FR_EXIST,
        FR_LOCKED, FR_TOO_MANY_OPEN_FILES, FR_WRITE_PROTECTED, FR_INVALID_OBJECT,
        FR_INVALID_DRIVE, FR_NOT_ENABLED, FR_NO_FILESYSTEM, FR_INVALID_PARAMETER};
    static const FRESULT drop[] = {FR_DISK_ERR, FR_INT_ERR, FR_NOT_READY, FR_MKFS_ABORTED,
        FR_TIMEOUT, FR_NOT_ENOUGH_CORE};
    unsigned seen = 0;
    for (unsigned i = 0; i < sizeof keep / sizeof keep[0]; i++, seen++)
        CHECK_EQ(dirtable_ff_group(keep[i]), DT_LEAVE_OK);
    CHECK_EQ(dirtable_ff_group(FR_DENIED), DT_LEAVE_DENIED);
    seen++;
    for (unsigned i = 0; i < sizeof drop / sizeof drop[0]; i++, seen++)
        CHECK_EQ(dirtable_ff_group(drop[i]), DT_LEAVE_ERROR);
    CHECK_EQ(seen, FR_INVALID_PARAMETER + 1);   // every FRESULT, none left out
}

// Reviewer's sequence (#1029): tables switched off, a create, tables on again. A table kept across
// the off period would answer "absent" for the new name and let a second one be made.
TEST(switching_the_tables_off_and_on_drops_them) {
    dirtable_init(&env);
    dirtable_ff_verify(0);                      // the table's own answers, not the scan's
    dirtable_ff_enable(0, 1);
    fsck_disk_t *dk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(dk != NULL);
    CHECK(fsck_disk_mount(dk));
    CHECK_EQ(f_mkdir("/b"), FR_OK);
    char p[64];
    for (unsigned i = 0; i < 600; i++) {
        snprintf(p, sizeof p, "/b/file-%04u-with-a-longer-name", i);
        FIL f;
        CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
        f_close(&f);
    }
    FILINFO fi;
    CHECK_EQ(f_stat("/b/not-there", &fi), FR_NO_FILE);  // builds /b's table
    CHECK_EQ(dirtable_stats().tables, 1);
    dirtable_ff_enable(0, 0);
    CHECK_EQ(dirtable_stats().tables, 0);
    FIL f;
    CHECK_EQ(f_open(&f, "/b/new", FA_CREATE_NEW | FA_WRITE), FR_OK);
    f_close(&f);
    dirtable_ff_enable(0, 1);
    CHECK_EQ(f_stat("/b/new", &fi), FR_OK);
    CHECK_EQ(f_open(&f, "/b/NEW", FA_CREATE_NEW | FA_WRITE), FR_EXIST);
    dirtable_ff_enable(0, 1);                   // no change: the table built since stays
    CHECK_EQ(f_stat("/b/not-there-either", &fi), FR_NO_FILE);
    CHECK_EQ(dirtable_stats().tables, 1);
    fsck_disk_unmount();
    fsck_disk_free(dk);
    dirtable_ff_verify(1);
}

int main(int argc, char **argv) {
    nvol = 2;
    if (argc > 2 && !strcmp(argv[1], "--plain")) {
        plain_file = argv[2];
        argv += 2;
        argc -= 2;
    }
    test_argc = argc;
    test_argv = argv;
    RUN(every_result_falls_in_a_group_of_hook_8);
    RUN(switching_the_tables_off_and_on_drops_them);
    RUN(the_tables_answer_as_plain_fatfs_does);
    RUN(the_tables_answer_alone_as_plain_fatfs_does);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
#else
int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: dirtable_diff_plain <digest file>\n");
        return 2;
    }
    nvol = 1;
    FILE *fp = fopen(argv[1], "w");
    if (!fp) return 2;
    for (unsigned s = 0; s < SEEDS; s++) {
        run_seed(s);
        fprintf(fp, "%llx\n", (unsigned long long)digests[s][0]);
    }
    fclose(fp);
    printf("plain FatFs: %u seeds, %d checks, %d failed\n", SEEDS, test_checks, test_failures);
    return test_failures != 0;
}
#endif
