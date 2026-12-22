// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Running a script by its name, the card's side (src/files/byname_fs.c, docs/design/run-by-name.md
// §3, §4) through the file layer, over its card in memory (FS_MEM_SRC; over ext4 as its twin): each
// question is asked as the shell's user, a directory or other kind is passed over, the first regular
// file stops the search, a card that isn't there or isn't adopted is no card, and a word that can't
// be a name doesn't touch the card.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#include "shell/shell.h"
#include "test.h"

// --- what byname_fs.c needs around it ---------------------------------------------------------

// Is a card mounted now? The lookup asks this and never mounts one: sdcard_mount_retry() (which
// would start the driver and the mount) is here to be counted, and must stay at 0.
static bool mounted = true;
static int mount_asks;
bool sdcard_mounted(void) {
    return mounted;
}
bool sdcard_mount_retry(void) {
    mount_asks++;
    return true;
}

// files.c's rule, stood in for: root's record for root, alice's (1000) and bob's (1001) own,
// nobody's for the rest.
static const fs_cred_t ALICE = {.uid = 1000, .gid = 1000};
static const fs_cred_t BOB = {.uid = 1001, .gid = 1001};
const fs_cred_t *files_cred(const shell_t *s) {
    return s->uid == SHELL_UID_ROOT ? &FS_ROOT : s->uid == 1000 ? &ALICE
           : s->uid == 1001 ? &BOB : &FS_USER;
}

// --- helpers ----------------------------------------------------------------------------------

static shell_t sh;

static void as(uint16_t uid, const char *name) {
    memset(&sh, 0, sizeof(sh));
    sh.uid = uid;
    snprintf(sh.user, sizeof(sh.user), "%s", name);
    strcpy(sh.cwd, "/home/alice");
}

static void card(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_set_card_owners(FS_OWNERS_OURS);
    mounted = true;
    mount_asks = 0;
    as(1000, "alice");
}

static void put(const char *path, unsigned mode, uint16_t uid, const char *text) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, uid, uid), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, (uint16_t)mode), FS_OK);
}

static void dir(const char *path, unsigned mode, uint16_t uid) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, uid, uid), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, (uint16_t)mode), FS_OK);
}

static char path[BYNAME_PATH_MAX], msg[BYNAME_MSG_MAX];

static byname_kind_t look(const char *word, int nwords) {
    return shell_byname(&sh, word, nwords, path, sizeof(path), msg, sizeof(msg));
}

#define LUA "#!/sys/bin/lua\nprint(1)\n"

// --- tests ------------------------------------------------------------------------------------

TEST(a_file_in_var_bin_is_found_and_read_by_its_first_line) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    put("/var/bin/plot", 0755, 0, LUA);
    put("/var/bin/backup", 0755, 0, "echo hi\n");
    CHECK_EQ(look("plot", 2), BYNAME_LUA);
    CHECK(!strcmp(path, "/var/bin/plot"));
    CHECK_EQ(look("backup", 0), BYNAME_SH);
    CHECK_EQ(look("backup", 1), BYNAME_REFUSED);
    CHECK(!strcmp(msg, "backup: a shell script takes no words"));
    CHECK_EQ(look("nothing", 0), BYNAME_NOT);
    as(SHELL_UID_ROOT, "root");                         // root, too, by name
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
    as(SHELL_UID_NOBODY, "");
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
}

TEST(a_users_bin_comes_first_and_a_roots_home_is_never_looked_in) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 1000);
    dir("/home/alice/bin", 0755, 1000);
    dir("/home/root", 0755, 0);
    dir("/home/root/bin", 0755, 0);
    put("/var/bin/plot", 0755, 0, "echo system\n");
    put("/home/alice/bin/plot", 0755, 1000, LUA);
    put("/home/root/bin/plot", 0755, 0, LUA);
    put("/home/alice/bin/mine", 0755, 1000, LUA);
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/home/alice/bin/plot"));
    as(SHELL_UID_ROOT, "root");
    CHECK_EQ(look("plot", 0), BYNAME_SH);
    CHECK(!strcmp(path, "/var/bin/plot"));
    CHECK_EQ(look("mine", 0), BYNAME_NOT);              // alice's bin isn't root's to search
    as(1001, "bob");
    CHECK_EQ(look("mine", 0), BYNAME_NOT);              // nor bob's
    CHECK_EQ(look("plot", 0), BYNAME_SH);
}

TEST(only_a_regular_file_counts) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 1000);
    dir("/home/alice/bin", 0755, 1000);
    dir("/home/alice/bin/plot", 0755, 1000);            // a directory of that name
    put("/var/bin/plot", 0755, 0, LUA);
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/var/bin/plot"));
    dir("/var/bin/only-dir", 0755, 0);
    CHECK_EQ(look("only-dir", 0), BYNAME_NOT);
}

TEST(a_directory_the_user_cannot_search_is_passed_over) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 1000);
    dir("/home/alice/bin", 0700, 0);                    // root's: alice can't enter
    put("/home/alice/bin/plot", 0755, 0, "echo no\n");
    put("/var/bin/plot", 0755, 0, LUA);
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/var/bin/plot"));
}

TEST(a_file_found_but_not_readable_stops_the_search_with_the_reason) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 1000);
    dir("/home/alice/bin", 0755, 1000);
    put("/home/alice/bin/plot", 0300, 1000, LUA);       // no read for its owner
    put("/var/bin/plot", 0755, 0, LUA);
    CHECK_EQ(look("plot", 0), BYNAME_REFUSED);
    CHECK(!strncmp(msg, "plot: ", 6));
    CHECK(!strcmp(msg + 6, fs_strerror(FS_ACCES)));
    // Readable by others, not executable: found and read; `lua` or `sh` says it isn't marked.
    put("/var/bin/flat", 0644, 0, LUA);
    CHECK_EQ(look("flat", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/var/bin/flat"));
}

TEST(a_word_with_a_slash_is_relative_to_the_working_directory) {
    card();
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 1000);
    dir("/home/alice/sub", 0755, 1000);
    put("/home/alice/sub/tool", 0755, 1000, LUA);
    put("/home/alice/tool", 0755, 1000, "echo\n");
    CHECK_EQ(look("./tool", 0), BYNAME_SH);
    CHECK(!strcmp(path, "/home/alice/tool"));
    CHECK_EQ(look("sub/tool", 3), BYNAME_LUA);
    CHECK(!strcmp(path, "/home/alice/sub/tool"));
    CHECK_EQ(look("../alice/sub/../tool", 0), BYNAME_SH);
    CHECK(!strcmp(path, "/home/alice/tool"));
    CHECK_EQ(look("sub", 0), BYNAME_NOT);
    CHECK_EQ(look("sub/", 0), BYNAME_NOT);              // a directory
    CHECK_EQ(look("./none", 0), BYNAME_NOT);
    strcpy(sh.cwd, "/home/alice/sub");
    CHECK_EQ(look("./tool", 3), BYNAME_LUA);
    CHECK(!strcmp(path, "/home/alice/sub/tool"));
    // One user's file named to another's shell: the layer's rule, not this one's.
    put("/home/alice/secret", 0700, 1000, LUA);
    as(1001, "bob");
    strcpy(sh.cwd, "/home/alice");
    CHECK_EQ(look("./secret", 0), BYNAME_REFUSED);
    CHECK(!strcmp(msg + strlen("./secret: "), fs_strerror(FS_ACCES)));
}

TEST(no_card_or_a_card_that_is_not_adopted_is_no_place_to_look) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    put("/var/bin/plot", 0755, 0, LUA);
    mounted = false;
    CHECK_EQ(look("plot", 0), BYNAME_NOT);
    CHECK_EQ(look("/var/bin/plot", 0), BYNAME_NOT);
    CHECK_EQ(mount_asks, 0);                            // a typo never mounts a card
    mounted = true;
    fs_set_card_owners(FS_OWNERS_NONE);                 // made before owners
    CHECK_EQ(look("plot", 0), BYNAME_NOT);
    as(SHELL_UID_ROOT, "root");                         // root's credential gets through the
    CHECK_EQ(look("plot", 0), BYNAME_NOT);              // layer: this says no anyway
    fs_set_card_owners(FS_OWNERS_OTHER);
    CHECK_EQ(look("plot", 0), BYNAME_NOT);
    fs_set_card_owners(FS_OWNERS_OURS);
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
}

TEST(a_users_bin_is_searched_only_while_the_home_is_theirs) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 999);                      // the old alice's, traversable: not 1000's
    dir("/home/alice/bin", 0755, 999);
    put("/home/alice/bin/plot", 0755, 999, LUA);
    put("/var/bin/plot", 0755, 0, "echo system\n");
    CHECK_EQ(look("plot", 0), BYNAME_SH);               // /var/bin's, not the old home's
    CHECK(!strcmp(path, "/var/bin/plot"));
    CHECK_EQ(look("./plot", 0), BYNAME_NOT);            // a path still names a file: the cwd's
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);   // root hands it over
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/home/alice/bin/plot"));
    // A file where the home should be, and no home at all: /var/bin alone.
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_set_card_owners(FS_OWNERS_OURS);
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    put("/home/alice", 0755, 1000, "not a directory\n");
    put("/var/bin/plot", 0755, 0, LUA);
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/var/bin/plot"));
    as(1001, "bob");                                    // bob has no home yet
    CHECK_EQ(look("plot", 0), BYNAME_LUA);
    CHECK(!strcmp(path, "/var/bin/plot"));
}

TEST(a_word_that_cannot_be_a_name_does_not_touch_the_card) {
    card();
    CHECK_EQ(look("-x", 0), BYNAME_NOT);
    CHECK_EQ(look(".", 0), BYNAME_NOT);
    CHECK_EQ(look("..", 0), BYNAME_NOT);
    CHECK_EQ(look("", 0), BYNAME_NOT);
    CHECK_EQ(look("a b", 0), BYNAME_NOT);
    CHECK_EQ(look("caf\xc3\xa9", 0), BYNAME_NOT);
    CHECK_EQ(mount_asks, 0);
    CHECK(shell_byname(NULL, "x", 0, path, sizeof(path), msg, sizeof(msg)) == BYNAME_NOT);
}

TEST_MAIN(
    RUN(a_file_in_var_bin_is_found_and_read_by_its_first_line);
    RUN(a_users_bin_comes_first_and_a_roots_home_is_never_looked_in);
    RUN(only_a_regular_file_counts);
    RUN(a_directory_the_user_cannot_search_is_passed_over);
    RUN(a_file_found_but_not_readable_stops_the_search_with_the_reason);
    RUN(a_word_with_a_slash_is_relative_to_the_working_directory);
    RUN(no_card_or_a_card_that_is_not_adopted_is_no_place_to_look);
    RUN(a_users_bin_is_searched_only_while_the_home_is_theirs);
    RUN(a_word_that_cannot_be_a_name_does_not_touch_the_card);
)
