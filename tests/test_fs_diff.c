// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The differential test (docs/design/ext4.md §8 item 3, #1268; decision 51): seeded random
// sequences of the layer's calls over a small tree, run on the backend in memory
// (src/fs/fs_mem.c), which most host tests have for a card, and on lwext4 (an ext4 RAM disk, as
// test_fs_layer_ext4 has it), and compared call by call. It is what holds the card in memory to
// ext4's rules: a test that passes on one then passes on the other.
//
// One process holds both backends: a sequence runs whole in memory and leaves a trace, one line
// per step, then runs whole on ext4 from a fresh image, and the traces are compared. A mismatch
// prints the seed, the step and both lines.
//
// Compared: the code each call returns (FS_NOPATH and FS_NOTDIR are two), the bytes read, sizes
// (a file's while it is open to write, and a directory's), kinds, times, modes and owners,
// whether an entry has an identity and whether a handle's is its path's, and listings as sets.
// After every step the root is asked what it is, so its time, mode and owner are compared at
// each one. The names are plain ones, ones that differ only in case or in a dot or a space at
// the end, one of 250 bytes with one of 8 and one of 9 (two long ones and the first fit a whole
// path, with the second they don't), and now and then ".", "..", the ext4 backend's own
// ".removing", and names of 255 and 256 bytes; now and then a '\' where a '/' would be (a byte of a
// name, not a separator), and a '/' ends a path. A close is now and then fs_close_at(), with a time
// the card holds or one it doesn't, or fs_close_as(), with such a time or none and a mode, and a
// rename now and then a replace of one file by another in a directory below the root.
//
// What isn't compared, since the card in memory doesn't model it (fs_mem.c's list):
//   - The value of an identity.
//   - The order of a listing: hash order on ext4, the slots' in memory.
//   - lost+found, in ext4's root.
//   - Space: neither card fills here. No file reaches the size at which the ext4 backend
//     removes or empties in the background, and no directory outgrows a block.
// And one thing set by hand: the root in memory is given the time the ext4 image was made at.
//
// What the sequences don't draw, so that a rule about it could change on one side unseen here:
// fs_dir_tell() and fs_dir_seek(), a directory handle held while its directory is removed,
// mount, unmount, format and a card change, and a ".." after names that fill the path (the
// length counted again). tests/test_fs_layer.c, which runs on both backends, has the first
// two and the card change; the volume calls are each backend's own (fs_mem.c's list).
//
// Each step is made by one of two users or root, drawn (--as below), and the owners and modes the
// creates give are compared with the rest.
//
// ctest runs a fixed set of seeds. By hand: test_fs_diff --seeds N [--from S] [--steps K]
// [--as 0|1|2] (all three, the users alone, root alone).

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ext4.h>

#include "core/wdog.h"
#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/fs.h"
#include "fs/fs_backend.h"
#include "fs/fs_ext4.h"
#include "fs/fs_mem.h"
#include "test.h"

#define EXT4_IMAGE_BYTES (32u << 20)
#define SLOTS 4
#define LINE 2048
#define T0 1798761600                   // 2027-01-01 00:00:00 UTC

typedef enum { MEM, EXT4 } side_t;

// --- the two cards ----------------------------------------------------------------------------

static ramdisk_t ext4_rd;
static uint8_t *ext4_formatted;
static int64_t clock_now;               // its seconds; moment() has the rest
static bool ext4_check = true;

void wdog_feed(void) {
}

// A time with a fraction that follows from its seconds, so that the steps drawn are the same with
// it. 100's is none a card holds.
static fs_time_t moment(int64_t t) {
    return (fs_time_t){ .sec = t, .nsec = t == 100 ? 1000000000u
                                                   : (uint32_t)((uint64_t)t * 387420489u % 1000000000u) };
}

static fs_time_t ext4_now(void) {
    return moment(clock_now);
}

static void set_clock(int64_t t) {
    clock_now = t;
    fs_mem_set_clock(moment(t));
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
    if (side == MEM) {
        fs_mem_reset();
        fs_mem_set_capacity(EXT4_IMAGE_BYTES);      // neither card fills in a sequence
        set_clock(T0);
        fs_init(&fs_mem_backend);
        // The root's date is the format's on the ext4 side: T0, when the image was made.
        if (fs_set_times(&FS_SYSTEM, "/", moment(T0)) != FS_OK)
            exit(1);
        return;
    }
    set_clock(T0);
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

// The pool of names. The same names serve as files and directories, so that a file on the way, a
// directory where a file is wanted and the reverse all come up. Beside three plain names, one
// for each rule of exFAT's that ext4 hasn't (a card was exFAT before): "A" is not "a", "b." is
// not "b", "c " is not "c".
// LONG is 250 bytes: under two of them a name of 8 bytes makes a path of 511, the longest, and
// one of 9 a path too long (FS_EXT4_PATH_MAX), so the limit is met from both sides.
#define L10 "LLLLLLLLLL"
#define L50 L10 L10 L10 L10 L10
#define LONG L50 L50 L50 L50 L50
static const char *const pool[] = { "a", "b", "c", "A", "b.", "c ", "12345678", "123456789", LONG };
// The longest name and one byte more.
#define N50 "NNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNN"
#define N255 N50 N50 N50 N50 N50 "NNNNN"
#define N256 "M" N255
#define POOL (sizeof pool / sizeof *pool)
#define PATH 800                        // three long names and their separators

_Static_assert(sizeof LONG - 1 == 250, "the long name's length");
_Static_assert(sizeof N255 - 1 == 255 && sizeof N256 - 1 == 256, "the longest name, and one more");
_Static_assert(FS_MEM_PATH_MAX == FS_EXT4_PATH_MAX, "the in-memory card's longest path is ext4's");

// A path for the trace: a run of one character (the long names) written short.
static const char *shown(const char *path) {
    static char out[4][PATH];
    static unsigned turn;
    char *o = out[turn++ % 4];
    size_t len = 0;
    for (const char *p = path; *p && len + 16 < PATH;) {
        size_t run = strspn(p, (const char[]){ *p, 0 });
        if (run >= 16) {
            len += (size_t)snprintf(o + len, PATH - len, "<%cx%zu>", *p, run);
            p += run;
        } else {
            o[len++] = *p++;
        }
    }
    o[len] = 0;
    return o;
}

// A path of one to three names from the pool. Now and then a name is ".", "..", the ext4
// backend's own directory or one at the limit of a name's length, a separator is '\', or the
// path ends in '/': the spellings the backends read themselves.
static void random_path(char *out, size_t cap) {
    unsigned depth = 1 + below(3);
    size_t len = 0;
    for (unsigned i = 0; i < depth; i++) {
        unsigned odd = below(48);
        unsigned pick = below(POOL + 3);    // the long name four times as often: three deep
        const char *name = odd == 0 ? ".." : odd == 1 ? "." : odd == 2 ? ".removing"
                         : odd == 3 ? N255 : odd == 4 ? N256
                         : pool[pick < POOL ? pick : POOL - 1];
        char sep = i > 0 && below(16) == 0 ? '\\' : '/';
        len += (size_t)snprintf(out + len, cap - len, "%c%s", sep, name);
    }
    if (below(24) == 0)
        snprintf(out + len, cap - len, "/");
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
    FS_O_READ | FS_O_CREATE,
    FS_O_READ | FS_O_CREATE | FS_O_TRUNC,
    FS_O_READ | FS_O_CREATE | FS_O_EXCL,
};

typedef struct {
    bool open;
    fs_file_t f;
} slot_t;

static slot_t slots[SLOTS];

static const char *code(fs_err_t e) {
    static const char *const names[] = {
        "OK", "NOENT", "NOPATH", "EXIST", "NOTDIR", "ISDIR", "NOTEMPTY", "ACCES", "BUSY",
        "NOSPC", "NFILE", "NAMETOOLONG", "INVAL", "IO", "NOMEM", "NOCARD", "STALE", "REVOKED",
        "CORRUPT", "ROFS",
    };
    return (unsigned)e < sizeof names / sizeof *names ? names[e] : "?";
}

static uint32_t hash(const uint8_t *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

// What fs_stat() and fs_readdir() say of an entry, but the identity's value (the header).
static void stat_words(char *out, size_t cap, const fs_stat_t *st) {
    snprintf(out, cap, "%s %llu t%lld.%09u m%o u%u g%u%s",
             st->kind == FS_KIND_FILE ? "file" : st->kind == FS_KIND_DIR ? "dir" : "other",
             (unsigned long long)st->size,
             (long long)st->mtime.sec, (unsigned)st->mtime.nsec, (unsigned)st->mode, (unsigned)st->uid, (unsigned)st->gid,
             st->id.ino ? "" : " no-id");
}

static int by_name(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

// A listing as a set: its entries' words, sorted.
static void listing(char *out, size_t cap, const char *path) {
    fs_dir_t d;
    fs_err_t err = fs_opendir(&d, &FS_USER, path);
    if (err != FS_OK) {
        snprintf(out, cap, "opendir %s: %s", shown(path), code(err));
        return;
    }
    static char entries[32][384];
    const char *sorted[32];
    unsigned n = 0;
    fs_id_t id = { 0 };
    fs_err_t id_err = fs_dir_id(&d, &id);
    for (;;) {
        fs_stat_t st;
        err = fs_readdir(&d, &st);
        if (err != FS_OK || st.name[0] == 0)
            break;
        if (!strcmp(st.name, "lost+found"))
            continue;
        if (n == 32) {
            err = FS_NOMEM;
            break;
        }
        char words[96];
        stat_words(words, sizeof words, &st);
        snprintf(entries[n], sizeof entries[n], "%s=%s", shown(st.name), words);
        sorted[n] = entries[n];
        n++;
    }
    fs_err_t closed = fs_closedir(&d);
    qsort(sorted, n, sizeof *sorted, by_name);
    size_t len = (size_t)snprintf(out, cap, "ls %s: %s %s id %s%s [", shown(path), code(err),
                                  code(closed), code(id_err), id.ino ? "" : " none");
    for (unsigned i = 0; i < n && len < cap; i++)
        len += (size_t)snprintf(out + len, cap - len, "%s%s", i ? ", " : "", sorted[i]);
    if (len < cap)
        snprintf(out + len, cap - len, "]");
}

// What a path and its parent (by the path's text) are, in one letter each: f file, d directory,
// - missing, ? other.
static char kind_of(const char *path) {
    fs_stat_t st;
    fs_err_t err = fs_stat(&FS_USER, path, &st);
    return err == FS_OK ? (st.kind == FS_KIND_DIR ? 'd' : 'f') : err == FS_NOENT ? '-' : '?';
}

static void kinds(char *out, size_t cap, const char *from, const char *to) {
    char pf[PATH], pt[PATH];
    snprintf(pf, sizeof pf, "%s", from);
    snprintf(pt, sizeof pt, "%s", to);
    char *sf = strrchr(pf, '/'), *st = strrchr(pt, '/');
    sf[sf == pf] = 0;
    st[st == pt] = 0;
    snprintf(out, cap, "%c%c %c%c", kind_of(pf), kind_of(from), kind_of(pt), kind_of(to));
}

// What the root is, after a step: its time moves when an entry in it changes and at the first
// replace, and a path that names it may change its mode, owner or time.
static void root_words(char *line) {
    fs_stat_t st;
    fs_err_t err = fs_stat(&FS_USER, "/", &st);
    char words[96] = "";
    if (err == FS_OK)
        stat_words(words, sizeof words, &st);
    size_t len = strlen(line);
    snprintf(line + len, LINE - len, " | / %s %s", code(err), words);
}

// Who makes and changes things (docs/design/permissions.md §3): two users and root, drawn per
// step with --as 0 (the default), the users alone with --as 1, root alone with --as 2. Files
// take their maker's owner, a mode is changed by its owner and root, an owner by root.
static const fs_cred_t ALICE = { .uid = 1000, .gid = 1000 };
static const fs_cred_t BOB = { .uid = 1001, .gid = 1001 };
static const fs_cred_t *const creds[] = { &ALICE, &BOB, &FS_ROOT };
static const char *const cred_names[] = { "alice", "bob", "root" };
static unsigned as_mode;

static unsigned draw_cred(void) {
    return as_mode == 1 ? below(2) : as_mode == 2 ? 2 : below(3);
}

// One close in four gives the file a time: one the card holds, or one it doesn't (a plain close).
// Another one in four is fs_close_as(): such a time or none, and a mode, as one of the three.
static void close_slot(char *out, size_t cap, unsigned s) {
    static const int64_t times[] = { 0, -1, T0 - 1000, 0x7FFFFFFF, 0x80000000ll };
    static const unsigned modes[] = { 0600, 0644, 0755, 0400, 0666, 04755, 01777, 010000 };
    const unsigned count = sizeof times / sizeof *times;
    unsigned pick = below(4 * count);
    slots[s].open = false;
    if (pick < count) {
        fs_err_t err = fs_close_at(&slots[s].f, moment(times[pick]));
        snprintf(out, cap, "close %u at %lld: %s", s, (long long)times[pick], code(err));
    } else if (pick < 2 * count) {
        unsigned c = draw_cred(), mode = modes[below(sizeof modes / sizeof *modes)];
        const fs_time_t at = moment(times[pick - count]), *t = below(4) ? &at : NULL;
        fs_err_t err = fs_close_as(&slots[s].f, creds[c], t, mode);
        snprintf(out, cap, "close %u as %s, mode %o, at %lld (%d): %s", s, cred_names[c], mode,
                 t ? (long long)t->sec : 0, t != NULL, code(err));
    } else {
        snprintf(out, cap, "close %u: %s", s, code(fs_close(&slots[s].f)));
    }
}

// One step: what it did and what came back, in words that must be the same on both sides.
static void step(char *out, size_t cap, uint32_t seed, unsigned k) {
    static uint8_t buf[4096], got_buf[4096];
    unsigned c = draw_cred();
    const fs_cred_t *who = creds[c];
    const char *as = cred_names[c];
    unsigned s = below(SLOTS);
    slot_t *sl = &slots[s];
    char path[PATH], to[PATH];
    random_path(path, sizeof path);
    switch (below(20)) {
    case 0:
    case 1:
    case 2: {
        if (sl->open) {
            close_slot(out, cap, s);
            return;
        }
        unsigned flags = open_flags[below(sizeof open_flags / sizeof *open_flags)];
        if ((flags & FS_O_CREATE) && below(4) == 0)
            flags |= FS_O_PRIVATE;
        fs_err_t err = fs_open(&sl->f, who, path, flags);
        const char *id_words = "";
        if (err == FS_OK) {
            // The handle's identity is the path's: what a caller compares to see the same file.
            sl->open = true;
            fs_id_t id = { 0 };
            fs_stat_t st;
            fs_err_t id_err = fs_file_id(&sl->f, &id);
            fs_err_t st_err = fs_stat(&FS_USER, path, &st);
            id_words = id_err != FS_OK || st_err != FS_OK ? ", id or stat failed"
                     : id.ino == 0 ? ", no id"
                     : id.ino == st.id.ino && id.gen == st.id.gen ? ", id as stat's"
                     : ", id not stat's";
        }
        snprintf(out, cap, "open %u %s %#x as %s: %s%s", s, shown(path), flags, as, code(err),
                 id_words);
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
        // Past the end too: a handle that writes extends the file with zeros, one that only
        // reads stops at the end.
        uint64_t pos = below((uint32_t)fs_size(&sl->f) + 3000);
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
    case 10: {
        unsigned flags = below(4) == 0 ? FS_O_PRIVATE : 0;
        snprintf(out, cap, "mkdir %s %#x as %s: %s", shown(path), flags, as,
                 code(fs_mkdir_flags(who, path, flags)));
        return;
    }
    case 11:
        snprintf(out, cap, "remove %s as %s: %s", shown(path), as, code(fs_remove(who, path)));
        return;
    case 12:
    case 13: {
        if (below(6) == 0) {
            // A replace that displaces a file below the root: two files in a directory of the
            // pool, one onto the other. The first on a card makes the ext4 backend's removal
            // directory, and the root's time moves with it; random paths seldom get there.
            char a[PATH], b[PATH];
            const char *d = pool[below(POOL - 1)];      // any but the long one
            snprintf(path, sizeof path, "/%s", d);
            snprintf(a, sizeof a, "/%s/%s", d, pool[below(3)]);
            snprintf(b, sizeof b, "/%s/%s", d, pool[3 + below(3)]);
            fs_err_t made = fs_mkdir(who, path), put[2];
            for (int i = 0; i < 2; i++) {
                fs_file_t f;
                put[i] = fs_open(&f, who, i ? b : a, FS_O_WRITE | FS_O_CREATE);
                if (put[i] == FS_OK)
                    put[i] = fs_close(&f);
            }
            fs_err_t replaced = fs_rename(who, a, b, FS_RENAME_REPLACE);
            snprintf(out, cap, "pair %s %s as %s: mkdir %s, files %s %s, replace %s", shown(a),
                     shown(b), as, code(made), code(put[0]), code(put[1]), code(replaced));
            return;
        }
        random_path(to, sizeof to);
        unsigned flags = below(2) == 0 ? FS_RENAME_REPLACE : 0;
        char before[64];
        kinds(before, sizeof before, path, to);
        fs_err_t renamed = fs_rename(who, path, to, flags);
        snprintf(out, cap, "rename %s %s %u (%s): %s", shown(path), shown(to), flags, before,
                 code(renamed));
        return;
    }
    case 14: {
        fs_stat_t st;
        fs_err_t err = fs_stat(&FS_USER, path, &st);
        char words[96] = "";
        if (err == FS_OK)
            stat_words(words, sizeof words, &st);
        snprintf(out, cap, "stat %s: %s %s name '%s'", shown(path), code(err), words,
                 err == FS_OK ? shown(st.name) : "");
        return;
    }
    case 15: {
        char *slash = strrchr(path, '/');
        if (slash == path)
            slash[1] = 0;
        else if (below(2))
            *slash = 0;
        listing(out, cap, path);
        return;
    }
    case 16: {
        static const int64_t times[] = { 0, -1, 1, 100, 0x7FFFFFFF, 0x80000000ll, 0x200000000ll };
        unsigned pick = below(sizeof times / sizeof *times + 3);
        int64_t t = pick < sizeof times / sizeof *times ? times[pick]
                                                        : clock_now - (int64_t)below(100000);
        snprintf(out, cap, "set_times %s %lld: %s, ok %d", shown(path), (long long)t,
                 code(fs_set_times(who, path, moment(t))), fs_time_ok(t));
        return;
    }
    case 17: {
        static const unsigned modes[] = { 0600, 0644, 0755, 0400, 0666, 04755, 01777, 010000 };
        if (below(2)) {
            unsigned mode = modes[below(sizeof modes / sizeof *modes)];
            snprintf(out, cap, "set_mode %s %o as %s: %s", shown(path), mode, as,
                     code(fs_set_mode(who, path, mode)));
        } else {
            uint16_t uid = (uint16_t)(below(2) ? 1000 : 0), gid = (uint16_t)(below(2) ? 100 : 0);
            snprintf(out, cap, "set_owner %s %u %u as %s: %s", shown(path), (unsigned)uid,
                     (unsigned)gid, as, code(fs_set_owner(who, path, uid, gid)));
        }
        return;
    }
    default:
        set_clock(clock_now + 1 + below(9));
        snprintf(out, cap, "clock %lld", (long long)clock_now);
        return;
    }
    snprintf(out, cap, "slot %u closed", s);
}

#define END_LINES (SLOTS + 1 + POOL)

// The whole sequence on one side, into `trace` (steps + the closing lines).
static void run(side_t side, uint32_t seed, unsigned steps, char (*trace)[LINE]) {
    start(side);
    memset(slots, 0, sizeof slots);
    rng = 0x9E3779B97F4A7C15ull ^ ((uint64_t)seed * 0x100000001B3ull);
    if (rng == 0)
        rng = 1;
    for (unsigned k = 0; k < steps; k++) {
        step(trace[k], LINE, seed, k);
        root_words(trace[k]);
    }
    // The end: every handle closed, then the root listed, and each name of the pool under it.
    for (unsigned s = 0; s < SLOTS; s++) {
        if (slots[s].open)
            close_slot(trace[steps + s], LINE, s);
        else
            snprintf(trace[steps + s], LINE, "slot %u closed", s);
    }
    listing(trace[steps + SLOTS], LINE, "/");
    for (unsigned i = 0; i < POOL; i++) {
        char path[PATH];
        snprintf(path, sizeof path, "/%s", pool[i]);
        listing(trace[steps + SLOTS + 1 + i], LINE, path);
    }
}

static bool full;                       // --full: every step before a difference, not three

static int compare(uint32_t seed, unsigned steps) {
    static char (*mem)[LINE], (*ext)[LINE];
    static unsigned have;
    unsigned lines = steps + (unsigned)END_LINES;
    if (lines > have) {
        free(mem);
        free(ext);
        mem = calloc(lines, LINE);
        ext = calloc(lines, LINE);
        if (!mem || !ext)
            exit(1);
        have = lines;
    }
    run(MEM, seed, steps, mem);
    run(EXT4, seed, steps, ext);
    int status = ext4_finish(seed);
    for (unsigned k = 0; k < lines; k++) {
        if (strcmp(mem[k], ext[k]) != 0) {
            fprintf(stderr, "test_fs_diff: seed %u, step %u:\n  memory: %s\n  ext4:   %s\n", seed,
                    k, mem[k], ext[k]);
            for (unsigned j = full || k < 3 ? 0 : k - 3; j < k; j++)
                fprintf(stderr, "  (step %u: %s)\n", j, mem[j]);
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
    as_mode = arg(argc, argv, "--as", 0);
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
