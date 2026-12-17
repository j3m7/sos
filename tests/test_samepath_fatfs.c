// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Moving a directory into itself (#492, audit F058/F059/F078), on real FatFs (ff.c built for the
// host) over an exFAT RAM disk. FatFs's f_rename("/a", "/a/b") returns FR_OK and loses the tree;
// src/files/samepath.c compares paths by the names the card stores (case, trailing dots), and mv
// (src/files/files.c) and SFTP rename (src/ssh/sftp_fs.c), run here for real, refuse it before
// FatFs sees it. sos.rename (src/lua/lua_host.c, core 0) asks the same samepath_move(); it has
// no host build.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "files/files.h"
#include "files/path.h"
#include "files/samepath.h"
#include "files/sdcard.h"
#include "shell/shell.h"
#include "ssh/sftp_fs.h"
#include "fs/fat/dirtable_ff.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#include "test.h"

// --- what files.c and sftp_fs.c use besides FatFs -----------------------------------------------

static char out[2048];
static size_t out_len;
static int failed_calls;

uint64_t time_us_64(void) {
    return 0;
}

const char *FRESULT_str(FRESULT i) {
    (void)i;
    return "error";
}
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return 1; }

void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    if (out_len + len >= sizeof(out))
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    shell_write(sh, buf, len);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_write(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_write(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    failed_calls++;
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#include "shell_pipe_stub.h"

int shell_write_space(shell_t *sh) { (void)sh; return 1024; }

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (int steps = 1; step(sh, arg, false); steps++)
        if (steps >= 100000) {
            CHECK(!"the job never ended");
            return;
        }
}

// --- helpers -------------------------------------------------------------------------------------

#define SECTORS (1u << 18)      // 128 MB

static const shell_io_t io_console = {.name = "console", .console = true};
static shell_t sh;

static bool exists(const char *path) {
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK;
}

// The name the card stores for the entry in the root named `name` in any spelling, as a listing
// shows it.
static const char *stored(const char *name) {
    static FILINFO fi;
    DIR d;
    if (f_opendir(&d, "/") != FR_OK)
        return "(none)";
    while (f_readdir(&d, &fi) == FR_OK && fi.fname[0])
        if (!strcasecmp(fi.fname, name)) {
            f_closedir(&d);
            return fi.fname;
        }
    f_closedir(&d);
    return "(none)";
}

// `mv`/`cp` with two words, as the shell runs it (cwd as given); returns its output.
static const char *run(const char *cmd, const char *cwd, const char *a, const char *b) {
    out_len = 0;
    out[0] = '\0';
    snprintf(sh.cwd, sizeof(sh.cwd), "%s", cwd);
    char w0[8], w1[128], w2[128];
    snprintf(w0, sizeof(w0), "%s", cmd);
    snprintf(w1, sizeof(w1), "%s", a);
    snprintf(w2, sizeof(w2), "%s", b);
    char *argv[] = {w0, w1, w2, NULL};
    for (const shell_cmd_t *c = files_commands; c->name; c++)
        if (!strcmp(c->name, cmd)) {
            c->runv(&sh, 3, argv);
            return out;
        }
    CHECK(!"no such command");
    return out;
}

// The tree every test starts from: /a/x/f, /docs/n.txt, /d, /other, /LongDirectoryName/f.
static fsck_disk_t *card(BYTE fmt) {
    fsck_disk_t *d = fsck_disk_format(SECTORS, fmt, 1, 0);
    CHECK(d != NULL);
    CHECK(fsck_disk_mount(d));
    CHECK(f_mkdir("/a") == FR_OK && f_mkdir("/a/x") == FR_OK);
    CHECK(fsck_disk_put_file("/a/x/f", 100, 1));
    CHECK(f_mkdir("/docs") == FR_OK);
    CHECK(fsck_disk_put_file("/docs/n.txt", 50, 2));
    CHECK(f_mkdir("/d") == FR_OK && f_mkdir("/other") == FR_OK);
    CHECK(f_mkdir("/LongDirectoryName") == FR_OK);
    CHECK(fsck_disk_put_file("/LongDirectoryName/f", 10, 3));
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    failed_calls = 0;
    return d;
}

static bool tree_intact(void) {
    return exists("/a/x/f") && exists("/docs/n.txt") && exists("/d") &&
           exists("/LongDirectoryName/f");
}

// --- tests ---------------------------------------------------------------------------------------

// Why the check exists: FatFs itself takes the rename and loses the directory.
static void fatfs_loses_the_tree(BYTE fmt) {
    fsck_disk_t *d = card(fmt);
    CHECK_EQ(f_rename("/a", "/a/b"), FR_OK);
    CHECK(!exists("/a"));
    CHECK(!exists("/a/x/f"));
    fsck_disk_unmount();
    fsck_disk_free(d);
}

static void samepath_cases(BYTE fmt) {
    fsck_disk_t *d = card(fmt);
    CHECK_EQ(samepath_move("/a", "/a/b"), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move("/a", "/a/x/y"), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move("/a", "/a/x"), SAMEPATH_INSIDE);         // an existing subdirectory
    CHECK_EQ(samepath_move("/a", "/A/b"), SAMEPATH_INSIDE);         // another case
    CHECK_EQ(samepath_move("/a", "/a./b"), SAMEPATH_INSIDE);        // a trailing dot
    CHECK_EQ(samepath_move("/A", "/a/b"), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move("/", "/x"), SAMEPATH_INSIDE);
    CHECK_EQ(samepath_move("/d", "/d"), SAMEPATH_SAME);
    CHECK_EQ(samepath_move("/D", "/d"), SAMEPATH_RESPELLED);        // FatFs: a no-op rename
    CHECK_EQ(samepath_move("/docs", "/Docs"), SAMEPATH_RESPELLED);
    CHECK_EQ(samepath_move("/docs/n.txt", "/DOCS/N.TXT"), SAMEPATH_RESPELLED);
    CHECK_EQ(samepath_move("/docs/n.txt", "/DOCS/n.txt"), SAMEPATH_SAME);
    CHECK_EQ(samepath_move("/a", "/other/a"), SAMEPATH_APART);
    CHECK_EQ(samepath_move("/a", "/ab"), SAMEPATH_APART);           // a prefix, not a parent
    CHECK_EQ(samepath_move("/docs/n.txt", "/docs/n.txt/x"), SAMEPATH_APART);   // below a file
    CHECK_EQ(f_rename("/docs/n.txt", "/docs/n.txt/x"), FR_NO_PATH);         // ...FatFs says why
    CHECK_EQ(samepath_move("/nosuch", "/nosuch/x"), SAMEPATH_APART);    // f_rename says why
    char longp[300] = "/a/";
    memset(longp + 3, 'z', sizeof(longp) - 4);
    longp[sizeof(longp) - 1] = '\0';
    CHECK_EQ(samepath_move("/a", longp), SAMEPATH_TOO_LONG);
    char st[256], st2[256];
    CHECK(samepath_stored("/DOCS/N.TXT", st, sizeof(st)) &&
          samepath_stored("/docs/n.txt", st2, sizeof(st2)) && !strcmp(st, st2));
    CHECK(samepath_stored("/Docs/new/x", st, sizeof(st)) &&
          samepath_stored("/docs", st2, sizeof(st2)) && !strncmp(st, st2, strlen(st2)) &&
          !strcmp(st + strlen(st2), "/new/x"));                     // the missing part as typed
    CHECK(samepath_stored("/", st, sizeof(st)) && !strcmp(st, "/"));
    FILINFO fi;
    CHECK(f_stat("/LongDirectoryName", &fi) == FR_OK);
    CHECK(fi.altname[0] == '\0');                                  // exFAT keeps no 8.3 names
    CHECK(tree_intact());
    fsck_disk_unmount();
    fsck_disk_free(d);
}

static void mv_refuses_and_renames_in_place(BYTE fmt) {
    fsck_disk_t *d = card(fmt);
    CHECK(!strcmp(run("mv", "/", "/a", "/a/b"), "mv: /a: can't move a directory into itself\n"));
    CHECK(!strcmp(run("mv", "/", "a", "A/b"), "mv: a: can't move a directory into itself\n"));
    CHECK(!strcmp(run("mv", "/", "a", "a./b"), "mv: a: can't move a directory into itself\n"));
    CHECK(!strcmp(run("mv", "/", "a", "a/x"), "mv: a: can't move a directory into itself\n"));
    CHECK(!strcmp(run("mv", "/", "d", "d"), "mv: d: source and destination are the same\n"));
    CHECK(!strcmp(run("mv", "/a", "/a", "."), "mv: /a: source and destination are the same\n"));
    CHECK(!strcmp(run("mv", "/a/x", "/a", ".."), "mv: /a: source and destination are the same\n"));
    CHECK_EQ(failed_calls, 7);
    CHECK(strstr(run("mv", "/", "docs/n.txt", "docs/n.txt/x"), "into itself") == NULL);
    CHECK_EQ(failed_calls, 8);                                      // FatFs's own error
    CHECK(tree_intact());
    // A case-only rename of a directory: in place, not into itself.
    CHECK(!strcmp(run("mv", "/", "docs", "Docs"), ""));
    CHECK(!strcmp(stored("docs"), "Docs"));
    CHECK(exists("/Docs/n.txt") && !exists("/Docs/docs"));
    CHECK(!strcmp(run("mv", "/", "LongDirectoryName", "longdirectoryNAME"), ""));
    CHECK(!strcmp(stored("longdirectoryname"), "longdirectoryNAME"));
    CHECK(exists("/longdirectoryname/f"));
    // Into another directory still works.
    CHECK(!strcmp(run("mv", "/", "a", "other"), ""));
    CHECK(exists("/other/a/x/f") && !exists("/a"));
    CHECK_EQ(failed_calls, 8);
    // cp onto itself under another spelling is the same file.
    CHECK(!strcmp(run("cp", "/", "/Docs/n.txt", "/DOCS/N.TXT"),
                  "cp: source and destination are the same\n"));
    CHECK(exists("/docs/n.txt"));
    fsck_disk_unmount();
    fsck_disk_free(d);
}

static void sftp_rename(BYTE fmt) {
    fsck_disk_t *d = card(fmt);
    CHECK_EQ(sftp_fs_rename("/a", "/a/b"), -1);
    CHECK_EQ(sftp_fs_rename("/a", "/A/x/y"), -1);
    CHECK_EQ(sftp_fs_rename("/a", "/a./b"), -1);
    CHECK(tree_intact());
    CHECK_EQ(sftp_fs_rename("/docs", "/DOCS"), 0);                  // in place
    CHECK(!strcmp(stored("docs"), "DOCS") && exists("/docs/n.txt"));
    CHECK_EQ(sftp_fs_rename("/a", "/other/a"), 0);
    CHECK(exists("/other/a/x/f"));
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// samepath_move_stat() answers as samepath_move() does, and what it hands back is what f_stat()
// says (#1011): the caller may use it instead of looking the path up again. It holds the
// layer's fs_stat_t, whose kind is all it keeps of the attributes.
static void stat_as_lookup(const char *path, const samepath_stat_t *st) {
    if (!strcmp(path, "/")) {
        CHECK(st->found && st->st.kind == FS_KIND_DIR);
        return;
    }
    FILINFO fi;
    bool there = f_stat(path, &fi) == FR_OK;
    CHECK_EQ(st->found, there);
    if (there && st->found) {
        CHECK(!strcmp(st->st.name, fi.fname));
        CHECK_EQ(st->st.kind == FS_KIND_DIR, (fi.fattrib & AM_DIR) != 0);
        CHECK(st->st.size == fi.fsize);
    }
}

static void stat_cases(BYTE fmt) {
    fsck_disk_t *d = card(fmt);
    static const char *const paths[] = {
        "/", "/a", "/A", "/a.", "/a/x", "/a/x/f", "/A/X/F", "/a/x/f/g", "/a/nosuch",
        "/nosuch", "/nosuch/x", "/docs/n.txt", "/DOCS/N.TXT", "/d", "/other", "/ab",
        "/LongDirectoryName", "/longdirectoryname/F",
    };
    size_t n = sizeof(paths) / sizeof(paths[0]);
    for (size_t i = 0; i < n; i++)
        for (size_t j = 0; j < n; j++) {
            samepath_stat_t ss, ds;
            samepath_t r = samepath_move_stat(paths[i], paths[j], &ss, &ds);
            CHECK_EQ(r, samepath_move(paths[i], paths[j]));
            stat_as_lookup(paths[i], &ss);
            stat_as_lookup(paths[j], &ds);
            CHECK_EQ(samepath_move_stat(paths[i], paths[j], NULL, &ds), r);
            CHECK_EQ(samepath_move_stat(paths[i], paths[j], &ss, NULL), r);
        }
    char longp[300] = "/a/";
    memset(longp + 3, 'z', sizeof(longp) - 4);
    longp[sizeof(longp) - 1] = '\0';
    samepath_stat_t ss, ds;
    CHECK_EQ(samepath_move_stat("/a", longp, &ss, &ds), SAMEPATH_TOO_LONG);
    CHECK(!ss.found && !ds.found);
    CHECK(tree_intact());
    fsck_disk_unmount();
    fsck_disk_free(d);
}

// --- reads in a large directory (#1011) ----------------------------------------------------------

#define BIG_N 2000

static uint64_t n_reads;
static void count_read(LBA_t sector) {
    (void)sector;
    n_reads++;
}

// Reads `fn` makes, with the tables on or off, from a fresh mount.
typedef struct {
    uint64_t miss, hit, move_hit_miss, move_hit_hit, mv;
} big_reads_t;

static void big_measure(fsck_disk_t *d, bool tables, big_reads_t *r) {
    char name[64];
    FILINFO fi;
    dirtable_ff_enable(0, tables);
    dirtable_ff_verify(0);                      // a check scans: not what's measured
    fsck_disk_unmount();
    CHECK(fsck_disk_mount(d));
    f_stat("/big/prime", &fi);                 // the table's build (one whole scan), if on
    fsck_disk_on_read = count_read;
#define READS(stmt) (n_reads = 0, (stmt), n_reads)
    r->miss = READS(f_stat("/big/nosuch", &fi));
    snprintf(name, sizeof(name), "/big/f%04d", BIG_N - 1);
    r->hit = READS(f_stat(name, &fi));          // the last entry: a whole scan
    r->move_hit_miss = READS(samepath_move(name, "/big/new"));
    r->move_hit_hit = READS(samepath_move(name, "/big/f0000"));
    r->mv = READS(run("mv", "/big", name + 5, "new"));
    CHECK(!strcmp(out, ""));
    CHECK(exists("/big/new"));
    CHECK_EQ(f_rename("/big/new", name), FR_OK);
#undef READS
    fsck_disk_on_read = NULL;
    dirtable_ff_verify(1);
    dirtable_ff_enable(0, 1);
}

static void big_directory_reads(void) {
    fsck_disk_t *d = card(FM_EXFAT);
    CHECK(f_mkdir("/big") == FR_OK);
    char name[64];
    for (int i = 0; i < BIG_N; i++) {
        FIL f;
        snprintf(name, sizeof(name), "/big/f%04d", i);
        CHECK(f_open(&f, name, FA_CREATE_NEW | FA_WRITE) == FR_OK);
        CHECK(f_close(&f) == FR_OK);
    }
    big_reads_t off, on;
    big_measure(d, false, &off);
    big_measure(d, true, &on);
    printf("  reads in a %d-file directory, tables off / on:\n", BIG_N);
    printf("    f_stat miss %llu / %llu, hit (last) %llu / %llu\n",
           (unsigned long long)off.miss, (unsigned long long)on.miss,
           (unsigned long long)off.hit, (unsigned long long)on.hit);
    printf("    samepath_move hit+miss %llu / %llu, hit+hit %llu / %llu\n",
           (unsigned long long)off.move_hit_miss, (unsigned long long)on.move_hit_miss,
           (unsigned long long)off.move_hit_hit, (unsigned long long)on.move_hit_hit);
    printf("    mv f%04d new %llu / %llu\n", BIG_N - 1, (unsigned long long)off.mv,
           (unsigned long long)on.mv);
    // Tables off: samepath_move() looks each path up once, the source's last entry and the
    // destination's: a scan each (it used to look the source up twice: 3 scans), with a few
    // reads of the root to spare.
    uint64_t scan = off.miss > off.hit ? off.miss : off.hit;
    CHECK(scan > 50);                           // the directory is large enough to tell
    CHECK(off.move_hit_miss <= 2 * scan + 8);
    CHECK(off.move_hit_hit <= 2 * scan + 8);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(stat_is_what_lookup_says) {
    stat_cases(FM_EXFAT);
}

TEST(fewer_reads_in_a_large_directory) {
    big_directory_reads();
}

TEST(fatfs_itself_loses_the_tree) {
    fatfs_loses_the_tree(FM_EXFAT);
}

TEST(paths_compared_as_stored) {
    samepath_cases(FM_EXFAT);
}

TEST(mv_and_cp) {
    mv_refuses_and_renames_in_place(FM_EXFAT);
}

TEST(sftp_rename_refuses_into_itself) {
    sftp_rename(FM_EXFAT);
}

TEST_MAIN(
    fs_init(&fs_fat_backend);   // the helpers on the layer (files.c, samepath.c) reach FatFs
    RUN(fatfs_itself_loses_the_tree);
    RUN(paths_compared_as_stored);
    RUN(mv_and_cp);
    RUN(sftp_rename_refuses_into_itself);
    RUN(stat_is_what_lookup_says);
    RUN(fewer_reads_in_a_large_directory);
)
