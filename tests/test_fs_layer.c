// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/fs/fs.c, the file layer (docs/design/ext4.md §4), over the in-memory backend: every call,
// the open flags, the write check, the open-file table through the layer, readers giving way to
// the log, stale handles after a card change, owners, and fs_gets()'s line rules.
//
// Written against fs.h: the backend and the few things a test does to it from outside (put a
// file in, read one back, change the card, set the clock, the size or a failure) are the hooks
// below, so a second target can run this file over another backend by defining
// FS_LAYER_TEST_HOOKS as a header with the same functions: test_fs_layer_ext4, over the ext4
// backend (tests/fs_layer_ext4_hooks.h). A header without a hook says so with a capability macro,
// and the tests that need it are compiled out: HOOK_BYTE_SPACE 0, no capacity set in bytes;
// HOOK_VOLUME 0, no volume calls (fs/fs_vol.h, fs_volume()).

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>

#include "fs/fs.h"
#ifdef FS_LAYER_TEST_HOOKS
#include "fs/fs_ext4.h"
#endif
#include "fs/fs_backend.h"
#include "fs/fs_table.h"
#include "fs/fs_vol.h"

#include "test.h"

// --- the backend's hooks --------------------------------------------------------------------

#ifdef FS_LAYER_TEST_HOOKS
#include FS_LAYER_TEST_HOOKS
#else
#include "fs/fs_mem.h"

#define HOOK_CAPACITY FS_MEM_CAPACITY
#define HOOK_BYTE_SPACE 1               // hook_set_capacity(), and space counted in bytes
#define HOOK_VOLUME 1                   // the volume calls, and the hooks below them

static void hook_mount_fails(fs_err_t err) {
    fs_mem_fail(FS_MEM_MOUNT, 1, err);
}

static void hook_refuse(const char *kind) {
    fs_mem_refuse(kind);
}

static int hook_last_card_event(void) {
    return fs_mem_last_card_event();
}

static void setup(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
}

static fs_err_t hook_put(const char *path, const void *data, size_t n) {
    return fs_mem_put(path, data, n);
}

static fs_err_t hook_get(const char *path, void *buf, size_t cap, size_t *n) {
    return fs_mem_get(path, buf, cap, n);
}

static void hook_card_change(bool keep_files) {
    fs_mem_card_change(keep_files);
}

static void hook_set_clock(fs_time_t t) {
    fs_mem_set_clock(t);
}

static void hook_set_time(int64_t t) {
    fs_mem_set_time(t);
}

static void hook_set_capacity(uint64_t bytes) {
    fs_mem_set_capacity(bytes);
}

// The nth backend read, open, ... from now (1: the next) fails with err.
typedef fs_mem_op_t hook_op_t;
#define HOOK_OPEN    FS_MEM_OPEN
#define HOOK_READ    FS_MEM_READ
#define HOOK_STAT    FS_MEM_STAT
#define HOOK_KEY_OF  FS_MEM_KEY_OF
#define HOOK_MKDIR   FS_MEM_MKDIR
#define HOOK_CLOSE   FS_MEM_CLOSE
#define HOOK_FSTAT   FS_MEM_FSTAT
static void hook_fail(hook_op_t op, unsigned nth, fs_err_t err) {
    fs_mem_fail(op, nth, err);
}

static unsigned hook_calls(hook_op_t op) {
    return fs_mem_calls(op);
}
#endif

// --- helpers --------------------------------------------------------------------------------

// Files open at once: the open-file table's entries (FS_TABLE_ENTRIES).
#define TABLE_FILES 16

// A file put on the card for the tests, and the directories on its way, are nobody's (FS_USER's
// own, 65534): the generic cases below run as FS_USER on what is theirs. A file of root's or of
// another user's is made by put_as() (the tests of the rights).
static void give_all(const char *path, uint16_t uid) {
    char p[256];
    size_t len = strlen(path);
    for (size_t i = 1; i <= len && i < sizeof p; i++) {
        if (path[i] != '/' && path[i] != '\0')
            continue;
        memcpy(p, path, i);
        p[i] = '\0';
        (void)fs_set_owner(&FS_SYSTEM, p, uid, uid);        // busy when open: it stays as it was
    }
}

static void put_as(uint16_t uid, const char *path, const char *s) {
    CHECK_EQ(hook_put(path, s, strlen(s)), FS_OK);
    give_all(path, uid);
}

static void put(const char *path, const char *s) {
    put_as(FS_UID_NOBODY, path, s);
}

// The file's contents as a string ("" when missing or empty).
static const char *got(const char *path) {
    static char buf[256];
    size_t n = 0;
    if (hook_get(path, buf, sizeof buf - 1, &n) != FS_OK)
        n = 0;
    buf[n < sizeof buf - 1 ? n : sizeof buf - 1] = 0;
    return buf;
}

// Both backends (ext4 and the memory backend) keep Linux's rules for errors, times, identities
// and names (bytes): the cases below hold for either.

static bool exists(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_USER, path, &st) == FS_OK;
}

static fs_err_t write_file(const fs_cred_t *who, const char *path, const char *s) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, who, path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    if (err != FS_OK)
        return err;
    size_t n;
    err = fs_write(&f, s, strlen(s), &n);
    fs_err_t closed = fs_close(&f);
    return err != FS_OK ? err : closed;
}

static const char *read_rest(fs_file_t *f) {
    static char buf[256];
    size_t n = 0;
    if (fs_read(f, buf, sizeof buf - 1, &n) != FS_OK)
        n = 0;
    buf[n] = 0;
    return buf;
}

// --- files ----------------------------------------------------------------------------------

TEST(open_write_read) {
    setup();
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a.txt", FS_O_WRITE | FS_O_CREATE), FS_OK);
    size_t n = 0;
    CHECK_EQ(fs_write(&f, "hello", 5, &n), FS_OK);
    CHECK_EQ(n, 5);
    CHECK_EQ(fs_tell(&f), 5);
    CHECK_EQ(fs_size(&f), 5);
    CHECK_EQ(fs_sync(&f), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(!strcmp(got("/a.txt"), "hello"));

    CHECK_EQ(fs_open(&f, &FS_USER, "/a.txt", FS_O_READ), FS_OK);
    char buf[8];
    CHECK_EQ(fs_read(&f, buf, 3, &n), FS_OK);
    CHECK_EQ(n, 3);
    CHECK_MEM(buf, "hel", 3);
    CHECK_EQ(fs_seek(&f, 1), FS_OK);
    CHECK_EQ(fs_tell(&f), 1);
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, 4);
    CHECK_MEM(buf, "ello", 4);
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &n), FS_OK);      // the end: nothing more
    CHECK_EQ(n, 0);
    CHECK_EQ(fs_close(&f), FS_OK);
}

TEST(open_flags_invalid) {
    setup();
    put("/f", "x");
    static const unsigned bad[] = {
        0, FS_O_CREATE, FS_O_APPEND,
        FS_O_WRITE | FS_O_EXCL, FS_O_WRITE | FS_O_TRUNC,
        FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_TRUNC,
        FS_O_READ | 0x200,
        FS_O_EXEC, FS_O_READ | FS_O_EXEC | FS_O_WRITE, FS_O_READ | FS_O_EXEC | FS_O_APPEND,
        FS_O_READ | FS_O_EXEC | FS_O_CREATE, FS_O_READ | FS_O_EXEC | FS_O_PRIVATE,
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        fs_file_t f;
        CHECK_EQ(fs_open(&f, &FS_USER, "/f", bad[i]), FS_INVAL);
        size_t n;
        CHECK_EQ(fs_read(&f, &n, 1, &n), FS_STALE);         // a failed open leaves it closed
    }
    CHECK(!strcmp(got("/f"), "x"));
}

TEST(open_flags) {
    setup();
    put("/f", "abc");
    fs_file_t f;
    size_t n;
    // Without CREATE: no file made.
    CHECK_EQ(fs_open(&f, &FS_USER, "/new", FS_O_WRITE), FS_NOENT);
    CHECK(!exists("/new"));
    // CREATE alone keeps what is there.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ | FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_size(&f), 3);
    CHECK_EQ(fs_tell(&f), 0);
    CHECK_EQ(fs_close(&f), FS_OK);
    // EXCL: only if new.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL), FS_EXIST);
    CHECK(!strcmp(got("/f"), "abc"));
    CHECK_EQ(fs_open(&f, &FS_USER, "/g.part", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(exists("/g.part"));
    // TRUNC empties.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_size(&f), 0);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(!strcmp(got("/f"), ""));
    // APPEND: at the end once, when opened; a seek moves it as usual.
    put("/f", "abc");
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_APPEND), FS_OK);
    CHECK_EQ(fs_tell(&f), 3);
    CHECK_EQ(fs_write(&f, "de", 2, &n), FS_OK);
    CHECK_EQ(fs_seek(&f, 0), FS_OK);
    CHECK_EQ(fs_write(&f, "X", 1, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(!strcmp(got("/f"), "Xbcde"));
    // APPEND to read only places the reader at the end.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ | FS_O_APPEND), FS_OK);
    CHECK_EQ(fs_tell(&f), 5);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// A handle may do only what it was opened for.
TEST(handle_modes) {
    setup();
    put("/f", "abc");
    fs_file_t f;
    char buf[4];
    size_t n;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_read(&f, buf, 1, &n), FS_ACCES);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_write(&f, "z", 1, &n), FS_ACCES);
    CHECK_EQ(n, 0);
    CHECK_EQ(fs_truncate(&f), FS_ACCES);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(!strcmp(got("/f"), "abc"));
}

TEST(open_errors) {
    setup();
    put("/d/f", "x");
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/nope", FS_O_READ), FS_NOENT);
    CHECK_EQ(fs_open(&f, &FS_USER, "/nodir/f", FS_O_READ), FS_NOPATH);
    CHECK_EQ(fs_open(&f, &FS_USER, "/nodir/f", FS_O_WRITE | FS_O_CREATE), FS_NOPATH);
    CHECK_EQ(fs_open(&f, &FS_USER, "/d/f/g", FS_O_READ), FS_NOTDIR);       // a file on the way
    CHECK_EQ(fs_open(&f, &FS_USER, "/d", FS_O_READ), FS_ISDIR);
    CHECK_EQ(fs_open(&f, &FS_USER, "/d", FS_O_WRITE | FS_O_CREATE), FS_ISDIR);
    CHECK_EQ(fs_open(&f, &FS_USER, "/", FS_O_READ), FS_INVAL);
    CHECK_EQ(fs_open(&f, &FS_USER, "d/f", FS_O_READ), FS_INVAL);      // not absolute
    // A name is its bytes, as on Linux (#1426): dots alone, the characters FAT refused, ':', '\',
    // control characters and invalid UTF-8 are names like others.
    static const char *const plain[] = {"/...", "/a*b", "/\"<>?|", "/a\\b", "/a:b", "/0:", "/a\x01" "b",
                                        "/a\nb", "/a\x7f" "b", "/\xff\xc3", "/\xc2\x9b"};
    for (size_t i = 0; i < sizeof plain / sizeof plain[0]; i++) {
        CHECK_EQ(fs_open(&f, &FS_USER, plain[i], FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        fs_stat_t st;                       // and listed as given
        CHECK_EQ(fs_stat(&FS_USER, plain[i], &st), FS_OK);
        CHECK(!strcmp(st.name, plain[i] + 1));
    }
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_READ), FS_NOENT);       // none was cut to "a"
    CHECK_EQ(fs_open(&f, &FS_USER, "\\a", FS_O_READ), FS_INVAL);      // not absolute
    char longname[300] = "/";
    memset(longname + 1, 'n', 256);
    CHECK_EQ(fs_open(&f, &FS_USER, longname, FS_O_WRITE | FS_O_CREATE), FS_NAMETOOLONG);
    longname[256] = 0;                                              // 255 bytes: fits
    CHECK_EQ(fs_open(&f, &FS_USER, longname, FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// ext4's limit: 255 bytes a name, whatever the characters.
static void name_of(char *path, const char *unit, int count, const char *tail) {
    strcpy(path, "/");
    for (int i = 0; i < count; i++)
        strcat(path, unit);
    strcat(path, tail);
}

TEST(name_length_in_bytes) {
    setup();
    // The console's cred: path_is_protected() refuses (for FS_USER) a path too long to check.
    static char path[1100];
    fs_stat_t st;
    name_of(path, "\xC3\xA9", 127, "a");                           // 255 bytes
    CHECK_EQ(write_file(&FS_ROOT, path, "x"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    CHECK_EQ(strlen(st.name), 255);
    name_of(path, "\xC3\xA9", 128, "");                            // 256 bytes
    CHECK_EQ(write_file(&FS_ROOT, path, "x"), FS_NAMETOOLONG);
    name_of(path, "\xF0\x9F\x98\x80", 63, "abc");                  // 255 bytes
    CHECK_EQ(write_file(&FS_ROOT, path, "x"), FS_OK);
    name_of(path, "\xF0\x9F\x98\x80", 64, "");                     // 256 bytes
    CHECK_EQ(write_file(&FS_ROOT, path, "x"), FS_NAMETOOLONG);
}

// A name is its bytes: case counts, dots and spaces at its end are part of it, and '\' and the
// characters FAT refused are ordinary bytes of a name ('/' alone separates).
TEST(names) {
    setup();
    CHECK_EQ(write_file(&FS_USER, "/Notes.TXT", "n"), FS_OK);
    CHECK(!exists("/notes.txt"));
    CHECK(!exists("/Notes.TXT."));
    CHECK(!exists("/Notes.TXT "));
    CHECK_EQ(write_file(&FS_USER, "/notes.txt", "m"), FS_OK);        // another file
    CHECK_EQ(write_file(&FS_USER, "/notes.txt ", "s"), FS_OK);       // and another
    CHECK(!strcmp(got("/Notes.TXT"), "n"));
    CHECK(!strcmp(got("/notes.txt"), "m"));
    CHECK(!strcmp(got("/notes.txt "), "s"));
    CHECK_EQ(fs_mkdir(&FS_USER, "/dir.."), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/dir..", &st), FS_OK);
    CHECK(!strcmp(st.name, "dir.."));
    CHECK_EQ(fs_stat(&FS_USER, "/dir", &st), FS_NOENT);
    CHECK_EQ(write_file(&FS_USER, "/dir..//./x", "x"), FS_OK);       // doubled '/', "."
    CHECK(exists("/dir../x"));
    CHECK(exists("/dir../../dir../x"));                              // ".." goes up
    CHECK_EQ(fs_stat(&FS_USER, "/dir../x/..", &st), FS_NOTDIR);
    CHECK_EQ(write_file(&FS_USER, "/dir..\\x", "b"), FS_OK);         // one name, in the root
    CHECK_EQ(fs_stat(&FS_USER, "/dir..\\x", &st), FS_OK);
    CHECK(!strcmp(st.name, "dir..\\x"));
    CHECK(!strcmp(got("/dir../x"), "x"));
    CHECK_EQ(write_file(&FS_USER, "/q?\"*<>|", "q"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/q?\"*<>|", &st), FS_OK);
    CHECK(!strcmp(st.name, "q?\"*<>|"));
}

TEST(seek_past_end) {
    setup();
    put("/f", "ab");
    fs_file_t f;
    // Open to write: the file grows, with zeros (SFTP writes at offsets this way).
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_seek(&f, 5), FS_OK);
    CHECK_EQ(fs_size(&f), 5);
    size_t n;
    CHECK_EQ(fs_write(&f, "z", 1, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    char buf[8];
    CHECK_EQ(hook_get("/f", buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, 6);
    CHECK_MEM(buf, "ab\0\0\0z", 6);
    // Open to read: it stops at the end.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_seek(&f, 100), FS_OK);
    CHECK_EQ(fs_tell(&f), 6);
    CHECK_EQ(fs_close(&f), FS_OK);
}

TEST(truncate_at_position) {
    setup();
    put("/f", "abcdef");
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_seek(&f, 2), FS_OK);
    CHECK_EQ(fs_truncate(&f), FS_OK);
    CHECK_EQ(fs_size(&f), 2);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(!strcmp(got("/f"), "ab"));
}

#if HOOK_BYTE_SPACE
TEST(card_full) {
    setup();
    hook_set_capacity(10);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&f, "0123456", 7, &n), FS_OK);
    CHECK_EQ(fs_write(&f, "789abc", 6, &n), FS_NOSPC);              // a short write
    CHECK_EQ(n, 3);
    CHECK_EQ(fs_seek(&f, 50), FS_NOSPC);
    CHECK_EQ(fs_close(&f), FS_OK);
    uint64_t total, free_bytes;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    CHECK_EQ(total, 10);
    CHECK_EQ(free_bytes, 0);
}

TEST(space) {
    setup();
    uint64_t total, free_bytes;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    CHECK_EQ(total, HOOK_CAPACITY);
    CHECK_EQ(free_bytes, total);
    CHECK_EQ(write_file(&FS_USER, "/f", "12345"), FS_OK);
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    CHECK_EQ(free_bytes, total - 5);
}
#endif

// The identity is the inode number and generation (decision 23), from the create on, an empty
// file's too, and fs_stat() gives it as well.
TEST(file_id) {
    setup();
    fs_file_t f;
    fs_id_t id, empty;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_file_id(&f, &empty), FS_OK);
    CHECK(empty.ino != 0);
    size_t n;
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    CHECK_EQ(fs_file_id(&f, &id), FS_OK);
    CHECK(id.ino != 0);
    CHECK(id.ino == empty.ino && id.gen == empty.gen);
    CHECK_EQ(fs_close(&f), FS_OK);
    put("/g", "y");
    fs_id_t idg;
    CHECK_EQ(fs_open(&f, &FS_USER, "/g", FS_O_READ), FS_OK);
    CHECK_EQ(fs_file_id(&f, &idg), FS_OK);
    CHECK(idg.ino != 0 && idg.ino != id.ino);
    CHECK_EQ(fs_close(&f), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.id.ino, id.ino);
    CHECK_EQ(st.id.gen, id.gen);
    CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_OK);     // a new file in the old one's inode is another
    CHECK_EQ(write_file(&FS_USER, "/f2", "z"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f2", &st), FS_OK);
    CHECK(st.id.ino != id.ino || st.id.gen != id.gen);
}

// A directory's identity (fs_dir_id()): its inode, for Lua's listing to see that the directory
// between two pages is the same one. Each directory has its own, which stays when it is opened
// again, grows or is renamed; fs_stat() gives the same.
// The open file's own facts: the size as written so far, the mode, no name.
TEST(fstat_of_an_open_file) {
    setup();
    fs_file_t f, r;
    fs_stat_t st, by_path;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a", FS_O_WRITE | FS_O_CREATE), FS_OK);
    size_t put;
    CHECK_EQ(fs_write(&f, "hello", 5, &put), FS_OK);
    CHECK_EQ(fs_fstat(&f, &st), FS_OK);
    CHECK_EQ(st.size, 5);
    CHECK_EQ(st.kind, FS_KIND_FILE);
    CHECK_EQ(st.mode, 0644);
    CHECK_EQ(st.uid, FS_USER.uid);
    CHECK(!st.name[0]);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_fstat(&f, &st), FS_STALE);
    CHECK_EQ(st.size, 0);

    CHECK_EQ(fs_open(&r, &FS_USER, "/a", FS_O_READ), FS_OK);
    CHECK_EQ(fs_fstat(&r, &st), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/a", &by_path), FS_OK);
    CHECK_EQ(st.id.ino, by_path.id.ino);
    CHECK_EQ(st.id.gen, by_path.id.gen);
    CHECK(fs_time_same(st.mtime, by_path.mtime));
    CHECK_EQ(st.size, 5);
    CHECK_EQ(fs_close(&r), FS_OK);
}

TEST(dir_id) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    fs_dir_t d;
    fs_id_t root, idd, ide, again;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &root), FS_OK);
    CHECK_EQ(root.ino, 2);                                 // ext4's root is inode 2
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &idd), FS_OK);
    CHECK(idd.ino != 0);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/e"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &ide), FS_OK);
    CHECK(ide.ino != 0 && ide.ino != idd.ino);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    put("/d/a", "x");
    put("/d/b", "y");
    CHECK_EQ(fs_rename(&FS_USER, "/d", "/f", 0), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/f"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &again), FS_OK);
    CHECK_EQ(again.ino, idd.ino);
    CHECK_EQ(again.gen, idd.gen);
    // Closed: FS_STALE, and no identity.
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &again), FS_STALE);
    CHECK_EQ(again.ino, 0);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.id.ino, idd.ino);
}

// A missing name with a separator after it: mkdir makes the directory. It can only be a
// directory, as on Linux: a create is FS_ISDIR, a file renamed onto it FS_NOTDIR.
TEST(trailing_separator) {
    setup();
    fs_stat_t st;
    fs_file_t f;
    CHECK_EQ(fs_mkdir(&FS_USER, "/n/"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/n", &st), FS_OK);
    CHECK_EQ(st.kind, FS_KIND_DIR);
    CHECK_EQ(fs_mkdir(&FS_USER, "/n/"), FS_EXIST);
    CHECK_EQ(fs_stat(&FS_USER, "/m/", &st), FS_NOENT);
    put("/n/s", "s");
    CHECK_EQ(fs_open(&f, &FS_USER, "/m/", FS_O_WRITE | FS_O_CREATE), FS_ISDIR);
    CHECK_EQ(fs_rename(&FS_USER, "/n/s", "/n/s2/", 0), FS_NOTDIR);
    CHECK_EQ(fs_rename(&FS_USER, "/n", "/n2/", 0), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/n2/s", &st), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/m", &st), FS_NOENT);
}

// A path that names a directory itself: the root by any spelling, and a directory by "." after
// it. ".." goes up by the text (ext4's reading): "/d/.." is the root. Such a path is the
// directory, unnamed (the name is a listing's); ".." after a name that isn't there finds no
// path, and after a file is refused as not a directory.
TEST(directories_named_by_themselves) {
    setup();
    put("/d/f", "x");
    fs_stat_t root, d, st;
    CHECK_EQ(fs_stat(&FS_USER, "/", &root), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/d", &d), FS_OK);
    static const struct {
        const char *path;
        bool root;
    } paths[] = {
        { "/", true }, { "//", true }, { "/.", true }, { "/d/..", true }, { "/..", true },
        { "/d/../d/..", true }, { "/d/.", false }, { "/d/", false },
        { "/d/./", false },
    };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        const fs_stat_t *want = paths[i].root ? &root : &d;
        memset(&st, 0x55, sizeof st);
        CHECK_EQ(fs_stat(&FS_USER, paths[i].path, &st), FS_OK);
        CHECK_EQ(st.kind, FS_KIND_DIR);
        CHECK_EQ(st.name[0], 0);
        CHECK(st.id.ino == want->id.ino && st.id.gen == want->id.gen);
        CHECK_EQ(st.mode, want->mode);
        CHECK_EQ(st.size, want->size);
        CHECK(fs_time_same(st.mtime, want->mtime));
    }
    CHECK_EQ(fs_stat(&FS_USER, "/d/../d", &st), FS_OK);         // up and down: named again
    CHECK(!strcmp(st.name, "d") && st.id.ino == d.id.ino);
    CHECK_EQ(fs_stat(&FS_USER, "/x/..", &st), FS_NOPATH);
    CHECK_EQ(fs_stat(&FS_USER, "/d/f/..", &st), FS_NOTDIR);
    CHECK_EQ(fs_stat(&FS_USER, "/a:b", &st), FS_NOENT);         // names like any other
    CHECK_EQ(fs_stat(&FS_USER, "/a*b", &st), FS_NOENT);
}

// An open to append without FS_O_CREATE: a missing file isn't made, a directory is refused, and
// a file that is there is opened at its end, beside a reader of it, and what it writes goes
// after what was there.
TEST(append_without_create) {
    setup();
    put("/sys/log/x", "ab");
    fs_file_t f, r;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/sys/log/new", FS_O_WRITE | FS_O_APPEND), FS_NOENT);
    CHECK(!exists("/sys/log/new"));
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/log/dir"), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/sys/log/dir", FS_O_WRITE | FS_O_APPEND), FS_ISDIR);
    CHECK_EQ(fs_open(&r, &FS_USER, "/sys/log/x", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/sys/log/x", FS_O_WRITE | FS_O_APPEND), FS_OK);
    CHECK_EQ(fs_tell(&f), 2);
    char buf[4];
    size_t n;
    CHECK_EQ(fs_read(&r, buf, sizeof buf, &n), FS_OK);
    CHECK_EQ(n, 2);
    CHECK_EQ(fs_write(&f, "c", 1, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK(!strcmp(got("/sys/log/x"), "abc"));
}

// A written file gets the clock's time: a new file dated as made, then at each
// sync or close that follows a write.
TEST(times) {
    setup();
    fs_file_t f;
    fs_stat_t st;
    hook_set_time(1700000001);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700000001);
    hook_set_time(1700000003);
    size_t n;
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    CHECK_EQ(fs_sync(&f), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700000003);
    hook_set_time(1700000100);
    CHECK_EQ(fs_close(&f), FS_OK);              // nothing written since the sync
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700000003);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);       // read, it keeps its time
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700000003);
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700000001);             // its directory, when the entry came
    CHECK_EQ(fs_set_times(&FS_USER, "/f", fs_time_s(1600000001)), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1600000001);
    CHECK_EQ(fs_set_times(&FS_USER, "/f", fs_time_s(1000)), FS_OK);
    CHECK_EQ(fs_set_times(&FS_USER, "/f", fs_time_s(-1)), FS_INVAL);           // before 1970
    CHECK_EQ(fs_set_times(&FS_USER, "/f", fs_time_s(0x80000000ll)), FS_INVAL);  // after 2038
    CHECK(fs_time_ok(0) && fs_time_ok(1000) && fs_time_ok(0x7FFFFFFFll));
    CHECK(!fs_time_ok(-1) && !fs_time_ok(0x80000000ll));
    CHECK_EQ(fs_set_times(&FS_USER, "/missing", fs_time_s(1600000000)), FS_NOENT);
    hook_set_time(1700000200);
    CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700000200);
    CHECK_EQ(fs_mkdir(&FS_USER, "/a"), FS_OK);  // a rename stamps both directories
    CHECK_EQ(fs_mkdir(&FS_USER, "/b"), FS_OK);
    put("/a/x", "x");
    hook_set_time(1700001000);
    CHECK_EQ(fs_rename(&FS_USER, "/a/x", "/b/x", 0), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700001000);
    CHECK_EQ(fs_stat(&FS_USER, "/b", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700001000);
    hook_set_time(-5);                          // a clock before 1970 stamps 0, unwrapped
    CHECK_EQ(fs_open(&f, &FS_USER, "/b/x", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_write(&f, "y", 1, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/b/x", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 0);
}

// The nanoseconds go with the seconds, whoever gives the time: the clock, a close, fs_set_times().
TEST(times_have_nanoseconds) {
    setup();
    fs_file_t f;
    fs_stat_t st;
    size_t n;
    const fs_time_t made = { .sec = 1700000001, .nsec = 5000 }, wrote = { .sec = 1700000001, .nsec = 999999000 },
                    given = { .sec = 1600000000, .nsec = 123456789 };
    hook_set_clock(made);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK(fs_time_same(st.mtime, made));
    hook_set_clock(wrote);                      // the same second
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK(fs_time_same(st.mtime, wrote));
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
    CHECK(fs_time_same(st.mtime, made));
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close_at(&f, given), FS_OK);
    hook_card_change(true);                       // as the card holds it
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK(fs_time_same(st.mtime, given));
    CHECK_EQ(fs_set_times(&FS_USER, "/f", fs_time_s(1600000000)), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.nsec, 0);                 // no old fraction left
    CHECK_EQ(fs_set_times(&FS_USER, "/f", (fs_time_t){ .sec = 1, .nsec = 1000000000 }), FS_INVAL);
    hook_set_time(1700000000);
}

// Two times differ by their nanoseconds too, and the seconds go first.
TEST(times_compare) {
    const fs_time_t a = { .sec = 5, .nsec = 1 }, b = { .sec = 5, .nsec = 2 }, c = { .sec = 6, .nsec = 0 };
    CHECK(fs_time_same(a, a) && !fs_time_same(a, b) && !fs_time_same(b, c));
    CHECK(fs_time_after(b, a) && !fs_time_after(a, b) && !fs_time_after(a, a));
    CHECK(fs_time_after(c, b) && !fs_time_after(b, c));
}

// The clock files are stamped with: gettimeofday()'s, its fraction too.
TEST(the_clock) {
    struct timeval a, b;
    gettimeofday(&a, NULL);
    fs_time_t now = fs_now();
    gettimeofday(&b, NULL);
    int64_t us = now.sec * 1000000 + now.nsec / 1000;
    CHECK(us >= (int64_t)a.tv_sec * 1000000 + a.tv_usec && us <= (int64_t)b.tv_sec * 1000000 + b.tv_usec);
}

TEST(close_at) {
    setup();
    hook_set_time(1700000000);
    fs_file_t f;
    fs_stat_t st;
    // Written or not, a handle opened to write closes with the time given.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_close_at(&f, fs_time_s(1500000000)), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1500000000);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    CHECK_EQ(fs_close_at(&f, fs_time_s(1400000000)), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1400000000);
    // Opened to read: the time is not given (it passed no write check).
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close_at(&f, fs_time_s(1300000000)), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1400000000);
    CHECK_EQ(fs_close_at(&f, fs_time_s(1300000000)), FS_STALE);                // closed already
    // A time the card can't hold (before 1970): a plain close, the written file dated by the
    // clock.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_write(&f, "y", 1, &n), FS_OK);
    CHECK_EQ(fs_close_at(&f, fs_time_s(-1)), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime.sec, 1700000000);
}

// --- names and directories ------------------------------------------------------------------

TEST(stat_kinds) {
    setup();
    put_as(0, "/d/f", "abc");
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/d/f", &st), FS_OK);
    CHECK_EQ(st.kind, FS_KIND_FILE);
    CHECK_EQ(st.size, 3);
    CHECK_EQ(st.mode, 0644);
    CHECK_EQ(st.uid, 0);
    CHECK_EQ(st.gid, 0);
    CHECK(!strcmp(st.name, "f"));
    CHECK_EQ(fs_stat(&FS_USER, "/d", &st), FS_OK);
    CHECK_EQ(st.kind, FS_KIND_DIR);
    CHECK_EQ(st.mode, 0755);
    CHECK(st.size > 0);                     // its blocks
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
    CHECK_EQ(st.kind, FS_KIND_DIR);
    CHECK_EQ(st.name[0], 0);
    CHECK_EQ(fs_stat(&FS_USER, "/d/g", &st), FS_NOENT);
    CHECK_EQ(fs_stat(&FS_USER, "/e/g", &st), FS_NOPATH);
    CHECK_EQ(fs_stat(&FS_USER, "/d/f/g", &st), FS_NOTDIR);
}

TEST(mkdir_and_list) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_EXIST);
    CHECK_EQ(fs_mkdir(&FS_USER, "/D"), FS_OK);                       // another name
    CHECK_EQ(fs_mkdir(&FS_USER, "/x/y"), FS_NOPATH);
    CHECK_EQ(fs_mkdir(&FS_USER, "/"), FS_EXIST);
    put("/d/a", "1");
    put("/d/b", "22");
    CHECK_EQ(fs_mkdir(&FS_USER, "/d/c"), FS_OK);

    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    fs_stat_t st;
    CHECK(fs_dir_size(&d) > 0);
    int files = 0, dirs = 0;
    uint64_t sizes = 0;
    for (;;) {
        CHECK_EQ(fs_readdir(&d, &st), FS_OK);
        if (!st.name[0])
            break;
        files += st.kind == FS_KIND_FILE;
        dirs += st.kind == FS_KIND_DIR;
        if (st.kind == FS_KIND_FILE)
            sizes += st.size;
    }
    CHECK_EQ(files, 2);
    CHECK_EQ(dirs, 1);
    CHECK_EQ(sizes, 3);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);                           // still the end
    CHECK_EQ(st.name[0], 0);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK_EQ(fs_closedir(&d), FS_STALE);

    // The root: "d" among its entries (ext4's has lost+found too, and here "D").
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_OK);
    bool found = false;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        found |= !strcmp(st.name, "d");
    CHECK(found);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d/a"), FS_NOTDIR);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/nope"), FS_NOPATH);       // "no such directory"
}

// Lua's listing pages (#1036): a place to come back to.
TEST(dir_tell_seek) {
    setup();
    put("/d/a", "");
    put("/d/b", "");
    put("/d/c", "");
    fs_dir_t d;
    fs_stat_t st;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_dir_tell(&d), 0);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    uint64_t second = fs_dir_tell(&d);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    char name[256];
    strcpy(name, st.name);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    CHECK_EQ(st.name[0], 0);
    CHECK_EQ(fs_dir_seek(&d, second), FS_OK);
    CHECK_EQ(fs_readdir(&d, &st), FS_OK);
    CHECK(!strcmp(st.name, name));
    CHECK_EQ(fs_dir_seek(&d, 0), FS_OK);
    int n = 0;
    for (; fs_readdir(&d, &st) == FS_OK && st.name[0]; n++) {
    }
    CHECK_EQ(n, 3);
    CHECK_EQ(fs_closedir(&d), FS_OK);
}

TEST(remove_names) {
    setup();
    put("/d/f", "x");
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_NOTEMPTY);
    CHECK_EQ(fs_remove(&FS_USER, "/d/f"), FS_OK);
    CHECK(!exists("/d/f"));
    CHECK_EQ(fs_remove(&FS_USER, "/d/f"), FS_NOENT);
    CHECK_EQ(fs_remove(&FS_USER, "/x/f"), FS_NOPATH);
    CHECK_EQ(fs_remove(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/"), FS_INVAL);
    // A directory open for listing goes all the same: the layer's table holds only files. Its
    // handle then reads nothing more.
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/e"), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/e"), FS_OK);
    fs_stat_t gone;
    CHECK_EQ(fs_readdir(&d, &gone), FS_STALE);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK(!exists("/e"));
}

TEST(rename_names) {
    setup();
    put("/a", "1");
    put("/b", "2");
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/a", "/b", 0), FS_EXIST);
    CHECK_EQ(fs_rename(&FS_USER, "/a", "/d/a2", 0), FS_OK);
    CHECK(!exists("/a"));
    CHECK(!strcmp(got("/d/a2"), "1"));
    CHECK_EQ(fs_rename(&FS_USER, "/d/a2", "/d/A2", 0), FS_OK);       // another name altogether
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/d/a2", &st), FS_NOENT);
    CHECK_EQ(fs_stat(&FS_USER, "/d/A2", &st), FS_OK);
    CHECK(!strcmp(st.name, "A2"));
    CHECK_EQ(fs_rename(&FS_USER, "/d/A2", "/d/A2", 0), FS_OK);       // onto itself
    CHECK_EQ(fs_rename(&FS_USER, "/d", "/d/sub", 0), FS_INVAL);      // into itself
    CHECK_EQ(fs_rename(&FS_USER, "/nope", "/c", 0), FS_NOENT);
    CHECK_EQ(fs_rename(&FS_USER, "/b", "/x/b", 0), FS_NOPATH);
    CHECK_EQ(fs_rename(&FS_USER, "/b", "/c", 2), FS_INVAL);          // no such flag
    CHECK(exists("/b"));
    CHECK_EQ(fs_rename(&FS_USER, "/d", "/e", 0), FS_OK);             // a directory, with its files
    CHECK(exists("/e/A2"));
}

// FS_RENAME_REPLACE: a file replaces a file in one step.
TEST(rename_replace) {
    setup();
    put("/a", "1");
    put("/b", "2");
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/b", FS_O_READ), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/a", "/b", FS_RENAME_REPLACE), FS_BUSY);   // its file is open
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/a", "/b", FS_RENAME_REPLACE), FS_OK);
    CHECK(!exists("/a"));
    CHECK(!strcmp(got("/b"), "1"));
    CHECK_EQ(fs_rename(&FS_USER, "/b", "/c", FS_RENAME_REPLACE), FS_OK);     // nothing there
    CHECK(!strcmp(got("/c"), "1"));
    CHECK_EQ(fs_rename(&FS_USER, "/c", "/c", FS_RENAME_REPLACE), FS_OK);     // onto itself
    CHECK_EQ(fs_rename(&FS_USER, "/c", "/d", FS_RENAME_REPLACE), FS_ISDIR);
    CHECK_EQ(fs_rename(&FS_USER, "/d", "/c", FS_RENAME_REPLACE), FS_NOTDIR);
    CHECK_EQ(fs_rename(&FS_USER, "/d", "/e", FS_RENAME_REPLACE), FS_EXIST);
    CHECK(!strcmp(got("/c"), "1"));
    CHECK(exists("/d") && exists("/e"));
    bool more = true;
    CHECK_EQ(fs_background(&more), FS_OK);       // the short file displaced went at once
    CHECK(!more);
}

TEST(mode_and_owner) {
    setup();
    put("/f", "x");
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/f", 0600), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/f", 5, 6), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mode, 0600);
    CHECK_EQ(st.uid, 5);
    CHECK_EQ(st.gid, 6);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/g", 0600), FS_NOENT);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/g", 5, 6), FS_NOENT);
}

// --- owners and modes (docs/design/permissions.md §3) ----------------------------------------

static const fs_cred_t ALICE = { .uid = 1001, .gid = 1001 };
static const fs_cred_t BOB = { .uid = 1002, .gid = 1002 };
// Root with a user's uid: root is the flag, and makes as uid 0 all the same.
static const fs_cred_t ROOT_1000 = { .uid = 1000, .gid = 1000, .flags = FS_CRED_ROOT };

static fs_stat_t stat_of(const char *path) {
    fs_stat_t st = { 0 };
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    return st;
}

static fs_err_t make_file(const fs_cred_t *who, const char *path, unsigned extra) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, who, path, FS_O_WRITE | FS_O_CREATE | extra);
    if (err == FS_OK)
        err = fs_close(&f);
    return err;
}

// A create writes its maker's owner and the default mode, on both backends: the layer's
// fs_made_owner() through the backend into the inode.
TEST(create_owner_and_mode) {
    setup();
    struct { const fs_cred_t *who; uint16_t uid; } makers[] = {
        { &ALICE, 1001 }, { &FS_USER, FS_UID_NOBODY }, { &FS_ROOT, 0 }, { &ROOT_1000, 0 },
        { &FS_SYSTEM, 0 },
    };
    for (size_t i = 0; i < sizeof makers / sizeof makers[0]; i++) {
        char f[32], d[32];
        snprintf(f, sizeof f, "/f%zu", i);
        snprintf(d, sizeof d, "/d%zu", i);
        CHECK_EQ(make_file(makers[i].who, f, 0), FS_OK);
        CHECK_EQ(fs_mkdir(makers[i].who, d), FS_OK);
        fs_stat_t st = stat_of(f);
        CHECK_EQ(st.uid, makers[i].uid);
        CHECK_EQ(st.gid, makers[i].uid);
        CHECK_EQ(st.mode, 0644);
        st = stat_of(d);
        CHECK_EQ(st.uid, makers[i].uid);
        CHECK_EQ(st.gid, makers[i].uid);
        CHECK_EQ(st.mode, 0755);
        CHECK_EQ(st.kind, FS_KIND_DIR);
    }
    // In a directory of someone else's (that lets them in), the maker's still.
    CHECK_EQ(make_file(&ALICE, "/d2/a", 0), FS_ACCES);          // root's 0755: not alice's to write
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/d2", 0777), FS_OK);
    CHECK_EQ(make_file(&ALICE, "/d2/a", 0), FS_OK);
    CHECK_EQ(stat_of("/d2/a").uid, 1001);
    // Opening a file that is there changes neither, whoever opens it.
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/f0", 0666), FS_OK);
    CHECK_EQ(make_file(&BOB, "/f0", FS_O_TRUNC | FS_O_PRIVATE), FS_OK);
    CHECK_EQ(stat_of("/f0").uid, 1001);
    CHECK_EQ(stat_of("/f0").mode, 0666);
}

TEST(create_private) {
    setup();
    CHECK_EQ(make_file(&ALICE, "/p", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(stat_of("/p").mode, 0600);
    CHECK_EQ(stat_of("/p").uid, 1001);
    CHECK_EQ(fs_mkdir_flags(&ALICE, "/pd", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(stat_of("/pd").mode, 0700);
    CHECK_EQ(stat_of("/pd").uid, 1001);
    CHECK_EQ(fs_mkdir_flags(&FS_ROOT, "/rd", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(stat_of("/rd").mode, 0700);
    CHECK_EQ(stat_of("/rd").uid, 0);
    CHECK_EQ(fs_mkdir_flags(&ALICE, "/x", FS_O_WRITE), FS_INVAL);
    CHECK(!exists("/x"));
    fs_file_t f;                        // the flag with the other open flags
    CHECK_EQ(fs_open(&f, &ALICE, "/q", FS_O_READ | FS_O_WRITE | FS_O_CREATE | FS_O_EXCL |
                                       FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(stat_of("/q").mode, 0600);
}

// The fixed mask: nothing any create makes is writable by group or others.
TEST(create_mask) {
    const fs_cred_t *who[] = { &ALICE, &FS_USER, &FS_ROOT, &FS_SYSTEM };
    for (size_t i = 0; i < sizeof who / sizeof who[0]; i++)
        for (int dir = 0; dir < 2; dir++)
            for (int priv = 0; priv < 2; priv++) {
                fs_owner_t o = fs_made_owner(who[i], dir, priv ? FS_O_PRIVATE : 0);
                CHECK_EQ(o.mode & FS_UMASK, 0);
                CHECK_EQ(o.mode & (FS_MODE_SETID | FS_MODE_STICKY), 0);
                CHECK_EQ(o.mode, priv ? (dir ? 0700 : 0600) : (dir ? 0755 : 0644));
            }
}

// chmod is the owner's and root's; set-uid and set-gid never stay, the sticky bit only on a
// directory.
TEST(set_mode_rights) {
    setup();
    CHECK_EQ(make_file(&ALICE, "/a", 0), FS_OK);
    CHECK_EQ(fs_mkdir(&ALICE, "/ad"), FS_OK);
    CHECK_EQ(fs_set_mode(&ALICE, "/a", 0600), FS_OK);
    CHECK_EQ(stat_of("/a").mode, 0600);
    CHECK_EQ(fs_set_mode(&BOB, "/a", 0666), FS_ACCES);
    CHECK_EQ(fs_set_mode(&FS_USER, "/a", 0666), FS_ACCES);
    CHECK_EQ(stat_of("/a").mode, 0600);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/a", 0640), FS_OK);
    CHECK_EQ(fs_set_mode(&ROOT_1000, "/a", 0660), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/a", 0664), FS_OK);
    CHECK_EQ(stat_of("/a").mode, 0664);
    CHECK_EQ(fs_set_mode(&ALICE, "/a", 06755), FS_OK);         // set-id dropped
    CHECK_EQ(stat_of("/a").mode, 0755);
    CHECK_EQ(fs_set_mode(&ALICE, "/a", 01644), FS_OK);         // no sticky file
    CHECK_EQ(stat_of("/a").mode, 0644);
    CHECK_EQ(fs_set_mode(&ALICE, "/ad", 01777), FS_OK);        // a sticky directory
    CHECK_EQ(stat_of("/ad").mode, 01777);
    CHECK_EQ(fs_set_mode(&ALICE, "/ad/.", 0755), FS_OK);       // named by itself
    CHECK_EQ(stat_of("/ad").mode, 0755);
    CHECK_EQ(fs_set_mode(&ALICE, "/a", 010000), FS_INVAL);
    CHECK_EQ(fs_set_mode(&ALICE, "/none", 0644), FS_NOENT);
    // A file root made is root's: a user doesn't change its mode.
    put("/r", "x");
    CHECK_EQ(fs_set_mode(&ALICE, "/r", 0666), FS_ACCES);
    CHECK_EQ(stat_of("/r").mode, 0644);
    // An open file's mode may change (the test is at the open).
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &ALICE, "/a", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_set_mode(&ALICE, "/a", 0600), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// fs_close_as(): a file closed with a date and a mode, the mode as fs_set_mode() gives one, both
// to the file the handle has open. No name is asked of the card for it, and the backend is
// called once more than for a plain close: for the open file's owner.
static unsigned names_asked(void) {
    return hook_calls(HOOK_OPEN) + hook_calls(HOOK_STAT) + hook_calls(HOOK_KEY_OF);
}

static fs_err_t open_to_write(fs_file_t *f, const fs_cred_t *who, const char *path, bool write) {
    fs_err_t err = fs_open(f, who, path, FS_O_WRITE);
    size_t n;
    if (err == FS_OK && write)
        err = fs_write(f, "y", 1, &n);
    return err;
}

// fs_set_open(): the same at once, with the file still open. What is written after it dates the file anew.
TEST(an_open_files_date_and_mode) {
    setup();
    hook_set_time(1700000000);
    fs_file_t f;
    size_t n;
    fs_time_t t = fs_time_s(1500000000);
    unsigned mode = 0644;
    CHECK_EQ(fs_open(&f, &ALICE, "/a", FS_O_WRITE | FS_O_CREATE | FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_write(&f, "abc", 3, &n), FS_OK);
    CHECK_EQ(fs_set_open(&f, &ALICE, &t, &mode), FS_OK);
    CHECK_EQ(stat_of("/a").mode, 0644);
    CHECK_EQ(stat_of("/a").mtime.sec, 1500000000);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(stat_of("/a").mtime.sec, 1500000000);              // the close leaves it
    CHECK_EQ(stat_of("/a").size, 3);
    // Written after it; and one of the two alone, which leaves the other.
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", true), FS_OK);
    CHECK_EQ(fs_set_open(&f, &ALICE, &t, NULL), FS_OK);
    CHECK_EQ(fs_write(&f, "z", 1, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(stat_of("/a").mtime.sec == 1700000000 && stat_of("/a").mode == 0644);
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", false), FS_OK);
    CHECK_EQ(fs_set_open(&f, &ALICE, &t, NULL), FS_OK);
    mode = 07750;                                               // set-uid, set-gid and sticky never stay
    CHECK_EQ(fs_set_open(&f, &ALICE, NULL, &mode), FS_OK);
    CHECK(stat_of("/a").mtime.sec == 1500000000 && stat_of("/a").mode == 0750);
    CHECK_EQ(fs_set_open(&f, &ALICE, NULL, NULL), FS_OK);
    // Refused, and nothing changed: another's file, a mode or a time that is none, a card that fails.
    fs_time_t bad = fs_time_s(-1);
    unsigned none = 010000, other = 0600;
    CHECK_EQ(fs_set_open(&f, &BOB, &t, NULL), FS_ACCES);
    CHECK_EQ(fs_set_open(&f, &BOB, NULL, &other), FS_ACCES);
    CHECK_EQ(fs_set_open(&f, &ALICE, NULL, &none), FS_INVAL);
    CHECK_EQ(fs_set_open(&f, &ALICE, &bad, &other), FS_INVAL);
    CHECK(stat_of("/a").mtime.sec == 1500000000 && stat_of("/a").mode == 0750);
    CHECK_EQ(fs_set_open(&f, &FS_ROOT, NULL, &other), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_set_open(&f, &ALICE, &t, NULL), FS_STALE);
    CHECK_EQ(fs_open(&f, &ALICE, "/a", FS_O_READ), FS_OK);
    CHECK_EQ(fs_set_open(&f, &ALICE, &t, &mode), FS_ACCES);     // open to write only
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(stat_of("/a").mtime.sec == 1500000000 && stat_of("/a").mode == 0600);
    CHECK_EQ(fs_table_in_use(), 0);
}

TEST(close_as_sets_a_files_date_and_mode_as_it_closes_it) {
    setup();
    hook_set_time(1700000000);
    fs_file_t f;
    size_t n;
    fs_time_t t = fs_time_s(1500000000);
    CHECK_EQ(fs_open(&f, &ALICE, "/a", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE),
             FS_OK);
    CHECK_EQ(fs_write(&f, "abc", 3, &n), FS_OK);
    CHECK_EQ(stat_of("/a").mode, 0600);
    unsigned names = names_asked(), closes = hook_calls(HOOK_CLOSE);
    unsigned owners = hook_calls(HOOK_FSTAT);
    CHECK_EQ(fs_close_as(&f, &ALICE, &t, 0644), FS_OK);
    CHECK_EQ(names_asked(), names);                     // no name was looked up
    CHECK_EQ(hook_calls(HOOK_CLOSE) - closes, 1);       // the one close has both
    CHECK_EQ(hook_calls(HOOK_FSTAT) - owners, 1);       // the open file's owner
    fs_stat_t st = stat_of("/a");
    CHECK_EQ(st.mode, 0644);
    CHECK_EQ(st.mtime.sec, 1500000000);
    CHECK_EQ(st.uid, 1001);
    CHECK_EQ(st.size, 3);
    CHECK_EQ(fs_close_as(&f, &ALICE, &t, 0600), FS_STALE);      // closed already
    CHECK_EQ(fs_close(&f), FS_STALE);
    CHECK_EQ(stat_of("/a").mode, 0644);
    // The date alone: the mode is the one the file has. Written or not.
    t = fs_time_s(1400000000);
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", false), FS_OK);
    CHECK_EQ(fs_close_as(&f, &ALICE, &t, 0644), FS_OK);
    st = stat_of("/a");
    CHECK_EQ(st.mode, 0644);
    CHECK_EQ(st.mtime.sec, 1400000000);
    // The mode alone: a handle that wrote nothing leaves the time, one that wrote gives the
    // clock's, as fs_close() does.
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", false), FS_OK);
    CHECK_EQ(fs_close_as(&f, &ALICE, NULL, 0640), FS_OK);
    st = stat_of("/a");
    CHECK_EQ(st.mode, 0640);
    CHECK_EQ(st.mtime.sec, 1400000000);
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", true), FS_OK);
    CHECK_EQ(fs_close_as(&f, &ALICE, NULL, 0600), FS_OK);
    st = stat_of("/a");
    CHECK_EQ(st.mode, 0600);
    CHECK_EQ(st.mtime.sec, 1700000000);
    // A time the card can't hold: a plain close, as fs_close_at()'s, and the mode all the same.
    hook_set_time(1700000100);
    t = fs_time_s(-1);
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", true), FS_OK);
    CHECK_EQ(fs_close_as(&f, &ALICE, &t, 0444), FS_OK);
    st = stat_of("/a");
    CHECK_EQ(st.mode, 0444);
    CHECK_EQ(st.mtime.sec, 1700000100);
    CHECK_EQ(fs_set_mode(&ALICE, "/a", 0600), FS_OK);
    // Set-uid and set-gid never stay, nor the sticky bit on a file.
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", false), FS_OK);
    CHECK_EQ(fs_close_as(&f, &ALICE, NULL, 07755), FS_OK);
    CHECK_EQ(stat_of("/a").mode, 0755);
    // Root and the system give a mode to anybody's file; the file stays its owner's.
    const fs_cred_t *const roots[] = { &FS_ROOT, &ROOT_1000, &FS_SYSTEM };
    for (unsigned i = 0; i < 3; i++) {
        t = fs_time_s(1300000000 + i);
        CHECK_EQ(open_to_write(&f, roots[i], "/a", false), FS_OK);
        CHECK_EQ(fs_close_as(&f, roots[i], &t, 0640 + i), FS_OK);
        st = stat_of("/a");
        CHECK_EQ(st.mode, 0640 + i);
        CHECK_EQ(st.mtime.sec, 1300000000 + i);
        CHECK_EQ(st.uid, 1001);
    }
    // Root's own file, as root.
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/r", FS_O_WRITE | FS_O_CREATE | FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_close_as(&f, &FS_ROOT, &t, 0644), FS_OK);
    st = stat_of("/r");
    CHECK_EQ(st.mode, 0644);
    CHECK_EQ(st.uid, 0);
    CHECK_EQ(fs_table_in_use(), 0);
}

// A mode that is refused is refused before anything changes: the file is closed as
// fs_close_at() closes it, with the mode it had, and the call says why.
TEST(close_as_refuses_a_mode_and_closes_the_file_as_it_was) {
    setup();
    hook_set_time(1700000000);
    fs_file_t f;
    fs_time_t t = fs_time_s(1500000000);
    CHECK_EQ(make_file(&ALICE, "/a", 0), FS_OK);
    CHECK_EQ(fs_set_mode(&ALICE, "/a", 0666), FS_OK);
    CHECK_EQ(fs_set_times(&ALICE, "/a", fs_time_s(1200000000)), FS_OK);
    // Somebody who may write the file but doesn't own it; a uid of 0 without root's flag owns
    // nothing, root's files neither.
    put_as(0, "/r", "x");
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/r", 0666), FS_OK);
    CHECK_EQ(fs_set_times(&FS_ROOT, "/r", fs_time_s(1200000000)), FS_OK);
    static const fs_cred_t ZERO = { .uid = 0, .gid = 0 };
    const struct {
        const fs_cred_t *who;
        const char *path;
    } others[] = { { &BOB, "/a" }, { &FS_USER, "/a" }, { &ALICE, "/r" }, { &ZERO, "/r" } };
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        t = fs_time_s(1500000000 + (int64_t)i);
        CHECK_EQ(open_to_write(&f, others[i].who, others[i].path, false), FS_OK);
        CHECK_EQ(fs_close_as(&f, others[i].who, &t, 0777), FS_ACCES);
        CHECK_EQ(fs_close(&f), FS_STALE);                   // closed all the same
        fs_stat_t st = stat_of(others[i].path);
        CHECK_EQ(st.mode, 0666);
        CHECK_EQ(st.mtime.sec, t.sec);                              // as fs_close_at() closes it
    }
    // Refused, and the close fails too: the refusal is what the call says.
    CHECK_EQ(open_to_write(&f, &BOB, "/a", true), FS_OK);
    hook_fail(HOOK_CLOSE, 1, FS_IO);
    CHECK_EQ(fs_close_as(&f, &BOB, &t, 0777), FS_ACCES);
    CHECK_EQ(fs_close(&f), FS_STALE);
    CHECK_EQ(stat_of("/a").mode, 0666);
    // A mode with a bit past 07777.
    t = fs_time_s(1600000000);
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", false), FS_OK);
    CHECK_EQ(fs_close_as(&f, &ALICE, &t, 010000), FS_INVAL);
    CHECK_EQ(fs_close(&f), FS_STALE);
    fs_stat_t st = stat_of("/a");
    CHECK_EQ(st.mode, 0666);
    CHECK_EQ(st.mtime.sec, 1600000000);
    CHECK_EQ(open_to_write(&f, &FS_ROOT, "/a", false), FS_OK);
    CHECK_EQ(fs_close_as(&f, &FS_ROOT, NULL, 010644), FS_INVAL);
    CHECK_EQ(stat_of("/a").mode, 0666);
    // A handle opened only to read: no mode and no time, the owner's and root's too.
    const fs_cred_t *const readers[] = { &ALICE, &FS_ROOT };
    for (unsigned i = 0; i < 2; i++) {
        t = fs_time_s(1650000000);
        CHECK_EQ(fs_open(&f, readers[i], "/a", FS_O_READ), FS_OK);
        CHECK_EQ(fs_close_as(&f, readers[i], &t, 0600), FS_ACCES);
        CHECK_EQ(fs_close(&f), FS_STALE);
        st = stat_of("/a");
        CHECK_EQ(st.mode, 0666);
        CHECK_EQ(st.mtime.sec, 1600000000);
    }
    // On a card that isn't adopted (permissions.md §6) root alone gives a mode, as with
    // fs_set_mode(): the owner's credential on a handle that root opened gets none there.
    for (int adopted = 0; adopted < 2; adopted++) {
        const fs_cred_t *const who[] = { &ALICE, &FS_ROOT };
        fs_owners_t before = fs_card_owners();
        for (unsigned i = 0; i < 2; i++) {
            bool given = adopted || i;
            CHECK_EQ(fs_set_mode(&FS_ROOT, "/a", 0666), FS_OK);
            CHECK_EQ(open_to_write(&f, &FS_ROOT, "/a", false), FS_OK);
            fs_set_card_owners(adopted ? FS_OWNERS_OURS : FS_OWNERS_OTHER);
            CHECK_EQ(fs_close_as(&f, who[i], NULL, 0640), given ? FS_OK : FS_ACCES);
            CHECK_EQ(fs_close(&f), FS_STALE);
            fs_set_card_owners(before);
            CHECK_EQ(stat_of("/a").mode, given ? 0640 : 0666);
        }
    }
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/a", 0666), FS_OK);
    // The open file's owner can't be read: no mode, and that error.
    t = fs_time_s(1700000000);
    CHECK_EQ(fs_set_mode(&ALICE, "/a", 0600), FS_OK);
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", false), FS_OK);
    hook_fail(HOOK_FSTAT, 1, FS_IO);
    CHECK_EQ(fs_close_as(&f, &ALICE, &t, 0644), FS_IO);
    CHECK_EQ(fs_close(&f), FS_STALE);
    CHECK_EQ(stat_of("/a").mode, 0600);
    // The close fails: its error, and the file is no wider than it was.
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", true), FS_OK);
    hook_fail(HOOK_CLOSE, 1, FS_IO);
    CHECK_EQ(fs_close_as(&f, &ALICE, &t, 0644), FS_IO);
    CHECK_EQ(fs_close(&f), FS_STALE);
    CHECK_EQ(stat_of("/a").mode, 0600);
    // Nothing is held after any of them.
    CHECK_EQ(fs_table_in_use(), 0);
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", false), FS_OK);
    CHECK_EQ(fs_close_as(&f, &ALICE, NULL, 0644), FS_OK);
    CHECK_EQ(stat_of("/a").mode, 0644);
    // A handle from before a card change: closed, with what fs_close() says of it, and no call
    // to the backend. The file on the card has the mode it had.
    CHECK_EQ(open_to_write(&f, &ALICE, "/a", false), FS_OK);
    unsigned closes = hook_calls(HOOK_CLOSE), owners = hook_calls(HOOK_FSTAT);
    hook_card_change(true);
    CHECK_EQ(fs_close_as(&f, &ALICE, &t, 0600), FS_STALE);
    CHECK_EQ(hook_calls(HOOK_CLOSE), closes);
    CHECK_EQ(hook_calls(HOOK_FSTAT), owners);
    CHECK_EQ(fs_close(&f), FS_STALE);
    CHECK_EQ(stat_of("/a").mode, 0644);
    CHECK_EQ(fs_table_in_use(), 0);
}

// chown is root's, and refused as busy for a file that is open, but for other users' readers
// (readers_give_way_to_root_and_the_owner).
TEST(set_owner_rights) {
    setup();
    CHECK_EQ(make_file(&ALICE, "/a", 0), FS_OK);
    CHECK_EQ(fs_set_owner(&ALICE, "/a", 1002, 1002), FS_ACCES);  // not even the owner
    CHECK_EQ(fs_set_owner(&FS_USER, "/a", 1002, 1002), FS_ACCES);
    CHECK_EQ(stat_of("/a").uid, 1001);
    CHECK_EQ(fs_set_owner(&ROOT_1000, "/a", 1002, 1001), FS_OK);
    CHECK_EQ(stat_of("/a").uid, 1002);
    CHECK_EQ(stat_of("/a").gid, 1001);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &ROOT_1000, "/a", FS_O_READ), FS_OK);  // root's own reader is busy too
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/a", 0, 0), FS_BUSY);
    CHECK_EQ(stat_of("/a").uid, 1002);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/a", 0, 0), FS_OK);
    CHECK_EQ(stat_of("/a").uid, 0);
    // Another file open doesn't make this one busy.
    CHECK_EQ(make_file(&ALICE, "/b", 0), FS_OK);
    CHECK_EQ(fs_open(&f, &ALICE, "/b", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/a", 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/b", 0, 0), FS_BUSY);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/none", 0, 0), FS_NOENT);
}

// What a file written under a temporary name takes from the one it replaces: the mode, and when
// root replaces it, the owner and group.
TEST(take_mode_and_roots_owner) {
    setup();
    CHECK_EQ(make_file(&ALICE, "/old", 0), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/old", 1001, 1005), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/old", 0664), FS_OK);
    CHECK_EQ(make_file(&FS_ROOT, "/r", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_take_mode(&FS_ROOT, "/r", "/old", FS_MODE_FILE), FS_OK);
    CHECK_EQ(stat_of("/r").uid, 1001);
    CHECK_EQ(stat_of("/r").gid, 1005);
    CHECK_EQ(stat_of("/r").mode, 0664);
    // A private file too: the mode there is nothing to change, the owner is.
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/old", 0600), FS_OK);
    CHECK_EQ(make_file(&FS_ROOT, "/p", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_take_mode(&FS_ROOT, "/p", "/old", FS_MODE_FILE), FS_OK);
    CHECK_EQ(stat_of("/p").uid, 1001);
    CHECK_EQ(stat_of("/p").mode, 0600);
    // Root is the flag, whatever uid comes with it: a file of that uid's is not root's.
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/old", ROOT_1000.uid, ROOT_1000.gid), FS_OK);
    CHECK_EQ(make_file(&ROOT_1000, "/q", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(stat_of("/q").uid, 0);
    CHECK_EQ(fs_take_mode(&ROOT_1000, "/q", "/old", FS_MODE_FILE), FS_OK);
    CHECK_EQ(stat_of("/q").uid, ROOT_1000.uid);
    // The firmware's own stay root's, and a new name is whose it was written as.
    CHECK_EQ(make_file(&FS_SYSTEM, "/s", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_take_mode(&FS_SYSTEM, "/s", "/old", FS_MODE_FILE), FS_OK);
    CHECK_EQ(stat_of("/s").uid, 0);
    CHECK_EQ(make_file(&FS_ROOT, "/n", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_take_mode(&FS_ROOT, "/n", "/none", FS_MODE_FILE), FS_OK);
    CHECK_EQ(stat_of("/n").uid, 0);
    CHECK_EQ(stat_of("/n").mode, 0644);
    // An ordinary user's replacement is that user's, and no file is given to anybody.
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/old", 0666), FS_OK);
    CHECK_EQ(make_file(&BOB, "/b", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_take_mode(&BOB, "/b", "/old", FS_MODE_FILE), FS_OK);
    CHECK_EQ(stat_of("/b").uid, 1002);
    CHECK_EQ(stat_of("/b").mode, 0666);
    // No file at the target only when the look says so. A directory missing on the way to it
    // is a new name too.
    CHECK_EQ(make_file(&FS_ROOT, "/m", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_take_mode(&FS_ROOT, "/m", "/nodir/none", FS_MODE_FILE), FS_OK);
    CHECK_EQ(stat_of("/m").mode, 0644);
    // A look that fails is returned, with nothing changed: the file is root's and private.
    CHECK_EQ(make_file(&FS_ROOT, "/k", FS_O_PRIVATE), FS_OK);
    hook_fail(HOOK_STAT, 1, FS_IO);
    CHECK_EQ(fs_take_mode(&FS_ROOT, "/k", "/old", FS_MODE_FILE), FS_IO);
    CHECK_EQ(stat_of("/k").uid, 0);
    CHECK_EQ(stat_of("/k").mode, 0600);
    // An owner that can't be given (the file is open) is returned, and the mode isn't given.
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_ROOT, "/k", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_take_mode(&FS_ROOT, "/k", "/old", FS_MODE_FILE), FS_BUSY);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(stat_of("/k").uid, 0);
    CHECK_EQ(stat_of("/k").mode, 0600);
    CHECK_EQ(fs_take_mode(&FS_ROOT, "/k", "/old", FS_MODE_FILE), FS_OK);
    CHECK_EQ(stat_of("/k").uid, ROOT_1000.uid);
    CHECK_EQ(stat_of("/k").mode, 0666);
}

// --- the access test (docs/design/permissions.md §3, §4) ---------------------------------------

// Each of the seven calls that change a path: FS_USER is refused on what is root's before
// anything happens, FS_ROOT and FS_SYSTEM pass. One call per cred and path, from scratch.
static fs_err_t change(int call, const fs_cred_t *who, const char *path) {
    char other[96];
    snprintf(other, sizeof other, "%s.2", path);
    fs_file_t f;
    switch (call) {
    case 0: {
        fs_err_t err = fs_open(&f, who, path, FS_O_WRITE | FS_O_CREATE);
        if (err == FS_OK)
            fs_close(&f);
        return err;
    }
    case 1: return fs_remove(who, path);
    case 2: return fs_rename(who, path, other, 0);
    case 3: return fs_mkdir(who, other);
    case 4: return fs_set_times(who, path, fs_time_s(1600000000));
    case 5: return fs_set_mode(who, path, 0600);
    default: return fs_set_owner(who, path, 1, 1);
    }
}

TEST(root_owned_paths_change_only_for_root) {
    static const char *const root_owned[] = { "/sys/x", "/var/conf/x", "/sys/a\\b" };
    // Other names than the root-owned ones (a name is its bytes): put() makes them nobody's.
    static const char *const open_paths[] = { "/home/x", "/var/mail/x", "/sysx", "/SYS/x",
                                              "/sys.", "/sys\\x" };
    const fs_cred_t *creds[] = { &FS_USER, &FS_ROOT, &FS_SYSTEM };
    for (int call = 0; call < 7; call++) {
        bool make = call == 3;
        for (size_t p = 0; p < sizeof root_owned / sizeof root_owned[0]; p++) {
            const char *path = root_owned[p];
            for (int c = 0; c < 3; c++) {
                setup();
                // The mkdir makes `path` itself, in its parent; the rest change it.
                put_as(0, path, "keep");
                if (make)
                    CHECK_EQ(fs_remove(&FS_SYSTEM, path), FS_OK);
                fs_err_t err = make ? fs_mkdir(creds[c], path) : change(call, creds[c], path);
                if (c == 0) {
                    CHECK_EQ(err, FS_ACCES);
                    CHECK_EQ(exists(path), !make);                  // nothing changed
                    if (!make)
                        CHECK(!strcmp(got(path), "keep"));
                } else {
                    CHECK_EQ(err, FS_OK);
                }
            }
        }
        // What is nobody's: all pass for it but a change of owner, which is root's alone.
        for (size_t p = 0; p < sizeof open_paths / sizeof open_paths[0]; p++) {
            setup();
            put(open_paths[p], "keep");
            CHECK_EQ(change(call, &FS_USER, open_paths[p]), call == 6 ? FS_ACCES : FS_OK);
        }
    }
}

TEST(root_owned_open_flags) {
    setup();
    put_as(0, "/sys/f", "keep");
    static const unsigned writes[] = {
        FS_O_WRITE, FS_O_READ | FS_O_CREATE, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC,
        FS_O_READ | FS_O_APPEND, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL,
    };
    fs_file_t f;
    for (size_t i = 0; i < sizeof writes / sizeof writes[0]; i++) {
        // CREATE of a name that is there asks only what the other flags ask: READ alone passes.
        fs_err_t err = fs_open(&f, &FS_USER, "/sys/f", writes[i]);
        CHECK_EQ(err, i == 1 ? FS_OK : i == 4 ? FS_EXIST : FS_ACCES);
        if (err == FS_OK)
            fs_close(&f);
    }
    CHECK(!strcmp(got("/sys/f"), "keep"));
    CHECK_EQ(fs_open(&f, &FS_USER, "/sys/new", FS_O_WRITE | FS_O_CREATE), FS_ACCES);
    CHECK(!exists("/sys/new"));
    // Reading is anyone's while the mode lets it.
    CHECK_EQ(fs_open(&f, &FS_USER, "/sys/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    // Renaming into a directory of root's is a change of it too.
    put("/home/f", "x");
    CHECK_EQ(fs_rename(&FS_USER, "/home/f", "/sys/f2", 0), FS_ACCES);
    CHECK(exists("/home/f"));
    CHECK_EQ(fs_rename(&FS_ROOT, "/home/f", "/sys/f2", 0), FS_OK);
}

// The comparison, one table (§3): owner, group and others; the three bits; the callers that are
// not a class (root, the system). A file under a directory everyone may use, so only the file's
// own bits count. gid == uid for the users, except CAROL, who has alice's gid (the group class
// by the own gid; the groups a credential carries are the tests below).
static const fs_cred_t CAROL = { .uid = 1003, .gid = 1001 };

typedef struct {
    const char *name;
    const fs_cred_t *who;
    int cls;                    // 0 owner, 1 group, 2 others, 3 root (flag)
} actor_t;

static const actor_t actors[] = {
    { "alice (owner)", &ALICE, 0 }, { "carol (group)", &CAROL, 1 }, { "bob (others)", &BOB, 2 },
    { "nobody (others)", &FS_USER, 2 }, { "root", &FS_ROOT, 3 }, { "the system", &FS_SYSTEM, 3 },
    { "root with a user's uid", &ROOT_1000, 3 },
};

static unsigned bits_for(const actor_t *a, unsigned mode) {
    return a->cls == 0 ? (mode >> 6) & 7u : a->cls == 1 ? (mode >> 3) & 7u : mode & 7u;
}

TEST(access_file_bits_by_class) {
    setup();
    put_as(1001, "/f", "abc");
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    for (unsigned mode = 0; mode < 0777u + 1; mode += 1) {      // all 512 rows
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f", (uint16_t)mode), FS_OK);
        for (size_t i = 0; i < sizeof actors / sizeof actors[0]; i++) {
            const actor_t *a = &actors[i];
            unsigned b = a->cls == 3 ? 7u : bits_for(a, mode);
            bool any_x = (mode & 0111u) != 0;
            fs_file_t f;
            fs_err_t err = fs_open(&f, a->who, "/f", FS_O_READ);
            CHECK_EQ(err, (b & 4u) ? FS_OK : FS_ACCES);
            if (err == FS_OK)
                fs_close(&f);
            err = fs_open(&f, a->who, "/f", FS_O_WRITE);
            CHECK_EQ(err, (b & 2u) ? FS_OK : FS_ACCES);
            if (err == FS_OK)
                fs_close(&f);
            // To run: read and execute. Root needs an x bit somewhere. A refusal for the lack of
            // x only where the read passes (the layer's word is then "not marked to run").
            err = fs_open(&f, a->who, "/f", FS_O_READ | FS_O_EXEC);
            fs_err_t want = a->cls == 3 ? (any_x ? FS_OK : FS_NOEXEC)
                          : !(b & 4u) ? FS_ACCES : (b & 1u) ? FS_OK : FS_NOEXEC;
            CHECK_EQ(err, want);
            if (err == FS_OK)
                fs_close(&f);
            // A stat only needs the way to it.
            fs_stat_t st;
            CHECK_EQ(fs_stat(a->who, "/f", &st), FS_OK);
        }
    }
}

TEST(access_directory_bits_by_class) {
    setup();
    put_as(1001, "/d/f", "abc");
    put_as(1001, "/d/g", "abc");
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d/f", 0666), FS_OK);          // the file lets everyone in
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d/g", 0666), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    for (unsigned mode = 0; mode < 0777u + 1; mode++) {              // all 512 rows
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d", (uint16_t)mode), FS_OK);
        for (size_t i = 0; i < sizeof actors / sizeof actors[0]; i++) {
            const actor_t *a = &actors[i];
            unsigned b = a->cls == 3 ? 7u : bits_for(a, mode);
            bool r = b & 4u, w = b & 2u, x = b & 1u;
            fs_stat_t st;
            fs_file_t f;
            fs_dir_t d;
            // Search (x): every name inside, stat and open alike.
            CHECK_EQ(fs_stat(a->who, "/d/f", &st), x ? FS_OK : FS_ACCES);
            fs_err_t err = fs_open(&f, a->who, "/d/f", FS_O_READ);
            CHECK_EQ(err, x ? FS_OK : FS_ACCES);
            if (err == FS_OK)
                fs_close(&f);
            // Listing: read and search.
            err = fs_opendir(&d, a->who, "/d");
            CHECK_EQ(err, (r && x) ? FS_OK : FS_ACCES);
            if (err == FS_OK)
                fs_closedir(&d);
            // Create, write and search.
            err = fs_open(&f, a->who, "/d/new", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL);
            CHECK_EQ(err, (w && x) ? FS_OK : FS_ACCES);
            if (err == FS_OK) {
                fs_close(&f);
                CHECK_EQ(fs_remove(&FS_SYSTEM, "/d/new"), FS_OK);
            }
            err = fs_mkdir(a->who, "/d/nd");
            CHECK_EQ(err, (w && x) ? FS_OK : FS_ACCES);
            if (err == FS_OK)
                CHECK_EQ(fs_remove(&FS_SYSTEM, "/d/nd"), FS_OK);
            // Remove and rename within: write and search, whoever owns the file.
            err = fs_rename(a->who, "/d/g", "/d/h", 0);
            CHECK_EQ(err, (w && x) ? FS_OK : FS_ACCES);
            if (err == FS_OK)
                CHECK_EQ(fs_rename(&FS_SYSTEM, "/d/h", "/d/g", 0), FS_OK);
            if (w && x) {
                put_as(1001, "/d/tmp", "t");
                CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d/tmp", 0666), FS_OK);
            }
            err = fs_remove(a->who, "/d/tmp");
            CHECK_EQ(err, (w && x) ? FS_OK : x ? FS_NOENT : FS_ACCES);
        }
    }
}

// Groups (docs/design/groups.md §3.1): the group class matches the file's gid when it is the
// credential's own or one of the groups it carries. Group gids are 1000 and up in the firmware;
// these use 2000 and 2001. Only the first `ngroups` slots count, whatever the others hold.
static fs_err_t open_as(const fs_cred_t *who, const char *path, unsigned flags) {
    fs_file_t f;
    fs_err_t err = fs_open(&f, who, path, flags);
    if (err == FS_OK)
        CHECK_EQ(fs_close(&f), FS_OK);
    return err;
}

TEST(access_group_class_counts_the_credentials_groups) {
    setup();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    put_as(1001, "/g", "abc");                                  // alice's, group 2000, 0640
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/g", 1001, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/g", 0640), FS_OK);
    put_as(1001, "/h", "abc");                                  // group 2001, 0660
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/h", 1001, 2001), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/h", 0660), FS_OK);
    fs_cred_t member = { .uid = 1004, .gid = 1004, .ngroups = 1, .groups = { 2000 } };
    fs_cred_t member2 = { .uid = 1005, .gid = 1005, .ngroups = 2, .groups = { 2001, 2000 } };
    fs_cred_t last = { .uid = 1006, .gid = 1006, .ngroups = FS_CRED_GROUPS_MAX,
                       .groups = { 1, 2, 3, 4, 5, 6, 7, 2000 } };
    fs_cred_t other = { .uid = 1007, .gid = 1007, .ngroups = 1, .groups = { 2001 } };
    // Group 2000, 0640: read for its members, no write, nothing for anyone else.
    CHECK_EQ(open_as(&member, "/g", FS_O_READ), FS_OK);
    CHECK_EQ(open_as(&member, "/g", FS_O_WRITE), FS_ACCES);
    CHECK_EQ(open_as(&member2, "/g", FS_O_READ), FS_OK);        // the second of its groups
    CHECK_EQ(open_as(&last, "/g", FS_O_READ), FS_OK);           // the eighth
    CHECK_EQ(open_as(&other, "/g", FS_O_READ), FS_ACCES);       // in another group only
    CHECK_EQ(open_as(&BOB, "/g", FS_O_READ), FS_ACCES);         // in none
    CHECK_EQ(open_as(&FS_USER, "/g", FS_O_READ), FS_ACCES);
    // Group 2001, 0660: writable by the members of that one.
    CHECK_EQ(open_as(&member2, "/h", FS_O_WRITE), FS_OK);
    CHECK_EQ(open_as(&other, "/h", FS_O_WRITE), FS_OK);
    CHECK_EQ(open_as(&member, "/h", FS_O_WRITE), FS_ACCES);
    // The owner's own bits come first, and the own gid still works.
    CHECK_EQ(open_as(&ALICE, "/g", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/g", 1001, 1004), FS_OK);   // member's own gid
    CHECK_EQ(open_as(&member, "/g", FS_O_READ), FS_OK);
    CHECK_EQ(open_as(&member2, "/g", FS_O_READ), FS_ACCES);        // 1004 isn't one of its groups
    // A directory by the group: search and listing.
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/d", 1001, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d", 0750), FS_OK);
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &member, "/d"), FS_OK);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    CHECK_EQ(fs_opendir(&d, &other, "/d"), FS_ACCES);
    // To run: the group's x bit.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/h", 1001, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/h", 0750), FS_OK);
    CHECK_EQ(open_as(&member, "/h", FS_O_READ | FS_O_EXEC), FS_OK);
    CHECK_EQ(open_as(&other, "/h", FS_O_READ | FS_O_EXEC), FS_ACCES);
}

// A credential's groups are counted by `ngroups` alone: a slot past it, a count of 0 with
// zeroed gids, and a count too big for the array never match, and gid 0 is no one's group.
TEST(access_group_class_never_matches_an_empty_slot) {
    setup();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    put_as(1001, "/z", "abc");                                  // gid 0, group-only: 0070
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/z", 1001, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/z", 0070), FS_OK);
    put_as(1001, "/s", "abc");                                  // group 2000, group-only
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/s", 1001, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s", 0070), FS_OK);
    fs_cred_t none = { .uid = 1004, .gid = 1004 };              // no groups, all slots zero
    fs_cred_t stale = { .uid = 1005, .gid = 1005, .ngroups = 0, .groups = { 2000, 2000 } };
    fs_cred_t big = { .uid = 1006, .gid = 1006, .ngroups = 255 };    // clamped: slots are zero
    fs_cred_t zero_gid = { .uid = 1007, .gid = 0, .ngroups = 1, .groups = { 0 } };
    fs_cred_t uid0 = { .uid = 0, .gid = 0, .ngroups = 3 };      // a credential built by mistake
    const fs_cred_t *all[] = { &none, &stale, &big, &zero_gid, &uid0 };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        CHECK_EQ(open_as(all[i], "/z", FS_O_READ), FS_ACCES);   // gid 0 is nobody's group
        CHECK_EQ(open_as(all[i], "/s", FS_O_READ), FS_ACCES);
    }
    // A count past the array never reads past it: the 8 slots count, nothing more.
    fs_cred_t full = { .uid = 1008, .gid = 1008, .ngroups = 200,
                       .groups = { 1, 2, 3, 4, 5, 6, 7, 2000 } };
    CHECK_EQ(open_as(&full, "/s", FS_O_READ), FS_OK);
    // Root and the system pass whatever groups they carry or lack.
    CHECK_EQ(open_as(&FS_ROOT, "/s", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(open_as(&FS_SYSTEM, "/z", FS_O_READ | FS_O_WRITE), FS_OK);
}

// Pointers see a change at the next check, the same credential in place (what files_cred_
// groups_changed() does to the table's); an open file stays open.
TEST(access_group_change_counts_at_the_next_check) {
    setup();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    put_as(1001, "/g", "abc");
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/g", 1001, 2000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/g", 0640), FS_OK);
    fs_cred_t who = { .uid = 1004, .gid = 1004 };
    const fs_cred_t *held = &who;
    CHECK_EQ(open_as(held, "/g", FS_O_READ), FS_ACCES);
    who.groups[0] = 2000;                                       // joined
    who.ngroups = 1;
    CHECK_EQ(open_as(held, "/g", FS_O_READ), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, held, "/g", FS_O_READ), FS_OK);
    who = (fs_cred_t){ .uid = 1004, .gid = 1004 };              // left, or the group was deleted
    CHECK_EQ(open_as(held, "/g", FS_O_READ), FS_ACCES);         // the next check
    char buf[4];
    size_t n = 0;
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &n), FS_OK);          // the open file stays open
    CHECK_EQ(n, 3);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// The way to a file is every directory's x: a file anyone may run isn't run through a closed one.
TEST(access_the_way_needs_search_on_each_directory) {
    setup();
    put_as(1001, "/a/b/f", "run");
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/a/b/f", 0755), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/a/b", 0755), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/a", 0711), FS_OK);           // search, no listing
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &BOB, "/a/b/f", FS_O_READ | FS_O_EXEC), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &BOB, "/a"), FS_ACCES);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/a/b", 0744), FS_OK);          // r, no x: the way is shut
    CHECK_EQ(fs_open(&f, &BOB, "/a/b/f", FS_O_READ | FS_O_EXEC), FS_ACCES);
    CHECK_EQ(fs_open(&f, &BOB, "/a/b/f", FS_O_READ), FS_ACCES);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&BOB, "/a/b/f", &st), FS_ACCES);
    CHECK_EQ(fs_open(&f, &ALICE, "/a/b/f", FS_O_READ | FS_O_EXEC), FS_OK);   // her own: owner bits
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/a/b/f", FS_O_READ | FS_O_EXEC), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    // A missing name is "no such file" only where the directory may be searched.
    CHECK_EQ(fs_open(&f, &BOB, "/a/b/none", FS_O_READ), FS_ACCES);
    CHECK_EQ(fs_open(&f, &BOB, "/a/none", FS_O_READ), FS_NOENT);
}

// FS_NOEXEC only where the read passes; a file one may run but not read is "permission denied"
// (to run is to read the script).
TEST(access_exec_words) {
    setup();
    put_as(1001, "/f", "x");
    fs_file_t f;
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f", 0644), FS_OK);
    CHECK_EQ(fs_open(&f, &BOB, "/f", FS_O_READ | FS_O_EXEC), FS_NOEXEC);
    CHECK_EQ(fs_open(&f, &ALICE, "/f", FS_O_READ | FS_O_EXEC), FS_NOEXEC);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f", 0711), FS_OK);
    CHECK_EQ(fs_open(&f, &BOB, "/f", FS_O_READ | FS_O_EXEC), FS_ACCES);
    CHECK_EQ(fs_open(&f, &ALICE, "/f", FS_O_READ | FS_O_EXEC), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_open(&f, &BOB, "/f", FS_O_READ), FS_ACCES);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f", 0), FS_OK);                  // no bit at all
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/f", FS_O_READ | FS_O_EXEC), FS_NOEXEC);   // root: one x needed
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/f", FS_O_READ), FS_OK);                  // read, no flag asked
    CHECK_EQ(fs_close(&f), FS_OK);
    // A directory is no program.
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/dir"), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/dir", FS_O_READ | FS_O_EXEC), FS_ISDIR);
    // The word of each.
    CHECK(!strcmp(fs_strerror(FS_NOEXEC), "not marked to run: chmod +x"));
}

// A file marked and opened to run stays what it was opened as: chmod and a swap after the open
// change nothing for the open handle, and the next open tests again.
TEST(access_exec_tested_at_each_open) {
    setup();
    put_as(1001, "/s", "one");
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s", 0755), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &BOB, "/s", FS_O_READ | FS_O_EXEC), FS_OK);
    CHECK_EQ(fs_set_mode(&ALICE, "/s", 0644), FS_OK);                   // unmarked meanwhile
    char buf[4];
    size_t n = 0;
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &n), FS_OK);                  // the open one reads on
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_open(&f, &BOB, "/s", FS_O_READ | FS_O_EXEC), FS_NOEXEC);   // the next open asks
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/s", 1002, 1002), FS_OK);          // given away
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s", 0700), FS_OK);
    CHECK_EQ(fs_open(&f, &ALICE, "/s", FS_O_READ | FS_O_EXEC), FS_ACCES);
    CHECK_EQ(fs_open(&f, &BOB, "/s", FS_O_READ | FS_O_EXEC), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// The sticky directory (/var/inbox, /tmp): an entry goes only by its owner, the directory's owner
// or root; the directory's write bit lets anyone add.
TEST(access_sticky_directory) {
    setup();
    put_as(0, "/t/x", "root's");
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/t", 01777), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/t/x", 0666), FS_OK);
    CHECK_EQ(make_file(&ALICE, "/t/a", 0), FS_OK);
    CHECK_EQ(make_file(&BOB, "/t/b", 0), FS_OK);
    CHECK_EQ(fs_mkdir(&ALICE, "/t/ad"), FS_OK);
    // Others': not removed, not renamed away, not replaced; the file stays.
    CHECK_EQ(fs_remove(&BOB, "/t/a"), FS_ACCES);
    CHECK_EQ(fs_rename(&BOB, "/t/a", "/t/a2", 0), FS_ACCES);
    CHECK_EQ(fs_rename(&BOB, "/t/b", "/t/a", FS_RENAME_REPLACE), FS_ACCES);
    CHECK_EQ(fs_remove(&BOB, "/t/ad"), FS_ACCES);
    CHECK_EQ(fs_remove(&ALICE, "/t/x"), FS_ACCES);                      // root's file
    CHECK(exists("/t/a") && exists("/t/b") && exists("/t/x") && exists("/t/ad"));
    // Their own, the directory owner's (root here), root's:
    CHECK_EQ(fs_rename(&BOB, "/t/b", "/t/b2", 0), FS_OK);
    CHECK_EQ(fs_remove(&BOB, "/t/b2"), FS_OK);
    CHECK_EQ(fs_remove(&ALICE, "/t/ad"), FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/t/a"), FS_OK);
    CHECK_EQ(make_file(&ALICE, "/t/c", 0), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/t/c"), FS_OK);
    // The directory's own owner (not root: alice's directory) removes others' entries.
    CHECK_EQ(fs_mkdir(&ALICE, "/at"), FS_OK);
    CHECK_EQ(fs_set_mode(&ALICE, "/at", 01777), FS_OK);
    CHECK_EQ(make_file(&BOB, "/at/b", 0), FS_OK);
    CHECK_EQ(fs_remove(&CAROL, "/at/b"), FS_ACCES);
    CHECK_EQ(fs_remove(&ALICE, "/at/b"), FS_OK);
    // Without the bit anyone with w and x on the directory removes anything in it.
    CHECK_EQ(fs_set_mode(&ALICE, "/at", 0777), FS_OK);
    CHECK_EQ(make_file(&BOB, "/at/b", 0), FS_OK);
    CHECK_EQ(fs_remove(&CAROL, "/at/b"), FS_OK);
}

// chmod and touch are the owner's and root's; chown root's (set_mode_rights has the rest).
TEST(access_owner_calls) {
    setup();
    put_as(1001, "/f", "x");
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/f", 0666), FS_OK);               // everyone may write it
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    CHECK_EQ(fs_set_times(&BOB, "/f", fs_time_s(1600000000)), FS_ACCES);
    CHECK_EQ(fs_set_mode(&BOB, "/f", 0600), FS_ACCES);
    CHECK_EQ(fs_set_owner(&BOB, "/f", 1002, 1002), FS_ACCES);
    CHECK_EQ(fs_set_times(&ALICE, "/f", fs_time_s(1600000000)), FS_OK);
    CHECK_EQ(fs_set_times(&FS_ROOT, "/f", fs_time_s(1600000001)), FS_OK);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/f", fs_time_s(1600000002)), FS_OK);
    CHECK_EQ(fs_set_times(&CAROL, "/f", fs_time_s(1600000003)), FS_ACCES);         // the group isn't the owner
}

// --- the open-file table --------------------------------------------------------------------

TEST(table_conflicts) {
    setup();
    put("/f", "abc");
    fs_file_t r1, r2, w;
    // Other spellings of the same file: '//' and ".".
    const char *alias1 = "//f", *alias2 = "/./f";
    CHECK_EQ(fs_open(&r1, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&r2, &FS_USER, alias1, FS_O_READ), FS_OK);     // readers share
    CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE), FS_BUSY);
    CHECK_EQ(fs_open(&w, &FS_USER, alias2, FS_O_READ | FS_O_WRITE), FS_BUSY);
    CHECK_EQ(fs_close(&r1), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE), FS_BUSY);
    CHECK_EQ(fs_close(&r2), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_open(&r1, &FS_USER, "/f", FS_O_READ), FS_BUSY);     // a writer excludes all
    CHECK_EQ(fs_open(&r2, &FS_USER, "/f", FS_O_WRITE), FS_BUSY);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(fs_open(&r1, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close(&r1), FS_OK);
}

// A refused open changes nothing: no truncation, no creation.
TEST(table_refusal_changes_nothing) {
    setup();
    put("/f", "abc");
    fs_file_t r, w;
    CHECK_EQ(fs_open(&r, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_BUSY);
    CHECK(!strcmp(got("/f"), "abc"));
    CHECK(!strcmp(read_rest(&r), "abc"));
    CHECK_EQ(fs_close(&r), FS_OK);
}

// An emptying open of a file with contents keys the table by the file, as any other open does:
// two such files open at once don't clash, and one conflicts with its own reader. (FatFs on
// exFAT took the key from where freeing the chain left its window.)
TEST(table_emptying_opens_key_by_the_file) {
    setup();
    put("/d1/a", "one");
    put("/d2/a", "two");
    fs_file_t a, b, r;
    CHECK_EQ(fs_open(&a, &FS_USER, "/d1/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_open(&b, &FS_USER, "/d2/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_close(&b), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_USER, "/d1/a", FS_O_READ), FS_BUSY);
    CHECK_EQ(fs_close(&a), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_USER, "/d1/a", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&a, &FS_USER, "/d1/a", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_BUSY);
    CHECK_EQ(fs_close(&r), FS_OK);
}

static void check_revoked(fs_file_t *r) {
    char buf[8];
    size_t n = 1;
    CHECK_EQ(fs_read(r, buf, sizeof buf, &n), FS_REVOKED);
    CHECK_EQ(n, 0);
    CHECK_EQ(fs_seek(r, 0), FS_REVOKED);
    CHECK_EQ(fs_gets(r, buf, sizeof buf, &n), FS_REVOKED);
    CHECK_EQ(fs_close(r), FS_OK);
}

TEST(table_remove_rename_busy) {
    setup();
    put("/f", "abc");
    put("/g", "def");
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_BUSY);
    CHECK_EQ(fs_remove(&FS_USER, "/./f"), FS_BUSY);
    // An open destination: a plain rename can't take its name, so FS_EXIST on every backend;
    // the layer checks a destination only for a replace.
    CHECK_EQ(fs_rename(&FS_USER, "/g", "/f", 0), FS_EXIST);
    CHECK_EQ(fs_rename(&FS_USER, "/g", "/h", 0), FS_OK);             // others go on
    CHECK_EQ(fs_remove(&FS_USER, "/h"), FS_OK);
    CHECK(exists("/f"));
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_OK);
}

// A file open to read takes another name, and its readers read on: any user's, by anybody who may
// change the directory, a yielding one too, over a name that is there or not.
TEST(rename_while_read) {
    for (int over = 0; over < 2; over++) {
        setup();
        put("/f", "abcdef");
        CHECK_EQ(fs_mkdir(&FS_USER, "/d2"), FS_OK);
        if (over)
            put("/d2/g", "old");
        fs_file_t mine, roots, yields, w;
        char b[4] = "";
        size_t n;
        CHECK_EQ(fs_open(&mine, &FS_USER, "/f", FS_O_READ), FS_OK);
        CHECK_EQ(fs_open(&roots, &FS_ROOT, "/f", FS_O_READ), FS_OK);
        CHECK_EQ(fs_open(&yields, &FS_USER, "/f", FS_O_READ | FS_O_YIELD), FS_OK);
        CHECK_EQ(fs_read(&mine, b, 3, &n), FS_OK);
        CHECK_EQ(fs_rename(&FS_USER, "/f", "/d2/g", over ? FS_RENAME_REPLACE : 0), FS_OK);
        put("/f", "another");                                       // the old name is free
        CHECK(!strcmp(read_rest(&mine), "def"));
        CHECK(!strcmp(read_rest(&roots), "abcdef"));
        CHECK(!strcmp(read_rest(&yields), "abcdef"));
        // It is the same open file under the new name, and the old name's file is nobody's.
        CHECK_EQ(fs_open(&w, &FS_USER, "/d2/g", FS_O_WRITE), FS_BUSY);
        CHECK_EQ(fs_remove(&FS_USER, "/d2/g"), FS_BUSY);
        CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_OK);
        CHECK_EQ(fs_close(&mine), FS_OK);
        CHECK_EQ(fs_close(&roots), FS_OK);
        CHECK_EQ(fs_remove(&FS_USER, "/d2/g"), FS_OK);              // only the yielding one is left
        check_revoked(&yields);
        CHECK_EQ(fs_table_in_use(), 0);
    }
}

// What stays refused: a file open to write, by its writer too, and a replace over an open file. Onto
// itself nothing changes, and nobody is asked.
TEST(rename_while_open_refused) {
    setup();
    put("/f", "abc");
    put("/g", "def");
    fs_file_t w, r;
    for (unsigned replace = 0; replace <= FS_RENAME_REPLACE; replace++) {
        CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE), FS_OK);
        CHECK_EQ(fs_rename(&FS_USER, "/f", "/h", replace), FS_BUSY);
        CHECK_EQ(fs_rename(&FS_ROOT, "/f", "/h", replace), FS_BUSY);
        CHECK_EQ(fs_close(&w), FS_OK);
        CHECK_EQ(fs_open(&r, &FS_USER, "/f", FS_O_READ), FS_OK);
        CHECK_EQ(fs_rename(&FS_USER, "/f", "/f", replace), FS_OK);
        CHECK_EQ(fs_rename(&FS_USER, "/g", "/f", replace), replace ? FS_BUSY : FS_EXIST);
        CHECK(!strcmp(read_rest(&r), "abc"));
        CHECK_EQ(fs_close(&r), FS_OK);
    }
    CHECK(!strcmp(got("/g"), "def"));
    CHECK_EQ(fs_table_in_use(), 0);
}

// 16 files at once (the table), 32 handles at once (the records), by root: an ordinary credential
// has 12 and 24 (ordinary_opens_leave_root_room).
TEST(table_full) {
    setup();
    static fs_file_t f[FS_HANDLES + 1];
    char path[32];
    put("/old", "x");                       // before: putting it in opens it too
    for (int i = 0; i < TABLE_FILES; i++) {
        snprintf(path, sizeof path, "/f%d", i);
        CHECK_EQ(fs_open(&f[i], &FS_ROOT, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
    }
    CHECK_EQ(fs_open(&f[16], &FS_ROOT, "/new", FS_O_WRITE | FS_O_CREATE), FS_NFILE);
    CHECK(!exists("/new"));                                        // refused before made
    CHECK_EQ(fs_open(&f[16], &FS_ROOT, "/old", FS_O_READ), FS_NFILE);
    CHECK_EQ(fs_close(&f[0]), FS_OK);
    CHECK_EQ(fs_open(&f[0], &FS_ROOT, "/old", FS_O_READ), FS_OK);
    // Readers of one file share its entry, but each takes a record.
    for (int i = TABLE_FILES; i < FS_HANDLES; i++)
        CHECK_EQ(fs_open(&f[i], &FS_ROOT, "/old", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&f[FS_HANDLES], &FS_ROOT, "/old", FS_O_READ), FS_NFILE);
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_ROOT, "/"), FS_NFILE);              // directories too
    CHECK_EQ(fs_close(&f[5]), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_ROOT, "/"), FS_OK);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    for (int i = 0; i < FS_HANDLES; i++)
        fs_close(&f[i]);
}

// Emptying a long file gives its name a new file, with an entry of its own while a reader of the
// old one is still open. With the table full that open is refused before anything is emptied, not
// after.
TEST(table_full_refuses_an_emptying_open_before_it_empties) {
    setup();
    static fs_file_t f[FS_HANDLES], r, w;
#ifdef FS_LAYER_TEST_HOOKS
    static char data[FS_EXT4_STEP * 2];             // over a step: the ext4 backend swaps it
#else
    static char data[100];                          // the backend in memory holds 1 MB
#endif
    memset(data, 'k', sizeof data);
    char path[32];
    for (int who = 0; who < 2; who++) {
        const fs_cred_t *cred = who ? &FS_USER : &FS_ROOT;
        int files = who ? TABLE_FILES - FS_ROOT_FILES : TABLE_FILES;
        size_t w_n = 0;
        char old[8];
        snprintf(old, sizeof old, "/old%d", who);
        CHECK_EQ(fs_open(&w, &FS_ROOT, old, FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_write(&w, data, sizeof data, &w_n), FS_OK);
        CHECK_EQ(fs_close(&w), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, old, cred->uid, cred->gid), FS_OK);
        CHECK_EQ(fs_open(&r, cred, old, FS_O_READ | FS_O_YIELD), FS_OK);
        for (int i = 0; i < files - 1; i++) {
            snprintf(path, sizeof path, "/f%d-%d", who, i);
            CHECK_EQ(fs_open(&f[i], cred, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
        }
        CHECK_EQ(fs_open(&w, cred, old, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_NFILE);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_SYSTEM, old, &st), FS_OK);
        CHECK_EQ(st.size, sizeof data);
        char c;
        size_t n = 0;
        CHECK_EQ(fs_read(&r, &c, 1, &n), FS_OK);    // and its reader reads on
        CHECK(n == 1 && c == 'k');
        // With an entry free it is opened.
        CHECK_EQ(fs_close(&f[0]), FS_OK);
        CHECK_EQ(fs_open(&w, cred, old, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
        CHECK_EQ(fs_close(&w), FS_OK);
        fs_close(&r);
        for (int i = 1; i < files - 1; i++)
            fs_close(&f[i]);
    }
}

// The same for a file in /sys/log, whose readers are revoked and not waited for: the refusal
// comes before that too, though one of them would never have given way.
TEST(table_full_refuses_an_emptying_open_of_a_log_file) {
    setup();
    static fs_file_t f[TABLE_FILES], r, w;
#ifdef FS_LAYER_TEST_HOOKS
    static char data[FS_EXT4_STEP * 2];
#else
    static char data[100];
#endif
    memset(data, 'k', sizeof data);
    size_t n = 0;
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/log"), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_ROOT, "/sys/log/old", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&w, data, sizeof data, &n), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_ROOT, "/sys/log/old", FS_O_READ), FS_OK);
    char path[32];
    for (int i = 0; i < TABLE_FILES - 1; i++) {
        snprintf(path, sizeof path, "/f%d", i);
        CHECK_EQ(fs_open(&f[i], &FS_ROOT, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
    }
    CHECK_EQ(fs_open(&w, &FS_ROOT, "/sys/log/old", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC),
             FS_NFILE);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/sys/log/old", &st), FS_OK);
    CHECK_EQ(st.size, sizeof data);
    char c;
    CHECK_EQ(fs_read(&r, &c, 1, &n), FS_OK);            // and its reader reads on
    CHECK(n == 1 && c == 'k');
    fs_close(&r);
    for (int i = 0; i < TABLE_FILES - 1; i++)
        fs_close(&f[i]);
}

// With nothing open, the layer asks no key before an open, a remove or a rename.
TEST(table_empty_skips_lookup) {
    setup();
    put("/f", "x");
    unsigned keys = hook_calls(HOOK_KEY_OF);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_rename(&FS_USER, "/f", "/g", 0), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/g"), FS_OK);
    CHECK_EQ(hook_calls(HOOK_KEY_OF), keys);
    // With a file open, they do, and a lookup that fails stops the call.
    put("/f", "x");
    put("/g", "y");
    fs_file_t w;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    hook_fail(HOOK_KEY_OF, 1, FS_IO);
    CHECK_EQ(fs_remove(&FS_USER, "/g"), FS_IO);
    CHECK(exists("/g"));
    hook_fail(HOOK_KEY_OF, 1, FS_IO);
    CHECK_EQ(fs_open(&w, &FS_USER, "/h", FS_O_WRITE | FS_O_CREATE), FS_IO);
    CHECK(hook_calls(HOOK_KEY_OF) > keys);
    hook_fail(HOOK_KEY_OF, 0, FS_OK);
    // A path in /sys/log too, for its readers: a failed lookup stops the call.
    put("/sys/log/x", "z");
    keys = hook_calls(HOOK_KEY_OF);
    hook_fail(HOOK_KEY_OF, 1, FS_IO);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/log/x"), FS_IO);
    CHECK(exists("/sys/log/x"));
    CHECK_EQ(hook_calls(HOOK_KEY_OF), keys + 1);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// --- readers give way to the log ------------------------------------------------------------

#define LOG "/sys/log/sos.log"

// An append lets the readers read on; they no longer hold the writer off.
TEST(log_append_reads_on) {
    setup();
    put(LOG, "one\n");
    fs_file_t r, w;
    CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, LOG, FS_O_WRITE | FS_O_APPEND), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&w, "two\n", 4, &n), FS_OK);
    // The reader reads the file as it is now, and seeks and sizes it so (FatFs's FIL kept the
    // size it opened with).
    CHECK_EQ(fs_size(&r), 8);
    CHECK_EQ(fs_seek(&r, 6), FS_OK);
    CHECK_EQ(fs_tell(&r), 6);
    CHECK(!strcmp(read_rest(&r), "o\n"));
    CHECK_EQ(fs_seek(&r, 0), FS_OK);
    CHECK(!strcmp(read_rest(&r), "one\ntwo\n"));
    CHECK_EQ(fs_seek(&r, 0), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
    CHECK(!strcmp(read_rest(&r), "one\ntwo\n"));
    CHECK_EQ(fs_close(&r), FS_OK);
}

// --- who goes first (ext4.md §4.3) ---

// The changes a file's readers can stand in the way of. All but the chown need no more than the
// owner's rights.
enum { CUT_IT, APPEND_TO_IT, REMOVE_IT, MOVE_IT, REPLACE_IT, CHOWN_IT, HOWS };

static fs_err_t change_f(const fs_cred_t *who, int how) {
    fs_file_t w;
    fs_err_t err;
    switch (how) {
    case CUT_IT:
    case APPEND_TO_IT:
        err = fs_open(&w, who, "/w/f", FS_O_WRITE | (how == CUT_IT ? FS_O_CREATE | FS_O_TRUNC
                                                                  : FS_O_APPEND));
        return err == FS_OK ? fs_close(&w) : err;
    case REMOVE_IT:
        return fs_remove(who, "/w/f");
    case MOVE_IT:
        return fs_rename(who, "/w/f", "/w/moved", 0);
    case REPLACE_IT:
        return fs_rename(who, "/w/new", "/w/f", FS_RENAME_REPLACE);
    default:
        return fs_set_owner(who, "/w/f", 1002, 1002);
    }
}

// Alice's file, world-readable, in a directory where anybody may do anything; and a new one.
static void alices_file(void) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/w"), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/w", 0777), FS_OK);
    CHECK_EQ(make_file(&ALICE, "/w/f", 0), FS_OK);
    CHECK_EQ(make_file(&ALICE, "/w/new", 0), FS_OK);
}

static void reads_on(fs_file_t *r) {
    char b[4];
    size_t n;
    CHECK_EQ(fs_seek(r, 0), FS_OK);
    CHECK_EQ(fs_read(r, b, sizeof b, &n), FS_OK);
}

// Another user's readers lose the file to root, the system and the owner, whatever the change,
// and nothing of them is left in the table; the name can be opened again.
TEST(readers_give_way_to_root_and_the_owner) {
    const fs_cred_t *const whos[] = { &FS_ROOT, &FS_SYSTEM, &ALICE };
    for (int w = 0; w < 3; w++) {
        for (int how = 0; how < HOWS; how++) {
            if (whos[w] == &ALICE && how == CHOWN_IT)
                continue;
            alices_file();
            fs_file_t r1, r2, other;
            CHECK_EQ(fs_open(&r1, &BOB, "/w/f", FS_O_READ), FS_OK);
            CHECK_EQ(fs_open(&r2, &FS_USER, "/w/f", FS_O_READ), FS_OK);
            CHECK_EQ(fs_open(&other, &BOB, "/w/new", FS_O_READ), FS_OK);
            if (how == REPLACE_IT)
                CHECK_EQ(fs_close(&other), FS_OK);
            CHECK_EQ(change_f(whos[w], how), FS_OK);
            if (how == MOVE_IT) {               // only the name changes: they read on
                reads_on(&r1);
                CHECK_EQ(fs_close(&r1), FS_OK);
            } else {
                check_revoked(&r1);
            }
            if (how != REPLACE_IT) {
                reads_on(&other);           // a file nobody changed
                CHECK_EQ(fs_close(&other), FS_OK);
            }
            fs_file_t again;
            CHECK_EQ(fs_open(&again, &BOB, "/w/f", FS_O_READ),
                     how == REMOVE_IT || how == MOVE_IT ? FS_NOENT : FS_OK);
            fs_close(&again);
            if (how == MOVE_IT) {
                reads_on(&r2);
                CHECK_EQ(fs_close(&r2), FS_OK);
            } else {
                check_revoked(&r2);
            }
            CHECK_EQ(fs_table_in_use(), 0);
        }
    }
}

// Who doesn't give way: root's and the system's readers, the owner's to the owner, and any reader to
// somebody who may write the file but doesn't own it. Then the others read on too.
TEST(readers_that_hold_their_file) {
    const struct {
        const fs_cred_t *reader, *who;
    } t[] = {
        { &FS_ROOT, &FS_ROOT }, { &FS_ROOT, &FS_SYSTEM }, { &FS_SYSTEM, &FS_ROOT },
        { &FS_ROOT, &ALICE }, { &FS_SYSTEM, &ALICE }, { &ALICE, &ALICE },
        { &ALICE, &BOB }, { &FS_USER, &BOB },
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        for (int how = 0; how < CHOWN_IT; how++) {
            alices_file();
            CHECK_EQ(fs_set_mode(&ALICE, "/w/f", 0666), FS_OK);
            fs_file_t r, bob;
            CHECK_EQ(fs_open(&r, t[i].reader, "/w/f", FS_O_READ), FS_OK);
            CHECK_EQ(fs_open(&bob, &BOB, "/w/f", FS_O_READ), FS_OK);
            CHECK_EQ(change_f(t[i].who, how), how == MOVE_IT ? FS_OK : FS_BUSY);
            reads_on(&r);
            reads_on(&bob);
            CHECK_EQ(fs_close(&r), FS_OK);
            CHECK_EQ(fs_close(&bob), FS_OK);
        }
    }
}

// The right to write a file, or to its directory, isn't enough: only its owner goes first. With
// nobody in the way but a reader who gives way to the owner and to root.
TEST(who_may_write_but_does_not_own_waits) {
    const fs_cred_t *const readers[] = { &ALICE, &FS_USER };
    for (int i = 0; i < 2; i++) {
        for (int how = 0; how < CHOWN_IT; how++) {
            alices_file();
            CHECK_EQ(fs_set_mode(&ALICE, "/w/f", 0666), FS_OK);
            fs_file_t r;
            CHECK_EQ(fs_open(&r, readers[i], "/w/f", FS_O_READ), FS_OK);
            CHECK_EQ(change_f(&BOB, how), how == MOVE_IT ? FS_OK : FS_BUSY);
            reads_on(&r);
            CHECK_EQ(fs_close(&r), FS_OK);
            if (how != MOVE_IT)
                CHECK_EQ(change_f(&BOB, how), FS_OK);   // his right was never the question
        }
    }
}

// A writer holds its file against everyone, root too.
TEST(a_writer_gives_way_to_nobody) {
    for (int how = 0; how < HOWS; how++) {
        alices_file();
        fs_file_t w;
        CHECK_EQ(fs_open(&w, &ALICE, "/w/f", FS_O_WRITE), FS_OK);
        CHECK_EQ(change_f(&FS_ROOT, how), FS_BUSY);
        CHECK_EQ(fs_close(&w), FS_OK);
    }
}

// A change that is refused interrupts nobody.
TEST(a_refused_change_leaves_the_readers) {
    alices_file();
    fs_file_t r, n;
    CHECK_EQ(fs_open(&r, &BOB, "/w/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_rename(&ALICE, "/w/f", "/w/new", 0), FS_EXIST);     // the name is taken
    CHECK_EQ(fs_rename(&FS_ROOT, "/w/f", "/none/f", 0), FS_NOPATH);
    CHECK_EQ(fs_open(&n, &FS_ROOT, "/w/new", FS_O_READ), FS_OK);
    CHECK_EQ(fs_rename(&ALICE, "/w/f", "/w/new", FS_RENAME_REPLACE), FS_BUSY);  // root reads it
    CHECK_EQ(fs_close(&n), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/w", 0755), FS_OK);
    CHECK_EQ(fs_remove(&ALICE, "/w/f"), FS_ACCES);                  // the owner, but no right there
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/w/f", 0444), FS_OK);
    CHECK_EQ(fs_open(&n, &ALICE, "/w/f", FS_O_WRITE), FS_ACCES);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/w", 0777), FS_OK);
    CHECK_EQ(fs_rename(&ALICE, "/w/f", "/w/f", 0), FS_OK);          // onto itself: nothing changes
    CHECK_EQ(fs_rename(&FS_ROOT, "/w/f", "/w/f", FS_RENAME_REPLACE), FS_OK);
    reads_on(&r);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_table_in_use(), 0);
}

// A removal that fails: with nothing changed the readers read on; when it had cut the file already,
// they lose it, so that nobody takes the cut for the file's end.
#ifdef FS_LAYER_TEST_HOOKS
#define BACKEND fs_ext4_backend
#else
#define BACKEND fs_mem_backend
#endif
static bool cuts_first;
static fs_err_t failing_remove(const fs_cred_t *who, const char *path) {
    if (cuts_first) {
        fs_file_store_t s = { 0 };
        fs_key_t key;
        CHECK_EQ(BACKEND.open(&s, who, path, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC, &key),
                 FS_OK);
        CHECK_EQ(BACKEND.close(&s, NULL, FS_CLOSE_KEEPS_MODE), FS_OK);
    }
    return FS_NOSPC;
}

TEST(a_removal_that_fails_partway) {
    for (int cut = 0; cut < 2; cut++) {
        alices_file();
        fs_file_t r;
        size_t put;
        CHECK_EQ(fs_open(&r, &ALICE, "/w/f", FS_O_WRITE), FS_OK);
        CHECK_EQ(fs_write(&r, "content", 7, &put), FS_OK);
        CHECK_EQ(fs_close(&r), FS_OK);
        fs_backend_t b = BACKEND;
        b.remove = failing_remove;
        fs_init(&b);
        cuts_first = cut;
        CHECK_EQ(fs_open(&r, &BOB, "/w/f", FS_O_READ), FS_OK);
        CHECK_EQ(fs_remove(&FS_ROOT, "/w/f"), FS_NOSPC);
        if (cut) {
            check_revoked(&r);
        } else {
            reads_on(&r);
            CHECK_EQ(fs_close(&r), FS_OK);
        }
        fs_init(&BACKEND);
    }
}

// A reader that yields (FS_O_YIELD) stands in nobody's way: whoever takes its file revokes it.
TEST(yielding_reader_gives_way) {
    setup();
    fs_file_t r, w;
    const unsigned flags = FS_O_READ | FS_O_YIELD;
    for (int how = 0; how < 5; how++) {
        put("/f", "abc");
        put("/new", "def");
        CHECK_EQ(fs_open(&r, &FS_USER, "/f", flags), FS_OK);
        CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_READ), FS_OK);        // beside another reader
        CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_BUSY);
        CHECK_EQ(fs_close(&w), FS_OK);
        CHECK(!strcmp(read_rest(&r), "abc"));
        switch (how) {
        case 0:
            CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_OK);
            break;
        case 1:
            CHECK_EQ(fs_rename(&FS_USER, "/f", "/g", 0), FS_OK);    // it reads on, until the remove
            CHECK_EQ(fs_seek(&r, 0), FS_OK);
            CHECK_EQ(fs_remove(&FS_USER, "/g"), FS_OK);
            break;
        case 2:
            CHECK_EQ(fs_rename(&FS_USER, "/new", "/f", FS_RENAME_REPLACE), FS_OK);
            CHECK(!strcmp(got("/f"), "def"));
            break;
        case 3:
            CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
            CHECK_EQ(fs_close(&w), FS_OK);
            break;
        default:
            CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE), FS_OK);
            CHECK_EQ(fs_close(&w), FS_OK);
            break;
        }
        check_revoked(&r);
    }
    CHECK_EQ(fs_open(&r, &FS_USER, "/f", FS_O_READ | FS_O_WRITE | FS_O_YIELD), FS_INVAL);
    CHECK_EQ(fs_open(&r, &FS_USER, "/f", FS_O_READ | FS_O_EXEC | FS_O_YIELD), FS_INVAL);
    CHECK_EQ(fs_open(&r, &FS_USER, "/f", FS_O_YIELD), FS_INVAL);
}

TEST(log_rename_revokes) {
    setup();
    put(LOG, "old\n");
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
    CHECK_EQ(fs_rename(&FS_SYSTEM, LOG, LOG ".1", 0), FS_OK);
    check_revoked(&r);
}

// Only the name that goes away: a rename refused because its destination, a log file, is there
// (or open) revokes none of that file's readers.
TEST(log_rename_onto_log_revokes_none) {
    setup();
    put(LOG, "old\n");
    put("/sys/log/new", "new\n");
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
    fs_err_t err = fs_rename(&FS_SYSTEM, "/sys/log/new", LOG, 0);
    CHECK(err == FS_EXIST || err == FS_BUSY);
    CHECK(!strcmp(read_rest(&r), "old\n"));
    CHECK_EQ(fs_close(&r), FS_OK);
}

TEST(log_remove_revokes) {
    setup();
    put(LOG, "old\n");
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, LOG), FS_OK);
    check_revoked(&r);
}

TEST(log_truncate_revokes) {
    setup();
    put(LOG, "old\n");
    fs_file_t r, w;
    CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, LOG, FS_O_WRITE | FS_O_APPEND), FS_OK);
    size_t n;
    char buf[4];
    CHECK_EQ(fs_read(&r, buf, 1, &n), FS_OK);                       // aside, not revoked
    CHECK_EQ(fs_seek(&w, 0), FS_OK);
    CHECK_EQ(fs_truncate(&w), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
    check_revoked(&r);
}

TEST(log_rewrite_revokes) {
    static const unsigned rewrites[] = {
        FS_O_WRITE, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC,
        FS_O_WRITE | FS_O_APPEND | FS_O_CREATE | FS_O_TRUNC,
    };
    for (size_t i = 0; i < sizeof rewrites / sizeof rewrites[0]; i++) {
        setup();
        put(LOG, "old\n");
        fs_file_t r, w;
        CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
        CHECK_EQ(fs_open(&w, &FS_SYSTEM, LOG, rewrites[i]), FS_OK);
        CHECK_EQ(fs_close(&w), FS_OK);
        check_revoked(&r);
        // A reader that opens afterwards is an ordinary one.
        CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
        CHECK_EQ(fs_open(&w, &FS_SYSTEM, "/sys//log/sos.log", FS_O_WRITE | FS_O_APPEND), FS_OK);
        CHECK_EQ(fs_close(&w), FS_OK);
        CHECK_EQ(fs_close(&r), FS_OK);
    }
}

// The last 4 files and 8 handles are root's and the system's (permissions.md §11): an ordinary
// credential gets 12 files and 24 handles, a reader of a file already open shares its entry, and
// what an ordinary credential refuses root and the system still open.
TEST(ordinary_opens_leave_root_room) {
    setup();
    static fs_file_t f[FS_HANDLES + 1];
    char path[32];
    put("/old", "x");
    for (int i = 0; i < TABLE_FILES - FS_ROOT_FILES; i++) {
        snprintf(path, sizeof path, "/f%d", i);
        CHECK_EQ(fs_open(&f[i], &FS_USER, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
    }
    int n = TABLE_FILES - FS_ROOT_FILES;
    CHECK_EQ(fs_open(&f[n], &FS_USER, "/new", FS_O_WRITE | FS_O_CREATE), FS_NFILE);
    CHECK(!exists("/new"));                                 // refused before made
    CHECK_EQ(fs_open(&f[n], &FS_USER, "/old", FS_O_READ), FS_NFILE);
    CHECK_EQ(fs_open(&f[n], &FS_USER, "/f0", FS_O_READ), FS_BUSY);    // not a full table's error
    // Root and the system take the last four entries.
    CHECK_EQ(fs_open(&f[n], &FS_ROOT, "/old", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&f[n + 1], &FS_SYSTEM, "/s1", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&f[n + 2], &FS_SYSTEM, "/s2", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&f[n + 3], &FS_ROOT, "/s3", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&f[n + 4], &FS_ROOT, "/s4", FS_O_WRITE | FS_O_CREATE), FS_NFILE);
    // An ordinary reader of a file root holds open shares that entry.
    CHECK_EQ(fs_open(&f[n + 4], &FS_USER, "/old", FS_O_READ), FS_OK);
    for (int i = 0; i < n + 5; i++)
        fs_close(&f[i]);

    // Handles: 24 for an ordinary credential (readers of one file share an entry), then root's.
    for (int i = 0; i < FS_HANDLES - FS_ROOT_HANDLES; i++)
        CHECK_EQ(fs_open(&f[i], &FS_USER, "/old", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&f[24], &FS_USER, "/old", FS_O_READ), FS_NFILE);
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_NFILE);
    CHECK_EQ(fs_opendir(&d, &FS_ROOT, "/"), FS_OK);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    for (int i = FS_HANDLES - FS_ROOT_HANDLES; i < FS_HANDLES; i++)
        CHECK_EQ(fs_open(&f[i], i % 2 ? &FS_ROOT : &FS_SYSTEM, "/old", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&f[FS_HANDLES], &FS_ROOT, "/old", FS_O_READ), FS_NFILE);
    for (int i = 0; i < FS_HANDLES; i++)
        fs_close(&f[i]);
}

#if HOOK_BYTE_SPACE
// Room kept for root (permissions.md §11): with the floor at 64 KB on a card of 1 MB, an ordinary
// credential's writes stop 64 KB short of the card's end and root's go on; the handle keeps the
// credential of its open.
#define FLOOR (64u * 1024)
#define CARD  (1024u * 1024)

static fs_err_t fill(fs_file_t *f, size_t chunk, uint64_t *total) {
    static char block[8192];
    fs_err_t err = FS_OK;
    while (err == FS_OK) {
        size_t put_n;
        err = fs_write(f, block, chunk, &put_n);
        *total += put_n;
    }
    return err;
}

TEST(ordinary_writes_stop_at_the_reserve) {
    setup();
    fs_reserve_floor(FLOOR);
    hook_set_capacity(CARD);
    fs_file_t u, r;
    CHECK_EQ(fs_open(&u, &FS_USER, "/u", FS_O_WRITE | FS_O_CREATE), FS_OK);
    uint64_t mine = 0, space_total, space_free;
    CHECK_EQ(fill(&u, 4096, &mine), FS_NOSPC);
    CHECK_EQ(fs_space(&space_total, &space_free), FS_OK);
    CHECK(space_free >= FLOOR && space_free < FLOOR + 4096);    // 64 KB left, to a block
    CHECK_EQ(mine, CARD - space_free);
    // Root's handle goes on, past the line, to the card's end; and the system's.
    CHECK_EQ(fs_open(&r, &FS_ROOT, "/r", FS_O_WRITE | FS_O_CREATE), FS_OK);
    uint64_t roots = 0;
    CHECK_EQ(fill(&r, 4096, &roots), FS_NOSPC);                 // the card itself is full
    CHECK(roots >= FLOOR);
    CHECK_EQ(fs_close(&r), FS_OK);
    // Space freed: the ordinary credential writes again (the cache follows the card), but not
    // from the reserve, which root's removal of its own file gave back and no more.
    size_t n;
    CHECK_EQ(fs_remove(&FS_ROOT, "/r"), FS_OK);
    CHECK_EQ(fs_write(&u, "abcd", 4, &n), FS_NOSPC);
    CHECK_EQ(fs_close(&u), FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/u"), FS_OK);
    CHECK_EQ(fs_open(&u, &FS_USER, "/v", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&u, "abcd", 4, &n), FS_OK);
    CHECK_EQ(n, 4);
    CHECK_EQ(fs_close(&u), FS_OK);
    fs_reserve_floor(0);
}

TEST(a_handle_keeps_the_credential_it_was_opened_with) {
    setup();
    fs_reserve_floor(FLOOR);
    hook_set_capacity(CARD);
    fs_file_t u, r, s;
    size_t n;
    // Both open while room is plenty.
    CHECK_EQ(fs_open(&u, &FS_USER, "/u", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_ROOT, "/r", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&s, &FS_SYSTEM, "/s", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&u, "x", 1, &n), FS_OK);
    uint64_t roots = 0;
    CHECK_EQ(fill(&r, 4096, &roots), FS_NOSPC);                 // root takes all the rest
    CHECK(roots > CARD / 2);
    CHECK_EQ(fs_write(&u, "x", 1, &n), FS_NOSPC);               // the user's handle: refused
    CHECK_EQ(n, 0);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/r"), FS_OK);
    // Root's handle, with less than the reserve free, goes on.
    uint64_t again = 0;
    fs_file_t r2;
    CHECK_EQ(fs_open(&r2, &FS_ROOT, "/r2", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&r2, "y", 1, &n), FS_OK);
    CHECK_EQ(fill(&r2, 4096, &again), FS_NOSPC);
    CHECK_EQ(fs_write(&s, "z", 1, &n), FS_NOSPC);               // the card is full for all
    CHECK_EQ(fs_close(&r2), FS_OK);
    CHECK_EQ(fs_remove(&FS_ROOT, "/r2"), FS_OK);
    // The system's handle writes in what is left below the reserve.
    CHECK_EQ(fs_write(&s, "z", 1, &n), FS_OK);
    CHECK_EQ(fs_close(&s), FS_OK);
    CHECK_EQ(fs_close(&u), FS_OK);
    fs_reserve_floor(0);
}

// A seek past the end of a handle open to write takes the gap's room (ext4 writes the zeros): an
// ordinary credential's can't cut into the reserve, root's can, and a refused seek moves nothing.
TEST(a_seek_past_the_end_takes_room_too) {
    setup();
    fs_reserve_floor(FLOOR);
    hook_set_capacity(CARD);
    fs_file_t u, r;
    CHECK_EQ(fs_open(&u, &FS_USER, "/u", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_ROOT, "/r", FS_O_WRITE | FS_O_CREATE), FS_OK);
    uint64_t total, free_b;
    CHECK_EQ(fs_seek(&u, CARD), FS_NOSPC);                      // all of it, and more than fits
    CHECK_EQ(fs_seek(&u, CARD - FLOOR / 2), FS_NOSPC);          // into the reserve
    CHECK_EQ(fs_size(&u), 0);
    CHECK_EQ(fs_seek(&u, CARD / 2), FS_OK);                     // within the room
    CHECK_EQ(fs_size(&u), CARD / 2);
    CHECK_EQ(fs_space(&total, &free_b), FS_OK);
    CHECK_EQ(free_b, CARD / 2);
    CHECK_EQ(fs_seek(&u, CARD - FLOOR + 4096), FS_NOSPC);       // a block over the line
    CHECK_EQ(fs_seek(&u, CARD - FLOOR), FS_OK);                 // exactly to it
    CHECK_EQ(fs_seek(&u, 10), FS_OK);                           // back, inside the file: no room
    // Root's seek goes on to the card's end, and the user's handle then writes nothing.
    CHECK_EQ(fs_seek(&r, FLOOR), FS_OK);                       // the reserve itself, past the line
    size_t n;
    CHECK_EQ(fs_write(&u, "x", 1, &n), FS_NOSPC);
    CHECK_EQ(fs_close(&u), FS_OK);
    CHECK_EQ(fs_close(&r), FS_OK);
    fs_reserve_floor(0);
}

// Small writes count as a block each in the cache: a user's many one-byte writes are neither
// refused while room is plenty nor allowed past the line.
TEST(small_writes_count_as_blocks) {
    setup();
    fs_reserve_floor(FLOOR);
    hook_set_capacity(CARD);
    fs_file_t u, r;
    CHECK_EQ(fs_open(&u, &FS_USER, "/u", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_ROOT, "/r", FS_O_WRITE | FS_O_CREATE), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&u, "x", 1, &n), FS_OK);                  // the cache is read here
    for (int i = 0; i < 300; i++)
        CHECK_EQ(fs_write(&u, "x", 1, &n), FS_OK);
    uint64_t roots = 0;
    CHECK_EQ(fill(&r, 4096, &roots), FS_NOSPC);                 // root takes the rest of the card
    CHECK(roots > CARD - 8192);
    CHECK_EQ(fs_write(&u, "x", 1, &n), FS_NOSPC);               // the user's: the cache has followed
    CHECK_EQ(fs_close(&u), FS_OK);
    CHECK_EQ(fs_close(&r), FS_OK);
    fs_reserve_floor(0);
}

#if HOOK_BYTE_SPACE
// A listing gives only names a path can spell: one with a '/' in it (a card can hold one) is
// skipped, as "." and ".." are, and the listing goes on past it.
TEST(a_listing_skips_names_with_a_slash) {
    setup();
    put("/d/a", "1");
    put("/d/x", "2");
    put("/d/y", "3");
    put("/d/z", "4");
    put("/d/b", "5");
    CHECK_EQ(fs_mem_force_name("/d/x", "../../sys"), FS_OK);
    CHECK_EQ(fs_mem_force_name("/d/y", "p/q"), FS_OK);
    CHECK_EQ(fs_mem_force_name("/d/z", "/"), FS_OK);
    fs_dir_t d;
    fs_stat_t st;
    CHECK_EQ(fs_opendir(&d, &FS_ROOT, "/d"), FS_OK);
    char names[16] = "";
    for (int i = 0; i < 10; i++) {
        CHECK_EQ(fs_readdir(&d, &st), FS_OK);
        if (!st.name[0])
            break;
        strcat(names, st.name);
    }
    CHECK(!strcmp(names, "ab"));
    CHECK_EQ(fs_closedir(&d), FS_OK);
}
#endif

// The inodes: the share of the 64 of the table that 64 KB is of 1 MB, rounded up, is 4. An
// ordinary credential's create (an open to create, a mkdir) leaves them; root's takes them.
TEST(ordinary_creates_stop_at_the_inode_reserve) {
    setup();
    fs_reserve_floor(FLOOR);
    hook_set_capacity(CARD);
    char path[32];
    int made = 0;
    fs_file_t f;
    for (;; made++) {
        snprintf(path, sizeof path, "/u%d", made);
        fs_err_t err = fs_open(&f, &FS_USER, path, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL);
        if (err != FS_OK) {
            CHECK_EQ(err, FS_NOSPC);
            break;
        }
        CHECK_EQ(fs_close(&f), FS_OK);
    }
    CHECK(made > 40 && made < 64);
    CHECK(!exists(path));
    CHECK_EQ(fs_mkdir(&FS_USER, "/dir"), FS_NOSPC);
    CHECK(!exists("/dir"));
    // A file that is there opens, and writes, as ever.
    CHECK_EQ(fs_open(&f, &FS_USER, "/u0", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    // Root and the system still make files, up to the last.
    int roots = 0;
    for (;; roots++) {
        snprintf(path, sizeof path, "/r%d", roots);
        if (fs_open(&f, roots % 2 ? &FS_ROOT : &FS_SYSTEM, path, FS_O_WRITE | FS_O_CREATE) !=
            FS_OK)
            break;
        fs_close(&f);
    }
    CHECK(roots >= 3);
    // Removing some files gives the ordinary credential room again.
    for (int i = 0; i < 10; i++) {
        snprintf(path, sizeof path, "/u%d", i);
        CHECK_EQ(fs_remove(&FS_ROOT, path), FS_OK);
    }
    CHECK_EQ(fs_open(&f, &FS_USER, "/again", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    fs_reserve_floor(0);
}

// A card under four times the floor keeps no reserve (the default floor, 16 MB, on a card of 1 MB).
TEST(a_small_card_keeps_no_reserve) {
    setup();
    fs_file_t u;
    uint64_t mine = 0;
    CHECK_EQ(fs_open(&u, &FS_USER, "/u", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fill(&u, 4096, &mine), FS_NOSPC);
    CHECK_EQ(mine, FS_MEM_CAPACITY);
    CHECK_EQ(fs_close(&u), FS_OK);
}
#endif

// Every entry of the open-file table held by readers of other files: a remove or a rename of a
// log file takes no entry and goes on (the file had no reader to revoke). A log append needs an
// entry of its own, and is refused.
TEST(log_change_with_every_slot_taken) {
    setup();
    put(LOG, "a\n");
    put("/sys/log/old", "b\n");
    static fs_file_t r[TABLE_FILES];
    char path[32];
    for (int i = 0; i < TABLE_FILES; i++) {
        snprintf(path, sizeof path, "/r%d", i);
        put(path, "x");
        CHECK_EQ(fs_open(&r[i], &FS_ROOT, path, FS_O_READ), FS_OK);
    }
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_SYSTEM, LOG, FS_O_WRITE | FS_O_APPEND), FS_NFILE);
    CHECK_EQ(fs_rename(&FS_SYSTEM, LOG, LOG ".1", 0), FS_OK);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/log/old"), FS_OK);
    CHECK(!exists(LOG));
    CHECK(exists(LOG ".1"));
    CHECK(!exists("/sys/log/old"));
    for (int i = 0; i < TABLE_FILES; i++) {
        char buf[2];
        size_t n;
        CHECK_EQ(fs_read(&r[i], buf, sizeof buf, &n), FS_OK);  // the readers read on
        CHECK_EQ(n, 1);
        CHECK_EQ(fs_close(&r[i]), FS_OK);
    }
}

// Outside /sys/log, readers hold their file as any open does (root's here: a user's gives way).
TEST(log_rule_only_in_log_dir) {
    static const char *const paths[] = { "/sys/other.log", "/var/log/sos.log", "/log/sos.log" };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        setup();
        put(paths[i], "x\n");
        fs_file_t r, w;
        CHECK_EQ(fs_open(&r, &FS_ROOT, paths[i], FS_O_READ), FS_OK);
        CHECK_EQ(fs_open(&w, &FS_SYSTEM, paths[i], FS_O_WRITE | FS_O_APPEND), FS_BUSY);
        CHECK_EQ(fs_remove(&FS_SYSTEM, paths[i]), FS_BUSY);
        CHECK_EQ(fs_rename(&FS_SYSTEM, paths[i], "/moved", 0), FS_OK);
        CHECK(!strcmp(read_rest(&r), "x\n"));
        CHECK_EQ(fs_close(&r), FS_OK);
    }
}

// --- card changes, handles and owners -------------------------------------------------------

TEST(stale_after_card_change) {
    setup();
    put("/f", "abc");
    put("/d/g", "x");
    fs_card_t before = fs_card_id();
    fs_file_t f;
    fs_dir_t d;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ | FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d"), FS_OK);
    hook_card_change(true);
    CHECK(fs_card_id() != before);
    char buf[4];
    size_t n;
    fs_id_t id;
    fs_stat_t st;
    CHECK_EQ(fs_read(&f, buf, 1, &n), FS_STALE);
    CHECK_EQ(fs_write(&f, "z", 1, &n), FS_STALE);
    CHECK_EQ(fs_seek(&f, 0), FS_STALE);
    CHECK_EQ(fs_truncate(&f), FS_STALE);
    CHECK_EQ(fs_sync(&f), FS_STALE);
    CHECK_EQ(fs_file_id(&f, &id), FS_STALE);
    CHECK_EQ(fs_tell(&f), 0);
    CHECK_EQ(fs_size(&f), 0);
    CHECK_EQ(fs_readdir(&d, &st), FS_STALE);
    CHECK_EQ(fs_dir_seek(&d, 0), FS_STALE);
    CHECK_EQ(fs_dir_size(&d), 0);
    CHECK_EQ(fs_dir_tell(&d), 0);
    CHECK_EQ(fs_dir_id(&d, &id), FS_STALE);
    CHECK_EQ(id.ino, 0);
    // Its close is harmless and calls no backend.
    unsigned closes = hook_calls(HOOK_CLOSE);
    CHECK_EQ(fs_close(&f), FS_STALE);
    CHECK_EQ(hook_calls(HOOK_CLOSE), closes);
    CHECK_EQ(fs_closedir(&d), FS_STALE);
    // The file, on the same card mounted again, opens as before: no table entry is left.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(!strcmp(got("/f"), "abc"));
    // Another card: the files are gone.
    hook_card_change(false);
    CHECK(!exists("/f"));
}

// Stale handles dropped without a close hold no record and no table entry. Every record is
// taken: 24 readers of a file and directories.
#define READERS 24
TEST(stale_handles_hold_nothing) {
    setup();
    static fs_file_t f[READERS];
    static fs_dir_t d[FS_HANDLES - READERS];
    put("/f", "x");
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < READERS; i++)
            CHECK_EQ(fs_open(&f[i], &FS_ROOT, "/f", FS_O_READ), FS_OK);
        for (int i = 0; i < FS_HANDLES - READERS; i++)
            CHECK_EQ(fs_opendir(&d[i], &FS_ROOT, "/"), FS_OK);
        if (round == 0) {
            hook_card_change(true);
            fs_file_t w;
            CHECK_EQ(fs_open(&w, &FS_ROOT, "/f", FS_O_WRITE), FS_OK);   // no reader in the table
            CHECK_EQ(fs_close(&w), FS_OK);
        }                                   // round 1: no record was left
    }
    for (int i = 0; i < READERS; i++)
        CHECK_EQ(fs_close(&f[i]), FS_OK);
    for (int i = 0; i < FS_HANDLES - READERS; i++)
        CHECK_EQ(fs_closedir(&d[i]), FS_OK);
}

TEST(closed_and_copied_handles) {
    setup();
    put("/f", "abc");
    fs_file_t f, copy;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    memcpy(&copy, &f, sizeof f);
    char buf[4];
    size_t n;
    CHECK_EQ(fs_read(&copy, buf, 1, &n), FS_STALE);                 // known by its address
    CHECK_EQ(fs_close(&copy), FS_STALE);
    CHECK_EQ(fs_read(&f, buf, 1, &n), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_close(&f), FS_STALE);
    CHECK_EQ(fs_read(&f, buf, 1, &n), FS_STALE);
    // Opening into a handle still open closes it first: its place in the table goes.
    fs_file_t w;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
}

TEST(close_owner) {
    setup();
    put("/a", "1");
    put("/b", "2");
    put("/c", "3");
    const fs_cred_t job = { .uid = FS_UID_NOBODY, .gid = FS_UID_NOBODY, .owner = 7 };
    fs_file_t a, b, c;
    fs_dir_t d;
    CHECK_EQ(fs_open(&a, &job, "/a", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&b, &job, "/b", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_opendir(&d, &job, "/"), FS_OK);
    CHECK_EQ(fs_open(&c, &FS_USER, "/c", FS_O_READ), FS_OK);
    fs_close_owner(7);
    char buf[4];
    size_t n;
    CHECK_EQ(fs_read(&a, buf, 1, &n), FS_STALE);
    CHECK_EQ(fs_write(&b, "x", 1, &n), FS_STALE);
    fs_stat_t st;
    CHECK_EQ(fs_readdir(&d, &st), FS_STALE);
    CHECK_EQ(fs_read(&c, buf, 1, &n), FS_OK);                        // another owner's
    // Their files are free again.
    CHECK_EQ(fs_open(&a, &FS_USER, "/a", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_open(&b, &FS_USER, "/b", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close(&a), FS_OK);
    CHECK_EQ(fs_close(&b), FS_OK);
    CHECK_EQ(fs_close(&c), FS_OK);
    fs_close_owner(7);                                              // none left: nothing
}

TEST(no_backend) {
    fs_init(NULL);
    fs_file_t f;
    fs_stat_t st;
    uint64_t t, fr;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_NOCARD);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_NOCARD);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_NOCARD);
    CHECK_EQ(fs_space(&t, &fr), FS_NOCARD);
    CHECK_EQ(fs_card_id(), 0);
    setup();
}

// Errors from the backend come through as they are, and a failed open holds nothing.
TEST(backend_errors) {
    setup();
    put("/f", "abc");
    fs_file_t f;
    static const fs_err_t errs[] = { FS_IO, FS_CORRUPT, FS_NOMEM, FS_NOCARD };
    for (size_t i = 0; i < sizeof errs / sizeof errs[0]; i++) {
        hook_fail(HOOK_OPEN, 1, errs[i]);
        CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), errs[i]);
    }
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);       // nothing held
    CHECK_EQ(fs_close(&f), FS_OK);
    hook_fail(HOOK_STAT, 1, FS_IO);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_IO);
    hook_fail(HOOK_MKDIR, 1, FS_NOSPC);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_NOSPC);
    CHECK(!exists("/d"));
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    // A close that fails still frees the layer's record and table entry, and the backend's
    // lock: the firmware's f_close() lets go of the file when its sync fails (fclose_wrap.c).
    hook_fail(HOOK_CLOSE, 1, FS_IO);
    CHECK_EQ(fs_close(&f), FS_IO);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// --- fs_gets() ------------------------------------------------------------------------------

static fs_file_t gf;

static void gets_open(const void *data, size_t n) {
    setup();
    CHECK_EQ(hook_put("/g", data, n), FS_OK);
    CHECK_EQ(fs_open(&gf, &FS_USER, "/g", FS_O_READ), FS_OK);
}

// The next line, checked against `want` (NULL: the end of the file).
static void gets_is(size_t cap, const char *want) {
    char buf[64];
    size_t len = 99;
    CHECK_EQ(fs_gets(&gf, buf, cap, &len), FS_OK);
    size_t wlen = want ? strlen(want) : 0;
    CHECK_EQ(len, wlen);
    CHECK_EQ(strlen(buf), wlen);
    CHECK_MEM(buf, want ? want : "", wlen + 1);
}

TEST(gets_lines) {
    static const char text[] = "ab\ncd\r\n\nlast";
    gets_open(text, sizeof text - 1);
    gets_is(64, "ab\n");
    gets_is(64, "cd\r\n");                                          // no CR conversion
    gets_is(64, "\n");
    gets_is(64, "last");                                            // no '\n' at the end
    gets_is(64, NULL);
    gets_is(64, NULL);
    fs_close(&gf);
}

TEST(gets_empty_file) {
    gets_open("", 0);
    gets_is(64, NULL);
    fs_close(&gf);
}

// f_gets() keeps 4 bytes back: a line of ASCII comes in pieces of cap - 4.
TEST(gets_long_line) {
    static const char text[] = "abcdefghijkl\nz\n";
    gets_open(text, sizeof text - 1);
    gets_is(10, "abcdef");
    gets_is(10, "ghijkl");
    gets_is(10, "\n");
    gets_is(10, "z\n");
    gets_is(5, NULL);
    fs_close(&gf);
    gets_open("abc", 3);
    gets_is(5, "a");                                                // the smallest buffer
    gets_is(5, "b");
    fs_close(&gf);
}

// A character starts while there is room for one more byte; it may fill up to cap - 1.
TEST(gets_long_character_at_the_edge) {
    static const char text[] = "abcde\xF0\x9F\x98\x80" "f\n";
    gets_open(text, sizeof text - 1);
    gets_is(10, "abcde\xF0\x9F\x98\x80");
    gets_is(10, "f\n");
    fs_close(&gf);
    static const char text2[] = "abcdef\xC3\xA9\n";
    gets_open(text2, sizeof text2 - 1);
    gets_is(10, "abcdef");                                          // nc reached cap - 4
    gets_is(10, "\xC3\xA9\n");
    fs_close(&gf);
}

// UTF-8 as ff.c reads it: bad bytes dropped, bad sequences dropped whole, overlong forms
// written short.
TEST(gets_utf8) {
    static const char text[] =
        "a\x80" "b\n"                   // a lone continuation byte: dropped
        "\xF8" "c\n"                    // no sequence starts with 0xF8
        "\xC0\x80" "d\n"                // overlong for 0: below 0x80, dropped
        "\xE0\x82\x80" "e\n"            // overlong for U+0080: written as C2 80
        "\xE2\x28\xA1" "f\n"            // a byte that isn't a continuation: all three go
        "\xED\xA0\x80" "g\n"            // a surrogate
        "\xF4\x90\x80\x80" "h\n"        // past U+10FFFF
        "\xE2\x82\xAC" "i\n"            // a good one (the euro sign)
        "j\xE2\x82";                    // the end in the middle of one
    gets_open(text, sizeof text - 1);
    gets_is(64, "ab\n");
    gets_is(64, "c\n");
    gets_is(64, "d\n");
    gets_is(64, "\xC2\x80" "e\n");
    gets_is(64, "f\n");
    gets_is(64, "g\n");
    gets_is(64, "h\n");
    gets_is(64, "\xE2\x82\xAC" "i\n");
    gets_is(64, "j");
    gets_is(64, NULL);
    fs_close(&gf);
}

TEST(gets_errors) {
    char buf[16];
    size_t len = 99;
    gets_open("abc\n", 4);
    CHECK_EQ(fs_gets(&gf, buf, 4, &len), FS_INVAL);                 // no room for a character
    CHECK_EQ(len, 0);
    CHECK_EQ(buf[0], 0);
    // An error comes back with what was read before it, not taken for the end.
    hook_fail(HOOK_READ, 3, FS_IO);
    CHECK_EQ(fs_gets(&gf, buf, sizeof buf, &len), FS_IO);
    CHECK_EQ(len, 2);
    CHECK(!strcmp(buf, "ab"));
    CHECK_EQ(fs_close(&gf), FS_OK);
    // A closed handle.
    CHECK_EQ(fs_gets(&gf, buf, sizeof buf, &len), FS_STALE);
}

// --- errors ---------------------------------------------------------------------------------

TEST(strerror_words) {
    for (int e = FS_OK; e <= FS_CORRUPT; e++) {
        const char *w = fs_strerror((fs_err_t)e);
        CHECK(w != NULL && w[0] != 0);
        CHECK(strcmp(w, "Unknown"));
        for (int o = FS_OK; o < e; o++)
            CHECK(strcmp(w, fs_strerror((fs_err_t)o)));            // one cause, one text
    }
    // The words the file commands gave before the layer, for the causes FR_DENIED hid too.
    CHECK(!strcmp(fs_strerror(FS_NOENT), "no such file"));
    CHECK(!strcmp(fs_strerror(FS_NOPATH), "no such directory"));
    CHECK(!strcmp(fs_strerror(FS_BUSY), "in use by another command"));
    CHECK(!strcmp(fs_strerror(FS_NOSPC), "the card is full"));
    CHECK(!strcmp(fs_strerror(FS_REVOKED), "the file was changed or removed meanwhile: open it again"));
    CHECK(!strcmp(fs_strerror(FS_ACCES), "permission denied"));
    CHECK(!strcmp(fs_strerror(FS_NOEXEC), "not marked to run: chmod +x"));
    CHECK(!strcmp(fs_strerror(FS_NOTEMPTY), "directory not empty"));
    CHECK(!strcmp(fs_strerror(FS_NAMETOOLONG), "name too long"));
    CHECK(!strcmp(fs_strerror((fs_err_t)99), "Unknown"));
}

// --- the volume (fs/fs_vol.h, fs_volume()) ------------------------------------------------

#if HOOK_VOLUME
// An unmount makes every handle stale and every path call FS_NOCARD; a mount gives the volume
// back with its files, and the handles from before stay stale.
TEST(volume_unmount_and_mount) {
    setup();
    CHECK_EQ(hook_put("/a.txt", "hello", 5), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a.txt", FS_O_READ), FS_OK);
    fs_card_t before = fs_card_id();
    CHECK_EQ(fs_card_last(), before);
    fs_unmount();
    CHECK_EQ(fs_card_id(), 0);                  // decision Q5: no card while unmounted
    CHECK_EQ(fs_card_last(), before);           // the card last mounted, kept
    fs_unmount();                               // again: still that card
    CHECK_EQ(fs_card_last(), before);
    char buf[8];
    size_t got;
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_STALE);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a.txt", &st), FS_NOCARD);
    fs_volume_t v;
    fs_why_t why = { 0 };
    CHECK_EQ(fs_volume(&v, 0, &why), FS_NOCARD);
    fs_file_t g;
    CHECK_EQ(fs_open(&g, &FS_USER, "/b.txt", FS_O_WRITE | FS_O_CREATE), FS_NOCARD);

    const char *kind = "x", *refusal = "x";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    CHECK(!strcmp(kind, "ext4"));
    CHECK(!strcmp(refusal, ""));                // set, not left as it was
    CHECK(fs_card_id() != 0);
    CHECK(fs_card_id() != before);              // a new card, even the same one again
    CHECK_EQ(fs_card_last(), fs_card_id());
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_STALE);
    CHECK_EQ(fs_close(&f), FS_STALE);
    CHECK_EQ(fs_stat(&FS_USER, "/a.txt", &st), FS_OK);
    CHECK_EQ(st.size, 5);
    // A mount of a mounted volume: the handles go stale again.
    CHECK_EQ(fs_open(&f, &FS_USER, "/a.txt", FS_O_READ), FS_OK);
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_STALE);
}

// A file open for writing when the card is unmounted holds nothing afterwards: its handle is
// stale and never closes in the backend, and the file opens, and is removed, again after the
// mount.
TEST(volume_remount_releases_locks) {
    setup();
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a.txt", FS_O_WRITE | FS_O_CREATE), FS_OK);
    fs_unmount();
    fs_why_t why;
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    CHECK_EQ(fs_close(&f), FS_STALE);
    fs_file_t g;
    CHECK_EQ(fs_open(&g, &FS_USER, "/a.txt", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close(&g), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/a.txt"), FS_OK);
}

// The card id moves on inside the mount: a handle opened right after it reads on at the next
// call, not forgotten as from an older card.
TEST(volume_handle_after_mount) {
    setup();
    CHECK_EQ(hook_put("/a.txt", "hello", 5), FS_OK);
    fs_unmount();
    fs_why_t why;
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a.txt", FS_O_READ), FS_OK);
    char buf[8];
    size_t got;
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_OK);
    CHECK_EQ(got, 5);
    CHECK_EQ(fs_close(&f), FS_OK);
}

TEST(volume_mount_failed) {
    setup();
    fs_unmount();
    hook_mount_fails(FS_IO);
    fs_why_t why = { 0 };
    const char *kind = "x";
    CHECK_EQ(fs_mount(&why, &kind, NULL), FS_MOUNT_FAILED);
    CHECK(why.words != NULL);
    CHECK(!strcmp(why.words, fs_strerror(FS_IO)));
    CHECK_EQ(why.code, (int)FS_IO);
    CHECK(!strcmp(kind, ""));
    CHECK_EQ(fs_card_id(), 0);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_NOCARD);
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);   // the next try works
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    CHECK(fs_card_id() != 0);
}

// A volume SOS doesn't use: named, and nothing mounted.
TEST(volume_mount_refused) {
    setup();
    CHECK_EQ(hook_put("/a.txt", "hello", 5), FS_OK);
    fs_unmount();
    hook_refuse("not an ext4 volume");
    fs_why_t why = { 0 };
    const char *kind = "x", *refusal = "";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNT_REFUSED);
    CHECK(!strcmp(refusal, "not an ext4 volume"));
    CHECK(!strcmp(kind, ""));
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a.txt", &st), FS_NOCARD);
    CHECK_EQ(fs_card_id(), 0);
    fs_volume_t v;
    why = (fs_why_t){ 0 };
    CHECK_EQ(fs_volume(&v, FS_VOLUME_FREE, &why), FS_NOCARD);
    CHECK(why.words != NULL);                   // FS_NOCARD's too
    hook_refuse(NULL);
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    CHECK_EQ(fs_stat(&FS_USER, "/a.txt", &st), FS_OK);
}

// The format's kind and work memory are known without a card; a format empties the card and
// leaves it unmounted; too little work memory changes nothing.
TEST(volume_format) {
    setup();
    CHECK(!strcmp(fs_format_kind(), "ext4"));
    size_t need = fs_format_work();
    CHECK(need > 0);
    CHECK_EQ(hook_put("/a.txt", "hello", 5), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a.txt", FS_O_READ), FS_OK);
    fs_unmount();
    static uint8_t work[65536];
    CHECK(need <= sizeof work);
    fs_why_t why = { 0 };
    CHECK_EQ(fs_format(work, need - 1, &why), FS_NOMEM);
    CHECK(why.words != NULL);
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a.txt", &st), FS_OK);     // nothing changed
    fs_unmount();
    CHECK_EQ(fs_format(work, need, &why), FS_OK);
    CHECK_EQ(fs_card_id(), 0);                  // left unmounted
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_NOCARD);      // not mounted afterwards
    fs_volume_t v;
    CHECK_EQ(fs_volume(&v, 0, &why), FS_NOCARD);
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);
    fs_set_card_owners(FS_OWNERS_OURS);   // an adopted card, as owners_mount() leaves one
    CHECK_EQ(fs_stat(&FS_USER, "/a.txt", &st), FS_NOENT);
    size_t got;
    char buf[8];
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_STALE);
}

TEST(volume_space) {
    setup();
    hook_set_capacity(1000000);
    CHECK_EQ(hook_put("/a.txt", "hello", 5), FS_OK);
    fs_volume_t v;
    fs_why_t why = { 0 };
    CHECK_EQ(fs_volume(&v, 0, &why), FS_OK);
    CHECK(!strcmp(v.kind, "ext4"));
    CHECK_EQ(v.total, 1000000);
    CHECK(v.unit > 0);
    CHECK_EQ(v.free_bytes, 0);                  // not asked for
    CHECK_EQ(fs_volume(&v, FS_VOLUME_FREE, &why), FS_OK);
    CHECK_EQ(v.free_bytes, 1000000 - 5);
    uint64_t total, free_bytes;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);         // the same as fs_space()'s
    CHECK_EQ(total, v.total);
    CHECK_EQ(free_bytes, v.free_bytes);
}

TEST(volume_card_event) {
    setup();
    CHECK_EQ(hook_last_card_event(), -1);
    fs_card_event(FS_CARD_UP);
    CHECK_EQ(hook_last_card_event(), (int)FS_CARD_UP);
    fs_card_event(FS_CARD_OFF);
    CHECK_EQ(hook_last_card_event(), (int)FS_CARD_OFF);
    fs_card_event(FS_CARD_POLL);
    CHECK_EQ(hook_last_card_event(), (int)FS_CARD_POLL);
}

TEST(volume_no_card_words) {
    setup();
    fs_why_t why = { 0 };
    fs_no_card(&why);
    CHECK(why.words != NULL && !strcmp(why.words, "card not ready"));
    CHECK_EQ(why.code, (int)FS_NOCARD);
}
#endif

// No backend (or one without the volume calls): as with no card, and nothing breaks.
TEST(volume_no_backend) {
    fs_init(NULL);
    fs_why_t why = { 0 };
    const char *kind = "x", *refusal = "x";
    CHECK_EQ(fs_mount(&why, &kind, &refusal), FS_MOUNT_FAILED);
    CHECK(why.words != NULL && !strcmp(why.words, fs_strerror(FS_NOCARD)));
    CHECK(!strcmp(kind, "") && !strcmp(refusal, ""));
    fs_unmount();
    fs_card_event(FS_CARD_UP);
    CHECK(!strcmp(fs_format_kind(), ""));
    CHECK_EQ(fs_format_work(), 0);
    uint8_t work[16];
    why = (fs_why_t){ 0 };
    CHECK_EQ(fs_format(work, sizeof work, &why), FS_NOCARD);
    CHECK(why.words != NULL);
    fs_volume_t v;
    why = (fs_why_t){ 0 };
    CHECK_EQ(fs_volume(&v, FS_VOLUME_FREE, &why), FS_NOCARD);
    CHECK(why.words != NULL);
    why = (fs_why_t){ 0 };
    fs_no_card(&why);
    CHECK(why.words != NULL && !strcmp(why.words, fs_strerror(FS_NOCARD)));
}

TEST_MAIN(
    RUN(open_write_read);
    RUN(open_flags_invalid);
    RUN(open_flags);
    RUN(handle_modes);
    RUN(open_errors);
    RUN(names);
    RUN(name_length_in_bytes);
    RUN(seek_past_end);
    RUN(truncate_at_position);
#if HOOK_BYTE_SPACE
    RUN(card_full);
    RUN(space);
#endif
    RUN(file_id);
    RUN(fstat_of_an_open_file);
    RUN(dir_id);
    RUN(trailing_separator);
    RUN(directories_named_by_themselves);
    RUN(append_without_create);
    RUN(times);
    RUN(times_have_nanoseconds);
    RUN(times_compare);
    RUN(the_clock);
    RUN(close_at);
    RUN(stat_kinds);
    RUN(mkdir_and_list);
    RUN(dir_tell_seek);
    RUN(remove_names);
    RUN(rename_names);
    RUN(rename_replace);
    RUN(mode_and_owner);
    RUN(create_owner_and_mode);
    RUN(create_private);
    RUN(create_mask);
    RUN(set_mode_rights);
    RUN(an_open_files_date_and_mode);
    RUN(close_as_sets_a_files_date_and_mode_as_it_closes_it);
    RUN(close_as_refuses_a_mode_and_closes_the_file_as_it_was);
    RUN(set_owner_rights);
    RUN(take_mode_and_roots_owner);
    RUN(root_owned_paths_change_only_for_root);
    RUN(access_file_bits_by_class);
    RUN(access_directory_bits_by_class);
    RUN(access_group_class_counts_the_credentials_groups);
    RUN(access_group_class_never_matches_an_empty_slot);
    RUN(access_group_change_counts_at_the_next_check);
    RUN(access_the_way_needs_search_on_each_directory);
    RUN(access_exec_words);
    RUN(access_exec_tested_at_each_open);
    RUN(access_sticky_directory);
    RUN(access_owner_calls);
    RUN(root_owned_open_flags);
    RUN(table_conflicts);
    RUN(table_refusal_changes_nothing);
    RUN(table_emptying_opens_key_by_the_file);
    RUN(table_remove_rename_busy);
    RUN(rename_while_read);
    RUN(rename_while_open_refused);
    RUN(table_full);
    RUN(table_full_refuses_an_emptying_open_before_it_empties);
    RUN(table_full_refuses_an_emptying_open_of_a_log_file);
    RUN(ordinary_opens_leave_root_room);
#if HOOK_BYTE_SPACE
    RUN(ordinary_writes_stop_at_the_reserve);
    RUN(a_seek_past_the_end_takes_room_too);
    RUN(small_writes_count_as_blocks);
    RUN(a_listing_skips_names_with_a_slash);
    RUN(a_handle_keeps_the_credential_it_was_opened_with);
    RUN(ordinary_creates_stop_at_the_inode_reserve);
    RUN(a_small_card_keeps_no_reserve);
#endif
    RUN(table_empty_skips_lookup);
    RUN(log_append_reads_on);
    RUN(readers_give_way_to_root_and_the_owner);
    RUN(readers_that_hold_their_file);
    RUN(who_may_write_but_does_not_own_waits);
    RUN(a_writer_gives_way_to_nobody);
    RUN(a_refused_change_leaves_the_readers);
    RUN(a_removal_that_fails_partway);
    RUN(yielding_reader_gives_way);
    RUN(log_rename_revokes);
    RUN(log_rename_onto_log_revokes_none);
    RUN(log_remove_revokes);
    RUN(log_truncate_revokes);
    RUN(log_rewrite_revokes);
    RUN(log_rule_only_in_log_dir);
    RUN(log_change_with_every_slot_taken);
    RUN(stale_after_card_change);
    RUN(stale_handles_hold_nothing);
    RUN(closed_and_copied_handles);
    RUN(close_owner);
    RUN(no_backend);
#if HOOK_VOLUME
    RUN(volume_unmount_and_mount);
    RUN(volume_remount_releases_locks);
    RUN(volume_handle_after_mount);
    RUN(volume_mount_failed);
    RUN(volume_mount_refused);
    RUN(volume_format);
    RUN(volume_space);
    RUN(volume_card_event);
    RUN(volume_no_card_words);
#endif
    RUN(volume_no_backend);
    RUN(backend_errors);
    RUN(gets_lines);
    RUN(gets_empty_file);
    RUN(gets_long_line);
    RUN(gets_long_character_at_the_edge);
    RUN(gets_utf8);
    RUN(gets_errors);
    RUN(strerror_words);
)
