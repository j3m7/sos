// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Differential test of the directory tables (#1008, docs/design/dir-table.md §9.3): a seeded
// sequence of FatFs operations applied to two identical RAM disks mounted at once, "0:" with the
// tables on and "1:" with them off, comparing every result, every FILINFO and every listing after
// each step, then the two images byte for byte and `sd check`'s checker on the result. The host
// FatFs runs with SOS_DIRTABLE_VERIFY, so each table answer is also checked against a scan.
//
// Names include non-ASCII ones (Latin-1, Latin Extended-A, Greek, Cyrillic, and characters that
// are their own upper case), looked up in other case; the model folds names with FatFs's own
// ff_wtoupper, so a name it holds must be found (and refused as new) in any case. Now and then
// both volumes f_chdir() and the operations go through relative paths. A fifth seed has 512 B
// clusters: maps of many entries whose stride doubles. A second test cuts the power during
// directory writes with the tables on and checks the volume against the tables-off one (#1035).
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
#include "fs/fat/dirtable_ff.h"
#include "files/fsck.h"
#endif

#define SEEDS     5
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

// The current directory both volumes were f_chdir()'d to (#1035): -1 none (absolute paths),
// NDIRS the root, else one of dname. Paths to a name then go relative from it, in rel_style:
// 0 "name", 1 "./name"; another directory's stay absolute, since exFAT directories have no ".."
// entry for FatFs to follow. Never rnd() here: the plain build makes fewer calls, and the two
// must draw the same numbers.
static int cwd_dir = -1, rel_style;
static unsigned chdirs;                 // into a directory, relative paths from there

static void path_of(char *out, size_t cap, int vol, int d, const char *name) {
    if (!name) snprintf(out, cap, "%d:/%s", vol, dname[d]);
    else if (cwd_dir < 0) snprintf(out, cap, "%d:/%s/%s", vol, dname[d], name);
    else if (cwd_dir == NDIRS) snprintf(out, cap, "%d:%s%s/%s", vol, rel_style ? "./" : "", dname[d], name);
    else if (cwd_dir == d) snprintf(out, cap, "%d:%s%s", vol, rel_style ? "./" : "", name);
    else snprintf(out, cap, "%d:/%s/%s", vol, dname[d], name);
}

// ---------------------------------------------------------------- UTF-8, and case as FatFs sees it

static unsigned utf8_next(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    unsigned c = *p++;
    if (c >= 0xF0) {
        c = (c & 7) << 18 | (p[0] & 0x3Fu) << 12 | (p[1] & 0x3Fu) << 6 | (p[2] & 0x3Fu);
        p += 3;
    } else if (c >= 0xE0) {
        c = (c & 15) << 12 | (p[0] & 0x3Fu) << 6 | (p[1] & 0x3Fu);
        p += 2;
    } else if (c >= 0xC0) {
        c = (c & 31) << 6 | (p[0] & 0x3Fu);
        p += 1;
    }
    *s = (const char *)p;
    return c;
}

// At most 3 bytes: gen_char() and other_case_of() stay below U+10000.
static size_t utf8_put(char *o, unsigned c) {
    if (c < 0x80) {
        o[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        o[0] = (char)(0xC0 | c >> 6);
        o[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    o[0] = (char)(0xE0 | c >> 12);
    o[1] = (char)(0x80 | (c >> 6 & 0x3F));
    o[2] = (char)(0x80 | (c & 0x3F));
    return 3;
}

// The same name to FatFs: each character equal once up-cased by ff_wtoupper (exFAT's up-case
// table is made from it).
static bool same_name(const char *a, const char *b) {
    while (*a && *b)
        if (ff_wtoupper(utf8_next(&a)) != ff_wtoupper(utf8_next(&b))) return false;
    return !*a && !*b;
}

// The character in its other case, as ff_wtoupper sees it: its upper case, or a lower case that
// up-cases to it (the usual offsets of Latin, Greek and Cyrillic), or itself.
static unsigned other_case_of(unsigned c) {
    unsigned u = (unsigned)ff_wtoupper(c);
    if (u != c) return u;
    static const unsigned delta[] = {0x20, 0x50, 1};
    for (unsigned i = 0; i < sizeof delta / sizeof delta[0]; i++)
        if ((unsigned)ff_wtoupper(c + delta[i]) == c) return c + delta[i];
    return c;
}

// ---------------------------------------------------------------- names

// One character of a non-ASCII name: ASCII, Latin-1, Latin Extended-A, Greek, Cyrillic, or one
// that is its own upper case (ß, digits, CJK, kana).
static unsigned gen_char(void) {
    unsigned c;
    switch (rnd(7)) {
    case 0: return 'a' + rnd(26);
    case 1:
        c = 0xC0 + rnd(0x40);
        return c == 0xD7 || c == 0xF7 ? 0xE9 : c;      // not × or ÷
    case 2: return 0x100 + rnd(0x80);
    case 3:
        c = 0x391 + rnd(0x39);
        return c == 0x3A2 ? 0x3A3 : c;                  // 0x3A2 is unassigned
    case 4: return 0x410 + rnd(0x40);
    case 5: return rnd(2) ? 0x400 + rnd(0x10) : 0x450 + rnd(0x10);
    default: {
        static const unsigned self[] = {0xDF, '0', '7', 0x4E2D, 0x6587, 0x3042, 0x30AB};
        return self[rnd(sizeof self / sizeof self[0])];
    }
    }
}

static unsigned non_ascii_names;

static void gen_name(char *out, unsigned seq) {
    static const char al[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.";
    switch (rnd(7)) {
    case 6: {                   // non-ASCII, now and then with a counter (shared NameHash values)
        size_t n = 0;
        for (unsigned i = 0, len = 2 + rnd(30); i < len; i++) n += utf8_put(out + n, gen_char());
        if (rnd(2)) n += (size_t)snprintf(out + n, 16, "%u", seq);
        out[n] = 0;
        non_ascii_names++;
        break;
    }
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
    case 3: {                   // long, now and then the longest: 17 to 19 entries, which
                                // with 512 B clusters can stretch a directory by two (#1083)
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

// The same name in other case, as a lookup may spell it: each character flipped or not.
static unsigned other_case_non_ascii;      // non-ASCII characters flipped to a different one

static void other_case(char *out, const char *in) {
    size_t n = 0;
    while (*in) {
        unsigned c = utf8_next(&in);
        if (rnd(2)) {
            unsigned o = other_case_of(c);
            other_case_non_ascii += o != c && c >= 0x80;
            c = o;
        }
        n += utf8_put(out + n, c);
    }
    out[n] = 0;
}

static int find_name(int d, const char *name) {
    for (unsigned i = 0; i < md[d].n; i++)
        if (same_name(md[d].name[i], name)) return (int)i;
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

// A listing of directory d on every volume, entry by entry ("." when it is the current one).
static void op_list(int d) {
    DIR dir[2];
    FRESULT r[2];
    for (int v = 0; v < nvol; v++) {
        char p[300];
        if (cwd_dir == d) snprintf(p, sizeof p, "%d:.", v);
        else path_of(p, sizeof p, v, d, NULL);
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

// Both volumes into directory c (NDIRS: the root); -1: the root, and absolute paths again.
static void change_dir(int c, int style) {
    for (int v = 0; v < nvol; v++) {
        char p[32];
        if (c >= 0 && c < NDIRS) path_of(p, sizeof p, v, c, NULL);
        else snprintf(p, sizeof p, "%d:/", v);
        same(f_chdir(p), v, "chdir", c >= 0 && c < NDIRS ? dname[c] : "/");
    }
    if (res0 == FR_OK) {
        cwd_dir = c;
        rel_style = style;
        chdirs += c >= 0;
    }
}

// Directory d emptied, deleted (hook 6) and made again with its first cluster after `near`.
static void remake(int d, DWORD near) {
    if (cwd_dir == d) change_dir(NDIRS, rel_style);    // FatFs won't delete the current one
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
    cwd_dir = -1;                       // a mount starts at the root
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
        int had = find_name(d, name);
        FRESULT r = op_create(d, name, FA_CREATE_NEW, rnd(100));
        if (r == FR_OK) model_add(d, name, 0);
        // FatFs and the model agree on which names are the same (up-cased by ff_wtoupper).
        if (had >= 0) CHECK_EQ(r, md[d].is_dir[had] ? FR_DENIED : FR_EXIST);
        else if (md[d].n < MAXN) CHECK(r != FR_EXIST);
    } else if (op < 45 && md[d].n) {                    // create over an existing name
        int i = (int)rnd(md[d].n);
        other_case(other, md[d].name[i]);
        BYTE mode = rnd(2) ? FA_CREATE_NEW : FA_CREATE_ALWAYS;
        FRESULT r = op_create(d, other, mode, rnd(60));
        if (mode == FA_CREATE_NEW) CHECK_EQ(r, md[d].is_dir[i] ? FR_DENIED : FR_EXIST);
    } else if (op < 60) {                               // stat: present (any case) or missing
        if (md[d].n && rnd(2)) {
            other_case(other, md[d].name[rnd(md[d].n)]);
            CHECK_EQ(op_stat(d, other), FR_OK);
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
    } else if (op < 99) {                               // f_chdir: relative paths from here on
        change_dir((int)rnd(NDIRS + 2) - 1, (int)rnd(2));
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
static const dirtable_env_t env = {e_alloc, e_release, e_largest, e_reserve, e_now, NULL, false};
static const char *plain_file;
#endif

static uint64_t digests[SEEDS][2];

#ifndef DT_DIFF_PLAIN
// sd check's problem lines, so a failure says what it found.
static void fsck_line(void *ctx, const char *line) {
    (void)ctx;
    if (strncmp(line, "note: ", 6)) fprintf(stderr, "sd check: %s\n", line);
}

// sd check's checker on an unmounted image: no problems.
static void check_clean(fsck_disk_t *dk) {
    static uint8_t mem[64 * 1024];
    fsck_io_t io = {fsck_disk_read, fsck_line, NULL, dk, fsck_disk_sectors(dk), ff_wtoupper};
    fsck_t *f = fsck_new(&io, mem, sizeof mem);
    CHECK(f != NULL);
    int st = FSCK_MORE;
    while (f && (st = fsck_step(f, 4096)) == FSCK_MORE) {}
    CHECK_EQ(st, FSCK_DONE);
    if (f) CHECK_EQ(fsck_result(f)->problems, 0);
}
#endif

static void run_seed(unsigned seed) {
    rng = seed * 2654435761u;
    fill_seq = step_seq = 0;
    cwd_dir = -1;
    model_clear();
#ifndef DT_DIFF_PLAIN
    dirtable_init(&env);
    static const size_t budgets[SEEDS] = {DT_BUDGET, 6 * 1024, 12 * 1024, DT_BUDGET, DT_BUDGET};
#endif
    // 4 KB clusters (FatFs's default at this size), 32 KB as on dev-1's card, and 512 B: maps of
    // many entries (the stride doubling) and of few.
    static const DWORD au[SEEDS] = {0, 32768, 0, 32768, 512};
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
    check_clean(disk[0]);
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
    non_ascii_names = other_case_non_ascii = chdirs = 0;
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
    printf("names: %u non-ASCII made, %u non-ASCII characters looked up in other case; %u chdirs "
           "(relative paths)\n", non_ascii_names, other_case_non_ascii, chdirs);
    CHECK(non_ascii_names > 500);
    CHECK(other_case_non_ascii > 500);
    CHECK(chdirs > 20);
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

// #1083: with 512 B clusters (16 entries), a full directory and a 255-character name (an entry
// set of 19) stretch the directory by two clusters. Unfixed FatFs (R0.15, and R0.16) failed in two
// ways: a contiguous directory or the root gave FR_INT_ERR and lost a cluster (the root's chain
// then reached a free cluster), and a fragmented one grew by one cluster, its set's last entries
// past its size (sd check: a cut set). The size is the one f_opendir() loads from the directory's
// entry in its parent, as other systems read it.
static void long_name_in(const char *dir, unsigned clusters) {
    char p[300];
    size_t n = (size_t)snprintf(p, sizeof p, "%s/", dir);
    for (unsigned i = 0; i < 255; i++) p[n + i] = (char)('a' + i % 26);
    p[n + 255] = 0;
    FIL f;
    CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
    f_close(&f);
    FILINFO fi;
    CHECK_EQ(f_stat(p, &fi), FR_OK);
    if (clusters) {
        DIR d;
        CHECK_EQ(f_opendir(&d, dir), FR_OK);
        CHECK_EQ(d.obj.objsize, clusters * 512);
        CHECK_EQ(d.obj.stat & 4, 0);
        f_closedir(&d);
    }
}

// The shape of a directory's chain as its entry says: 2 contiguous (no FAT chain), 0 FAT chain.
static int chain_shape(const char *dir) {
    DIR d;
    CHECK_EQ(f_opendir(&d, dir), FR_OK);
    int st = d.obj.stat;
    f_closedir(&d);
    return st;
}

// 16 sets of 3 entries: three clusters, full.
static void fill_three_clusters(const char *dir) {
    char p[32];
    for (unsigned i = 0; i < 16; i++) {
        snprintf(p, sizeof p, "%s/f%02u", dir, i);
        FIL f;
        CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
        f_close(&f);
    }
    DIR d;
    CHECK_EQ(f_opendir(&d, dir), FR_OK);
    CHECK_EQ(d.obj.objsize, 3 * 512);
    f_closedir(&d);
}

TEST(a_name_that_stretches_a_directory_by_two_clusters) {
    dirtable_init(&env);
    dirtable_ff_enable(0, 1);
    fsck_disk_t *dk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 512);
    CHECK(dk != NULL);
    CHECK(fsck_disk_mount(dk));
    char p[32];
    // Contiguous: nothing else was allocated while /d grew.
    CHECK_EQ(f_mkdir("/d"), FR_OK);
    fill_three_clusters("/d");
    CHECK_EQ(chain_shape("/d"), 2);
    long_name_in("/d", 5);                      // 48 + 19 entries: five clusters, not four
    // Fragmented: a file's cluster after each of /e's.
    CHECK_EQ(f_mkdir("/e"), FR_OK);
    for (unsigned i = 0; i < 16; i++) {
        snprintf(p, sizeof p, "/e/f%02u", i);
        FIL f;
        CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
        f_close(&f);
        if (i % 5 == 4) {                       // 15 of 16 used: the next set needs a cluster
            snprintf(p, sizeof p, "/x%u", i);
            UINT bw;
            CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
            CHECK_EQ(f_write(&f, p, 1, &bw), FR_OK);
            f_close(&f);
        }
    }
    CHECK_EQ(chain_shape("/e"), 0);
    long_name_in("/e", 5);
    // The root (no size of its own, one cluster when made): sets of 3 until 2 or fewer entries
    // are free at the end of its last cluster, which a long name's 19 leave two clusters short of.
    // The end is where f_readdir() stops: the first never-used entry.
    for (unsigned i = 0;; i++) {
        DIR d;
        FILINFO fi;
        CHECK_EQ(f_opendir(&d, "/"), FR_OK);
        while (f_readdir(&d, &fi) == FR_OK && fi.fname[0]) {}
        unsigned at = d.dptr / 32 % 16;         // entries used in the last cluster
        f_closedir(&d);
        if (at == 0 || at >= 14) break;
        snprintf(p, sizeof p, "/r%u", i);
        FIL f;
        CHECK_EQ(f_open(&f, p, FA_CREATE_NEW | FA_WRITE), FR_OK);
        f_close(&f);
    }
    long_name_in("", 0);
    fsck_disk_unmount();
    check_clean(dk);
    fsck_disk_free(dk);
}

// ---------------------------------------------------------------- power cuts (#1035)

#define CUT_FILES 600
#define CUT_OPS   30

// The directory writes cut: creates, renames and deletes in /b, which has a table by then.
static void cut_ops(void) {
    char p[80], q[80];
    for (unsigned i = 0; i < CUT_OPS; i++) {
        FIL f;
        switch (i % 3) {
        case 0:
            snprintf(p, sizeof p, "/b/cut-%02u-with-a-longer-name", i);
            if (f_open(&f, p, FA_CREATE_NEW | FA_WRITE) == FR_OK) {
                UINT bw;
                f_write(&f, "twenty bytes of text", 20, &bw);
                f_close(&f);
            }
            break;
        case 1:
            snprintf(p, sizeof p, "/b/file-%04u-with-a-longer-name", i * 7);
            snprintf(q, sizeof q, "/b/renamed-%02u", i);
            f_rename(p, q);
            break;
        default:
            snprintf(p, sizeof p, "/b/file-%04u-with-a-longer-name", i * 11 + 1);
            f_unlink(p);
            break;
        }
    }
}

// What the volume answers after the cut: every name the run touched, and a new create.
static void after_cut(FRESULT *out) {
    char p[80];
    FILINFO fi;
    unsigned n = 0;
    for (unsigned i = 0; i < CUT_OPS; i++) {
        snprintf(p, sizeof p, "/b/cut-%02u-with-a-longer-name", i);
        out[n++] = f_stat(p, &fi);
        snprintf(p, sizeof p, "/b/renamed-%02u", i);
        out[n++] = f_stat(p, &fi);
        snprintf(p, sizeof p, "/B/FILE-%04u-WITH-A-LONGER-NAME", i * 7);
        out[n++] = f_stat(p, &fi);
        snprintf(p, sizeof p, "/b/file-%04u-with-a-longer-name", i * 11 + 1);
        out[n++] = f_stat(p, &fi);
    }
    FIL f;
    out[n] = f_open(&f, "/b/after-the-cut", FA_CREATE_NEW | FA_WRITE);
    if (out[n] == FR_OK) f_close(&f);
}

// One run on a copy of `base`: the tables on or off, the power cut after `cut` sectors written
// (-1: no cut), then a mount, which must have no table, and the answers.
static fsck_disk_t *cut_run(const fsck_disk_t *base, int on, int64_t cut, FRESULT *answers) {
    fsck_disk_t *dk = fsck_disk_copy(base);
    dirtable_ff_enable(0, on);
    CHECK(fsck_disk_mount(dk));
    FILINFO fi;
    CHECK_EQ(f_stat("/b/not-there", &fi), FR_NO_FILE);  // builds /b's table, when on
    CHECK_EQ(dirtable_stats().tables, (unsigned)on);
    fsck_disk_writes = 0;
    fsck_disk_cut_after = cut;
    cut_ops();
    fsck_disk_cut_after = -1;
    fsck_disk_unmount();                                // the power is gone: nothing more written
    CHECK(fsck_disk_mount(dk));
    CHECK_EQ(dirtable_stats().tables, 0);               // no table survives the remount
    after_cut(answers);
    fsck_disk_unmount();
    return dk;
}

// A power cut between a directory write and its sync, with the tables on (their own answers,
// no self-check), must leave the volume the tables-off run leaves when cut at the same sector,
// and the volume must answer the same afterwards.
TEST(a_power_cut_with_the_tables_on_leaves_what_it_leaves_without) {
    dirtable_init(&env);
    dirtable_set_budget(DT_BUDGET);
    fsck_disk_t *base = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(base != NULL);
    CHECK(fsck_disk_mount(base));
    CHECK_EQ(f_mkdir("/b"), FR_OK);
    char p[80];
    for (unsigned i = 0; i < CUT_FILES; i++) {
        snprintf(p, sizeof p, "/b/file-%04u-with-a-longer-name", i);
        CHECK(fsck_disk_put_file(p, i % 3 ? 0 : 100, i));
    }
    fsck_disk_unmount();
    // The writes the whole run makes, uncut.
    static FRESULT a_on[4 * CUT_OPS + 1], a_off[4 * CUT_OPS + 1];
    fsck_disk_t *dk = cut_run(base, 0, -1, a_off);
    uint32_t writes = fsck_disk_writes;
    fsck_disk_free(dk);
    CHECK(writes > CUT_OPS);
    dirtable_ff_verify(0);
    unsigned cuts = 0;
    for (uint32_t cut = 0; cut <= writes; cut += writes / 60 ? writes / 60 : 1, cuts++) {
        fsck_disk_t *on = cut_run(base, 1, cut, a_on);
        fsck_disk_t *off = cut_run(base, 0, cut, a_off);
        CHECK(fsck_disk_equal(on, off));
        CHECK(!memcmp(a_on, a_off, sizeof a_on));
        fsck_disk_free(on);
        fsck_disk_free(off);
    }
    printf("power cuts: %u, of %u sectors written uncut\n", cuts, writes);
    CHECK(cuts > 30);
    dirtable_ff_verify(1);
    dirtable_ff_enable(0, 1);
    fsck_disk_free(base);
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
    RUN(a_name_that_stretches_a_directory_by_two_clusters);
    RUN(a_power_cut_with_the_tables_on_leaves_what_it_leaves_without);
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
