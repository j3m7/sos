// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/ssh/sftp_fs.c, the SFTP server's file functions, with the real
// src/files/files.c behind them: when an upload's file is synced (files_sync_if_due(), #224),
// and that reads and errors behave as before. FatFs is stood in for by a card in memory
// (tests/stubs/ff.h) whose f_sync() records its calls, and the clock moves only when a test
// moves it.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/files.h"
#include "files/sdcard.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include "fs_stub_backend.h"
#include "test.h"

// The tests pass FatFs's names for sftp_fs.h's open flags, which are their values (as wolfSSH's
// FatFs port passed them).
_Static_assert(SFTP_FS_READ == FA_READ && SFTP_FS_WRITE == FA_WRITE, "SFTP_FS_READ, _WRITE");
_Static_assert(SFTP_FS_CREAT == (FA_CREATE_NEW | FA_OPEN_ALWAYS), "SFTP_FS_CREAT");
_Static_assert(SFTP_FS_TRUNC == FA_CREATE_ALWAYS && SFTP_FS_APPEND == FA_OPEN_APPEND,
               "SFTP_FS_TRUNC, _APPEND");
_Static_assert(!(SFTP_FS_EXCL & (FA_READ | FA_WRITE | FA_CREATE_NEW | FA_CREATE_ALWAYS |
                                 FA_OPEN_ALWAYS | FA_OPEN_APPEND)), "SFTP_FS_EXCL");

// --- a card in memory, behind FatFs's functions -------------------------------------------------

#define CARD_FILES 4

static struct {
    char path[64];              // "" for a free slot
    char data[256];
    size_t len;
    bool dir;
    uint16_t fdate, ftime;      // set by f_utime() (#676)
} card[CARD_FILES];
static FSIZE_t lseek_limit;     // f_lseek() stops here and still says FR_OK (0: no limit)

static int nsyncs;              // f_sync() calls
static FRESULT sync_result;     // what f_sync() returns
static FRESULT write_result;    // what f_write() returns
static uint64_t now;            // the clock (µs); tests move it

uint64_t time_us_64(void) {
    return now;
}

static int card_find(const char *path) {
    for (int i = 0; i < CARD_FILES; i++)
        if (card[i].path[0] && !strcmp(card[i].path, path))
            return i;
    return -1;
}

static int card_add(const char *path, const char *data) {
    for (int i = 0; i < CARD_FILES; i++)
        if (!card[i].path[0]) {
            snprintf(card[i].path, sizeof(card[i].path), "%s", path);
            snprintf(card[i].data, sizeof(card[i].data), "%s", data);
            card[i].len = strlen(card[i].data);
            return i;
        }
    return -1;
}

FSIZE_t test_f_size(const FIL *fp) {
    return card[fp->slot].len;
}

FRESULT f_open(FIL *fp, const char *path, uint8_t mode) {
    int i = card_find(path);
    if (i >= 0 && (mode & (FA_CREATE_NEW | FA_OPEN_ALWAYS | FA_CREATE_ALWAYS)) == FA_CREATE_NEW)
        return FR_EXIST;
    if (i < 0) {
        if (!(mode & (FA_CREATE_ALWAYS | FA_OPEN_ALWAYS | FA_CREATE_NEW)))
            return FR_NO_FILE;
        if ((i = card_add(path, "")) < 0)
            return FR_DENIED;
    } else if ((mode & FA_OPEN_APPEND) != FA_OPEN_APPEND && (mode & FA_CREATE_ALWAYS)) {
        card[i].len = 0;
    }
    fp->slot = i;
    fp->mode = mode;
    fp->pos = (mode & FA_OPEN_APPEND) == FA_OPEN_APPEND ? card[i].len : 0;
    return FR_OK;
}

FRESULT f_close(FIL *fp) {
    (void)fp;
    return FR_OK;
}

// As FatFs: in write mode a seek past the end extends the file, with clusters it doesn't write
// (here 'G', the card's old contents); without FA_WRITE it stops at the end. A limit (a full
// card) stops it short with FR_OK.
FRESULT f_lseek(FIL *fp, FSIZE_t ofs) {
    if (ofs > sizeof(card[0].data))
        return FR_DENIED;
    if (lseek_limit && ofs > lseek_limit)
        ofs = lseek_limit;
    if (ofs > card[fp->slot].len) {
        if (!(fp->mode & FA_WRITE)) {
            ofs = card[fp->slot].len;
        } else {
            memset(card[fp->slot].data + card[fp->slot].len, 'G', ofs - card[fp->slot].len);
            card[fp->slot].len = ofs;
        }
    }
    fp->pos = ofs;
    return FR_OK;
}

FRESULT f_read(FIL *fp, void *buf, UINT btr, UINT *br) {
    if (!(fp->mode & FA_READ))
        return FR_DENIED;
    size_t left = card[fp->slot].len > fp->pos ? card[fp->slot].len - fp->pos : 0;
    *br = btr < left ? btr : (UINT)left;
    memcpy(buf, card[fp->slot].data + fp->pos, *br);
    fp->pos += *br;
    return FR_OK;
}

FRESULT f_write(FIL *fp, const void *buf, UINT btw, UINT *bw) {
    if (!(fp->mode & FA_WRITE))
        return FR_DENIED;
    if (write_result != FR_OK)
        return write_result;
    size_t room = sizeof(card[0].data) - fp->pos;
    *bw = btw < room ? btw : (UINT)room;
    memcpy(card[fp->slot].data + fp->pos, buf, *bw);
    fp->pos += *bw;
    if (fp->pos > card[fp->slot].len)
        card[fp->slot].len = fp->pos;
    return FR_OK;
}

FRESULT f_sync(FIL *fp) {
    (void)fp;
    nsyncs++;
    return sync_result;
}

// SETSTAT's size (#676): the file ends at the position.
FRESULT f_truncate(FIL *fp) {
    if (!(fp->mode & FA_WRITE))
        return FR_DENIED;
    if (fp->pos < card[fp->slot].len)
        card[fp->slot].len = fp->pos;
    return FR_OK;
}

FRESULT f_utime(const char *path, const FILINFO *fno) {
    int i = card_find(path);
    if (i < 0)
        return FR_NO_FILE;
    card[i].fdate = fno->fdate;
    card[i].ftime = fno->ftime;
    return FR_OK;
}

// REMOVE's, RMDIR's and SETSTAT's look at the path, through the layer; with the name, as FatFs
// gives it (the layer's answer for what f_stat() can't stat has none).
FRESULT f_stat(const char *path, FILINFO *fno) {
    if (!strcmp(path, "/"))
        return FR_INVALID_NAME;             // as FatFs: the root has no entry to read
    int i = card_find(path);
    if (i < 0)
        return FR_NO_FILE;
    memset(fno, 0, sizeof(*fno));
    fno->fattrib = card[i].dir ? AM_DIR : 0;
    fno->fsize = card[i].len;
    snprintf(fno->fname, sizeof(fno->fname), "%s", strrchr(card[i].path, '/') + 1);
    return FR_OK;
}
static int ndirs;                // directories open (f_opendir() minus f_closedir())
FRESULT f_opendir(DIR *dp, const char *path) {
    (void)dp;
    int i = card_find(path);
    if (strcmp(path, "/") && (i < 0 || !card[i].dir))
        return FR_NO_PATH;
    ndirs++;
    return FR_OK;
}
FRESULT f_readdir(DIR *dp, FILINFO *fno) { (void)dp; fno->fname[0] = '\0'; return FR_OK; }
FRESULT f_closedir(DIR *dp) { (void)dp; ndirs--; return FR_OK; }
FRESULT f_mkdir(const char *path) { (void)path; return FR_DENIED; }
FRESULT f_unlink(const char *path) {     // FatFs removes a file or an empty directory alike
    int i = card_find(path);
    if (i < 0)
        return FR_NO_FILE;
    card[i].path[0] = '\0';
    return FR_OK;
}
FRESULT f_rename(const char *path_old, const char *path_new) {
    (void)path_old;
    (void)path_new;
    return FR_DENIED;
}
const char *FRESULT_str(FRESULT i) { (void)i; return "error"; }
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
static uint32_t card_gen = 1;               // bumped: a card pulled and one put back (#446)
uint32_t sdcard_generation(void) { return card_gen; }
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
int shell_write_space(shell_t *sh) { (void)sh; return 1024; }
void shell_job_ready(shell_t *sh) { (void)sh; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }

// --- helpers -------------------------------------------------------------------------------------

#define SECOND 1000000u

static void setup(void) {
    memset(card, 0, sizeof(card));
    fs_init(&fs_stub_backend);          // the helpers on the layer reach this card
    nsyncs = 0;
    sync_result = write_result = FR_OK;
    lseek_limit = 0;
    now = 5 * SECOND;
    card_add("/old", "hello");
}

#include "shell_pipe_stub.h"

static int put(int fd, const char *s, unsigned int at) {
    const unsigned int ofst[2] = {at, 0};
    return sftp_fs_pwrite(fd, (const unsigned char *)s, (int)strlen(s), ofst);
}

// --- tests ---------------------------------------------------------------------------------------

TEST(an_upload_is_synced_once_a_second_has_passed_and_not_before) {
    setup();
    int fd = sftp_fs_open("/up", FA_WRITE | FA_CREATE_ALWAYS);
    CHECK(fd >= 0);
    now += SECOND - 1;
    CHECK_EQ(put(fd, "abc", 0), 3);
    CHECK_EQ(nsyncs, 0);                    // not yet a second since the open
    now += 1;
    CHECK_EQ(put(fd, "def", 3), 3);
    CHECK_EQ(nsyncs, 1);                    // a second since the open
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(nsyncs, 1);                    // close writes the entry itself (f_close())
    CHECK_EQ(card[card_find("/up")].len, 6);
    CHECK(files_busy() == false);
}

// An idle handle on a card since pulled and put back no longer holds the files layer (#446): `sd
// format`, `sd check` and `sd unmount` work; its late close doesn't release a newer holder.
TEST(a_handle_from_an_older_card_no_longer_holds) {
    setup();
    int fd = sftp_fs_open("/up", FA_WRITE | FA_CREATE_ALWAYS);
    CHECK(fd >= 0);
    CHECK(files_busy());
    card_gen++;
    CHECK(!files_busy());
    int fd2 = sftp_fs_open("/up2", FA_WRITE | FA_CREATE_ALWAYS);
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
    int fd = sftp_fs_open("/old", FA_READ | FA_WRITE);
    CHECK(fd >= 0);
    CHECK_EQ(put(fd, "!", 5), 1);                       // 6 bytes now
    card_gen++;
    unsigned char buf[4];
    const unsigned int at0[2] = {0, 0}, at5[2] = {5, 0}, at6[2] = {6, 0};
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at0), -1);
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at5), -1);
    CHECK_EQ(sftp_fs_pread(fd, buf, sizeof(buf), at6), 0);
    CHECK_EQ(put(fd, "x", 0), -1);
    CHECK_EQ(put(fd, "x", 6), -1);
    CHECK_EQ(sftp_fs_ftruncate(fd, 2), -1);
    CHECK_EQ(card[card_find("/old")].len, 6);
    sftp_fs_close(fd);
    CHECK(!files_busy());
}

TEST(writes_within_a_second_cause_no_sync) {
    setup();
    int fd = sftp_fs_open("/up", FA_WRITE | FA_CREATE_ALWAYS);
    CHECK(fd >= 0);
    for (unsigned int i = 0; i < 10; i++) {
        now += SECOND / 20;
        CHECK_EQ(put(fd, "x", i), 1);
    }
    CHECK_EQ(nsyncs, 0);
    // From the open's second on, once a second: the clock counts from the last sync.
    now += SECOND / 2;
    CHECK_EQ(put(fd, "y", 10), 1);
    CHECK_EQ(nsyncs, 1);
    now += SECOND / 2;
    CHECK_EQ(put(fd, "y", 11), 1);
    CHECK_EQ(nsyncs, 1);
    now += SECOND / 2;
    CHECK_EQ(put(fd, "y", 12), 1);
    CHECK_EQ(nsyncs, 2);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

TEST(each_handle_keeps_its_own_clock) {
    setup();
    int a = sftp_fs_open("/a", FA_WRITE | FA_CREATE_ALWAYS);
    now += SECOND / 2;
    int b = sftp_fs_open("/b", FA_WRITE | FA_CREATE_ALWAYS);
    CHECK(a >= 0 && b >= 0 && a != b);
    now += SECOND / 2;
    CHECK_EQ(put(a, "a", 0), 1);
    CHECK_EQ(put(b, "b", 0), 1);
    CHECK_EQ(nsyncs, 1);                    // only a's second is up
    now += SECOND / 2;
    CHECK_EQ(put(b, "b", 1), 1);
    CHECK_EQ(nsyncs, 2);
    CHECK_EQ(sftp_fs_close(a), 0);
    CHECK_EQ(sftp_fs_close(b), 0);
}

TEST(a_handle_reused_after_close_starts_its_clock_at_the_open) {
    setup();
    int fd = sftp_fs_open("/a", FA_WRITE | FA_CREATE_ALWAYS);
    CHECK_EQ(sftp_fs_close(fd), 0);
    now += 10 * SECOND;
    int again = sftp_fs_open("/b", FA_WRITE | FA_CREATE_ALWAYS);
    CHECK_EQ(again, fd);
    CHECK_EQ(put(again, "b", 0), 1);
    CHECK_EQ(nsyncs, 0);                    // the old handle's time doesn't carry over
    CHECK_EQ(sftp_fs_close(again), 0);
}

TEST(a_failed_sync_is_reported_as_a_failed_write) {
    setup();
    int fd = sftp_fs_open("/up", FA_WRITE | FA_CREATE_ALWAYS);
    sync_result = FR_DISK_ERR;
    now += SECOND;
    CHECK_EQ(put(fd, "abc", 0), -1);
    CHECK_EQ(nsyncs, 1);
    sync_result = FR_OK;
    CHECK_EQ(put(fd, "abc", 0), 3);         // the next try within the second: no sync
    CHECK_EQ(nsyncs, 1);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

TEST(a_failed_write_is_reported_and_not_synced) {
    setup();
    int fd = sftp_fs_open("/up", FA_WRITE | FA_CREATE_ALWAYS);
    write_result = FR_DISK_ERR;
    now += SECOND;
    CHECK_EQ(put(fd, "abc", 0), -1);
    CHECK_EQ(nsyncs, 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

TEST(a_read_only_handle_never_syncs) {
    setup();
    int fd = sftp_fs_open("/old", FA_READ);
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
    CHECK_EQ(put(fd, "x", 0), -1);          // FatFs refuses the write: no sync either
    CHECK_EQ(nsyncs, 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(nsyncs, 0);
}

TEST(a_write_at_an_offset_lands_there) {
    setup();
    int fd = sftp_fs_open("/old", FA_READ | FA_WRITE);
    CHECK_EQ(put(fd, "J", 0), 1);
    CHECK_EQ(put(fd, "!", 5), 1);
    CHECK_EQ(card[card_find("/old")].len, 6);
    CHECK_MEM(card[card_find("/old")].data, "Jello!", 6);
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
    CHECK_EQ(nsyncs, 0);
}

// Directory handles: two per session, four in all, and eight handles of either kind in all;
// each close gives its session's place back.
TEST(directory_handles_are_counted_per_session_and_in_all) {
    setup();
    int d = card_add("/d", "");
    card[d].dir = true;
    static fs_dir_t dirs[8];        // the layer's handles, over this test's f_opendir()
    static const char s1, s2, s3;
    CHECK_EQ(sftp_fs_opendir(&dirs[0], "/missing", &s1), -1);
    CHECK_EQ(sftp_fs_opendir(&dirs[0], "/d", &s1), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[1], "/d", &s1), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[2], "/d", &s1), -1);            // the session's two
    CHECK_EQ(sftp_fs_opendir(&dirs[2], "/d", &s2), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[3], "/d", &s2), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[4], "/d", &s3), -1);            // four in all
    CHECK_EQ(sftp_fs_dirs_open(), 4);
    CHECK_EQ(ndirs, 4);
    int fds[8], n = 0;
    while (n < 8 && (fds[n] = sftp_fs_open("/old", FA_READ)) >= 0)
        n++;
    CHECK_EQ(n, 4);                                                 // eight with the files
    CHECK_EQ(sftp_fs_closedir(&dirs[1], &s1), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[4], "/d", &s3), 0);              // the place given back
    CHECK_EQ(sftp_fs_close(fds[--n]), 0);
    CHECK_EQ(sftp_fs_opendir(&dirs[5], "/d", &s1), -1);             // four in all
    CHECK((fds[n] = sftp_fs_open("/old", FA_READ)) >= 0);
    n++;
    CHECK_EQ(sftp_fs_open("/old", FA_READ), -1);                    // eight in all
    CHECK_EQ(sftp_fs_closedir(&dirs[0], &s1), 0);
    CHECK_EQ(sftp_fs_closedir(&dirs[2], &s2), 0);
    CHECK_EQ(sftp_fs_closedir(&dirs[3], &s2), 0);
    CHECK_EQ(sftp_fs_closedir(&dirs[4], &s3), 0);
    CHECK_EQ(sftp_fs_dirs_open(), 0);
    CHECK_EQ(ndirs, 0);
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
    int fd = sftp_fs_open("/old", FA_READ | FA_WRITE);
    char buf[16];
    CHECK_EQ(get_at(fd, buf, 4, 100), 0);
    CHECK_EQ(card[card_find("/old")].len, 5);
    CHECK_EQ(get_at(fd, buf, 4, 5), 0);         // at the end: nothing either
    CHECK_EQ(get_at(fd, buf, 3, 1), 3);
    CHECK_MEM(buf, "ell", 3);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// F115: a seek that stops short (a full card) fails the write instead of landing elsewhere.
TEST(a_short_seek_fails_the_write) {
    setup();
    int fd = sftp_fs_open("/old", FA_READ | FA_WRITE);
    lseek_limit = 3;
    CHECK_EQ(put(fd, "X", 4), -1);
    CHECK_MEM(card[card_find("/old")].data, "hello", 5);
    lseek_limit = 0;
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// F116: a write past the end leaves a gap of zeros, not the card's old contents.
TEST(a_gap_reads_as_zeros) {
    setup();
    int fd = sftp_fs_open("/old", FA_READ | FA_WRITE);
    CHECK_EQ(put(fd, "!", 10), 1);
    CHECK_EQ(card[card_find("/old")].len, 11);
    CHECK_MEM(card[card_find("/old")].data, "hello\0\0\0\0\0!", 11);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// F117: with APPEND every write goes at the end, whatever offset the client sends.
TEST(append_writes_at_the_end) {
    setup();
    int fd = sftp_fs_open("/old", FA_WRITE | FA_OPEN_APPEND);
    CHECK_EQ(put(fd, "!", 0), 1);
    CHECK_EQ(put(fd, "?", 2), 1);
    CHECK_EQ(card[card_find("/old")].len, 7);
    CHECK_MEM(card[card_find("/old")].data, "hello!?", 7);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// F118: EXCL with CREAT fails on a file that exists, and creates one that doesn't.
TEST(exclusive_create) {
    setup();
    int creat = FA_CREATE_NEW | FA_OPEN_ALWAYS;      // wolfSSH's CREAT
    CHECK_EQ(sftp_fs_open("/old", FA_WRITE | creat | SFTP_FS_EXCL), -1);
    CHECK_MEM(card[card_find("/old")].data, "hello", 5);
    int fd = sftp_fs_open("/new", FA_WRITE | creat | SFTP_FS_EXCL);
    CHECK(fd >= 0);
    CHECK(card_find("/new") >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    fd = sftp_fs_open("/old", FA_WRITE | creat);     // without EXCL: opens it
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// EXCL without CREAT creates nothing, so a read-only open can't make a file anywhere, a
// protected path included (fuzz_sftp_fs, found on #683).
TEST(exclusive_without_create_creates_nothing) {
    setup();
    CHECK_EQ(sftp_fs_open("/var/conf/x", FA_READ | SFTP_FS_EXCL), -1);
    CHECK_EQ(card_find("/var/conf/x"), -1);
    CHECK_EQ(sftp_fs_open("/new", FA_READ | SFTP_FS_EXCL), -1);
    CHECK_EQ(card_find("/new"), -1);
    int fd = sftp_fs_open("/old", FA_READ | SFTP_FS_EXCL);  // an existing file opens as READ
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// F119: REMOVE takes files only, RMDIR directories only.
TEST(remove_and_rmdir_check_the_type) {
    setup();
    int d = card_add("/dir", "");
    card[d].dir = true;
    CHECK(sftp_fs_remove("/dir") != 0);
    CHECK(card_find("/dir") >= 0);
    CHECK(sftp_fs_rmdir("/old") != 0);
    CHECK(card_find("/old") >= 0);
    CHECK_EQ(sftp_fs_remove("/old"), 0);
    CHECK_EQ(sftp_fs_rmdir("/dir"), 0);
    CHECK(card_find("/old") < 0 && card_find("/dir") < 0);
}

// --- SETSTAT and FSETSTAT (#676) ----------------------------------------------------------------

#define T_2025 1764590405u          // 2025-12-01 12:00:05 UTC
#define FDATE_2025 ((2025 - 1980) << 9 | 12 << 5 | 1)
#define FTIME_2025 (12 << 11 | 0 << 5 | 5 / 2)

TEST(settime_sets_the_modification_time) {
    setup();
    CHECK_EQ(sftp_fs_settime("/old", T_2025), 0);
    CHECK_EQ(card[card_find("/old")].fdate, FDATE_2025);
    CHECK_EQ(card[card_find("/old")].ftime, FTIME_2025);
    CHECK_EQ(sftp_fs_settime("/missing", T_2025), -1);
    // A time FAT can't hold: accepted, the date left (as tar does; scp -p would say "Failure").
    CHECK_EQ(sftp_fs_settime("/old", 100), 0);
    CHECK_EQ(card[card_find("/old")].fdate, FDATE_2025);
    int fd = sftp_fs_open("/old", FA_WRITE);
    int syncs = nsyncs;
    CHECK_EQ(sftp_fs_fsettime(fd, 1), 0);
    CHECK_EQ(nsyncs, syncs);                                // nothing to do: not even a sync
    CHECK_EQ(card[card_find("/old")].fdate, FDATE_2025);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// A handle's file is synced first, so the close (which stamps a modified file) leaves the time.
TEST(fsettime_syncs_then_sets_the_time) {
    setup();
    int fd = sftp_fs_open("/up", FA_WRITE | FA_CREATE_ALWAYS);
    CHECK_EQ(put(fd, "abc", 0), 3);
    CHECK_EQ(nsyncs, 0);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), 0);
    CHECK_EQ(nsyncs, 1);
    CHECK_EQ(card[card_find("/up")].fdate, FDATE_2025);
    CHECK_EQ(sftp_fs_close(fd), 0);
    sync_result = FR_DISK_ERR;
    fd = sftp_fs_open("/up", FA_WRITE);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025 + 86400), -1);    // a failed sync fails it
    CHECK_EQ(card[card_find("/up")].fdate, FDATE_2025);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), -1);            // closed
}

TEST(truncate_cuts_or_extends_with_zeros) {
    setup();
    CHECK_EQ(sftp_fs_truncate("/old", 2), 0);
    CHECK_EQ(card[card_find("/old")].len, 2);
    CHECK_EQ(sftp_fs_truncate("/old", 4), 0);
    CHECK_MEM(card[card_find("/old")].data, "he\0\0", 4);
    CHECK_EQ(sftp_fs_truncate("/missing", 0), -1);
    CHECK(card_find("/missing") < 0);                       // not created
    CHECK_EQ(sftp_fs_truncate("/old", 1ull << 32), -1);     // 4 GiB: far past the gap allowed
    // The gap a write may leave, and no more (the card's model stops at 256 bytes, so the
    // refusal must come before any seek or write).
    CHECK_EQ(sftp_fs_truncate("/old", 4 + SFTP_FS_GAP_MAX + 1), -1);
    CHECK_EQ(card[card_find("/old")].len, 4);
    CHECK(files_busy() == false);                           // its handle is closed
}

TEST(ftruncate_needs_a_handle_open_for_writing) {
    setup();
    int fd = sftp_fs_open("/old", FA_READ);
    CHECK_EQ(sftp_fs_ftruncate(fd, 1), -1);
    CHECK_EQ(sftp_fs_ftruncate(fd, 9), -1);                 // nor extended
    CHECK_EQ(card[card_find("/old")].len, 5);
    CHECK_EQ(sftp_fs_close(fd), 0);
    fd = sftp_fs_open("/old", FA_READ | FA_WRITE);
    CHECK_EQ(sftp_fs_ftruncate(fd, 1), 0);
    CHECK_EQ(card[card_find("/old")].len, 1);
    CHECK_EQ(sftp_fs_close(fd), 0);
}

// Owner and permissions: accepted and ignored, but only for a path that exists and may change.
TEST(setstat_checks_the_path) {
    setup();
    card_add("/sys/x", "s");
    CHECK_EQ(sftp_fs_setstat_check("/old"), 0);
    CHECK_EQ(sftp_fs_setstat_check("/missing"), -1);
    CHECK_EQ(sftp_fs_setstat_check("/sys/x"), -1);
    CHECK_EQ(sftp_fs_settime("/sys/x", T_2025), -1);
    CHECK_EQ(card[card_find("/sys/x")].fdate, 0);
    CHECK_EQ(sftp_fs_truncate("/sys/x", 0), -1);
    int fd = sftp_fs_open("/sys/x", FA_READ);               // reading is allowed
    CHECK(fd >= 0);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), -1);
    CHECK_EQ(sftp_fs_fsettime(fd, T_2025), -1);
    CHECK_EQ(sftp_fs_fsettime(fd, 1), -1);                  // refused before the date's check
    CHECK_EQ(sftp_fs_ftruncate(fd, 0), -1);
    CHECK_EQ(sftp_fs_ftruncate(fd, 9), -1);
    CHECK_EQ(card[card_find("/sys/x")].fdate, 0);
    CHECK_EQ(card[card_find("/sys/x")].len, 1);
    CHECK_EQ(sftp_fs_close(fd), 0);
    fd = sftp_fs_open("/old", FA_READ);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), 0);
    CHECK_EQ(sftp_fs_close(fd), 0);
    CHECK_EQ(sftp_fs_fsetstat_check(fd), -1);
    CHECK_EQ(sftp_fs_fsetstat_check(-1), -1);
}

// The root has no entry: FatFs's f_stat() refuses it, and so do SETSTAT and RMDIR, though the
// layer's fs_stat() answers it (a directory, unnamed).
TEST(the_root_is_no_entry_to_change) {
    setup();
    CHECK_EQ(sftp_fs_setstat_check("/"), -1);
    CHECK_EQ(sftp_fs_settime("/", T_2025), -1);
    CHECK(sftp_fs_rmdir("/") != 0);
    CHECK(sftp_fs_remove("/") != 0);
    CHECK_EQ(ndirs, 0);
}

TEST_MAIN(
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
    RUN(append_writes_at_the_end);
    RUN(exclusive_create);
    RUN(exclusive_without_create_creates_nothing);
    RUN(remove_and_rmdir_check_the_type);
    RUN(settime_sets_the_modification_time);
    RUN(fsettime_syncs_then_sets_the_time);
    RUN(truncate_cuts_or_extends_with_zeros);
    RUN(ftruncate_needs_a_handle_open_for_writing);
    RUN(setstat_checks_the_path);
    RUN(the_root_is_no_entry_to_change);
)
