// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sh <file>`'s card reader (src/files/script_fs.c) on real FatFs: the file layer's FatFs
// backend (src/fs/fs_fat.c) over the host-compiled ff.c, on an exFAT RAM disk
// (tests/fsck_disk.c). The reader is taken from the command: script_command() is stood in for,
// and keeps the script_fs_t the command passes it. What it reads, the FRESULT its failures are
// worded from, and the identity script.c compares between two reads (decision 23: the first
// data cluster over FatFs, with the size and the time FatFs keeps to 2 s).

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "core/heaptag.h"

#include "files/files.h"
#include "files/holds.h"
#include "files/script_fs.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_fat.h"
#include "fsck_disk.h"
#include "shell/script.h"
#include "shell/shell.h"
#include "time/timeconv.h"
#include "test.h"

// --- what script_fs.c needs around it -------------------------------------------------------

// The FRESULT itself, so that a check sees the result files_error() would word.
const char *files_error(FRESULT fr) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "FatFs error %d", fr);
    return buf;
}

static bool mount_ok = true;
bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return mount_ok;
}

static uint32_t card_gen = 7;
uint32_t sdcard_generation(void) {
    return card_gen;
}
files_card_t files_card(void) {
    return card_gen;
}

// files.c's rule, stood in for: the shell each read asked for.
static const shell_t *cred_sh;
static unsigned cred_asks;
const fs_cred_t *files_cred(const shell_t *s) {
    cred_sh = s;
    cred_asks++;
    return &FS_USER;
}

static char said[512];
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said, sizeof(said), fmt, ap);
    va_end(ap);
}

// The command's reader: what run_sh() passes to script_command().
static const script_fs_t *reader;
void script_command(shell_t *sh, int argc, char **argv, const script_fs_t *fs) {
    (void)sh, (void)argc, (void)argv;
    reader = fs;
}

// --- helpers --------------------------------------------------------------------------------

static shell_t sh;
static fsck_disk_t *disk;

static void put(const char *path, const char *text) {
    FIL f;
    UINT bw;
    CHECK(f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    CHECK(f_write(&f, text, (UINT)strlen(text), &bw) == FR_OK);
    CHECK(f_close(&f) == FR_OK);
}

// `path`'s FAT date and time, as f_utime() sets them.
static void date(const char *path, WORD fdate, WORD ftime) {
    FILINFO fi = { .fdate = fdate, .ftime = ftime };
    CHECK(f_utime(path, &fi) == FR_OK);
}

// What FatFs itself says of `path`: its first data cluster and its date.
static void fat_view(const char *path, uint32_t *cluster, FILINFO *fi) {
    FIL f;
    CHECK(f_open(&f, path, FA_READ) == FR_OK);
    *cluster = (uint32_t)f.obj.sclust;
    CHECK(f_close(&f) == FR_OK);
    CHECK(f_stat(path, fi) == FR_OK);
}

static void card(void) {
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_EXFAT, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    fs_init(&fs_fat_backend);           // a mount: a new card to the layer
    memset(&sh, 0, sizeof(sh));
    strcpy(sh.cwd, "/");
    mount_ok = true;
    static char name[] = "sh", file[] = "x";
    char *argv[] = { name, file, NULL };
    reader = NULL;
    script_commands[0].runv(&sh, 2, argv);
    CHECK(reader != NULL);
}

static void card_end(void) {
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

static char buf[300];
static const char *why;

static int read_at(const char *path, uint32_t off, script_id_t *id) {
    why = NULL;
    memset(buf, 0, sizeof(buf));
    return reader->read_at(&sh, path, off, buf, sizeof(buf) - 1, id, &why);
}

// --- tests ----------------------------------------------------------------------------------

TEST(reads_from_an_offset) {
    card();
    put("/s.sh", "echo one\necho two\n");
    script_id_t id;
    CHECK_EQ(read_at("/s.sh", 0, &id), 18);
    CHECK(!strcmp(buf, "echo one\necho two\n"));
    CHECK_EQ(read_at("/s.sh", 9, &id), 9);
    CHECK(!strcmp(buf, "echo two\n"));
    CHECK_EQ(read_at("/s.sh", 18, &id), 0);         // the end
    CHECK_EQ(read_at("/s.sh", 500, &id), 0);        // past it: no error
    CHECK(why == NULL);
    card_end();
}

// The identity's parts as FatFs has them: the card, the first data cluster (0 while the file is
// empty), the size, and the time made from the FAT date and time.
TEST(the_identity_is_the_card_the_cluster_the_size_and_the_time) {
    card();
    put("/s.sh", "echo hi\n");
    date("/s.sh", (WORD)((46 << 9) | (12 << 5) | 13), (WORD)((10 << 11) | (20 << 5) | 15));
    uint32_t cluster;
    FILINFO fi;
    fat_view("/s.sh", &cluster, &fi);
    script_id_t id;
    memset(&id, 0xA5, sizeof(id));
    CHECK_EQ(read_at("/s.sh", 0, &id), 8);
    CHECK_EQ(id.card, card_gen);
    CHECK(cluster != 0);
    CHECK_EQ(id.ino, cluster);
    CHECK_EQ(id.gen, 0u);
    CHECK_EQ(id.size, 8u);
    // 2026-12-13 10:20:30 UTC, the FAT date's own fields.
    CHECK_EQ(id.mtime, timeconv_from_tm(126, 11, 13, 10, 20, 30));
    put("/empty.sh", "");
    CHECK_EQ(read_at("/empty.sh", 0, &id), 0);
    CHECK_EQ(id.ino, 0u);                           // no cluster yet
    CHECK_EQ(id.size, 0u);
    card_end();
}

// script.c's rule: two reads that see the same identity (memcmp) read the same file. The same
// file unchanged is the same; saved again with another date, or another size, or as another
// file, it isn't; an edit at the same size, cluster and date (within FatFs's 2 s) is not seen,
// as before (the lines are checked again).
TEST(the_same_file_is_the_same_identity_and_a_change_is_not) {
    card();
    WORD d = (WORD)((46 << 9) | (12 << 5) | 13), t = (WORD)((10 << 11) | (20 << 5) | 15);
    put("/s.sh", "echo aa\n");
    date("/s.sh", d, t);
    script_id_t a, b;
    memset(&a, 0x11, sizeof(a));
    memset(&b, 0x22, sizeof(b));
    CHECK_EQ(read_at("/s.sh", 0, &a), 8);
    CHECK_EQ(read_at("/s.sh", 4, &b), 4);
    CHECK(!memcmp(&a, &b, sizeof(a)));              // unchanged, whatever the offset

    // Rewritten in place, same size, same date: the same identity.
    FIL f;
    UINT bw;
    CHECK(f_open(&f, "/s.sh", FA_WRITE) == FR_OK);
    CHECK(f_write(&f, "echo bb\n", 8, &bw) == FR_OK);
    CHECK(f_close(&f) == FR_OK);
    date("/s.sh", d, t);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(!strcmp(buf, "echo bb\n"));
    CHECK(!memcmp(&a, &b, sizeof(a)));

    // Two seconds later (FAT's step): another identity, and back again the same.
    date("/s.sh", d, (WORD)(t + 1));
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(memcmp(&a, &b, sizeof(a)));
    CHECK_EQ(b.mtime, a.mtime + 2);
    date("/s.sh", d, t);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(!memcmp(&a, &b, sizeof(a)));

    // Another size, the same date.
    put("/s.sh", "echo ccc\n");
    date("/s.sh", d, t);
    CHECK_EQ(read_at("/s.sh", 0, &b), 9);
    CHECK(memcmp(&a, &b, sizeof(a)));
    CHECK_EQ(b.size, 9u);

    // Another file at the same size and date: its own cluster.
    put("/t.sh", "echo aa\n");
    date("/t.sh", d, t);
    CHECK_EQ(read_at("/t.sh", 0, &b), 8);
    CHECK(b.ino != a.ino);
    CHECK(memcmp(&a, &b, sizeof(a)));

    // The same file on another card (a mount since): another identity.
    put("/s.sh", "echo aa\n");
    date("/s.sh", d, t);
    CHECK_EQ(read_at("/s.sh", 0, &a), 8);
    card_gen++;
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(memcmp(&a, &b, sizeof(a)));
    CHECK_EQ(b.card, a.card + 1);
    card_end();
}

// The failures, each the FRESULT f_stat(), f_open() or f_read() gave, so files_error()'s words.
TEST(failures_keep_their_results) {
    card();
    CHECK(f_mkdir("/dir") == FR_OK);
    script_id_t id;
    CHECK_EQ(read_at("/none.sh", 0, &id), -1);
    CHECK(!strcmp(why, "FatFs error 4"));           // FR_NO_FILE: "no such file"
    CHECK_EQ(read_at("/nodir/s.sh", 0, &id), -1);
    CHECK(!strcmp(why, "FatFs error 5"));           // FR_NO_PATH: "no such directory"
    CHECK_EQ(read_at("/dir", 0, &id), -1);
    CHECK(!strcmp(why, "is a directory"));
    CHECK_EQ(read_at("/", 0, &id), -1);             // the root: f_stat() has no entry for it
    CHECK(!strcmp(why, "FatFs error 6"));           // FR_INVALID_NAME: "invalid name"
    // A ':' was FatFs's drive prefix (FR_INVALID_DRIVE); "invalid name" now (decision 25).
    CHECK_EQ(read_at("/a:b.sh", 0, &id), -1);
    CHECK(!strcmp(why, "FatFs error 6"));
    char longname[300] = "/";
    memset(longname + 1, 'x', 260);                 // over 255: FR_INVALID_NAME as before
    CHECK_EQ(read_at(longname, 0, &id), -1);
    CHECK(!strcmp(why, "FatFs error 6"));

    // A file open to write elsewhere: FatFs's lock (the layer's table first) says FR_LOCKED.
    put("/w.sh", "echo\n");
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_USER, "/w.sh", FS_O_WRITE), FS_OK);
    CHECK_EQ(read_at("/w.sh", 0, &id), -1);
    CHECK(!strcmp(why, "FatFs error 16"));          // FR_LOCKED: "in use by another command"
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(read_at("/w.sh", 0, &id), 5);

    // A read the card fails: FR_DISK_ERR.
    put("/s.sh", "echo hi\n");
    fsck_disk_unmount();
    CHECK(fsck_disk_mount(disk));               // nothing cached
    fs_init(&fs_fat_backend);
    fsck_disk_reads_left = 0;
    CHECK_EQ(read_at("/s.sh", 0, &id), -1);
    fsck_disk_reads_left = -1;
    CHECK(!strcmp(why, "FatFs error 1"));
    card_end();
}

// Each read opens as the shell the script runs in (files_cred(sh)), and holds nothing after.
TEST(reads_as_the_scripts_shell) {
    card();
    put("/s.sh", "echo\n");
    script_id_t id;
    cred_sh = NULL;
    cred_asks = 0;
    CHECK_EQ(read_at("/s.sh", 0, &id), 5);
    CHECK(cred_sh == &sh);
    CHECK_EQ(cred_asks, 1u);
    fs_file_t w;                                    // nothing held: it can be written
    CHECK_EQ(fs_open(&w, &FS_USER, "/s.sh", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_close(&w), FS_OK);
    card_end();
}

TEST(resolve_against_the_working_directory) {
    card();
    char path[SCRIPT_PATH_MAX];
    strcpy(sh.cwd, "/dir");
    CHECK(reader->resolve(&sh, "s.sh", path, sizeof(path)));
    CHECK(!strcmp(path, "/dir/s.sh"));
    said[0] = '\0';
    char tiny[8];
    CHECK(!reader->resolve(&sh, "long-name.sh", tiny, sizeof(tiny)));
    CHECK(!strcmp(said, "sh: path too long\n"));
    mount_ok = false;
    CHECK(!reader->resolve(&sh, "s.sh", path, sizeof(path)));
    card_end();
}

TEST_MAIN(
    RUN(reads_from_an_offset);
    RUN(the_identity_is_the_card_the_cluster_the_size_and_the_time);
    RUN(the_same_file_is_the_same_identity_and_a_change_is_not);
    RUN(failures_keep_their_results);
    RUN(reads_as_the_scripts_shell);
    RUN(resolve_against_the_working_directory);
)
