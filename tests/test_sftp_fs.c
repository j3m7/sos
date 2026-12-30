// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/ssh/sftp_fs.c, the SFTP server's file functions, with the real
// src/files/files.c behind them: when an upload's file is synced (files_sync_if_due(), #224),
// and that reads and errors behave as before. The card is the file layer's backend in memory
// (src/fs/fs_mem.c, an ext4 card as SOS's ext4 backend shows it): its
// counts say how often the layer synced, its failures stand in for the card's, and the clock
// moves only when a test moves it.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include "pico/stdlib.h"

#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssh/error.h>              // WS_PERMISSIONS
#include "fs_own.h"
#include "longtree.h"
#include "test.h"

// --- what files.c needs besides the layer ----------------------------------------------------

static uint64_t now;            // the clock (µs); tests move it

uint64_t time_us_64(void) {
    return now;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
int shell_write_space(shell_t *sh) { (void)sh; return 1024; }
void shell_job_ready(shell_t *sh) { (void)sh; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }

// --- the card --------------------------------------------------------------------------------

static char got[256];           // card_get()'s copy of a file's contents

// A file's size on the card, its contents (up to 256 bytes) in got; -1 when there's no file.
static long card_get(const char *path) {
    size_t n;
    return fs_mem_get(path, got, sizeof(got), &n) == FS_OK ? (long)n : -1;
}

// Is there a file or a directory at path?
static bool card_has(const char *path) {
    size_t n;
    fs_err_t err = fs_mem_get(path, got, sizeof(got), &n);
    return err == FS_OK || err == FS_ISDIR;
}

// A file's modification time on the card (Unix seconds, 0 for none), or -1.
static int64_t card_mtime(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK ? st.mtime.sec : -1;
}

// The calls that change the card, made since setup() (opens for writing among them).
static unsigned card_changes(void) {
    static const fs_mem_op_t ops[] = {
        FS_MEM_WRITE, FS_MEM_TRUNCATE, FS_MEM_SYNC, FS_MEM_MKDIR, FS_MEM_REMOVE, FS_MEM_RENAME,
        FS_MEM_SET_TIMES, FS_MEM_SET_MODE, FS_MEM_SET_OWNER, FS_MEM_FORMAT,
    };
    unsigned n = fs_mem_write_opens();
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
        n += fs_mem_calls(ops[i]);
    return n;
}

// The syncs the layer asked of the card since setup().
static int syncs(void) {
    return (int)fs_mem_calls(FS_MEM_SYNC);
}

static int writes(void) {
    return (int)fs_mem_calls(FS_MEM_WRITE);
}

// --- helpers -------------------------------------------------------------------------------------

#define SECOND 1000000u

static void setup(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    now = 5 * SECOND;
    fs_mem_put("/old", "hello", 5);
    // The session without a user is nobody (FS_USER): the file is its own.
    fs_set_owner(&FS_SYSTEM, "/old", FS_UID_NOBODY, FS_UID_NOBODY);
}

#include "shell_pipe_stub.h"

static int put(int fd, const char *s, unsigned int at) {
    const unsigned int ofst[2] = {at, 0};
    return sftp_fs_pwrite(fd, (const unsigned char *)s, (int)strlen(s), ofst);
}

// --- tests ---------------------------------------------------------------------------------------

TEST(an_upload_is_synced_once_a_second_has_passed_and_not_before) {
    setup();
    int fd = sftp_fs_open("/up", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK(fd >= 0);
    now += SECOND - 1;
    CHECK_EQ(put(fd, "abc", 0), 3);
    CHECK_EQ(syncs(), 0);                    // not yet a second since the open
    now += 1;
    CHECK_EQ(put(fd, "def", 3), 3);
    CHECK_EQ(syncs(), 1);                    // a second since the open
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(syncs(), 1);                    // close writes the entry itself (f_close())
    CHECK_EQ(card_get("/up"), 6);
    CHECK(files_busy() == false);
}

// An idle handle on a card since pulled and put back no longer holds the files layer (#446): `sd
// format`, `sd check` and `sd unmount` work; its late close doesn't release a newer holder.
TEST(a_handle_from_an_older_card_no_longer_holds) {
    setup();
    int fd = sftp_fs_open("/up", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK(fd >= 0);
    CHECK(files_busy());
    fs_mem_card_change(true);
    CHECK(!files_busy());
    int fd2 = sftp_fs_open("/up2", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK(fd2 >= 0);
    sftp_fs_close(fd);                      // the old card's handle, closed late
    CHECK(files_busy());                    // the new one still holds
    CHECK_EQ(sftp_fs_close(fd2), 0);
    CHECK(!files_busy());
}

// A handle from an older card reads as FatFs's FIL did, by the size it had: at or past it the end
// of the file, short of it a failure, never the end of the file early. The layer's fs_size()
// says 0 for such a handle, so sftp_fs.c keeps the size it last saw, after a write too.
TEST(a_handle_from_an_older_card_fails_a_read_short_of_its_size) {
    setup();
    int fd = sftp_fs_open("/old", SFTP_FS_READ | SFTP_FS_WRITE);
    CHECK(fd >= 0);
    CHECK_EQ(put(fd, "!", 5), 1);                       // 6 bytes now
    fs_mem_card_change(true);
    unsigned char buf[4];
    const unsigned int at0[2] = {0, 0}, at5[2] = {5, 0}, at6[2] = {6, 0};
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at0), -1);
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at5), -1);
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at6), 0);
    CHECK_EQ(put(fd, "x", 0), -1);
    CHECK_EQ(put(fd, "x", 6), -1);
    CHECK_EQ(sftp_fs_ftruncate(fd, 2), -1);
    CHECK_EQ(card_get("/old"), 6);
    sftp_fs_close(fd);
    CHECK(!files_busy());
}

TEST(writes_within_a_second_cause_no_sync) {
    setup();
    int fd = sftp_fs_open("/up", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK(fd >= 0);
    for (unsigned int i = 0; i < 10; i++) {
        now += SECOND / 20;
        CHECK_EQ(put(fd, "x", i), 1);
    }
    CHECK_EQ(syncs(), 0);
    // From the open's second on, once a second: the clock counts from the last sync.
    now += SECOND / 2;
    CHECK_EQ(put(fd, "y", 10), 1);
    CHECK_EQ(syncs(), 1);
    now += SECOND / 2;
    CHECK_EQ(put(fd, "y", 11), 1);
    CHECK_EQ(syncs(), 1);
    now += SECOND / 2;
    CHECK_EQ(put(fd, "y", 12), 1);
    CHECK_EQ(syncs(), 2);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

TEST(each_handle_keeps_its_own_clock) {
    setup();
    int a = sftp_fs_open("/a", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    now += SECOND / 2;
    int b = sftp_fs_open("/b", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK(a >= 0 && b >= 0 && a != b);
    now += SECOND / 2;
    CHECK_EQ(put(a, "a", 0), 1);
    CHECK_EQ(put(b, "b", 0), 1);
    CHECK_EQ(syncs(), 1);                    // only a's second is up
    now += SECOND / 2;
    CHECK_EQ(put(b, "b", 1), 1);
    CHECK_EQ(syncs(), 2);
    CHECK_EQ(sftp_fs_close(a), 0);
    CHECK_EQ(sftp_fs_close(b), 0);
}

TEST(a_handle_reused_after_close_starts_its_clock_at_the_open) {
    setup();
    int fd = sftp_fs_open("/a", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK_EQ(sftp_fs_close(fd), 0);
    now += 10 * SECOND;
    int again = sftp_fs_open("/b", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK_EQ(again, fd);
    CHECK_EQ(put(again, "b", 0), 1);
    CHECK_EQ(syncs(), 0);                    // the old handle's time doesn't carry over
    CHECK_EQ(sftp_fs_close(again), 0);
}

TEST(a_failed_sync_is_reported_as_a_failed_write) {
    setup();
    int fd = sftp_fs_open("/up", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    fs_mem_fail(FS_MEM_SYNC, 1, FS_IO);     // the next sync fails, once
    now += SECOND;
    CHECK_EQ(put(fd, "abc", 0), -1);
    CHECK_EQ(syncs(), 1);
    CHECK_EQ(put(fd, "abc", 0), 3);         // the next try within the second: no sync
    CHECK_EQ(syncs(), 1);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

TEST(a_failed_write_is_reported_and_not_synced) {
    setup();
    int fd = sftp_fs_open("/up", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    fs_mem_fail(FS_MEM_WRITE, 1, FS_IO);
    now += SECOND;
    CHECK_EQ(put(fd, "abc", 0), -1);
    CHECK_EQ(syncs(), 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

TEST(a_read_only_handle_never_syncs) {
    setup();
    int fd = sftp_fs_open("/old", SFTP_FS_READ);
    CHECK(fd >= 0);
    unsigned char buf[16];
    const unsigned int at0[2] = {0, 0}, at1[2] = {1, 0};
    for (int i = 0; i < 3; i++) {
        now += SECOND;
        CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at0), 5);
    }
    CHECK_MEM(buf, "hello", 5);
    CHECK_EQ(sftp_fs_pread(fd, buf, 2, at1), 2);
    CHECK_MEM(buf, "el", 2);
    CHECK_EQ(put(fd, "x", 0), -1);          // the layer refuses the write: no sync either
    CHECK_EQ(syncs(), 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(syncs(), 0);
}

TEST(a_write_at_an_offset_lands_there) {
    setup();
    int fd = sftp_fs_open("/old", SFTP_FS_READ | SFTP_FS_WRITE);
    CHECK_EQ(put(fd, "J", 0), 1);
    CHECK_EQ(put(fd, "!", 5), 1);
    CHECK_EQ(card_get("/old"), 6);
    CHECK_MEM(got, "Jello!", 6);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

TEST(bad_handles_are_refused) {
    setup();
    const unsigned int at[2] = {0, 0};
    unsigned char buf[4];
    CHECK_EQ(sftp_fs_pwrite(-1, buf, 1, at), -1);
    CHECK_EQ(sftp_fs_pwrite(8, buf, 1, at), -1);
    CHECK_EQ(sftp_fs_pread(3, buf, 1, at), -1);
    CHECK_EQ(sftp_fs_close(3), -1);
    CHECK_EQ(syncs(), 0);
}

// Directory handles: two per session, four in all, and eight handles of either kind in all;
// each close gives its session's place back.
TEST(directory_handles_are_counted_per_session_and_in_all) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    static fs_dir_t dirs[8];        // the layer's handles
    static const char s1, s2, s3;
    CHECK_EQ(sftp_fs_opendir(&dirs[0], "/missing", &s1), -1);
    CHECK_EQ(sftp_fs_opendir(&dirs[0], "/d", &s1), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[1], "/d", &s1), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[2], "/d", &s1), -1);            // the session's two
    CHECK_EQ(sftp_fs_opendir(&dirs[2], "/d", &s2), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[3], "/d", &s2), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[4], "/d", &s3), -1);            // four in all
    CHECK_EQ(sftp_fs_dirs_open(), 4);
    CHECK_EQ(fs_mem_dirs_open(NULL), 4);
    int fds[8], n = 0;
    while (n < 8 && (fds[n] = sftp_fs_open("/old", SFTP_FS_READ)) >= 0)
        n++;
    CHECK_EQ(n, 4);                                                 // eight with the files
    CHECK_EQ(sftp_fs_closedir(&dirs[1], &s1), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[4], "/d", &s3), 0);              // the place given back
    CHECK_EQ(sftp_fs_close(fds[--n]), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[5], "/d", &s1), -1);             // four in all
    CHECK((fds[n] = sftp_fs_open("/old", SFTP_FS_READ)) >= 0);
    n++;
    CHECK_EQ(sftp_fs_open("/old", SFTP_FS_READ), -1);               // eight in all
    CHECK_EQ(sftp_fs_closedir(&dirs[0], &s1), 0);
    CHECK_EQ(sftp_fs_closedir(&dirs[2], &s2), 0);
    CHECK_EQ(sftp_fs_closedir(&dirs[3], &s2), 0);
    CHECK_EQ(sftp_fs_closedir(&dirs[4], &s3), 0);
    CHECK_EQ(sftp_fs_dirs_open(), 0);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
    while (n > 0)
        CHECK_EQ(sftp_fs_close(fds[--n]), 0);
}

// --- #521 ---------------------------------------------------------------------------------------

static int get_at(int fd, char *buf, int len, unsigned int at) {
    const unsigned int ofst[2] = {at, 0};
    return sftp_fs_pread(fd, (unsigned char *)buf, len, ofst);
}

// F114: reading past the end of a file open for writing too doesn't extend it.
TEST(read_past_eof_leaves_the_size) {
    setup();
    int fd = sftp_fs_open("/old", SFTP_FS_READ | SFTP_FS_WRITE);
    char buf[16];
    CHECK_EQ(get_at(fd, buf, 4, 100), 0);
    CHECK_EQ(card_get("/old"), 5);
    CHECK_EQ(get_at(fd, buf, 4, 5), 0);         // at the end: nothing either
    CHECK_EQ(get_at(fd, buf, 3, 1), 3);
    CHECK_MEM(buf, "ell", 3);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// F115: a seek that stops short (a full card) fails the write instead of landing elsewhere.
// FatFs's f_lseek() stopped short and said it was done, which its backend answered FS_NOSPC:
// fs_mem.c's seek is set to fail so.
TEST(a_short_seek_fails_the_write) {
    setup();
    int fd = sftp_fs_open("/old", SFTP_FS_READ | SFTP_FS_WRITE);
    int before = writes();
    fs_mem_fail(FS_MEM_SEEK, 1, FS_NOSPC);
    CHECK_EQ(put(fd, "X", 4), -1);
    CHECK_EQ(writes(), before);                 // nothing written anywhere
    card_get("/old");
    CHECK_MEM(got, "hello", 5);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

static size_t heap_left = SIZE_MAX;
size_t heap_free(void);
size_t heap_free(void) { return heap_left; }

// F116: a write past the end leaves a gap of zeros, not the card's old contents. FatFs's seek
// past the end left what the clusters held; fs_mem.c's gives zeros, so the zeros are seen
// written: one write for the gap, one for the byte.
TEST(a_gap_reads_as_zeros) {
    setup();
    int fd = sftp_fs_open("/old", SFTP_FS_READ | SFTP_FS_WRITE);
    int before = writes();
    CHECK_EQ(put(fd, "!", 10), 1);
    CHECK_EQ(writes(), before + 2);
    CHECK_EQ(card_get("/old"), 11);
    CHECK_MEM(got, "hello\0\0\0\0\0!", 11);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// The largest gap, from an odd size: few writes, all but the first from a block's start.
TEST(a_large_gap_is_written_in_large_pieces) {
    setup();
    static uint8_t all[5 + SFTP_FS_GAP_MAX];
    size_t n = 0;
    fs_mem_set_capacity(4 * SFTP_FS_GAP_MAX);
    int before = writes();
    CHECK_EQ(sftp_fs_truncate("/old", 5 + SFTP_FS_GAP_MAX), 0);
    CHECK(writes() - before <= 33);
    CHECK_EQ(fs_mem_get("/old", all, sizeof(all), &n), FS_OK);
    CHECK_EQ(n, sizeof(all));
    CHECK_MEM(all, "hello", 5);
    size_t zeros = 0;
    for (size_t i = 5; i < n; i++)
        zeros += all[i] == 0;
    CHECK_EQ(zeros, SFTP_FS_GAP_MAX);
    fs_mem_set_capacity(FS_MEM_CAPACITY);
}

// No memory to spare: a short gap is written all the same, a long one is refused.
TEST(a_gap_with_memory_short) {
    setup();
    heap_left = 1024;
    static uint8_t all[5 + 64 * 1024];
    size_t n = 0;
    CHECK_EQ(sftp_fs_truncate("/old", 5 + 64 * 1024 + 1), -1);
    CHECK_EQ(card_get("/old"), 5);
    CHECK_EQ(sftp_fs_truncate("/old", sizeof(all)), 0);
    CHECK_EQ(fs_mem_get("/old", all, sizeof(all), &n), FS_OK);
    CHECK_EQ(n, sizeof(all));
    CHECK_MEM(all, "hello", 5);
    size_t zeros = 0;
    for (size_t i = 5; i < n; i++)
        zeros += all[i] == 0;
    CHECK_EQ(zeros, 64 * 1024);
    heap_left = SIZE_MAX;
}

// F117: with APPEND every write goes at the end, whatever offset the client sends.
TEST(append_writes_at_the_end) {
    setup();
    int fd = sftp_fs_open("/old", SFTP_FS_WRITE | SFTP_FS_APPEND);
    CHECK_EQ(put(fd, "!", 0), 1);
    CHECK_EQ(put(fd, "?", 2), 1);
    CHECK_EQ(card_get("/old"), 7);
    CHECK_MEM(got, "hello!?", 7);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// F118: EXCL with CREAT fails on a file that exists, and creates one that doesn't.
TEST(exclusive_create) {
    setup();
    int creat = SFTP_FS_CREAT;      // wolfSSH's CREAT: FA_CREATE_NEW | FA_OPEN_ALWAYS
    CHECK_EQ(sftp_fs_open("/old", SFTP_FS_WRITE | creat | SFTP_FS_EXCL), -1);
    card_get("/old");
    CHECK_MEM(got, "hello", 5);
    int fd = sftp_fs_open("/new", SFTP_FS_WRITE | creat | SFTP_FS_EXCL);
    CHECK(fd >= 0);
    CHECK(card_has("/new"));
    CHECK_EQ(sftp_fs_close(fd), 0);
    fd = sftp_fs_open("/old", SFTP_FS_WRITE | creat);     // without EXCL: opens it
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// EXCL without CREAT creates nothing, so a read-only open can't make a file anywhere, a
// protected path included (fuzz_sftp_fs, found on #683).
TEST(exclusive_without_create_creates_nothing) {
    setup();
    CHECK_EQ(sftp_fs_open("/var/conf/x", SFTP_FS_READ | SFTP_FS_EXCL), -1);
    CHECK(!card_has("/var/conf/x"));
    CHECK_EQ(sftp_fs_open("/new", SFTP_FS_READ | SFTP_FS_EXCL), -1);
    CHECK(!card_has("/new"));
    int fd = sftp_fs_open("/old", SFTP_FS_READ | SFTP_FS_EXCL);  // an existing file opens as READ
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// F119: REMOVE takes files only, RMDIR directories only.
TEST(remove_and_rmdir_check_the_type) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/dir"), FS_OK);
    CHECK(sftp_fs_remove("/dir") != 0);
    CHECK(card_has("/dir"));
    CHECK(sftp_fs_rmdir("/old") != 0);
    CHECK(card_has("/old"));
    CHECK_EQ(sftp_fs_remove("/old"), 0);
    CHECK_EQ(sftp_fs_rmdir("/dir"), 0);
    CHECK(!card_has("/old") && !card_has("/dir"));
}

// --- SETSTAT and FSETSTAT (#676) ----------------------------------------------------------------

#define T_2025 1764590405u          // 2025-12-01 12:00:05 UTC
#define MTIME_2025 T_2025          // ext4 keeps the second

// A time the card can't hold: ext4's 32-bit times end in 2038.
#define UNHELD 0x80000000u          // 2038-01-19 03:14:08 UTC
#define T_1975 157766400u           // 1975-01-01 00:00:00 UTC

TEST(settime_sets_the_modification_time) {
    setup();
    CHECK_EQ(sftp_fs_settime("/old", T_2025), 0);
    CHECK_EQ(card_mtime("/old"), MTIME_2025);
    CHECK_EQ(sftp_fs_settime("/missing", T_2025), -1);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/dir"), FS_OK);          // a directory's, by its path
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/dir", FS_UID_NOBODY, FS_UID_NOBODY), FS_OK);
    CHECK_EQ(sftp_fs_settime("/dir", T_2025 + 2), 0);
    CHECK_EQ(card_mtime("/dir"), T_2025 + 2);
    // A time the card can't hold: accepted, the date left (as tar does; scp -p would say
    // "Failure").
    CHECK_EQ(sftp_fs_settime("/old", UNHELD), 0);
    CHECK_EQ(card_mtime("/old"), MTIME_2025);
    int fd = sftp_fs_open("/old", SFTP_FS_WRITE);
    int before = syncs();
    CHECK_EQ(sftp_fs_fsettime(fd, UNHELD), 0);
    CHECK_EQ(syncs(), before);                              // nothing to do: not even a sync
    CHECK_EQ(card_mtime("/old"), MTIME_2025);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// A handle open to read whose file was renamed, with another put at its name: what the client asks of
// the handle isn't done to that one.
TEST(fsetstat_leaves_another_file_alone) {
    setup();
    CHECK_EQ(sftp_fs_settime("/old", T_1975), 0);
    int fd = sftp_fs_open("/old", SFTP_FS_READ);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), 0);              // it is at its name
    CHECK_EQ(sftp_fs_rename("/old", "/moved"), 0);
    CHECK_EQ(sftp_fs_fsettime(fd, T_1975), -1);             // nothing is there
    int other = sftp_fs_open("/old", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK_EQ(sftp_fs_close(other), 0);
    CHECK_EQ(sftp_fs_settime("/old", T_2025 + 2), 0);
    fs_stat_t was, now_is;
    CHECK_EQ(fs_stat(&FS_ROOT, "/old", &was), FS_OK);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), -1);
    CHECK_EQ(sftp_fs_fsettime(fd, T_1975), -1);
    CHECK_EQ(sftp_fs_fchmod(fd, 0600), -1);
    CHECK_EQ(sftp_fs_fchown(fd, was.uid, was.gid), -1);
    CHECK_EQ(sftp_fs_fstat(fd, &now_is), 0);                // FSTAT tells of the open file
    CHECK(now_is.id.ino != was.id.ino && now_is.mtime.sec == T_2025);
    CHECK_EQ(sftp_fs_fstat(-1, &now_is), -1);
    CHECK_EQ(fs_stat(&FS_ROOT, "/old", &now_is), FS_OK);
    CHECK_EQ(now_is.mode, was.mode);
    CHECK_EQ(card_mtime("/old"), T_2025 + 2);
    CHECK_EQ(card_mtime("/moved"), T_2025);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// A date before 1980 (FAT's dates started there): ext4 holds it, so it is set (the user's
// decision 5 of 2026-12-14).
TEST(settime_before_1980) {
    setup();
    CHECK_EQ(sftp_fs_settime("/old", T_2025), 0);
    CHECK_EQ(sftp_fs_settime("/old", T_1975), 0);
    CHECK_EQ(card_mtime("/old"), T_1975);
    int fd = sftp_fs_open("/old", SFTP_FS_WRITE);
    CHECK_EQ(sftp_fs_fsettime(fd, T_1975 + 2), 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(card_mtime("/old"), T_1975 + 2);
}

// A handle's file is synced first, so the close (which stamps a modified file) leaves the time.
TEST(fsettime_syncs_then_sets_the_time) {
    setup();
    int fd = sftp_fs_open("/up", SFTP_FS_WRITE | SFTP_FS_TRUNC);
    CHECK_EQ(put(fd, "abc", 0), 3);
    CHECK_EQ(syncs(), 0);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), 0);
    CHECK_EQ(syncs(), 1);
    CHECK_EQ(card_mtime("/up"), MTIME_2025);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(card_mtime("/up"), MTIME_2025);                // the close stamped nothing
    // The control: a write after the time stamps the file again at its close, as on Unix.
    fs_mem_set_time(T_2025 + 500);
    fd = sftp_fs_open("/up", SFTP_FS_WRITE);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), 0);
    CHECK_EQ(put(fd, "!", 3), 1);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(card_mtime("/up"), T_2025 + 500);
    CHECK_EQ(sftp_fs_settime("/up", T_2025), 0);
    fd = sftp_fs_open("/up", SFTP_FS_WRITE);
    fs_mem_fail(FS_MEM_SYNC, 1, FS_IO);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025 + 86400), -1);    // a failed sync fails it
    CHECK_EQ(card_mtime("/up"), MTIME_2025);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), -1);            // closed
}

TEST(truncate_cuts_or_extends_with_zeros) {
    setup();
    CHECK_EQ(sftp_fs_truncate("/old", 2), 0);
    CHECK_EQ(card_get("/old"), 2);
    int before = writes();
    CHECK_EQ(sftp_fs_truncate("/old", 4), 0);
    CHECK_EQ(writes(), before + 1);                         // the zeros written (as F116)
    CHECK_EQ(card_get("/old"), 4);
    CHECK_MEM(got, "he\0\0", 4);
    CHECK_EQ(sftp_fs_truncate("/missing", 0), -1);
    CHECK(!card_has("/missing"));                       // not created
    CHECK_EQ(sftp_fs_truncate("/old", 1ull << 32), -1);     // 4 GiB: far past the gap allowed
    // The gap a write may leave, and no more: refused before any seek or write.
    int seeks = (int)fs_mem_calls(FS_MEM_SEEK);
    before = writes();
    CHECK_EQ(sftp_fs_truncate("/old", 4 + SFTP_FS_GAP_MAX + 1), -1);
    CHECK_EQ((int)fs_mem_calls(FS_MEM_SEEK), seeks);
    CHECK_EQ(writes(), before);
    CHECK_EQ(card_get("/old"), 4);
    CHECK(files_busy() == false);                           // its handle is closed
}

// A long file cut short and then extended across many blocks: what was past the cut doesn't come
// back, the added bytes are zeros to the last one.
TEST(truncate_extends_a_cut_file_with_zeros_only) {
    setup();
    static unsigned char big[100000];
    memset(big, 0xa5, sizeof(big));
    CHECK_EQ(fs_mem_put("/f.bin", big, sizeof(big)), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/f.bin", FS_UID_NOBODY, FS_UID_NOBODY), FS_OK);
    CHECK_EQ(sftp_fs_truncate("/f.bin", 10), 0);
    CHECK_EQ(card_get("/f.bin"), 10);
    CHECK_EQ(sftp_fs_truncate("/f.bin", 70000), 0);
    fs_file_t f;
    size_t n = 0, zeros = 0;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/f.bin", FS_O_READ), FS_OK);
    CHECK_EQ((long)fs_size(&f), 70000);
    memset(big, 0x5a, sizeof(big));
    CHECK_EQ(fs_read(&f, big, sizeof(big), &n), FS_OK);
    CHECK_EQ((long)n, 70000);
    for (size_t i = 0; i < 10; i++)
        CHECK_EQ(big[i], 0xa5);
    for (size_t i = 10; i < n; i++)
        zeros += big[i] == 0;
    CHECK_EQ((long)zeros, 70000 - 10);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(files_busy() == false);
}

TEST(ftruncate_needs_a_handle_open_for_writing) {
    setup();
    int fd = sftp_fs_open("/old", SFTP_FS_READ);
    CHECK_EQ(sftp_fs_ftruncate(fd, 1), -1);
    CHECK_EQ(sftp_fs_ftruncate(fd, 9), -1);                 // nor extended
    CHECK_EQ(card_get("/old"), 5);
    CHECK_EQ(sftp_fs_close(fd), 0);
    fd = sftp_fs_open("/old", SFTP_FS_READ | SFTP_FS_WRITE);
    CHECK_EQ(sftp_fs_ftruncate(fd, 1), 0);
    CHECK_EQ(card_get("/old"), 1);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// Owner and permissions: the path must exist; what a session may change of it is the layer's to
// say (the owner's and root's), call by call.
TEST(setstat_checks_the_path) {
    setup();
    fs_mem_put("/sys/x", "s", 1);
    CHECK_EQ(sftp_fs_setstat_check("/old"), 0);
    CHECK_EQ(sftp_fs_setstat_check("/missing"), -1);
    CHECK_EQ(sftp_fs_setstat_check("/sys/x"), 0);           // named: each change is tested alone
    CHECK_EQ(sftp_fs_settime("/sys/x", T_2025), -1);
    CHECK_EQ(card_mtime("/sys/x"), 0);
    CHECK_EQ(sftp_fs_truncate("/sys/x", 0), -1);
    int fd = sftp_fs_open("/sys/x", SFTP_FS_READ);               // reading is allowed
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), 0);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), -1);
    CHECK_EQ(sftp_fs_fsettime(fd, 1), -1);                  // refused before the date's check
    CHECK_EQ(sftp_fs_ftruncate(fd, 0), -1);
    CHECK_EQ(sftp_fs_ftruncate(fd, 9), -1);
    CHECK_EQ(card_mtime("/sys/x"), 0);
    CHECK_EQ(card_get("/sys/x"), 1);
    CHECK_EQ(sftp_fs_close(fd), 0);
    fd = sftp_fs_open("/old", SFTP_FS_READ);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), -1);
    CHECK_EQ(sftp_fs_fsetstat_check(-1), -1);
}

// What the root holds and what it is, as text: each entry's name, kind, size, time and identity
// in the order listed, then the root's own time. The same text before and after means nothing
// in the root changed.
static const char *root_text(void) {
    static char text[2][1024];
    static unsigned turn;
    char *out = text[turn++ % 2];
    size_t len = 0;
    out[0] = 0;
    fs_dir_t d;
    fs_stat_t st;
    if (fs_opendir(&d, &FS_SYSTEM, "/") != FS_OK)
        return "no root";
    while (fs_readdir(&d, &st) == FS_OK && st.name[0] && len < sizeof(text[0]))
        len += (size_t)snprintf(out + len, sizeof(text[0]) - len, "%s %d %llu %lld %u.%u\n",
                                st.name, (int)st.kind, (unsigned long long)st.size,
                                (long long)st.mtime.sec, (unsigned)st.id.ino, (unsigned)st.id.gen);
    fs_closedir(&d);
    if (fs_stat(&FS_SYSTEM, "/", &st) == FS_OK && len < sizeof(text[0]))
        snprintf(out + len, sizeof(text[0]) - len, "/ %lld\n", (long long)st.mtime.sec);
    return out;
}

// The root has no entry to change: SETSTAT, RMDIR and REMOVE of it fail, though the layer's
// fs_stat() answers it (a directory, unnamed). An SFTP RMDIR or REMOVE with an empty path comes
// to this: wolfSSH resolves "" against the session's start path, "/" (test_wolfssh_host checks
// that), where upstream wolfSSH on a POSIX file system removes its start directory (#296). What
// was in the root is as it was, and so is the root; on a card with nothing on it too. The SFTP
// calls refuse it before the card (sftp_fs.c's entry_kind(): the root's stat has no name), so no
// changing call reaches the card; the layer's own remove of it reaches the card, which refuses
// it (a directory named by itself).
TEST(the_root_is_no_entry_to_change) {
    setup();
    CHECK(!path_is_protected("/"));         // not refused as a protected path: as no entry
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/empty"), FS_OK);
    const char *before = root_text();
    CHECK(strstr(before, "old ") != NULL && strstr(before, "empty ") != NULL);
    now += 3 * SECOND;                      // a change would carry another time
    fs_mem_set_time(1800000000);
    unsigned changes = card_changes();
    CHECK_EQ(sftp_fs_setstat_check("/"), -1);
    CHECK_EQ(sftp_fs_settime("/", T_2025), -1);
    CHECK(sftp_fs_rmdir("/") != 0);         // RMDIR ""
    CHECK(sftp_fs_remove("/") != 0);        // REMOVE ""
    CHECK_EQ(card_changes(), changes);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
    CHECK_EQ(fs_remove(&FS_USER, "/"), FS_INVAL);  // the card's refusal: the root named by itself
    CHECK(!strcmp(root_text(), before));
    CHECK_EQ(card_get("/old"), 5);
    CHECK(!memcmp(got, "hello", 5));
    // The control: the same calls do remove what a real path names.
    CHECK_EQ(sftp_fs_rmdir("/empty"), 0);
    CHECK_EQ(sftp_fs_remove("/old"), 0);
    CHECK(!card_has("/empty") && !card_has("/old"));
    // A card with nothing put on it: its root is no more removable for being empty.
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    fs_mem_set_time(1800000000);            // a change would carry this time
    before = root_text();
    changes = card_changes();
    CHECK(sftp_fs_rmdir("/") != 0);
    CHECK(sftp_fs_remove("/") != 0);
    CHECK_EQ(card_changes(), changes);
    CHECK(!strcmp(root_text(), before));
    fs_dir_t d;
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, "/"), FS_OK);
    CHECK_EQ(fs_closedir(&d), FS_OK);
}

// --- modes and owners (docs/design/permissions.md §3, §10) ---------------------------------------

static fs_stat_t stat_of(const char *path) {
    fs_stat_t st = { 0 };
    CHECK_EQ(fs_stat(&FS_SYSTEM, path, &st), FS_OK);
    return st;
}

static char record[1200];           // two paths of 511 bytes fit (#1427)
static unsigned records;

static void on_change(const char *what, const char *path, const char *to) {
    records++;
    snprintf(record, sizeof record, "%s %s%s%s", what, path, to ? " " : "", to ? to : "");
}

// An upload takes the client's mode under the mask; a file that is there keeps its own.
TEST(an_upload_takes_the_clients_mode_under_the_mask) {
    setup();
    sftp_fs_serving(1000, true);
    static const struct { const char *path; unsigned sent, want; } ups[] = {
        { "/a", 0777, 0755 }, { "/b", 0644, 0644 }, { "/c", 0600, 0600 }, { "/d", 0666, 0644 },
        { "/e", 0700, 0700 },
    };
    for (size_t i = 0; i < sizeof ups / sizeof *ups; i++) {
        int fd = sftp_fs_open_mode(ups[i].path, SFTP_FS_WRITE | SFTP_FS_CREAT, ups[i].sent);
        CHECK(fd >= 0);
        CHECK_EQ(sftp_fs_close(fd), 0);
        fs_stat_t st = stat_of(ups[i].path);
        CHECK_EQ(st.mode, ups[i].want);
        CHECK_EQ(st.uid, 1000);
        CHECK_EQ(st.gid, 1000);
    }
    int fd = sftp_fs_open_mode("/a", SFTP_FS_WRITE | SFTP_FS_CREAT | SFTP_FS_TRUNC, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(stat_of("/a").mode, 0755);                 // there already: its own mode
    CHECK_EQ(sftp_fs_mkdir_mode("/dir", 0777), 0);
    CHECK_EQ(stat_of("/dir").mode, 0755);
    CHECK_EQ(stat_of("/dir").uid, 1000);
    CHECK_EQ(sftp_fs_mkdir_mode("/pdir", 0700), 0);
    CHECK_EQ(stat_of("/pdir").mode, 0700);
    CHECK_EQ(sftp_fs_mkdir_mode("/sdir", 07777), 0);    // the sticky bit, no set-id bit
    CHECK_EQ(stat_of("/sdir").mode, 01755);
    sftp_fs_serving_end();
}

// SETSTAT's mode: the owner's and root's; its owner: root's, the same owner passes for anyone.
// Root's changes are recorded, but for a mode of root's own file outside the protected paths.
TEST(setstat_mode_and_owner_rights) {
    setup();
    records = 0;
    sftp_fs_set_change_hook(on_change);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/old", 0, 0), FS_OK);        // root's file
    sftp_fs_serving(1000, true);
    int fd = sftp_fs_open_mode("/mine", SFTP_FS_WRITE | SFTP_FS_CREAT, 0644);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_chmod("/mine", 0600), 0);          // the owner
    CHECK_EQ(stat_of("/mine").mode, 0600);
    CHECK_EQ(sftp_fs_fchmod(fd, 0640), 0);
    CHECK_EQ(stat_of("/mine").mode, 0640);
    CHECK_EQ(sftp_fs_chmod("/old", 0666), -1);          // root's file
    CHECK_EQ(stat_of("/old").mode, 0644);
    CHECK_EQ(sftp_fs_chown("/mine", 1000, 1000), 0);    // no change
    CHECK_EQ(sftp_fs_chown("/mine", 1001, 1001), -1);   // a user gives nothing away
    CHECK_EQ(sftp_fs_fchown(fd, 0, 0), -1);
    CHECK_EQ(stat_of("/mine").uid, 1000);
    CHECK_EQ(sftp_fs_close(fd), 0);
    sftp_fs_serving_end();
    sftp_fs_serving(1001, true);                        // another user
    CHECK_EQ(sftp_fs_chmod("/mine", 0666), -1);
    CHECK_EQ(stat_of("/mine").mode, 0640);
    sftp_fs_serving_end();
    CHECK_EQ(records, 0u);
    sftp_fs_serving(0, true);                           // root
    CHECK_EQ(sftp_fs_chmod("/old", 0600), 0);
    CHECK_EQ(records, 0u);                              // root's own file: no record
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys/bin"), FS_OK);
    CHECK_EQ(fs_mem_put("/sys/bin/native", "", 0), FS_OK);
    CHECK_EQ(sftp_fs_chmod("/sys/bin/native", 0750), 0);
    CHECK_EQ(records, 1u);                              // a protected path: a record
    CHECK(!strcmp(record, "set the mode of /sys/bin/native 750"));
    CHECK_EQ(sftp_fs_settime("/sys/bin/native", 1700000000), 0);
    CHECK_EQ(records, 2u);
    CHECK(!strcmp(record, "set the time of /sys/bin/native"));
    CHECK_EQ(sftp_fs_settime("/mine", 1700000000), 0);
    CHECK_EQ(records, 2u);                              // no protected path: no record
    records = 0;
    CHECK_EQ(sftp_fs_chmod("/mine", 0644), 0);
    CHECK_EQ(records, 1u);
    CHECK(!strcmp(record, "set the mode of /mine 644"));
    CHECK_EQ(sftp_fs_chown("/mine", 1001, 1001), 0);
    CHECK_EQ(stat_of("/mine").uid, 1001);
    CHECK_EQ(records, 2u);
    CHECK(!strcmp(record, "set the owner of /mine 1001:1001"));
    fd = sftp_fs_open("/mine", SFTP_FS_READ);           // open: busy
    CHECK_EQ(sftp_fs_chown("/mine", 0, 0), -1);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_chown("/mine", 70000, 0), -1);     // no such uid on the card
    sftp_fs_serving_end();
    sftp_fs_set_change_hook(NULL);
}

// A refusal for want of a right is WS_PERMISSIONS, which the patched wolfsftp.c answers with
// SSH_FX_PERMISSION_DENIED; a path that isn't there stays -1 ("no such file", or a plain failure).
TEST(a_refusal_for_a_right_is_permission_denied) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/priv"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/priv", 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/priv", 0700), FS_OK);
    fs_mem_put("/priv/secret", "hi", 2);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/priv/secret", 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/priv/secret", 0600), FS_OK);
    fs_mem_put("/locked", "hi", 2);                      // alice's own neighbour's, unreadable
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/locked", 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/locked", 0600), FS_OK);
    sftp_fs_serving(1000, true);                        // alice
    fs_dir_t d;
    int session = 0;
    fs_stat_t st;
    CHECK_EQ(sftp_fs_open("/priv/secret", SFTP_FS_READ), WS_PERMISSIONS);   // get: through a closed dir
    CHECK_EQ(sftp_fs_open("/locked", SFTP_FS_READ), WS_PERMISSIONS);        // get: the file's own bits
    CHECK_EQ(sftp_fs_open("/locked", SFTP_FS_WRITE), WS_PERMISSIONS);       // put over it
    CHECK_EQ(sftp_fs_open("/priv/new", SFTP_FS_WRITE | SFTP_FS_CREAT), WS_PERMISSIONS);  // put into it
    CHECK_EQ(sftp_fs_opendir(&d, "/priv", &session), WS_PERMISSIONS);       // ls
    CHECK_EQ(sftp_fs_dirs_open(), 0);
    CHECK_EQ(sftp_fs_stat("/priv/secret", &st), WS_PERMISSIONS);            // stat through it
    CHECK_EQ(sftp_fs_remove("/priv/secret"), WS_PERMISSIONS);
    CHECK_EQ(sftp_fs_rename("/priv/secret", "/priv/other"), WS_PERMISSIONS);
    // A name that isn't there under a directory she may not search: the search is tested before
    // the name is looked up (permissions.md §4), so she is refused, not told it is missing.
    CHECK_EQ(sftp_fs_open("/priv/missing", SFTP_FS_READ), WS_PERMISSIONS);
    CHECK_EQ(sftp_fs_stat("/priv/missing", &st), WS_PERMISSIONS);
    CHECK_EQ(sftp_fs_opendir(&d, "/priv/missing", &session), WS_PERMISSIONS);
    CHECK_EQ(sftp_fs_remove("/priv/missing"), WS_PERMISSIONS);
    CHECK_EQ(sftp_fs_stat("/locked", &st), 0);          // a name in a directory she may search
    // Not refusals: nothing there, so -1 (the client is told so as before).
    CHECK_EQ(sftp_fs_open("/nothing", SFTP_FS_READ), -1);
    CHECK_EQ(sftp_fs_opendir(&d, "/nothing", &session), -1);
    CHECK_EQ(sftp_fs_stat("/nothing", &st), -1);
    sftp_fs_serving_end();
    sftp_fs_serving(1001, true);                        // its owner reaches all of it
    int fd = sftp_fs_open("/priv/secret", SFTP_FS_READ);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_opendir(&d, "/priv", &session), 0);
    CHECK_EQ(sftp_fs_closedir(&d, &session), 0);
    CHECK_EQ(sftp_fs_stat("/priv/secret", &st), 0);
    sftp_fs_serving_end();
    CHECK(sftp_fs_refused(FS_ACCES));
    CHECK(sftp_fs_refused(FS_NOEXEC));
    CHECK(!sftp_fs_refused(FS_NOENT));
    CHECK(!sftp_fs_refused(FS_ROFS));
}

// --- paths of 511 bytes (#1427) -----------------------------------------------------------------

// tests/longtree.h's tree (its deepest file and directory at 511 bytes, the longest path the file
// layer takes), the session's own: with no session named it is "nobody".
static void long_setup(longtree_t *t, bool over) {
    setup();
    longtree_long(t, over);
    own_paths(FS_UID_NOBODY, "/t", "/t/short", t->a, t->b, t->file, t->empty, NULL);
}

// `dir`/<n times c>, in one of four buffers.
static const char *long_name(const char *dir, char c, size_t n) {
    static char p[4][LONGTREE_PATH];
    static unsigned next;
    char *out = p[next++ % 4];
    strcpy(out, dir);
    longtree_name(out, c, n);
    return out;
}

static bool there(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

// The entries of a directory, counted by the system.
static int entries_in(const char *dir) {
    static fs_dir_t d;
    static fs_stat_t st;
    int n = 0;
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, dir), FS_OK);
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n += strcmp(st.name, ".") && strcmp(st.name, "..");
    CHECK_EQ(fs_closedir(&d), FS_OK);
    return n;
}

// A file's bytes (up to 64) read through the layer as the system, in got; its size, or -1.
static long long bytes_of(const char *path) {
    static fs_file_t f;
    size_t n = 0;
    if (fs_open(&f, &FS_SYSTEM, path, FS_O_READ) != FS_OK)
        return -1;
    long long size = (long long)fs_size(&f);
    CHECK_EQ(fs_read(&f, got, 64, &n), FS_OK);
    got[n] = '\0';
    CHECK_EQ(fs_close(&f), FS_OK);
    return size;
}

// Every call SFTP's requests make, with a path of 511 bytes: the file's bytes and attributes are
// the ones asked for, at that path.
TEST(every_call_takes_a_path_of_511_bytes) {
    longtree_t t;
    long_setup(&t, false);
    fs_stat_t st;
    const unsigned int at0[2] = {0, 0};
    unsigned char buf[32];
    // STAT, and a download: OPEN, READ, CLOSE.
    CHECK_EQ(sftp_fs_stat(t.file, &st), 0);
    CHECK(st.kind == FS_KIND_FILE && st.size == LONGTREE_FILE);
    CHECK_EQ(sftp_fs_stat(t.empty, &st), 0);
    CHECK(st.kind == FS_KIND_DIR);
    int fd = sftp_fs_open(t.file, SFTP_FS_READ);
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at0), LONGTREE_FILE);
    CHECK(!memcmp(buf, "0123456789", LONGTREE_FILE));
    CHECK_EQ(sftp_fs_close(fd), 0);
    // An upload: OPEN to create, WRITE, FSETSTAT's calls on the handle (they go by its path),
    // CLOSE.
    const char *up = long_name(t.b, 'u', 106);
    CHECK_EQ(strlen(up), 511);
    fd = sftp_fs_open_mode(up, SFTP_FS_WRITE | SFTP_FS_CREAT | SFTP_FS_TRUNC, 0640);
    CHECK(fd >= 0);
    CHECK_EQ(put(fd, "an upload at 511", 0), 16);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), 0);
    CHECK_EQ(sftp_fs_fchmod(fd, 0600), 0);
    CHECK_EQ(sftp_fs_fchown(fd, FS_UID_NOBODY, FS_UID_NOBODY), 0);      // its own: no change
    CHECK_EQ(sftp_fs_ftruncate(fd, 12), 0);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(bytes_of(up), 12);
    CHECK(!strcmp(got, "an upload at"));
    CHECK_EQ(stat_of(up).mode, 0600);
    CHECK_EQ(card_mtime(up), MTIME_2025);
    CHECK_EQ(entries_in(t.b), 3);                       // the file, the directory, the upload
    // SETSTAT's calls by the path.
    CHECK_EQ(sftp_fs_setstat_check(up), 0);
    CHECK_EQ(sftp_fs_chmod(up, 0644), 0);
    CHECK_EQ(stat_of(up).mode, 0644);
    CHECK_EQ(sftp_fs_chown(up, FS_UID_NOBODY, FS_UID_NOBODY), 0);
    CHECK_EQ(sftp_fs_truncate(up, 3), 0);
    CHECK_EQ(bytes_of(up), 3);
    CHECK_EQ(sftp_fs_settime(up, T_2025 + 60), 0);
    CHECK_EQ(card_mtime(up), MTIME_2025 + 60);
    // MKDIR, OPENDIR and CLOSE, RMDIR.
    const char *made = long_name(t.b, 'd', 106);
    CHECK_EQ(sftp_fs_mkdir_mode(made, 0750), 0);
    CHECK(stat_of(made).kind == FS_KIND_DIR);
    CHECK_EQ(stat_of(made).mode, 0750);
    static fs_dir_t d;
    int session = 0;
    CHECK_EQ(sftp_fs_opendir(&d, made, &session), 0);
    CHECK_EQ(sftp_fs_closedir(&d, &session), 0);
    CHECK_EQ(sftp_fs_opendir(&d, t.empty, &session), 0);
    CHECK_EQ(sftp_fs_closedir(&d, &session), 0);
    CHECK(sftp_fs_remove(made) != 0);                   // REMOVE takes no directory, here too
    CHECK_EQ(sftp_fs_rmdir(made), 0);
    CHECK(!there(made));
    // RENAME with both names at 511, then REMOVE.
    const char *moved = long_name(t.b, 'm', 106);
    CHECK_EQ(sftp_fs_rename(up, moved), 0);
    CHECK(!there(up));
    CHECK_EQ(bytes_of(moved), 3);
    CHECK(sftp_fs_rmdir(moved) != 0);                   // RMDIR takes no file
    CHECK_EQ(sftp_fs_remove(moved), 0);
    CHECK_EQ(sftp_fs_remove(t.file), 0);
    CHECK(!there(moved) && !there(t.file));
    CHECK_EQ(entries_in(t.b), 1);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(sftp_fs_dirs_open(), 0);
}

// One byte more is refused by every call, and nothing is made, changed or removed under the name
// its first 511 bytes spell. The card has an entry at each: `t.over` at 512 bytes (it got there
// by a rename above it) and a file of its own at that path's first 511.
TEST(a_path_of_512_bytes_is_refused_by_every_call) {
    longtree_t t;
    long_setup(&t, true);
    char cut[LONGTREE_PATH];
    strcpy(cut, t.over);
    cut[511] = '\0';
    CHECK_EQ(fs_mem_put(cut, "the 511", 7), FS_OK);
    own_paths(FS_UID_NOBODY, cut, NULL);
    CHECK_EQ(strlen(t.over), 512);
    int in_b = entries_in(t.b);
    CHECK_EQ(in_b, 4);                                  // the file, the directory, the two here
    fs_stat_t st;
    static fs_dir_t d;
    int session = 0;
    CHECK(sftp_fs_stat(t.over, &st) != 0);
    CHECK(sftp_fs_open(t.over, SFTP_FS_READ) < 0);
    CHECK(sftp_fs_open(t.over, SFTP_FS_WRITE) < 0);
    CHECK(sftp_fs_open_mode(t.over, SFTP_FS_WRITE | SFTP_FS_CREAT | SFTP_FS_TRUNC, 0644) < 0);
    CHECK(sftp_fs_open(t.over, SFTP_FS_WRITE | SFTP_FS_APPEND) < 0);
    CHECK_EQ(sftp_fs_setstat_check(t.over), -1);
    CHECK_EQ(sftp_fs_chmod(t.over, 0600), -1);
    CHECK_EQ(sftp_fs_chown(t.over, FS_UID_NOBODY, FS_UID_NOBODY), -1);
    CHECK_EQ(sftp_fs_truncate(t.over, 0), -1);
    CHECK_EQ(sftp_fs_settime(t.over, T_2025), -1);
    CHECK(sftp_fs_remove(t.over) != 0);
    CHECK(sftp_fs_rmdir(t.over) != 0);
    CHECK(sftp_fs_mkdir_mode(t.over, 0755) != 0);
    CHECK(sftp_fs_opendir(&d, t.over, &session) != 0);
    CHECK_EQ(sftp_fs_rename(t.over, "/moved"), -1);
    CHECK_EQ(sftp_fs_rename("/old", t.over), -1);
    CHECK_EQ(sftp_fs_rename(cut, t.over), -1);
    CHECK_EQ(sftp_fs_rename(t.over, cut), -1);
    // A name of its own at 512, with nothing there: nothing is made, cut or whole.
    const char *fresh = long_name(t.b, 'n', 107);
    CHECK_EQ(strlen(fresh), 512);
    CHECK(sftp_fs_open_mode(fresh, SFTP_FS_WRITE | SFTP_FS_CREAT, 0644) < 0);
    CHECK(sftp_fs_mkdir_mode(fresh, 0755) != 0);
    CHECK_EQ(sftp_fs_rename("/old", fresh), -1);
    CHECK(!there(long_name(t.b, 'n', 106)));
    // All as it was: the file at 511 with its own bytes and attributes, the one at 512 in place.
    CHECK_EQ(entries_in(t.b), in_b);
    CHECK_EQ(bytes_of(cut), 7);
    CHECK(!strcmp(got, "the 511"));
    CHECK_EQ(stat_of(cut).mode, 0644);
    CHECK_EQ(card_get("/old"), 5);
    CHECK(!there("/moved"));
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(sftp_fs_dirs_open(), 0);
    longtree_shorten(&t);                               // within reach again: it was never touched
    CHECK_EQ(bytes_of(t.over), LONGTREE_FILE);
    CHECK(!strcmp(got, "0123456789"));
}

// The record of root's changes to protected paths (users.md §8.4) is given a path of 511 bytes
// whole, and both ends of a rename.
TEST(a_change_at_511_bytes_is_recorded_whole) {
    setup();
    records = 0;
    sftp_fs_set_change_hook(on_change);
    char dir[LONGTREE_PATH] = "/var/conf", made[LONGTREE_PATH], moved[LONGTREE_PATH];
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, dir), FS_OK);
    longtree_name(dir, 'c', 250);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, dir), FS_OK);
    strcpy(made, dir);
    longtree_name(made, 'd', 250);
    strcpy(moved, dir);
    longtree_name(moved, 'e', 250);
    CHECK_EQ(strlen(made), 511);
    CHECK(path_is_protected(made));
    sftp_fs_serving(0, true);                           // root
    CHECK_EQ(sftp_fs_mkdir_mode(made, 0755), 0);
    CHECK_EQ(records, 1u);
    CHECK(!strncmp(record, "made directory ", 15) && !strcmp(record + 15, made));
    CHECK_EQ(sftp_fs_rename(made, moved), 0);
    CHECK_EQ(records, 2u);
    CHECK(!strncmp(record, "renamed into ", 13) && !strncmp(record + 13, moved, 511) &&
          record[13 + 511] == ' ' && !strcmp(record + 13 + 512, made));
    CHECK_EQ(sftp_fs_rmdir(moved), 0);
    CHECK_EQ(records, 3u);
    CHECK(!strncmp(record, "removed directory ", 18) && !strcmp(record + 18, moved));
    // One byte more: nothing is made, so nothing is recorded.
    longtree_name(dir, 'd', 251);
    CHECK_EQ(strlen(dir), 512);
    CHECK(sftp_fs_mkdir_mode(dir, 0755) != 0);
    CHECK_EQ(records, 3u);
    sftp_fs_serving_end();
    sftp_fs_set_change_hook(NULL);
}

TEST_MAIN(
    RUN(a_refusal_for_a_right_is_permission_denied);
    RUN(an_upload_is_synced_once_a_second_has_passed_and_not_before);
    RUN(a_handle_from_an_older_card_no_longer_holds);
    RUN(a_handle_from_an_older_card_fails_a_read_short_of_its_size);
    RUN(writes_within_a_second_cause_no_sync);
    RUN(each_handle_keeps_its_own_clock);
    RUN(a_handle_reused_after_close_starts_its_clock_at_the_open);
    RUN(a_failed_sync_is_reported_as_a_failed_write);
    RUN(a_failed_write_is_reported_and_not_synced);
    RUN(a_read_only_handle_never_syncs);
    RUN(a_write_at_an_offset_lands_there);
    RUN(bad_handles_are_refused);
    RUN(directory_handles_are_counted_per_session_and_in_all);
    RUN(read_past_eof_leaves_the_size);
    RUN(a_short_seek_fails_the_write);
    RUN(a_gap_reads_as_zeros);
    RUN(a_large_gap_is_written_in_large_pieces);
    RUN(a_gap_with_memory_short);
    RUN(append_writes_at_the_end);
    RUN(exclusive_create);
    RUN(exclusive_without_create_creates_nothing);
    RUN(remove_and_rmdir_check_the_type);
    RUN(settime_sets_the_modification_time);
    RUN(fsetstat_leaves_another_file_alone);
    RUN(settime_before_1980);
    RUN(fsettime_syncs_then_sets_the_time);
    RUN(truncate_cuts_or_extends_with_zeros);
    RUN(truncate_extends_a_cut_file_with_zeros_only);
    RUN(ftruncate_needs_a_handle_open_for_writing);
    RUN(setstat_checks_the_path);
    RUN(the_root_is_no_entry_to_change);
    RUN(an_upload_takes_the_clients_mode_under_the_mask);
    RUN(setstat_mode_and_owner_rights);
    RUN(every_call_takes_a_path_of_511_bytes);
    RUN(a_path_of_512_bytes_is_refused_by_every_call);
    RUN(a_change_at_511_bytes_is_recorded_whole);
)
