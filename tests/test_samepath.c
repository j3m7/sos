// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Moving a directory into itself (#492, audit F058/F059/F078), through the file layer over its
// card in memory (src/fs/fs_mem.c), and over ext4 as test_samepath_ext4 (tests/fs_mem_ext4.c).
// src/files/samepath.c compares the source and the destination by what the card says they name; mv
// (src/files/files.c) and SFTP rename (src/ssh/sftp_fs.c), run here for real, refuse a directory
// moved into itself, a file onto itself and a path past the buffers before the card sees them.
// The buffers hold the file layer's longest path, 511 bytes (#1427, tests/longtree.h): SFTP
// renames such paths.
// A download put in place (src/script/script_host.c, core 0) asks the same samepath_move(); it has no host build.
// Every lookup is the caller's credential's (permissions.md §8).
//
// Both cards keep ext4's rules: a name is its bytes, so another case or a trailing dot names
// another entry, not this one (docs/design/ext4.md §18); samepath.c compares paths, and the
// card's identities (fs_stat_t.id) for one file under two names (§17, step 7).

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "files/files.h"
#include "files/path.h"
#include "files/samepath.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include "fs_own.h"
#include "longtree.h"
#include "test.h"
#ifdef SOS_EXT4_TWIN_TEST
#include <ext4.h>
#endif

// --- what files.c and sftp_fs.c use besides the layer --------------------------------------------

static char out[2048];
static size_t out_len;
static int failed_calls;

uint64_t time_us_64(void) {
    return 0;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }

void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    if (out_len + len >= sizeof(out))
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    shell_write(sh, buf, len);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_write(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_write(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed_calls++;
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#include "shell_pipe_stub.h"

int shell_write_space(shell_t *sh) { (void)sh; return 1024; }

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (int steps = 1; step(sh, arg, false); steps++)
        if (steps >= 100000) {
            CHECK(!"the job never ended");
            return;
        }
}

// --- helpers -------------------------------------------------------------------------------------

static const shell_io_t io_console = {.name = "console", .console = true};
static shell_t sh;

static bool exists(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

// A file's size, or -1 with none there.
static long long card_size(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK && st.kind == FS_KIND_FILE ? (long long)st.size
                                                                              : -1;
}

// `mv`/`cp` with two words, as the shell runs it (cwd as given); returns its output.
static const char *run(const char *cmd, const char *cwd, const char *a, const char *b) {
    out_len = 0;
    out[0] = '\0';
    snprintf(sh.cwd, sizeof(sh.cwd), "%s", cwd);
    char w0[8], w1[128], w2[128];
    snprintf(w0, sizeof(w0), "%s", cmd);
    snprintf(w1, sizeof(w1), "%s", a);
    snprintf(w2, sizeof(w2), "%s", b);
    char *argv[] = {w0, w1, w2, NULL};
    for (const shell_cmd_t *c = files_commands; c->name; c++)
        if (!strcmp(c->name, cmd)) {
            c->runv(&sh, 3, argv);
            return out;
        }
    CHECK(!"no such command");
    return out;
}

static void put(const char *path, size_t n) {
    char buf[128];
    memset(buf, 'x', sizeof(buf));
    CHECK(n <= sizeof(buf));
    CHECK_EQ(fs_mem_put(path, buf, n), FS_OK);
    own_under(FS_UID_NOBODY, path, "/");               // the tree is the test user's own
}

static void dir(const char *path) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    own_under(FS_UID_NOBODY, path, "/");
}

// The tree every test starts from: /a/x/f, /docs/n.txt, /d, /other, /LongDirectoryName/f.
static void card(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    dir("/a");
    dir("/a/x");
    put("/a/x/f", 100);
    dir("/docs");
    put("/docs/n.txt", 50);
    dir("/d");
    dir("/other");
    dir("/LongDirectoryName");
    put("/LongDirectoryName/f", 10);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    failed_calls = 0;
}

static bool tree_intact(void) {
    return exists("/a/x/f") && exists("/docs/n.txt") && exists("/d") &&
           exists("/LongDirectoryName/f");
}

// --- tests ---------------------------------------------------------------------------------------

TEST(paths_compared_as_stored) {
    card();
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/a/b"), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/a/x/y"), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/a/x"), SAMEPATH_INSIDE);         // an existing subdirectory
    CHECK_EQ(samepath_move(&FS_USER, "/", "/x"), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move(&FS_USER, "/d", "/d"), SAMEPATH_SAME);
    CHECK_EQ(samepath_move(&FS_USER, "/docs/n.txt", "/docs/n.txt"), SAMEPATH_SAME);
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/other/a"), SAMEPATH_APART);
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/ab"), SAMEPATH_APART);           // a prefix, not a parent
    CHECK_EQ(samepath_move(&FS_USER, "/docs/n.txt", "/docs/n.txt/x"), SAMEPATH_APART);   // below a file
    CHECK_EQ(samepath_move(&FS_USER, "/nosuch", "/nosuch/x"), SAMEPATH_APART);    // the rename says why
    // Another case or a trailing dot is another name: nothing of /a, nor /a itself.
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/A/b"), SAMEPATH_APART);
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/a./b"), SAMEPATH_APART);
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/A"), SAMEPATH_APART);
    CHECK_EQ(samepath_move(&FS_USER, "/docs/n.txt", "/docs/N.TXT"), SAMEPATH_APART);
    char longp[600] = "/a/";                 // past the 511 bytes: paths_at_the_limit has the edge
    memset(longp + 3, 'z', sizeof(longp) - 4);
    longp[sizeof(longp) - 1] = '\0';
    CHECK_EQ(samepath_move(&FS_USER, "/a", longp), SAMEPATH_TOO_LONG);
    char st[256];
    CHECK(samepath_stored("/docs/n.txt", st, sizeof(st)) && !strcmp(st, "/docs/n.txt"));
    CHECK(samepath_stored("/docs/new/x", st, sizeof(st)) && !strcmp(st, "/docs/new/x"));
    CHECK(samepath_stored("/Docs/new", st, sizeof(st)) && !strcmp(st, "/Docs/new"));
    CHECK(samepath_stored("/", st, sizeof(st)) && !strcmp(st, "/"));
    CHECK(!samepath_stored("/docs/n.txt", st, 5));                  // doesn't fit
    CHECK(tree_intact());
}

TEST(mv_and_cp) {
    card();
    CHECK(!strcmp(run("mv", "/", "/a", "/a/b"), "mv: /a: can't move a directory into itself\n"));
    CHECK(!strcmp(run("mv", "/", "a", "a/x"), "mv: a: can't move a directory into itself\n"));
    CHECK(!strcmp(run("mv", "/a", "/", "x"), "mv: /: can't move a directory into itself\n"));
    CHECK(!strcmp(run("mv", "/", "d", "d"), "mv: d: source and destination are the same\n"));
    CHECK(!strcmp(run("mv", "/a", "/a", "."), "mv: /a: source and destination are the same\n"));
    CHECK(!strcmp(run("mv", "/a/x", "/a", ".."), "mv: /a: source and destination are the same\n"));
    CHECK_EQ(failed_calls, 6);
    CHECK(strstr(run("mv", "/", "docs/n.txt", "docs/n.txt/x"), "into itself") == NULL);
    CHECK_EQ(failed_calls, 7);                                      // the card's own error
    CHECK(strstr(run("mv", "/", "a", "A/b"), "into itself") == NULL);  // no /A: the card says so
    CHECK_EQ(failed_calls, 8);
    CHECK(tree_intact());
    // Another case is another name: the directory is moved to it, not into itself.
    CHECK(!strcmp(run("mv", "/", "docs", "Docs"), ""));
    CHECK(exists("/Docs/n.txt") && !exists("/docs") && !exists("/Docs/docs"));
    // Into another directory still works.
    CHECK(!strcmp(run("mv", "/", "a", "other"), ""));
    CHECK(exists("/other/a/x/f") && !exists("/a"));
    CHECK_EQ(failed_calls, 8);
    // cp onto itself is the same file, named through another directory too.
    CHECK(!strcmp(run("cp", "/", "/Docs/n.txt", "/Docs/n.txt"),
                  "cp: source and destination are the same\n"));
    CHECK(!strcmp(run("cp", "/Docs", "n.txt", "/other/../Docs/n.txt"),
                  "cp: source and destination are the same\n"));
    CHECK_EQ(failed_calls, 10);
    CHECK(exists("/Docs/n.txt"));
    fs_stat_t st;
    CHECK(fs_stat(&FS_SYSTEM, "/Docs/n.txt", &st) == FS_OK && st.size == 50);
}

TEST(sftp_rename_refuses_into_itself) {
    card();
    CHECK_EQ(sftp_fs_rename("/a", "/a/b"), -1);
    CHECK_EQ(sftp_fs_rename("/a", "/a/x/y"), -1);
    CHECK_EQ(sftp_fs_rename("/a", "/a/x"), -1);
    CHECK_EQ(sftp_fs_rename("/d", "/d"), 0);                       // onto itself: nothing, as rename(2)
    CHECK(tree_intact());
    CHECK_EQ(sftp_fs_rename("/docs", "/DOCS"), 0);                  // another name
    CHECK(exists("/DOCS/n.txt") && !exists("/docs"));
    CHECK_EQ(sftp_fs_rename("/a", "/other/a"), 0);
    CHECK(exists("/other/a/x/f"));
}

// The tree of tests/longtree.h below the card's own, its entries the session's ("nobody"), as
// card()'s are. Each directory by its own path: own_under() takes paths of up to 255 bytes.
static void long_card(longtree_t *t) {
    card();
    longtree_long(t, false);
    own_paths(FS_UID_NOBODY, "/t", "/t/short", t->a, t->b, t->file, t->empty, NULL);
}

// `path` with one more byte, `c`, at its end.
static const char *one_more(const char *path, char c) {
    static char p[LONGTREE_PATH];
    size_t n = strlen(path);
    CHECK(n + 2 <= sizeof(p));
    memcpy(p, path, n);
    p[n] = c;
    p[n + 1] = '\0';
    return p;
}

// The most of a tree path a respelling below takes: with its separators it fits LONGTREE_PATH,
// which the compiler's format check wants to see.
enum { LONGTREE_SPELL = LONGTREE_PATH - 8 };

// A path of 511 bytes, the longest the file layer takes (#1427), is compared whole, however it
// is spelled. One of 512 is too long, as stored: it is never taken for the entry its first 511
// bytes name.
TEST(paths_at_the_limit) {
    longtree_t t;
    long_card(&t);
    CHECK_EQ(samepath_move(&FS_USER, t.file, t.file), SAMEPATH_SAME);
    CHECK_EQ(samepath_move(&FS_USER, t.empty, t.empty), SAMEPATH_SAME);
    CHECK_EQ(samepath_move(&FS_USER, t.file, t.empty), SAMEPATH_APART);    // the last name differs
    CHECK_EQ(samepath_move(&FS_USER, t.a, t.file), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move(&FS_USER, t.b, t.empty), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move(&FS_USER, "/t", t.empty), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move(&FS_USER, t.empty, t.b), SAMEPATH_APART);       // above, not below
    CHECK_EQ(samepath_move(&FS_USER, t.file, "/d"), SAMEPATH_APART);
    // Spelled with more separators the path as sent is longer; as stored it is the same 511.
    char spelled[LONGTREE_PATH];
    snprintf(spelled, sizeof(spelled), "//t//%.*s//", LONGTREE_SPELL, t.file + 3);
    CHECK_EQ(strlen(spelled), 515);
    CHECK_EQ(samepath_move(&FS_USER, spelled, t.file), SAMEPATH_SAME);
    CHECK_EQ(samepath_move(&FS_USER, t.file, spelled), SAMEPATH_SAME);
    snprintf(spelled, sizeof(spelled), "/t//%.*s/", LONGTREE_SPELL, t.a + 3);
    CHECK_EQ(samepath_move(&FS_USER, spelled, t.empty), SAMEPATH_INSIDE);
    char st[LONGTREE_PATH];
    snprintf(spelled, sizeof(spelled), "//t//%.*s//", LONGTREE_SPELL, t.file + 3);
    CHECK(samepath_stored(spelled, st, 512) && !strcmp(st, t.file));
    CHECK(!samepath_stored(spelled, st, 511));                             // no room for its end
    // 512 bytes: the file's path and one byte, and a name of its own beside it.
    const char *over = one_more(t.file, 'f');
    CHECK_EQ(strlen(over), 512);
    CHECK_EQ(samepath_move(&FS_USER, t.file, over), SAMEPATH_TOO_LONG);    // not "the same"
    CHECK_EQ(samepath_move(&FS_USER, over, t.file), SAMEPATH_TOO_LONG);
    CHECK_EQ(samepath_move(&FS_USER, t.a, over), SAMEPATH_TOO_LONG);       // nor "inside"
    CHECK_EQ(samepath_move(&FS_USER, "/d", over), SAMEPATH_TOO_LONG);
    samepath_stat_t ss, ds;
    CHECK_EQ(samepath_move_stat(&FS_USER, t.file, over, &ss, &ds), SAMEPATH_TOO_LONG);
    CHECK(!ss.found && !ds.found);
    CHECK(!samepath_stored(over, st, 512));
    CHECK(samepath_stored(over, st, 513) && !strcmp(st, over));            // the caller's own room
    CHECK(tree_intact() && exists(t.file) && exists(t.empty));
}

// SFTP's rename (src/ssh/sftp_fs.c) with one name or both at 511 bytes, and what it refuses.
TEST(sftp_rename_at_the_limit) {
    longtree_t t;
    long_card(&t);
    char moved[LONGTREE_PATH], back[LONGTREE_PATH];
    strcpy(moved, t.b);
    longtree_name(moved, 'm', 106);                                 // 511 bytes, beside the file
    CHECK_EQ(strlen(moved), 511);
    CHECK_EQ(sftp_fs_rename(t.file, t.file), 0);                    // onto itself: nothing
    CHECK(exists(t.file));
    CHECK_EQ(sftp_fs_rename(t.file, moved), 0);                     // both long
    CHECK(exists(moved) && !exists(t.file));
    CHECK_EQ(sftp_fs_rename(moved, "/d/f"), 0);                     // the source long
    CHECK(exists("/d/f") && !exists(moved));
    CHECK_EQ(sftp_fs_rename("/d/f", t.file), 0);                    // the destination long
    CHECK(exists(t.file) && !exists("/d/f"));
    CHECK_EQ(card_size(t.file), LONGTREE_FILE);
    // Onto a file that is there: refused, both as they were (SFTP's rename replaces nothing).
    CHECK_EQ(sftp_fs_rename("/docs/n.txt", t.file), -1);
    CHECK_EQ(sftp_fs_rename(t.file, "/docs/n.txt"), -1);
    CHECK_EQ(card_size(t.file), LONGTREE_FILE);
    CHECK_EQ(card_size("/docs/n.txt"), 50);
    // A directory into itself, the destination at 511 bytes: refused, the tree kept.
    strcpy(back, t.empty);
    CHECK_EQ(sftp_fs_rename(t.a, t.empty), -1);
    CHECK_EQ(sftp_fs_rename(t.b, moved), -1);
    CHECK_EQ(sftp_fs_rename("/t", moved), -1);
    CHECK(exists(t.file) && exists(back) && !exists(moved));
    // 512 bytes, either name: refused, and no entry of the first 511 bytes' name is made, moved
    // or replaced.
    const char *over = one_more(moved, 'm');
    CHECK_EQ(strlen(over), 512);
    CHECK_EQ(sftp_fs_rename(t.file, over), -1);
    CHECK(exists(t.file) && !exists(moved));
    CHECK_EQ(sftp_fs_rename("/docs/n.txt", over), -1);
    CHECK(exists("/docs/n.txt") && !exists(moved));
    over = one_more(t.file, 'f');
    CHECK_EQ(sftp_fs_rename(over, "/d/g"), -1);
    CHECK(exists(t.file) && !exists("/d/g"));
    CHECK_EQ(card_size(t.file), LONGTREE_FILE);
    CHECK(tree_intact());
}

// samepath_move_stat() answers as samepath_move() does, and what it hands back is what fs_stat()
// says (#1011): the caller may use it instead of looking the path up again.
static void stat_as_lookup(const char *path, const samepath_stat_t *st) {
    if (!strcmp(path, "/")) {
        CHECK(st->found && st->st.kind == FS_KIND_DIR);
        return;
    }
    fs_stat_t fi;
    bool there = fs_stat(&FS_SYSTEM, path, &fi) == FS_OK;
    CHECK_EQ(st->found, there);
    if (there && st->found) {
        CHECK(!strcmp(st->st.name, fi.name));
        CHECK_EQ(st->st.kind, fi.kind);
        CHECK(st->st.size == fi.size);
    }
}

TEST(stat_is_what_lookup_says) {
    card();
    static const char *const paths[] = {
        "/", "/a", "/A", "/a.", "/a/x", "/a/x/f", "/A/X/F", "/a/x/f/g", "/a/nosuch",
        "/nosuch", "/nosuch/x", "/docs/n.txt", "/DOCS/N.TXT", "/d", "/other", "/ab",
        "/LongDirectoryName", "/longdirectoryname/F", "/LongDirectoryName/f",
    };
    size_t n = sizeof(paths) / sizeof(paths[0]);
    for (size_t i = 0; i < n; i++)
        for (size_t j = 0; j < n; j++) {
            samepath_stat_t ss, ds;
            samepath_t r = samepath_move_stat(&FS_USER, paths[i], paths[j], &ss, &ds);
            CHECK_EQ(r, samepath_move(&FS_USER, paths[i], paths[j]));
            stat_as_lookup(paths[i], &ss);
            stat_as_lookup(paths[j], &ds);
            CHECK_EQ(samepath_move_stat(&FS_USER, paths[i], paths[j], NULL, &ds), r);
            CHECK_EQ(samepath_move_stat(&FS_USER, paths[i], paths[j], &ss, NULL), r);
        }
    char longp[600] = "/a/";
    memset(longp + 3, 'z', sizeof(longp) - 4);
    longp[sizeof(longp) - 1] = '\0';
    samepath_stat_t ss, ds;
    CHECK_EQ(samepath_move_stat(&FS_USER, "/a", longp, &ss, &ds), SAMEPATH_TOO_LONG);
    CHECK(!ss.found && !ds.found);
    CHECK(tree_intact());
}

// Each path looked up once (#1011): every lookup is a read on the card (over ext4 a hash lookup).
// samepath_move() looks each of its two paths up once, whole, and mv uses what it found instead
// of looking again. The counts are the card's stats.
static unsigned stats_of(void (*fn)(void)) {
    unsigned s0 = fs_mem_calls(FS_MEM_STAT);
    unsigned o0 = fs_mem_calls(FS_MEM_OPEN) + fs_mem_calls(FS_MEM_OPENDIR);
    fn();
    // nor a lookup made another way: no file or directory opened to look
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN) + fs_mem_calls(FS_MEM_OPENDIR) - o0, 0);
    return fs_mem_calls(FS_MEM_STAT) - s0;
}
static void hit_miss(void) { CHECK_EQ(samepath_move(&FS_USER, "/big/f0039", "/big/new"), SAMEPATH_APART); }
static void hit_hit(void) { CHECK_EQ(samepath_move(&FS_USER, "/big/f0039", "/big/f0000"), SAMEPATH_APART); }
static void mv_hit_miss(void) { CHECK(!strcmp(run("mv", "/big", "f0039", "new"), "")); }

TEST(each_path_is_looked_up_once) {
    card();
    dir("/big");
    for (int i = 0; i < 40; i++) {         // the counts don't depend on the size
        char name[32];
        snprintf(name, sizeof(name), "/big/f%04d", i);
        put(name, 1);
    }
    CHECK_EQ(stats_of(hit_miss), 2);       // each path, once
    CHECK_EQ(stats_of(hit_hit), 2);
    CHECK_EQ(stats_of(mv_hit_miss), 2);     // mv takes samepath's look, not its own again
    CHECK(exists("/big/new") && !exists("/big/f0039"));
}

#ifdef SOS_EXT4_TWIN_TEST
// One file under two names (a hard link, as a computer makes them; SOS makes none): the same
// inode, so the same entry. mv and cp refuse it as the same file rather than replace one name
// with the other (which would leave neither, or truncate it).
TEST(one_inode_under_two_names_is_the_same) {
    card();
    CHECK_EQ(ext4_flink("/docs/n.txt", "/other/m.txt"), EOK);
    CHECK_EQ(samepath_move(&FS_USER, "/docs/n.txt", "/other/m.txt"), SAMEPATH_SAME);
    CHECK_EQ(samepath_move(&FS_USER, "/other/m.txt", "/docs/n.txt"), SAMEPATH_SAME);
    CHECK_EQ(samepath_move(&FS_USER, "/docs/n.txt", "/other/x.txt"), SAMEPATH_APART);
    CHECK(!strcmp(run("mv", "/", "docs/n.txt", "other/m.txt"),
                  "mv: docs/n.txt: source and destination are the same\n"));
    CHECK(!strcmp(run("cp", "/", "docs/n.txt", "other/m.txt"),
                  "cp: source and destination are the same\n"));
    fs_stat_t st;
    CHECK(fs_stat(&FS_SYSTEM, "/docs/n.txt", &st) == FS_OK && st.size == 50);
    CHECK(fs_stat(&FS_SYSTEM, "/other/m.txt", &st) == FS_OK && st.size == 50);
}
#endif

// The lookups are the caller's (docs/design/permissions.md §8): on a card that isn't adopted the
// layer refuses every ordinary credential's fs_stat(), so root finds /a and the move into itself,
// and a user, or "nobody", finds no source and leaves the refusal to the rename.
TEST(looked_up_as_the_caller) {
    card();
    static const fs_cred_t alice = { .uid = 1000, .gid = 1000, .owner = FS_OWNER_CORE0 };
    CHECK_EQ(samepath_move(&alice, "/a", "/a/b"), SAMEPATH_INSIDE);    // an adopted card's rules
    fs_set_card_owners(FS_OWNERS_NONE);
    CHECK_EQ(samepath_move(&FS_ROOT, "/a", "/a/b"), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move(&alice, "/a", "/a/b"), SAMEPATH_APART);
    CHECK_EQ(samepath_move(&FS_USER, "/a", "/a/b"), SAMEPATH_APART);
    fs_set_card_owners(FS_OWNERS_UNSET);
}

TEST_MAIN(
    RUN(paths_compared_as_stored);
    RUN(mv_and_cp);
    RUN(sftp_rename_refuses_into_itself);
    RUN(paths_at_the_limit);
    RUN(sftp_rename_at_the_limit);
    RUN(stat_is_what_lookup_says);
    RUN(each_path_is_looked_up_once);
    RUN(looked_up_as_the_caller);
#ifdef SOS_EXT4_TWIN_TEST
    RUN(one_inode_under_two_names_is_the_same);
#endif
)
