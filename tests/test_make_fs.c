// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card's side of `make` (src/make/make_fs.c) through the file layer, over its card in memory
// (src/fs/fs_mem.c) and, as its twin, over ext4: what is there and what isn't, whose rights count, the
// Makefile's size, and a file that is open. make_command() is stood in for, and keeps the calls it is given.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/log.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "make/make.h"
#include "make/make_fs.h"
#include "native/native.h"
#include "test.h"
#include "time/timesync.h"

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}
static const fs_cred_t ALICE = {.uid = 1000, .gid = 1000};
const fs_cred_t *files_cred(const shell_t *s) {
    return s->login_uid == SHELL_UID_ROOT ? &FS_ROOT : &ALICE;
}
bool native_stopping(void) {
    return false;
}
files_card_t files_card(void) {
    return 7;
}
static bool clock_set;
bool timesync_clock_set(void) {
    return clock_set;
}
uint64_t shell_now_us(void) {
    return 1;
}
static char logged[256];
void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
}

static char said[256];
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said, sizeof(said), fmt, ap);
    va_end(ap);
}

static const make_fs_t *card;
void make_command(shell_t *sh, int argc, char **argv, const make_fs_t *fs) {
    (void)sh, (void)argc, (void)argv;
    card = fs;
}

static shell_t sh;

static void put(const char *path, const char *text, unsigned mode) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, path, 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, mode), FS_OK);
}

TEST(looks) {
    const void *who = card->who(&sh);
    CHECK(who == &ALICE);
    make_stat_t st;
    put("/w/a.c", "hello", 0644);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/w/a.c", (fs_time_t){ .sec = 1750000000, .nsec = 1000 }), FS_OK);
    CHECK(card->look(who, "/w/a.c", &st) == NULL);
    CHECK(st.exists && st.is_file);
    CHECK_EQ(st.size, 5);
    CHECK_EQ(st.mtime.sec, 1750000000);
    CHECK_EQ(st.mtime.nsec, 1000);
    CHECK(card->look(who, "/w", &st) == NULL && st.exists && !st.is_file);
    CHECK(card->look(who, "/w/none", &st) == NULL && !st.exists);
    CHECK(card->look(who, "/none/none", &st) == NULL && !st.exists);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/shut", 0700), FS_OK);
    CHECK(card->look(who, "/shut/x", &st) != NULL);     // not "isn't there"
}

TEST(loads) {
    const void *who = card->who(&sh);
    char *text = NULL;
    size_t len = 0;
    put("/w/Makefile", "all:\n", 0644);
    CHECK(card->load(who, "/w/Makefile", 5, &text, &len) == NULL);
    CHECK_EQ(len, 5);
    CHECK(text && !memcmp(text, "all:\n", 5));
    heap_release(HEAP_SHELL, text);
    CHECK(card->load(who, "/w/Makefile", 4, &text, &len) != NULL);
    CHECK(card->load(who, "/w/none", 4, &text, &len) != NULL);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/w/Makefile", 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/w/Makefile", 0600), FS_OK);
    CHECK(card->load(who, "/w/Makefile", 100, &text, &len) != NULL);    // root's alone
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
}

TEST(removes) {
    const void *who = card->who(&sh);
    const char *why = NULL;
    put("/w/x.o", "half", 0644);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &ALICE, "/w/x.o", FS_O_WRITE), FS_OK);
    CHECK_EQ(card->remove(who, "/w/x.o", &why), MAKE_BUSY);
    CHECK(why != NULL);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(card->remove(who, "/w/x.o", &why), MAKE_GONE);
    CHECK_EQ(card->remove(who, "/w/x.o", &why), MAKE_KEPT);
    card->note("/w/x.o", NULL);
    CHECK(strstr(logged, "removed /w/x.o"));
}

// Root's make on a file that others can change: one line, and it goes on.
TEST(warns_root) {
    put("/w/theirs", "all:\n", 0644);
    said[0] = '\0';
    CHECK(!card->warn(&sh, "/w/theirs"));
    CHECK(!said[0]);
    static const shell_io_t io;
    shell_t root = {.io = &io, .login_uid = SHELL_UID_ROOT};
    CHECK(card->warn(&root, "/w/theirs"));
    CHECK(strstr(said, "make: warning: /w/theirs isn't root's"));
    said[0] = '\0';
    CHECK(!card->warn(&root, "/w/none"));
    CHECK(!said[0]);
}

TEST(clock) {
    fs_time_t now = { 0 };
    CHECK(!card->now(&now));
    clock_set = true;
    CHECK(card->now(&now) && now.sec > 1700000000);
}

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    sh.login_uid = 1000;
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/w"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/w", 1000, 1000), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/shut"), FS_OK);
    make_commands[0].runv(&sh, 0, NULL);
    RUN(looks);
    RUN(loads);
    RUN(removes);
    RUN(warns_root);
    RUN(clock);
    test_failures += test_unknown_names();
    printf("%d checks, %d failures\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
