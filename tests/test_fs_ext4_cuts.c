// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Cuts through the file layer with calls grouped (docs/design/ext4.md §16, #1324): a workload
// through src/fs over the lwext4 backend, cut after every block-device write. Each cut is
// mounted (recovery), what the layer promises is checked, the volume is unmounted and e2fsck -fn
// must find nothing.
//
// test_ext4_cuts.c cuts lwext4 alone, one transaction per call. This one is about what a group
// adds: several calls' changes in one transaction, a group that holds freed blocks, and the
// promise that what was synced is on the card. As there, the workload runs once with its writes
// recorded, and each cut is the formatted image plus the first k writes.
//
//   test_fs_ext4_cuts [--appends | --rewrites | --replaces [--full KB] | --soak] [--mode off|close|sync] [--kb N] [--blocks N]
//                     [--stride S --offset O]
//
// Without --appends, the staged workload: files written under a .part name in pieces, closed and
// renamed (as tar, SFTP and the editor store), with syncs, a mkdir, deletes among the creations
// (their blocks free for the next file: the freed-blocks rule) and a run of deletes at the end
// (as rm -r). Checked at each cut:
//   - a file under its final name is whole, and was renamed by then;
//   - a .part file holds a prefix of its content;
//   - never both names;
//   - what a sync covered is there (a renamed file, the directory) or gone (a deleted one);
//   - a file or the directory there has its maker's owner and the mode its create gave
//     (docs/design/permissions.md §3: written in the transaction that makes the inode), never
//     root's or a wider one;
//   - a file closed with a date and a mode (fs_close_as(): one in four, made private) has the
//     mode and time of its create, or the mode and date of its close, never one of each; under
//     its final name it has the close's.
// With --appends: five files appended in turn in pieces of different sizes, one of them synced
// now and then. Checked at each cut: every file holds a prefix of its content, no shorter than
// it was at the last sync (or close, in the modes whose closes commit).
// With --rewrites: three files written again and again in place (an emptying open, as an SFTP
// upload over a file, a mail download or `sd test` makes), each emptying open with a group open
// (a small file made just before) and a delete after it. An emptying open is a transaction of
// its own that commits the group first: the blocks it frees go to the new content at once.
// Checked at each cut: a file holds the whole content a sync covered, or a prefix (empty too)
// of a content written after that sync; never one content's size over another's bytes.
//
// With --replaces: saves over a file that is there, as a program makes them: written under a .part
// name, closed, renamed over the old one (FS_RENAME_REPLACE). Old files of one block and of several,
// one over a truncation step (it goes to the background), one in many pieces, one with a second name, one a reader
// that gives way has open, and one a reader holds (the save is refused). Between them other files
// are written, in the same group and into the blocks a replaced file freed. --full KB: the card has
// only that much room left, so that saves are refused for it. Checked at each cut:
//   - each file is there, whole: the last save whose rename returned, or a later one whose rename
//     was called; never neither, and never a save that was refused;
//   - a .part file holds a prefix of a save;
//   - the second name still has its content, and the other files a prefix of theirs;
//   - what waits in /.removing is a save, whole, and the background removes it.
// And for each save, as it returned: the same without what the card's open write could still lose.
// (src/files/stage.c's own replace is cut in test_stage.c.)
//
// With --soak: the 64 KB budget of a board without PSRAM (the allocator refuses past it, the
// cache gives back its clean and its checkpoint-waiting blocks to make room; docs/design/ext4.md
// decision 33), through a mix of calls: files written in pieces and closed, files rewritten in
// place inside a write-back bracket (an emptying open: its blocks wait for the checkpoint, and
// the trim writes them home), nested directories made, files removed, syncs. Every write is a
// cut, so the ones between a trim's write of a block to its place and the journal's superblock
// update are among them, and recovery runs under the budget too. Checked at each cut: a file
// holds a prefix of its content (whole, if a sync covered it and its remove wasn't yet called),
// the directories a sync covered are there, a rewritten file holds a prefix of one of its
// contents; e2fsck finds nothing.
//
// --mode, --kb, --blocks: the group's settings (defaults: the firmware's). --stride/--offset:
// only the cuts k with k % S == O. Exit 1 on any damage.

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ext4.h>

#include "ext4_ramdisk.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "fs/fs.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"

#define IMAGE_BYTES (16u << 20)
#define NEVER ((size_t)-1)
#define STAMP 1700000000

typedef struct {
    uint64_t sector;
    uint32_t count;
    uint8_t *data;
} write_t;

static ramdisk_t rd;
static write_t *record;
static size_t writes, record_cap;
static bool recording;
static unsigned bad;
static fs_ext4_group_t group = { FS_EXT4_GROUP_SYNC, FS_EXT4_GROUP_KB, FS_EXT4_GROUP_MS,
                                 FS_EXT4_GROUP_BLOCKS };

static fs_time_t now(void) {
    return fs_time_s(STAMP);
}

// The card's driver leaves a write open behind its last block, for the next one to go on in it, and
// until it ends the card may not have programmed any of it. A write elsewhere or the driver's sync
// (fs_ext4_device_t.flush) ends it. A read does too, if it gets to the card: the read-ahead may
// have the answer (files/sdcard.c), so none is counted. What a power cut could take: from here on.
static size_t open_from;
static uint64_t open_end;                   // the sector after it

static bool flush(void) {
    open_from = writes;
    return true;
}

static void on_write(void *ctx, uint64_t sector, uint32_t count, const void *buf) {
    (void)ctx;
    if (!recording) return;
    if (sector != open_end) open_from = writes;
    open_end = sector + count;
    if (writes == record_cap) {
        record_cap = record_cap ? record_cap * 2 : 1024;
        record = realloc(record, record_cap * sizeof *record);
    }
    record[writes].sector = sector;
    record[writes].count = count;
    record[writes].data = malloc(count * 512u);
    memcpy(record[writes].data, buf, count * 512u);
    writes++;
}

// No clock: the group's age never commits here, so the record is the same on every run. The age
// is test_fs_ext4.c's.
static void attach(void) {
    fs_ext4_device_t d = { .bd = &rd.bd, .params = &ext4_format_default, .bytes = IMAGE_BYTES,
                           .read = ramdisk_shape_read, .read_ctx = &rd, .now = now,
                           .flush = flush };
    fs_ext4_attach(&d);
    fs_init(&fs_ext4_backend);
    fs_ext4_group_set(&group);
}

static bool small;      // the budget of a board without PSRAM, whatever the workload
static bool mount_(void) {
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    if (fs_mount(&why, &kind, &refusal) != FS_MOUNTED)
        return false;
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    return true;
}

static uint8_t pat(int file, uint32_t off) {
    return (uint8_t)(off * 7u + (off >> 8) + (unsigned)file * 13u + 1u);
}

__attribute__((format(printf, 2, 3))) static void damage(size_t cut, const char *fmt, ...) {
    if (bad++ >= 20) return;
    va_list ap;
    va_start(ap, fmt);
    printf("cut %zu: ", cut);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

// `path` holds `size` bytes of file `f`'s pattern, and no more.
static bool content_ok(const char *path, int f, size_t size) {
    static uint8_t buf[8192];
    fs_file_t r;
    // The system looks: the files are MAKER's, half of them private (0600), and nobody may not read.
    if (fs_open(&r, &FS_SYSTEM, path, FS_O_READ) != FS_OK) return false;
    size_t off = 0, got = 1;
    bool ok = true;
    while (got && ok) {
        if (fs_read(&r, buf, sizeof buf, &got) != FS_OK) ok = false;
        for (size_t i = 0; ok && i < got; i++)
            if (buf[i] != pat(f, (uint32_t)(off + i))) ok = false;
        off += got;
    }
    fs_close(&r);
    return ok && off == size;
}

#define STEP(n, cond) do {                                                                  \
        if (!(cond)) {                                                                      \
            printf("the workload failed at step %d\n", n);                                  \
            return false;                                                                   \
        }                                                                                   \
    } while (0)

// --- The staged workload ---------------------------------------------------------------------

#define NF 24
static const size_t sizes[6] = { 300, 4096, 10000, 40000, 100, 70000 };
static size_t full[NF];
// By write index: when a call was made, and when a sync that covers it returned.
static size_t rename_called[NF], rename_synced[NF], del_called[NF], del_synced[NF];
static size_t mk_synced = NEVER, rmd_called = NEVER, rmd_synced = NEVER;
static fs_file_t keeper;

static void names(int f, char *part, char *bin, size_t len) {
    snprintf(part, len, "/s%02d.part", f);
    snprintf(bin, len, "/s%02d.bin", f);
}

// A sync, by turns of its two kinds: a handle's fs_sync() and fs_sync_all(). Either commits the
// whole group, so everything called before it is on the card when it returns.
static bool synced(void) {
    static unsigned turn;
    size_t put;
    if (turn++ % 2) return fs_sync_all() == FS_OK;
    return fs_write(&keeper, "k", 1, &put) == FS_OK && fs_sync(&keeper) == FS_OK;
}

static void renames_synced(int upto) {
    for (int g = 0; g <= upto; g++)
        if (rename_synced[g] == NEVER) rename_synced[g] = writes;
}

// Who makes the staged workload's files: a user, so that an owner of 0 at a cut is a create's
// owner written late. Every other file of its private (0600).
static const fs_cred_t MAKER = { .uid = 1234, .gid = 1234 };

static unsigned staged_mode(int f) {
    return f % 2 ? 0600 : 0644;
}

// One in four, a private one, is closed with a date and a mode (fs_close_as()), as an
// extraction closes a file: AS_DATE, which isn't the clock's, and AS_MODE.
#define AS_DATE (STAMP - 86400)
#define AS_MODE 0640
static bool closed_as(int f) {
    return f % 4 == 1;
}

static bool staged_workload(void) {
    static uint8_t buf[70000];
    for (int f = 0; f < NF; f++)
        rename_called[f] = rename_synced[f] = del_called[f] = del_synced[f] = NEVER;
    STEP(0, fs_open(&keeper, &FS_USER, "/keeper", FS_O_WRITE | FS_O_CREATE) == FS_OK);
    for (int f = 0; f < NF; f++) {
        char part[24], bin[24];
        names(f, part, bin, sizeof part);
        full[f] = sizes[f % 6];
        for (size_t i = 0; i < full[f]; i++) buf[i] = pat(f, (uint32_t)i);
        fs_file_t h;
        size_t put;
        STEP(1, fs_open(&h, &MAKER, part, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL |
                                         (f % 2 ? FS_O_PRIVATE : 0)) == FS_OK);
        for (size_t o = 0; o < full[f];) {      // in pieces, as tar's extraction writes
            size_t n = full[f] - o > 3000 ? 3000 : full[f] - o;
            STEP(2, fs_write(&h, buf + o, n, &put) == FS_OK && put == n);
            o += n;
        }
        if (closed_as(f))
            STEP(3, fs_close_as(&h, &MAKER, &(fs_time_t){ .sec = AS_DATE }, AS_MODE) == FS_OK);
        else
            STEP(3, fs_close_at(&h, fs_time_s(STAMP)) == FS_OK);
        rename_called[f] = writes;
        STEP(4, fs_rename(&MAKER, part, bin, 0) == FS_OK);
        if (f % 5 == 4) {                       // a sync now and then
            STEP(5, synced());
            renames_synced(f);
        }
        if (f == 9) {
            STEP(6, fs_mkdir(&MAKER, "/dir") == FS_OK);
            STEP(7, synced());
            mk_synced = writes;
            renames_synced(f);
        }
        if (f >= 12 && f % 2 == 0) {            // an earlier file goes: the next takes its blocks
            int d = f - 12;
            names(d, part, bin, sizeof part);
            del_called[d] = writes;
            STEP(8, fs_remove(&FS_USER, bin) == FS_OK);
        }
        if (f == 17) {
            rmd_called = writes;
            STEP(9, fs_remove(&FS_USER, "/dir") == FS_OK);
        }
        if (f == 20) {
            STEP(10, synced());
            renames_synced(f);
            for (int g = 0; g <= f; g++)
                if (del_called[g] != NEVER && del_synced[g] == NEVER) del_synced[g] = writes;
            rmd_synced = writes;
        }
    }
    for (int f = 0; f < NF; f++) {              // the rest in a row, as rm -r: one group, many
        if (del_called[f] != NEVER) continue;
        char part[24], bin[24];
        names(f, part, bin, sizeof part);
        del_called[f] = writes;
        STEP(11, fs_remove(&FS_USER, bin) == FS_OK);
    }
    STEP(12, synced());
    for (int f = 0; f < NF; f++)
        if (del_synced[f] == NEVER) del_synced[f] = writes;
    STEP(13, fs_close(&keeper) == FS_OK);
    return true;
}

static unsigned seen_bin, seen_part, seen_none, seen_as;

static void staged_check(size_t k) {
    for (int f = 0; f < NF; f++) {
        char part[24], bin[24];
        names(f, part, bin, sizeof part);
        fs_stat_t sp, sb;
        bool hp = fs_stat(&FS_USER, part, &sp) == FS_OK, hb = fs_stat(&FS_USER, bin, &sb) == FS_OK;
        if (hp && hb) damage(k, "both %s and %s", part, bin);
        if (hb) {
            seen_bin++;
            if (sb.size != full[f] || !content_ok(bin, f, full[f]))
                damage(k, "%s is not whole (%llu of %zu bytes, or wrong content)", bin,
                       (unsigned long long)sb.size, full[f]);
            if (k <= rename_called[f]) damage(k, "%s before its rename was called", bin);
            if (del_synced[f] != NEVER && k >= del_synced[f])
                damage(k, "%s still there after its delete was synced", bin);
        } else if (rename_synced[f] != NEVER && k >= rename_synced[f] && k <= del_called[f]) {
            damage(k, "%s missing though its rename was synced", bin);
        }
        if (hp) {
            seen_part++;
            if (sp.size > full[f] || !content_ok(part, f, (size_t)sp.size))
                damage(k, "%s has wrong content at %llu bytes", part, (unsigned long long)sp.size);
            if (rename_synced[f] != NEVER && k >= rename_synced[f])
                damage(k, "%s still there after its rename was synced", part);
        }
        if (!hp && !hb) seen_none++;
        const fs_stat_t *st = hb ? &sb : hp ? &sp : NULL;
        // As it was closed (fs_close_as()): the close's mode and date, both.
        bool as = st && closed_as(f) && st->mode == AS_MODE && st->mtime.sec == AS_DATE;
        seen_as += as;
        if (st && (st->uid != MAKER.uid || st->gid != MAKER.gid ||
                   (!as && st->mode != staged_mode(f))))
            damage(k, "%s is %u:%u %o, not its maker's %u:%u %o", hb ? bin : part,
                   (unsigned)st->uid, (unsigned)st->gid, (unsigned)st->mode,
                   (unsigned)MAKER.uid, (unsigned)MAKER.gid, staged_mode(f));
        if (st && closed_as(f) && !as && (hb || st->mtime.sec != STAMP))
            damage(k, "%s has the mode %o and the time %lld: not its create's two, nor its "
                      "close's", hb ? bin : part, (unsigned)st->mode, (long long)st->mtime.sec);
    }
    fs_stat_t sd;
    bool hd = fs_stat(&FS_USER, "/dir", &sd) == FS_OK;
    if (hd && (sd.uid != MAKER.uid || sd.gid != MAKER.gid || sd.mode != 0755))
        damage(k, "/dir is %u:%u %o, not its maker's", (unsigned)sd.uid, (unsigned)sd.gid,
               (unsigned)sd.mode);
    if (!hd && k >= mk_synced && k <= rmd_called) damage(k, "/dir missing though synced");
    if (hd && k >= rmd_synced) damage(k, "/dir still there after its rmdir was synced");
}

// --- The appends workload --------------------------------------------------------------------

#define NA 5
static const size_t piece[NA] = { 4096, 1000, 32768, 4096, 300 };
static const size_t total[NA] = { 200 * 1024, 90 * 1000, 512 * 1024, 120 * 1024, 30 * 300 };
// What was on the card for sure, from which write on: {write index, size of each file}.
typedef struct {
    size_t from;
    size_t size[NA];
} sure_t;
static sure_t *sure;
static size_t sures;
static unsigned seen_short;

static void sure_now(const size_t *at) {
    sure = realloc(sure, (sures + 1) * sizeof *sure);
    sure[sures].from = writes;
    memcpy(sure[sures].size, at, sizeof sure[sures].size);
    sures++;
}

static bool appends_workload(void) {
    static uint8_t buf[32768];
    fs_file_t fh[NA];
    size_t at[NA] = { 0 };
    char name[16];
    sure_now(at);
    for (int f = 0; f < NA; f++) {
        snprintf(name, sizeof name, "/f%d", f);
        STEP(1, fs_open(&fh[f], &FS_USER, name, FS_O_WRITE | FS_O_CREATE) == FS_OK);
    }
    for (int left = NA, round = 0; left; round++) {
        left = 0;
        for (int f = 0; f < NA; f++) {
            if (at[f] >= total[f]) continue;
            left++;
            for (size_t i = 0; i < piece[f]; i++) buf[i] = pat(f, (uint32_t)(at[f] + i));
            size_t put;
            STEP(2, fs_write(&fh[f], buf, piece[f], &put) == FS_OK && put == piece[f]);
            at[f] += piece[f];
            if (f == 3 && round % 7 == 6) {     // one file's sync: every file's writes are sure
                STEP(3, fs_sync(&fh[f]) == FS_OK);
                sure_now(at);
            }
        }
        if (round == 20) STEP(4, fs_mkdir(&FS_USER, "/d") == FS_OK);
        if (round == 40) STEP(5, fs_rename(&FS_USER, "/d", "/e", 0) == FS_OK);
    }
    for (int f = 0; f < NA; f++) {
        STEP(6, fs_close(&fh[f]) == FS_OK);
        if (group.mode != FS_EXT4_GROUP_SYNC) sure_now(at);     // there, a close promises nothing
    }
    return true;
}

static void appends_check(size_t k) {
    const sure_t *s = &sure[0];
    for (size_t i = 0; i < sures; i++)
        if (sure[i].from <= k) s = &sure[i];
    for (int f = 0; f < NA; f++) {
        char name[16];
        snprintf(name, sizeof name, "/f%d", f);
        fs_stat_t st;
        if (fs_stat(&FS_USER, name, &st) != FS_OK) {
            if (s->size[f]) damage(k, "%s missing, %zu bytes were synced", name, s->size[f]);
            continue;
        }
        if (st.size < s->size[f])
            damage(k, "%s has %llu bytes, %zu were synced", name, (unsigned long long)st.size,
                   s->size[f]);
        if (st.size > total[f]) damage(k, "%s is too long", name);
        if (st.size < total[f]) seen_short++;
        if (st.size <= total[f] && !content_ok(name, f, (size_t)st.size))
            damage(k, "%s has wrong content in its %llu bytes", name, (unsigned long long)st.size);
    }
}

// --- The rewrites workload -------------------------------------------------------------------

#define NR 3
#define NG 6
static size_t rw_called[NR][NG];        // by write index: when a content's emptying open was made
typedef struct {
    size_t from;
    int gen[NR];                        // the content on the card for sure, -1: none yet
} rw_sure_t;
static rw_sure_t rw_sure[NR * NG + NG + 2];
static size_t rw_sures;
static unsigned seen_old, seen_empty, seen_new;

static size_t rw_size(int f, int g) {
    static const size_t base[NR] = { 9000, 30000, 4096 };
    return base[f] + (size_t)g * 3500;
}

static int rw_id(int f, int g) {
    return 20 + f * NG + g;
}

static void rw_sure_now(const int *gen) {
    rw_sure[rw_sures].from = writes;
    memcpy(rw_sure[rw_sures].gen, gen, sizeof rw_sure[rw_sures].gen);
    rw_sures++;
}

static bool rewrites_workload(void) {
    static uint8_t buf[5000];
    int closed[NR] = { -1, -1, -1 }, gen[NR] = { -1, -1, -1 };
    rw_sure_now(gen);
    for (int g = 0; g < NG; g++) {
        for (int f = 0; f < NR; f++) {
            char name[16];
            snprintf(name, sizeof name, "/r%d", f);
            fs_file_t t, h;
            size_t put;
            // A group is open at the emptying open: a small file made and written just before.
            STEP(1, fs_open(&t, &FS_USER, "/t", FS_O_WRITE | FS_O_CREATE) == FS_OK);
            STEP(2, fs_write(&t, buf, 100, &put) == FS_OK && fs_close(&t) == FS_OK);
            rw_called[f][g] = writes;
            STEP(3, fs_open(&h, &FS_USER, name, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) == FS_OK);
            for (size_t at = 0, n; at < rw_size(f, g); at += n) {
                n = rw_size(f, g) - at < sizeof buf ? rw_size(f, g) - at : sizeof buf;
                for (size_t i = 0; i < n; i++) buf[i] = pat(rw_id(f, g), (uint32_t)(at + i));
                STEP(4, fs_write(&h, buf, n, &put) == FS_OK && put == n);
            }
            STEP(5, fs_close(&h) == FS_OK);
            closed[f] = g;
            if (group.mode != FS_EXT4_GROUP_SYNC) {     // there, a close promises nothing
                gen[f] = g;
                rw_sure_now(gen);
            }
            STEP(6, fs_remove(&FS_USER, "/t") == FS_OK);
        }
        if (g % 2 == 1) {
            STEP(7, fs_sync_all() == FS_OK);
            memcpy(gen, closed, sizeof gen);
            rw_sure_now(gen);
        }
    }
    return true;
}

static void rewrites_check(size_t k) {
    const rw_sure_t *s = &rw_sure[0];
    for (size_t i = 0; i < rw_sures; i++)
        if (rw_sure[i].from <= k) s = &rw_sure[i];
    for (int f = 0; f < NR; f++) {
        char name[16];
        snprintf(name, sizeof name, "/r%d", f);
        fs_stat_t st;
        int sure_gen = s->gen[f];
        if (fs_stat(&FS_USER, name, &st) != FS_OK) {
            if (sure_gen >= 0) damage(k, "%s missing, its content %d was synced", name, sure_gen);
            continue;
        }
        // The content a sync covered, whole; or a prefix of one whose emptying open was made
        // after it and by this cut.
        bool fits = false;
        if (sure_gen >= 0 && st.size == rw_size(f, sure_gen) &&
            content_ok(name, rw_id(f, sure_gen), (size_t)st.size)) {
            fits = true;
            seen_old++;
        }
        for (int g = sure_gen + 1; !fits && g < NG && rw_called[f][g] <= k; g++)
            if (st.size <= rw_size(f, g) && content_ok(name, rw_id(f, g), (size_t)st.size)) {
                fits = true;
                if (st.size) seen_new++;
                else seen_empty++;
            }
        if (!fits)
            damage(k, "%s has %llu bytes that are no content's it could hold (synced: %d)", name,
                   (unsigned long long)st.size, sure_gen);
    }
}

// --- The soak workload -----------------------------------------------------------------------

#define NS 40
#define SOAK_BUDGET (64u * 1024u)
static size_t so_closed[NS], so_sure[NS], so_del[NS], so_dir[NS / 4], so_dir_sure[NS / 4];
static unsigned seen_whole, seen_prefix, seen_gone;

static size_t so_size(int i) {
    static const size_t z[7] = { 200, 5000, 13000, 700, 9000, 30000, 4096 };
    return z[i % 7];
}

static size_t so_gen_size(int g) {
    return 3000 + (size_t)g * 2500;
}

static bool soak_workload(void) {
    static uint8_t buf[40000];
    for (int i = 0; i < NS; i++) so_closed[i] = so_sure[i] = so_del[i] = NEVER;
    for (int d = 0; d < NS / 4; d++) so_dir[d] = so_dir_sure[d] = NEVER;
    int gens = 0;
    for (int i = 0; i < NS; i++) {
        char name[32];
        fs_file_t h;
        size_t put;
        snprintf(name, sizeof name, "/s%d", i);
        for (size_t k = 0; k < so_size(i); k++) buf[k] = pat(i, (uint32_t)k);
        STEP(1, fs_open(&h, &FS_USER, name, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL) == FS_OK);
        for (size_t o = 0; o < so_size(i);) {
            size_t n = so_size(i) - o > 3000 ? 3000 : so_size(i) - o;
            STEP(2, fs_write(&h, buf + o, n, &put) == FS_OK && put == n);
            o += n;
        }
        STEP(3, fs_close(&h) == FS_OK);
        so_closed[i] = writes;
        if (i % 3 == 2) {                       // rewritten in place: an emptying open
            size_t sz = so_gen_size(gens);
            for (size_t k = 0; k < sz; k++) buf[k] = pat(100 + gens, (uint32_t)k);
            STEP(4, fs_open(&h, &FS_USER, "/rw", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC) == FS_OK);
            STEP(5, fs_write(&h, buf, sz, &put) == FS_OK && put == sz);
            STEP(6, fs_close(&h) == FS_OK);
            gens++;
        }
        if (i % 4 == 3) {                       // nested, as a deep tree: new blocks in each
            char d[48];
            int n = i / 4;
            snprintf(d, sizeof d, "/dd%d", n);
            STEP(7, fs_mkdir(&FS_USER, d) == FS_OK);
            snprintf(d, sizeof d, "/dd%d/e%d", n, n);
            STEP(8, fs_mkdir(&FS_USER, d) == FS_OK);
            snprintf(d, sizeof d, "/dd%d/e%d/f%d", n, n, n);
            STEP(9, fs_mkdir(&FS_USER, d) == FS_OK);
            so_dir[n] = writes;
        }
        if (i % 5 == 4) {                       // an old file removed
            snprintf(name, sizeof name, "/s%d", i - 4);
            so_del[i - 4] = writes;
            STEP(10, fs_remove(&FS_USER, name) == FS_OK);
        }
        if (i % 7 == 6) {                       // a sync now and then
            STEP(11, fs_sync_all() == FS_OK);
            for (int j = 0; j <= i; j++)
                if (so_sure[j] == NEVER && so_closed[j] != NEVER && so_del[j] == NEVER)
                    so_sure[j] = writes;
            for (int d = 0; d < NS / 4; d++)
                if (so_dir_sure[d] == NEVER && so_dir[d] != NEVER) so_dir_sure[d] = writes;
        }
    }
    STEP(12, fs_sync_all() == FS_OK);
    // The one reserved for the final state of /rw:
    return gens > 0;
}

static unsigned so_gens(void) {
    return NS / 3;
}

static void soak_check(size_t k) {
    for (int i = 0; i < NS; i++) {
        char name[32];
        snprintf(name, sizeof name, "/s%d", i);
        fs_stat_t st;
        bool must = so_sure[i] <= k && so_del[i] > k;
        if (fs_stat(&FS_USER, name, &st) != FS_OK) {
            if (must) damage(k, "%s is missing, a sync covered it", name);
            seen_gone++;
            continue;
        }
        if (st.size > so_size(i) || !content_ok(name, i, (size_t)st.size))
            damage(k, "%s has %llu bytes that are no prefix of its content", name,
                   (unsigned long long)st.size);
        else if (st.size == so_size(i))
            seen_whole++;
        else
            seen_prefix++;
        if (must && st.size != so_size(i))
            damage(k, "%s has %llu bytes, a sync covered %zu", name, (unsigned long long)st.size,
                   so_size(i));
    }
    for (int d = 0; d < NS / 4; d++) {
        char name[48];
        fs_stat_t st;
        snprintf(name, sizeof name, "/dd%d/e%d/f%d", d, d, d);
        if (so_dir_sure[d] <= k && fs_stat(&FS_USER, name, &st) != FS_OK)
            damage(k, "%s is missing, a sync covered it", name);
    }
    fs_stat_t st;
    if (fs_stat(&FS_USER, "/rw", &st) == FS_OK) {
        bool fits = false;
        for (int g = 0; !fits && g < (int)so_gens(); g++)
            fits = st.size <= so_gen_size(g) && content_ok("/rw", 100 + g, (size_t)st.size);
        if (!fits)
            damage(k, "/rw has %llu bytes that are no content's", (unsigned long long)st.size);
    }
}

// --- The replaces workload -------------------------------------------------------------------

enum { RP_SHORT, RP_SOME, RP_LINKED, RP_READ, RP_LONG, RP_HELD, RP_PIECES, NP };
#define NP_SAVES (2 * NP)
static const struct {
    const char *name;
    size_t size[2];                     // of the first file and every second save; of the others
} rp[NP] = {
    [RP_SHORT] = { "/short", { 600, 900 } },   [RP_SOME] = { "/some", { 40000, 20000 } },
    [RP_LINKED] = { "/linked", { 9000, 5000 } }, [RP_READ] = { "/read", { 3000, 12000 } },
    [RP_LONG] = { "/long", { FS_EXT4_STEP + 5000, 2000 } }, [RP_HELD] = { "/held", { 5000, 6000 } },
    // In more pieces than an inode holds: its extent tree has a block of its own (rp_put()).
    [RP_PIECES] = { "/pieces", { 32000, 28000 } },
};
// The saves, the first files among them: `called` and `back` as the staged workload's. A save is
// the number of its content.
static struct {
    int file;
    size_t size, called, back;
    size_t sure;                        // so many writes the card had programmed as it returned
    bool refused;
} saves[NP + NP_SAVES];
static int n_saves;
static size_t rp_ready;                 // the first files and the second name are on the card
static size_t rp_room;                  // --full
static unsigned seen_full, seen_busy, seen_revoked, seen_last, seen_later, seen_waiting, unsure, seen_open;

static void rp_side(int i, char *name, size_t len) {
    snprintf(name, len, "/side%02d", i);
}

static fs_err_t rp_put(const char *path, int content, size_t size) {
    static uint8_t buf[FS_EXT4_STEP + 5000];
    fs_file_t h;
    size_t put = 0;
    for (size_t i = 0; i < size; i++) buf[i] = pat(content, (uint32_t)i);
    fs_err_t err = fs_open(&h, &FS_USER, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL);
    if (err != FS_OK) return err;
    fs_file_t apart;                    // takes every other block
    const bool pieces = !strncmp(path, rp[RP_PIECES].name, strlen(rp[RP_PIECES].name));
    if (pieces) err = fs_open(&apart, &FS_USER, "/apart", FS_O_WRITE | FS_O_CREATE | FS_O_APPEND);
    const bool opened = pieces && err == FS_OK;
    for (size_t o = 0; err == FS_OK && o < size; o += put) {
        err = fs_write(&h, buf + o, size - o > 4096 ? 4096 : size - o, &put);
        size_t between;
        if (err == FS_OK && pieces) err = fs_write(&apart, buf, 4096, &between);
    }
    if (opened && fs_close(&apart) != FS_OK && err == FS_OK) err = FS_IO;
    fs_err_t closed = fs_close(&h);
    return err == FS_OK ? closed : err;
}

// The save that stands.
static int rp_stands(int file) {
    int s = n_saves - 1;
    while (saves[s].file != file || saves[s].refused) s--;
    return s;
}

static bool rp_fill(void) {
    static const uint8_t zeros[65536];
    fs_file_t f;
    uint64_t total_, left;
    size_t put;
    STEP(4, fs_open(&f, &FS_SYSTEM, "/filler", FS_O_WRITE | FS_O_CREATE) == FS_OK);
    while (fs_space(&total_, &left) == FS_OK && left > rp_room) {
        size_t n = left - rp_room < sizeof zeros ? (size_t)(left - rp_room) : sizeof zeros;
        STEP(5, fs_write(&f, zeros, n, &put) == FS_OK);
    }
    STEP(6, fs_close(&f) == FS_OK);
    return true;
}

static bool replaces_workload(void) {
    bool more;
    for (int f = 0; f < NP; f++) {
        saves[n_saves].file = f;
        saves[n_saves].size = rp[f].size[0];
        STEP(1, rp_put(rp[f].name, n_saves++, rp[f].size[0]) == FS_OK);
    }
    STEP(2, fs_sync_all() == FS_OK);
    STEP(3, ext4_flink(rp[RP_LINKED].name, "/second") == EOK);
    if (rp_room && !rp_fill()) return false;
    STEP(7, fs_sync_all() == FS_OK);
    for (int s = 0; s < NP; s++) saves[s].called = saves[s].back = writes;
    rp_ready = writes;
    fs_file_t holder, reader;
    STEP(8, fs_open(&holder, &FS_USER, rp[RP_HELD].name, FS_O_READ) == FS_OK);
    for (int i = 0; i < NP_SAVES; i++) {
        const int f = i % NP;
        const size_t size = rp[f].size[f == RP_LONG || (i / NP) % 2 == 0];
        char part[24], side[24];
        if (i % 3 == 1) {               // another file in the group that is open
            rp_side(i, side, sizeof side);
            fs_err_t err = rp_put(side, 100 + i, 7000);
            STEP(9, err == FS_OK || (rp_room && err == FS_NOSPC));
            if (err != FS_OK) (void)fs_remove(&FS_USER, side);
        }
        snprintf(part, sizeof part, "%s.part", rp[f].name);
        const int s = n_saves++;
        saves[s].file = f;
        saves[s].size = size;
        saves[s].called = saves[s].back = NEVER;
        saves[s].refused = true;
        fs_err_t err = rp_put(part, s, size);
        if (err == FS_OK) {
            if (f == RP_READ)
                STEP(10, fs_open(&reader, &FS_USER, rp[f].name, FS_O_READ | FS_O_YIELD) == FS_OK);
            saves[s].called = writes;
            err = fs_rename(&FS_USER, part, rp[f].name, FS_RENAME_REPLACE);
            if (err == FS_OK) {
                saves[s].back = writes;
                saves[s].sure = open_from;
                saves[s].refused = false;
            }
            if (f == RP_READ) {
                uint8_t b[10];
                size_t got;
                seen_revoked += fs_read(&reader, b, sizeof b, &got) != FS_OK;
                (void)fs_close(&reader);
            }
        }
        if (err != FS_OK) {
            STEP(11, (rp_room && err == FS_NOSPC) || (f == RP_HELD && err == FS_BUSY));
            *(err == FS_BUSY ? &seen_busy : &seen_full) += 1;
            (void)fs_remove(&FS_USER, part);
        }
        const int is = rp_stands(f);
        STEP(12, content_ok(rp[f].name, is, saves[is].size));
        if (i % 5 == 4) STEP(13, fs_background(&more) == FS_OK);
    }
    STEP(14, fs_close(&holder) == FS_OK);
    for (more = true; more;) STEP(15, fs_background(&more) == FS_OK);
    STEP(16, fs_sync_all() == FS_OK);
    STEP(17, seen_busy && (rp_room ? seen_full > 0 : !seen_full && seen_revoked));
    return true;
}

// What waits in the removal directory is a save still, whole: of the long file a beginning, as its
// steps leave it. Nobody can open it there, but its blocks are its own until its removal is on the
// card: given out before that, they hold another file's data (or its extent tree does).
static void rp_removing_check(size_t k) {
    static uint8_t got[FS_EXT4_STEP + 5000];
    ext4_dir d;
    if (ext4_dir_open(&d, "/.removing") != EOK) return;     // not made yet
    const ext4_direntry *e;
    while ((e = ext4_dir_entry_next(&d))) {
        char path[32];
        ext4_file f;
        size_t n = 0;
        if (e->name[0] == '.') continue;
        snprintf(path, sizeof path, "/.removing/%.*s", (int)e->name_length, (const char *)e->name);
        bool is = false;
        uint64_t size = 0;
        if (ext4_fopen(&f, path, "rb") == EOK) {
            size = ext4_fsize(&f);
            if (size <= sizeof got && ext4_fread(&f, got, (size_t)size, &n) == EOK && n == size)
                for (int s = 0; s < n_saves && !is; s++) {
                    is = size == saves[s].size || (saves[s].file == RP_LONG && size < saves[s].size);
                    for (size_t i = 0; i < n && is; i++) is = got[i] == pat(s, (uint32_t)i);
                }
            ext4_fclose(&f);
        }
        seen_waiting++;
        if (!is) damage(k, "%s, %llu bytes, is no save", path, (unsigned long long)size);
    }
    ext4_dir_close(&d);
}

static void replaces_check(size_t k) {
    fs_stat_t st;
    rp_removing_check(k);
    for (int f = 0; f < NP; f++) {
        int last = f, is = -1;
        for (int s = NP; s < n_saves; s++)
            if (saves[s].file == f && !saves[s].refused && saves[s].back <= k) last = s;
        for (int s = last; s < n_saves && is < 0; s++)
            if (saves[s].file == f && !saves[s].refused && (s == last || saves[s].called < k) &&
                content_ok(rp[f].name, s, saves[s].size))
                is = s;
        if (is < 0)
            damage(k, "%s is neither save %d, which had returned, nor a later one, whole",
                   rp[f].name, last);
        else if (is == last)
            seen_last++;
        else
            seen_later++;
        char part[24];
        snprintf(part, sizeof part, "%s.part", rp[f].name);
        bool fits = fs_stat(&FS_USER, part, &st) != FS_OK;
        for (int s = NP; s < n_saves && !fits; s++)
            fits = saves[s].file == f && st.size <= saves[s].size &&
                   content_ok(part, s, (size_t)st.size);
        if (!fits)
            damage(k, "%s has %llu bytes that are no save's", part, (unsigned long long)st.size);
    }
    if (!content_ok("/second", RP_LINKED, rp[RP_LINKED].size[0]))
        damage(k, "the second name lost its content");
    for (int i = 0; i < NP_SAVES; i++) {
        char side[24];
        rp_side(i, side, sizeof side);
        if (fs_stat(&FS_USER, side, &st) == FS_OK &&
            !content_ok(side, 100 + i, (size_t)st.size))
            damage(k, "%s has wrong content at %llu bytes", side, (unsigned long long)st.size);
    }
    bool more = true;                   // and the removals go through
    for (int i = 0; more && i < 1000; i++)
        if (fs_background(&more) != FS_OK) break;
    if (more || fs_ext4_read_only() != FS_EXT4_WRITABLE) damage(k, "the removals don't end");
}

// ---------------------------------------------------------------------------------------------

int main(int argc, char **argv) {
    bool appends = false, rewrites = false, soak = false, replaces = false;
    size_t stride = 1, offset = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--appends")) {
            appends = true;
        } else if (!strcmp(a, "--rewrites")) {
            rewrites = true;
        } else if (!strcmp(a, "--soak")) {
            soak = true;
        } else if (!strcmp(a, "--replaces")) {
            replaces = true;
        } else if (!strcmp(a, "--full") && v) {
            rp_room = strtoul(argv[++i], NULL, 10) * 1024;
        } else if (!strcmp(a, "--small")) {
            small = true;
        } else if (!strcmp(a, "--mode") && v) {
            i++;
            if (!strcmp(v, "off")) group.mode = FS_EXT4_GROUP_OFF;
            else if (!strcmp(v, "close")) group.mode = FS_EXT4_GROUP_CLOSE;
            else if (!strcmp(v, "sync")) group.mode = FS_EXT4_GROUP_SYNC;
            else goto usage;
        } else if (!strcmp(a, "--kb") && v) {
            group.kb = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(a, "--blocks") && v) {
            group.blocks = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(a, "--stride") && v) {
            stride = strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(a, "--offset") && v) {
            offset = strtoul(argv[++i], NULL, 10);
        } else {
            goto usage;
        }
    }
    if (!stride || offset >= stride || (appends + rewrites + replaces + soak > 1) ||
        (rp_room && !replaces))
        goto usage;
    if (!ramdisk_have_e2fsck()) {
        fprintf(stderr, "e2fsck not found (e2fsprogs)\n");
        return 1;
    }
    if (!ramdisk_open(&rd, IMAGE_BYTES)) return 2;
    attach();
    group = fs_ext4_group_get();                // as the backend took it: in range
    fs_why_t why = { 0 };
    if (fs_format(NULL, 0, &why) != FS_OK || !mount_()) return 2;
    fs_unmount();
    uint8_t *base = malloc(IMAGE_BYTES);
    memcpy(base, rd.image, IMAGE_BYTES);

    rd.on_write = on_write;
    recording = true;                           // the mount's own writes are the card's too
    attach();
    if (soak || small) ext4_mem_set_budget(SOAK_BUDGET);
    if (!mount_()) return 2;
    if (!(appends ? appends_workload() : rewrites ? rewrites_workload() :
          replaces ? replaces_workload() : soak ? soak_workload() : staged_workload()))
        return 2;
    size_t before_unmount = writes;
    uint32_t commits = fs_ext4_group_stats().commits;
    fs_unmount();
    recording = false;
    ext4_mem_set_budget(0);
    static const char *const modes[] = { "off", "closes commit", "closes don't commit" };
    ext4_mem_stats_t ms;
    ext4_mem_stats(&ms);
    printf("%speak %zu, refused %u; %s, grouping %s, %u KB, %u blocks: %zu block-device writes (%zu before the unmount), "
           "%u groups committed\n",
           small ? "SMALL " : "", (size_t)ms.peak, (unsigned)ms.refused,
           appends ? "appends" : rewrites ? "rewrites in place" : soak ? "soak mix under 64 KB" :
           replaces ? "saves over a file" :
           "staged files and deletes",
           modes[group.mode], (unsigned)group.kb, (unsigned)group.blocks, writes, before_unmount,
           (unsigned)commits);

    unsigned cuts = 0;
    static char out[4096];
    // Each save that returned, the power gone at once: without what the card hadn't programmed.
    for (int s = NP; replaces && s < n_saves; s++) {
        if (saves[s].refused) continue;
        memcpy(rd.image, base, IMAGE_BYTES);
        for (size_t i = 0; i < saves[s].sure; i++)
            memcpy(rd.image + record[i].sector * 512, record[i].data, record[i].count * 512u);
        attach();
        const unsigned before = bad;
        if (!mount_()) {
            damage(saves[s].back, "no mount");
            continue;
        }
        replaces_check(saves[s].back);
        fs_unmount();
        int e = ramdisk_e2fsck(&rd, out, sizeof out);
        if (e != 0) damage(saves[s].back, "e2fsck %d\n%s", e, out);
        unsure += bad != before;
        seen_open += saves[s].sure < saves[s].back;
    }
    if (replaces)
        printf("saves that were not on the card as they returned: %u; with a write still open: %u\n",
               unsure, seen_open);
    // Of the replaces only from their first files on: before, it is the staged workload's ground.
    for (size_t k = rp_ready + offset; k <= writes; k += stride) {
        memcpy(rd.image, base, IMAGE_BYTES);
        for (size_t i = 0; i < k; i++)
            memcpy(rd.image + record[i].sector * 512, record[i].data, record[i].count * 512u);
        attach();
        cuts++;
        if (soak || small) ext4_mem_set_budget(SOAK_BUDGET);     // the recovery under the budget too
        if (!mount_()) {
            damage(k, "no mount");
            continue;
        }
        if (appends) appends_check(k);
        else if (rewrites) rewrites_check(k);
        else if (replaces) replaces_check(k);
        else if (soak) soak_check(k);
        else staged_check(k);
        fs_unmount();
        ext4_mem_set_budget(0);
        int e = ramdisk_e2fsck(&rd, out, sizeof out);
        if (e != 0) damage(k, "e2fsck %d\n%s", e, out);
    }
    for (size_t i = 0; i < writes; i++) free(record[i].data);
    free(record);
    free(sure);
    free(base);
    ramdisk_close(&rd);
    if (appends)
        printf("%u cuts, %u bad (a file shorter than written: %u times)\n", cuts, bad, seen_short);
    else if (soak)
        printf("%u cuts, %u bad (file states seen: %u whole, %u prefix, %u absent)\n", cuts, bad,
               seen_whole, seen_prefix, seen_gone);
    else if (rewrites)
        printf("%u cuts, %u bad (file states seen: %u synced content, %u empty, %u newer "
               "content)\n", cuts, bad, seen_old, seen_empty, seen_new);
    else if (replaces)
        printf("%u cuts, %u bad (files seen: %u the last save that had returned, %u a later one; "
               "waiting to be removed: %u; saves refused: %u no room, %u held open)\n", cuts, bad,
               seen_last, seen_later, seen_waiting, seen_full, seen_busy);
    else
        printf("%u cuts, %u bad (file states seen: %u final name, %u .part, %u absent; %u closed "
               "with a mode)\n", cuts, bad, seen_bin, seen_part, seen_none, seen_as);
    if (!appends && !soak && !rewrites && !replaces && !seen_as) {
        printf("no file closed with a date and a mode was seen\n");
        bad++;
    }
    return bad != 0;

usage:
    fprintf(stderr, "usage: test_fs_ext4_cuts [--appends | --rewrites | --replaces [--full KB] | "
                    "--soak] [--small] "
                    "[--mode off|close|sync] "
                    "[--kb N] [--blocks N] [--stride S --offset O]\n");
    return 2;
}
