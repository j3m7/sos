// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sh <file>`'s card reader (src/files/script_fs.c) through the file layer, over its card in
// memory (src/fs/fs_mem.c, which answers as FatFs on exFAT) and, as its twin, over ext4. The
// reader is taken from the command: script_command() is stood in for, and keeps the script_fs_t
// the command passes it. What it reads, the code its failures are worded from, and the identity
// script.c compares between two reads (decision 23: the file's id as fs_file_id() gives it, the
// first data cluster over FatFs and the inode and generation over ext4, with the size and the
// time).

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"

#include "files/files.h"
#include "files/holds.h"
#include "files/script_fs.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/script.h"
#include "shell/shell.h"
#include "time/timeconv.h"
#include "test.h"

// --- what script_fs.c needs around it -------------------------------------------------------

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

static void put(const char *path, const char *text) {
    CHECK_EQ(fs_mem_put(path, text, strlen(text)), FS_OK);
}

// `path`'s modification time, set beside the reader.
static void date(const char *path, int64_t mtime) {
    CHECK_EQ(fs_set_times(&FS_SYSTEM, path, mtime), FS_OK);
}

// What the backend itself says of `path`: its id (fs_file_id()).
static fs_id_t backend_id(const char *path) {
    fs_file_t f;
    fs_id_t id = { 0 };
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, path, FS_O_READ), FS_OK);
    CHECK_EQ(fs_file_id(&f, &id), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    return id;
}

static void card(void) {
    fs_mem_reset();
    fs_init(fs_mem_own_lock(false));    // a mount: a new card to the layer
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

// 2026-12-13 10:20:30 UTC: a time FAT keeps exactly (an even second).
#define WHEN timeconv_from_tm(126, 11, 13, 10, 20, 30)

// The identity's parts as the backend has them: the card, the file's id (over FatFs the first
// data cluster, 0 while the file is empty, and gen 0; over ext4 the inode and its generation),
// the size, and the time.
TEST(the_identity_is_the_card_the_cluster_the_size_and_the_time) {
    card();
    put("/s.sh", "echo hi\n");
    date("/s.sh", WHEN);
    fs_id_t fid = backend_id("/s.sh");
    script_id_t id;
    memset(&id, 0xA5, sizeof(id));
    CHECK_EQ(read_at("/s.sh", 0, &id), 8);
    CHECK_EQ(id.card, card_gen);
    CHECK(fid.ino != 0);
    CHECK_EQ(id.ino, fid.ino);
    CHECK_EQ(id.gen, fid.gen);
#ifndef SOS_EXT4_TWIN_TEST
    CHECK_EQ(id.gen, 0u);
#endif
    CHECK_EQ(id.size, 8u);
    CHECK_EQ(id.mtime, WHEN);
    put("/empty.sh", "");
    CHECK_EQ(read_at("/empty.sh", 0, &id), 0);
#ifdef SOS_EXT4_TWIN_TEST
    CHECK(id.ino != 0 && id.ino != fid.ino);        // an inode from the start
#else
    CHECK_EQ(id.ino, 0u);                           // no cluster yet
#endif
    CHECK_EQ(id.size, 0u);
    card_end();
}

// script.c's rule: two reads that see the same identity (memcmp) read the same file. The same
// file unchanged is the same; saved again with another date, or another size, or as another
// file, it isn't; an edit at the same size, id and date is not seen, as before (the lines are
// checked again).
TEST(the_same_file_is_the_same_identity_and_a_change_is_not) {
    card();
    put("/s.sh", "echo aa\n");
    date("/s.sh", WHEN);
    script_id_t a, b;
    memset(&a, 0x11, sizeof(a));
    memset(&b, 0x22, sizeof(b));
    CHECK_EQ(read_at("/s.sh", 0, &a), 8);
    CHECK_EQ(read_at("/s.sh", 4, &b), 4);
    CHECK(!memcmp(&a, &b, sizeof(a)));              // unchanged, whatever the offset

    // Rewritten in place, same size, same date: the same identity.
    fs_file_t f;
    size_t bw;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/s.sh", FS_O_WRITE), FS_OK);
    CHECK_EQ(fs_write(&f, "echo bb\n", 8, &bw), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    date("/s.sh", WHEN);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(!strcmp(buf, "echo bb\n"));
    CHECK(!memcmp(&a, &b, sizeof(a)));

    // Two seconds later (FAT's step): another identity, and back again the same.
    date("/s.sh", WHEN + 2);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(memcmp(&a, &b, sizeof(a)));
    CHECK_EQ(b.mtime, a.mtime + 2);
    date("/s.sh", WHEN);
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(!memcmp(&a, &b, sizeof(a)));

    // Another size, the same date.
    put("/s.sh", "echo ccc\n");
    date("/s.sh", WHEN);
    CHECK_EQ(read_at("/s.sh", 0, &b), 9);
    CHECK(memcmp(&a, &b, sizeof(a)));
    CHECK_EQ(b.size, 9u);

    // Another file at the same size and date: its own id.
    put("/t.sh", "echo aa\n");
    date("/t.sh", WHEN);
    CHECK_EQ(read_at("/t.sh", 0, &b), 8);
    CHECK(b.ino != a.ino);
    CHECK(memcmp(&a, &b, sizeof(a)));

    // The same file on another card (a mount since): another identity.
    put("/s.sh", "echo aa\n");
    date("/s.sh", WHEN);
    CHECK_EQ(read_at("/s.sh", 0, &a), 8);
    card_gen++;
    CHECK_EQ(read_at("/s.sh", 0, &b), 8);
    CHECK(memcmp(&a, &b, sizeof(a)));
    CHECK_EQ(b.card, a.card + 1);
    card_end();
}

// The failures, in fs_strerror()'s words.
TEST(failures_keep_their_results) {
    card();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/dir"), FS_OK);
    script_id_t id;
    CHECK_EQ(read_at("/none.sh", 0, &id), -1);
    CHECK(!strcmp(why, "no such file"));
    CHECK_EQ(read_at("/nodir/s.sh", 0, &id), -1);
    CHECK(!strcmp(why, "no such directory"));
    CHECK_EQ(read_at("/dir", 0, &id), -1);
    CHECK(!strcmp(why, "is a directory"));
    CHECK_EQ(read_at("/", 0, &id), -1);             // the root: FatFs's f_stat() had no entry
    CHECK(!strcmp(why, "invalid name"));
    // A ':' was FatFs's drive prefix (FR_INVALID_DRIVE); "invalid name" now (decision 25).
    CHECK_EQ(read_at("/a:b.sh", 0, &id), -1);
    CHECK(!strcmp(why, "invalid name"));
    char longname[300] = "/";
    memset(longname + 1, 'x', 260);                 // over 255 (decision 16)
    CHECK_EQ(read_at(longname, 0, &id), -1);
    CHECK(!strcmp(why, "name too long"));

    // A file open to write elsewhere: the layer's table says FS_BUSY.
    put("/w.sh", "echo\n");
    fs_file_t w;
    CHECK_EQ(fs_open(&w, &FS_USER, "/w.sh", FS_O_WRITE), FS_OK);
    CHECK_EQ(read_at("/w.sh", 0, &id), -1);
    CHECK(!strcmp(why, "in use by another command"));
    CHECK_EQ(fs_close(&w), FS_OK);
    CHECK_EQ(read_at("/w.sh", 0, &id), 5);

    // A read the card fails: FS_IO.
    put("/s.sh", "echo hi\n");
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    CHECK_EQ(read_at("/s.sh", 0, &id), -1);
    CHECK(!strcmp(why, "the card failed a read or write (sd shows the counts)"));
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
