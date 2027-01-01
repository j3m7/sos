// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/stage.c (docs/design/fs-layout.md §4) through the file layer, on its card in memory
// (src/fs/fs_mem.c, an ext4 card's rules) and, built again as test_stage_ext4, on a real ext4 RAM
// disk (tests/fs_mem_ext4.c): the stage's steps, the sweep and its bounds, what an image from
// before the replace by one rename left in the staging directories, the holds, the cred, the
// layout and the tree mapping.
//
// The power cuts are the twin's alone (SOS_EXT4_TWIN_TEST): its image records the writes it takes
// (tests/fs_mem_ext4.h), and the card in memory has none. A staged replace or new file with the
// power cut after every write of its commit, with the layer's grouping off and in its default
// mode, and the next mount's sweep cut after each of its own writes too: whatever the cuts, each
// cut image is sound (e2fsck -fn), the target reads as the whole old file or the whole new one
// (or, for a new file, is absent), the staging directory is empty and a second sweep changes
// nothing. An old image's leftovers, with the sweep that clears them cut after every write: the
// targets as they were, and the staging directories empty.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "files/holds.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "fs/fs_backend.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"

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
    fs_init(&fs_mem_backend);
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
// can't make or write /sys/tmp; its own /var/tmp/<uid> the firmware makes for it, /var/tmp being
// root's.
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
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/mail", 0777), FS_OK);   // open for this test's target
    CHECK_EQ(stage_open(&st, &FS_USER, "/var/mail/state"), FS_OK);
    size_t w;
    CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK && w == 1);
    CHECK_EQ(stage_commit(&st), FS_OK);
    CHECK_EQ(entries("/var/tmp"), 1);                   // nobody's own: /var/tmp/65534, empty
    CHECK_EQ(entries("/var/tmp/65534"), 0);
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, "/var/mail/state", &fi) == FS_OK && fi.size == 1);
}

// A stage keeps the credential it was opened with, groups included, for its one operation
// (docs/design/groups.md §3.1): the commit into a directory only a group may change goes through
// after the user left the group meanwhile, and a stage opened after it is refused.
TEST(a_stage_keeps_the_groups_it_was_opened_with) {
    fresh_card(false);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/mail", 0, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/mail", 0770), FS_OK);       // group 2000's to change
    fs_cred_t who = { .uid = 1000, .gid = 1000, .ngroups = 1, .groups = { 2000 } };
    stage_t st;
    CHECK_EQ(stage_open(&st, &who, "/var/mail/state"), FS_OK);
    CHECK(st.who.ngroups == 1 && st.who.groups[0] == 2000);            // the copy has them
    size_t w;
    CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK && w == 1);
    who = (fs_cred_t){ .uid = 1000, .gid = 1000 };                     // `group leave`
    CHECK(st.who.ngroups == 1 && st.who.groups[0] == 2000);            // the copy keeps them
    CHECK_EQ(stage_commit(&st), FS_OK);
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, "/var/mail/state", &fi) == FS_OK && fi.size == 1);
    // A stage opened now has none, and its commit into the group's directory is refused.
    CHECK_EQ(stage_open(&st, &who, "/var/mail/state2"), FS_OK);
    CHECK_EQ(st.who.ngroups, 0);
    CHECK(fs_write(&st.f, "y", 1, &w) == FS_OK && w == 1);
    CHECK_EQ(stage_commit(&st), FS_ACCES);
    stage_abort(&st);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/var/mail/state2", &fi), FS_NOENT);
}

// A /var/tmp/<uid> someone else made first (a directory of another owner, or one open to all)
// isn't written into (permissions.md §5): FS_ACCES, and no .new is made there.
TEST(a_staging_directory_that_isnt_the_stagers_own_is_refused) {
    fresh_card(false);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/tmp"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/tmp/65534"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/tmp/65534", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/tmp/65534", 0700), FS_OK);
    stage_t st;
    CHECK_EQ(stage_open(&st, &FS_USER, "/var/mail/state"), FS_ACCES);   // another user's
    CHECK_EQ(stub_holders, 0);
    CHECK_EQ(entries("/var/tmp/65534"), 0);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/tmp/65534", FS_UID_NOBODY, FS_UID_NOBODY), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/tmp/65534", 0777), FS_OK);
    CHECK_EQ(stage_open(&st, &FS_USER, "/var/mail/state"), FS_ACCES);   // theirs, but open to all
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/tmp/65534", 0700), FS_OK);
    CHECK_EQ(stage_open(&st, &FS_USER, "/var/mail/state"), FS_OK);      // theirs and private
    stage_abort(&st);
    // Root's and the system's is uid 0's.
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/tmp/0"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/tmp/0", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/tmp/0", 0700), FS_OK);
    CHECK_EQ(stage_open(&st, &FS_SYSTEM, "/var/mail/state"), FS_ACCES);
}

// The backend as it is, except that one path is said to be a symbolic link (mode 0777) while
// `link_on`: SOS makes no links, and a card made elsewhere has them (fs_take_mode()).
static const char *link_path;
static bool link_on;
static fs_backend_t link_backend;
static fs_err_t link_stat(const fs_cred_t *who, const char *path, fs_stat_t *st) {
    fs_err_t err = fs_mem_backend.stat(who, path, st);
    if (err == FS_OK && link_on && link_path && !strcmp(path, link_path)) {
        st->kind = FS_KIND_LINK;
        st->mode = 0777;
    }
    return err;
}

// A staged file replacing a link takes a new file's mode, not the link's 0777; replacing a
// regular file it takes that file's.
TEST(a_commit_takes_a_regular_files_mode_not_a_links) {
    fresh_card(true);
    link_backend = fs_mem_backend;
    link_backend.stat = link_stat;
    fs_init(&link_backend);
    link_path = TARGET;
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, TARGET, 0640), FS_OK);
    stage_t st;
    CHECK_EQ(stage_open(&st, &FS_SYSTEM, TARGET), FS_OK);
    write_new(&st);
    CHECK_EQ(stage_commit(&st), FS_OK);
    fs_stat_t fi;
    CHECK(fs_stat(&FS_SYSTEM, TARGET, &fi) == FS_OK && (fi.mode & 0777) == 0640);
    link_on = true;                                     // now the target "is" a link
    CHECK_EQ(stage_open(&st, &FS_SYSTEM, TARGET), FS_OK);
    write_new(&st);
    CHECK_EQ(stage_commit(&st), FS_OK);
    link_on = false;
    CHECK(fs_stat(&FS_SYSTEM, TARGET, &fi) == FS_OK && (fi.mode & 0777) == 0644);
    fs_init(&fs_mem_backend);
}

// The staging directory of a target, for the cred that stages it: /var/mail and /var/lua in the
// stager's own /var/tmp/<uid> (root's and the system's 0), the rest by tree.
static const char *dir_for(const fs_cred_t *who, const char *target) {
    static char d[STAGE_DIR_MAX];
    return stage_dir_for(who, target, d, sizeof(d)) ? d : NULL;
}

TEST(tree_mapping) {
    const fs_cred_t alice = { .uid = 1000, .gid = 1000 };
    CHECK(!strcmp(dir_for(&FS_SYSTEM, "/sys/man/ls.txt"), "/sys/tmp"));
    CHECK(!strcmp(dir_for(&FS_SYSTEM, "/sys/tz/zones.bundle"), "/sys/tmp"));
    CHECK(!strcmp(dir_for(&FS_ROOT, "/var/conf/tls/roots.pem"), "/var/conf/tmp"));
    CHECK(!strcmp(dir_for(&FS_ROOT, "/var/conf/mail/work"), "/var/conf/tmp"));
    CHECK(!strcmp(dir_for(&FS_SYSTEM, "/var/mail/work/cur/1.2.sos"), "/var/tmp/0"));
    CHECK(!strcmp(dir_for(&alice, "/var/mail/work/cur/1.2.sos"), "/var/tmp/1000"));
    CHECK(!strcmp(dir_for(&FS_USER, "/var/lua/lib/x.lua"), "/var/tmp/65534"));
    CHECK(!strcmp(dir_for(&alice, "/sys/man/ls.txt"), "/sys/tmp"));
    CHECK(dir_for(&alice, "/review/x") == NULL);        // the user's own files
    CHECK(dir_for(&alice, "/var/inbox/man.tgz") == NULL);
    CHECK(dir_for(&alice, "/sys") == NULL);
    CHECK(dir_for(&alice, "/sys/tmp/x") == NULL);       // never a staged file's target
    CHECK(dir_for(&alice, "/var/conf/tmp/x") == NULL);
    CHECK(dir_for(&alice, "/var/tmp/x") == NULL);
    CHECK(dir_for(&alice, "/var/tmp/1000/x") == NULL);
    CHECK(dir_for(&alice, "/system/x") == NULL);
    CHECK(stage_dir_for(&alice, "/var/mail/x", NULL, 0));
}

// Stray files in a staging directory are removed; a stage made after a sweep starts clean.
TEST(sweep_removes_strays) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    CHECK(write_file("/sys/tmp/sd-test", 100, 3));
    CHECK(write_file("/sys/tmp/whatever.part", 100, 3));
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 2);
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
        unsigned removed = stage_sweep(&FS_SYSTEM, NULL, NULL);
        CHECK_EQ(before - entries("/sys/tmp"), removed);
        CHECK(removed <= 16);                           // REMOVE_MAX per directory and mount
        sweeps++;
    }
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(sweeps, 3);                                // 16 + 16 + 8
    CHECK_EQ(which(TARGET), 1);
}

// A commit is one rename (with FS_RENAME_REPLACE over a file that is there), and nothing is
// left in the staging directory; one that fails leaves the target as it was.
TEST(a_commit_is_one_rename) {
    for (int replace = 0; replace < 2; replace++) {
        fresh_card(replace);
        stage_t st;
        CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
        write_new(&st);
        unsigned renames = fs_mem_calls(FS_MEM_RENAME), removes = fs_mem_calls(FS_MEM_REMOVE);
        CHECK_EQ(stage_commit(&st), FS_OK);
        CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), renames + 1);
        CHECK_EQ(fs_mem_calls(FS_MEM_REMOVE), removes);
        CHECK_EQ(which(TARGET), 2);
        CHECK_EQ(entries("/sys/tmp"), 0);
    }
    fresh_card(true);                       // the rename refused: the old file stays
    stage_t st;
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
    write_new(&st);
    fs_mem_fail(FS_MEM_RENAME, 1, FS_IO);
    CHECK_EQ(stage_commit(&st), FS_IO);
    CHECK_EQ(which(TARGET), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
    fresh_card(true);                       // the old file's mode not given: no rename, it stays
    unsigned renames = fs_mem_calls(FS_MEM_RENAME);
    CHECK(stage_open(&st, &FS_SYSTEM, TARGET) == FS_OK);
    write_new(&st);
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    CHECK_EQ(stage_commit(&st), FS_IO);
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), renames);
    CHECK_EQ(which(TARGET), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/man/dir"), FS_OK);    // a directory in the way
    CHECK(stage_open(&st, &FS_SYSTEM, "/sys/man/dir") == FS_OK);
    write_new(&st);
    CHECK_EQ(stage_commit(&st), FS_EXIST);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(fs_mem_open_files(), 0);
}

// What an image from before the replace by one rename can leave in the staging directories:
// .new, .dst records (whole, empty, cut short, forged) and .old, in sets that settled a replace
// cut at each of its old steps. The sweep removes them all and acts on none: the targets stay as
// they were (one absent stays absent, a .old isn't put back, a .new isn't moved in), and nothing
// is said.
static const char *const old_image[][2] = {
    { "/sys/tmp/0000abcd.new", NULL },
    { "/sys/tmp/0000abcd.dst", "replace\n" TARGET "\n" },
    { "/sys/tmp/0000abce.dst", "replace\n" TARGET "\n" },
    { "/sys/tmp/0000abce.old", NULL },
    { "/sys/tmp/0000abcf.new", NULL },
    { "/sys/tmp/0000abcf.dst", "new\n/sys/man/new.txt\n" },
    { "/sys/tmp/0000abd0.new", NULL },
    { "/sys/tmp/0000abd0.dst", "" },
    { "/sys/tmp/0000abd1.dst", "repl" },
    { "/sys/tmp/0000abd2.old", NULL },
    { "/var/conf/tmp/00000001.new", NULL },
    { "/var/conf/tmp/00000001.dst", "replace\n/var/conf/tls/roots.pem\n" },
    { "/var/conf/tmp/00000001.old", NULL },
    { "/var/tmp/00000002.new", NULL },
    { "/var/tmp/00000002.dst", "new\n/var/mail/x\n" },
    { "/var/tmp/00000003.dst", "new\n/sys/man/ls.txt\n" },
};
#define OLD_IMAGE_FILES (sizeof(old_image) / sizeof(old_image[0]))

static void put_old_image(bool target_there) {
    fresh_card(target_there);
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, NULL, 0), FS_OK);
    for (size_t i = 0; i < OLD_IMAGE_FILES; i++) {
        const char *p = old_image[i][0], *rec = old_image[i][1];
        size_t len = strlen(p);
        if (rec)
            CHECK_EQ(fs_mem_put(p, rec, strlen(rec)), FS_OK);
        else
            CHECK(write_file(p, !strcmp(p + len - 4, ".old") ? OLD_SIZE : NEW_SIZE,
                             !strcmp(p + len - 4, ".old") ? 1 : 2));
    }
}

// The targets an old image's records name are as put_old_image() left them.
static bool targets_as_they_were(bool target_there) {
    fs_stat_t fi;
    return which(TARGET) == (target_there ? 1 : 0) &&
           fs_stat(&FS_SYSTEM, "/sys/man/new.txt", &fi) == FS_NOENT &&
           fs_stat(&FS_SYSTEM, "/var/conf/tls/roots.pem", &fi) == FS_NOENT &&
           fs_stat(&FS_SYSTEM, "/var/mail/x", &fi) == FS_NOENT;
}

static unsigned staged_left(void) {
    return entries("/sys/tmp") + entries("/var/conf/tmp") + entries("/var/tmp");
}

TEST(an_old_images_leftovers_are_cleared_not_acted_on) {
    for (int there = 0; there < 2; there++) {
        put_old_image(there);
        CHECK_EQ(staged_left(), OLD_IMAGE_FILES);
        said[0] = '\0';
        CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), OLD_IMAGE_FILES);
        CHECK(!said[0]);
        CHECK_EQ(staged_left(), 0);
        CHECK(targets_as_they_were(there));
        CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
        CHECK_EQ(fs_mem_open_files(), 0);
        CHECK_EQ(fs_mem_dirs_open(NULL), 0);
    }
}

// A directory in a staging directory is left (nothing of a stage's is one); the files are not.
TEST(the_sweep_leaves_directories) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp/d"), FS_OK);
    CHECK(write_file("/sys/tmp/d/x", 10, 1));
    CHECK(write_file("/sys/tmp/0000abcd.new", 10, 1));
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 1);
    CHECK_EQ(entries("/sys/tmp"), 1);
    CHECK_EQ(entries("/sys/tmp/d"), 1);
}

static void put_staged(const char *dir, unsigned k, const char *ext) {
    char p[64];
    snprintf(p, sizeof(p), "%s/%08x%s", dir, k, ext);
    CHECK(write_file(p, 10, k));
}

// A read error stops that directory's sweep for this mount, said; the next mount goes on.
TEST(a_read_error_stops_the_directory) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    for (unsigned k = 0; k < 20; k++)
        put_staged("/sys/tmp", k, ".new");
    said[0] = '\0';
    unsigned reads = fs_mem_calls(FS_MEM_READDIR);
    fs_mem_fail(FS_MEM_READDIR, 5, FS_IO);              // /sys/tmp, swept first
    unsigned removed = stage_sweep(&FS_SYSTEM, say, NULL);
    fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
    CHECK(strstr(said, "staging: /sys/tmp can't be read; left for the next mount\n") != NULL);
    CHECK(fs_mem_calls(FS_MEM_READDIR) - reads >= 5);
    CHECK(removed < 5);
    CHECK_EQ(entries("/sys/tmp"), 20 - removed);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
    said[0] = '\0';
    while (stage_sweep(&FS_SYSTEM, say, NULL))
        ;
    CHECK(!said[0]);
    CHECK_EQ(entries("/sys/tmp"), 0);
}

// A file the card won't remove stops that directory's sweep for this mount, and the next mount
// removes it.
TEST(a_refused_remove_waits_for_the_next_mount) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    for (unsigned k = 0; k < 3; k++)
        put_staged("/sys/tmp", k, ".old");
    fs_mem_fail(FS_MEM_REMOVE, 1, FS_IO);
    said[0] = '\0';
    CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), 0);
    CHECK(!said[0]);
    CHECK_EQ(entries("/sys/tmp"), 3);
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 3);
    CHECK_EQ(entries("/sys/tmp"), 0);
    CHECK_EQ(which(TARGET), 1);
}

// A file the sweep may not remove (not the card failing) is passed over: the rest go this mount,
// and it alone is tried again at the next.
TEST(a_file_it_may_not_remove_doesnt_hold_the_rest) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    for (unsigned k = 0; k < 3; k++)
        put_staged("/sys/tmp", k, ".new");
    fs_mem_fail(FS_MEM_REMOVE, 1, FS_ACCES);
    said[0] = '\0';
    CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), 2);
    CHECK(!said[0]);
    CHECK_EQ(entries("/sys/tmp"), 1);
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 1);
    CHECK_EQ(entries("/sys/tmp"), 0);
    fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_BUSY);    // none may go: REMOVE_MAX tries, then stop
    for (unsigned k = 0; k < 20; k++)
        put_staged("/sys/tmp", k, ".new");
    unsigned removes = fs_mem_calls(FS_MEM_REMOVE);
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);
    CHECK_EQ(fs_mem_calls(FS_MEM_REMOVE) - removes, 16);
    fs_mem_fail_from(FS_MEM_REMOVE, 0, FS_OK);
    CHECK_EQ(entries("/sys/tmp"), 20);
}

// A flood (/var/tmp is writable from SSH): each mount removes REMOVE_MAX files a directory, with
// a bounded scan for each, and says nothing; a scan reads at most ENTRIES_MAX entries, so a file
// past that many directories waits.
TEST(a_flooded_directory_is_cleared_in_bounds) {
    fresh_card(true);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/tmp"), FS_OK);
    for (unsigned k = 0; k < 600; k++)
        put_staged("/sys/tmp", k, k % 3 == 0 ? ".new" : k % 3 == 1 ? ".dst" : ".old");
    said[0] = '\0';
    unsigned reads = fs_mem_calls(FS_MEM_READDIR);
    CHECK_EQ(stage_sweep(&FS_SYSTEM, say, NULL), 16);
    CHECK(fs_mem_calls(FS_MEM_READDIR) - reads <= 16 + 2);   // a file first in each scan
    CHECK(!said[0]);
    CHECK_EQ(entries("/sys/tmp"), 600 - 16);
    while (stage_sweep(&FS_SYSTEM, NULL, NULL))
        ;
    CHECK_EQ(entries("/sys/tmp"), 0);
    for (unsigned k = 0; k < 520; k++) {
        char p[48];
        snprintf(p, sizeof(p), "/sys/tmp/d%u", k);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, p), FS_OK);
    }
    CHECK(write_file("/sys/tmp/0000abcd.new", 10, 1));
    reads = fs_mem_calls(FS_MEM_READDIR);
    unsigned removed = stage_sweep(&FS_SYSTEM, NULL, NULL);
    CHECK(fs_mem_calls(FS_MEM_READDIR) - reads <= (removed + 1) * 512 + 2);
#ifndef SOS_EXT4_TWIN_TEST
    CHECK_EQ(removed, 0);                   // made last: past the 512 directories read first
#endif
}

// F068: a file where a layout directory goes fails the layout, with its path.
TEST(a_file_in_the_layouts_way) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK(write_file("/var/tmp", 10, 1));
    char where[STAGE_WHERE_MAX] = "x";
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, where, sizeof(where)), FS_EXIST);
    CHECK(!strcmp(where, "/var/tmp"));
}

TEST(layout_made_on_a_new_card) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK(stage_make_layout(&FS_SYSTEM, NULL, 0) == FS_OK);
    CHECK(stage_make_layout(&FS_SYSTEM, NULL, 0) == FS_OK);     // again: nothing to do
    static const char *const dirs[] = {
        "/sys/bin", "/sys/log", "/sys/man", "/sys/tz", "/sys/tmp", "/var/conf/tls", "/var/conf/mail",
        "/var/conf/tmp", "/var/mail", "/var/bin", "/var/lib", "/var/apps", "/var/www", "/var/lua/lib", "/var/inbox",
        "/var/tmp",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        fs_stat_t fi;
        CHECK(fs_stat(&FS_SYSTEM, dirs[i], &fi) == FS_OK && fi.kind == FS_KIND_DIR);
    }
    // The apps of several files (run-by-name.md §7): root's, open to read, as /var/bin; a user's
    // own are in ~/apps, which nothing makes.
    fs_stat_t apps;
    CHECK(fs_stat(&FS_SYSTEM, "/var/apps", &apps) == FS_OK);
    CHECK(apps.uid == 0 && apps.gid == 0 && (apps.mode & 07777u) == 0755);
    // The gate of Lua's (groups.md §5.2): an empty regular file, root's, open.
    fs_stat_t gate;
    CHECK(fs_stat(&FS_SYSTEM, "/sys/bin/lua", &gate) == FS_OK && gate.kind == FS_KIND_FILE);
    CHECK(gate.uid == 0 && gate.gid == 0 && (gate.mode & 07777u) == 0755 && gate.size == 0);
    // Root narrows it; the layout made again leaves it so.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/sys/bin/lua", 0700), FS_OK);
    CHECK(stage_make_layout(&FS_SYSTEM, NULL, 0) == FS_OK);
    CHECK(fs_stat(&FS_SYSTEM, "/sys/bin/lua", &gate) == FS_OK && (gate.mode & 07777u) == 0700);
    // Mail's state is per user now (permissions.md §9): the layout makes no /var/mail/_state.
    fs_stat_t gone;
    CHECK(fs_stat(&FS_SYSTEM, "/var/mail/_state", &gone) != FS_OK);
    CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), 0);   // empty staging directories: nothing
}

#ifdef SOS_EXT4_TWIN_TEST
// --- power cuts: the ext4 twin's alone ----------------------------------------------------------
//
// With grouping off a cut can fall between any two of the commit's calls. In the default mode
// the clock here never moves, so a group ends only at a sync or a call that doesn't join one
// (the replace): the cuts then fall before and after the group the stage's file was written in.

static fs_ext4_group_t group_was;

static void grouping(bool off) {
    group_was = fs_ext4_group_get();
    if (off)
        fs_ext4_group_set(&(fs_ext4_group_t){ FS_EXT4_GROUP_OFF, group_was.kb, group_was.ms,
                                              group_was.blocks });
}

// After a cut: a whole sweep, then the judgement. The target is the whole new file (`done`: the
// commit's writes all made) or, if not done, the whole old one or none for a new file; the
// staging directory empty; a second sweep changes nothing.
static bool settled(bool replace, bool done, const char *what, unsigned c, int k) {
    said[0] = '\0';
    stage_sweep(&FS_SYSTEM, say, NULL);
    int got = which(TARGET);
    bool whole = got == 2 || (!done && got == (replace ? 1 : 0));
    unsigned in_tmp = entries("/sys/tmp");
    unsigned again = stage_sweep(&FS_SYSTEM, NULL, NULL);
    int got_again = which(TARGET);
    // The old file a replace displaced: in the removal directory at most, and gone once
    // fs_background() has run, as SOS runs it after a mount.
    unsigned queued = fs_mem_ext4_removing();
    for (bool more = true; more;)
        CHECK_EQ(fs_background(&more), FS_OK);
    unsigned queued_after = fs_mem_ext4_removing();
    if (whole && !in_tmp && !again && got_again == got && !said[0] && queued <= 1 &&
        !queued_after)
        return true;
    printf("  %s, commit cut after write %u, sweep cut after %d: target %d (then %d), %u in "
           "/sys/tmp, %u removed by a second sweep, %u then %u in the removal directory; "
           "said:\n%s", what, c, k, got, got_again, in_tmp, again, queued, queued_after, said);
    return false;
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
static void every_cut(bool replace, bool off, const char *what) {
    grouping(off);
    unsigned total = recorded_commit(replace);
    CHECK(total > 1);
    unsigned unsound = 0, wrong = 0, sweep_cuts = 0;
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
            wrong += !settled(replace, c == total, what, c, (int)k);
            sweep_cuts += k < n;
        }
    }
    printf("  %s: %u writes in the commit, a cut after each; %u sweeps cut too\n", what, total,
           sweep_cuts);
    CHECK_EQ(unsound, 0u);
    CHECK_EQ(wrong, 0u);
    fs_ext4_group_set(&group_was);
}

TEST(replace_survives_a_cut_anywhere) {
    every_cut(true, true, "replace");
    every_cut(true, false, "replace, grouped");
}
TEST(new_file_survives_a_cut_anywhere) {
    every_cut(false, true, "new file");
    every_cut(false, false, "new file, grouped");
}

// A cut while .new is still being written (step 1), after every write of the stage's open, its
// file's bytes and their sync: the sweep only removes it.
TEST(cut_while_staging_leaves_the_old_file) {
    grouping(true);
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
        stage_sweep(&FS_SYSTEM, NULL, NULL);
        int got = which(TARGET);
        unsigned in_tmp = entries("/sys/tmp");
        if ((got != 1 || in_tmp) && wrong++ < 3)
            printf("  staging cut after write %u: target %d, %u in /sys/tmp\n", k, got, in_tmp);
    }
    printf("  staging: %u writes, a cut after each\n", n);
    CHECK_EQ(unsound, 0u);
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(stub_holders, 0);
    fs_ext4_group_set(&group_was);
}

// An old image's leftovers, with the sweep that clears them cut after every write: each cut image
// sound, and after a whole sweep the staging directories empty, the targets as they were.
TEST(an_old_images_leftovers_survive_a_cut_sweep) {
    grouping(true);
    for (int there = 0; there < 2; there++) {
        put_old_image(there);
        fs_mem_ext4_record();
        CHECK_EQ(stage_sweep(&FS_SYSTEM, NULL, NULL), OLD_IMAGE_FILES);
        CHECK_EQ(fs_sync_all(), FS_OK);
        unsigned n = fs_mem_ext4_recorded();
        CHECK(n > 0);
        unsigned unsound = 0, wrong = 0;
        for (unsigned k = 0; k <= n; k++) {
            fs_mem_ext4_cut(k);
            if (!fs_mem_ext4_sound() && unsound++ < 3)
                printf("  old image, sweep cut after write %u: e2fsck finds damage\n", k);
            if (!targets_as_they_were(there) && wrong++ < 3)
                printf("  old image, sweep cut after write %u: a target changed\n", k);
            stage_sweep(&FS_SYSTEM, NULL, NULL);
            if ((staged_left() || !targets_as_they_were(there)) && wrong++ < 3)
                printf("  old image, sweep cut after write %u: %u left\n", k, staged_left());
        }
        printf("  old image%s: %u writes in its sweep, a cut after each\n",
               there ? "" : " (target absent)", n);
        CHECK_EQ(unsound, 0u);
        CHECK_EQ(wrong, 0u);
    }
    fs_ext4_group_set(&group_was);
}

static void run_cuts(void) {
    RUN(cut_while_staging_leaves_the_old_file);
    RUN(replace_survives_a_cut_anywhere);
    RUN(new_file_survives_a_cut_anywhere);
    RUN(an_old_images_leftovers_survive_a_cut_sweep);
}
#else
static void run_cuts(void) {
}
#endif

TEST_MAIN(
    RUN(tree_mapping);
    RUN(a_stage_holds_the_files_while_open);
    RUN(a_stage_works_as_its_cred);
    RUN(a_stage_keeps_the_groups_it_was_opened_with);
    RUN(a_staging_directory_that_isnt_the_stagers_own_is_refused);
    RUN(a_commit_takes_a_regular_files_mode_not_a_links);
    RUN(a_card_change_drops_the_stages_hold);
    RUN(layout_made_on_a_new_card);
    RUN(a_commit_is_one_rename);
    RUN(an_old_images_leftovers_are_cleared_not_acted_on);
    RUN(the_sweep_leaves_directories);
    RUN(a_read_error_stops_the_directory);
    RUN(a_refused_remove_waits_for_the_next_mount);
    RUN(a_file_it_may_not_remove_doesnt_hold_the_rest);
    RUN(a_flooded_directory_is_cleared_in_bounds);
    RUN(a_file_in_the_layouts_way);
    RUN(abort_leaves_the_target);
    RUN(commit_new_never_replaces);
    RUN(a_card_change_leaves_the_staged_names_alone);
    RUN(sweep_removes_strays);
    RUN(sweep_is_bounded_per_mount);
    run_cuts();                         // the twin's alone
)
