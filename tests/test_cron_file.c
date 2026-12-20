// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/cron/cron_file.c: cron_port.h's files (/var/conf/cron.tab and its .part and .old) through
// the file layer, over its card in memory (src/fs/fs_mem.c) and, as its twin, over ext4: each
// call's result as cron.c reads it (a length, CRON_FILE_NONE, -1 with its words, NULL or why a
// write failed), and the cred every call asks with, FS_ROOT (the table is the console's, in
// protected /var/conf).

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cron/cron_port.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"

#include "test.h"

#define TAB "/var/conf/cron.tab"

static bool card = true;
bool sdcard_mounted(void) {
    return card;
}
uint32_t sdcard_generation(void) {
    return 1;
}

// Every cred cron_file.c gives the layer: the calls that name a path, wrapped (-Wl,--wrap).
static unsigned calls, console_calls;

static void asked(const fs_cred_t *who) {
    calls++;
    if (who == &FS_ROOT)
        console_calls++;
}

fs_err_t __real_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t __wrap_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags);
fs_err_t __wrap_fs_open(fs_file_t *f, const fs_cred_t *who, const char *path, unsigned flags) {
    asked(who);
    return __real_fs_open(f, who, path, flags);
}
fs_err_t __real_fs_mkdir(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_mkdir(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_mkdir(const fs_cred_t *who, const char *path) {
    asked(who);
    return __real_fs_mkdir(who, path);
}
fs_err_t __real_fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t __wrap_fs_rename(const fs_cred_t *who, const char *from, const char *to, unsigned flags);
fs_err_t __wrap_fs_rename(const fs_cred_t *who, const char *from, const char *to,
                          unsigned flags) {
    asked(who);
    return __real_fs_rename(who, from, to, flags);
}
fs_err_t __real_fs_remove(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_remove(const fs_cred_t *who, const char *path);
fs_err_t __wrap_fs_remove(const fs_cred_t *who, const char *path) {
    asked(who);
    return __real_fs_remove(who, path);
}

// An empty card, mounted, the layer on it.
static void fresh(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    card = true;
    calls = console_calls = 0;
}

// What path holds, read straight from the card: its length, or -1 if it isn't there.
static int on_card(const char *path, char *buf, size_t size) {
    size_t n = 0;
    if (fs_mem_get(path, buf, size, &n) != FS_OK)
        return -1;
    return (int)n;
}

// A directory made beside cron_file.c, not counted among its calls.
static void dir(const char *path) {
    unsigned c = calls, cc = console_calls;
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    calls = c;
    console_calls = cc;
}

TEST(read_missing) {
    fresh();
    char buf[64];
    const char *why = NULL;
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), CRON_FILE_NONE);     // no /var
    CHECK(why == NULL);
    dir("/var");
    dir("/var/conf");
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), CRON_FILE_NONE);     // no file
    CHECK(why == NULL);
    // A directory by the name reads as no file (the layer says FS_ISDIR for it).
    dir(TAB);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), CRON_FILE_NONE);
    CHECK(why == NULL);
}

TEST(write_and_read) {
    fresh();
    const char *text = "1 on every day at 03:15 echo hi\n";
    CHECK(cron_port_write(TAB, text, strlen(text)) == NULL);          // /var and /var/conf made
    char buf[128];
    CHECK_EQ(on_card(TAB, buf, sizeof(buf)), (int)strlen(text));
    CHECK(!memcmp(buf, text, strlen(text)));
    const char *why = NULL;
    memset(buf, 0, sizeof(buf));
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), (int)strlen(text));
    CHECK(!strcmp(buf, text));
    // Written again, shorter: the file is emptied first.
    CHECK(cron_port_write(TAB, "x\n", 2) == NULL);
    CHECK_EQ(on_card(TAB, buf, sizeof(buf)), 2);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), 2);
    // Empty.
    CHECK(cron_port_write(TAB, "", 0) == NULL);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), 0);
    CHECK(why == NULL);
}

static unsigned mode_of(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK ? st.mode & 07777u : 0xffffu;
}

// The table is private (permissions.md §5: 0600): written so, and a .part takes the mode of the
// table it is renamed over, 0600 for a new one.
TEST(the_table_is_private) {
    fresh();
    CHECK(cron_port_write(TAB, "x\n", 2) == NULL);
    CHECK_EQ(mode_of(TAB), 0600u);
    CHECK(cron_port_write(TAB ".part", "y\n", 2) == NULL);
    CHECK_EQ(mode_of(TAB ".part"), 0600u);
    CHECK_EQ(fs_set_mode(&FS_ROOT, TAB, 0640), FS_OK);            // root chose another
    CHECK(cron_port_write(TAB ".part", "z\n", 2) == NULL);
    CHECK_EQ(mode_of(TAB ".part"), 0640u);
}

TEST(read_too_long) {
    fresh();
    CHECK(cron_port_write(TAB, "0123456789", 10) == NULL);
    char buf[16];
    const char *why = NULL;
    CHECK_EQ(cron_port_read(TAB, buf, 9, &why), -1);
    CHECK(why && !strcmp(why, "too long"));
    why = NULL;
    CHECK_EQ(cron_port_read(TAB, buf, 10, &why), 10);
    CHECK(why == NULL);
}

TEST(write_refused) {
    fresh();
    CHECK(cron_port_write(TAB, "x\n", 2) == NULL);
    card = false;
    const char *why = cron_port_write(TAB, "y\n", 2);
    CHECK(why && !strcmp(why, "no card"));
    fresh();
    // /var a file: its mkdir says it exists, so /var/conf is the one that can't be made.
    CHECK_EQ(fs_mem_put("/var", "", 0), FS_OK);
    why = cron_port_write(TAB, "x\n", 2);
    CHECK(why && !strcmp(why, "/var/conf can't be made"));
    // The target a directory: it can't be opened to write.
    fresh();
    dir("/var");
    dir("/var/conf");
    dir(TAB);
    why = cron_port_write(TAB, "x\n", 2);
    CHECK(why && !strcmp(why, "can't be written"));
}

TEST(rename_and_unlink) {
    fresh();
    CHECK_EQ(cron_port_rename(TAB ".part", TAB), CRON_FILE_NONE);     // no /var
    CHECK_EQ(cron_port_unlink(TAB ".old"), CRON_FILE_NONE);
    CHECK(cron_port_write(TAB ".part", "new\n", 4) == NULL);
    CHECK_EQ(cron_port_rename(TAB, TAB ".old"), CRON_FILE_NONE);      // no cron.tab
    CHECK_EQ(cron_port_unlink(TAB ".old"), CRON_FILE_NONE);
    CHECK_EQ(cron_port_rename(TAB ".part", TAB), 0);
    char buf[16];
    CHECK_EQ(on_card(TAB, buf, sizeof(buf)), 4);
    CHECK_EQ(on_card(TAB ".part", buf, sizeof(buf)), -1);
    // A name that is taken: -1.
    CHECK(cron_port_write(TAB ".part", "newer\n", 6) == NULL);
    CHECK_EQ(cron_port_rename(TAB ".part", TAB), -1);
    CHECK_EQ(on_card(TAB, buf, sizeof(buf)), 4);
    CHECK_EQ(cron_port_unlink(TAB ".part"), 0);
    CHECK_EQ(on_card(TAB ".part", buf, sizeof(buf)), -1);
    // A directory that isn't empty can't be removed: -1.
    CHECK_EQ(cron_port_unlink("/var/conf"), -1);
}

// The table is the console's: every call asks as FS_ROOT, which may change /var/conf.
TEST(asks_as_console) {
    fresh();
    char buf[16];
    const char *why = NULL;
    CHECK(cron_port_write(TAB ".part", "1\n", 2) == NULL);
    CHECK_EQ(cron_port_rename(TAB, TAB ".old"), CRON_FILE_NONE);
    CHECK_EQ(cron_port_rename(TAB ".part", TAB), 0);
    CHECK_EQ(cron_port_unlink(TAB ".old"), CRON_FILE_NONE);
    CHECK_EQ(cron_port_read(TAB, buf, sizeof(buf), &why), 2);
    CHECK_EQ(calls, 7u);                // mkdir twice, open, rename twice, remove, open
    CHECK_EQ(console_calls, calls);
    // As an SSH session the same change is refused: the cred is what lets cron write here.
    CHECK_EQ(fs_remove(&FS_USER, TAB), FS_ACCES);
}

// A script an entry names is tested as the runner, "nobody" (cron.c's add check, and the run's own
// open): read and execute, whatever the path; each directory on the way needs search. Root's
// bit-free file isn't "run" for anyone.
static void script(const char *path, uint16_t owner, unsigned mode) {
    CHECK_EQ(fs_mem_put(path, "echo\n", 5), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, owner, owner), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, (uint16_t)mode), FS_OK);
}

TEST(a_script_is_tested_as_the_runner) {
    fresh();
    const char *why;
    script("/home/alice/job.sh", 1000, 0755);
    CHECK(cron_port_may_run(&FS_USER, "/home/alice/job.sh") == NULL);           // marked for others
    CHECK(cron_port_may_run(&FS_USER, "/tmp/job.sh") != NULL);                  // not there
    script("/home/alice/plain.sh", 1000, 0644);
    why = cron_port_may_run(&FS_USER, "/home/alice/plain.sh");
    CHECK(why && !strcmp(why, "not marked to run: chmod +x"));
    script("/home/alice/mine.sh", 1000, 0700);                        // alice's, not for nobody
    why = cron_port_may_run(&FS_USER, "/home/alice/mine.sh");
    CHECK(why && !strcmp(why, "permission denied"));
    script("/home/alice/exec-only.sh", 1000, 0711);                   // no read: nothing to run
    why = cron_port_may_run(&FS_USER, "/home/alice/exec-only.sh");
    CHECK(why && !strcmp(why, "permission denied"));
    script("/var/conf/boot.sh", 0, 0755);                             // root's, marked: any path
    CHECK(cron_port_may_run(&FS_USER, "/var/conf/boot.sh") == NULL);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home/alice", 0700), FS_OK);    // closed to others
    why = cron_port_may_run(&FS_USER, "/home/alice/job.sh");
    CHECK(why && !strcmp(why, "permission denied"));
}

// An entry's script is tested as the entry's user (permissions.md §3, §8.1): alice's own file is
// hers to run and not nobody's, root's reaches whatever is marked, and a file hers marks for
// others runs for bob, who is none of hers.
TEST(a_script_is_tested_as_the_entrys_user) {
    fresh();
    const fs_cred_t alice = {.uid = 1000, .gid = 1000}, bob = {.uid = 1001, .gid = 1001};
    const char *why;
    script("/home/alice/mine.sh", 1000, 0700);                        // alice's, private
    CHECK(cron_port_may_run(&alice, "/home/alice/mine.sh") == NULL);
    why = cron_port_may_run(&bob, "/home/alice/mine.sh");
    CHECK(why && !strcmp(why, "permission denied"));
    CHECK(cron_port_may_run(&FS_ROOT, "/home/alice/mine.sh") == NULL); // root's flag reads it
    script("/home/alice/plain.sh", 1000, 0644);                       // not marked: not even hers
    why = cron_port_may_run(&alice, "/home/alice/plain.sh");
    CHECK(why && !strcmp(why, "not marked to run: chmod +x"));
    script("/home/alice/shared.sh", 1000, 0755);
    CHECK(cron_port_may_run(&bob, "/home/alice/shared.sh") == NULL);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home/alice", 0700), FS_OK);    // her directory closes
    CHECK(cron_port_may_run(&alice, "/home/alice/shared.sh") == NULL);
    why = cron_port_may_run(&bob, "/home/alice/shared.sh");
    CHECK(why && !strcmp(why, "permission denied"));
}

// Slurps path as FS_ROOT into buf: its length, or -1.
static int slurp(const char *path, char *buf, size_t size) {
    fs_file_t f;
    if (__real_fs_open(&f, &FS_ROOT, path, FS_O_READ) != FS_OK)
        return -1;
    size_t got = 0;
    fs_read(&f, buf, size - 1, &got);
    fs_close(&f);
    buf[got] = 0;
    return (int)got;
}

// A user's task output (permissions.md §8.1): lines appended to cron.log in their home, as them
// (theirs, private); past 64 KB the file turns into cron.log.1 and a new one starts; a home they
// can't write is refused, and none of it touches another user's files.
TEST(a_users_output_goes_to_cron_log_in_their_home) {
    fresh();
    const fs_cred_t alice = {.uid = 1000, .gid = 1000}, bob = {.uid = 1001, .gid = 1001};
    dir("/home");
    dir("/home/alice");
    dir("/home/bob");
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/bob", 1001, 1001), FS_OK);
    CHECK(cron_port_user_log(&alice, "/home/alice", "cron 1: one") == NULL);
    CHECK(cron_port_user_log(&alice, "/home/alice", "cron 1: two") == NULL);
    static char buf[CRON_USER_LOG_MAX + 1024];
    CHECK(slurp("/home/alice/cron.log", buf, sizeof(buf)) > 0);
    CHECK(!strcmp(buf, "cron 1: one\ncron 1: two\n"));
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/home/alice/cron.log", &st), FS_OK);
    CHECK_EQ(st.uid, 1000);                                  // hers
    CHECK_EQ(st.mode & 0777u, 0600u);                        // private
    // Past 64 KB: cron.log.1 has the old, cron.log starts again; a second turn replaces .1.
    char line[201];
    memset(line, 'x', 200);
    line[200] = 0;
    for (unsigned i = 0; i < CRON_USER_LOG_MAX / 201 + 2; i++)
        CHECK(cron_port_user_log(&alice, "/home/alice", line) == NULL);
    CHECK(cron_port_user_log(&alice, "/home/alice", "cron 1: after") == NULL);
    int fresh_len = slurp("/home/alice/cron.log", buf, sizeof(buf));
    CHECK(fresh_len > 0 && fresh_len < 1024 && strstr(buf, "cron 1: after"));
    CHECK(slurp("/home/alice/cron.log.1", buf, sizeof(buf)) >= (int)CRON_USER_LOG_MAX);
    CHECK(strstr(buf, "cron 1: one"));
    for (unsigned i = 0; i < CRON_USER_LOG_MAX / 201 + 2; i++)
        CHECK(cron_port_user_log(&alice, "/home/alice", line) == NULL);
    CHECK(slurp("/home/alice/cron.log.1", buf, sizeof(buf)) >= (int)CRON_USER_LOG_MAX);
    CHECK(!strstr(buf, "cron 1: one"));                      // the first turn's is gone
    // Bob's task writes to bob's, and can't write in alice's closed home.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home/alice", 0700), FS_OK);
    const char *why = cron_port_user_log(&bob, "/home/alice", "cron 2: no");
    CHECK(why && !strcmp(why, "permission denied"));
    CHECK(cron_port_user_log(&bob, "/home/bob", "cron 2: yes") == NULL);
    CHECK(slurp("/home/bob/cron.log", buf, sizeof(buf)) > 0 && !strcmp(buf, "cron 2: yes\n"));
    CHECK(cron_port_user_log(NULL, "/home/bob", "x") != NULL);
    CHECK(cron_port_user_log(&bob, NULL, "x") != NULL);
}

TEST_MAIN(RUN(a_users_output_goes_to_cron_log_in_their_home); RUN(a_script_is_tested_as_the_runner); RUN(a_script_is_tested_as_the_entrys_user);
RUN(read_missing); RUN(write_and_read); RUN(read_too_long); RUN(write_refused);
          RUN(the_table_is_private);
          RUN(rename_and_unlink); RUN(asks_as_console);)
