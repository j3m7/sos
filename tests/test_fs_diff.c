// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The differential test (docs/design/ext4.md §8 item 3, #1268): seeded random sequences of the
// layer's calls over a small tree, run on real FatFs (an exFAT RAM disk, as test_fs_layer_fatfs
// has it) and on lwext4 (an ext4 RAM disk, as test_fs_layer_ext4 has it), and compared call by
// call: the code each call returns, the bytes read, sizes, kinds, and listings as sets.
//
// One process holds both backends: a sequence runs whole on FatFs and leaves a trace, one line
// per step, then runs whole on ext4 from a fresh image, and the traces are compared. A mismatch
// prints the seed, the step and both lines.
//
// What isn't compared, as §4 lets the backends differ:
//   - Directory times, identities and sizes (§4.4, §4.1).
//   - FS_NOPATH and FS_NOTDIR: one code here (a file on the way is FS_NOTDIR over ext4).
//   - A file's size and time in fs_stat() and listings while a handle has it open to write:
//     FatFs's entry says what the last sync wrote, ext4's inode says what is there now.
//   - lost+found, in ext4's root.
// Names come from a pool of lower-case letters, so exFAT's case and trailing-dot rules don't
// apply. File times are compared, with the clock moved in even seconds (FAT's 2-second steps).
//
// ctest runs a fixed set of seeds. By hand: test_fs_diff --seeds N [--from S] [--steps K].

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ext4.h>
#include "ff.h"

#include "core/wdog.h"
#include "ext4_ramdisk.h"
#include "files/sdcard.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_backend.h"
#include "fs/fs_ext4.h"
#include "fs/fs_fat.h"
#include "fsck_disk.h"
#include "test.h"
#include "time/timeconv.h"

#define EXT4_IMAGE_BYTES (32u << 20)
#define SLOTS 4
#define LINE 512
#define T0 1798761600                   // 2027-01-01 00:00:00 UTC, even

typedef enum { FAT, EXT4 } side_t;

// --- the two cards ----------------------------------------------------------------------------

static fsck_disk_t *fat_disk;
static uint32_t fat_generation = 1;
static ramdisk_t ext4_rd;
static uint8_t *ext4_formatted;
static int64_t clock_now;
static bool ext4_check = true;

uint32_t sdcard_generation(void) {
    return fat_generation;
}

void wdog_feed(void) {
}

static int64_t ext4_now(void) {
    return clock_now;
}

static void set_clock(int64_t t) {
    clock_now = t;
    WORD fdate, ftime;
    fsck_disk_fattime = timeconv_to_fat(t, &fdate, &ftime) ? (DWORD)fdate << 16 | ftime : 0;
}

static void mount_ext4(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_ext4_backend.mount(&why, &kind, &refusal) != FS_MOUNTED) {
        fprintf(stderr, "test_fs_diff: the ext4 RAM disk doesn't mount: %s (%d) %s\n",
                why.words ? why.words : "", why.code, refusal);
        exit(1);
    }
}

// The side's card as just formatted, mounted, under the layer.
static void start(side_t side) {
    set_clock(T0);
    if (side == FAT) {
        if (!fat_disk) {
            fat_disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
            if (!fat_disk) {
                fprintf(stderr, "test_fs_diff: f_mkfs failed\n");
                exit(1);
            }
            fsck_disk_snapshot(fat_disk);
        } else {
            fsck_disk_unmount();
            fsck_disk_restore(fat_disk);
        }
        if (!fsck_disk_mount(fat_disk)) {
            fprintf(stderr, "test_fs_diff: the FAT RAM disk doesn't mount\n");
            exit(1);
        }
        fat_generation++;
        fs_init(&fs_fat_backend);
        return;
    }
    if (!ext4_formatted) {
        if (!ramdisk_open(&ext4_rd, EXT4_IMAGE_BYTES))
            exit(1);
        fs_ext4_device_t dev = {
            .bd = &ext4_rd.bd,
            .params = &ext4_format_default,
            .bytes = EXT4_IMAGE_BYTES,
            .read = ramdisk_shape_read,
            .read_ctx = &ext4_rd,
            .now = ext4_now,
        };
        fs_ext4_attach(&dev);
        fs_why_t why = { 0 };
        if (fs_ext4_backend.format(NULL, 0, &why) != FS_OK) {
            fprintf(stderr, "test_fs_diff: the ext4 format failed: %s (%d)\n",
                    why.words ? why.words : "", why.code);
            exit(1);
        }
        ext4_formatted = malloc(EXT4_IMAGE_BYTES);
        if (!ext4_formatted)
            exit(1);
        memcpy(ext4_formatted, ext4_rd.image, EXT4_IMAGE_BYTES);
    } else {
        memcpy(ext4_rd.image, ext4_formatted, EXT4_IMAGE_BYTES);
    }
    mount_ext4();
    fs_init(&fs_ext4_backend);
}

// After a sequence on ext4: the image let go and e2fsck's word on it (0: clean).
static int ext4_finish(uint32_t seed) {
    fs_ext4_backend.unmount();
    if (!ext4_check || !ramdisk_have_e2fsck())
        return 0;
    static char out[4096];
    int status = ramdisk_e2fsck(&ext4_rd, out, sizeof out);
    if (status != 0)
        fprintf(stderr, "test_fs_diff: seed %u: e2fsck -fn says %d:\n%s\n", seed, status, out);
    return status;
}

// --- the sequence -----------------------------------------------------------------------------

static uint64_t rng;

static uint32_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

static uint32_t below(uint32_t n) {
    return n ? next() % n : 0;
}

// A path of one to three names from the pool: the same names serve as files and directories,
// so that a file on the way, a directory where a file is wanted and the reverse all come up.
static void random_path(char *out, size_t cap) {
    static const char *const names[] = { "a", "b", "c", "d", "e" };
    unsigned depth = 1 + below(3);
    size_t len = 0;
    for (unsigned i = 0; i < depth; i++)
        len += (size_t)snprintf(out + len, cap - len, "/%s", names[below(5)]);
}

static const unsigned open_flags[] = {
    FS_O_READ,
    FS_O_WRITE | FS_O_CREATE,
    FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC,
    FS_O_WRITE | FS_O_CREATE | FS_O_EXCL,
    FS_O_READ | FS_O_WRITE,
    FS_O_WRITE | FS_O_CREATE | FS_O_APPEND,
    FS_O_READ | FS_O_WRITE | FS_O_CREATE,
    FS_O_WRITE | FS_O_APPEND,
};

typedef struct {
    bool open, writes;
    char path[64];
    fs_file_t f;
} slot_t;

static slot_t slots[SLOTS];

// The code's name, FS_NOTDIR read as FS_NOPATH.
static const char *code(fs_err_t e) {
    static const char *const names[] = {
        "OK", "NOENT", "NOPATH", "EXIST", "NOPATH", "ISDIR", "NOTEMPTY", "ACCES", "BUSY",
        "NOSPC", "NFILE", "NAMETOOLONG", "INVAL", "IO", "NOMEM", "NOCARD", "STALE", "REVOKED",
        "CORRUPT", "ROFS",
    };
    return (unsigned)e < sizeof names / sizeof *names ? names[e] : "?";
}

// Whether a handle has `path` open to write: its size and time are then the backend's own.
static bool written_now(const char *path) {
    for (unsigned i = 0; i < SLOTS; i++)
        if (slots[i].open && slots[i].writes && !strcmp(slots[i].path, path))
            return true;
    return false;
}

static uint32_t hash(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

static void stat_words(char *out, size_t cap, const char *path, const fs_stat_t *st) {
    if (st->kind != FS_KIND_FILE)
        snprintf(out, cap, "dir");
    else if (written_now(path))
        snprintf(out, cap, "file (open to write)");
    else
        snprintf(out, cap, "file %llu t%lld", (unsigned long long)st->size,
                 (long long)st->mtime);
}

static int by_name(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

// A listing as a set: its entries' words, sorted.
static void listing(char *out, size_t cap, const char *path) {
    fs_dir_t d;
    fs_err_t err = fs_opendir(&d, &FS_USER, path);
    if (err != FS_OK) {
        snprintf(out, cap, "opendir %s: %s", path, code(err));
        return;
    }
    static char entries[32][320];
    const char *sorted[32];
    unsigned n = 0;
    for (;;) {
        fs_stat_t st;
        err = fs_readdir(&d, &st);
        if (err != FS_OK || st.name[0] == 0)
            break;
        if (!strcmp(path, "/") && !strcmp(st.name, "lost+found"))
            continue;
        if (n == 32) {
            err = FS_NOMEM;
            break;
        }
        char full[320], words[64];
        if (strlen(st.name) > 16) {
            err = FS_NAMETOOLONG;
            break;
        }
        snprintf(full, sizeof full, "%s/%s", strcmp(path, "/") ? path : "", st.name);
        stat_words(words, sizeof words, full, &st);
        snprintf(entries[n], sizeof entries[n], "%s=%s", st.name, words);
        sorted[n] = entries[n];
        n++;
    }
    fs_err_t closed = fs_closedir(&d);
    qsort(sorted, n, sizeof *sorted, by_name);
    size_t len = (size_t)snprintf(out, cap, "ls %s: %s %s [", path, code(err), code(closed));
    for (unsigned i = 0; i < n && len < cap; i++)
        len += (size_t)snprintf(out + len, cap - len, "%s%s", i ? " " : "", sorted[i]);
    if (len < cap)
        snprintf(out + len, cap - len, "]");
}

// What a path and its parent are, in one letter each: f file, d directory, - missing, ? other.
static char kind_of(const char *path) {
    fs_stat_t st;
    fs_err_t err = fs_stat(&FS_USER, path, &st);
    return err == FS_OK ? (st.kind == FS_KIND_DIR ? 'd' : 'f') : err == FS_NOENT ? '-' : '?';
}

static void kinds(char *out, size_t cap, const char *from, const char *to) {
    char pf[64], pt[64];
    snprintf(pf, sizeof pf, "%s", from);
    snprintf(pt, sizeof pt, "%s", to);
    char *sf = strrchr(pf, '/'), *st = strrchr(pt, '/');
    sf[sf == pf] = 0;
    st[st == pt] = 0;
    snprintf(out, cap, "%c%c %c%c", kind_of(pf), kind_of(from), kind_of(pt), kind_of(to));
}

// A rename that went through: the handles' paths under its old name follow it.
static void moved(const char *from, const char *to) {
    size_t lf = strlen(from);
    for (unsigned i = 0; i < SLOTS; i++) {
        char *p = slots[i].path;
        if (!slots[i].open || strncmp(p, from, lf) || (p[lf] && p[lf] != '/'))
            continue;
        char rest[64];
        size_t lr = strlen(p + lf), lt = strlen(to);
        if (lt + lr >= sizeof slots[i].path)
            continue;                   // can't happen: paths are three short names at most
        memcpy(rest, p + lf, lr + 1);
        memcpy(p, to, lt);
        memcpy(p + lt, rest, lr + 1);
    }
}

static void close_slot(char *out, size_t cap, unsigned s) {
    fs_err_t err = fs_close(&slots[s].f);
    slots[s].open = false;
    snprintf(out, cap, "close %u: %s", s, code(err));
}

// One step: what it did and what came back, in words that must be the same on both sides.
static void step(char *out, size_t cap, uint32_t seed, unsigned k) {
    static uint8_t buf[4096], got_buf[4096];
    unsigned s = below(SLOTS);
    slot_t *sl = &slots[s];
    char path[64], to[64];
    random_path(path, sizeof path);
    switch (below(16)) {
    case 0:
    case 1:
    case 2: {
        if (sl->open) {
            close_slot(out, cap, s);
            return;
        }
        unsigned flags = open_flags[below(sizeof open_flags / sizeof *open_flags)];
        fs_err_t err = fs_open(&sl->f, &FS_USER, path, flags);
        if (err == FS_OK) {
            sl->open = true;
            sl->writes = flags & FS_O_WRITE;
            snprintf(sl->path, sizeof sl->path, "%s", path);
        }
        snprintf(out, cap, "open %u %s %#x: %s", s, path, flags, code(err));
        return;
    }
    case 3:
    case 4: {
        if (!sl->open)
            break;
        size_t n = below(3000);
        for (size_t i = 0; i < n; i++)
            buf[i] = (uint8_t)(seed + k * 31 + i);
        size_t put = 0;
        fs_err_t err = fs_write(&sl->f, buf, n, &put);
        snprintf(out, cap, "write %u %zu: %s %zu, at %llu of %llu", s, n, code(err), put,
                 (unsigned long long)fs_tell(&sl->f), (unsigned long long)fs_size(&sl->f));
        return;
    }
    case 5:
    case 6: {
        if (!sl->open)
            break;
        size_t n = below(sizeof got_buf);
        size_t got = 0;
        fs_err_t err = fs_read(&sl->f, got_buf, n, &got);
        snprintf(out, cap, "read %u %zu: %s %zu %08x, at %llu", s, n, code(err), got,
                 hash(got_buf, got), (unsigned long long)fs_tell(&sl->f));
        return;
    }
    case 7: {
        if (!sl->open)
            break;
        // Within the file: FatFs extends a file with what its clusters held, not zeros.
        uint64_t pos = below((uint32_t)fs_size(&sl->f) + 1);
        fs_err_t err = fs_seek(&sl->f, pos);
        snprintf(out, cap, "seek %u %llu: %s, at %llu of %llu", s, (unsigned long long)pos,
                 code(err), (unsigned long long)fs_tell(&sl->f),
                 (unsigned long long)fs_size(&sl->f));
        return;
    }
    case 8: {
        if (!sl->open)
            break;
        fs_err_t err = below(2) ? fs_truncate(&sl->f) : fs_sync(&sl->f);
        snprintf(out, cap, "truncate/sync %u: %s, size %llu", s, code(err),
                 (unsigned long long)fs_size(&sl->f));
        return;
    }
    case 9:
        if (!sl->open)
            break;
        close_slot(out, cap, s);
        return;
    case 10:
        snprintf(out, cap, "mkdir %s: %s", path, code(fs_mkdir(&FS_USER, path)));
        return;
    case 11:
        snprintf(out, cap, "remove %s: %s", path, code(fs_remove(&FS_USER, path)));
        return;
    case 12:
        random_path(to, sizeof to);
        size_t lf = strlen(path);
        if (!strncmp(to, path, lf) && to[lf] == '/')
            break;                      // into itself: the callers' check (#492), not FatFs's
        char before[64];
        kinds(before, sizeof before, path, to);
        fs_err_t renamed = fs_rename(&FS_USER, path, to, 0);
        if (renamed == FS_OK)
            moved(path, to);
        snprintf(out, cap, "rename %s %s (%s): %s", path, to, before, code(renamed));
        return;
    case 13: {
        fs_stat_t st;
        fs_err_t err = fs_stat(&FS_USER, path, &st);
        char words[64] = "";
        if (err == FS_OK)
            stat_words(words, sizeof words, path, &st);
        snprintf(out, cap, "stat %s: %s %s", path, code(err), words);
        return;
    }
    case 14: {
        char *slash = strrchr(path, '/');
        if (slash == path)
            slash[1] = 0;
        else if (below(2))
            *slash = 0;
        listing(out, cap, path);
        return;
    }
    default:
        set_clock(clock_now + 2 * (1 + below(5)));
        snprintf(out, cap, "clock %lld", (long long)clock_now);
        return;
    }
    snprintf(out, cap, "slot %u closed", s);
}

// The whole sequence on one side, into `trace` (steps + the closing lines).
static void run(side_t side, uint32_t seed, unsigned steps, char (*trace)[LINE]) {
    start(side);
    memset(slots, 0, sizeof slots);
    rng = 0x9E3779B97F4A7C15ull ^ ((uint64_t)seed * 0x100000001B3ull);
    if (rng == 0)
        rng = 1;
    for (unsigned k = 0; k < steps; k++)
        step(trace[k], LINE, seed, k);
    // The end: every handle closed, then the tree listed from the root down two levels.
    for (unsigned s = 0; s < SLOTS; s++) {
        if (slots[s].open)
            close_slot(trace[steps + s], LINE, s);
        else
            snprintf(trace[steps + s], LINE, "slot %u closed", s);
    }
    listing(trace[steps + SLOTS], LINE, "/");
}

static bool full;                       // --full: every step before a difference, not three

static int compare(uint32_t seed, unsigned steps) {
    static char (*fat)[LINE], (*ext)[LINE];
    static unsigned have;
    unsigned lines = steps + SLOTS + 1;
    if (lines > have) {
        free(fat);
        free(ext);
        fat = calloc(lines, LINE);
        ext = calloc(lines, LINE);
        if (!fat || !ext)
            exit(1);
        have = lines;
    }
    run(FAT, seed, steps, fat);
    run(EXT4, seed, steps, ext);
    int status = ext4_finish(seed);
    for (unsigned k = 0; k < lines; k++) {
        if (strcmp(fat[k], ext[k]) != 0) {
            fprintf(stderr, "test_fs_diff: seed %u, step %u:\n  FatFs: %s\n  ext4:  %s\n", seed,
                    k, fat[k], ext[k]);
            for (unsigned j = full || k < 3 ? 0 : k - 3; j < k; j++)
                fprintf(stderr, "  (step %u: %s)\n", j, fat[j]);
            return 1;
        }
    }
    return status ? 1 : 0;
}

static unsigned arg(int argc, char **argv, const char *name, unsigned dflt) {
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], name))
            return (unsigned)strtoul(argv[i + 1], NULL, 0);
    return dflt;
}

int main(int argc, char **argv) {
    unsigned seeds = arg(argc, argv, "--seeds", 200);
    unsigned from = arg(argc, argv, "--from", 1);
    unsigned steps = arg(argc, argv, "--steps", 400);
    test_current = "seeds";
    unsigned stop = arg(argc, argv, "--stop", 5);
    for (int i = 1; i < argc; i++)
        full |= !strcmp(argv[i], "--full");
    unsigned failed = 0;
    for (unsigned seed = from; seed < from + seeds; seed++) {
        test_checks++;
        if (compare(seed, steps) != 0) {
            test_failures++;
            if (++failed == stop) {
                fprintf(stderr, "test_fs_diff: stopping after %u seeds that differ\n", stop);
                break;
            }
        }
    }
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
