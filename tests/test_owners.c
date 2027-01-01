// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/owners.c and the layout of src/files/stage.c (docs/design/permissions.md §5, §6),
// through the file layer on its card in memory (src/fs/fs_mem.c), built again over ext4 as its
// twin: the layout's modes after a format, the configuration's id in /sys/owners (missing,
// another's, ours) with the layer's refusal of every ordinary credential on a card that isn't
// adopted, the repair at mount, the users' homes and staging directories, and the sweep per user,
// and `sd adopt` (owners_adopt()) on a card of another configuration.

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "core/cardpaths.h"
#include "core/heaptag.h"
#include "files/owners.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"

#include "test.h"

static const uint8_t OURS[OWNERS_ID_LEN] = { 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef };
static const uint8_t THEIRS[OWNERS_ID_LEN] = { 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10 };

static const fs_cred_t ALICE = { .uid = 1000, .gid = 1000 };
static const fs_cred_t BOB = { .uid = 1001, .gid = 1001 };
static owners_user_t users[] = {
    { 1000, "alice", &ALICE },
    { 1001, "bob", &BOB },
};
#define NUSERS 2u

static char said[8192];

// The next `fail_alloc`th allocation of the code under test fails.
static unsigned fail_alloc;
void *__real_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (fail_alloc && !--fail_alloc)
        return NULL;
    return __real_heap_alloc_in(tag, cls, n);
}

static void say(const char *line, void *arg) {
    (void)arg;
    size_t n = strlen(said);
    snprintf(said + n, sizeof(said) - n, "%s\n", line);
}

static fs_stat_t at(const char *path) {
    fs_stat_t st;
    if (fs_stat(&FS_SYSTEM, path, &st) != FS_OK)
        memset(&st, 0xff, sizeof(st));
    return st;
}

static bool is_dir(const char *path, unsigned mode, unsigned uid) {
    fs_stat_t st = at(path);
    bool ok = st.kind == FS_KIND_DIR && (st.mode & 07777u) == mode && st.uid == uid &&
              st.gid == uid;
    if (!ok)
        fprintf(stderr, "  %s: kind %u mode %04o uid %u gid %u, wanted %04o uid %u\n", path,
                st.kind, st.mode & 07777u, st.uid, st.gid, mode, uid);
    return ok;
}

static bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

// A card as `sd format` leaves it: the layout, and /sys/owners with `id` (NULL: none).
static void formatted(const uint8_t *id) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, NULL, 0), FS_OK);
    if (id)
        CHECK_EQ(owners_write(id), FS_OK);
    said[0] = '\0';
}

// A mount: the card id moves on (nothing recorded of the one before), then owners' part.
static fs_owners_t mount(void) {
    fs_unmount();
    CHECK_EQ(fs_mount(NULL, NULL, NULL), FS_MOUNTED);
    CHECK_EQ(fs_card_owners(), FS_OWNERS_NONE);     // not adopted until owners' part says
    return owners_mount(OURS, users, NUSERS, say, NULL);
}

static unsigned changes(void) {
    return fs_mem_calls(FS_MEM_SET_MODE) + fs_mem_calls(FS_MEM_SET_OWNER) +
           fs_mem_calls(FS_MEM_MKDIR);
}

TEST(the_layout_after_a_format) {
    formatted(OURS);
    size_t n;
    const stage_layout_t *l = stage_layout(&n);
    for (size_t i = 0; i < n; i++)
        if (there(l[i].path) || l[i].made)
            CHECK(is_dir(l[i].path, l[i].mode, 0));
    CHECK(is_dir("/", 0755, 0));
    CHECK(is_dir("/home", 0755, 0));
    CHECK(is_dir("/root", 0700, 0));
    CHECK(is_dir("/sys/log", 0700, 0));
    CHECK(is_dir("/sys/tmp", 0700, 0));
    CHECK(is_dir("/var/conf/tmp", 0700, 0));
    CHECK(is_dir("/var/conf/mail", 0700, 0));
    CHECK(is_dir("/var/inbox", 01777, 0));
    CHECK(is_dir("/var/tmp", 0755, 0));
    CHECK(is_dir("/var/man", 0755, 0));
    CHECK(is_dir("/var/lua/lib", 0755, 0));
    CHECK(is_dir("/var/bin", 0755, 0));
    CHECK(is_dir("/var/lib", 0755, 0));
    CHECK(is_dir("/var/apps", 0755, 0));
    CHECK(is_dir("/var/www", 0755, 0));
#ifdef SOS_EXT4_TWIN_TEST
    CHECK(is_dir("/lost+found", 0700, 0));      // lwext4's format made it 0777
#endif
    fs_stat_t st = at("/sys/owners");
    CHECK(st.kind == FS_KIND_FILE && (st.mode & 0777u) == 0644 && st.uid == 0 && st.size == 17);
    CHECK_EQ(owners_read(OURS), FS_OWNERS_OURS);
    CHECK_EQ(owners_read(THEIRS), FS_OWNERS_OTHER);
    CHECK_EQ(owners_read(NULL), FS_OWNERS_OTHER);
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, NULL, 0), FS_OK);    // again: nothing changes
}

// An ordinary credential on a card that isn't adopted: refused on every path, with the words;
// root and the system as always.
static void refused(const fs_cred_t *who, const char *words) {
    fs_stat_t st;
    fs_file_t f;
    fs_dir_t d;
    CHECK_EQ(fs_stat(who, "/", &st), FS_ACCES);
    CHECK_EQ(fs_stat(who, "/var/inbox", &st), FS_ACCES);
    CHECK_EQ(fs_open(&f, who, "/sys/owners", FS_O_READ), FS_ACCES);
    CHECK_EQ(fs_open(&f, who, "/var/inbox/x", FS_O_WRITE | FS_O_CREATE), FS_ACCES);
    CHECK_EQ(fs_opendir(&d, who, "/"), FS_ACCES);
    CHECK_EQ(fs_mkdir(who, "/mine"), FS_ACCES);
    CHECK_EQ(fs_remove(who, "/var/inbox"), FS_ACCES);
    CHECK_EQ(fs_rename(who, "/var/inbox", "/x", 0), FS_ACCES);
    CHECK_EQ(fs_set_mode(who, "/var/inbox", 0777), FS_ACCES);
    CHECK_EQ(fs_set_times(who, "/var/inbox", fs_time_s(0)), FS_ACCES);
    CHECK(!strcmp(fs_strerror(FS_ACCES), words));
    CHECK(!there("/mine"));
    CHECK_EQ(fs_stat(&FS_ROOT, "/var/inbox", &st), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_ROOT, "/"), FS_OK);
    fs_closedir(&d);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/roots"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/roots"), FS_OK);
}

TEST(a_card_without_the_file_is_root_alone) {
    formatted(NULL);
    CHECK(fs_mem_put("/sys/tmp/left.new", "x", 1) == FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/inbox", 0777), FS_OK);
    unsigned before = changes();
    CHECK_EQ(mount(), FS_OWNERS_NONE);
    CHECK_EQ(changes(), before);                    // no repair, no homes
    CHECK_EQ(fs_card_owners(), FS_OWNERS_NONE);
    CHECK(fs_card_not_adopted());
    CHECK(strstr(said, FS_OWNERS_NONE_WHY) != NULL);
    refused(&ALICE, FS_OWNERS_NONE_WHY);
    refused(&FS_USER, FS_OWNERS_NONE_WHY);          // "nobody": cron's runner, Lua's reads
    // No sweep either.
    CHECK(!there("/home/alice"));
    CHECK(there("/sys/tmp/left.new"));
    CHECK(is_dir("/var/inbox", 0777, 0));
    CHECK_EQ(owners_user_add(&users[0], say, NULL), FS_NOCARD);
    CHECK(!there("/home/alice"));
    // The state is the card's: another mount starts as not adopted until owners look again.
    fs_unmount();
    CHECK_EQ(fs_card_owners(), FS_OWNERS_UNSET);    // none mounted: nothing refused
    CHECK_EQ(fs_mount(NULL, NULL, NULL), FS_MOUNTED);
    CHECK_EQ(fs_card_owners(), FS_OWNERS_NONE);
    CHECK(fs_card_not_adopted());
}

TEST(a_card_of_another_configuration_is_root_alone) {
    formatted(THEIRS);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK(strstr(said, FS_OWNERS_OTHER_WHY) != NULL);
    refused(&BOB, FS_OWNERS_OTHER_WHY);
    CHECK(!there("/home/bob"));
    // A file that isn't an id is another configuration's too.
    CHECK_EQ(fs_mem_put("/sys/owners", "0123456789abcdeX\n", 17), FS_OK);
    CHECK_EQ(owners_read(OURS), FS_OWNERS_OTHER);
    CHECK_EQ(fs_mem_put("/sys/owners", "0123456789abcdef", 16), FS_OK);
    CHECK_EQ(owners_read(OURS), FS_OWNERS_OTHER);
    CHECK_EQ(fs_mem_put("/sys/owners", "0123456789abcdef\n", 17), FS_OK);
    CHECK_EQ(owners_read(OURS), FS_OWNERS_OURS);
}

TEST(our_card_is_everyones) {
    formatted(OURS);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(!fs_card_not_adopted());
    fs_stat_t st;
    CHECK_EQ(fs_stat(&ALICE, "/var/inbox", &st), FS_OK);
    CHECK_EQ(fs_mkdir(&ALICE, "/home/alice/d"), FS_OK);
    CHECK(!strcmp(fs_strerror(FS_ACCES), "permission denied"));
}

// The repair: a wrong mode, a wrong owner and a missing directory put right and said; a second
// mount changes nothing.
TEST(the_repair_at_mount) {
    formatted(OURS);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/tmp", 0777), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/sys/log", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/inbox", 0755), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/var/man"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/var/apps"), FS_OK);        // a card made before it was
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/root"), FS_OK);            // the same
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/var/tmp", 0755, 0));
    CHECK(is_dir("/sys/log", 0700, 0));
    CHECK(is_dir("/var/inbox", 01777, 0));
    CHECK(is_dir("/var/man", 0755, 0));
    CHECK(is_dir("/var/apps", 0755, 0));
    CHECK(is_dir("/root", 0700, 0));
    CHECK(is_dir("/", 0755, 0));
    CHECK(strstr(said, "owners: /root was missing: made, root's, 0700\n") != NULL);
    CHECK(strstr(said, "owners: /var/apps was missing: made, root's, 0755\n") != NULL);
    CHECK(strstr(said, "owners: /var/tmp put right: root's, 0755\n") != NULL);
    CHECK(strstr(said, "owners: /sys/log put right: root's, 0700\n") != NULL);
    CHECK(strstr(said, "owners: /var/man was missing: made, root's, 0755\n") != NULL);
    said[0] = '\0';
    unsigned before = changes();
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK_EQ(changes(), before);
    CHECK(!said[0]);
}

// /var/tmp stays root's at 0755 (permissions.md §5): a user can't make anything in it, only the
// firmware makes /var/tmp/<uid>; a /var/tmp that a mistake left 0777 or a user's own is put right at
// the next mount, and the user's directory in it stays theirs.
TEST(var_tmp_stays_roots_and_the_mount_enforces_it) {
    formatted(OURS);
    CHECK(is_dir("/var/tmp", 0755, 0));
    CHECK_EQ(fs_mkdir(&ALICE, "/var/tmp/alice"), FS_ACCES);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &ALICE, "/var/tmp/x", FS_O_WRITE | FS_O_CREATE), FS_ACCES);
    // Left 0777 and given to alice: a user could make a directory there, and own the whole.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/tmp", 0777), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/tmp", 1000, 1000), FS_OK);
    CHECK_EQ(fs_mkdir(&ALICE, "/var/tmp/alice"), FS_OK);
    CHECK_EQ(fs_remove(&ALICE, "/var/tmp/alice"), FS_OK);
    said[0] = '\0';
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/var/tmp", 0755, 0));
    CHECK(strstr(said, "owners: /var/tmp put right: root's, 0755\n") != NULL);
    CHECK_EQ(fs_mkdir(&ALICE, "/var/tmp/alice"), FS_ACCES);
}

// Mail per user (permissions.md §9): a mount makes every user's /var/mail/<uid>, root's too,
// 0700 and theirs, and removes an empty /var/mail/_state (the old shape's); one with something
// in it stays, for `mail` to refuse.
TEST(mail_directories_at_mount) {
    formatted(OURS);
    CHECK(!there("/var/mail/_state"));                  // the layout makes none
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/_state"), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/var/mail/1000", 0700, 1000));
    CHECK(is_dir("/var/mail/1001", 0700, 1001));
    CHECK(is_dir("/var/mail/0", 0700, 0));
    CHECK(!there("/var/mail/_state"));
    CHECK(strstr(said, "owners: /var/mail/_state was empty: removed\n") != NULL);
    CHECK(strstr(said, "owners: alice's mail directory /var/mail/1000 made\n") != NULL);
    // Put right when the user's, and another's left alone.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/mail/1000", 0755), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/mail/1001", 1007, 1007), FS_OK);
    said[0] = '\0';
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/var/mail/1000", 0700, 1000));
    CHECK(is_dir("/var/mail/1001", 0700, 1007));
    CHECK(strstr(said, "owners: alice's mail directory /var/mail/1000 put right") != NULL);
    CHECK(strstr(said, "owners: bob's mail directory /var/mail/1001 is uid 1007's: left alone") != NULL);
    // Not empty: stays.
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/_state"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/_state/work"), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(there("/var/mail/_state/work"));
}

// Homes and staging directories: made at mount for every user who has none, and at `user add`;
// put right when the user's; another's left alone, said.
TEST(homes_at_mount_and_user_add) {
    formatted(OURS);
    CHECK(!there("/home/alice"));
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/home/alice", 0700, 1000));
    CHECK(is_dir("/home/bob", 0700, 1001));
    CHECK(is_dir("/var/tmp/1000", 0700, 1000));
    CHECK(is_dir("/var/tmp/1001", 0700, 1001));
    CHECK(is_dir("/var/tmp/0", 0700, 0));
    CHECK(!there("/home/root"));
    CHECK(strstr(said, "owners: alice's home /home/alice made\n") != NULL);
    // user add, on the card mounted now
    static const fs_cred_t CAROL = { .uid = 1002, .gid = 1002 };
    owners_user_t carol = { 1002, "carol", &CAROL };
    CHECK_EQ(owners_user_add(&carol, say, NULL), FS_OK);
    CHECK(is_dir("/home/carol", 0700, 1002));
    CHECK(is_dir("/var/tmp/1002", 0700, 1002));
    // alice opened hers; bob's is another uid's (bob removed and added again): left alone
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home/alice", 0755), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/bob", 1007, 1007), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home/bob", 0755), FS_OK);
    said[0] = '\0';
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/home/alice", 0700, 1000));
    CHECK(is_dir("/home/bob", 0755, 1007));
    CHECK(strstr(said, "owners: alice's home /home/alice put right: alice's, 0700\n") != NULL);
    CHECK(strstr(said, "owners: bob's home /home/bob is uid 1007's: left alone") != NULL);
    CHECK(strstr(said, "carol") == NULL);           // no user now: nothing made for her
}

// Staging per user: a user's stage goes into their own directory, made private and theirs; the
// sweep empties each, as its user, and one whose number is no user now as the system.
TEST(staging_per_user_and_its_sweep) {
    formatted(OURS);
    char dir[STAGE_DIR_MAX];
    CHECK(stage_dir_for(&ALICE, "/var/mail/a/cur/1", dir, sizeof(dir)));
    CHECK(!strcmp(dir, "/var/tmp/1000"));
    CHECK(stage_dir_for(&FS_ROOT, "/var/lua/lib/m.lua", dir, sizeof(dir)));
    CHECK(!strcmp(dir, "/var/tmp/0"));
    CHECK(stage_dir_for(&FS_SYSTEM, "/var/mail/x", dir, sizeof(dir)));
    CHECK(!strcmp(dir, "/var/tmp/0"));
    CHECK(stage_dir_for(&ALICE, "/sys/man/ls.txt", dir, sizeof(dir)));
    CHECK(!strcmp(dir, "/sys/tmp"));
    CHECK(!stage_dir_for(&ALICE, "/home/alice/x", NULL, 0));
    stage_t st;
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/mail/1000"), FS_OK);                // hers, as the mail's are
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/mail/1000", 1000, 1000), FS_OK);
    CHECK_EQ(stage_open(&st, &ALICE, "/var/mail/1000/state"), FS_OK);
    CHECK(!strcmp(st.tmp, "/var/tmp/1000"));
    CHECK(is_dir("/var/tmp/1000", 0700, 1000));     // made by the stage, before any mount
    size_t w;
    CHECK(fs_write(&st.f, "x", 1, &w) == FS_OK && w == 1);
    CHECK_EQ(stage_commit(&st), FS_OK);
    CHECK_EQ(at("/var/mail/1000/state").uid, 1000);
    // What cuts left: alice's, root's, a number that is no user now, and bob's, whose record
    // this boot has none (his directory waits: never swept as anyone else).
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK_EQ(fs_mem_put("/var/tmp/1000/00000001.new", "a", 1), FS_OK);
    CHECK_EQ(fs_mem_put("/var/tmp/0/00000002.new", "r", 1), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/tmp/4242"), FS_OK);
    CHECK_EQ(fs_mem_put("/var/tmp/4242/00000003.new", "g", 1), FS_OK);
    CHECK_EQ(fs_mem_put("/var/tmp/1001/00000004.new", "b", 1), FS_OK);
    CHECK_EQ(fs_mem_put("/var/tmp/notes", "n", 1), FS_OK);   // an old image's, at the top
    users[1].cred = NULL;
    said[0] = '\0';
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    users[1].cred = &BOB;
    CHECK(!there("/var/tmp/1000/00000001.new"));
    CHECK(!there("/var/tmp/0/00000002.new"));
    CHECK(!there("/var/tmp/4242/00000003.new"));
    CHECK(there("/var/tmp/1001/00000004.new"));
    CHECK(!there("/var/tmp/notes"));
    CHECK(strstr(said, "owners: /var/tmp/4242, of no user now, emptied of 1 file\n") != NULL);
    CHECK(strstr(said, "owners: /var/tmp/1001 not swept: bob has no credential record") != NULL);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(!there("/var/tmp/1001/00000004.new"));
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
}

// --- sd adopt ---------------------------------------------------------------------------------

static unsigned cron_asked;
static unsigned cron_has = 3;
static unsigned cron_users_has = 2;     // entries of users' that cron removes
static const char *cron_why;

static const char *cron_off(unsigned *count, unsigned *removed) {
    cron_asked++;
    *count = cron_why ? 0 : cron_has;
    *removed = cron_why ? 0 : cron_users_has;
    return cron_why;
}

// A directory of the card of another configuration: made as the system, then given to `uid`.
static void old_dir(const char *path, unsigned uid, unsigned mode) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, (uint16_t)uid, (uint16_t)uid), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, mode), FS_OK);
}

static void old_file(const char *path, unsigned uid) {
    CHECK_EQ(fs_mem_put(path, "old", 3), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, (uint16_t)uid, (uint16_t)uid), FS_OK);
}

// A card of the configuration before: alice (1000) kept her name and number; dave was 1001, whom
// bob (1001, new here) now shares a number with; erin (1002) and bob's own old home (1005) are no
// user's here; and what each left in a staging directory and at the top.
static void former_card(void) {
    formatted(THEIRS);
    old_dir("/home/alice", 1000, 0700);
    old_dir("/home/dave", 1001, 0700);
    old_dir("/home/erin", 1002, 0750);
    old_dir("/home/bob", 1005, 0700);
    old_file("/home/dave/secret", 1001);
    old_dir("/home/dave/sub", 1001, 0755);
    old_file("/home/dave/sub/deeper", 1001);
    old_file("/home/alice/notes", 1000);
    old_dir("/var/tmp/1000", 1000, 0700);
    old_file("/var/tmp/1000/x.new", 1000);
    old_dir("/var/tmp/1001", 1001, 0700);
    old_file("/var/tmp/1001/y.new", 1001);
    old_file("/var/tmp/1001/another", 2000);        // not its user's: still goes
    old_dir("/var/tmp/4242", 4242, 0700);
    old_file("/var/tmp/4242/z.new", 4242);
    old_dir("/scratch", 1000, 0755);                // loose at the top of the card
    old_file("/loose.txt", 1002);
    cron_asked = 0;
    cron_has = 3;
    cron_why = NULL;
    said[0] = '\0';
}

TEST(adopt_gives_the_other_homes_to_root_and_keeps_the_matching_one) {
    former_card();
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    // alice's name and number: hers. bob's number is dave's: dave's goes to root. erin has no
    // user. /home/bob has bob's name and another number.
    CHECK(is_dir("/home/alice", 0700, 1000));
    CHECK(is_dir("/home/dave", 0700, 0));
    CHECK(is_dir("/home/erin", 0700, 0));
    CHECK(is_dir("/home/bob", 0700, 0));
    CHECK_EQ(rep.homes_kept, 1);
    CHECK_EQ(rep.homes_taken, 3);
    // Not walked: what is inside keeps its old numbers (and its modes).
    CHECK_EQ(at("/home/dave/secret").uid, 1001);
    CHECK_EQ(at("/home/dave/sub").uid, 1001);
    CHECK_EQ(at("/home/dave/sub/deeper").uid, 1001);
    CHECK_EQ(at("/home/alice/notes").uid, 1000);
    // The card is this configuration's now, and bob can't reach dave's home.
    CHECK_EQ(fs_card_owners(), FS_OWNERS_OURS);
    CHECK_EQ(owners_read(OURS), FS_OWNERS_OURS);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&BOB, "/home/dave/secret", &st), FS_ACCES);   // root's 0700 home: shut
    CHECK(strstr(said, "adopt: /home/alice kept: alice's, uid 1000\n") != NULL);
    CHECK(strstr(said, "adopt: /home/dave given to root, 0700 (was uid 1001's)") != NULL);
    CHECK(strstr(said, "adopt: /home/erin given to root, 0700 (was uid 1002's)") != NULL);
    CHECK(strstr(said, "adopt: /home/bob given to root, 0700 (was uid 1005's)") != NULL);
    // The mount's part ran: bob's home name is taken (left alone, said), his staging made.
    CHECK(strstr(said, "owners: bob's home /home/bob is uid 0's: left alone") != NULL);
    CHECK(is_dir("/var/tmp/1001", 0700, 1001));
}

// The mail directories of a card of another configuration go the way of the homes (§6): kept if
// the uid is a user here whose home was kept, else given to root, 0700, not walked. What is no
// uid's directory is given to root. The accounts' files in /var/conf/mail are root's already.
TEST(adopt_goes_the_way_of_the_homes_for_the_mail_directories) {
    former_card();
    old_dir("/var/mail/1000", 1000, 0700);               // alice kept her number and her home
    old_dir("/var/mail/1001", 1001, 0700);               // dave's number, bob's now: no
    old_dir("/var/mail/1002", 1002, 0700);               // erin: no user here
    old_dir("/var/mail/1005", 1005, 0700);               // bob's old number: not his home's
    old_dir("/var/mail/0", 0, 0700);                     // root's
    old_dir("/var/mail/_state", 1000, 0755);             // the old shape's, alice's: not a uid's
    old_file("/var/mail/_state/x", 1000);                // (an empty one is removed at mount)
    old_dir("/var/mail/work", 1001, 0755);               // an old Maildir
    old_file("/var/mail/stray", 1000);
    old_dir("/var/mail/1000/work", 1000, 0700);
    old_file("/var/mail/1000/work/note", 1000);
    old_file("/var/mail/1001/theirs", 1001);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf/mail/1000"), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/conf/mail/1000", 0700), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(rep.mail_kept, 1);
    CHECK_EQ(rep.mail_taken, 3);
    CHECK(is_dir("/var/mail/1000", 0700, 1000));
    CHECK(is_dir("/var/mail/1001", 0700, 0));
    CHECK(is_dir("/var/mail/1002", 0700, 0));
    CHECK(is_dir("/var/mail/1005", 0700, 0));
    CHECK(is_dir("/var/mail/0", 0700, 0));
    CHECK_EQ(at("/var/mail/_state").uid, 0);
    CHECK_EQ(at("/var/mail/work").uid, 0);
    CHECK_EQ(at("/var/mail/stray").uid, 0);
    // Not walked: what is inside keeps its old numbers.
    CHECK_EQ(at("/var/mail/1000/work").uid, 1000);
    CHECK_EQ(at("/var/mail/1001/theirs").uid, 1001);
    CHECK_EQ(at("/var/conf/mail/1000").uid, 0);
    CHECK(strstr(said, "adopt: /var/mail/1000 kept: uid 1000's\n") != NULL);
    CHECK(strstr(said, "adopt: /var/mail/1001 given to root, 0700 (was uid 1001's)") != NULL);
    CHECK(strstr(said, "adopt: /var/mail/1002 given to root, 0700 (was uid 1002's)") != NULL);
    CHECK(strstr(said, "adopt: /var/mail/stray is no user's mail directory: given to root") != NULL);
    // The mount's part then ran: bob's own /var/mail/1001 is root's (left alone, said).
    CHECK(strstr(said, "owners: bob's mail directory /var/mail/1001 is uid 0's: left alone") != NULL);
    CHECK_EQ(fs_card_owners(), FS_OWNERS_OURS);
}

TEST(adopt_switches_off_the_schedule_and_empties_the_staging_directories) {
    former_card();
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(cron_asked, 1);
    CHECK_EQ(rep.entries_off, 3);
    CHECK_EQ(rep.entries_removed, 2);
    CHECK(strstr(said, "adopt: 3 scheduled entries switched off") != NULL);
    CHECK(strstr(said, "adopt: 2 scheduled entries of users removed") != NULL);
    // Emptied by the adopt itself, whoever's the files were.
    CHECK(!there("/var/tmp/1000/x.new"));
    CHECK(!there("/var/tmp/1001/y.new"));
    CHECK(!there("/var/tmp/1001/another"));
    CHECK(!there("/var/tmp/4242/z.new"));
    CHECK_EQ(rep.files_removed, 4);
    CHECK(strstr(said, "adopt: /var/tmp/1001 emptied of 2 entries\n") != NULL);
    // The top of the card that isn't root's is named, and left.
    CHECK_EQ(rep.loose, 2);
    CHECK(strstr(said, "adopt: /scratch is uid 1000's, left") != NULL);
    CHECK(strstr(said, "adopt: /loose.txt is uid 1002's, left") != NULL);
    CHECK_EQ(at("/scratch").uid, 1000);
    CHECK(strstr(said, "adopt: done: 1 home kept, 3 given to root (and 0 other entries of /home), "
                       "3 scheduled entries off") != NULL);
}

// The boot would run the card's boot script as root, and a card written elsewhere can have it as root's: switched off. The
// boot of an unmarked one is in test_script_requests.c.
TEST(adopt_switches_off_the_boot_script) {
    static const struct { const uint16_t mode, then; } t[] = {{0755, 0644}, {0700, 0600}, {0010, 0}, {0644, 0644}};
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        const bool was_on = t[i].mode != t[i].then;
        former_card();
        old_file("/var/lua/autorun.lua", 0);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/lua/autorun.lua", t[i].mode), FS_OK);
        CHECK_EQ(mount(), FS_OWNERS_OTHER);
        owners_adopt_report_t rep;
        said[0] = '\0';
        CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep), OWNERS_ADOPT_DONE);
        CHECK_EQ(at("/var/lua/autorun.lua").mode & 07777, t[i].then);
        CHECK_EQ(rep.boot_off, was_on);
        CHECK(!!strstr(said, "adopt: /var/lua/autorun.lua switched off") == was_on);
    }
    // It can't be: then the card isn't adopted. No homes here: this is the first mode set.
    formatted(THEIRS);
    old_file("/var/lua/autorun.lua", 0);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/lua/autorun.lua", 0755), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL), OWNERS_ADOPT_FAILED);
    fs_mem_fail(FS_MEM_SET_MODE, 0, FS_OK);
    CHECK(fs_card_not_adopted() && strstr(said, "autorun.lua can't be switched off: "));
    former_card();                                  // none there
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep), OWNERS_ADOPT_DONE);
    CHECK(!rep.boot_off && !there("/var/lua/autorun.lua"));
}

// The id is written last: a step that fails leaves the card not adopted, and a second run works.
static bool is_empty(const char *dir) {
    fs_dir_t d;
    fs_stat_t st;
    bool empty = fs_opendir(&d, &FS_SYSTEM, dir) == FS_OK && fs_readdir(&d, &st) == FS_OK &&
                 !st.name[0];
    fs_closedir(&d);
    return empty;
}

// A staging directory is emptied whole: more than the sweep's 16 files, a directory in it with
// files in it, and the same two levels down. The directory itself stays.
TEST(adopt_empties_a_staging_directory_whole) {
    former_card();
    char path[64];
    for (int i = 0; i < 40; i++) {
        snprintf(path, sizeof(path), "/var/tmp/1000/f%d.new", i);
        old_file(path, 1000);
    }
    old_dir("/var/tmp/1000/sub", 1000, 0700);
    old_dir("/var/tmp/1000/sub/deeper", 2000, 0700);
    old_dir("/var/tmp/1000/sub/empty", 1000, 0700);
    for (int i = 0; i < 20; i++) {
        snprintf(path, sizeof(path), "/var/tmp/1000/sub/deeper/g%d", i);
        old_file(path, 2000);
    }
    old_file("/var/tmp/1000/sub/h", 1000);
    old_dir("/var/tmp/4242/d", 4242, 0700);
    old_file("/var/tmp/4242/d/e", 4242);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK(is_empty("/var/tmp/1000"));
    CHECK(is_empty("/var/tmp/4242"));
    CHECK(is_dir("/var/tmp/1000", 0700, 1000));
    CHECK(!there("/var/tmp/1000/sub"));
    CHECK(!there("/var/tmp/4242/d/e"));
    // 40 files, 3 directories and 21 files below them, 4 of the card's own, 2 of 4242's, and
    // 1001's two: every entry is counted.
    CHECK(rep.files_removed >= 40 + 3 + 21 + 1 + 2);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
}

// An entry of /home that isn't a directory has its old owner's number, which a user here may
// hold: given to root, and counted.
TEST(adopt_gives_the_files_in_home_to_root) {
    former_card();
    old_file("/home/stray.txt", 1000);
    old_file("/home/rootsown", 0);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(at("/home/stray.txt").uid, 0);
    CHECK_EQ(at("/home/stray.txt").kind, FS_KIND_FILE);
    CHECK_EQ(rep.home_files_taken, 1);
    CHECK_EQ(rep.homes_taken, 3);
    CHECK(strstr(said, "adopt: /home/stray.txt is not a directory: given to root (was uid 1000's)") !=
          NULL);
}

TEST(adopt_writes_the_id_last) {
    former_card();
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    cron_why = "the table can't be read";
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_FAILED);
    CHECK(strstr(said, "adopt: the scheduled entries can't be switched off: the table can't") != NULL);
    CHECK_EQ(owners_read(OURS), FS_OWNERS_OTHER);
    CHECK_EQ(fs_card_owners(), FS_OWNERS_OTHER);
    refused(&ALICE, FS_OWNERS_OTHER_WHY);
    CHECK(there("/var/tmp/1001") && there("/var/tmp/1001/y.new"));  // staging waits for the rest
    // Again, the table readable: the homes already given are looked at once more and stay root's.
    cron_why = NULL;
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(rep.homes_kept, 1);
    CHECK_EQ(rep.homes_taken, 3);
    CHECK(is_dir("/home/dave", 0700, 0));
    CHECK_EQ(fs_card_owners(), FS_OWNERS_OURS);
    // And once the card is ours there is nothing to adopt.
    said[0] = '\0';
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_ALREADY);
    CHECK(strstr(said, "already") != NULL);
}

TEST(adopt_refuses_a_card_without_the_file) {
    formatted(NULL);
    old_dir("/home/alice", 1000, 0700);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/inbox", 0777), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_NONE);
    unsigned before = changes();
    cron_asked = 0;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_NO_FILE);
    CHECK(strstr(said, "copies off and runs 'sd format'") != NULL);
    CHECK_EQ(changes(), before);
    CHECK_EQ(cron_asked, 0);
    CHECK_EQ(fs_card_owners(), FS_OWNERS_NONE);
    CHECK(!there("/sys/owners"));
    CHECK(is_dir("/home/alice", 0700, 1000));
}

TEST(adopt_is_root_alone) {
    former_card();
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    unsigned before = changes();
    for (const fs_cred_t *who = &ALICE; who; who = who == &ALICE ? &FS_USER : NULL) {
        CHECK_EQ(owners_adopt(who, OURS, users, NUSERS, cron_off, say, NULL, NULL),
                 OWNERS_ADOPT_NOT_ROOT);
        CHECK_EQ(changes(), before);
        CHECK_EQ(cron_asked, 0);
        CHECK_EQ(fs_card_owners(), FS_OWNERS_OTHER);
        CHECK(is_dir("/home/dave", 0700, 1001));
    }
    CHECK(strstr(said, "adopt: root's alone") != NULL);
    // The system's credential does it (the firmware); this board with no id can't.
    CHECK_EQ(owners_adopt(&FS_SYSTEM, NULL, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_FAILED);
    CHECK_EQ(changes(), before);
}

// A read that fails at mount says nothing about whose the card is: root's alone until it is mounted
// again, and `sd adopt` changes nothing.
TEST(an_owners_file_that_cant_be_read_is_not_another_configurations) {
    formatted(OURS);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK_EQ(owners_unread(), FS_OK);
    said[0] = '\0';
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK_EQ(owners_unread(), FS_IO);
    CHECK_EQ(fs_card_owners(), FS_OWNERS_OTHER);
    CHECK(strstr(said, "owners: /sys/owners can't be read (") != NULL);
    CHECK(strstr(said, "'sd unmount', 'sd mount'") != NULL);
    CHECK(strstr(said, "else 'sd adopt lost'") != NULL);
    // `sd adopt`: the file reads as ours again, or not at all. Nothing is changed either way.
    unsigned before = changes(), asked = cron_asked;
    said[0] = '\0';
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_ALREADY);
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_FAILED);
    CHECK(strstr(said, "nothing was changed") != NULL);
    CHECK(strstr(said, "'sd adopt lost' takes the card without it\n") != NULL);    // not cut
    CHECK_EQ(changes(), before);
    CHECK_EQ(cron_asked, asked);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK_EQ(owners_unread(), FS_OK);
}

// `sd adopt` changes nothing when the file is gone since the mount or can't be read, and names
// `sd adopt lost`, which takes just those cards.
TEST(a_card_whose_owners_file_is_lost_is_taken_only_by_name) {
    // A card with a file that reads as another's: `sd adopt`'s, not `lost`'s.
    formatted(THEIRS);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    unsigned before = changes();
    said[0] = '\0';
    CHECK_EQ(owners_adopt_lost_show(&FS_ROOT, OURS, say, NULL), OWNERS_ADOPT_FAILED);
    CHECK_EQ(owners_adopt_lost(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_FAILED);
    CHECK(strstr(said, "'sd adopt' takes this card") != NULL);
    CHECK_EQ(changes(), before);
    // Gone since the mount.
    CHECK_EQ(fs_remove(&FS_SYSTEM, CARD_OWNERS), FS_OK);
    before = changes();
    said[0] = '\0';
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_NO_FILE);
    CHECK(strstr(said, "gone since the mount") != NULL && strstr(said, "'sd adopt lost'") != NULL);
    CHECK_EQ(changes(), before);
    said[0] = '\0';
    CHECK_EQ(owners_adopt_lost_show(&FS_ROOT, OURS, say, NULL), OWNERS_ADOPT_DONE);
    CHECK(strstr(said, "adopt: uid 0's /home/") != NULL);
    CHECK_EQ(changes(), before);
    CHECK_EQ(owners_adopt_lost(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    // A card the mount found no file on: neither takes it.
    formatted(THEIRS);
    CHECK_EQ(fs_remove(&FS_SYSTEM, CARD_OWNERS), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_NONE);
    before = changes();
    CHECK_EQ(owners_adopt_lost(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_NO_FILE);
    CHECK_EQ(changes(), before);
}

// A name on a foreign card may hold any byte but '/' and NUL. What is said of it has no control
// character, raw or as UTF-8, and none that is invisible or turns the text, to forge or hide a line before the question.
TEST(a_name_is_said_without_its_control_characters) {
    static const char *const names[] = { "a\nb", "c\x1b[2J", "d\x9b" "1m", "e\xc2\x9b" "1m",
                                         "f\x7f", "g\xc3\xa9", "h\xe2\x80\xae" "i" };
    static const char *const said_as[] = { "a b", "c.[2J", "d.1m", "e.1m", "f.", "g\xc3\xa9", "h.i" };
    formatted(THEIRS);
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char path[64];
        snprintf(path, sizeof(path), "/home/%s", names[i]);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
        snprintf(path, sizeof(path), "/%s", names[i]);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, 1000, 1000), FS_OK);
    }
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK_EQ(fs_remove(&FS_SYSTEM, CARD_OWNERS), FS_OK);
    for (int adopting = 0; adopting < 2; adopting++) {
        said[0] = '\0';
        if (adopting)
            CHECK_EQ(owners_adopt_lost(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
                     OWNERS_ADOPT_DONE);
        else
            CHECK_EQ(owners_adopt_lost_show(&FS_ROOT, OURS, say, NULL), OWNERS_ADOPT_DONE);
        for (unsigned i = 0; i < sizeof(said_as) / sizeof(said_as[0]); i++) {
            char want[64];
            snprintf(want, sizeof(want), "/home/%s", said_as[i]);
            CHECK(strstr(said, want) != NULL);
        }
        CHECK(strstr(said, "a\nb") == NULL);
        CHECK(!strpbrk(said, "\x1b\x7f\x9b") && !strstr(said, "\xe2\x80\xae"));
    }
}

// A card with no file, unread at the mount for a passing reason: neither takes it, then or later.
TEST(a_card_without_the_file_is_not_taken_for_one_unread_mount) {
    formatted(THEIRS);
    CHECK_EQ(fs_remove(&FS_SYSTEM, CARD_OWNERS), FS_OK);
    fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK_EQ(owners_unread(), FS_IO);
    unsigned before = changes();
    said[0] = '\0';
    CHECK_EQ(owners_adopt_lost_show(&FS_ROOT, OURS, say, NULL), OWNERS_ADOPT_FAILED);
    CHECK_EQ(owners_adopt_lost(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_FAILED);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_FAILED);
    CHECK(strstr(said, "'sd unmount', 'sd mount'") != NULL);
    CHECK_EQ(changes(), before);
    CHECK_EQ(mount(), FS_OWNERS_NONE);
}

// No memory and a failed open leave the file unread too. No memory takes no card, by either name.
TEST(no_memory_or_a_failed_open_of_the_owners_file) {
    for (int oom = 0; oom < 2; oom++) {
        formatted(THEIRS);
        if (oom)
            fail_alloc = 1;
        else
            fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);
        said[0] = '\0';
        CHECK_EQ(mount(), FS_OWNERS_OTHER);
        CHECK_EQ(owners_unread(), oom ? FS_NOMEM : FS_IO);
        CHECK(strstr(said, "/sys/owners can't be read (") != NULL);
        unsigned before = changes(), asked = cron_asked;
        if (oom)
            fail_alloc = 1;
        else
            fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);
        said[0] = '\0';
        CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
                 OWNERS_ADOPT_FAILED);
        CHECK(strstr(said, "nothing was changed") != NULL);
        CHECK_EQ(changes(), before);
        CHECK_EQ(cron_asked, asked);
        if (oom) {
            fail_alloc = 1;
            CHECK_EQ(owners_adopt_lost(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
                     OWNERS_ADOPT_FAILED);
            CHECK_EQ(changes(), before);
        } else {
            fs_mem_fail(FS_MEM_OPEN, 1, FS_IO);
            CHECK_EQ(owners_adopt_lost(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
                     OWNERS_ADOPT_DONE);
        }
        fs_mem_fail(FS_MEM_OPEN, 0, FS_OK);
    }
}

// A failure while a user's directory is made leaves none, so the next try makes it whole.
TEST(a_users_directory_is_the_users_or_not_there) {
    static const fs_cred_t CAROL = { .uid = 1002, .gid = 1002 };
    static const fs_mem_op_t ops[] = { FS_MEM_MKDIR, FS_MEM_SET_OWNER, FS_MEM_RENAME };
    owners_user_t carol = { 1002, "carol", &CAROL };
    for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        formatted(OURS);
        CHECK_EQ(mount(), FS_OWNERS_OURS);
        fs_mem_fail(ops[i], 1, FS_IO);
        CHECK_EQ(owners_user_add(&carol, say, NULL), FS_IO);
        fs_mem_fail(ops[i], 0, FS_OK);
        CHECK(!there("/home/carol"));
        CHECK(!there("/var/conf/tmp/new-dir"));
        CHECK_EQ(owners_user_add(&carol, say, NULL), FS_OK);
        CHECK(is_dir("/home/carol", 0700, 1002));
        CHECK(is_dir("/var/mail/1002", 0700, 1002));
        CHECK(is_dir("/var/tmp/1002", 0700, 1002));
    }
    // One left by a reset is in no one's way.
    formatted(OURS);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf/tmp/new-dir"), FS_OK);
    CHECK_EQ(owners_user_add(&carol, say, NULL), FS_OK);
    CHECK(is_dir("/home/carol", 0700, 1002));
    CHECK(!there("/var/conf/tmp/new-dir"));
    // One that root made, empty and root's alone, stays root's.
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/home/carol"), FS_OK);
    CHECK_EQ(fs_mkdir_flags(&FS_ROOT, "/home/carol", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(owners_user_add(&carol, say, NULL), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/home/carol", 0700, 0));
}

// --- the runtimes' gates (docs/design/groups.md §5) -----------------------------------------------

#define GATE "/sys/bin/lua"

// A member of group 2000 (alice, who joined it), and the same user after `group leave`.
static fs_cred_t member = { .uid = 1000, .gid = 1000, .ngroups = 1, .groups = { 2000 } };

// The gate as it is: a regular file, owner uid:gid, `mode`.
static bool gate_is(unsigned uid, unsigned gid, unsigned mode) {
    fs_stat_t st = at(GATE);
    bool ok = st.kind == FS_KIND_FILE && (st.mode & 07777u) == mode && st.uid == uid &&
              st.gid == gid && st.size == 0;
    if (!ok)
        fprintf(stderr, "  %s: kind %u mode %04o uid %u gid %u size %u, wanted %04o %u:%u\n", GATE,
                st.kind, st.mode & 07777u, st.uid, st.gid, (unsigned)st.size, mode, uid, gid);
    return ok;
}

static bool may_start(const fs_cred_t *who) {
    return stage_gate_allows(who, stage_gate_find("lua"), NULL);
}

// A format makes /sys/bin and the gate, root's, Lua's open (decision 4); a second format leaves a
// gate that root narrowed as it is.
TEST(the_layout_makes_the_gate) {
    formatted(OURS);
    CHECK(is_dir("/sys/bin", 0755, 0));
    CHECK(gate_is(0, 0, 0755));
    size_t n;
    const stage_gate_t *g = stage_gates(&n);
    CHECK_EQ(n, 3);
    // A program compiled from C: closed to all but root until root opens it (native.md §12.4).
    CHECK(!strcmp(g[1].name, "native") && !strcmp(g[1].path, "/sys/bin/native") && g[1].mode == 0700);
    CHECK(!strcmp(g[2].name, "python") && !strcmp(g[2].path, "/sys/bin/python") && g[2].mode == 0700);
    CHECK(!stage_gate_allows(&ALICE, &g[2], NULL) && stage_gate_allows(&FS_ROOT, &g[2], NULL));
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(may_start(&ALICE));                           // Lua: so the card is one gates are read from
    CHECK(!stage_gate_allows(&ALICE, &g[1], NULL) && !stage_gate_allows(&FS_USER, &g[1], NULL));
    CHECK(stage_gate_allows(&FS_ROOT, &g[1], NULL));
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/sys/bin/native", 0755), FS_OK);
    CHECK(stage_gate_allows(&ALICE, &g[1], NULL));
    CHECK(!strcmp(g[0].name, "lua") && !strcmp(g[0].path, GATE) && g[0].mode == 0755);
    CHECK(stage_gate_find("lua") == &g[0]);
    CHECK(stage_gate_find("wasm") == NULL && stage_gate_find(NULL) == NULL);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 0, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0750), FS_OK);
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, NULL, 0), FS_OK);
    CHECK(gate_is(0, 2000, 0750));
}

// A file where the gate goes (a directory) fails the format, with the gate's path.
TEST(a_directory_in_the_gates_way_fails_the_layout) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/bin"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, GATE), FS_OK);
    char where[STAGE_WHERE_MAX] = "";
    CHECK_EQ(stage_make_layout(&FS_SYSTEM, where, sizeof(where)), FS_EXIST);
    CHECK(!strcmp(where, GATE));
}

// The repair at mount makes a missing gate (and its directory) and says so; it leaves an existing
// one as root set it, whatever its owner and mode: root narrowed or opened it on purpose.
TEST(the_repair_makes_a_missing_gate_and_keeps_one_root_changed) {
    formatted(OURS);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 0, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0750), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OURS);              // the users' directories are made here
    said[0] = '\0';
    unsigned before = changes();
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK_EQ(changes(), before);
    CHECK(gate_is(0, 2000, 0750));
    CHECK(strstr(said, "lua") == NULL);
    // A gate given to a user and opened to everyone stays so too.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0777), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(gate_is(1000, 1000, 0777));
    // Missing: made, root's, at the default. Its directory too.
    CHECK_EQ(fs_remove(&FS_SYSTEM, GATE), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(gate_is(0, 0, 0755));
    CHECK(strstr(said, "owners: /sys/bin/lua was missing: made, root's, 0755\n") != NULL);
    CHECK_EQ(fs_remove(&FS_SYSTEM, GATE), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin/native"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin/python"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin"), FS_OK);
    said[0] = '\0';
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/sys/bin", 0755, 0));
    CHECK(gate_is(0, 0, 0755));
    CHECK(strstr(said, "owners: /sys/bin was missing: made, root's, 0755\n") != NULL);
    CHECK(strstr(said, "owners: /sys/bin/lua was missing: made, root's, 0755\n") != NULL);
    said[0] = '\0';
    before = changes();
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK_EQ(changes(), before);
    CHECK(!said[0]);
    // A directory where the gate goes: said and left (it closes Lua to all but root).
    CHECK_EQ(fs_remove(&FS_SYSTEM, GATE), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, GATE), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(strstr(said, "owners: /sys/bin/lua is not a regular file: left (lua closed to all but "
                       "root)\n") != NULL);
    CHECK(is_dir(GATE, 0755, 0));
}

// A gate that isn't made as `who` can't be: an ordinary credential's refusal leaves nothing of
// it behind (and /sys/bin's own failure is the caller's).
TEST(a_gate_that_cant_be_made_leaves_nothing) {
    formatted(OURS);
    CHECK_EQ(fs_remove(&FS_SYSTEM, GATE), FS_OK);
    stage_gate_done_t done = STAGE_GATE_RESET;
    CHECK_EQ(stage_gate_put(&ALICE, stage_gate_find("lua"), false, &done), FS_ACCES);
    CHECK(!there(GATE));
    CHECK_EQ(done, STAGE_GATE_KEPT);
    // The file is made but its mode can't be set: removed again.
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    CHECK_EQ(stage_gate_put(&FS_SYSTEM, stage_gate_find("lua"), false, &done), FS_IO);
    fs_mem_fail(FS_MEM_SET_MODE, 0, FS_OK);
    CHECK(!there(GATE));
    CHECK_EQ(stage_gate_put(&FS_SYSTEM, stage_gate_find("lua"), false, &done), FS_OK);
    CHECK_EQ(done, STAGE_GATE_MADE);
    CHECK_EQ(stage_gate_put(&FS_SYSTEM, stage_gate_find("lua"), false, &done), FS_OK);
    CHECK_EQ(done, STAGE_GATE_KEPT);
}

// The test of §5: the starter's credential executes the file, by the access test with its groups;
// root passes when an execute bit is set; a card without a gate to read is the default.
TEST(the_gate_test_is_the_access_test_of_the_starters_credential) {
    formatted(OURS);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    // Open: everyone, "nobody" and root.
    CHECK(may_start(&ALICE) && may_start(&BOB) && may_start(&member) && may_start(&FS_USER));
    CHECK(may_start(&FS_ROOT) && may_start(&FS_SYSTEM));
    // root:g 0750: members and root, not another user, not "nobody", not a user whose group it isn't.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 0, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0750), FS_OK);
    CHECK(!may_start(&ALICE) && !may_start(&BOB) && !may_start(&FS_USER));
    CHECK(may_start(&member) && may_start(&FS_ROOT));
    // After `group leave` (the credential refreshed in place): the next start is refused.
    fs_cred_t left = member;
    left.ngroups = 0;
    memset(left.groups, 0, sizeof(left.groups));
    CHECK(!may_start(&left));
    // Only the execute bit counts: read and write of the group are not enough.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0760), FS_OK);
    CHECK(!may_start(&member));
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0710), FS_OK);
    CHECK(may_start(&member) && !may_start(&ALICE));
    // The gate's group a member's own gid: alice, with gid 1000.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 0, 1000), FS_OK);
    CHECK(may_start(&ALICE) && !may_start(&BOB));
    // root:root 0700 (a new runtime's default): root alone.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0700), FS_OK);
    CHECK(!may_start(&ALICE) && !may_start(&member) && !may_start(&FS_USER));
    CHECK(may_start(&FS_ROOT) && may_start(&FS_SYSTEM));
    // A gate with no execute bit at all keeps root out too: Unix's rule for root (§5).
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0600), FS_OK);
    CHECK(!may_start(&FS_ROOT) && !may_start(&FS_SYSTEM) && !may_start(&ALICE));
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0100), FS_OK);
    CHECK(may_start(&FS_ROOT) && !may_start(&ALICE));
    // A gate given to a user: the owner's bits are that user's.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0700), FS_OK);
    CHECK(may_start(&ALICE) && !may_start(&BOB));
    // Opened again: everyone.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0755), FS_OK);
    CHECK(may_start(&BOB) && may_start(&FS_USER));
}

// A gate that is missing on an adopted card, a directory, or an unreadable gate is closed to
// everyone but root, with the failure said (a mount makes a missing one again).
TEST(a_gate_that_is_missing_or_cant_be_read) {
    formatted(OURS);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0700), FS_OK);
    CHECK(!may_start(&ALICE));
    CHECK_EQ(fs_remove(&FS_SYSTEM, GATE), FS_OK);
    fs_err_t why = FS_OK;
    const stage_gate_t *g = stage_gate_find("lua");
    CHECK(!stage_gate_allows(&ALICE, g, &why));
    CHECK_EQ(why, FS_NOENT);
    CHECK(!may_start(&FS_USER) && may_start(&FS_ROOT));
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin/native"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin/python"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin"), FS_OK);
    CHECK(!stage_gate_allows(&ALICE, g, &why));
    CHECK(why == FS_NOPATH || why == FS_NOENT);
    CHECK(may_start(&FS_ROOT));
    // Not a regular file: FS_EXIST, root passes.
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/bin"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, GATE), FS_OK);
    CHECK(!stage_gate_allows(&ALICE, g, &why));
    CHECK_EQ(why, FS_EXIST);
    CHECK(!stage_gate_allows(&FS_USER, g, &why));
    CHECK(stage_gate_allows(&FS_ROOT, g, &why));
    CHECK_EQ(why, FS_EXIST);
    CHECK(stage_gate_allows(&ALICE, g, NULL) == false);
    CHECK_EQ(fs_remove(&FS_SYSTEM, GATE), FS_OK);
    CHECK_EQ(stage_gate_put(&FS_SYSTEM, g, false, NULL), FS_OK);
    CHECK(may_start(&ALICE));
    // A read error: closed to all but root, whatever the mode says.
    fs_mem_fail(FS_MEM_STAT, 1, FS_IO);
    CHECK(!stage_gate_allows(&ALICE, g, &why));
    CHECK_EQ(why, FS_IO);
    fs_mem_fail(FS_MEM_STAT, 1, FS_IO);
    CHECK(stage_gate_allows(&FS_ROOT, g, &why));
    CHECK_EQ(why, FS_IO);
    fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
    CHECK(may_start(&ALICE));
}

// No card, or a card that isn't adopted: there is no gate to read, and Lua is root's alone, even
// when the file there says it is open; nothing is mounted by asking.
TEST(without_an_adopted_card_the_default_holds) {
    formatted(OURS);
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(may_start(&ALICE));                       // 0755 on the card: open
    fs_unmount();                                   // no card mounted
    CHECK_EQ(fs_card_owners(), FS_OWNERS_UNSET);
    unsigned reads = fs_mem_calls(FS_MEM_STAT);
    fs_err_t why = FS_OK;
    CHECK(!stage_gate_allows(&ALICE, stage_gate_find("lua"), &why));
    CHECK_EQ(why, FS_NOCARD);
    CHECK(!may_start(&FS_USER) && may_start(&FS_ROOT));
    CHECK_EQ(fs_mem_calls(FS_MEM_STAT), reads);     // nothing read, nothing mounted
    CHECK_EQ(fs_card_owners(), FS_OWNERS_UNSET);
    CHECK_EQ(fs_mount(NULL, NULL, NULL), FS_MOUNTED);   // mounted, not yet judged: not adopted
    CHECK(fs_card_not_adopted());
    CHECK(!may_start(&ALICE) && !may_start(&FS_USER) && may_start(&FS_ROOT));
    // Another configuration's card, its gate open: still closed until `sd adopt`.
    formatted(THEIRS);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK(!may_start(&ALICE) && !may_start(&member) && may_start(&FS_ROOT));
    // Any gate the same: with no card its default mode isn't read.
    const stage_gate_t closed = { "wasm", "/sys/bin/wasm", 0700 };
    CHECK(!stage_gate_allows(&ALICE, &closed, NULL));
    CHECK(stage_gate_allows(&FS_ROOT, &closed, NULL));
    fs_unmount();
    CHECK(!stage_gate_allows(&ALICE, &closed, NULL));
    CHECK(stage_gate_allows(&FS_ROOT, &closed, NULL));
}

// `sd adopt` puts every gate back to root's and its default: a gid it names may be a new group's
// after `config reset`. A missing one is the mount's to make; one that isn't a file is said.
// Whatever mode can't be set, or name changed: the card is either adopted with all of it closed, or not adopted.
TEST(adopt_without_closing_it_is_none) {
    static const fs_mem_op_t ops[] = { FS_MEM_SET_MODE, FS_MEM_RENAME };
    for (unsigned i = 0; i < 2; i++) {
        owners_adopt_report_t rep;
        unsigned refused = 0, nth = 1;
        for (bool reached = true; reached && nth < 100; nth++) {
            former_card();
            old_file("/var/bin/irc", 0);
            old_file("/var/lib/libc.so.1", 0);
            old_dir("/var/apps/.ready", 0, 0755);
            old_dir("/var/apps/.old", 0, 0755);
            CHECK_EQ(mount(), FS_OWNERS_OTHER);
            unsigned before = fs_mem_calls(ops[i]);
            fs_mem_fail(ops[i], nth, FS_IO);
            said[0] = '\0';
            bool done = owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep) == OWNERS_ADOPT_DONE;
            reached = fs_mem_calls(ops[i]) - before >= nth;
            fs_mem_fail(ops[i], 0, FS_OK);
            if (strstr(said, "can't be closed") || strstr(said, "can't be renamed")) {
                refused++;
                CHECK(!done);
            }
            if (done)
                CHECK(is_dir("/var/bin", 0700, 0) && is_dir("/var/lib", 0700, 0) && !there("/var/apps/.ready") && !there("/var/apps/.old"));
            else
                CHECK_EQ(mount(), FS_OWNERS_OTHER);
        }
        CHECK_EQ(refused, 2);
        CHECK(nth < 100);
    }
}

// What could run or be loaded of another board's card, each for itself: closed, or out of pkg's way; and nothing is gone.
TEST(adopt_leaves_nothing_that_others_could_run) {
    owners_adopt_report_t rep;
    for (unsigned has = 0; has < 16; has++) {
        former_card();
        if (has & 1)
            old_file("/var/bin/irc", 0);
        if (has & 2)
            old_file("/var/lib/libc.so.1", 0);
        if (has & 4) {
            old_dir("/var/apps/.ready", 0, 0755);
            old_dir("/var/apps/.ready/bin", 0, 0755);
            old_file("/var/apps/.ready/bin/late", 0);
            old_dir("/var/apps/.ready-1", 0, 0755);         // of a card that was adopted before
            old_file("/var/apps/.ready-1/first", 0);
        }
        if (has & 8) {
            old_dir("/var/apps/.old", 0, 0755);
            old_file("/var/apps/.old/PKG", 0);
        }
        CHECK_EQ(mount(), FS_OWNERS_OTHER);
        said[0] = '\0';
        CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep), OWNERS_ADOPT_DONE);
        CHECK(rep.programs_closed == !!(has & 1) && rep.libraries_closed == !!(has & 2));
        CHECK_EQ(rep.set_aside, !!(has & 4) + !!(has & 8));
        for (unsigned again = 0; again < 2; again++) {
            CHECK(is_dir("/var/bin", has & 1 ? 0700 : 0755, 0) && is_dir("/var/lib", has & 2 ? 0700 : 0755, 0));
            CHECK_EQ(mount(), FS_OWNERS_OURS);
        }
        CHECK(!there("/var/apps/.ready") && !there("/var/apps/.old"));
        CHECK(!(has & 1) || there("/var/bin/irc"));
        CHECK(!(has & 2) || there("/var/lib/libc.so.1"));
        CHECK(!(has & 4) || (there("/var/apps/.ready-2/bin/late") && there("/var/apps/.ready-1/first") &&
                             strstr(said, "adopt: /var/apps/.ready is now /var/apps/.ready-2: 'pkg' doesn't finish it")));
        CHECK(!(has & 8) || there("/var/apps/.old-1/PKG"));
    }
}

// A mount that can't look at one of the two doesn't open it.
TEST(a_mount_opens_nothing_it_cant_look_at) {
    former_card();
    old_file("/var/bin/irc", 0);
    old_file("/var/lib/libc.so.1", 0);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep), OWNERS_ADOPT_DONE);
    unsigned left = 0, nth = 1;
    for (bool reached = true; reached && nth < 400; nth++) {
        unsigned before = fs_mem_calls(FS_MEM_STAT);
        said[0] = '\0';
        fs_mem_fail(FS_MEM_STAT, nth, FS_IO);
        mount();
        reached = fs_mem_calls(FS_MEM_STAT) - before >= nth;
        fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
        left += strstr(said, "owners: /var/bin can't be put right") || strstr(said, "owners: /var/lib can't be put right");
        CHECK(is_dir("/var/bin", 0700, 0) && is_dir("/var/lib", 0700, 0));
    }
    CHECK(left >= 2 && nth < 400);
}

TEST(adopt_closes_what_everybody_could_start) {
    owners_adopt_report_t rep;
    former_card();
    old_file("/var/bin/irc", 0);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK(is_dir("/var/bin", 0755, 0));
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep), OWNERS_ADOPT_DONE);
    CHECK(rep.programs_closed && is_dir("/var/bin", 0700, 0));      // the mount at its end left it so
    CHECK(strstr(said, "adopt: /var/bin closed to all but root, 0700") != NULL);
    CHECK_EQ(mount(), FS_OWNERS_OURS);                  // and so does the next one
    CHECK(is_dir("/var/bin", 0700, 0));
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin", 0755), FS_OK);     // root has looked
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/var/bin", 0755, 0));
    // Too open, or someone's: put right as before.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin", 0770), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/var/bin", 1000, 1000), FS_OK);
    said[0] = '\0';
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/var/bin", 0750, 0));
    CHECK(strstr(said, "owners: /var/bin put right: root's, 0750\n") != NULL);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/apps", 0700), FS_OK);    // the others have one mode
    CHECK_EQ(mount(), FS_OWNERS_OURS);
    CHECK(is_dir("/var/apps", 0755, 0));
    // Nothing in it: nothing to look at.
    former_card();
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep), OWNERS_ADOPT_DONE);
    CHECK(!rep.programs_closed && is_dir("/var/bin", 0755, 0));
}

TEST(adopt_resets_the_gates) {
    former_card();
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 0, 2000), FS_OK);   // the old configuration's group
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0750), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK(!may_start(&ALICE) && may_start(&FS_ROOT));    // not adopted: root alone, whatever it says
    owners_adopt_report_t rep;
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(rep.gates_reset, 1);
    CHECK(gate_is(0, 0, 0755));
    CHECK(strstr(said, "adopt: /sys/bin/lua reset: root's, 0755\n") != NULL);
    CHECK(strstr(said, "1 gate reset") != NULL);
    CHECK(may_start(&ALICE) && may_start(&BOB));
    // A gate that was default already is no reset; another owner alone is one.
    former_card();
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, GATE, 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0777), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(rep.gates_reset, 1);
    CHECK(gate_is(0, 0, 0755));
    former_card();
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(rep.gates_reset, 0);
    CHECK(strstr(said, "gate reset") == NULL || strstr(said, "0 gates reset") != NULL);
    // Missing, with its directory: the mount's repair, run by the adopt, makes them.
    former_card();
    CHECK_EQ(fs_remove(&FS_SYSTEM, GATE), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin/native"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin/python"), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/bin"), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK_EQ(rep.gates_reset, 0);
    CHECK(gate_is(0, 0, 0755));
    // A directory in the gate's place: said, left, and the adopt goes on.
    former_card();
    CHECK_EQ(fs_remove(&FS_SYSTEM, GATE), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, GATE), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, &rep),
             OWNERS_ADOPT_DONE);
    CHECK(strstr(said, "adopt: /sys/bin/lua is not a regular file: left (lua closed to all but "
                       "root)\n") != NULL);
    CHECK(!may_start(&ALICE) && may_start(&FS_ROOT));
}

// A gate that can't be reset stops the adopt before the id is written; run again it goes on.
TEST(a_gate_that_cant_be_reset_leaves_the_card_not_adopted) {
    formatted(THEIRS);                              // no homes: the gate's is the first mode set
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, GATE, 0750), FS_OK);
    CHECK_EQ(mount(), FS_OWNERS_OTHER);
    said[0] = '\0';
    cron_why = NULL;
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_FAILED);
    fs_mem_fail(FS_MEM_SET_MODE, 0, FS_OK);
    CHECK(strstr(said, "adopt: /sys/bin/lua can't be reset: ") != NULL);
    CHECK_EQ(fs_card_owners(), FS_OWNERS_OTHER);
    CHECK_EQ(owners_read(OURS), FS_OWNERS_OTHER);
    CHECK_EQ(owners_adopt(&FS_ROOT, OURS, users, NUSERS, cron_off, say, NULL, NULL),
             OWNERS_ADOPT_DONE);
    CHECK(gate_is(0, 0, 0755));
}

TEST_MAIN(
    RUN(the_layout_after_a_format);
    RUN(a_card_without_the_file_is_root_alone);
    RUN(a_card_of_another_configuration_is_root_alone);
    RUN(our_card_is_everyones);
    RUN(the_repair_at_mount);
    RUN(var_tmp_stays_roots_and_the_mount_enforces_it);
    RUN(mail_directories_at_mount);
    RUN(homes_at_mount_and_user_add);
    RUN(staging_per_user_and_its_sweep);
    RUN(adopt_gives_the_other_homes_to_root_and_keeps_the_matching_one);
    RUN(adopt_goes_the_way_of_the_homes_for_the_mail_directories);
    RUN(adopt_switches_off_the_schedule_and_empties_the_staging_directories);
    RUN(adopt_switches_off_the_boot_script);
    RUN(adopt_empties_a_staging_directory_whole);
    RUN(adopt_gives_the_files_in_home_to_root);
    RUN(adopt_writes_the_id_last);
    RUN(adopt_refuses_a_card_without_the_file);
    RUN(adopt_is_root_alone);
    RUN(an_owners_file_that_cant_be_read_is_not_another_configurations);
    RUN(a_card_whose_owners_file_is_lost_is_taken_only_by_name);
    RUN(a_name_is_said_without_its_control_characters);
    RUN(a_card_without_the_file_is_not_taken_for_one_unread_mount);
    RUN(no_memory_or_a_failed_open_of_the_owners_file);
    RUN(a_users_directory_is_the_users_or_not_there);
    RUN(the_layout_makes_the_gate);
    RUN(a_directory_in_the_gates_way_fails_the_layout);
    RUN(the_repair_makes_a_missing_gate_and_keeps_one_root_changed);
    RUN(a_gate_that_cant_be_made_leaves_nothing);
    RUN(the_gate_test_is_the_access_test_of_the_starters_credential);
    RUN(a_gate_that_is_missing_or_cant_be_read);
    RUN(without_an_adopted_card_the_default_holds);
    RUN(adopt_resets_the_gates);
    RUN(adopt_closes_what_everybody_could_start);
    RUN(adopt_without_closing_it_is_none);
    RUN(adopt_leaves_nothing_that_others_could_run);
    RUN(a_mount_opens_nothing_it_cant_look_at);
    RUN(a_gate_that_cant_be_reset_leaves_the_card_not_adopted);
)
