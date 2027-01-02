// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Running a script by its name, the card's side (src/files/byname_fs.c, docs/design/run-by-name.md
// §3, §4) through the file layer, over its card in memory (FS_MEM_SRC; over ext4 as its twin): each
// question is asked as the shell's user, a directory or other kind is passed over, the first regular
// file stops the search, a card that isn't there or isn't adopted is no card, and a word that can't
// be a name doesn't touch the card.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/sdcard.h"
#include "files/stage.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#include "shell/shell.h"
#include "shell/tabfile.h"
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
const fs_cred_t *files_cred_own(uint16_t uid) {
    return uid == SHELL_UID_ROOT ? &FS_ROOT : uid == 1000 ? &ALICE
           : uid == 1001 ? &BOB : uid == SHELL_UID_NOBODY ? &FS_USER : NULL;
}
const fs_cred_t *files_cred(const shell_t *s) {
    const fs_cred_t *c = files_cred_own(s->login_uid);
    return c ? c : &FS_USER;
}

// The programs' gate (files/stage.c, groups.md §5), stood in for: the answer for the credential asked about, as
// stage_gate_allows() gives it. Whose credential was asked, to see that it is the caller's.
static const stage_gate_t NATIVE_GATE = {"native", CARD_GATE_NATIVE, 0700};
static bool gate_open = true;
static fs_err_t gate_why = FS_OK;
static int gate_uid = -1;
const stage_gate_t *stage_gate_find(const char *name) {
    return name && !strcmp(name, "native") ? &NATIVE_GATE : NULL;
}
bool stage_gate_allows(const fs_cred_t *starter, const stage_gate_t *g, fs_err_t *why) {
    (void)g;
    gate_uid = starter->uid;
    if (why)
        *why = gate_open ? FS_OK : gate_why;
    return gate_open;
}

// What the shell module (shell_core.c) gives these: the commands `ls` and `which` are built-ins,
// the output is captured in `said`, and the job's failures are counted.
static char said[4096];
static int failed;
bool shell_is_builtin(const char *name) {
    return !strcmp(name, "ls") || !strcmp(name, "which") || !strcmp(name, "plot-builtin");
}
static void say(const char *fmt, va_list ap) {
    size_t n = strlen(said);
    vsnprintf(said + n, sizeof(said) - n, fmt, ap);
}
void shell_printf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    say(fmt, ap);
    va_end(ap);
}
void shell_job_failed(shell_t *s) {
    (void)s;
    failed++;
}

// --- helpers ----------------------------------------------------------------------------------

static shell_t sh;

static void as(uint16_t uid, const char *name) {
    memset(&sh, 0, sizeof(sh));
    sh.login_uid = uid;
    snprintf(sh.login_user, sizeof(sh.login_user), "%s", name);
    strcpy(sh.cwd, "/home/alice");
}

static void card(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_set_card_owners(FS_OWNERS_OURS);
    mounted = true;
    mount_asks = 0;
    gate_open = true;
    gate_why = FS_OK;
    gate_uid = -1;
    said[0] = '\0';
    failed = 0;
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

// The app's file, as Tab is given it: a copy of its text, "(none)" for NULL.
static char tab_text[TABFILE_MAX + 1];
static unsigned tab_uid, tab_uses;
static void tab_use(const char *text, size_t len, unsigned uid, void *arg) {
    CHECK(arg == &sh && len <= TABFILE_MAX);
    snprintf(tab_text, sizeof(tab_text), "%.*s", text ? (int)len : 6, text ? text : "(none)");
    tab_uid = uid;
    tab_uses++;
}
static bool app(shell_t *s, const char *word) { return shell_byname_app(s, word, false, tab_use, &sh); }

static char path[BYNAME_PATH_MAX], msg[BYNAME_MSG_MAX];

static byname_kind_t look(const char *word, int nwords) {
    return shell_byname(&sh, word, nwords, path, sizeof(path), NULL, msg, sizeof(msg));
}

#define APP "\177ELF\x01"
#define LUA "#!/sys/bin/lua\nprint(1)\n"

// --- tests ------------------------------------------------------------------------------------

TEST(a_file_in_var_bin_is_found_and_read_by_its_first_line) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    put("/var/bin/plot", 0755, 0, APP);
    put("/var/bin/backup", 0755, 0, "echo hi\n");
    CHECK_EQ(look("plot", 2), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/var/bin/plot"));
    CHECK_EQ(look("backup", 0), BYNAME_SH);
    CHECK_EQ(look("backup", 1), BYNAME_REFUSED);
    CHECK(!strcmp(msg, "backup: a shell script takes no words"));
    CHECK_EQ(look("nothing", 0), BYNAME_NOT);
    as(SHELL_UID_ROOT, "root");                         // root, too, by name
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
    as(SHELL_UID_NOBODY, "");
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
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
    put("/home/alice/bin/plot", 0755, 1000, APP);
    put("/home/root/bin/plot", 0755, 0, APP);
    put("/home/alice/bin/mine", 0755, 1000, APP);
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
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
    put("/var/bin/plot", 0755, 0, APP);
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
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
    put("/var/bin/plot", 0755, 0, APP);
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/var/bin/plot"));
}

TEST(a_file_found_but_not_readable_stops_the_search_with_the_reason) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 1000);
    dir("/home/alice/bin", 0755, 1000);
    put("/home/alice/bin/plot", 0300, 1000, APP);       // no read for its owner
    put("/var/bin/plot", 0755, 0, APP);
    CHECK_EQ(look("plot", 0), BYNAME_REFUSED);
    CHECK(!strncmp(msg, "plot: ", 6));
    CHECK(!strcmp(msg + 6, fs_strerror(FS_ACCES)));
    // Readable by others, not executable: found and read; `native` or `sh` says it isn't marked.
    put("/var/bin/flat", 0644, 0, APP);
    CHECK_EQ(look("flat", 0), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/var/bin/flat"));
}

TEST(a_word_with_a_slash_is_relative_to_the_working_directory) {
    card();
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 1000);
    dir("/home/alice/sub", 0755, 1000);
    put("/home/alice/sub/tool", 0755, 1000, APP);
    put("/home/alice/tool", 0755, 1000, "echo\n");
    CHECK_EQ(look("./tool", 0), BYNAME_SH);
    CHECK(!strcmp(path, "/home/alice/tool"));
    CHECK_EQ(look("sub/tool", 3), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/home/alice/sub/tool"));
    CHECK_EQ(look("../alice/sub/../tool", 0), BYNAME_SH);
    CHECK(!strcmp(path, "/home/alice/tool"));
    CHECK_EQ(look("sub", 0), BYNAME_NOT);
    CHECK_EQ(look("sub/", 0), BYNAME_NOT);              // a directory
    CHECK_EQ(look("./none", 0), BYNAME_NOT);
    strcpy(sh.cwd, "/home/alice/sub");
    CHECK_EQ(look("./tool", 3), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/home/alice/sub/tool"));
    // One user's file named to another's shell: the layer's rule, not this one's.
    put("/home/alice/secret", 0700, 1000, APP);
    as(1001, "bob");
    strcpy(sh.cwd, "/home/alice");
    CHECK_EQ(look("./secret", 0), BYNAME_REFUSED);
    CHECK(!strcmp(msg + strlen("./secret: "), fs_strerror(FS_ACCES)));
}

TEST(no_card_or_a_card_that_is_not_adopted_is_no_place_to_look) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    put("/var/bin/plot", 0755, 0, APP);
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
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
}

TEST(a_users_bin_is_searched_only_while_the_home_is_theirs) {
    card();
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 999);                      // the old alice's, traversable: not 1000's
    dir("/home/alice/bin", 0755, 999);
    put("/home/alice/bin/plot", 0755, 999, APP);
    put("/var/bin/plot", 0755, 0, "echo system\n");
    CHECK_EQ(look("plot", 0), BYNAME_SH);               // /var/bin's, not the old home's
    CHECK(!strcmp(path, "/var/bin/plot"));
    CHECK_EQ(look("./plot", 0), BYNAME_NOT);            // a path still names a file: the cwd's
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);   // root hands it over
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/home/alice/bin/plot"));
    // A file where the home should be, and no home at all: /var/bin alone.
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_set_card_owners(FS_OWNERS_OURS);
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    put("/home/alice", 0755, 1000, "not a directory\n");
    put("/var/bin/plot", 0755, 0, APP);
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/var/bin/plot"));
    as(1001, "bob");                                    // bob has no home yet
    CHECK_EQ(look("plot", 0), BYNAME_NATIVE);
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
    CHECK(shell_byname(NULL, "x", 0, path, sizeof(path), NULL, msg, sizeof(msg)) == BYNAME_NOT);
}

// --- which, Tab and help ------------------------------------------------------------------------

// /var/bin and alice's bin, ready to be filled.
static void bins(void) {
    card();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    dir("/var", 0755, 0);
    dir("/var/bin", 0755, 0);
    dir("/home", 0755, 0);
    dir("/home/alice", 0755, 1000);
    dir("/home/alice/bin", 0755, 1000);
}

static void which_(const char *w1, const char *w2) {
    char cmd[] = "which", a1[320] = "", a2[320] = "";
    snprintf(a1, sizeof(a1), "%s", w1 ? w1 : "");
    snprintf(a2, sizeof(a2), "%s", w2 ? w2 : "");
    char *argv[4] = {cmd, a1, a2, NULL};
    said[0] = '\0';
    failed = 0;
    shell_which(&sh, w2 ? 3 : w1 ? 2 : 1, argv);
}

TEST(which_answers_for_the_caller) {
    bins();
    put("/var/bin/plot", 0755, 0, APP);
    put("/home/alice/bin/x", 0755, 1000, "echo\n");
    put("/home/alice/bin/nox", 0644, 1000, APP);
    put("/var/bin/env", 0755, 0, "#!/usr/bin/env lua\n");
    which_("ls", "plot");
    CHECK(!strcmp(said, "ls: built-in\nplot: /var/bin/plot (native)\n"));
    CHECK_EQ(failed, 0);
    which_("x", "nox");
    CHECK(!strcmp(said, "x: /home/alice/bin/x (sh)\nnox: /home/alice/bin/nox (not marked to run)\n"));
    CHECK_EQ(failed, 0);                                // found, so no failure
    which_("env", NULL);
    CHECK(!strcmp(said, "env: /var/bin/env (unknown interpreter '/usr/bin/env lua')\n"));
    which_("y", "plot");
    CHECK(!strcmp(said, "y: not found\nplot: /var/bin/plot (native)\n"));
    CHECK_EQ(failed, 1);                                // a name not found: failed, once
    which_(NULL, NULL);
    CHECK(!strcmp(said, "usage: which <name>...\n"));
    CHECK_EQ(failed, 1);
}

TEST(which_says_when_a_program_is_not_allowed_for_the_caller) {
    bins();
    put("/home/alice/bin/plot", 0755, 1000, APP);
    put("/var/bin/back", 0755, 0, "echo\n");
    gate_open = false;
    which_("plot", "back");
    CHECK(!strcmp(said, "plot: /home/alice/bin/plot (native, not allowed: ls -l /sys/bin/native)\n"
                        "back: /var/bin/back (sh)\n"));
    CHECK_EQ(gate_uid, 1000);                           // asked of alice's credential
    CHECK_EQ(failed, 0);
    gate_why = FS_EXIST;
    which_("plot", NULL);
    CHECK(!strcmp(said,
                  "plot: /home/alice/bin/plot (native, not allowed: /sys/bin/native is not a regular file)\n"));
    gate_why = FS_IO;
    which_("plot", NULL);
#define READ_FAIL "plot: /home/alice/bin/plot (native, not allowed: can't read /sys/bin/native ("
    CHECK(!strncmp(said, READ_FAIL, sizeof(READ_FAIL) - 1));
    gate_open = true;
    which_("plot", NULL);
    CHECK(!strcmp(said, "plot: /home/alice/bin/plot (native)\n"));
}

TEST(which_searches_as_the_command_line_does) {
    bins();
    put("/var/bin/plot", 0755, 0, "echo system\n");
    put("/home/alice/bin/plot", 0755, 1000, APP);
    put("/home/alice/bin/mine", 0755, 1000, APP);
    put("/home/alice/here", 0755, 1000, APP);
    which_("plot", "mine");
    CHECK(!strcmp(said, "plot: /home/alice/bin/plot (native)\nmine: /home/alice/bin/mine (native)\n"));
    as(SHELL_UID_ROOT, "root");                         // root: /var/bin alone
    which_("plot", "mine");
    CHECK(!strcmp(said, "plot: /var/bin/plot (sh)\nmine: not found\n"));
    as(1001, "bob");                                    // bob can't see alice's bin
    which_("mine", NULL);
    CHECK(!strcmp(said, "mine: not found\n"));
    as(1000, "alice");
    which_("here", "./here");                           // never the working directory, by name
    CHECK(!strcmp(said, "here: not found\n./here: /home/alice/here (native)\n"));
    which_("/home/alice/here", "-x");
    CHECK(!strcmp(said, "/home/alice/here: /home/alice/here (native)\n-x: not found\n"));
    put("/var/bin/plot-builtin", 0755, 0, APP);         // a built-in hides the script of its name
    which_("plot-builtin", NULL);
    CHECK(!strcmp(said, "plot-builtin: built-in\n"));
}

TEST(which_without_a_card_still_answers_for_built_ins) {
    bins();
    put("/var/bin/plot", 0755, 0, APP);
    mounted = false;
    which_("ls", "plot");
    CHECK(!strcmp(said, "ls: built-in\nplot: not found\n"));
    CHECK_EQ(failed, 1);
    which_("/var/bin/plot", NULL);
    CHECK(!strcmp(said, "/var/bin/plot: not found\n"));
    CHECK_EQ(mount_asks, 0);
    mounted = true;
    fs_set_card_owners(FS_OWNERS_OTHER);                // not adopted
    which_("plot", NULL);
    CHECK(!strcmp(said, "plot: not found\n"));
}

typedef struct {
    char name[BYNAME_TAB_MAX * 2 + 8][BYNAME_NAME_MAX + 1];
    size_t n;
} found_t;

static void collect(const char *name, byname_kind_t kind, void *arg) {
    found_t *f = arg;
    (void)kind;
    CHECK(f->n < sizeof(f->name) / sizeof(f->name[0]));
    snprintf(f->name[f->n++], sizeof(f->name[0]), "%s", name);
}

static found_t found;
static bool more;

static size_t names(const char *prefix) {
    found.n = 0;
    more = false;
    return shell_byname_names(&sh, prefix, 0, collect, &found, &more);
}

static bool has(const char *name) {
    for (size_t i = 0; i < found.n; i++)
        if (!strcmp(found.name[i], name))
            return true;
    return false;
}

TEST(names_are_what_the_caller_may_run_and_see) {
    bins();
    dir("/home/bob", 0755, 1001);
    dir("/home/bob/bin", 0755, 1001);
    put("/home/alice/bin/mine", 0755, 1000, APP);
    put("/home/alice/bin/flat", 0644, 1000, APP);       // not marked to run: not offered
    put("/home/alice/bin/plot", 0644, 1000, APP);       // hides /var/bin's, runnable or not
    put("/var/bin/plot", 0755, 0, APP);
    put("/var/bin/back", 0755, 0, "echo\n");
    put("/var/bin/sec", 0750, 0, "echo\n");             // root's group only: alice can't run it
    put("/var/bin/env", 0755, 0, "#!/usr/bin/env lua\n");
    put("/home/bob/bin/bobs", 0755, 1001, APP);
    dir("/var/bin/sub", 0755, 0);
    put("/var/bin/a b", 0755, 0, "echo\n");             // can't be a name
    put("/var/bin/.hid", 0755, 0, "echo\n");
    CHECK_EQ(names(""), 2);
    CHECK(!strcmp(found.name[0], "mine") && !strcmp(found.name[1], "back"));
    CHECK(!more);
    CHECK_EQ(names("b"), 1);
    CHECK(has("back"));
    CHECK_EQ(names("zz"), 0);
    as(SHELL_UID_ROOT, "root");                         // root: /var/bin alone, and what has an x bit
    CHECK_EQ(names(""), 3);
    CHECK(has("plot") && has("back") && has("sec") && !has("mine") && !has("bobs"));
    as(1001, "bob");
    CHECK_EQ(names(""), 3);                             // bob's own, then /var/bin's open ones
    CHECK(!strcmp(found.name[0], "bobs") && has("plot") && has("back") && !has("mine"));
    gate_open = false;                                  // the gate refuses bob: none of his own, what root installed stays
    CHECK_EQ(names(""), 2);
    CHECK(has("plot") && has("back"));
}

TEST(names_never_mount_a_card_and_need_one_adopted) {
    bins();
    put("/var/bin/plot", 0755, 0, APP);
    mounted = false;
    CHECK_EQ(names(""), 0);
    CHECK(!more);
    CHECK_EQ(mount_asks, 0);
    mounted = true;
    fs_set_card_owners(FS_OWNERS_NONE);
    CHECK_EQ(names(""), 0);
    as(SHELL_UID_ROOT, "root");
    CHECK_EQ(names(""), 0);
    fs_set_card_owners(FS_OWNERS_OURS);
    CHECK_EQ(names(""), 1);
    CHECK_EQ(shell_byname_names(NULL, "", 0, collect, &found, NULL), 0);
}

TEST(a_big_directory_gives_64_names_and_says_more) {
    bins();
    char p[64];
    for (int i = 0; i < 300; i++) {                     // past the 256 entries read
        snprintf(p, sizeof(p), "/var/bin/n%03d", i);
        put(p, 0755, 0, "echo\n");
    }
    CHECK_EQ(names(""), BYNAME_TAB_MAX);
    CHECK(more);
    CHECK_EQ(names("n"), BYNAME_TAB_MAX);
    CHECK(more);
    CHECK_EQ(mount_asks, 0);
}

TEST(only_the_entries_with_the_prefix_cost_a_read) {
    bins();
    char p[64];
    for (int i = 0; i < 100; i++) {                     // many entries that don't match
        snprintf(p, sizeof(p), "/var/bin/other%03d", i);
        put(p, 0755, 0, "echo\n");
    }
    put("/var/bin/plot", 0755, 0, "echo\n");
    put("/var/bin/plum", 0755, 0, "echo\n");
    CHECK_EQ(names("pl"), 2);
    CHECK(!more);                                       // 102 entries: read to the end
    CHECK_EQ(names("p"), 2);
}

TEST(a_program_is_told_by_its_first_bytes_for_the_words_after_it) {
    bins();
    put("/var/bin/plot", 0755, 0, APP);
    put("/var/bin/back", 0755, 0, "echo\n");
    put("/home/alice/tool", 0755, 1000, APP);
    CHECK(app(&sh, "plot"));
    CHECK(!app(&sh, "back"));          // a shell script takes no words
    CHECK(!app(&sh, "none"));
    CHECK(app(&sh, "./tool"));
    CHECK(!app(&sh, "-x"));
    CHECK(!app(NULL, "plot"));
    mounted = false;
    CHECK(!app(&sh, "plot"));
    CHECK_EQ(mount_asks, 0);
}

static bool tab_is(const char *word, const char *text) {
    tab_uses = 0;
    return app(&sh, word) && tab_uses == 1 && tab_uid == sh.login_uid && !strcmp(tab_text, text);
}

TEST(the_file_beside_an_app_says_what_tab_offers) {
    bins();
    dir("/var/tab", 0755, 0);
    dir("/home/alice/tab", 0755, 1000);
    put("/var/bin/plot", 0755, 0, APP);
    CHECK(tab_is("plot", "(none)"));
    put("/var/tab/plot", 0644, 0, ": a b\n");
    CHECK(tab_is("plot", ": a b\n"));
    CHECK(tab_is("/var/bin/plot", "(none)"));            // a path: nothing is read beside it
    put("/home/alice/bin/plot", 0755, 1000, APP);       // her own program hides the system's, and its file
    CHECK(tab_is("plot", "(none)"));
    put("/home/alice/tab/plot", 0644, 1000, ": hers\n");
    CHECK(tab_is("plot", ": hers\n"));
    put("/home/alice/bin/own", 0755, 1000, APP);
    CHECK(shell_byname_app(&sh, "plot", true, tab_use, &sh));       // `sudo plot` is the system's
    CHECK(!strcmp(tab_text, ": a b\n") && tab_uid == SHELL_UID_ROOT);
    CHECK(!shell_byname_app(&sh, "own", true, tab_use, &sh) && app(&sh, "own"));
    as(SHELL_UID_ROOT, "root");
    CHECK(tab_is("plot", ": a b\n"));
    as(1001, "bob");
    put("/var/tab/plot", 0600, 0, ": a b\n");           // read as whoever pressed Tab
    CHECK(tab_is("plot", "(none)"));
    put("/var/tab/plot", 0644, 0, "");
    CHECK(tab_is("plot", ""));
    static char big[TABFILE_MAX + 2];
    memset(big, 'x', TABFILE_MAX);
    put("/var/tab/plot", 0644, 0, big);
    CHECK(tab_is("plot", big));
    big[TABFILE_MAX] = 'x';
    put("/var/tab/plot", 0644, 0, big);                 // one byte too many
    CHECK(tab_is("plot", "(none)"));
    CHECK_EQ(mount_asks, 0);
}

TEST(help_lists_the_apps_sorted_without_built_ins) {
    bins();
    put("/home/alice/bin/zed", 0755, 1000, APP);
    put("/home/alice/bin/alpha", 0755, 1000, "echo\n");
    put("/var/bin/plot", 0755, 0, APP);
    put("/var/bin/ls", 0755, 0, APP);                   // a built-in's name: hidden
    put("/var/bin/mid", 0755, 0, "echo\n");
    put("/var/bin/alpha", 0755, 0, "echo\n");           // hidden by alice's
    said[0] = '\0';
    shell_apps_help(&sh);
    CHECK(!strcmp(said, "apps:\n  alpha  mid  plot  zed\n"));
    as(SHELL_UID_ROOT, "root");
    said[0] = '\0';
    shell_apps_help(&sh);
    CHECK(!strcmp(said, "apps:\n  alpha  mid  plot\n"));
}

TEST(help_wraps_its_rows_and_marks_a_cut_list) {
    bins();
    char p[64];
    for (int i = 0; i < 40; i++) {
        snprintf(p, sizeof(p), "/var/bin/app-number-%03d", i);
        put(p, 0755, 0, "echo\n");
    }
    said[0] = '\0';
    shell_apps_help(&sh);
#define FIRST_ROW "apps:\n  app-number-000  app-number-001"
    CHECK(!strncmp(said, FIRST_ROW, sizeof(FIRST_ROW) - 1));
    for (const char *line = said; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
        const char *nl = strchr(line, '\n');
        CHECK((nl ? (size_t)(nl - line) : strlen(line)) <= 76);
    }
    CHECK(!strstr(said, "..."));
    for (int i = 0; i < 300; i++) {
        snprintf(p, sizeof(p), "/var/bin/n%03d", i);
        put(p, 0755, 0, "echo\n");
    }
    said[0] = '\0';
    shell_apps_help(&sh);
    CHECK(strstr(said, "  ..."));
}

TEST(help_says_nothing_with_no_card_or_no_apps) {
    bins();
    put("/var/bin/ls", 0755, 0, APP);                   // only a built-in's name
    put("/var/bin/nox", 0644, 0, APP);                  // and one that isn't marked
    said[0] = '\0';
    shell_apps_help(&sh);
    CHECK(!strcmp(said, ""));
    put("/var/bin/plot", 0755, 0, APP);
    mounted = false;
    shell_apps_help(&sh);
    CHECK(!strcmp(said, ""));
}

TEST(a_program_runs_as_root_for_root_so_which_and_tab_ask_for_root) {
    bins();
    put("/var/bin/closed", 0644, 0, APP);               // no mark to run: root can't either
    put("/var/bin/roots", 0750, 0, APP);                // root's group only
    put("/var/bin/open", 0755, 0, APP);
    put("/var/bin/shell", 0750, 0, "echo\n");           // `sh` runs as root's shell does
    as(SHELL_UID_ROOT, "root");
    which_("closed", "open");
    CHECK(!strcmp(said, "closed: /var/bin/closed (not marked to run)\nopen: /var/bin/open (native)\n"));
    which_("shell", NULL);
    CHECK(!strcmp(said, "shell: /var/bin/shell (sh)\n"));
    CHECK_EQ(names(""), 3);
    CHECK(has("open") && has("roots") && has("shell") && !has("closed"));
    said[0] = '\0';
    shell_apps_help(&sh);
    CHECK(!strcmp(said, "apps:\n  open  roots  shell\n"));
    as(1000, "alice");
    CHECK_EQ(names(""), 1);
    CHECK(has("open"));
}

// With root's rights nothing from a user's own bin may run: `sudo tar` is /var/bin's, whatever ~/bin/tar is.
TEST(sudo_looks_where_root_does) {
    bins();
    put("/var/bin/x", 0755, 0, "\177ELF\x01");
    put("/home/alice/bin/x", 0755, 1000, "\177ELF\x01");
    put("/home/alice/bin/y", 0755, 1000, "\177ELF\x01");
    CHECK_EQ(look("x", 1), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/home/alice/bin/x"));
    sh.job.elevated = SHELL_ELEVATED;
    CHECK_EQ(look("x", 1), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/var/bin/x"));
    CHECK_EQ(look("y", 1), BYNAME_NOT);
    sh.job.elevated = 0;
}

// What `cron add` asks: a program in /var/bin that the name means for this user.
TEST(an_installed_program_is_one_in_var_bin_that_comes_first) {
    bins();
    put("/var/bin/x", 0755, 0, "\177ELF\x01");
    put("/var/bin/mine", 0755, 0, "\177ELF\x01");
    put("/var/bin/script", 0755, 0, "say a\n");
    put("/var/bin/shut", 0700, 0, "\177ELF\x01");
    put("/home/alice/bin/mine", 0755, 1000, "say a\n");
    put("/home/alice/bin/own", 0755, 1000, "\177ELF\x01");
    const fs_cred_t *const a = &ALICE, *const b = &BOB, root = {0};
    CHECK_EQ(files_byname_installed(a, 1000, "alice", "x"), SOS_HAVE_NATIVE);
    CHECK(!files_byname_installed(a, 1000, "alice", "mine"));
    CHECK_EQ(files_byname_installed(b, 1001, "bob", "mine"), SOS_HAVE_NATIVE);
    CHECK_EQ(files_byname_installed(&root, 0, "root", "mine"), SOS_HAVE_NATIVE);
    CHECK(!files_byname_installed(a, 1000, "alice", "own") && !files_byname_installed(a, 1000, "alice", "script"));
    CHECK(!files_byname_installed(a, 1000, "alice", "none") && !files_byname_installed(a, 1000, "alice", "/var/bin/x"));
    CHECK(!files_byname_installed(a, 1000, "alice", "../bin/x") && !files_byname_installed(a, 1000, "alice", ""));
    mounted = false;
    CHECK(!files_byname_installed(a, 1000, "alice", "x"));
    mounted = true;
    // A home that is somebody else's by now: its bin isn't looked at, as at the prompt.
    CHECK_EQ(files_byname_installed(b, 1001, "alice", "mine"), SOS_HAVE_NATIVE);
}

// The format before ELF: `native` says what is wrong with such a file, and `sh` never gets it.
TEST(a_program_in_the_old_format_is_no_script) {
    bins();
    put("/var/bin/old", 0755, 0, "YAFF\x06");
    CHECK_EQ(look("old", 1), BYNAME_NATIVE);
    CHECK(!strcmp(path, "/var/bin/old"));
}

TEST(a_program_that_root_installed_passes_the_gate) {
    bins();
    put("/var/bin/cc", 0755, 0, "\177ELF\x01");
    put("/var/bin/closed", 0750, 0, "\177ELF\x01");
    put("/var/bin/plot", 0755, 0, "echo\n");
    CHECK_EQ(look("cc", 3), BYNAME_NATIVE);             // in every build: never a shell script
    CHECK(!strcmp(path, "/var/bin/cc"));
    CHECK(app(&sh, "cc"));
#if SOS_HAVE_NATIVE
    which_("cc", NULL);
    CHECK(!strcmp(said, "cc: /var/bin/cc (native)\n"));
    CHECK_EQ(names(""), 2);
    CHECK(has("cc") && has("plot"));
    as(SHELL_UID_ROOT, "root");                         // root's runs as root
    which_("closed", NULL);
    CHECK(!strcmp(said, "closed: /var/bin/closed (native)\n"));
    CHECK_EQ(names(""), 3);
    put("/var/bin/closed", 0640, 0, "\177ELF\x01");         // but not without a mark, as on Linux
    which_("closed", NULL);
    CHECK(!strcmp(said, "closed: /var/bin/closed (not marked to run)\n"));
    CHECK_EQ(names(""), 2);
    as(1000, "alice");
    gate_open = false;                                // closed: what root installed starts all the same
    which_("cc", "plot");
    CHECK(!strcmp(said, "cc: /var/bin/cc (native)\nplot: /var/bin/plot (sh)\n"));
    CHECK_EQ(names(""), 2);
    CHECK(has("cc") && has("plot"));
    put("/var/bin/closed", 0750, 0, "\177ELF\x01");       // root took it from her: that is what she hears of, not the gate
    which_("closed", NULL);
    CHECK(!strcmp(said, "closed: /var/bin/closed (can't be read: permission denied)\n"));
    put("/var/bin/closed", 0754, 0, "\177ELF\x01");
    which_("closed", NULL);
    CHECK(!strcmp(said, "closed: /var/bin/closed (not marked to run)\n"));
    CHECK_EQ(names(""), 2);
    put("/home/alice/bin/mine", 0755, 1000, "\177ELF\x01");       // her own: the gate's
    which_("mine", NULL);
    CHECK(!strcmp(said, "mine: /home/alice/bin/mine (native, not allowed: ls -l /sys/bin/native)\n"));
    CHECK_EQ(names(""), 2);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/cc", 0775), FS_OK);      // others can change it: not installed by root
    which_("cc", "plot");
    CHECK(!strcmp(said, "cc: /var/bin/cc (native, not allowed: ls -l /sys/bin/native)\n"
                        "plot: /var/bin/plot (sh)\n"));
    CHECK_EQ(gate_uid, 1000);
    CHECK_EQ(names(""), 1);
    CHECK(has("plot"));
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/cc", 0755), FS_OK);
    as(SHELL_UID_NOBODY, "");
    which_("cc", NULL);
    CHECK(!strcmp(said, "cc: /var/bin/cc (native, not allowed: ls -l /sys/bin/native)\n"));
#else
    which_("cc", "plot");
    CHECK(!strcmp(said, "cc: /var/bin/cc (native, not allowed: not in this firmware)\n"
                        "plot: /var/bin/plot (sh)\n"));
    CHECK_EQ(names(""), 1);                             // not offered: it can't run
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/cc", 0644), FS_OK);      // no mark would help it
    which_("cc", NULL);
    CHECK(!strcmp(said, "cc: /var/bin/cc (native, not allowed: not in this firmware)\n"));
    CHECK(has("plot"));
#endif
}

// As a run does: the gate asks about a file that could be opened to run.
TEST(which_gives_the_mark_before_the_gate) {
    bins();
    put("/home/alice/bin/nox", 0644, 1000, APP);
    gate_open = false;
    which_("nox", NULL);
    CHECK(!strcmp(said, "nox: /home/alice/bin/nox (not marked to run)\n"));
}

TEST(which_shows_a_long_path_whole) {
    bins();
    char name[220], full[300];
    memset(name, 'n', sizeof(name) - 1);
    name[sizeof(name) - 1] = '\0';
    snprintf(full, sizeof(full), "/home/alice/%s", name);
    put(full, 0644, 1000, APP);
    which_(full, NULL);
    char want[BYNAME_WHICH_MAX + 320];
    snprintf(want, sizeof(want), "%s: %s (not marked to run)\n", full, full);
    CHECK(!strcmp(said, want));
}

TEST(tab_looks_at_16_names_and_a_prefix_that_is_no_name_costs_nothing) {
    bins();
    char p[64];
    for (int i = 0; i < 40; i++) {
        snprintf(p, sizeof(p), "/var/bin/n%03d", i);
        put(p, 0755, 0, "echo\n");
    }
    found.n = 0;
    CHECK_EQ(shell_byname_names(&sh, "n", BYNAME_TAB_LIMIT, collect, &found, &more), BYNAME_TAB_LIMIT);
    CHECK(more);
    CHECK_EQ(names("-"), 0);
    CHECK(!more);
    CHECK_EQ(names("a/b"), 0);
    CHECK_EQ(names(".x"), 0);
}

TEST(which_looks_for_a_program) {
    bins();
    which_("tar", "nosuch");
    CHECK(!strcmp(said, "tar: not found\nnosuch: not found\n"));
    put("/var/bin/tar", 0755, 0, "\177ELF\x01");
    which_("tar", NULL);
    CHECK(!strncmp(said, "tar: /var/bin/tar (native", 25));
}
// `sudo less`, `sudo pkg`: root's rights, and so /var/bin alone, whatever the user has in their own bin.
TEST(a_sudo_line_takes_a_program_from_var_bin) {
    static const char *const names[] = {"less", "pkg"};
    for (unsigned i = 0; i < 2; i++) {
        char own[40], all[40];
        snprintf(own, sizeof(own), "/home/alice/bin/%s", names[i]);
        snprintf(all, sizeof(all), "/var/bin/%s", names[i]);
        bins();
        put(own, 0755, 1000, "\177ELF\x01");
        CHECK_EQ(look(names[i], 1), BYNAME_NATIVE);
        CHECK(!strcmp(path, own));
        sh.job.elevated = true;
        CHECK_EQ(look(names[i], 1), BYNAME_NOT);
        put(all, 0755, 0, "\177ELF\x01");
        sh.job.elevated = true;
        CHECK_EQ(look(names[i], 1), BYNAME_NATIVE);
        CHECK(!strcmp(path, all));
        sh.job.elevated = false;
    }
}

// A Lua script by its name: found, and told from others, but nothing offers it (`lua <file>` starts it).
TEST(which_says_that_there_is_no_lua) {
    bins();
    put("/var/bin/plot", 0755, 0, LUA);
    which_("plot", NULL);
    CHECK(!strcmp(said, "plot: /var/bin/plot (lua, not allowed: this image has no Lua)\n"));
    CHECK_EQ(names(""), 0);
    as(SHELL_UID_ROOT, "root");
    which_("plot", NULL);
    CHECK(!strcmp(said, "plot: /var/bin/plot (lua, not allowed: this image has no Lua)\n"));
}

#if !SOS_HAVE_NATIVE
TEST_MAIN(
    RUN(which_says_that_there_is_no_lua);
    RUN(which_looks_for_a_program);
    RUN(a_big_directory_gives_64_names_and_says_more);
    RUN(only_the_entries_with_the_prefix_cost_a_read);
    RUN(an_installed_program_is_one_in_var_bin_that_comes_first);
    RUN(a_program_in_the_old_format_is_no_script);
    RUN(a_program_that_root_installed_passes_the_gate);
    RUN(help_wraps_its_rows_and_marks_a_cut_list);
    RUN(tab_looks_at_16_names_and_a_prefix_that_is_no_name_costs_nothing);
)
#else
TEST_MAIN(
    RUN(which_says_that_there_is_no_lua);
    RUN(which_looks_for_a_program);
    RUN(a_sudo_line_takes_a_program_from_var_bin);
    RUN(a_file_in_var_bin_is_found_and_read_by_its_first_line);
    RUN(a_users_bin_comes_first_and_a_roots_home_is_never_looked_in);
    RUN(only_a_regular_file_counts);
    RUN(a_directory_the_user_cannot_search_is_passed_over);
    RUN(a_file_found_but_not_readable_stops_the_search_with_the_reason);
    RUN(a_word_with_a_slash_is_relative_to_the_working_directory);
    RUN(no_card_or_a_card_that_is_not_adopted_is_no_place_to_look);
    RUN(a_users_bin_is_searched_only_while_the_home_is_theirs);
    RUN(a_word_that_cannot_be_a_name_does_not_touch_the_card);
    RUN(which_answers_for_the_caller);
    RUN(which_says_when_a_program_is_not_allowed_for_the_caller);
    RUN(which_searches_as_the_command_line_does);
    RUN(which_without_a_card_still_answers_for_built_ins);
    RUN(names_are_what_the_caller_may_run_and_see);
    RUN(names_never_mount_a_card_and_need_one_adopted);
    RUN(a_big_directory_gives_64_names_and_says_more);
    RUN(only_the_entries_with_the_prefix_cost_a_read);
    RUN(a_program_runs_as_root_for_root_so_which_and_tab_ask_for_root);
    RUN(an_installed_program_is_one_in_var_bin_that_comes_first);
    RUN(a_program_in_the_old_format_is_no_script);
    RUN(sudo_looks_where_root_does); RUN(a_program_that_root_installed_passes_the_gate);
    RUN(which_gives_the_mark_before_the_gate);
    RUN(which_shows_a_long_path_whole);
    RUN(tab_looks_at_16_names_and_a_prefix_that_is_no_name_costs_nothing);
    RUN(a_program_is_told_by_its_first_bytes_for_the_words_after_it);
    RUN(the_file_beside_an_app_says_what_tab_offers);
    RUN(help_lists_the_apps_sorted_without_built_ins);
    RUN(help_wraps_its_rows_and_marks_a_cut_list);
    RUN(help_says_nothing_with_no_card_or_no_apps);
)
#endif
