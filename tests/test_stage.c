// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/stage.c (docs/design/fs-layout.md §4) through the file layer's FatFs backend, on
// real FatFs exFAT images: a staged replace with the power cut after every sector it writes (so
// after each step and inside each rename, unlink and close), then the sweep at the next mount.
// Whatever the cut, the target must read as the whole old file or the whole new one (or, for a
// new file, be absent), the staging directory must be empty unless the sweep left a set for sd
// check fix, and a second sweep must change nothing. Also: the tree mapping, and the sweep's checks on a .dst record.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "files/fsck.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "files/holds.h"
#include "fs/fs_fat.h"
#include "fsck_disk.h"

#include "test.h"

#define TARGET "/sys/man/ls.txt"

// The mounted card (files/sdcard.h; tests/stub_sdcard_gen.c's weak ones overridden): a test bumps
// card_gen to act out a card pulled and one put back (#446).
static uint32_t card_gen = 1;
bool sdcard_mounted(void) {
    return true;
}
uint32_t sdcard_generation(void) {
    return card_gen;
}

// A mount, as the firmware's: each is a new card to the file layer (src/fs), which stage.c's
// calls go through, so a handle left open by a cut is forgotten (here card_gen stays the same).
static bool mount(fsck_disk_t *d) {
    if (!fsck_disk_mount(d))
        return false;
    fs_init(&fs_fat_backend);
    return true;
}

#define OLD_SIZE 3000u                  // a cluster or more
#define NEW_SIZE 5000u

static char said[4096];

static void say(const char *line, void *arg) {
    (void)arg;
    size_t n = strlen(said);
    snprintf(said + n, sizeof(said) - n, "%s\n", line);
}

static uint8_t byte_of(uint32_t salt, uint32_t i) {
    return (uint8_t)(i * 31u + salt * 7u + (i >> 8));
}

static bool write_file(const char *path, uint32_t size, uint32_t salt) {
    FIL f;
    if (f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
        return false;
    for (uint32_t i = 0; i < size; i++) {
        uint8_t b = byte_of(salt, i);
        UINT w;
        if (f_write(&f, &b, 1, &w) != FR_OK || w != 1) {
            f_close(&f);
            return false;
        }
    }
    return f_close(&f) == FR_OK;
}

// What `path` holds: 0 absent, 1 the old file whole, 2 the new one whole, -1 anything else.
static int which(const char *path) {
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK)
        return 0;
    FSIZE_t size = f_size(&f);
    uint32_t salt = size == OLD_SIZE ? 1 : size == NEW_SIZE ? 2 : 0;
    int r = salt ? (int)salt : -1;
    for (uint32_t i = 0; r > 0 && i < size; i++) {
        uint8_t b;
        UINT got;
        if (f_read(&f, &b, 1, &got) != FR_OK || got != 1 || b != byte_of(salt, i))
            r = -1;
    }
    f_close(&f);
    return r;
}

static unsigned entries(const char *dir) {
    DIR d;
    FILINFO fi;
    unsigned n = 0;
    if (f_opendir(&d, dir) != FR_OK)
        return 0;
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        n++;
    f_closedir(&d);
    return n;
}

// sd check on the unmounted disk: its result (static: the next call replaces it).
static const fsck_result_t *check_disk(fsck_disk_t *d) {
    static fsck_result_t res;
    size_t len = fsck_state_size() + 64 * 1024;
    void *mem = malloc(len);
    fsck_io_t io = {.read = fsck_disk_read, .ctx = d, .sectors = fsck_disk_sectors(d)};
    fsck_t *f = fsck_new(&io, mem, len);
    CHECK(f != NULL);
    while (fsck_step(f, 4096) == FSCK_MORE) {
    }
    res = *fsck_result(f);
    free(mem);
    return &res;
}

// A disk with /sys/man, and the old target if `replace`.
static fsck_disk_t *base_disk(bool replace) {
    fsck_disk_t *d = fsck_disk_format(131072, FM_EXFAT, 1, 0);
    CHECK(d != NULL);
    CHECK(mount(d));
    CHECK(f_mkdir("/sys") == FR_OK);
    CHECK(f_mkdir("/sys/man") == FR_OK);
    if (replace)
        CHECK(write_file(TARGET, OLD_SIZE, 1));
    fsck_disk_unmount();
    return d;
}

// Stage the new file and commit it with the power cut after `cut` sector writes of the commit
// (-1: no cut). The sectors the commit wrote come back in *writes.
static void commit_with_cut(fsck_disk_t *d, int64_t cut, uint32_t *writes) {
    CHECK(mount(d));
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FR_OK);
    for (uint32_t i = 0; i < NEW_SIZE; i++) {
        uint8_t b = byte_of(2, i);
        size_t w;
        CHECK(fs_write(&st.f, &b, 1, &w) == FS_OK && w == 1);
    }
    fsck_disk_writes = 0;
    fsck_disk_cut_after = cut;
    FRESULT fr = stage_commit(&st);
    fsck_disk_cut_after = -1;
    if (cut < 0)
        CHECK(fr == FR_OK);
    if (writes)
        *writes = fsck_disk_writes;
    fsck_disk_unmount();                    // the power is gone: what's on the disk is all
}

// After a cut: the next mount's sweep, then checks.
static void sweep_and_check(fsck_disk_t *d, bool replace, int64_t cut, const char *fs) {
    said[0] = '\0';
    CHECK(mount(d));
    unsigned left = stage_sweep(&FS_SYSTEM, say, NULL);
    int got = which(TARGET);
    bool whole = got == 2 || (replace ? got == 1 : got == 0);
    if (!whole)
        printf("  %s %s cut %lld: target is %d; said:\n%s", fs, replace ? "replace" : "new",
               (long long)cut, got, said);
    CHECK(whole);
    if (!left) {
        if (entries("/sys/tmp"))
            printf("  %s %s cut %lld: /sys/tmp not empty\n", fs, replace ? "replace" : "new",
                   (long long)cut);
        CHECK_EQ(entries("/sys/tmp"), 0);
    } else {
        if (!strstr(said, "needs sd check fix"))
            printf("  %s %s cut %lld: left %u; said:\n%s", fs, replace ? "replace" : "new",
                   (long long)cut, left, said);
        CHECK(strstr(said, "needs sd check fix") != NULL);
    }
    // A second sweep changes nothing.
    char before[sizeof(said)];
    snprintf(before, sizeof(before), "%s", said);
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), left);
    CHECK_EQ(which(TARGET), got);
    fsck_disk_unmount();
    // What sd check sees: the sweep never deletes a file whose clusters another entry still
    // uses (no cross-links unless it left the set, and then there are some: the case it left it
    // for). Lost clusters from a cut inside FatFs's own steps are sd check fix's, not ours.
    const fsck_result_t *r = check_disk(d);
    if (left)
        CHECK(r->cross_linked > 0);
    else
        CHECK_EQ(r->cross_linked, 0);
}

static void every_cut(bool replace, const char *fs) {
    fsck_disk_t *base = base_disk(replace);
    uint32_t total = 0;
    fsck_disk_t *d = fsck_disk_copy(base);
    commit_with_cut(d, -1, &total);
    sweep_and_check(d, replace, -1, fs);
    fsck_disk_free(d);
    CHECK(total > 4);
    unsigned left_cases = 0, sweep_cuts = 0;
    for (int64_t cut = 0; cut <= (int64_t)total; cut++) {
        fsck_disk_t *after = fsck_disk_copy(base);
        commit_with_cut(after, cut, NULL);
        // The sweep loses power too: after each of its writes, then a whole sweep at the next
        // mount must still settle it.
        d = fsck_disk_copy(after);
        CHECK(mount(d));
        fsck_disk_writes = 0;
        stage_sweep(&FS_SYSTEM, NULL, NULL);
        uint32_t sweep_writes = fsck_disk_writes;
        fsck_disk_unmount();
        fsck_disk_free(d);
        for (int64_t k = 0; k < (int64_t)sweep_writes; k++) {
            d = fsck_disk_copy(after);
            CHECK(mount(d));
            fsck_disk_writes = 0;
            fsck_disk_cut_after = k;
            stage_sweep(&FS_SYSTEM, NULL, NULL);
            fsck_disk_cut_after = -1;
            fsck_disk_unmount();
            sweep_and_check(d, replace, cut * 1000 + k, fs);
            fsck_disk_free(d);
            sweep_cuts++;
        }
        d = after;
        said[0] = '\0';
        sweep_and_check(d, replace, cut, fs);
        if (strstr(said, "needs sd check fix"))
            left_cases++;
        fsck_disk_free(d);
    }
    printf("  %s %s: %u sector writes, cut after each; %u left for sd check fix; %u sweeps "
           "cut too\n", fs, replace ? "replace" : "new file", total, left_cases, sweep_cuts);
    fsck_disk_free(base);
}

TEST(replace_survives_a_cut_anywhere_exfat) { every_cut(true, "exFAT"); }
TEST(new_file_survives_a_cut_anywhere_exfat) { every_cut(false, "exFAT"); }

// A cut while .new is still being written (step 1): no record, so the sweep only removes it.
TEST(cut_while_staging_leaves_the_old_file) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FR_OK);
    uint8_t b = 7;
    size_t w;
    CHECK(fs_write(&st.f, &b, 1, &w) == FS_OK);
    CHECK(fs_sync(&st.f) == FS_OK);          // some of it on the card
    fsck_disk_unmount();                    // the power goes before the close
    CHECK(mount(d));
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
    CHECK_EQ(which(TARGET), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(abort_leaves_the_target) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FR_OK);
    stage_abort(&st);
    CHECK_EQ(which(TARGET), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// stage_commit_new() (#556): a new file is put in place; an existing one is kept, FR_EXIST, and
// the stage left empty.
TEST(commit_new_never_replaces) {
    fsck_disk_t *d = base_disk(false);
    CHECK(mount(d));
    stage_t st;
    size_t w;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FR_OK);
    CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK && w == 1);
    CHECK(write_file(TARGET, OLD_SIZE, 1));     // made after the stage opened
    CHECK_EQ(stage_commit_new(&st), FR_EXIST);
    CHECK_EQ(which(TARGET), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK(f_unlink(TARGET) == FR_OK);
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FR_OK);
    for (uint32_t i = 0; i < NEW_SIZE; i++) {
        uint8_t b = byte_of(2, i);
        CHECK(fs_write(&st.f, &b, 1, &w) == FS_OK && w == 1);
    }
    CHECK_EQ(stage_commit_new(&st), FR_OK);
    CHECK_EQ(which(TARGET), 2);
    CHECK_EQ(entries("/sys/tmp"), 0);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// A stage opened, then the card pulled and a copy of it put back (#446): neither the commit, the
// close nor the abort touches a name on the card in now; the old card's staged file is the
// sweep's when it comes back.
TEST(a_card_change_leaves_the_staged_names_alone) {
    for (int how = 0; how < 3; how++) {     // commit; close; closed before, commit after
        fsck_disk_t *d = base_disk(true);
        CHECK(mount(d));
        stage_t st;
        CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FR_OK);
        size_t w;
        uint8_t b = 7;
        CHECK(fs_write(&st.f, &b, 1, &w) == FS_OK);
        CHECK(fs_sync(&st.f) == FS_OK);
        if (how == 2)
            CHECK_EQ(stage_close(&st), FR_OK);  // complete before the pull, as tz install does
        fsck_disk_unmount();                // pulled ...
        fsck_disk_t *other = fsck_disk_copy(d);
        CHECK(fsck_disk_mount(other));      // ... and a card with the same names put back
        card_gen++;
        if (how == 1)
            CHECK_EQ(stage_close(&st), FR_INVALID_OBJECT);
        else
            CHECK_EQ(stage_commit(&st), FR_INVALID_OBJECT);
        stage_abort(&st);
        CHECK_EQ(which(TARGET), 1);         // the target untouched
        CHECK_EQ(entries("/sys/tmp"), 1);   // and the staged .new not deleted
        fsck_disk_unmount();
        fsck_disk_free(other);
        fsck_disk_free(d);
    }
}

// The files hold (#849): taken when .new opens, given back when it closes, on every way a stage
// ends, never twice (tests/stub_sdcard_gen.c counts as files.c does).
extern int stub_holders, stub_bad_releases;

TEST(a_stage_holds_the_files_while_open) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    stage_t st;
    size_t w;
    for (int how = 0; how < 5; how++) {     // close+commit; commit; abort; commit_new refused;
        CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FR_OK);            // close, then abort
        CHECK_EQ(stub_holders, 1);
        CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK);
        if (how == 0) {
            CHECK_EQ(stage_close(&st), FR_OK);
            CHECK_EQ(stub_holders, 0);      // closed: nothing open any more
            CHECK_EQ(stage_commit(&st), FR_OK);
        } else if (how == 1) {
            CHECK_EQ(stage_commit(&st), FR_OK);
        } else if (how == 2) {
            stage_abort(&st);
        } else if (how == 3) {
            CHECK_EQ(stage_commit_new(&st), FR_EXIST);      // TARGET exists
            stage_abort(&st);               // as callers do after a failed commit
        } else {
            CHECK_EQ(stage_close(&st), FR_OK);
            stage_abort(&st);
        }
        CHECK_EQ(stub_holders, 0);
        stage_abort(&st);                   // a second end gives nothing back
        CHECK_EQ(stub_holders, 0);
    }
    CHECK_EQ(stage_open(&st, &FS_SYSTEM, "/home/x"), FR_INVALID_NAME);  // not opened: nothing held
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// A stage opened, the card pulled and one put back (#446): the old hold stops counting at the
// new mount, giving it back later takes none of the new card's holds, and the count never goes
// below 0.
TEST(a_card_change_drops_the_stages_hold) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FR_OK);
    CHECK_EQ(stub_holders, 1);
    fsck_disk_unmount();
    fsck_disk_t *other = fsck_disk_copy(d);
    CHECK(fsck_disk_mount(other));     // card_gen moves: the layer sees it
    card_gen++;
    files_hold_t mine = files_hold();       // a holder on the new card
    CHECK_EQ(stub_holders, 1);
    CHECK_EQ(stage_commit(&st), FR_INVALID_OBJECT);
    stage_abort(&st);
    CHECK_EQ(stub_holders, 1);              // the new card's holder still counts
    files_release(mine);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
    fsck_disk_unmount();
    fsck_disk_free(other);
    fsck_disk_free(d);
}

// Every name a stage changes is changed as the cred it was opened with (#1196): a user's stage
// can't make or write /sys/tmp, while it passes /var (protected itself) on its way to /var/tmp.
TEST(a_stage_works_as_its_cred) {
    fsck_disk_t *d = base_disk(false);
    CHECK(mount(d));
    stage_t st;
    CHECK_EQ(stage_open(&st, &FS_USER, TARGET), FR_DENIED);         // /sys/tmp not made
    CHECK(f_mkdir("/sys/tmp") == FR_OK);
    CHECK_EQ(stage_open(&st, &FS_USER, TARGET), FR_DENIED);         // .new not made
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK(f_mkdir("/var") == FR_OK);
    CHECK(f_mkdir("/var/mail") == FR_OK);
    CHECK_EQ(stage_open(&st, &FS_USER, "/var/mail/state"), FR_OK);
    size_t w;
    CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK && w == 1);
    CHECK_EQ(stage_commit(&st), FR_OK);
    CHECK_EQ(entries("/var/tmp"), 0);
    FILINFO fi;
    CHECK(f_stat("/var/mail/state", &fi) == FR_OK && fi.fsize == 1);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(tree_mapping) {
    CHECK(!strcmp(stage_dir_for("/sys/man/ls.txt"), "/sys/tmp"));
    CHECK(!strcmp(stage_dir_for("/sys/tz/zones.bundle"), "/sys/tmp"));
    CHECK(!strcmp(stage_dir_for("/var/conf/tls/roots.pem"), "/var/conf/tmp"));
    CHECK(!strcmp(stage_dir_for("/var/conf/mail/work"), "/var/conf/tmp"));
    CHECK(!strcmp(stage_dir_for("/var/mail/work/cur/1.2.sos"), "/var/tmp"));
    CHECK(!strcmp(stage_dir_for("/var/lua/lib/x.lua"), "/var/tmp"));
    CHECK(stage_dir_for("/review/x") == NULL);          // the user's own files
    CHECK(stage_dir_for("/var/inbox/man.tgz") == NULL);
    CHECK(stage_dir_for("/sys") == NULL);
    CHECK(stage_dir_for("/sys/tmp/x") == NULL);         // never a staged file's target
    CHECK(stage_dir_for("/var/conf/tmp/x") == NULL);
    CHECK(stage_dir_for("/var/tmp/x") == NULL);
    CHECK(stage_dir_for("/system/x") == NULL);
}

// A record the sweep won't act on: left in place and said.
static void bad_record(const char *tmp, const char *rec, bool target_there) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    f_mkdir("/var");
    f_mkdir("/var/conf");
    char dir[64], p[96];
    snprintf(dir, sizeof(dir), "%s", tmp);
    f_mkdir(dir);
    snprintf(p, sizeof(p), "%s/0000abcd.dst", dir);
    FIL f;
    CHECK(f_open(&f, p, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    UINT w;
    CHECK(f_write(&f, rec, (UINT)strlen(rec), &w) == FR_OK);
    f_close(&f);
    snprintf(p, sizeof(p), "%s/0000abcd.new", dir);
    CHECK(write_file(p, NEW_SIZE, 2));
    if (!target_there)
        CHECK(f_unlink(TARGET) == FR_OK);
    said[0] = '\0';
    CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), 1);
    CHECK(strstr(said, "ignored") != NULL);
    CHECK_EQ(entries(dir), 2);              // left for a person to look at
    CHECK_EQ(which(TARGET), target_there ? 1 : 0);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(sweep_checks_the_record) {
    bad_record("/sys/tmp", "replace\n/sys/man/../../var/conf/x\n", true);   // ".."
    bad_record("/sys/tmp", "new\n/var/conf/tls/roots.pem\n", false);       // another tree
    bad_record("/sys/tmp", "new\n/review/x\n", false);                      // not staged
    bad_record("/sys/tmp", "new\n/sys/tmp/x\n", false);                     // a staging dir
    bad_record("/sys/tmp", "new\nsys/man/ls.txt\n", false);                 // relative
    bad_record("/sys/tmp", "maybe\n/sys/man/ls.txt\n", true);               // unknown kind
    bad_record("/sys/tmp", "new\n/sys/man/ls.txt", false);                  // no newline
    bad_record("/var/conf/tmp", "new\n/sys/man/ls.txt\n", false);           // wrong tmp
}

// Stray files in a staging directory are removed; a stage made after a sweep starts clean.
TEST(sweep_removes_strays) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    f_mkdir("/sys/tmp");
    CHECK(write_file("/sys/tmp/sd-test", 100, 3));
    CHECK(write_file("/sys/tmp/whatever.part", 100, 3));
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(which(TARGET), 1);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// A staging directory full of leftovers (/var/tmp is writable from SSH): each sweep does a bounded
// part of the work, and later mounts finish it.
TEST(sweep_is_bounded_per_mount) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    f_mkdir("/sys/tmp");
    for (int i = 0; i < 40; i++) {
        char p[48];
        snprintf(p, sizeof(p), "/sys/tmp/junk-%d", i);
        CHECK(write_file(p, 10, (uint32_t)i));
    }
    unsigned sweeps = 0;
    while (entries("/sys/tmp") && sweeps < 10) {
        unsigned before = entries("/sys/tmp");
        CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
        CHECK(before - entries("/sys/tmp") <= 16);      // STRAYS_MAX per directory and mount
        sweeps++;
    }
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(sweeps, 3);                                // 16 + 16 + 8
    CHECK_EQ(which(TARGET), 1);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// --- #555 -------------------------------------------------------------------------------------

static void put_set_file(const char *dir, unsigned k, const char *ext) {
    char p[64];
    snprintf(p, sizeof(p), "%s/%08x%s", dir, k, ext);
    CHECK(write_file(p, 10, k));
}

// F079: more sets than a sweep tracks (SETS_MAX): the untracked sets' files aren't strays (a .old
// may be the only copy of its target); the next mount settles them.
TEST(untracked_sets_survive_the_sweep) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    f_mkdir("/sys/tmp");
    for (unsigned k = 0; k < 40; k++)
        put_set_file("/sys/tmp", k, ".new");            // never complete: settled by deleting
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
    CHECK_EQ(entries("/sys/tmp"), 8);                    // the 8 past SETS_MAX, kept
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
    CHECK_EQ(entries("/sys/tmp"), 0);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// F080: a staging directory that can't be read whole is left as it is.
TEST(a_read_error_leaves_the_directory) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    f_mkdir("/sys/tmp");
    for (unsigned k = 0; k < 60; k++)                   // several directory sectors
        put_set_file("/sys/tmp", k, ".new");
    CHECK(write_file("/sys/tmp/stray", 10, 1));
    unsigned before = entries("/sys/tmp");
    fsck_disk_unmount();
    CHECK(mount(d));                                    // a cold cache: the walk reads the card
    said[0] = '\0';
    fsck_disk_reads_left = 2;
    stage_sweep(&FS_SYSTEM, say, NULL);
    fsck_disk_reads_left = -1;
    CHECK(strstr(said, "/sys/tmp can't be read") != NULL);
    CHECK_EQ(entries("/sys/tmp"), before);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// F081: a .old that can't be removed (open elsewhere: FF_FS_LOCK) keeps its record, the .dst.
TEST(a_kept_old_keeps_its_record) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    f_mkdir("/sys/tmp");
    static const char rec[] = "replace\n" TARGET "\n";
    FIL f;
    UINT w = 0;
    CHECK(f_open(&f, "/sys/tmp/0000abcd.dst", FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    CHECK(f_write(&f, rec, sizeof(rec) - 1, &w) == FR_OK);
    f_close(&f);
    CHECK(write_file("/sys/tmp/0000abcd.old", OLD_SIZE, 1));  // cut in step 5
    FIL held;
    CHECK(f_open(&held, "/sys/tmp/0000abcd.old", FA_READ) == FR_OK);
    stage_sweep(&FS_SYSTEM, NULL, NULL);
    FILINFO fi;
    CHECK(f_stat("/sys/tmp/0000abcd.old", &fi) == FR_OK);
    CHECK(f_stat("/sys/tmp/0000abcd.dst", &fi) == FR_OK);    // kept with it
    f_close(&held);
    stage_sweep(&FS_SYSTEM, NULL, NULL);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(which(TARGET), 1);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// F082: a pass reads at most ENTRIES_MAX entries of a directory; with more, no set is settled
// (one may lie past the cap) and the mount says so.
TEST(a_flooded_directory_is_read_in_bounds) {
    fsck_disk_t *d = base_disk(true);
    CHECK(mount(d));
    f_mkdir("/sys/tmp");
    for (unsigned k = 0; k < 600; k++)
        put_set_file("/sys/tmp", k, ".new");
    said[0] = '\0';
    CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), 0);
    CHECK(strstr(said, "/sys/tmp holds more than 512 entries") != NULL);
    CHECK_EQ(entries("/sys/tmp"), 600);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// F068: a file where a layout directory goes fails the layout, with its path.
TEST(a_file_in_the_layouts_way) {
    fsck_disk_t *d = fsck_disk_format(131072, FM_EXFAT, 1, 0);
    CHECK(d != NULL);
    CHECK(mount(d));
    CHECK(f_mkdir("/var") == FR_OK);
    CHECK(write_file("/var/tmp", 10, 1));
    char where[STAGE_WHERE_MAX] = "x";
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, where, sizeof(where)), FR_EXIST);
    CHECK(!strcmp(where, "/var/tmp"));
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(layout_made_on_a_new_card) {
    fsck_disk_t *d = fsck_disk_format(131072, FM_EXFAT, 1, 0);
    CHECK(d != NULL);
    CHECK(mount(d));
    CHECK(stage_make_layout(&FS_SYSTEM, NULL, 0) == FR_OK);
    CHECK(stage_make_layout(&FS_SYSTEM, NULL, 0) == FR_OK);     // again: nothing to do
    static const char *const dirs[] = {
        "/sys/log", "/sys/man", "/sys/tz", "/sys/tmp", "/var/conf/tls", "/var/conf/mail",
        "/var/conf/tmp", "/var/mail/_state", "/var/lua/lib", "/var/inbox", "/var/tmp",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        FILINFO fi;
        CHECK(f_stat(dirs[i], &fi) == FR_OK && (fi.fattrib & AM_DIR));
    }
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);   // empty staging directories: nothing
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST_MAIN(
    RUN(tree_mapping);
    RUN(a_stage_holds_the_files_while_open);
    RUN(a_stage_works_as_its_cred);
    RUN(a_card_change_drops_the_stages_hold);
    RUN(layout_made_on_a_new_card);
    RUN(untracked_sets_survive_the_sweep);
    RUN(a_read_error_leaves_the_directory);
    RUN(a_kept_old_keeps_its_record);
    RUN(a_flooded_directory_is_read_in_bounds);
    RUN(a_file_in_the_layouts_way);
    RUN(abort_leaves_the_target);
    RUN(commit_new_never_replaces);
    RUN(a_card_change_leaves_the_staged_names_alone);
    RUN(cut_while_staging_leaves_the_old_file);
    RUN(sweep_checks_the_record);
    RUN(sweep_removes_strays);
    RUN(sweep_is_bounded_per_mount);
    RUN(replace_survives_a_cut_anywhere_exfat);
    RUN(new_file_survives_a_cut_anywhere_exfat);
)
