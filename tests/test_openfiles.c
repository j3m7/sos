// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/files/openfiles.c: the calls on files of a native program or a script, as core 0 serves them
// (docs/design/native.md §12.2, §12.3), over the file layer's backend in memory: what C expects of each, and
// requests no honest runner would send.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "files/openfiles.h"
#include "fs/fs_mem.h"

#include "holds_count.h"
#include "test.h"

static openfiles_t c;
static openfiles_paths_t paths;
static uint8_t data[SOS_IO_MAX];
static openfiles_ans_t ans;
static int passes;                      // of the last request

static char told[4][64];                // the paths it says are to be changed
static int n_told;
static void on_change(void *of, const char *path) {
    CHECK(of == told);
    if (n_told < 4)
        snprintf(told[n_told++], sizeof told[0], "%s", path);
}

static const fs_cred_t ALICE = { .uid = 1000, .gid = 1000 };
static const fs_cred_t BOB = { .uid = 1001, .gid = 1001 };

static void setup(void) {
    holds_out = 0;
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home", 1000, 1000), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/etc"), FS_OK);
    CHECK(openfiles_begin(&c, &paths, &ALICE, "/home"));
}

static int32_t serve(uint32_t number, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t len) {
    openfiles_req_t req = { number, { a0, a1, a2, a3 }, len };
    passes = 1;
    while (!openfiles_serve(&c, &req, data, &ans) && passes < 1000)
        passes++;
    return ans.value;
}

static int32_t on_path(uint32_t number, const char *path, uint32_t a0, uint32_t a1) {
    memcpy(data, path, strlen(path));
    return serve(number, a0, a1, 0, 0, (uint32_t)strlen(path));
}

static int32_t c_open(const char *path, uint32_t flags, uint32_t mode) {
    return on_path(SOS_CALL_OPEN, path, flags, mode);
}

static int32_t c_close(int32_t fd) {
    return serve(SOS_CALL_CLOSE, (uint32_t)fd, 0, 0, 0, 0);
}

static int32_t c_write(int32_t fd, const char *s) {
    memcpy(data, s, strlen(s));
    return serve(SOS_CALL_WRITE, (uint32_t)fd, 0, 0, 0, (uint32_t)strlen(s));
}

static int32_t c_read(int32_t fd, uint32_t n) {
    return serve(SOS_CALL_READ, (uint32_t)fd, n, 0, 0, 0);
}

static int64_t c_lseek(int32_t fd, int64_t by, uint32_t whence) {
    int64_t to = 0;
    int32_t e = serve(SOS_CALL_LSEEK, (uint32_t)fd, whence, (uint32_t)by, (uint32_t)((uint64_t)by >> 32), 0);
    if (e)
        return e;
    CHECK_EQ(ans.len, 8);
    memcpy(&to, data, sizeof to);
    return to;
}

static int32_t c_rename(const char *from, const char *to) {
    size_t a = strlen(from), b = strlen(to);
    memcpy(data, from, a);
    memcpy(data + a, to, b);
    return serve(SOS_CALL_RENAME, (uint32_t)a, 0, 0, 0, (uint32_t)(a + b));
}

static sos_stat_t c_stat(const char *path) {
    sos_stat_t st = { 0 };
    CHECK_EQ(on_path(SOS_CALL_STAT, path, sizeof st, 0), (int32_t)sizeof st);
    CHECK_EQ(ans.len, sizeof st);
    memcpy(&st, data, sizeof st);
    CHECK_EQ(st.bytes, sizeof st);
    return st;
}

static void put(const char *path, const char *s) {
    int32_t fd = c_open(path, SOS_O_WRONLY | SOS_O_CREAT | SOS_O_TRUNC, 0644);
    CHECK_EQ(fd, 3);
    CHECK_EQ(c_write(fd, s), (int32_t)strlen(s));
    CHECK_EQ(c_close(fd), 0);
}

static bool holds(const char *path, const char *s) {
    int32_t fd = c_open(path, SOS_O_RDONLY, 0);
    int32_t n = c_read(fd, SOS_IO_MAX);
    bool same = n == (int32_t)strlen(s) && ans.len == (uint32_t)n && !memcmp(data, s, strlen(s));
    c_close(fd);
    return same;
}

TEST(write_and_read_back) {
    setup();
    put("a.txt", "hello");
    CHECK(holds("/home/a.txt", "hello"));
    CHECK(holds("../home/./a.txt", "hello"));
    int32_t fd = c_open("a.txt", SOS_O_RDONLY, 0);
    CHECK_EQ(c_read(fd, 3), 3);
    CHECK_EQ(c_read(fd, 3), 2);
    CHECK_EQ(c_read(fd, 3), 0);
    CHECK_EQ(ans.len, 0);
    CHECK_EQ(c_read(fd, 0), 0);
    CHECK_EQ(c_write(fd, "x"), -SOS_EBADF);
    CHECK_EQ(c_close(fd), 0);
    CHECK_EQ(c_close(fd), -SOS_EBADF);
    CHECK_EQ(c_read(fd, 1), -SOS_EBADF);
    fd = c_open("a.txt", SOS_O_WRONLY, 0);
    CHECK_EQ(c_read(fd, 1), -SOS_EBADF);
    CHECK_EQ(c_write(fd, "J"), 1);
    c_close(fd);
    CHECK(holds("a.txt", "Jello"));
}

TEST(open_flags) {
    setup();
    CHECK_EQ(c_open("no", SOS_O_RDONLY, 0), -SOS_ENOENT);
    CHECK_EQ(c_open("no/x", SOS_O_WRONLY | SOS_O_CREAT, 0644), -SOS_ENOENT);
    CHECK_EQ(c_open("no", SOS_O_WRONLY | SOS_O_TRUNC, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "no", SOS_F_OK, 0), -SOS_ENOENT);     // and made nothing
    put("a", "one");
    CHECK_EQ(c_open("a", SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL, 0644), -SOS_EEXIST);
    CHECK_EQ(c_close(c_open("a", SOS_O_RDWR | SOS_O_CREAT, 0600)), 0);
    CHECK(holds("a", "one"));
    CHECK_EQ(c_stat("a").mode, SOS_S_IFREG | 0644);     // the mode is a new file's only
    CHECK_EQ(c_close(c_open("a", SOS_O_WRONLY | SOS_O_TRUNC, 0)), 0);
    CHECK(holds("a", ""));
    CHECK_EQ(c_open(".", SOS_O_RDONLY, 0), -SOS_EISDIR);
    CHECK_EQ(c_open("/home", SOS_O_WRONLY | SOS_O_CREAT, 0644), -SOS_EISDIR);
    CHECK_EQ(c_open("a/b", SOS_O_RDONLY, 0), -SOS_ENOTDIR);
    CHECK_EQ(c_open("a", 3, 0), -SOS_EINVAL);
    CHECK_EQ(c_open("a", SOS_O_RDONLY | SOS_O_TRUNC, 0), -SOS_EINVAL);
    CHECK_EQ(c_open("a", SOS_O_RDONLY | SOS_O_APPEND, 0), -SOS_EINVAL);
    CHECK_EQ(c_open("a", SOS_O_WRONLY | SOS_O_EXCL, 0), -SOS_EINVAL);
    for (uint32_t bit = 4; bit; bit <<= 1)
        if (!(bit & (SOS_O_CREAT | SOS_O_EXCL | SOS_O_TRUNC | SOS_O_APPEND)))
            CHECK_EQ(c_open("a", SOS_O_RDWR | bit, 0), -SOS_EINVAL);
}

TEST(modes) {
    setup();
    static const struct { uint32_t asked, got; } M[] = {
        { 0777, 0755 }, { 0666, 0644 }, { 0600, 0600 }, { 0700, 0700 }, { 0, 0 }, { 0444, 0444 },
        { 0755, 0755 }, { 07777, 0755 }, { 0x80000000u | 0640, 0640 },
    };
    for (size_t i = 0; i < sizeof M / sizeof *M; i++) {
        int32_t fd = c_open("m", SOS_O_WRONLY | SOS_O_CREAT, M[i].asked);
        CHECK_EQ(fd, 3);
        CHECK_EQ(c_write(fd, "x"), 1);          // a read-only file's maker still writes it
        c_close(fd);
        CHECK_EQ(c_stat("m").mode, SOS_S_IFREG | M[i].got);
        CHECK_EQ(on_path(SOS_CALL_UNLINK, "m", 0, 0), 0);
    }
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "d", 0777, 0), 0);
    CHECK_EQ(c_stat("d").mode, SOS_S_IFDIR | 0755);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "d", 0777, 0), -SOS_EEXIST);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "e", 0700, 0), 0);
    CHECK_EQ(c_stat("e").mode, SOS_S_IFDIR | 0700);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "f", 01770, 0), 0);
    CHECK_EQ(c_stat("f").mode, SOS_S_IFDIR | 01750);
    CHECK_EQ(on_path(SOS_CALL_CHMOD, "d", 0711, 0), 0);
    CHECK_EQ(c_stat("d").mode, SOS_S_IFDIR | 0711);
    CHECK_EQ(on_path(SOS_CALL_CHMOD, "d", 010000, 0), -SOS_EINVAL);
    CHECK_EQ(on_path(SOS_CALL_CHMOD, "/etc", 0777, 0), -SOS_EACCES);
}

// A path that ends in a slash or a dot names a directory.
TEST(endings) {
    setup();
    put("a", "A");
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "d/", 0755, 0), 0);
    CHECK_EQ(on_path(SOS_CALL_UNLINK, "a/", 0, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_STAT, "a/", 48, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_STAT, "a/.", 48, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "a/", SOS_F_OK, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_CHMOD, "a/", 0600, 0), -SOS_ENOTDIR);
    CHECK_EQ(c_open("a/", SOS_O_RDONLY, 0), -SOS_ENOTDIR);
    CHECK_EQ(c_open("new/", SOS_O_WRONLY | SOS_O_CREAT, 0644), -SOS_EISDIR);
    CHECK_EQ(c_open("new/", SOS_O_RDONLY, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "new", SOS_F_OK, 0), -SOS_ENOENT);
    CHECK_EQ(c_open("d/", SOS_O_RDONLY, 0), -SOS_EISDIR);
    CHECK_EQ(c_open("/", SOS_O_RDONLY, 0), -SOS_EISDIR);
    CHECK_EQ(c_open("d", SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL, 0644), -SOS_EEXIST);
    CHECK_EQ(c_rename("a", "b/"), -SOS_ENOTDIR);
    CHECK_EQ(c_rename("a/", "b"), -SOS_ENOTDIR);
    CHECK_EQ(c_rename("d", "."), -SOS_EINVAL);
    CHECK_EQ(c_rename("d/", "e/"), 0);
    CHECK_EQ(c_stat("e/").mode, SOS_S_IFDIR | 0755);
    CHECK_EQ(c_stat("e/..").ino, c_stat(".").ino);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "e/.", 0755, 0), -SOS_EEXIST);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "f/.", 0755, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "a/.", 0755, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "e/.", 0, 0), -SOS_EINVAL);
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "a/", 0, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "e/", 0, 0), 0);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "x..", 0755, 0), 0);       // a name that only looks like it
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "x..", 0, 0), 0);
    CHECK(holds("nothere/../a", "A"));                          // ".." is text
}

// The mode couldn't be set: no file is left with another. If it can't be removed either, nobody but
// its owner can open it.
TEST(a_failed_mode_leaves_nothing) {
    setup();
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    CHECK_EQ(c_open("m", SOS_O_WRONLY | SOS_O_CREAT, 0755), -SOS_EIO);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "m", SOS_F_OK, 0), -SOS_ENOENT);
    CHECK_EQ(c_open("m", SOS_O_WRONLY | SOS_O_CREAT, 0755), 3);         // its place is free
    c_close(3);
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "d", 0711, 0), -SOS_EIO);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "d", SOS_F_OK, 0), -SOS_ENOENT);
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    fs_mem_fail(FS_MEM_REMOVE, 1, FS_IO);
    CHECK_EQ(c_open("n", SOS_O_WRONLY | SOS_O_CREAT, 0644), -SOS_EIO);
    CHECK_EQ(c_stat("n").mode, SOS_S_IFREG | 0600);
}

TEST(positions) {
    setup();
    put("a", "0123456789");
    int32_t fd = c_open("a", SOS_O_RDWR, 0);
    CHECK_EQ(c_lseek(fd, 4, SOS_SEEK_SET), 4);
    CHECK_EQ(c_read(fd, 2), 2);
    CHECK(!memcmp(data, "45", 2));
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_CUR), 6);
    CHECK_EQ(c_lseek(fd, -3, SOS_SEEK_END), 7);
    CHECK_EQ(c_write(fd, "X"), 1);
    CHECK_EQ(c_lseek(fd, -7, SOS_SEEK_CUR), 1);
    CHECK_EQ(c_lseek(fd, -2, SOS_SEEK_CUR), -SOS_EINVAL);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_CUR), 1);          // a refused one moves nothing
    CHECK_EQ(c_lseek(fd, 0, 3), -SOS_EINVAL);
    CHECK_EQ(c_lseek(fd, INT64_MIN, SOS_SEEK_CUR), -SOS_EINVAL);
    CHECK_EQ(c_lseek(fd, INT64_MAX, SOS_SEEK_CUR), -SOS_EINVAL);
    CHECK_EQ(c_lseek(fd, INT64_MAX, SOS_SEEK_SET), INT64_MAX);
    CHECK_EQ(c_read(fd, 10), 0);
    CHECK_EQ(c_write(fd, "x"), -SOS_EFBIG);
    c_close(fd);
    CHECK(holds("a", "0123456X89"));
}

TEST(append_writes_at_the_end) {
    setup();
    put("a", "one");
    int32_t fd = c_open("a", SOS_O_RDWR | SOS_O_APPEND, 0);
    CHECK_EQ(c_read(fd, 1), 1);
    CHECK_EQ(data[0], 'o');
    CHECK_EQ(c_write(fd, "two"), 3);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_SET), 0);
    CHECK_EQ(c_write(fd, "six"), 3);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_CUR), 9);
    c_close(fd);
    CHECK(holds("a", "onetwosix"));
}

// A seek writes nothing; a write behind a gap fills it in steps of 4 KB, and one too far is refused.
TEST(gaps) {
    setup();
    put("a", "ab");
    int32_t fd = c_open("a", SOS_O_RDWR, 0);
    unsigned seeks = fs_mem_calls(FS_MEM_SEEK);
    CHECK_EQ(c_lseek(fd, 10000, SOS_SEEK_SET), 10000);
    CHECK_EQ(fs_mem_calls(FS_MEM_SEEK), seeks);
    CHECK_EQ(c_stat("a").size, 2);
    CHECK_EQ(c_write(fd, "z"), 1);
    CHECK_EQ(passes, 4);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_END), 10001);
    c_lseek(fd, 1, SOS_SEEK_SET);
    CHECK_EQ(c_read(fd, 3), 3);
    CHECK(!memcmp(data, "b\0\0", 3));
    c_lseek(fd, 9999, SOS_SEEK_SET);
    CHECK_EQ(c_read(fd, 3), 2);
    CHECK(!memcmp(data, "\0z", 2));
    c_lseek(fd, 10001 + (int64_t)OPENFILES_GAP_MAX + 1, SOS_SEEK_SET);
    CHECK_EQ(c_write(fd, "z"), -SOS_EFBIG);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_END), 10001);
    // Nothing to write: no gap is filled.
    c_lseek(fd, 20000, SOS_SEEK_SET);
    CHECK_EQ(serve(SOS_CALL_WRITE, (uint32_t)fd, 0, 0, 0, 0), 0);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_END), 10001);
    // The card fails, or fills up, while a gap is filled: the call ends with it.
    c_lseek(fd, 30000, SOS_SEEK_SET);
    fs_mem_fail(FS_MEM_SEEK, 2, FS_IO);
    CHECK_EQ(c_write(fd, "z"), -SOS_EIO);
    CHECK_EQ(passes, 2);
    fs_mem_set_capacity(16000);
    CHECK_EQ(c_write(fd, "z"), -SOS_ENOSPC);
    c_close(fd);
}

TEST(a_full_card) {
    setup();
    fs_mem_set_capacity(10);
    int32_t fd = c_open("a", SOS_O_WRONLY | SOS_O_CREAT, 0644);
    CHECK_EQ(c_write(fd, "12345678"), 8);
    CHECK_EQ(c_write(fd, "12345678"), 2);       // what fits, then the error
    CHECK_EQ(c_write(fd, "345678"), -SOS_ENOSPC);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_CUR), 10);
    c_close(fd);
}

// rename() of a file that is open: to read, it reads on; to write, EBUSY.
TEST(rename_while_open) {
    setup();
    put("a", "hello");
    int32_t fd = c_open("a", SOS_O_RDONLY, 0);
    CHECK_EQ(c_read(fd, 2), 2);
    CHECK_EQ(c_rename("a", "b"), 0);
    CHECK_EQ(c_read(fd, 10), 3);
    CHECK(!memcmp(data, "llo", 3));
    CHECK_EQ(c_close(fd), 0);
    CHECK(holds("b", "hello"));
    fd = c_open("b", SOS_O_WRONLY, 0);
    CHECK_EQ(c_rename("b", "a"), -SOS_EBUSY);
    CHECK_EQ(c_close(fd), 0);
}

TEST(names) {
    setup();
    put("a", "A");
    put("b", "B");
    CHECK_EQ(c_rename("a", "b"), 0);
    CHECK(holds("b", "A"));
    CHECK_EQ(c_rename("a", "b"), -SOS_ENOENT);
    CHECK_EQ(c_rename("b", "/home/b"), 0);      // onto itself
    CHECK(holds("b", "A"));
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "d", 0755, 0), 0);
    CHECK_EQ(c_rename("b", "d"), -SOS_EISDIR);
    CHECK_EQ(c_rename("b", "d/b"), 0);
    CHECK_EQ(on_path(SOS_CALL_UNLINK, "d", 0, 0), -SOS_EISDIR);
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "d", 0, 0), -SOS_ENOTEMPTY);
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "d/b", 0, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_UNLINK, "d/b", 0, 0), 0);
    CHECK_EQ(on_path(SOS_CALL_UNLINK, "d/b", 0, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "d", 0, 0), 0);
    CHECK(on_path(SOS_CALL_RMDIR, "/", 0, 0) < 0);
}

TEST(stat_and_fstat) {
    setup();
    int32_t fd = c_open("a", SOS_O_WRONLY | SOS_O_CREAT, 0600);
    CHECK_EQ(c_write(fd, "hello"), 5);
    memset(data, 0xAA, sizeof data);
    CHECK_EQ(serve(SOS_CALL_FSTAT, (uint32_t)fd, SOS_IO_MAX, 0, 0, 0), (int32_t)sizeof(sos_stat_t));
    sos_stat_t st;
    memcpy(&st, data, sizeof st);
    CHECK_EQ(st.size, 5);
    CHECK_EQ(st.mode, SOS_S_IFREG | 0600);
    CHECK_EQ(st.uid, 1000);
    CHECK_EQ(data[sizeof st], 0xAA);
    CHECK_EQ(serve(SOS_CALL_FSTAT, (uint32_t)fd, SOS_STAT_V1 - 1, 0, 0, 0), -SOS_EINVAL);
    CHECK_EQ(ans.len, 0);
    CHECK_EQ(serve(SOS_CALL_FSTAT, 9, sizeof st, 0, 0, 0), -SOS_EBADF);
    // A program with room for the first form alone, made before the nanoseconds: it gets that.
    CHECK_EQ(serve(SOS_CALL_FSTAT, (uint32_t)fd, SOS_STAT_V1, 0, 0, 0), (int32_t)SOS_STAT_V1);
    CHECK_EQ(ans.len, SOS_STAT_V1);
    c_close(fd);
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/home/a", (fs_time_t){ .sec = 1700000000, .nsec = 123456000 }),
             FS_OK);
    CHECK_EQ(c_stat("a").mtime, 1700000000);
    CHECK_EQ(c_stat("a").mtime_nsec, 123456000);
    CHECK_EQ(c_stat("a").ino, st.ino);
    CHECK_EQ(c_stat("/").mode & SOS_S_IFDIR, SOS_S_IFDIR);
}

// utimensat(), futimens() and fchmod().
TEST(dates_and_modes) {
    setup();
    put("a", "text");
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "a", 1700000000, 5000), 0);
    CHECK(c_stat("a").mtime == 1700000000 && c_stat("a").mtime_nsec == 5000);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "dd", 0755, 0), 0);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "dd/", 1700000001, 0), 0);
    CHECK_EQ(c_stat("dd").mtime, 1700000001);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "a/", 1, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "none", 1, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "/etc", 1, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "a", 1, 1000000000), -SOS_EINVAL);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "a", 1, SOS_UTIME_OMIT), -SOS_EINVAL);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "a", 0x80000000u, 0), -SOS_EINVAL);       // past 2038
    CHECK_EQ(c_stat("a").mtime, 1700000000);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "a", 1, SOS_UTIME_NOW), 0);
    CHECK_EQ(c_stat("a").mtime, fs_now().sec);
    int fd = c_open("a", SOS_O_WRONLY, 0);
    CHECK_EQ(serve(SOS_CALL_FSETATTR, (uint32_t)fd, 0600, 1600000000, 7, 0), 0);
    CHECK(c_stat("a").mtime == 1600000000 && (c_stat("a").mode & 07777) == 0600);
    CHECK_EQ(serve(SOS_CALL_FSETATTR, (uint32_t)fd, 0640, 5, SOS_UTIME_OMIT, 0), 0);
    CHECK_EQ(serve(SOS_CALL_FSETATTR, (uint32_t)fd, SOS_MODE_KEEP, 1600000009, 0, 0), 0);
    CHECK_EQ(serve(SOS_CALL_FSETATTR, (uint32_t)fd, 010000, 5, SOS_UTIME_OMIT, 0), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_FSETATTR, (uint32_t)fd, 0600, 5, 1000000000, 0), -SOS_EINVAL);
    CHECK_EQ(c_close(fd), 0);
    CHECK(c_stat("a").mtime == 1600000009 && (c_stat("a").mode & 07777) == 0640);
    CHECK_EQ(serve(SOS_CALL_FSETATTR, (uint32_t)fd, 0600, 5, 0, 0), -SOS_EBADF);
    fd = c_open("a", SOS_O_RDONLY, 0);
    CHECK_EQ(serve(SOS_CALL_FSETATTR, (uint32_t)fd, 0600, 5, 0, 0), -SOS_EACCES);
    c_close(fd);
    // By its path while it is open and written, or new: the close leaves that date.
    for (int fresh = 0; fresh < 2; fresh++) {
        fd = c_open(fresh ? "fresh" : "a", SOS_O_WRONLY | SOS_O_CREAT, 0644);
        if (!fresh)
            CHECK_EQ(c_write(fd, "x"), 1);
        CHECK_EQ(on_path(SOS_CALL_UTIMENS, fresh ? "fresh" : "a", 1500000000, 9), 0);
        CHECK_EQ(c_close(fd), 0);
        CHECK_EQ(c_stat(fresh ? "fresh" : "a").mtime, 1500000000);
    }
    // Another's file, though one may write it: Linux would allow "now", SOS doesn't.
    CHECK_EQ(fs_set_mode(&ALICE, "/home/a", 0666), FS_OK);
    CHECK(openfiles_begin(&c, &paths, &BOB, "/home"));
    fd = c_open("a", SOS_O_WRONLY, 0);
    CHECK_EQ(serve(SOS_CALL_FSETATTR, (uint32_t)fd, SOS_MODE_KEEP, 0, SOS_UTIME_NOW, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_UTIMENS, "a", 0, SOS_UTIME_NOW), -SOS_EACCES);
    c_close(fd);
}

// The starter's rights, never more.
TEST(rights) {
    setup();
    CHECK_EQ(c_open("/etc/x", SOS_O_WRONLY | SOS_O_CREAT, 0644), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "/etc/d", 0755, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "/etc", 0, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "/etc", SOS_R_OK | SOS_X_OK, 0), 0);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "/etc", SOS_W_OK, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "/etc", 8, 0), -SOS_EINVAL);
    put("a", "secret");
    CHECK_EQ(on_path(SOS_CALL_CHMOD, "a", 0600, 0), 0);
    CHECK(openfiles_begin(&c, &paths, &BOB, "/home"));
    CHECK_EQ(c_open("a", SOS_O_RDONLY, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "a", SOS_R_OK, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_CHMOD, "a", 0644, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_UNLINK, "a", 0, 0), -SOS_EACCES);
    CHECK_EQ(c_rename("a", "b"), -SOS_EACCES);
    // A file one may write in a directory one may not: opened with O_CREAT it is just opened.
    CHECK_EQ(fs_set_mode(&ALICE, "/home/a", 0666), FS_OK);
    CHECK_EQ(c_close(c_open("a", SOS_O_WRONLY | SOS_O_CREAT, 0644)), 0);
}

// Every call that changes something under a path says so before it does, with the resolved path; a look says nothing.
TEST(what_is_to_be_changed_is_told) {
    setup();
    c.changes = on_change;
    c.changes_of = told;
#define TOLD(call, n, first) do { n_told = 0, told[0][0] = '\0'; (void)(call); \
    CHECK_EQ(n_told, n); CHECK(!strcmp(told[0], first)); } while (0)
    TOLD(c_open("/f", SOS_O_WRONLY | SOS_O_CREAT, 0644), 1, "/f");
    TOLD(c_open("/f", 0, 0), 0, "");
    TOLD(c_open("/f", SOS_O_WRONLY, 0), 1, "/f");
    TOLD(c_open("/none", SOS_O_RDWR, 0), 1, "/none");
    for (fs_err_t e; openfiles_close_one(&c, &e);)
        ;
    TOLD(on_path(SOS_CALL_CHMOD, "/f", 0600, 0), 1, "/f");
    TOLD(on_path(SOS_CALL_UTIMENS, "/f", 5, 0), 1, "/f");
    TOLD(c_rename("/f", "/g"), 2, "/f");
    CHECK(!strcmp(told[1], "/g"));
    TOLD(on_path(SOS_CALL_MKDIR, "/d", 0755, 0), 1, "/d");
    TOLD(on_path(SOS_CALL_RMDIR, "/d", 0, 0), 1, "/d");
    TOLD(on_path(SOS_CALL_UNLINK, "/g", 0, 0), 1, "/g");
    TOLD(on_path(SOS_CALL_STAT, "/", 0, 0), 0, "");
#undef TOLD
}

TEST(numbers) {
    setup();
    for (int i = 0; i < OPENFILES_FILES; i++) {
        char name[] = "f0";
        name[1] = (char)('0' + i);
        CHECK_EQ(c_open(name, SOS_O_WRONLY | SOS_O_CREAT, 0644), SOS_FD_FIRST + i);
    }
    CHECK_EQ(c_open("more", SOS_O_WRONLY | SOS_O_CREAT, 0644), -SOS_EMFILE);
    CHECK_EQ(on_path(SOS_CALL_ACCESS, "more", SOS_F_OK, 0), -SOS_ENOENT);
    CHECK_EQ(c_close(5), 0);
    CHECK_EQ(c_open("f0", SOS_O_RDONLY, 0), -SOS_EBUSY);    // open to write: nobody else's
    CHECK_EQ(on_path(SOS_CALL_UNLINK, "f0", 0, 0), -SOS_EBUSY);
    CHECK_EQ(c_open("f2", SOS_O_RDONLY, 0), 5);             // the lowest free one
    static const uint32_t BAD[] = { 0, 1, 2, 9, 100, 0x80000000u, 0xFFFFFFFFu, 3 + 0x20000000u };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        CHECK_EQ(serve(SOS_CALL_CLOSE, BAD[i], 0, 0, 0, 0), -SOS_EBADF);
        CHECK_EQ(serve(SOS_CALL_READ, BAD[i], 1, 0, 0, 0), -SOS_EBADF);
        CHECK_EQ(serve(SOS_CALL_WRITE, BAD[i], 0, 0, 0, 1), -SOS_EBADF);
        CHECK_EQ(serve(SOS_CALL_READDIR, BAD[i], SOS_IO_MAX, 0, 0, 0), -SOS_EBADF);
        CHECK_EQ(serve(SOS_CALL_CLOSEDIR, BAD[i], 0, 0, 0, 0), -SOS_EBADF);
    }
}

TEST(directories) {
    setup();
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "d", 0755, 0), 0);
    for (int i = 0; i < 40; i++) {
        char name[] = "d/f00";
        name[3] = (char)('0' + i / 10);
        name[4] = (char)('0' + i % 10);
        CHECK_EQ(c_close(c_open(name, SOS_O_WRONLY | SOS_O_CREAT, 0644)), 0);
    }
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "no", 0, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "d/f00", 0, 0), -SOS_ENOTDIR);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "d", 0, 0), 0);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "/", 0, 0), 1);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "/", 0, 0), -SOS_EMFILE);
    CHECK_EQ(serve(SOS_CALL_READDIR, 0, SOS_DIRENT_MAX - 1, 0, 0, 0), -SOS_EINVAL);
    int seen = 0, calls = 0;
    int32_t n;
    memset(data, 0xAA, sizeof data);
    while ((n = serve(SOS_CALL_READDIR, 0, 0xFFFFFFFFu, 0, 0, 0)) > 0) {
        calls++;
        CHECK_EQ(ans.len, n);
        for (int32_t at = 0; at < n;) {
            sos_dirent_t e;
            memcpy(&e, data + at, sizeof e);
            CHECK_EQ(e.bytes, 8);
            CHECK_EQ(e.kind, SOS_DT_REG);
            CHECK_EQ(e.name_at, 4);
            CHECK(data[at + e.name_at] == 'f' && !data[at + 7]);
            seen++;
            at += e.bytes ? e.bytes : n;
        }
    }
    CHECK_EQ(n, 0);
    CHECK_EQ(seen, 40);
    CHECK_EQ(calls, 2);
    CHECK_EQ(serve(SOS_CALL_CLOSEDIR, 0, 0, 0, 0, 0), 0);
    CHECK_EQ(serve(SOS_CALL_READDIR, 0, SOS_IO_MAX, 0, 0, 0), -SOS_EBADF);
}

// What the runner never sends: paths and lengths that lie, calls that don't exist.
TEST(hostile_requests) {
    setup();
    memset(data, 'a', sizeof data);
    CHECK_EQ(serve(SOS_CALL_OPEN, 0, 0, 0, 0, 0), -SOS_ENOENT);
    CHECK_EQ(serve(SOS_CALL_OPEN, 0, 0, 0, 0, SOS_PATH_LONG + 1), -SOS_ENAMETOOLONG);
    CHECK_EQ(serve(SOS_CALL_OPEN, 0, 0, 0, 0, SOS_IO_MAX + 1), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_OPEN, 0, 0, 0, 0, 0xFFFFFFFFu), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_OPEN, SOS_O_WRONLY | SOS_O_CREAT, 0644, 0, 0, SOS_PATH_MAX), 3);
    memcpy(data, "a\0b", 3);
    CHECK_EQ(serve(SOS_CALL_OPEN, 0, 0, 0, 0, 3), -SOS_EINVAL);
    memcpy(data, "ab", 2);
    CHECK_EQ(serve(SOS_CALL_RENAME, 3, 0, 0, 0, 2), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_RENAME, 2, 0, 0, 0, 2), -SOS_ENOENT);
    CHECK_EQ(serve(SOS_CALL_RENAME, 0, 0, 0, 0, 2), -SOS_ENOENT);
    CHECK_EQ(serve(SOS_CALL_READ, 3, SOS_IO_MAX + 1, 0, 0, 0), -SOS_EBADF);      // open to write
    // More than a call moves: cut to it, as C has it.
    memset(data, 'q', sizeof data);
    CHECK_EQ(serve(SOS_CALL_WRITE, 3, 0, 0, 0, SOS_IO_MAX), SOS_IO_MAX);
    CHECK_EQ(serve(SOS_CALL_WRITE, 3, 0, 0, 0, SOS_IO_MAX), SOS_IO_MAX);
    c_close(3);
    memset(data, 'a', SOS_PATH_MAX);
    CHECK_EQ(serve(SOS_CALL_OPEN, SOS_O_RDONLY, 0, 0, 0, SOS_PATH_MAX), 3);
    CHECK_EQ(serve(SOS_CALL_READ, 3, 0xFFFFFFFFu, 0, 0, 0), SOS_IO_MAX);
    CHECK_EQ(serve(SOS_CALL_NONE, 0, 0, 0, 0, 0), -SOS_ENOSYS);
    CHECK_EQ(serve(26, 0, 0, 0, 0, 0), -SOS_ENOSYS);
    CHECK_EQ(serve(29, 0, 0, 0, 0, 0), -SOS_ENOSYS);
    CHECK_EQ(serve(0xFFFFFFFFu, 0, 0, 0, 0, 0), -SOS_ENOSYS);
}

TEST(a_long_path_from_a_deep_directory) {
    setup();
    char cwd[OPENFILES_PATH + 8];
    memset(cwd, 'x', sizeof cwd);
    cwd[0] = '/';
    cwd[OPENFILES_PATH] = 0;
    CHECK(!openfiles_begin(&c, &paths, &ALICE, cwd));
    cwd[OPENFILES_PATH - 1] = 0;
    CHECK(openfiles_begin(&c, &paths, &ALICE, cwd));
    CHECK_EQ(c_open("a", SOS_O_RDONLY, 0), -SOS_ENAMETOOLONG);
    CHECK_EQ(c_open("/home", SOS_O_RDONLY, 0), -SOS_EISDIR);
}

// The card is taken out and another put in: old numbers answer with an error and can be closed.
TEST(another_card) {
    setup();
    put("a", "hello");
    int32_t fd = c_open("a", SOS_O_RDWR, 0);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "/", 0, 0), 0);
    fs_mem_reset();
    CHECK_EQ(c_read(fd, 5), -SOS_EIO);
    CHECK_EQ(ans.err, FS_STALE);
    CHECK_EQ(c_write(fd, "x"), -SOS_EIO);
    CHECK_EQ(ans.err, FS_STALE);
    CHECK_EQ(c_write(fd, ""), -SOS_EIO);
    CHECK_EQ(ans.err, FS_STALE);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_END), -SOS_EIO);
    CHECK_EQ(ans.err, FS_STALE);
    CHECK_EQ(serve(SOS_CALL_FSTAT, (uint32_t)fd, SOS_IO_MAX, 0, 0, 0), -SOS_EIO);
    CHECK_EQ(ans.err, FS_STALE);
    CHECK_EQ(serve(SOS_CALL_READDIR, 0, SOS_IO_MAX, 0, 0, 0), -SOS_EIO);
    CHECK_EQ(ans.err, FS_STALE);
    CHECK_EQ(c_close(fd), -SOS_EIO);
    CHECK_EQ(c_close(fd), -SOS_EBADF);
}

// Root takes a file from the program that reads it.
TEST(a_reader_that_lost_its_file) {
    setup();
    put("a", "hello");
    int32_t fd = c_open("a", SOS_O_RDONLY, 0);
    CHECK_EQ(c_read(fd, 5), 5);
    CHECK_EQ(fs_remove(&FS_ROOT, "/home/a"), FS_OK);
    CHECK_EQ(c_read(fd, 5), -SOS_ESTALE);
    CHECK_EQ(c_lseek(fd, 0, SOS_SEEK_END), -SOS_ESTALE);
    CHECK_EQ(serve(SOS_CALL_FSTAT, (uint32_t)fd, SOS_IO_MAX, 0, 0, 0), -SOS_ESTALE);
    CHECK_EQ(c_close(fd), 0);
}

// The end of a program that closed nothing, in the middle of a gap: one close a call, all let go.
TEST(everything_is_closed_at_the_end) {
    setup();
    int32_t fd = c_open("a", SOS_O_WRONLY | SOS_O_CREAT, 0644);
    CHECK_EQ(c_open("b", SOS_O_WRONLY | SOS_O_CREAT, 0644), 4);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "/", 0, 0), 0);
    c_lseek(fd, 9000, SOS_SEEK_SET);
    openfiles_req_t req = { SOS_CALL_WRITE, { (uint32_t)fd }, 1 };
    CHECK(!openfiles_serve(&c, &req, data, &ans));
    fs_err_t err;
    fs_mem_fail(FS_MEM_CLOSE, 1, FS_IO);
    CHECK(openfiles_close_one(&c, &err));
    CHECK_EQ(err, FS_IO);
    CHECK(openfiles_close_one(&c, &err));
    CHECK_EQ(err, FS_OK);
    CHECK(openfiles_close_one(&c, &err));
    CHECK_EQ(err, FS_OK);
    CHECK(!openfiles_close_one(&c, &err));
    CHECK_EQ(fs_remove(&ALICE, "/home/a"), FS_OK);          // busy no more
    CHECK_EQ(fs_remove(&ALICE, "/home/b"), FS_OK);
}

TEST(the_log_is_roots) {
    // The log's directory as stage.c makes it (0700): refused as the file layer refuses the shell's `cat`.
    static const fs_cred_t NOBODY = { .uid = 65534, .gid = 65534 };
    static const fs_cred_t *const WHO[] = { &NOBODY, &ALICE };
    for (size_t i = 0; i < 2; i++) {
        setup();
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys"), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/sys", 0755), FS_OK);
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/log"), FS_OK);
        fs_file_t f;
        CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/sys/log/syslog", FS_O_WRITE | FS_O_CREATE), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/sys/log/syslog", 0644), FS_OK); // the directory keeps them out
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/sys/log", 0700), FS_OK);
        CHECK(openfiles_begin(&c, &paths, WHO[i], "/"));
        CHECK_EQ(fs_open(&f, WHO[i], "/sys/log/syslog", FS_O_READ), FS_ACCES);
        CHECK_EQ(c_open("/sys/log/syslog", SOS_O_RDONLY, 0), -SOS_EACCES);
        CHECK_EQ(c_open("/sys/log/syslog", SOS_O_WRONLY, 0), -SOS_EACCES);
        CHECK_EQ(c_open("/sys/log/new", SOS_O_WRONLY | SOS_O_CREAT, 0600), -SOS_EACCES);
        CHECK_EQ(on_path(SOS_CALL_OPENDIR, "/sys/log", 0, 0), -SOS_EACCES);
        CHECK_EQ(on_path(SOS_CALL_UNLINK, "/sys/log/syslog", 0, 0), -SOS_EACCES);
    }
}

// What is open holds the card, and nothing else does: `sd unmount` asks for the holds.
TEST(holds_while_open) {
    setup();
    CHECK_EQ(c_open("no", SOS_O_RDONLY, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "no", 0, 0), -SOS_ENOENT);
    CHECK_EQ(holds_out, 0);
    int32_t a = c_open("a", SOS_O_RDWR | SOS_O_CREAT, 0644), b = c_open("b", SOS_O_RDWR | SOS_O_CREAT, 0644);
    CHECK_EQ(holds_out, 2);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "/", 0, 0), 0);
    CHECK_EQ(holds_out, 3);
    CHECK_EQ(c_write(a, "x"), 1);
    c_stat("a");
    CHECK_EQ(holds_out, 3);
    CHECK_EQ(c_close(a), 0);
    CHECK_EQ(c_close(a), -SOS_EBADF);
    CHECK_EQ(holds_out, 2);
    fs_mem_fail(FS_MEM_CLOSE, 1, FS_IO);
    CHECK_EQ(c_close(b), -SOS_EIO);     // closed all the same
    CHECK_EQ(holds_out, 1);
    CHECK_EQ(serve(SOS_CALL_CLOSEDIR, 0, 0, 0, 0, 0), 0);
    CHECK_EQ(serve(SOS_CALL_CLOSEDIR, 0, 0, 0, 0, 0), -SOS_EBADF);
    CHECK_EQ(holds_out, 0);
    CHECK_EQ(c_open("a", SOS_O_RDONLY, 0), 3);
    CHECK_EQ(on_path(SOS_CALL_OPENDIR, "/", 0, 0), 0);
    fs_err_t err;
    CHECK(openfiles_close_one(&c, &err));
    CHECK_EQ(holds_out, 1);
    CHECK(openfiles_close_one(&c, &err));
    CHECK_EQ(holds_out, 0);
}

// The layer's error beside the number, for whoever words it.
TEST(which_error_it_was) {
    setup();
    static const fs_err_t LAYERS[] = { FS_IO, FS_NOCARD, FS_CORRUPT };      // one number for the three
    put("a", "hello");
    for (size_t i = 0; i < sizeof LAYERS / sizeof *LAYERS; i++) {
        int32_t fd = c_open("a", SOS_O_RDWR, 0);
        CHECK_EQ(ans.err, FS_OK);
        fs_mem_fail(FS_MEM_WRITE, 1, LAYERS[i]);
        CHECK_EQ(c_write(fd, "x"), -SOS_EIO);
        CHECK_EQ(ans.err, LAYERS[i]);
        CHECK_EQ(c_write(fd, "h"), 1);
        CHECK_EQ(ans.err, FS_OK);       // not the last call's
        fs_mem_fail(FS_MEM_CLOSE, 1, LAYERS[i]);
        CHECK_EQ(c_close(fd), -SOS_EIO);
        CHECK_EQ(ans.err, LAYERS[i]);
    }
    CHECK_EQ(c_open("no", SOS_O_RDONLY, 0), -SOS_ENOENT);
    CHECK_EQ(ans.err, FS_NOENT);
    static const uint32_t BY_NAME[] = { SOS_CALL_STAT, SOS_CALL_ACCESS, SOS_CALL_UNLINK, SOS_CALL_RMDIR,
                                        SOS_CALL_CHMOD, SOS_CALL_OPENDIR };
    for (size_t i = 0; i < sizeof BY_NAME / sizeof *BY_NAME; i++) {
        CHECK_EQ(on_path(BY_NAME[i], "no", BY_NAME[i] == SOS_CALL_STAT ? SOS_IO_MAX : 0, 0), -SOS_ENOENT);
        CHECK_EQ(ans.err, BY_NAME[i] == SOS_CALL_OPENDIR ? FS_NOPATH : FS_NOENT);
    }
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "a", 0755, 0), -SOS_EEXIST);
    CHECK_EQ(ans.err, FS_EXIST);
    CHECK_EQ(c_rename("no", "b"), -SOS_ENOENT);
    CHECK_EQ(ans.err, FS_NOENT);
    // The refusals that aren't the layer's.
    CHECK_EQ(c_read(9, 1), -SOS_EBADF);
    CHECK_EQ(ans.err, FS_OK);
    CHECK_EQ(c_open("a", 3, 0), -SOS_EINVAL);
    CHECK_EQ(ans.err, FS_OK);
    int32_t fd = c_open("a", SOS_O_RDWR, 0);
    c_lseek(fd, 6 + (int64_t)OPENFILES_GAP_MAX, SOS_SEEK_SET);
    CHECK_EQ(c_write(fd, "x"), -SOS_EFBIG);
    CHECK_EQ(ans.err, FS_OK);
    c_close(fd);
}

// Who it is belongs to the caller's record, which may change while files are open.
TEST(rights_as_they_are_now) {
    setup();
    static fs_cred_t who;
    who = ALICE;
    put("a", "secret");
    CHECK_EQ(on_path(SOS_CALL_CHMOD, "a", 0600, 0), 0);
    CHECK(openfiles_begin(&c, &paths, &who, "/home"));
    int32_t fd = c_open("a", SOS_O_RDONLY, 0);
    CHECK_EQ(fd, 3);
    who = BOB;
    CHECK_EQ(c_open("a", SOS_O_RDONLY, 0), -SOS_EACCES);
    CHECK_EQ(on_path(SOS_CALL_CHMOD, "a", 0644, 0), -SOS_EACCES);
    CHECK_EQ(serve(SOS_CALL_READ, (uint32_t)fd, 6, 0, 0, 0), 6);            // open files stay open
    CHECK_EQ(c_close(fd), 0);
}

TEST(synced_to_the_card) {
    setup();
    put("a", "hello");
    int32_t fd = c_open("a", SOS_O_WRONLY, 0);
    fs_mem_fail(FS_MEM_SYNC, 1, FS_IO);
    CHECK_EQ(c_write(fd, "x"), 1);
    CHECK_EQ(serve(SOS_CALL_FSYNC, (uint32_t)fd, 0, 0, 0, 0), -SOS_EIO);   // it is the layer's sync
    CHECK_EQ(ans.err, FS_IO);
    CHECK_EQ(serve(SOS_CALL_FSYNC, (uint32_t)fd, 0, 0, 0, 0), 0);
    CHECK_EQ(c_write(fd, "y"), 1);                                          // open, and where it was
    CHECK_EQ(c_close(fd), 0);
    CHECK(holds("a", "xyllo"));
    CHECK_EQ(serve(SOS_CALL_FSYNC, (uint32_t)fd, 0, 0, 0, 0), -SOS_EBADF);
    fd = c_open("a", SOS_O_RDONLY, 0);
    CHECK_EQ(serve(SOS_CALL_FSYNC, (uint32_t)fd, 0, 0, 0, 0), 0);
    fs_mem_reset();
    CHECK_EQ(serve(SOS_CALL_FSYNC, (uint32_t)fd, 0, 0, 0, 0), -SOS_EIO);
    CHECK_EQ(ans.err, FS_STALE);
    c_close(fd);
}

TEST(every_error_has_a_number) {
    CHECK_EQ(openfiles_errno(FS_OK), 0);
    for (int e = FS_OK + 1; e <= FS_NOEXEC; e++)
        CHECK(openfiles_errno((fs_err_t)e) > 0);
}

// --- looking and changing in one request ----------------------------------------------------------------

#define UNFINISHED (SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL | SOS_O_UNFINISHED)
static openfiles_mark_path_t mark_paths[OPENFILES_MARKS];
static const char *busy_path;           // somebody works there
static bool is_busy(void *of, const char *path) {
    CHECK(of == told);
    size_t n = strlen(path);
    return busy_path && !strncmp(busy_path, path, n) && (!busy_path[n] || busy_path[n] == '/');
}

// ALICE or root, in a directory where everybody may write.
static void setup_pub(const fs_cred_t *who) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/pub"), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/pub", 0777), FS_OK);
    CHECK(openfiles_begin(&c, &paths, who, "/pub"));
    c.mark_paths = mark_paths;
    c.changes = on_change;
    c.changes_of = told;
    c.busy = is_busy;
    busy_path = NULL;
    n_told = 0;
}
static int32_t two(uint32_t number, const char *from, const char *to, uint32_t flags) {
    size_t n = strlen(from);
    memcpy(data, from, n);
    memcpy(data + n, to, strlen(to));
    return serve(number, (uint32_t)n, flags, 0, 0, (uint32_t)(n + strlen(to)));
}
static bool is_there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_ROOT, path, &st) == FS_OK;
}
static unsigned mode_of(const char *path) {
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, path, &st), FS_OK);
    return st.mode & 07777u;
}
static int64_t date_of(const char *path) {
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, path, &st), FS_OK);
    return st.mtime.sec;
}
// The program's end: how many steps, and the last path that stayed.
static char stayed[64];
static fs_err_t stayed_why;
static int ends(void) {
    fs_err_t err;
    int n = 0;
    stayed[0] = 0;
    stayed_why = FS_OK;
    for (; openfiles_close_one(&c, &err); n++) {
        if (c.left) {
            snprintf(stayed, sizeof stayed, "%s", c.left);
            stayed_why = err;
        }
        CHECK(n < 20);
    }
    return n;
}

TEST(an_unfinished_file_goes_at_the_end) {
    // Open, written, closed: wherever it ends, the file goes. A rename or a KEEP before: it stays.
    for (int at = 0; at < 6; at++) {
        setup_pub(&ALICE);
        int32_t fd = c_open("a.part", UNFINISHED, 0644);
        CHECK_EQ(fd, 3);
        if (at > 0)
            CHECK_EQ(c_write(fd, "text"), 4);
        if (at > 1)
            CHECK_EQ(c_close(fd), 0);
        if (at == 3)
            CHECK_EQ(two(SOS_CALL_RENAME, "a.part", "a", 0), 0);
        if (at == 4)
            CHECK_EQ(on_path(SOS_CALL_KEEP, "a.part", 0, 0), 0);
        if (at == 5)
            CHECK_EQ(on_path(SOS_CALL_KEEP, "a.part", 1, 0), 0);
        ends();
        CHECK_EQ(is_there("/pub/a.part"), at == 4);
        CHECK_EQ(is_there("/pub/a"), at == 3);
        CHECK(!stayed[0]);
        CHECK(!openfiles_close_one(&c, &(fs_err_t){ 0 }));
    }
    // A rename that fails leaves the mark; so does one of another file.
    setup_pub(&ALICE);
    CHECK_EQ(c_open("a.part", UNFINISHED, 0644), 3);
    CHECK_EQ(c_close(3), 0);
    CHECK_EQ(fs_mem_put("/pub/other", "x", 1), FS_OK);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "a.part", "other", SOS_RENAME_NEW), -SOS_EEXIST);
    CHECK_EQ(two(SOS_CALL_RENAME, "a.part", "nowhere/a", 0), -SOS_ENOENT);
    ends();
    CHECK(!is_there("/pub/a.part") && is_there("/pub/other"));
}

TEST(only_what_it_made_goes) {
    static const fs_cred_t *const WHO[] = { &ALICE, &FS_ROOT };
    for (int root = 0; root < 2; root++) {
        for (int what = 0; what < 7; what++) {
            setup_pub(WHO[root]);
            CHECK_EQ(c_open("a.part", UNFINISHED, 0666), 3);
            CHECK_EQ(c_close(3), 0);
            switch (what) {                     // somebody else's step
            case 0:                             // another file, another directory under the name
                CHECK_EQ(fs_remove(&FS_ROOT, "/pub/a.part"), FS_OK);
                CHECK_EQ(fs_mem_put("/pub/a.part", "theirs", 6), FS_OK);
                break;
            case 1:
                CHECK_EQ(fs_remove(&FS_ROOT, "/pub/a.part"), FS_OK);
                CHECK_EQ(fs_mkdir(&FS_ROOT, "/pub/a.part"), FS_OK);
                break;
            case 2:                             // moved: what is under the name now stays, and so does the file
                CHECK_EQ(fs_rename(&FS_ROOT, "/pub/a.part", "/pub/moved", 0), FS_OK);
                CHECK_EQ(fs_mem_put("/pub/a.part", "theirs", 6), FS_OK);
                break;
            case 3:                             // moved and back
                CHECK_EQ(fs_rename(&FS_ROOT, "/pub/a.part", "/pub/moved", 0), FS_OK);
                CHECK_EQ(fs_rename(&FS_ROOT, "/pub/moved", "/pub/a.part", 0), FS_OK);
                break;
            case 4:                             // a copy of the card: the same path and identity
                fs_mem_card_change(true);
                break;
            case 5:
                CHECK_EQ(fs_remove(&FS_ROOT, "/pub/a.part"), FS_OK);
                break;
            }
            bool mine = what == 3 || what == 6;
            if (what < 6) {
                CHECK_EQ(on_path(SOS_CALL_KEEP, "a.part", 0, 0), mine ? 0 : what == 5 ? -SOS_ENOENT : -SOS_ESTALE);
                if (!mine) {
                    CHECK(on_path(SOS_CALL_KEEP, "a.part", 1, 0) < 0);
                    CHECK(two(SOS_CALL_RENAME_AS, "a.part", "b", SOS_RENAME_MINE) < 0);
                }
            }
            n_told = 0;
            ends();
            CHECK_EQ(is_there("/pub/a.part"), what != 5 && what != 6);
            CHECK(!is_there("/pub/b") && is_there("/pub/moved") == (what == 2));
            CHECK_EQ(n_told, what == 6);        // the removal is told, as any change
            CHECK(!stayed[0]);
        }
    }
}

TEST(marks_and_their_number) {
    setup_pub(&ALICE);
    static const uint32_t BAD[] = { SOS_O_RDONLY | SOS_O_UNFINISHED, SOS_O_WRONLY | SOS_O_CREAT | SOS_O_UNFINISHED,
                                    SOS_O_WRONLY | SOS_O_UNFINISHED | SOS_O_EXCL };
    for (size_t i = 0; i < 3; i++)
        CHECK_EQ(c_open("a", BAD[i], 0644), -SOS_EINVAL);
    CHECK_EQ(fs_mem_put("/pub/old", "x", 1), FS_OK);
    CHECK_EQ(c_open("old", UNFINISHED, 0644), -SOS_EEXIST);
    for (int i = 0; i < 4; i++) {
        char name[] = { (char)('a' + i), 0 };
        CHECK_EQ(c_open(name, UNFINISHED, 0644), 3);
        CHECK_EQ(c_close(3), 0);
    }
    CHECK_EQ(c_open("e", UNFINISHED, 0644), -SOS_ENFILE);
    CHECK(!is_there("/pub/e"));
    CHECK_EQ(on_path(SOS_CALL_UNLINK, "a", 0, 0), 0);               // its own removal frees one
    CHECK_EQ(c_open("e", UNFINISHED, 0644), 3);
    CHECK_EQ(c_close(3), 0);
    CHECK_EQ(two(SOS_CALL_RENAME, "old", "b", 0), 0);               // and so does a file that replaced it
    CHECK_EQ(c_open("f", UNFINISHED, 0644), 3);
    CHECK_EQ(c_open("g", UNFINISHED, 0644), -SOS_ENFILE);
    CHECK_EQ(on_path(SOS_CALL_KEEP, "old", 0, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_KEEP, "b", 1, 0), -SOS_ESTALE);
    CHECK_EQ(on_path(SOS_CALL_KEEP, "c", 2, 0), -SOS_EINVAL);
    CHECK_EQ(on_path(SOS_CALL_KEEP, "f", 1, 0), -SOS_EBUSY);        // open: the mark stays
    fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_IO);
    ends();
    fs_mem_fail(FS_MEM_REMOVE, 0, FS_OK);
    CHECK(stayed[0] && stayed_why == FS_IO);                         // one try each, and it says which
    CHECK(is_there("/pub/b") && is_there("/pub/c"));
    setup_pub(&ALICE);
    CHECK_EQ(c_open("f", UNFINISHED, 0644), 3);
    CHECK_EQ(on_path(SOS_CALL_KEEP, "f", 1, 0), -SOS_EBUSY);
    ends();
    CHECK(!is_there("/pub/f"));
    // A script's files have no room for marks.
    setup_pub(&ALICE);
    c.mark_paths = NULL;
    CHECK_EQ(c_open("a", UNFINISHED, 0644), -SOS_EINVAL);
    // No identity: no file.
    setup_pub(&ALICE);
    CHECK_EQ(c_open("sub/a", UNFINISHED, 0644), -SOS_ENOENT);
    CHECK_EQ(ends(), 0);
}

// Two programs and one name: the second gets none, and its end leaves the first one's alone.
TEST(two_programs_mark_one_name) {
    static openfiles_t other;
    static openfiles_paths_t other_paths;
    static openfiles_mark_path_t other_marks[OPENFILES_MARKS];
    setup_pub(&ALICE);
    CHECK(openfiles_begin(&other, &other_paths, &BOB, "/pub"));
    other.mark_paths = other_marks;
    CHECK_EQ(c_open("a", UNFINISHED, 0644), 3);
    memcpy(data, "a", 1);
    openfiles_req_t req = { SOS_CALL_OPEN, { UNFINISHED, 0644 }, 1 };
    CHECK(openfiles_serve(&other, &req, data, &ans));
    CHECK_EQ(ans.value, -SOS_EEXIST);
    CHECK_EQ(c_close(3), 0);
    fs_err_t err;
    CHECK(!openfiles_close_one(&other, &err));
    CHECK(is_there("/pub/a"));
    ends();
    CHECK(!is_there("/pub/a"));
}

TEST(a_rename_that_takes_care) {
    setup_pub(&ALICE);
    CHECK_EQ(fs_mem_put("/pub/a", "a", 1), FS_OK);
    CHECK_EQ(fs_mem_put("/pub/b", "b", 1), FS_OK);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "a", "b", SOS_RENAME_NEW), -SOS_EEXIST);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "a", "c", SOS_RENAME_MINE), -SOS_ESTALE);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "a", "c", 1), -SOS_EINVAL);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "a", "c", 0x40000), -SOS_EINVAL);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "a", "c", SOS_RENAME_NEW), 0);
    CHECK(is_there("/pub/c") && !is_there("/pub/a"));
    CHECK_EQ(c_open("a.part", UNFINISHED, 0644), 3);
    CHECK_EQ(c_close(3), 0);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "a.part", "b", SOS_RENAME_MINE), 0);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "b", "a", SOS_RENAME_MINE), -SOS_ESTALE);      // done: no mark
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "c", "b", 0), 0);
}

static int32_t perm_of(const char *from, const char *to, const char *name, uint32_t flags) {
    char both[300];
    snprintf(both, sizeof both, "%s%s", to, name);
    return two(SOS_CALL_RENAME_AS, from, both, flags | SOS_RENAME_PERM(strlen(name)));
}
static void who_has(const char *path, unsigned uid, unsigned gid, unsigned mode) {
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, path, &st), FS_OK);
    CHECK_EQ(st.uid, uid);
    CHECK_EQ(st.gid, gid);
    CHECK_EQ(st.mode & 07777u, mode);
}
// A new file and the one it is to be like: somebody's, of this mode.
static void pair(const fs_cred_t *who, const fs_cred_t *whose, unsigned mode) {
    setup_pub(who);
    CHECK_EQ(fs_mem_put("/pub/old", "old", 3), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/pub/old", whose->uid, whose->gid), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/pub/old", mode), FS_OK);
    CHECK_EQ(c_open("new", UNFINISHED, 0600), 3);
    CHECK_EQ(c_close(3), 0);
}

TEST(a_rename_that_takes_the_permissions_of_a_file) {
    // Root's file becomes its owner's, with no more bits than 0777.
    pair(&FS_ROOT, &BOB, 04640);
    CHECK_EQ(perm_of("new", "old", "old", SOS_RENAME_MINE), 0);
    who_has("/pub/old", BOB.uid, BOB.gid, 0640);
    CHECK(!is_there("/pub/new"));
    // Whatever mode the program made it with, wider or narrower: also a private one is taken.
    static const unsigned MODES[] = { 0600, 0640, 0400, 0666, 0200 };
    for (int root = 0; root < 2; root++)
        for (size_t old = 0; old < 5; old++)
            for (size_t new = 0; new < 5; new++) {
                const fs_cred_t *whose = root ? &BOB : &ALICE;
                pair(root ? &FS_ROOT : &ALICE, whose, MODES[old]);
                CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/pub/new", MODES[new]), FS_OK);
                CHECK_EQ(perm_of("new", "old", "old", 0), 0);
                who_has("/pub/old", whose->uid, whose->gid, MODES[old]);
            }
    // By way of a second name that is new (an editor's save).
    pair(&FS_ROOT, &BOB, 0600);
    CHECK_EQ(perm_of("new", "old.edit", "old", SOS_RENAME_NEW), 0);
    who_has("/pub/old.edit", BOB.uid, BOB.gid, 0600);
    CHECK_EQ(two(SOS_CALL_RENAME, "old.edit", "old", 0), 0);
    who_has("/pub/old", BOB.uid, BOB.gid, 0600);
    // A user's stays the user's.
    pair(&ALICE, &ALICE, 0600);
    CHECK_EQ(perm_of("new", "old", "old", 0), 0);
    who_has("/pub/old", ALICE.uid, ALICE.gid, 0600);
    pair(&ALICE, &BOB, 0777);
    CHECK_EQ(perm_of("new", "mine", "old", 0), 0);
    who_has("/pub/mine", ALICE.uid, ALICE.gid, 0777);
    who_has("/pub/old", BOB.uid, BOB.gid, 0777);
    // Somebody else's file takes nothing from a user.
    pair(&ALICE, &BOB, 0666);
    CHECK_EQ(fs_mem_put("/pub/mine", "m", 1), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/pub/mine", ALICE.uid, ALICE.gid), FS_OK);
    CHECK(perm_of("old", "x", "mine", 0) < 0);
    who_has("/pub/old", BOB.uid, BOB.gid, 0666);
    // Nothing to take from, or nothing that has it: nothing changes.
    static const struct { const char *name; int32_t want; } BAD[] = {
        { "none", -SOS_ENOENT }, { "dir", -SOS_EISDIR }, { ".", -SOS_EINVAL }, { "..", -SOS_EINVAL }, { "/old", -SOS_EINVAL },
        { "../pub/old", -SOS_EINVAL }, { "old/", -SOS_EINVAL }, { "dir/x", -SOS_EINVAL },
    };
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        pair(&FS_ROOT, &BOB, 0644);
        CHECK_EQ(fs_mkdir(&FS_ROOT, "/pub/dir"), FS_OK);
        CHECK_EQ(perm_of("new", "old", BAD[i].name, SOS_RENAME_MINE), BAD[i].want);
        who_has("/pub/new", 0, 0, 0600);
        who_has("/pub/old", BOB.uid, BOB.gid, 0644);
        ends();
        CHECK(!is_there("/pub/new"));           // the mark is still on
    }
    pair(&FS_ROOT, &BOB, 0644);
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "new", "old\0x", SOS_RENAME_PERM(255)), -SOS_EINVAL);   // more than there is
    memcpy(data, "newolda\0b", 9);
    CHECK_EQ(serve(SOS_CALL_RENAME_AS, 3, SOS_RENAME_PERM(3), 0, 0, 9), -SOS_EINVAL);
    CHECK_EQ(fs_mkdir(&FS_ROOT, "/pub/dir"), FS_OK);
    CHECK_EQ(perm_of("dir", "dir2", "old", 0), -SOS_EISDIR);
    who_has("/pub/old", BOB.uid, BOB.gid, 0644);
    // A failure on the way leaves the old one.
    static const struct { fs_mem_op_t op; unsigned times; } AT[] = {
        { FS_MEM_STAT, 4 }, { FS_MEM_SET_OWNER, 1 }, { FS_MEM_SET_MODE, 1 }, { FS_MEM_RENAME, 1 },
    };
    for (size_t i = 0; i < sizeof AT / sizeof *AT; i++)
        for (unsigned k = 1; k <= AT[i].times; k++) {
            pair(&FS_ROOT, &BOB, 0644);
            fs_mem_fail(AT[i].op, k, FS_IO);
            CHECK_EQ(perm_of("new", "old", "old", SOS_RENAME_MINE), -SOS_EIO);
            fs_mem_fail(AT[i].op, 0, FS_OK);
            CHECK(is_there("/pub/new"));
            CHECK_EQ(c_open("old", SOS_O_RDONLY, 0), 3);
            CHECK_EQ(c_read(3, 10), 3);
            CHECK_EQ(c_close(3), 0);
            ends();
            CHECK(!is_there("/pub/new"));
        }
}

// The stat of what MKDIR_STAT made, and SETATTR_IF by it.
static sos_stat_t made(const char *path, uint32_t mode) {
    sos_stat_t st = { 0 };
    CHECK_EQ(on_path(SOS_CALL_MKDIR_STAT, path, mode, sizeof st), sizeof st);
    CHECK_EQ(ans.len, sizeof st);
    memcpy(&st, data, sizeof st);
    return st;
}
static sos_attr_if_t as_it_was(const sos_stat_t *st) {
    return (sos_attr_if_t){ .ino = st->ino, .gen = st->gen, .card = st->card, .mode = SOS_MODE_KEEP, .nsec = SOS_UTIME_OMIT };
}
static int32_t set_if(const char *path, const sos_attr_if_t *a) {
    size_t n = strlen(path);
    memcpy(data, path, n);
    memcpy(data + n, a, sizeof *a);
    return serve(SOS_CALL_SETATTR_IF, (uint32_t)n, 0, 0, 0, (uint32_t)(n + sizeof *a));
}

TEST(a_directory_is_finished_only_if_it_is_still_that_one) {
    static const fs_cred_t *const WHO[] = { &ALICE, &FS_ROOT };
    for (int root = 0; root < 2; root++) {
        for (int what = 0; what < 7; what++) {
            setup_pub(WHO[root]);
            sos_stat_t st = made("d", 0700);
            CHECK(st.card && (st.mode & 07777u) == 0700 && (st.mode & ~07777u) == SOS_S_IFDIR);
            sos_attr_if_t a = as_it_was(&st);
            a.mode = 0755;
            a.sec = 1000;
            a.nsec = 0;
            switch (what) {
            case 0:
                CHECK_EQ(fs_rename(&FS_ROOT, "/pub/d", "/pub/away", 0), FS_OK);
                CHECK_EQ(fs_mkdir_flags(&BOB, "/pub/d", FS_O_PRIVATE), FS_OK);
                break;
            case 1:
                CHECK_EQ(fs_remove(&FS_ROOT, "/pub/d"), FS_OK);
                CHECK_EQ(fs_mem_put("/pub/d", "x", 1), FS_OK);
                CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/pub/d", 0600), FS_OK);
                break;
            case 2:
                CHECK_EQ(fs_rename(&FS_ROOT, "/pub/d", "/pub/away", 0), FS_OK);
                break;
            case 3:
                fs_mem_card_change(true);
                break;
            case 4:
                CHECK_EQ(fs_rename(&FS_ROOT, "/pub/d", "/pub/away", 0), FS_OK);
                CHECK_EQ(fs_rename(&FS_ROOT, "/pub/away", "/pub/d", 0), FS_OK);
                break;
            case 5:                             // another owner: the layer's rights
                CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/pub/d", 1001, 1001), FS_OK);
                break;
            }
            n_told = 0;
            int32_t want = what == 2 ? -SOS_ENOENT : what < 4 ? -SOS_ESTALE : what == 5 && !root ? -SOS_EACCES : 0;
            CHECK_EQ(set_if("d", &a), want);
            if (what != 2)
                CHECK_EQ(mode_of("/pub/d") == 0755, want == 0);
            if (what != 2)
                CHECK_EQ(date_of("/pub/d") == 1000, want == 0);
            CHECK_EQ(n_told, want == 0 || want == -SOS_EACCES);
        }
    }
}

static int32_t unlink_if(const char *path, sos_file_is_t is) {
    size_t n = strlen(path);
    memcpy(data, path, n);
    memcpy(data + n, &is, sizeof is);
    return serve(SOS_CALL_UNLINK_IF, (uint32_t)n, 0, 0, 0, (uint32_t)(n + sizeof is));
}

TEST(a_file_goes_only_if_it_is_still_that_one) {
    for (int what = 0; what < 9; what++) {
        setup_pub(&ALICE);
        CHECK_EQ(c_open("f", SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL, 0600), 3);
        sos_stat_t st = { 0 };
        CHECK_EQ(serve(SOS_CALL_FSTAT, 3, sizeof st, 0, 0, 0), sizeof st);
        memcpy(&st, data, sizeof st);
        sos_file_is_t is = { st.ino, st.gen, st.card };
        if (what != 6)
            CHECK_EQ(c_close(3), 0);
        int32_t want = 0;
        switch (what) {
        case 1:                                 // another's file in its place
            CHECK_EQ(fs_rename(&FS_ROOT, "/pub/f", "/pub/away", 0), FS_OK);
            CHECK_EQ(fs_mem_put("/pub/f", "theirs", 6), FS_OK);
            want = -SOS_ESTALE;
            break;
        case 2:
            CHECK_EQ(fs_rename(&FS_ROOT, "/pub/f", "/pub/away", 0), FS_OK);
            want = -SOS_ENOENT;
            break;
        case 3:
            fs_mem_card_change(true);
            want = -SOS_ESTALE;
            break;
        case 4:
            is.card = 0;
            want = -SOS_EINVAL;
            break;
        case 5:
            is.gen++;
            want = -SOS_ESTALE;
            break;
        case 6:                                 // open: as UNLINK
            want = -SOS_EBUSY;
            break;
        case 7:                                 // no more rights than UNLINK has
            CHECK_EQ(fs_set_mode(&FS_ROOT, "/pub", 0755), FS_OK);
            want = -SOS_EACCES;
            break;
        case 8:                                 // "f/" is no file
            want = -SOS_ENOTDIR;
            break;
        }
        n_told = 0;
        CHECK_EQ(unlink_if(what == 8 ? "f/" : "f", is), want);
        CHECK_EQ(n_told, want == 0 || want == -SOS_EBUSY || want == -SOS_EACCES);
        CHECK_EQ(is_there("/pub/f"), want != 0 && what != 2);
        ends();
    }
    setup_pub(&ALICE);
    sos_stat_t st = made("d", 0700);            // nor a directory
    sos_file_is_t is = { st.ino, st.gen, st.card };
    CHECK_EQ(unlink_if("d", is), -SOS_EISDIR);
    CHECK(is_there("/pub/d"));
    CHECK_EQ(serve(SOS_CALL_UNLINK_IF, 2, 0, 0, 0, 1), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_UNLINK_IF, 0xFFFFFFF0u, 0, 0, 0, 12), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_UNLINK_IF, 1, 0, 0, 0, sizeof is), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_UNLINK_IF, 1, 0, 0, 0, sizeof is + 2), -SOS_EINVAL);
    CHECK_EQ(unlink_if("", is), -SOS_ENOENT);
}

// ... and, asked for it, if nobody has written to it since.
TEST(a_file_goes_only_if_it_is_as_it_was_read) {
    for (int what = 0; what < 7; what++) {
        setup_pub(&ALICE);
        CHECK_EQ(c_open("f", SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL, 0600), 3);
        CHECK_EQ(c_close(3), 0);
        CHECK_EQ(fs_mem_put("/pub/f", "text", 4), FS_OK);
        fs_time_t was = { 1700000000, 5 };
        CHECK_EQ(fs_set_times(&FS_SYSTEM, "/pub/f", was), FS_OK);
        sos_stat_t st = { 0 };
        CHECK_EQ(c_open("f", SOS_O_RDONLY, 0), 3);
        CHECK_EQ(serve(SOS_CALL_FSTAT, 3, sizeof st, 0, 0, 0), sizeof st);
        memcpy(&st, data, sizeof st);
        CHECK_EQ(c_close(3), 0);
        sos_file_same_t is = { st.ino, st.gen, st.card, st.mtime_nsec, st.mtime, st.size };
        int32_t want = -SOS_ESTALE;
        switch (what) {
        case 0: want = 0; break;
        case 1:                                 // longer, and the date put back
            CHECK_EQ(fs_mem_put("/pub/f", "text and more", 13), FS_OK);
            CHECK_EQ(fs_set_times(&FS_SYSTEM, "/pub/f", was), FS_OK);
            break;
        case 2: was.nsec++; CHECK_EQ(fs_set_times(&FS_SYSTEM, "/pub/f", was), FS_OK); break;     // another text as long
        case 3: was.sec++; CHECK_EQ(fs_set_times(&FS_SYSTEM, "/pub/f", was), FS_OK); break;
        case 4: is.card++; break;
        case 5: is.gen++; break;
        case 6: is.card = 0; want = -SOS_EINVAL; break;
        }
        memcpy(data, "f", 1);
        memcpy(data + 1, &is, sizeof is);
        CHECK_EQ(serve(SOS_CALL_UNLINK_IF, 1, 0, 0, 0, 1 + sizeof is), want);
        CHECK_EQ(is_there("/pub/f"), want != 0);
        for (uint32_t n = 0; n < 40; n++)
            if (n != sizeof(sos_file_is_t) && n != sizeof is)
                CHECK_EQ(serve(SOS_CALL_UNLINK_IF, 1, 0, 0, 0, 1 + n), -SOS_EINVAL);
        ends();
    }
}

// What the built-in gzip gives its output: fs_take_perm(). Private until then, and by the open file, whatever its name leads to.
TEST(a_file_takes_the_mode_and_owner_of_an_open_one) {
    static const struct { const fs_cred_t *who; unsigned mode; uint16_t uid, gid; unsigned want, same; } S[] = {
        { &FS_ROOT, 0666, 1001, 1002, 0644, 0666 }, { &FS_ROOT, 0640, 0, 0, 0640, 0640 }, { &FS_ROOT, 0600, 1001, 1001, 0600, 0600 }, { &FS_ROOT, 0777, 0, 1002, 0755, 0777 },
        { &ALICE, 0664, 1001, 1002, 0644, 0664 }, { &ALICE, 0654, 1001, 1002, 0644, 0654 },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        setup_pub(S[i].who);
        CHECK_EQ(fs_mem_put("/pub/in", "in", 2), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/pub/in", S[i].uid, S[i].gid), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/pub/in", S[i].mode), FS_OK);
        int32_t out = c_open("new", UNFINISHED, 0666);              // wider than private at first
        int32_t in = c_open("in", SOS_O_RDONLY, 0);
        CHECK(out == 3 && in == 4);
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", (uint32_t)in, 0), -SOS_EBUSY);        // still written
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", (uint32_t)out, 0), -SOS_EBUSY);
        CHECK_EQ(c_close(out), 0);
        // Somebody puts another file at the input's name.
        CHECK_EQ(fs_rename(&FS_ROOT, "/pub/in", "/pub/away", 0), FS_OK);
        CHECK_EQ(fs_mem_put("/pub/in", "theirs", 6), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/pub/in", BOB.uid, BOB.gid), FS_OK);
        n_told = 0;
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", (uint32_t)in, 0), 0);
        CHECK_EQ(n_told, 1);
        bool root = S[i].who == &FS_ROOT;
        who_has("/pub/new", root ? S[i].uid : S[i].who->uid, root ? S[i].gid : S[i].who->gid, S[i].want);
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", (uint32_t)in, 2), -SOS_EINVAL);
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", (uint32_t)in, SOS_PERM_SAME), 0);
        who_has("/pub/new", root ? S[i].uid : S[i].who->uid, root ? S[i].gid : S[i].who->gid, S[i].same);
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", 9, 0), -SOS_EBADF);
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "nothing", (uint32_t)in, 0), -SOS_ENOENT);
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "away", (uint32_t)in, 0), -SOS_ESTALE);      // not one it is making
        who_has("/pub/away", S[i].uid, S[i].gid, S[i].mode);
        ends();
        CHECK(!is_there("/pub/new"));           // still unfinished
    }
    // Somebody else's input of any mode: a user's file stays the user's, root's goes with the input. What isn't a plain file is never open
    // as one. An input on the card that was in before: nothing is changed on this one; an output there: it isn't this one's.
    setup_pub(&ALICE);
    CHECK_EQ(c_close(c_open("new", UNFINISHED, 0600)), 0);
    CHECK_EQ(c_open("/pub", SOS_O_RDONLY, 0), -SOS_EISDIR);
    int32_t dir = on_path(SOS_CALL_OPENDIR, "/pub", 0, 0);
    CHECK(dir >= 0);
    CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", (uint32_t)dir, 0), -SOS_EBADF);
    for (uint32_t std = 0; std < 3; std++)
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", std, 0), -SOS_EBADF);
    who_has("/pub/new", ALICE.uid, ALICE.gid, 0600);
    ends();
    setup_pub(&FS_ROOT);
    CHECK_EQ(fs_mem_put("/pub/in", "in", 2), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/pub/in", BOB.uid, BOB.gid), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/pub/in", 0644), FS_OK);
    int32_t before = c_open("in", SOS_O_RDONLY, 0);
    CHECK_EQ(c_close(c_open("old", UNFINISHED, 0600)), 0);
    fs_mem_card_change(true);
    CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "old", (uint32_t)before, 0), -SOS_ESTALE);
    CHECK_EQ(c_close(c_open("new", UNFINISHED, 0600)), 0);
    CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", (uint32_t)before, 0), -SOS_EIO);
    who_has("/pub/new", 0, 0, 0600);
    ends();
    // A failure on the way leaves it private.
    for (int what = 0; what < 2; what++) {
        setup_pub(&FS_ROOT);
        CHECK_EQ(fs_mem_put("/pub/in", "in", 2), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/pub/in", 1001, 1001), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/pub/in", 0644), FS_OK);
        CHECK_EQ(c_close(c_open("new", UNFINISHED, 0600)), 0);
        CHECK_EQ(c_open("in", SOS_O_RDONLY, 0), 3);
        fs_mem_fail(what ? FS_MEM_SET_MODE : FS_MEM_SET_OWNER, 1, FS_IO);
        CHECK_EQ(on_path(SOS_CALL_TAKE_PERM, "new", 3, 0), -SOS_EIO);
        fs_mem_fail(FS_MEM_SET_MODE, 0, FS_OK);
        fs_mem_fail(FS_MEM_SET_OWNER, 0, FS_OK);
        CHECK_EQ(mode_of("/pub/new"), 0600);
        ends();
    }
}

TEST(a_mode_that_only_loses_bits) {
    setup_pub(&ALICE);
    sos_stat_t st = made("d", 0755);
    sos_attr_if_t a = as_it_was(&st);
    a.flags = SOS_ATTR_NARROW;
    CHECK_EQ(set_if("d", &a), -SOS_EINVAL);             // with no mode
    a.mode = 0770;
    CHECK_EQ(set_if("d", &a), 0);
    CHECK_EQ(mode_of("/pub/d"), 0750);
    CHECK_EQ(fs_set_mode(&ALICE, "/pub/d", 0700), FS_OK);          // taken meanwhile: not given back
    a.mode = 0755;
    CHECK_EQ(set_if("d", &a), 0);
    CHECK_EQ(mode_of("/pub/d"), 0700);
    // Root changes no directory of another's this way.
    CHECK(openfiles_begin(&c, &paths, &FS_ROOT, "/pub"));
    a.mode = 0500;
    CHECK_EQ(set_if("d", &a), -SOS_EACCES);
    CHECK_EQ(mode_of("/pub/d"), 0700);
    a.flags = 0;
    CHECK_EQ(set_if("d", &a), 0);
    CHECK_EQ(mode_of("/pub/d"), 0500);
}

TEST(hostile_looks_and_changes) {
    setup_pub(&ALICE);
    sos_stat_t st = made("d", 0755);
    const sos_attr_if_t good = as_it_was(&st);
    sos_attr_if_t a = good;
    a.card = 0;
    CHECK_EQ(set_if("d", &a), -SOS_EINVAL);
    a = good;
    a.flags = 2;
    CHECK_EQ(set_if("d", &a), -SOS_EINVAL);
    a = good;
    a.mode = 010000;                                    // refused before the date is set
    a.sec = 1000;
    a.nsec = 0;
    CHECK_EQ(set_if("d", &a), -SOS_EINVAL);
    CHECK(date_of("/pub/d") != 1000);
    a = good;
    a.nsec = 1000000000;
    CHECK_EQ(set_if("d", &a), -SOS_EINVAL);
    CHECK_EQ(set_if("d", &good), 0);                    // nothing to change
    CHECK_EQ(set_if("", &good), -SOS_ENOENT);
    CHECK_EQ(serve(SOS_CALL_SETATTR_IF, 2, 0, 0, 0, 1), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_SETATTR_IF, 0xFFFFFFF0u, 0, 0, 0, 12), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_SETATTR_IF, 1, 0, 0, 0, sizeof a), -SOS_EINVAL);
    CHECK_EQ(serve(SOS_CALL_SETATTR_IF, 1, 0, 0, 0, sizeof a + 2), -SOS_EINVAL);
    CHECK_EQ(on_path(SOS_CALL_MKDIR_STAT, "e", 0755, SOS_STAT_V1 - 1), -SOS_EINVAL);
    CHECK(!is_there("/pub/e"));
    CHECK_EQ(on_path(SOS_CALL_MKDIR_STAT, "e", 0755, SOS_STAT_V1), SOS_STAT_V1);
    CHECK_EQ(on_path(SOS_CALL_MKDIR_STAT, "e", 0755, sizeof st), -SOS_EEXIST);
    CHECK_EQ(on_path(SOS_CALL_MKDIR_STAT, "/etc/e", 0755, sizeof st), -SOS_EACCES);
    fs_mem_fail(FS_MEM_STAT, 1, FS_IO);                 // it can't say which it made: it makes none
    CHECK_EQ(on_path(SOS_CALL_MKDIR_STAT, "g", 0700, sizeof st), -SOS_EIO);
    CHECK(!is_there("/pub/g"));
    CHECK_EQ(on_path(SOS_CALL_KEEP, "nothing", 0, 0), -SOS_ENOENT);
    CHECK_EQ(on_path(SOS_CALL_KEEP, "", 0, 0), -SOS_ENOENT);
}

TEST(a_directory_that_somebody_works_in) {
    setup_pub(&ALICE);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "d", 0755, 0), 0);
    CHECK_EQ(on_path(SOS_CALL_MKDIR, "d/e", 0755, 0), 0);
    busy_path = "/pub/d/e";
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "d/e", 0, 0), -SOS_EBUSY);
    CHECK_EQ(two(SOS_CALL_RENAME, "d", "f", 0), -SOS_EBUSY);        // above it
    CHECK_EQ(two(SOS_CALL_RENAME_AS, "d/e", "f", SOS_RENAME_NEW), -SOS_EBUSY);
    CHECK_EQ(c_open("d/e/a", SOS_O_WRONLY | SOS_O_CREAT, 0644), 3);
    CHECK_EQ(c_close(3), 0);
    CHECK_EQ(two(SOS_CALL_RENAME, "d/e/a", "a", 0), 0);             // files in it aren't held
    busy_path = NULL;
    CHECK_EQ(two(SOS_CALL_RENAME, "d", "f", 0), 0);
    CHECK_EQ(on_path(SOS_CALL_RMDIR, "f/e", 0, 0), 0);
}

// 511 bytes, as written and as made absolute.
TEST(long_paths) {
    setup_pub(&ALICE);
    char p[600];
    size_t n = 0;
    while (n + 101 < 400) {                     // /pub/xxx.../xxx...
        n += (size_t)sprintf(p + n, "%s%0100d", n ? "/" : "", 0);
        CHECK_EQ(on_path(SOS_CALL_MKDIR, p, 0755, 0), 0);
    }
    static const size_t LEN[] = { 255, 256, 511 - 5, 512 - 5 };     // "/pub/" comes before
    for (int i = 0; i < 4; i++) {
        size_t at = n > LEN[i] - 2 ? 202 : n;
        char q[600];
        memcpy(q, p, at);
        q[at] = '/';
        memset(q + at + 1, 'f', LEN[i] - at - 1);
        q[LEN[i]] = 0;
        int32_t fd = c_open(q, UNFINISHED, 0644);
        CHECK_EQ(fd, i < 3 ? 3 : -SOS_ENAMETOOLONG);
        if (fd < 0)
            continue;
        CHECK_EQ(c_close(fd), 0);
        char r[600];
        strcpy(r, q);
        r[LEN[i] - 1] = 'g';
        CHECK_EQ(two(SOS_CALL_RENAME, q, r, 0), 0);
        CHECK_EQ(on_path(SOS_CALL_UNLINK, r, 0, 0), 0);
    }
    memset(data, 'a', sizeof data);
    for (int i = 0; i < 511; i += 2)
        data[i] = '.', data[i + 1] = '/';
    CHECK_EQ(serve(SOS_CALL_STAT, sizeof(sos_stat_t), 0, 0, 0, 510), sizeof(sos_stat_t));       // "./././"
    CHECK_EQ(serve(SOS_CALL_STAT, sizeof(sos_stat_t), 0, 0, 0, 512), -SOS_ENAMETOOLONG);
}

TEST_MAIN(
    RUN(write_and_read_back);
    RUN(an_unfinished_file_goes_at_the_end);
    RUN(only_what_it_made_goes);
    RUN(marks_and_their_number);
    RUN(two_programs_mark_one_name);
    RUN(a_rename_that_takes_care);
    RUN(a_rename_that_takes_the_permissions_of_a_file);
    RUN(a_directory_is_finished_only_if_it_is_still_that_one);
    RUN(a_file_goes_only_if_it_is_still_that_one);
    RUN(a_file_goes_only_if_it_is_as_it_was_read);
    RUN(a_file_takes_the_mode_and_owner_of_an_open_one);
    RUN(a_mode_that_only_loses_bits);
    RUN(hostile_looks_and_changes);
    RUN(a_directory_that_somebody_works_in);
    RUN(long_paths);
    RUN(open_flags);
    RUN(modes);
    RUN(endings);
    RUN(a_failed_mode_leaves_nothing);
    RUN(positions);
    RUN(append_writes_at_the_end);
    RUN(gaps);
    RUN(a_full_card);
    RUN(rename_while_open);
    RUN(names);
    RUN(stat_and_fstat);
    RUN(dates_and_modes);
    RUN(rights);
    RUN(what_is_to_be_changed_is_told);
    RUN(numbers);
    RUN(directories);
    RUN(hostile_requests);
    RUN(a_long_path_from_a_deep_directory);
    RUN(another_card);
    RUN(a_reader_that_lost_its_file);
    RUN(everything_is_closed_at_the_end);
    RUN(the_log_is_roots);
    RUN(holds_while_open);
    RUN(which_error_it_was);
    RUN(rights_as_they_are_now);
    RUN(synced_to_the_card);
    RUN(every_error_has_a_number);
)
