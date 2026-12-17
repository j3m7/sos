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
// FS_LAYER_TEST_HOOKS as a header with the same functions: test_fs_layer_fatfs, over the FatFs
// backend (tests/fs_layer_fat_hooks.h). A header without a hook says so with a capability macro,
// and the tests that need it are compiled out: HOOK_BYTE_SPACE 0, no capacity set in bytes;
// HOOK_VOLUME 0, no volume calls (fs/fs_vol.h, fs_volume()).
//
// Built twice: test_fs_layer with the memory backend as it is (own_lock false: the layer's table
// refuses conflicts), and test_fs_layer_own_lock with FS_LAYER_TEST_OWN_LOCK, where the memory
// backend refuses them itself, as FatFs's lock does, and the layer trusts it (fs_backend.h).
// hook_own_lock() says which, for the few answers that differ.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "fs/fs.h"
#include "fs/fs_vol.h"

#include "test.h"

// --- the backend's hooks --------------------------------------------------------------------

#ifdef FS_LAYER_TEST_HOOKS
#include FS_LAYER_TEST_HOOKS
#else
#include "fs/fs_mem.h"

#ifndef FS_LAYER_TEST_OWN_LOCK
#define FS_LAYER_TEST_OWN_LOCK 0
#endif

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
    fs_init(fs_mem_own_lock(FS_LAYER_TEST_OWN_LOCK));
}

static bool hook_own_lock(void) {
    return FS_LAYER_TEST_OWN_LOCK;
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
static void hook_fail(hook_op_t op, unsigned nth, fs_err_t err) {
    fs_mem_fail(op, nth, err);
}

static unsigned hook_calls(hook_op_t op) {
    return fs_mem_calls(op);
}
#endif

// --- helpers --------------------------------------------------------------------------------

// Files open at once: the open-file table's entries, and FatFs's lock's (FF_FS_LOCK).
#define TABLE_FILES 16

static void put(const char *path, const char *s) {
    CHECK_EQ(hook_put(path, s, strlen(s)), FS_OK);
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

// The backend's rules, by what it says (fs_name_fold(), after setup()): over ext4 and the memory
// backend, whose names are case-sensitive, names, errors, times and identities are Linux's; over
// FatFs, exFAT's.
static bool ext4_rules(void) {
    return fs_name_fold('a') == 'a';
}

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
        FS_O_READ | 0x40,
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
    bool e4 = ext4_rules();
    CHECK_EQ(fs_open(&f, &FS_USER, "/d/f/g", FS_O_READ), e4 ? FS_NOTDIR : FS_NOPATH);  // a file
    CHECK_EQ(fs_open(&f, &FS_USER, "/d", FS_O_READ), FS_ISDIR);     // FatFs: FR_NO_FILE, asked
    CHECK_EQ(fs_open(&f, &FS_USER, "/d", FS_O_WRITE | FS_O_CREATE), FS_ISDIR);
    CHECK_EQ(fs_open(&f, &FS_USER, "/", FS_O_READ), FS_INVAL);
    CHECK_EQ(fs_open(&f, &FS_USER, "d/f", FS_O_READ), FS_INVAL);      // not absolute
    CHECK_EQ(fs_open(&f, &FS_USER, "/a*b", FS_O_WRITE | FS_O_CREATE), FS_INVAL);
    // The console: for FS_USER the write check refuses a path it can't read (FS_ACCES) first.
    CHECK_EQ(fs_open(&f, &FS_CONSOLE, "/a:b", FS_O_WRITE | FS_O_CREATE), FS_INVAL);
    CHECK_EQ(fs_open(&f, &FS_CONSOLE, "/a\x01b", FS_O_WRITE | FS_O_CREATE), FS_INVAL);
    // exFAT drops trailing dots, which leaves no name; ext4 keeps the name as it is.
    CHECK_EQ(fs_open(&f, &FS_USER, "/...", FS_O_WRITE | FS_O_CREATE), e4 ? FS_OK : FS_INVAL);
    if (e4)
        CHECK_EQ(fs_close(&f), FS_OK);
    char longname[300] = "/";
    memset(longname + 1, 'n', 256);
    CHECK_EQ(fs_open(&f, &FS_USER, longname, FS_O_WRITE | FS_O_CREATE), FS_NAMETOOLONG);
    longname[256] = 0;                                              // 255 bytes: fits
    CHECK_EQ(fs_open(&f, &FS_USER, longname, FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// FatFs's limit: 255 UTF-16 units a name, a character above U+FFFF counting 2. A name whose
// UTF-8 doesn't fit fs_stat_t's 256 bytes reads as "?", as FatFs gives it.
static void name_of(char *path, const char *unit, int count, const char *tail) {
    strcpy(path, "/");
    for (int i = 0; i < count; i++)
        strcat(path, unit);
    strcat(path, tail);
}

TEST(name_length_in_units) {
    setup();
    // The console's cred: path_is_protected() refuses (for FS_USER) a path too long to check.
    static char path[1100];
    fs_stat_t st;
    if (ext4_rules()) {                     // ext4: 255 bytes a name, whatever the characters
        name_of(path, "\xC3\xA9", 127, "a");                       // 255 bytes
        CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
        CHECK_EQ(strlen(st.name), 255);
        name_of(path, "\xC3\xA9", 128, "");                        // 256 bytes
        CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_NAMETOOLONG);
        name_of(path, "\xF0\x9F\x98\x80", 63, "abc");              // 255 bytes
        CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_OK);
        name_of(path, "\xF0\x9F\x98\x80", 64, "");                 // 256 bytes
        CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_NAMETOOLONG);
        return;
    }
    name_of(path, "\xC3\xA9", 255, "");                             // 255 units, 510 bytes
    CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    CHECK(!strcmp(st.name, "?"));
    name_of(path, "\xC3\xA9", 256, "");
    CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_NAMETOOLONG);
    name_of(path, "\xF0\x9F\x98\x80", 127, "a");                    // 127 * 2 + 1 = 255 units
    CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_OK);
    name_of(path, "\xF0\x9F\x98\x80", 128, "");                      // 256 units
    CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_NAMETOOLONG);
    name_of(path, "\xC3\xA9", 127, "");                             // 254 bytes: fits
    CHECK_EQ(write_file(&FS_CONSOLE, path, "x"), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, path, &st), FS_OK);
    CHECK_EQ(strlen(st.name), 254);
}

// Names as exFAT keeps them: without case, trailing dots and spaces dropped. Over ext4, as given.
TEST(names) {
    setup();
    if (ext4_rules()) {
        CHECK_EQ(write_file(&FS_USER, "/Notes.TXT", "n"), FS_OK);
        CHECK(!exists("/notes.txt"));
        CHECK(!exists("/Notes.TXT."));
        CHECK_EQ(write_file(&FS_USER, "/notes.txt", "m"), FS_OK);    // another file
        CHECK(!strcmp(got("/Notes.TXT"), "n"));
        CHECK_EQ(fs_mkdir(&FS_USER, "/dir.."), FS_OK);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_USER, "/dir..", &st), FS_OK);
        CHECK(!strcmp(st.name, "dir.."));
        CHECK_EQ(fs_stat(&FS_USER, "/dir", &st), FS_NOENT);
        CHECK_EQ(write_file(&FS_USER, "/dir..//./x", "x"), FS_OK);   // doubled '/', "."
        CHECK(exists("/dir../x"));
        CHECK(exists("\\dir..\\x"));                                 // '\' separates too
        CHECK(exists("/dir../../dir../x"));                          // ".." goes up
        CHECK_EQ(fs_stat(&FS_USER, "/dir../x/..", &st), FS_NOTDIR);
        return;
    }
    CHECK_EQ(write_file(&FS_USER, "/Notes.TXT", "n"), FS_OK);
    CHECK(exists("/notes.txt"));
    CHECK(exists("/NOTES.TXT. "));
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/NOTES.txt", &st), FS_OK);
    CHECK(!strcmp(st.name, "Notes.TXT"));                           // as it was made
    CHECK_EQ(fs_mkdir(&FS_USER, "/dir.."), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/DIR", &st), FS_OK);
    CHECK(!strcmp(st.name, "dir"));
    CHECK_EQ(write_file(&FS_USER, "/dir//./x", "x"), FS_OK);         // doubled '/', "."
    CHECK(exists("/dir/x"));
}

// fs_name_fold() is the backend's (decision 28). Both backends here fold ASCII letters to upper
// case, as FatFs does, and leave a code point above U+FFFF alone; with no backend, as before
// fs_init() or over a backend whose names are case-sensitive, nothing folds.
TEST(name_fold) {
    setup();
    if (ext4_rules()) {                     // case-sensitive: nothing folds
        CHECK_EQ(fs_name_fold('a'), 'a');
        CHECK_EQ(fs_name_fold('Q'), 'Q');
        CHECK_EQ(fs_name_fold(0xe4), 0xe4);
        CHECK_EQ(fs_name_fold(0x10428), 0x10428);
        CHECK_EQ(write_file(&FS_USER, "/Fold.txt", "f"), FS_OK);
        CHECK(!exists("/fOLD.TXT"));
        return;
    }
    CHECK_EQ(fs_name_fold('a'), 'A');
    CHECK_EQ(fs_name_fold('z'), 'Z');
    CHECK_EQ(fs_name_fold('Q'), 'Q');
    CHECK_EQ(fs_name_fold('1'), '1');
    CHECK_EQ(fs_name_fold('_'), '_');
    CHECK_EQ(fs_name_fold(0), 0);
    CHECK_EQ(fs_name_fold(0x10428), 0x10428);                       // Deseret small letter
    CHECK_EQ(fs_name_fold(0x10ffff), 0x10ffff);
    CHECK_EQ(write_file(&FS_USER, "/Fold.txt", "f"), FS_OK);        // and names agree with it
    CHECK(exists("/fOLD.TXT"));
    fs_init(NULL);
    CHECK_EQ(fs_name_fold('a'), 'a');
    CHECK_EQ(fs_name_fold(0xe4), 0xe4);
    setup();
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

// Over FatFs the identity is the first data cluster: an empty file has none (decision 23).
// Over ext4 the inode number and generation, from the create on, and fs_stat() gives it too.
TEST(file_id) {
    setup();
    bool e4 = ext4_rules();
    fs_file_t f;
    fs_id_t id, empty;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_file_id(&f, &empty), FS_OK);
    CHECK_EQ(empty.ino != 0, e4);
    size_t n;
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    CHECK_EQ(fs_file_id(&f, &id), FS_OK);
    CHECK(id.ino != 0);
    if (e4)
        CHECK(id.ino == empty.ino && id.gen == empty.gen);
    CHECK_EQ(fs_close(&f), FS_OK);
    put("/g", "y");
    fs_id_t idg;
    CHECK_EQ(fs_open(&f, &FS_USER, "/g", FS_O_READ), FS_OK);
    CHECK_EQ(fs_file_id(&f, &idg), FS_OK);
    CHECK(idg.ino != 0 && idg.ino != id.ino);
    CHECK_EQ(fs_close(&f), FS_OK);
    // FatFs's FILINFO has no cluster: fs_stat() gives no identity. ext4's does.
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.id.ino, e4 ? id.ino : 0);
    CHECK_EQ(st.id.gen, e4 ? id.gen : 0);
    if (e4) {                               // a new file in the old one's inode is another
        CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_OK);
        CHECK_EQ(write_file(&FS_USER, "/f2", "z"), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/f2", &st), FS_OK);
        CHECK(st.id.ino != id.ino || st.id.gen != id.gen);
    }
}

// A directory's identity (fs_dir_id()): over FatFs its first cluster, 0 for the root, for
// Lua's listing to see that the directory between two pages is the same one. Each directory has
// its own, which stays when it is opened again, grows or is renamed; fs_stat() gives none.
TEST(dir_id) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    fs_dir_t d;
    fs_id_t root, idd, ide, again;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_OK);
    CHECK_EQ(fs_dir_id(&d, &root), FS_OK);
    CHECK_EQ(root.ino, ext4_rules() ? 2 : 0);              // ext4's root is inode 2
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
    CHECK_EQ(st.id.ino, ext4_rules() ? idd.ino : 0);
}

// A missing name with a separator after it: mkdir makes the directory, everywhere. Over ext4 it
// can only be a directory, as on Linux: a create is FS_ISDIR, a file renamed onto it FS_NOTDIR;
// FatFs (and fs_mem) drop the separator.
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
    if (ext4_rules()) {
        CHECK_EQ(fs_open(&f, &FS_USER, "/m/", FS_O_WRITE | FS_O_CREATE), FS_ISDIR);
        CHECK_EQ(fs_rename(&FS_USER, "/n/s", "/n/s2/", 0), FS_NOTDIR);
        CHECK_EQ(fs_rename(&FS_USER, "/n", "/n2/", 0), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/n2/s", &st), FS_OK);
    } else {
        CHECK_EQ(fs_rename(&FS_USER, "/n/s", "/n/s2/", 0), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/n/s2", &st), FS_OK);
    }
    CHECK_EQ(fs_stat(&FS_USER, "/m", &st), FS_NOENT);
}

// A path that names a directory itself: the root by any spelling, and a directory by "." after
// it. ".." goes up by the text (ext4's reading): "/d/.." is the root. Such a path is the
// directory, unnamed (the name is a listing's); ".." after a name that isn't there finds no
// path, and after a file is refused as not a directory. (FatFs on exFAT reads ".." as staying:
// not checked, the FatFs backend goes in step 5.)
TEST(directories_named_by_themselves) {
    setup();
    if (!ext4_rules())
        return;
    put("/d/f", "x");
    fs_stat_t root, d, st;
    CHECK_EQ(fs_stat(&FS_USER, "/", &root), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/d", &d), FS_OK);
    static const struct {
        const char *path;
        bool root;
    } paths[] = {
        { "/", true }, { "//", true }, { "/.", true }, { "/d/..", true }, { "/..", true },
        { "/d/../d/..", true }, { "\\", true }, { "/d/.", false }, { "/d/", false },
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
        CHECK_EQ(st.mtime, want->mtime);
    }
    CHECK_EQ(fs_stat(&FS_USER, "/d/../d", &st), FS_OK);         // up and down: named again
    CHECK(!strcmp(st.name, "d") && st.id.ino == d.id.ino);
    CHECK_EQ(fs_stat(&FS_USER, "/x/..", &st), FS_NOPATH);
    CHECK_EQ(fs_stat(&FS_USER, "/d/f/..", &st), FS_NOTDIR);
    CHECK_EQ(fs_stat(&FS_USER, "/a*b", &st), FS_INVAL);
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

// A written file gets the clock's time when it closes (or syncs); none before. FAT's dates go in
// 2-second steps.
TEST(times) {
    setup();
    fs_file_t f;
    fs_stat_t st;
    if (ext4_rules()) {                     // ext4: to the second, a new file dated as made
        hook_set_time(1700000001);
        CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
        CHECK_EQ(st.mtime, 1700000001);
        hook_set_time(1700000003);
        size_t n;
        CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
        CHECK_EQ(fs_sync(&f), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
        CHECK_EQ(st.mtime, 1700000003);
        hook_set_time(1700000100);
        CHECK_EQ(fs_close(&f), FS_OK);              // nothing written since the sync
        CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
        CHECK_EQ(st.mtime, 1700000003);
        CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
        CHECK_EQ(st.mtime, 1700000001);             // its directory, when the entry came
        CHECK_EQ(fs_set_times(&FS_USER, "/f", 1600000001), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
        CHECK_EQ(st.mtime, 1600000001);
        CHECK_EQ(fs_set_times(&FS_USER, "/f", 1000), FS_OK);
        CHECK_EQ(fs_set_times(&FS_USER, "/f", -1), FS_INVAL);           // before 1970
        CHECK_EQ(fs_set_times(&FS_USER, "/f", 0x80000000ll), FS_INVAL);  // after 2038
        CHECK(fs_time_ok(0) && fs_time_ok(1000) && fs_time_ok(0x7FFFFFFFll));
        CHECK(!fs_time_ok(-1) && !fs_time_ok(0x80000000ll));
        CHECK_EQ(fs_set_times(&FS_USER, "/missing", 1600000000), FS_NOENT);
        hook_set_time(1700000200);
        CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
        CHECK_EQ(st.mtime, 1700000200);
        CHECK_EQ(fs_mkdir(&FS_USER, "/a"), FS_OK);  // a rename stamps both directories
        CHECK_EQ(fs_mkdir(&FS_USER, "/b"), FS_OK);
        put("/a/x", "x");
        hook_set_time(1700001000);
        CHECK_EQ(fs_rename(&FS_USER, "/a/x", "/b/x", 0), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/a", &st), FS_OK);
        CHECK_EQ(st.mtime, 1700001000);
        CHECK_EQ(fs_stat(&FS_USER, "/b", &st), FS_OK);
        CHECK_EQ(st.mtime, 1700001000);
        hook_set_time(-5);                          // a clock before 1970 stamps 0, unwrapped
        CHECK_EQ(fs_open(&f, &FS_USER, "/b/x", FS_O_WRITE), FS_OK);
        CHECK_EQ(fs_write(&f, "y", 1, &n), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        CHECK_EQ(fs_stat(&FS_USER, "/b/x", &st), FS_OK);
        CHECK_EQ(st.mtime, 0);
        return;
    }
    hook_set_time(1700000001);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 0);
    CHECK_EQ(fs_sync(&f), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1700000000);
    hook_set_time(1700000100);
    CHECK_EQ(fs_close(&f), FS_OK);                  // nothing written since the sync
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1700000000);

    // Read, it keeps its time.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1700000000);

    CHECK_EQ(fs_set_times(&FS_USER, "/f", 1600000000), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1600000000);
    CHECK_EQ(fs_set_times(&FS_USER, "/f", 1000), FS_INVAL);         // before 1980 (§4.4)
    CHECK(fs_time_ok(1600000000) && fs_time_ok(0x80000000ll));      // FAT's run to 2107
    CHECK(!fs_time_ok(1000) && !fs_time_ok(-1));
    CHECK_EQ(fs_set_times(&FS_USER, "/missing", 1600000000), FS_NOENT);
}

TEST(close_at) {
    setup();
    hook_set_time(1700000000);
    fs_file_t f;
    fs_stat_t st;
    // Written or not, a handle opened to write closes with the time given.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_close_at(&f, 1500000000), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1500000000);
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    size_t n;
    CHECK_EQ(fs_write(&f, "x", 1, &n), FS_OK);
    CHECK_EQ(fs_close_at(&f, 1400000000), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1400000000);
    // Opened to read: the time is not given (it passed no write check).
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close_at(&f, 1300000000), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1400000000);
    CHECK_EQ(fs_close_at(&f, 1300000000), FS_STALE);                // closed already
    // A time the card can't hold (FAT: before 1980; ext4: before 1970): a plain close, the
    // written file dated by the clock.
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_write(&f, "y", 1, &n), FS_OK);
    CHECK_EQ(fs_close_at(&f, ext4_rules() ? -1 : 1000), FS_OK);
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);
    CHECK_EQ(st.mtime, 1700000000);
}

// --- names and directories ------------------------------------------------------------------

TEST(stat_kinds) {
    setup();
    put("/d/f", "abc");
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
    if (ext4_rules())
        CHECK(st.size > 0);                 // ext4: its blocks
    else
        CHECK_EQ(st.size, 0);               // as f_stat() gives a directory; fs_dir_size() has it
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_OK);
    CHECK_EQ(st.kind, FS_KIND_DIR);
    CHECK_EQ(st.name[0], 0);
    CHECK_EQ(fs_stat(&FS_USER, "/d/g", &st), FS_NOENT);
    CHECK_EQ(fs_stat(&FS_USER, "/e/g", &st), FS_NOPATH);
    CHECK_EQ(fs_stat(&FS_USER, "/d/f/g", &st), ext4_rules() ? FS_NOTDIR : FS_NOPATH);
}

TEST(mkdir_and_list) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_EXIST);
    CHECK_EQ(fs_mkdir(&FS_USER, "/D"), ext4_rules() ? FS_OK : FS_EXIST);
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
    bool e4 = ext4_rules();
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/d/a"), e4 ? FS_NOTDIR : FS_NOPATH);  // f_opendir()'s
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
    // A directory open for listing goes all the same: FatFs's lock knows the handle by the
    // directory's own first cluster, which f_unlink() never asks about, and the layer's table
    // holds only files. Over ext4 and the memory backend its handle then reads nothing more.
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/e"), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/e"), FS_OK);
    if (ext4_rules()) {
        fs_stat_t gone;
        CHECK_EQ(fs_readdir(&d, &gone), FS_STALE);
    }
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
    CHECK_EQ(fs_rename(&FS_USER, "/d/a2", "/d/A2", 0), FS_OK);       // a change of case
    fs_stat_t st;
    if (ext4_rules()) {                     // another name altogether
        CHECK_EQ(fs_stat(&FS_USER, "/d/a2", &st), FS_NOENT);
        CHECK_EQ(fs_stat(&FS_USER, "/d/A2", &st), FS_OK);
        CHECK_EQ(fs_rename(&FS_USER, "/d/A2", "/d/A2", 0), FS_OK);   // onto itself
        CHECK_EQ(fs_rename(&FS_USER, "/d", "/d/sub", 0), FS_INVAL);  // into itself
    } else {
        CHECK_EQ(fs_stat(&FS_USER, "/d/a2", &st), FS_OK);
    }
    CHECK(!strcmp(st.name, "A2"));
    CHECK_EQ(fs_rename(&FS_USER, "/nope", "/c", 0), FS_NOENT);
    CHECK_EQ(fs_rename(&FS_USER, "/b", "/x/b", 0), FS_NOPATH);
    CHECK_EQ(fs_rename(&FS_USER, "/b", "/c", 2), FS_INVAL);          // no such flag
    CHECK(exists("/b"));
    CHECK_EQ(fs_rename(&FS_USER, "/d", "/e", 0), FS_OK);             // a directory, with its files
    CHECK(exists("/e/A2"));
}

// FS_RENAME_REPLACE: over ext4 and the memory backend a file replaces a file in one step; a
// backend that can't (FatFs, and the memory backend with a lock of its own, which stands in for
// it) says FS_INVAL and changes nothing.
TEST(rename_replace) {
    setup();
    put("/a", "1");
    put("/b", "2");
    CHECK_EQ(fs_mkdir(&FS_USER, "/d"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_USER, "/e"), FS_OK);
    if (!ext4_rules() || hook_own_lock()) {
        CHECK_EQ(fs_rename(&FS_USER, "/a", "/b", FS_RENAME_REPLACE), FS_INVAL);
        CHECK_EQ(fs_rename(&FS_USER, "/a", "/c", FS_RENAME_REPLACE), FS_INVAL);
        CHECK(!strcmp(got("/a"), "1"));
        CHECK(!strcmp(got("/b"), "2"));
        return;
    }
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
    CHECK_EQ(fs_set_mode(&FS_USER, "/f", 0600), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_USER, "/f", 5, 6), FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/f", &st), FS_OK);                   // over FatFs: fixed
    CHECK_EQ(st.mode, ext4_rules() ? 0600 : 0644);
    CHECK_EQ(st.uid, ext4_rules() ? 5 : 0);
    CHECK_EQ(st.gid, ext4_rules() ? 6 : 0);
    CHECK_EQ(fs_set_mode(&FS_USER, "/g", 0600), FS_NOENT);
    CHECK_EQ(fs_set_owner(&FS_USER, "/g", 5, 6), FS_NOENT);
}

// --- the write check ------------------------------------------------------------------------

// Each of the seven calls that change a path, on a protected path: FS_USER is refused before
// anything happens, FS_CONSOLE and FS_SYSTEM pass. One call per cred and path, from scratch.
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
    case 4: return fs_set_times(who, path, 1600000000);
    case 5: return fs_set_mode(who, path, 0600);
    default: return fs_set_owner(who, path, 1, 1);
    }
}

TEST(write_check_each_call) {
    static const char *const protected[] = { "/sys/x", "/var/conf/x", "/SYS/x", "/var" };
    static const char *const open_paths[] = { "/home/x", "/var/mail/x", "/sysx" };
    const fs_cred_t *creds[] = { &FS_USER, &FS_CONSOLE, &FS_SYSTEM };
    for (int call = 0; call < 7; call++) {
        bool make = call == 3;
        for (size_t p = 0; p < sizeof protected / sizeof protected[0]; p++) {
            const char *path = protected[p];
            bool is_var = !strcmp(path, "/var");
            for (int c = 0; c < 3; c++) {
                setup();
                // The mkdir makes `path` itself, in its parent; the rest change it.
                if (make && !is_var) {
                    put(path, "keep");
                    CHECK_EQ(fs_remove(&FS_SYSTEM, path), FS_OK);
                } else if (make) {
                    // the root is there already
                } else if (is_var)
                    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
                else
                    put(path, "keep");
                fs_err_t err = make ? fs_mkdir(creds[c], path) : change(call, creds[c], path);
                if (c == 0) {
                    CHECK_EQ(err, FS_ACCES);
                    CHECK_EQ(exists(path), !make);                  // nothing changed
                    if (!make && !is_var)
                        CHECK(!strcmp(got(path), "keep"));
                } else if (is_var && call == 0) {
                    CHECK_EQ(err, FS_ISDIR);                        // allowed; not a file
                } else {
                    CHECK_EQ(err, FS_OK);
                }
            }
        }
        for (size_t p = 0; p < sizeof open_paths / sizeof open_paths[0]; p++) {
            setup();
            put(open_paths[p], "keep");
            CHECK_EQ(change(call, &FS_USER, open_paths[p]), FS_OK);
        }
    }
}

TEST(write_check_open_flags) {
    setup();
    put("/sys/f", "keep");
    static const unsigned writes[] = {
        FS_O_WRITE, FS_O_READ | FS_O_CREATE, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC,
        FS_O_READ | FS_O_APPEND, FS_O_WRITE | FS_O_CREATE | FS_O_EXCL,
    };
    fs_file_t f;
    for (size_t i = 0; i < sizeof writes / sizeof writes[0]; i++)
        CHECK_EQ(fs_open(&f, &FS_USER, "/sys/f", writes[i]), FS_ACCES);
    CHECK(!strcmp(got("/sys/f"), "keep"));
    CHECK_EQ(fs_open(&f, &FS_USER, "/sys/new", FS_O_WRITE | FS_O_CREATE), FS_ACCES);
    CHECK(!exists("/sys/new"));
    // Reading is anyone's.
    CHECK_EQ(fs_open(&f, &FS_USER, "/sys/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    // The refusal comes before the backend is asked anything.
    unsigned opens = hook_calls(HOOK_OPEN);
    CHECK_EQ(fs_open(&f, &FS_USER, "/sys/f", FS_O_WRITE), FS_ACCES);
    CHECK_EQ(hook_calls(HOOK_OPEN), opens);
    // Renaming into a protected path is a change of it too.
    put("/home/f", "x");
    CHECK_EQ(fs_rename(&FS_USER, "/home/f", "/sys/f2", 0), FS_ACCES);
    CHECK(exists("/home/f"));
    CHECK_EQ(fs_rename(&FS_CONSOLE, "/home/f", "/sys/f2", 0), FS_OK);
}

// --- the open-file table --------------------------------------------------------------------

TEST(table_conflicts) {
    setup();
    put("/f", "abc");
    fs_file_t r1, r2, w;
    // Other spellings of the same file: exFAT's case and trailing dot, or ext4's '//' and ".".
    const char *alias1 = ext4_rules() ? "//f" : "/F", *alias2 = ext4_rules() ? "/./f" : "/f.";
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
// exFAT took the key from where freeing the chain left its window: lib/fatfs/SOS-CHANGES.md.)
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

TEST(table_remove_rename_busy) {
    setup();
    put("/f", "abc");
    put("/g", "def");
    fs_file_t r;
    CHECK_EQ(fs_open(&r, &FS_USER, "/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_BUSY);
    CHECK_EQ(fs_remove(&FS_USER, ext4_rules() ? "/./f" : "/F"), FS_BUSY);
    CHECK_EQ(fs_rename(&FS_USER, "/f", "/h", 0), FS_BUSY);
    // An open destination: a plain rename can't take its name, so FS_EXIST on every backend;
    // the layer checks a destination only for a replace (FatFs's lock looks at the source only).
    CHECK_EQ(fs_rename(&FS_USER, "/g", "/f", 0), FS_EXIST);
    CHECK_EQ(fs_rename(&FS_USER, "/g", "/h", 0), FS_OK);             // others go on
    CHECK_EQ(fs_remove(&FS_USER, "/h"), FS_OK);
    CHECK(exists("/f"));
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_remove(&FS_USER, "/f"), FS_OK);
}

// 16 files at once (the table), 32 handles at once (the records).
TEST(table_full) {
    setup();
    static fs_file_t f[FS_HANDLES + 1];
    char path[32];
    put("/old", "x");                       // before: putting it in opens it too
    for (int i = 0; i < TABLE_FILES; i++) {
        snprintf(path, sizeof path, "/f%d", i);
        CHECK_EQ(fs_open(&f[i], &FS_USER, path, FS_O_WRITE | FS_O_CREATE), FS_OK);
    }
    CHECK_EQ(fs_open(&f[16], &FS_USER, "/new", FS_O_WRITE | FS_O_CREATE), FS_NFILE);
    CHECK(!exists("/new"));                                        // refused before made
    CHECK_EQ(fs_open(&f[16], &FS_USER, "/old", FS_O_READ), FS_NFILE);
    CHECK_EQ(fs_close(&f[0]), FS_OK);
    CHECK_EQ(fs_open(&f[0], &FS_USER, "/old", FS_O_READ), FS_OK);
    // Readers of one file share its entry, but each takes a record.
    for (int i = TABLE_FILES; i < FS_HANDLES; i++)
        CHECK_EQ(fs_open(&f[i], &FS_USER, "/old", FS_O_READ), FS_OK);
    CHECK_EQ(fs_open(&f[FS_HANDLES], &FS_USER, "/old", FS_O_READ), FS_NFILE);
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_NFILE);              // directories too
    CHECK_EQ(fs_close(&f[5]), FS_OK);
    CHECK_EQ(fs_opendir(&d, &FS_USER, "/"), FS_OK);
    CHECK_EQ(fs_closedir(&d), FS_OK);
    for (int i = 0; i < FS_HANDLES; i++)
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
    // With a file open, they do, unless the backend has a lock of its own; a lookup that fails
    // stops the call.
    put("/f", "x");
    put("/g", "y");
    fs_file_t w;
    CHECK_EQ(fs_open(&f, &FS_USER, "/f", FS_O_READ), FS_OK);
    hook_fail(HOOK_KEY_OF, 1, FS_IO);
    CHECK_EQ(fs_remove(&FS_USER, "/g"), hook_own_lock() ? FS_OK : FS_IO);
    CHECK_EQ(exists("/g"), !hook_own_lock());
    hook_fail(HOOK_KEY_OF, 1, FS_IO);
    fs_err_t err = fs_open(&w, &FS_USER, "/h", FS_O_WRITE | FS_O_CREATE);
    CHECK_EQ(err, hook_own_lock() ? FS_OK : FS_IO);
    if (hook_own_lock()) {
        CHECK_EQ(hook_calls(HOOK_KEY_OF), keys);
        CHECK_EQ(fs_close(&w), FS_OK);
    } else {
        CHECK(hook_calls(HOOK_KEY_OF) > keys);
    }
    hook_fail(HOOK_KEY_OF, 0, FS_OK);
    // A path in /sys/log is looked up either way, for its readers. With the backend's own lock
    // a failed lookup only skips the yield, as logreaders.c does (fs.c, log_lookup_failed()).
    put("/sys/log/x", "z");
    keys = hook_calls(HOOK_KEY_OF);
    hook_fail(HOOK_KEY_OF, 1, FS_IO);
    CHECK_EQ(fs_remove(&FS_SYSTEM, "/sys/log/x"), hook_own_lock() ? FS_OK : FS_IO);
    CHECK_EQ(exists("/sys/log/x"), !hook_own_lock());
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
    // The reader knows the size it opened with, as a FIL does: the append is for its next open.
    // Over ext4 it reads the file as it is now, and seeks and sizes it so.
    if (ext4_rules()) {
        CHECK_EQ(fs_size(&r), 8);
        CHECK_EQ(fs_seek(&r, 6), FS_OK);
        CHECK_EQ(fs_tell(&r), 6);
        CHECK(!strcmp(read_rest(&r), "o\n"));
        CHECK_EQ(fs_seek(&r, 0), FS_OK);
    }
    CHECK(!strcmp(read_rest(&r), ext4_rules() ? "one\ntwo\n" : "one\n"));
    CHECK_EQ(fs_seek(&r, 0), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(fs_close(&r), FS_OK);
    CHECK_EQ(fs_open(&r, &FS_USER, LOG, FS_O_READ), FS_OK);
    CHECK(!strcmp(read_rest(&r), "one\ntwo\n"));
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
        CHECK_EQ(fs_open(&w, &FS_SYSTEM, ext4_rules() ? "/sys//log/sos.log" : "/sys/log/sos.LOG",
                         FS_O_WRITE | FS_O_APPEND), FS_OK);
        CHECK_EQ(fs_close(&w), FS_OK);
        CHECK_EQ(fs_close(&r), FS_OK);
    }
}

// Every lock slot held by readers of other files (16, FatFs's FF_FS_LOCK): the lookup of a log
// path for its readers can't take a slot of its own (over FatFs it opens the file), yet a remove
// or a rename of a log file goes on, as it does today without the layer; the file had no reader
// to revoke (one would hold a slot the lookup could share). A log append needs a slot of its
// own, and the backend refuses it.
TEST(log_change_with_every_slot_taken) {
    setup();
    put(LOG, "a\n");
    put("/sys/log/old", "b\n");
    static fs_file_t r[TABLE_FILES];
    char path[32];
    for (int i = 0; i < TABLE_FILES; i++) {
        snprintf(path, sizeof path, "/r%d", i);
        put(path, "x");
        CHECK_EQ(fs_open(&r[i], &FS_USER, path, FS_O_READ), FS_OK);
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

// Outside /sys/log, readers hold their file as any open does.
TEST(log_rule_only_in_log_dir) {
    static const char *const paths[] = { "/sys/other.log", "/var/log/sos.log", "/log/sos.log" };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        setup();
        put(paths[i], "x\n");
        fs_file_t r, w;
        CHECK_EQ(fs_open(&r, &FS_USER, paths[i], FS_O_READ), FS_OK);
        CHECK_EQ(fs_open(&w, &FS_SYSTEM, paths[i], FS_O_WRITE | FS_O_APPEND), FS_BUSY);
        CHECK_EQ(fs_remove(&FS_SYSTEM, paths[i]), FS_BUSY);
        CHECK_EQ(fs_rename(&FS_SYSTEM, paths[i], "/sys/moved", 0), FS_BUSY);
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
// taken: 24 readers of a file (as many as logreaders.c records over FatFs) and directories.
#define READERS 24
TEST(stale_handles_hold_nothing) {
    setup();
    static fs_file_t f[READERS];
    static fs_dir_t d[FS_HANDLES - READERS];
    put("/f", "x");
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i < READERS; i++)
            CHECK_EQ(fs_open(&f[i], &FS_USER, "/f", FS_O_READ), FS_OK);
        for (int i = 0; i < FS_HANDLES - READERS; i++)
            CHECK_EQ(fs_opendir(&d[i], &FS_USER, "/"), FS_OK);
        if (round == 0) {
            hook_card_change(true);
            fs_file_t w;
            CHECK_EQ(fs_open(&w, &FS_USER, "/f", FS_O_WRITE), FS_OK);   // no reader in the table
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
    const fs_cred_t job = { .owner = 7 };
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
    CHECK(!strcmp(fs_strerror(FS_REVOKED), "the log file was rotated: open it again"));
    CHECK(!strcmp(fs_strerror(FS_ACCES), "read-only"));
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
    CHECK_EQ(fs_read(&f, buf, sizeof buf, &got), FS_STALE);
}

// A file open for writing when the card is unmounted holds nothing afterwards: its handle is
// stale and never closes in the backend, and the file opens, and is removed, again after the
// mount (with the backend's own lock too, which a mount starts afresh, as FatFs's).
TEST(volume_remount_releases_locks) {
    setup();
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_USER, "/a.txt", FS_O_WRITE | FS_O_CREATE), FS_OK);
    fs_unmount();
    fs_why_t why;
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);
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
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_USER, "/a.txt", &st), FS_OK);     // nothing changed
    fs_unmount();
    CHECK_EQ(fs_format(work, need, &why), FS_OK);
    CHECK_EQ(fs_card_id(), 0);                  // left unmounted
    CHECK_EQ(fs_stat(&FS_USER, "/", &st), FS_NOCARD);      // not mounted afterwards
    fs_volume_t v;
    CHECK_EQ(fs_volume(&v, 0, &why), FS_NOCARD);
    CHECK_EQ(fs_mount(&why, NULL, NULL), FS_MOUNTED);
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
    RUN(name_fold);
    RUN(name_length_in_units);
    RUN(seek_past_end);
    RUN(truncate_at_position);
#if HOOK_BYTE_SPACE
    RUN(card_full);
    RUN(space);
#endif
    RUN(file_id);
    RUN(dir_id);
    RUN(trailing_separator);
    RUN(directories_named_by_themselves);
    RUN(append_without_create);
    RUN(times);
    RUN(close_at);
    RUN(stat_kinds);
    RUN(mkdir_and_list);
    RUN(dir_tell_seek);
    RUN(remove_names);
    RUN(rename_names);
    RUN(rename_replace);
    RUN(mode_and_owner);
    RUN(write_check_each_call);
    RUN(write_check_open_flags);
    RUN(table_conflicts);
    RUN(table_refusal_changes_nothing);
    RUN(table_emptying_opens_key_by_the_file);
    RUN(table_remove_rename_busy);
    RUN(table_full);
    RUN(table_empty_skips_lookup);
    RUN(log_append_reads_on);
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
