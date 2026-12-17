// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/stage.c (docs/design/fs-layout.md §4) through the file layer, on its card in memory
// (src/fs/fs_mem.c, an ext4 card's rules) and, built again as test_stage_ext4, on a real ext4 RAM
// disk (tests/fs_mem_ext4.c): the stage's steps, the sweep's checks on a .dst record and its
// bounds, the holds, the cred, the layout and the tree mapping.
//
// The power cuts are the twin's alone (SOS_EXT4_TWIN_TEST): its image records the writes it takes
// (tests/fs_mem_ext4.h), and the card in memory has none. A staged replace or new file with the
// power cut after every write of its commit, and the next mount's sweep cut after each of its own
// writes too: whatever the cuts, each cut image is sound (e2fsck -fn), the target reads as the
// whole old file or the whole new one (or, for a new file, is absent), the staging directory is
// empty (but for a set left with its record cut short, until step 8 of docs/design/ext4.md §17
// deletes the record) and a second sweep changes nothing.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files/holds.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"

#ifdef SOS_EXT4_TWIN_TEST
#include "fs/fs_ext4.h"
#include "fs_mem_ext4.h"
#endif

#include "test.h"

#define TARGET "/sys/man/ls.txt"

// The mounted card (files/sdcard.h; tests/stub_sdcard_gen.c's weak ones overridden): a test bumps
// card_gen to act out a card pulled and one put back (#446), as the stub's holds follow it.
static uint32_t card_gen = 1;
bool sdcard_mounted(void) {
    return true;
}
uint32_t sdcard_generation(void) {
    return card_gen;
}

#define OLD_SIZE 3000u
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

static uint8_t buf[NEW_SIZE + 1];

// A file put on the card beside the layer: `size` bytes of `salt`'s pattern.
static bool write_file(const char *path, uint32_t size, uint32_t salt) {
    for (uint32_t i = 0; i < size; i++)
        buf[i] = byte_of(salt, i);
    return fs_mem_put(path, buf, size) == FS_OK;
}

// What `path` holds: 0 absent, 1 the old file whole, 2 the new one whole, -1 anything else.
static int which(const char *path) {
    size_t size = 0;
    fs_err_t err = fs_mem_get(path, buf, sizeof(buf), &size);
    if (err == FS_NOENT || err == FS_NOPATH)
        return 0;
    if (err != FS_OK)
        return -1;
    uint32_t salt = size == OLD_SIZE ? 1 : size == NEW_SIZE ? 2 : 0;
    for (uint32_t i = 0; salt && i < size; i++)
        if (buf[i] != byte_of(salt, i))
            return -1;
    return salt ? (int)salt : -1;
}

// The entries in `dir` (0 if it can't be read).
static unsigned entries(const char *dir) {
    fs_dir_t d;
    fs_stat_t st;
    unsigned n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return 0;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n++;
    fs_closedir(&d);
    return n;
}

// A new card with /sys/man, and the old target if `replace`.
static void fresh_card(bool replace) {
    fs_mem_reset();
    fs_init(fs_mem_own_lock(false));
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/man"), FS_OK);
    if (replace)
        CHECK(write_file(TARGET, OLD_SIZE, 1));
}

// The new file's bytes into the open stage, in a few writes.
static void write_new(stage_t *st) {
    for (uint32_t i = 0; i < NEW_SIZE; i++)
        buf[i] = byte_of(2, i);
    for (uint32_t at = 0; at < NEW_SIZE; at += 1024) {
        uint32_t n = NEW_SIZE - at < 1024 ? NEW_SIZE - at : 1024;
        size_t w = 0;
        CHECK(fs_write(&st->f, buf + at, n, &w) == FS_OK && w == n);
    }
}

TEST(abort_leaves_the_target) {
    fresh_card(true);
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
    CHECK_EQ(entries("/sys/tmp"), 1);
    stage_abort(&st);
    CHECK_EQ(which(TARGET), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(fs_mem_open_files(), 0);
}

// stage_commit_new() (#556): a new file is put in place; an existing one is kept, FS_EXIST, and
// the stage left empty.
TEST(commit_new_never_replaces) {
    fresh_card(false);
    stage_t st;
    size_t w;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
    CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK && w == 1);
    CHECK(write_file(TARGET, OLD_SIZE, 1));     // made after the stage opened
    CHECK_EQ(stage_commit_new(&st), FS_EXIST);
    CHECK_EQ(which(TARGET), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(fs_remove(&FS_SYSTEM, TARGET), FS_OK);
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
    write_new(&st);
    CHECK_EQ(stage_commit_new(&st), FS_OK);
    CHECK_EQ(which(TARGET), 2);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(fs_mem_open_files(), 0);
}

// A stage opened, then the card pulled and the same card put back (#446): neither the commit,
// the close nor the abort touches a name on the card in now; the old card's staged file is the
// sweep's when it comes back.
TEST(a_card_change_leaves_the_staged_names_alone) {
    for (int how = 0; how < 3; how++) {     // commit; close; closed before, commit after
        fresh_card(true);
        stage_t st;
        CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
        size_t w;
        uint8_t b = 7;
        CHECK(fs_write(&st.f, &b, 1, &w) == FS_OK);
        CHECK(fs_sync(&st.f) == FS_OK);
        if (how == 2)
            CHECK_EQ(stage_close(&st), FS_OK);  // complete before the pull, as tz install does
        fs_mem_card_change(true);           // pulled, and a card with the same names put back
        card_gen++;
        if (how == 1)
            CHECK_EQ(stage_close(&st), FS_STALE);
        else
            CHECK_EQ(stage_commit(&st), FS_STALE);
        stage_abort(&st);
        CHECK_EQ(which(TARGET), 1);         // the target untouched
        CHECK_EQ(entries("/sys/tmp"), 1);   // and the staged .new not deleted
        CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), 0);
        CHECK_EQ(fs_mem_calls(FS_MEM_REMOVE), 0);
        CHECK_EQ(fs_mem_open_files(), 0);
    }
}

// The files hold (#849): taken when .new opens, given back when it closes, on every way a stage
// ends, never twice (tests/stub_sdcard_gen.c counts as files.c does).
extern int stub_holders, stub_bad_releases;

TEST(a_stage_holds_the_files_while_open) {
    fresh_card(true);
    stage_t st;
    size_t w;
    for (int how = 0; how < 5; how++) {     // close+commit; commit; abort; commit_new refused;
        CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);            // close, then abort
        CHECK_EQ(stub_holders, 1);
        CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK);
        if (how == 0) {
            CHECK_EQ(stage_close(&st), FS_OK);
            CHECK_EQ(stub_holders, 0);      // closed: nothing open any more
            CHECK_EQ(stage_commit(&st), FS_OK);
        } else if (how == 1) {
            CHECK_EQ(stage_commit(&st), FS_OK);
        } else if (how == 2) {
            stage_abort(&st);
        } else if (how == 3) {
            CHECK_EQ(stage_commit_new(&st), FS_EXIST);      // TARGET exists
            stage_abort(&st);               // as callers do after a failed commit
        } else {
            CHECK_EQ(stage_close(&st), FS_OK);
            stage_abort(&st);
        }
        CHECK_EQ(stub_holders, 0);
        stage_abort(&st);                   // a second end gives nothing back
        CHECK_EQ(stub_holders, 0);
    }
    CHECK_EQ(stage_open(&st, &FS_SYSTEM, "/home/x"), FS_INVAL);  // not opened: nothing held
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
    CHECK_EQ(fs_mem_open_files(), 0);
}

// A stage opened, the card pulled and one put back (#446): the old hold stops counting at the
// new mount, giving it back later takes none of the new card's holds, and the count never goes
// below 0.
TEST(a_card_change_drops_the_stages_hold) {
    fresh_card(true);
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
    CHECK_EQ(stub_holders, 1);
    fs_mem_card_change(true);
    card_gen++;                             // the holds see it
    files_hold_t mine = files_hold();       // a holder on the new card
    CHECK_EQ(stub_holders, 1);
    CHECK_EQ(stage_commit(&st), FS_STALE);
    stage_abort(&st);
    CHECK_EQ(stub_holders, 1);              // the new card's holder still counts
    files_release(mine);
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(stub_bad_releases, 0);
}

// Every name a stage changes is changed as the cred it was opened with (#1196): a user's stage
// can't make or write /sys/tmp, while it passes /var (protected itself) on its way to /var/tmp.
TEST(a_stage_works_as_its_cred) {
    fresh_card(false);
    stage_t st;
    CHECK_EQ(stage_open(&st, &FS_USER, TARGET), FS_ACCES);         // /sys/tmp not made
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    CHECK_EQ(stage_open(&st, &FS_USER, TARGET), FS_ACCES);         // .new not made
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail"), FS_OK);
    CHECK_EQ(stage_open(&st, &FS_USER, "/var/mail/state"), FS_OK);
    size_t w;
    CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK && w == 1);
    CHECK_EQ(stage_commit(&st), FS_OK);
    CHECK_EQ(entries("/var/tmp"), 0);
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, "/var/mail/state", &fi) == FS_OK && fi.size == 1);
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
    fresh_card(true);
    fs_mkdir(&FS_SYSTEM, "/var");
    fs_mkdir(&FS_SYSTEM, "/var/conf");
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, tmp), FS_OK);
    char p[96];
    snprintf(p, sizeof(p), "%s/0000abcd.dst", tmp);
    CHECK_EQ(fs_mem_put(p, rec, strlen(rec)), FS_OK);
    snprintf(p, sizeof(p), "%s/0000abcd.new", tmp);
    CHECK(write_file(p, NEW_SIZE, 2));
    if (!target_there)
        CHECK_EQ(fs_remove(&FS_SYSTEM, TARGET), FS_OK);
    said[0] = '\0';
    CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), 1);
    CHECK(strstr(said, "ignored") != NULL);
    CHECK_EQ(entries(tmp), 2);              // left for a person to look at
    CHECK_EQ(which(TARGET), target_there ? 1 : 0);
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
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    CHECK(write_file("/sys/tmp/sd-test", 100, 3));
    CHECK(write_file("/sys/tmp/whatever.part", 100, 3));
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(which(TARGET), 1);
}

// A staging directory full of leftovers (/var/tmp is writable from SSH): each sweep does a bounded
// part of the work, and later mounts finish it.
TEST(sweep_is_bounded_per_mount) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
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
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    for (unsigned k = 0; k < 40; k++)
        put_set_file("/sys/tmp", k, ".new");            // never complete: settled by deleting
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
    CHECK_EQ(entries("/sys/tmp"), 8);                    // the 8 past SETS_MAX, kept
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
    CHECK_EQ(entries("/sys/tmp"), 0);
}

// F080: a staging directory that can't be read whole is left as it is.
TEST(a_read_error_leaves_the_directory) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    for (unsigned k = 0; k < 60; k++)
        put_set_file("/sys/tmp", k, ".new");
    CHECK(write_file("/sys/tmp/stray", 10, 1));
    unsigned before = entries("/sys/tmp");
    CHECK_EQ(before, 61);
    said[0] = '\0';
    fs_mem_fail(FS_MEM_READDIR, 30, FS_IO);             // half way through /sys/tmp, swept first
    stage_sweep(&FS_SYSTEM, say, NULL);
    fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
    CHECK(strstr(said, "/sys/tmp can't be read") != NULL);
    CHECK_EQ(entries("/sys/tmp"), before);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
}

// The backend in memory with its remove refused for one path (a card that fails it), whatever
// the order of the sweep's calls.
static fs_backend_t refusing;
static const char *refused_path;

static fs_err_t remove_but_refused(const char *path) {
    if (refused_path && !strcmp(path, refused_path))
        return FS_IO;
    return fs_mem_backend.remove(path);
}

// F081: a .old that can't be removed keeps its record, the .dst.
TEST(a_kept_old_keeps_its_record) {
    fresh_card(true);
    refusing = *fs_mem_own_lock(false);
    refusing.remove = remove_but_refused;
    fs_init(&refusing);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    static const char rec[] = "replace\n" TARGET "\n";
    CHECK_EQ(fs_mem_put("/sys/tmp/0000abcd.dst", rec, sizeof(rec) - 1), FS_OK);
    CHECK(write_file("/sys/tmp/0000abcd.old", OLD_SIZE, 1));  // cut in step 5
    refused_path = "/sys/tmp/0000abcd.old";
    stage_sweep(&FS_SYSTEM, NULL, NULL);
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, "/sys/tmp/0000abcd.old", &fi) == FS_OK);
    CHECK(fs_stat(&FS_SYSTEM, "/sys/tmp/0000abcd.dst", &fi) == FS_OK);    // kept with it
    refused_path = NULL;
    stage_sweep(&FS_SYSTEM, NULL, NULL);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(which(TARGET), 1);
    fs_init(fs_mem_own_lock(false));
}

// A set whose .new is gone (damage) with the target moved aside: the record names it, and .old
// is put back.
TEST(a_lost_new_puts_the_old_back) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    static const char rec[] = "replace\n" TARGET "\n";
    CHECK_EQ(fs_mem_put("/sys/tmp/0000abcd.dst", rec, sizeof(rec) - 1), FS_OK);
    CHECK_EQ(fs_rename(&FS_SYSTEM, TARGET, "/sys/tmp/0000abcd.old", 0), FS_OK);   // step 3
    said[0] = '\0';
    CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), 0);
    CHECK(strstr(said, "the old one put back") != NULL);
    CHECK_EQ(which(TARGET), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
}

// F082: a pass reads at most ENTRIES_MAX entries of a directory; with more, no set is settled
// (one may lie past the cap) and the mount says so.
TEST(a_flooded_directory_is_read_in_bounds) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    for (unsigned k = 0; k < 600; k++)
        put_set_file("/sys/tmp", k, ".new");
    said[0] = '\0';
    CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), 0);
    CHECK(strstr(said, "/sys/tmp holds more than 512 entries") != NULL);
    CHECK_EQ(entries("/sys/tmp"), 600);
}

// F068: a file where a layout directory goes fails the layout, with its path.
TEST(a_file_in_the_layouts_way) {
    fs_mem_reset();
    fs_init(fs_mem_own_lock(false));
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK(write_file("/var/tmp", 10, 1));
    char where[STAGE_WHERE_MAX] = "x";
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, where, sizeof(where)), FS_EXIST);
    CHECK(!strcmp(where, "/var/tmp"));
}

TEST(layout_made_on_a_new_card) {
    fs_mem_reset();
    fs_init(fs_mem_own_lock(false));
    CHECK(stage_make_layout(&FS_SYSTEM, NULL, 0) == FS_OK);
    CHECK(stage_make_layout(&FS_SYSTEM, NULL, 0) == FS_OK);     // again: nothing to do
    static const char *const dirs[] = {
        "/sys/log", "/sys/man", "/sys/tz", "/sys/tmp", "/var/conf/tls", "/var/conf/mail",
        "/var/conf/tmp", "/var/mail/_state", "/var/lua/lib", "/var/inbox", "/var/tmp",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        fs_stat_t fi;
        CHECK(fs_stat(&FS_SYSTEM, dirs[i], &fi) == FS_OK && fi.kind == FS_KIND_DIR);
    }
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);   // empty staging directories: nothing
}

#ifdef SOS_EXT4_TWIN_TEST
// --- power cuts: the ext4 twin's alone ----------------------------------------------------------
//
// Grouping is off for them: with it on, a whole stage commit lands in one transaction and no cut
// falls between its steps (the clock here never moves, so a group ends only at a sync).

static fs_ext4_group_t group_was;

static void grouping_off(void) {
    group_was = fs_ext4_group_get();
    fs_ext4_group_set(&(fs_ext4_group_t){ FS_EXT4_GROUP_OFF, group_was.kb, group_was.ms,
                                          group_was.blocks });
}

// Is the one .dst in /sys/tmp a part of the record the commit writes, cut short? stage.c writes
// the record in three calls (the kind, the path, the end of line), and with grouping off each
// can reach the card alone; read_record() takes a record with any bytes for a whole one (true of
// FatFs, which wrote it at the close), finds it bad and leaves the set (".dst" and ".new") to a
// person, saying its target is outside its tree. The target is as it was before the commit.
static bool part_record(bool replace) {
    const char *whole = replace ? "replace\n" TARGET "\n" : "new\n" TARGET "\n";
    fs_dir_t d;
    fs_stat_t st;
    char path[300] = "";
    if (fs_opendir(&d, &FS_SYSTEM, "/sys/tmp") != FS_OK)
        return false;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0]) {
        size_t len = strlen(st.name);
        if (len > 4 && !strcmp(st.name + len - 4, ".dst"))
            snprintf(path, sizeof(path), "/sys/tmp/%s", st.name);
    }
    fs_closedir(&d);
    char rec[64];
    size_t n = 0;
    return path[0] && fs_mem_get(path, rec, sizeof(rec), &n) == FS_OK && n > 0 &&
           n < strlen(whole) && !memcmp(rec, whole, n);
}

// After a cut: a whole sweep, then the judgement. The target is the whole new file (`done`: the
// commit's writes all made) or, if not done, the whole old one or none for a new file; the
// staging directory empty, nothing left (ext4's rename replaces in one transaction, so no cut
// leaves two names on one file for sd check fix); a second sweep changes nothing. 1: so, but for
// a set left with its record cut short (part_record()), all else as it was before the commit;
// -1: neither.
static int settled(bool replace, bool done, const char *what, unsigned c, int k) {
    said[0] = '\0';
    unsigned left = stage_sweep(&FS_SYSTEM, say, NULL);
    int got = which(TARGET);
    bool whole = got == 2 || (!done && got == (replace ? 1 : 0));
    unsigned in_tmp = entries("/sys/tmp");
    unsigned again = stage_sweep(&FS_SYSTEM, NULL, NULL);
    int got_again = which(TARGET);
    if (whole && !left && !in_tmp && !again && got_again == got)
        return 0;
    if (!done && got == (replace ? 1 : 0) && left == 1 && in_tmp == 2 && again == 1 &&
        got_again == got && strstr(said, "outside its tree, ignored") && part_record(replace))
        return 1;
    printf("  %s, commit cut after write %u, sweep cut after %d: target %d (then %d), left %u "
           "(then %u), %u in /sys/tmp; said:\n%s", what, c, k, got, got_again, left, again,
           in_tmp, said);
    return -1;
}

// On a new card, the stage's new file written and its commit made with the writes recorded:
// how many it took. Each run takes the same, so a cut after write c is the same cut in each.
static unsigned recorded_commit(bool replace) {
    fresh_card(replace);
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
    write_new(&st);
    fs_mem_ext4_record();
    CHECK_EQ(stage_commit(&st), FS_OK);
    CHECK_EQ(fs_sync_all(), FS_OK);         // its last group written out
    return fs_mem_ext4_recorded();
}

// A cut after every write of the commit; after each, the sweep at the next mount cut after every
// write of its own, and after each of those a whole sweep at the mount after must settle it.
static void every_cut(bool replace, const char *what) {
    grouping_off();
    unsigned total = recorded_commit(replace);
    CHECK(total > 4);
    unsigned unsound = 0, wrong = 0, sweep_cuts = 0, part = 0;
    for (unsigned c = 0; c <= total; c++) {
        if (c)
            CHECK_EQ(recorded_commit(replace), total);
        fs_mem_ext4_cut(c);
        if (!fs_mem_ext4_sound() && unsound++ < 3)
            printf("  %s: commit cut after write %u: e2fsck finds damage\n", what, c);
        // The sweep loses power too.
        fs_mem_ext4_record();
        stage_sweep(&FS_SYSTEM, NULL, NULL);
        CHECK_EQ(fs_sync_all(), FS_OK);
        unsigned n = fs_mem_ext4_recorded();
        for (unsigned k = 0; k <= n; k++) {
            fs_mem_ext4_cut(k);
            if (!fs_mem_ext4_sound() && unsound++ < 3)
                printf("  %s: commit cut after write %u, sweep cut after %u: e2fsck finds "
                       "damage\n", what, c, k);
            int r = settled(replace, c == total, what, c, (int)k);
            wrong += r < 0;
            part += r > 0;
            sweep_cuts += k < n;
        }
    }
    printf("  %s: %u writes in the commit, a cut after each; %u sweeps cut too; %u left with "
           "their record cut short\n", what, total, sweep_cuts, part);
    CHECK_EQ(unsound, 0u);
    CHECK_EQ(wrong, 0u);
    fs_ext4_group_set(&group_was);
}

TEST(replace_survives_a_cut_anywhere) { every_cut(true, "replace"); }
TEST(new_file_survives_a_cut_anywhere) { every_cut(false, "new file"); }

// A cut while .new is still being written (step 1), after every write of the stage's open, its
// file's bytes and their sync: no record, so the sweep only removes it.
TEST(cut_while_staging_leaves_the_old_file) {
    grouping_off();
    fresh_card(true);
    fs_mem_ext4_record();
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
    write_new(&st);
    CHECK(fs_sync(&st.f) == FS_OK);          // some of it on the card
    CHECK_EQ(fs_sync_all(), FS_OK);
    unsigned n = fs_mem_ext4_recorded();
    CHECK(n > 0);
    unsigned unsound = 0, wrong = 0;
    for (unsigned k = 0; k <= n; k++) {
        fs_mem_ext4_cut(k);                 // the power goes before the close
        if (k == 0)
            stage_abort(&st);               // another card now: its hold given back, no name
        if (!fs_mem_ext4_sound() && unsound++ < 3)
            printf("  staging cut after write %u: e2fsck finds damage\n", k);
        unsigned left = stage_sweep(&FS_SYSTEM, NULL, NULL);
        int got = which(TARGET);
        unsigned in_tmp = entries("/sys/tmp");
        if ((left || got != 1 || in_tmp) && wrong++ < 3)
            printf("  staging cut after write %u: left %u, target %d, %u in /sys/tmp\n", k, left,
                   got, in_tmp);
    }
    printf("  staging: %u writes, a cut after each\n", n);
    CHECK_EQ(unsound, 0u);
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(stub_holders, 0);
    fs_ext4_group_set(&group_was);
}

static void run_cuts(void) {
    RUN(cut_while_staging_leaves_the_old_file);
    RUN(replace_survives_a_cut_anywhere);
    RUN(new_file_survives_a_cut_anywhere);
}
#else
static void run_cuts(void) {
}
#endif

TEST_MAIN(
    RUN(tree_mapping);
    RUN(a_stage_holds_the_files_while_open);
    RUN(a_stage_works_as_its_cred);
    RUN(a_card_change_drops_the_stages_hold);
    RUN(layout_made_on_a_new_card);
    RUN(untracked_sets_survive_the_sweep);
    RUN(a_read_error_leaves_the_directory);
    RUN(a_kept_old_keeps_its_record);
    RUN(a_lost_new_puts_the_old_back);
    RUN(a_flooded_directory_is_read_in_bounds);
    RUN(a_file_in_the_layouts_way);
    RUN(abort_leaves_the_target);
    RUN(commit_new_never_replaces);
    RUN(a_card_change_leaves_the_staged_names_alone);
    RUN(sweep_checks_the_record);
    RUN(sweep_removes_strays);
    RUN(sweep_is_bounded_per_mount);
    run_cuts();                         // the twin's alone
)
