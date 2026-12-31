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

// Root's make reads nothing that others can change: the file by its owner, group or others, or a directory above it.
TEST(refuses_for_root) {
    static const struct { const char *path; uint16_t owner, mode, top_owner, top_mode; const char *at; } t[] = {
        {"/r/d/ok", 0, 0644, 0, 0755, NULL},
        {"/r/d/owner", 1000, 0644, 0, 0755, "/r/d/owner"},
        {"/r/d/group", 0, 0664, 0, 0755, "/r/d/group"},
        {"/r/d/others", 0, 0646, 0, 0755, "/r/d/others"},
        {"/r/d/above1", 0, 0644, 1000, 0755, "/r"},
        {"/r/d/above2", 0, 0644, 0, 0775, "/r"},
        {"/r/d/above3", 0, 0644, 0, 0757, "/r"},
        {"/r/d/sticky", 0, 0644, 0, 01777, NULL},
    };
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/r"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/r/d"), FS_OK);
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        put(t[i].path, "all:\n", t[i].mode);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, t[i].path, t[i].owner, t[i].owner), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/r", t[i].top_owner, t[i].top_owner), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/r", t[i].top_mode), FS_OK);
        char *text = NULL, want[80];
        size_t len = 0;
        const char *why = card->load(&FS_ROOT, t[i].path, 100, &text, &len);
        snprintf(want, sizeof want, "; or 'chown root %s' and 'chmod go-w %s'", t[i].path, t[i].path);
        CHECK(t[i].at ? why && strstr(why, "Build as a user, then 'sudo pkg install'") && !text : !why && len == 5);
        if (t[i].at)                    // a directory may be somebody's home: nothing is said of taking it
            CHECK(!strcmp(t[i].at, t[i].path) ? strstr(why, want) != NULL : !strstr(why, "chown"));
        heap_release(HEAP_SHELL, text);
        text = NULL;
        CHECK(card->load(&ALICE, t[i].path, 100, &text, &len) == NULL);      // a user's isn't asked
        heap_release(HEAP_SHELL, text);
    }
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0);
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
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
    RUN(refuses_for_root);
    RUN(clock);
    test_failures += test_unknown_names();
    printf("%d checks, %d failures\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
