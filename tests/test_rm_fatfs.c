// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// rm and rm -r (src/files/rm.c, #675) over the tree walker (src/files/walk.c) on real FatFs: the
// host-compiled ff.c with the firmware's ffconf.h, over an exFAT RAM disk (tests/fsck_disk.c).
// Deleting entries of a directory while it is being read (FatFs frees the slots in place,
// so the open DIR's position stays good), trees deeper than the walk keeps open, a directory
// bigger than one step, the refusals that delete nothing (another spelling of a working directory,
// another shell's, another rm -r's tree), entries that can't go (open, read-only, a path too long,
// a full lock table) keeping their parents, a card change, a slow client, Ctrl-C and a session
// that ends. Output is cut at 256 bytes per printf and log lines at LOG_LINE_MAX, as on the board.
//
// And FR_DENIED's causes told apart (#674, files_error_at()) where real FatFs gives them: rm of a
// non-empty directory, a read-only file or directory; `>` onto a directory or a read-only file;
// mkdir and cp on a full card; a new name in a full FAT16 root directory; mv onto a name taken.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "fs/fat/dirtable_ff.h"
#include "files/files.h"
#include "files/rm.h"
#include "files/sdcard.h"
#include "files/walk.h"
#include "lua/lua_host.h"
#include "shell/pipe.h"
#include "shell/script.h"
#include "core/log.h"
#include "fsck_disk.h"
#include "fs/fs_fat.h"
#include "shell/shell.h"
#include "test.h"

// --- what rm needs around it ----------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now += 100;
}

const char *FRESULT_str(FRESULT i) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "FatFs error %d", (int)i);
    return buf;
}

static uint32_t gen = 1;        // the card's mount generation: changed by a test mid-walk

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }
uint32_t sdcard_generation(void) { return gen; }

static bool blocked;            // shell_write_space() said 0 and wasn't asked since

static char out[1 << 16];
static size_t out_len;

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    CHECK(!blocked);                        // written with no room said
    if (len > sizeof(out) - 1 - out_len)
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out[out_len += len] = '\0';
}

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    shell_write(s, buf, len);
}

// As shell_core.c's shell_printf(): SHELL_PRINTF_MAX (256) bytes, a longer line cut to end in a
// newline.
static void vout(shell_t *sh, const char *fmt, va_list ap) {
    char buf[256];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(buf)) {
        n = (int)sizeof(buf) - 1;
        buf[n - 1] = '\n';
    }
    shell_write(sh, buf, (size_t)n);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vout(sh, fmt, ap);
    va_end(ap);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vout(sh, fmt, ap);
    va_end(ap);
}

static int failed_calls;

void shell_job_failed(shell_t *s) {
    (void)s;
    failed_calls++;
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#include "shell_pipe_stub.h"

// rm -r asks before each walk step: the test's hook runs there, mid-walk (`asks` counts them).
static int asks;
static void (*hook)(int ask);
static int no_room_every;       // every n-th ask says no room (0: never)
static bool no_room_now;        // set by the hook: this ask says no room, ending the step

int shell_write_space(shell_t *sh) {
    (void)sh;
    asks++;
    blocked = false;
    no_room_now = false;
    if (hook)
        hook(asks);
    blocked = no_room_every && asks % no_room_every == 0;
    // no_room_now ends the step but isn't a full terminal: the next step's stop message is
    // written without asking, as at any stop.
    return blocked || no_room_now ? 0 : 4096;
}

static char logged[LOG_LINE_MAX];   // cut there, as log.c does
static int log_lines;

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
    log_lines++;
}

static int steps;               // the last job's steps
static int cancel_at;           // the step that gets Ctrl-C (0: none)
static bool cancel_ends;        // and it's shell_end()'s, not a Ctrl-C

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 1;; steps++) {
        bool cancel = cancel_at && steps == cancel_at;
        sh->ending = cancel && cancel_ends;
        bool more = step(sh, arg, cancel);
        sh->ending = false;
        if (!more)
            return;
        if (cancel) {
            CHECK(!"a cancelled job went on");
            return;
        }
        if (steps >= 1000000) {
            CHECK(!"the job never ended");
            return;
        }
    }
}

// --- the shell ------------------------------------------------------------------------------

static const shell_io_t io_console = {.name = "console", .admin = true};
static const shell_io_t io_ssh = {.name = "ssh", .admin = false};
static shell_t sh;
static shell_t *others[2];      // other shells in use (shell_nth()), besides sh

shell_t *shell_nth(unsigned i) {
    if (i == 0)
        return &sh;
    return i - 1 < sizeof(others) / sizeof(others[0]) ? others[i - 1] : NULL;
}

// Scripts running now (script.c's script_cwd_nth()): a working directory each, in a shell.
static const char *script_cwd;  // NULL: none
static const shell_t *script_sh;

const char *script_cwd_nth(unsigned i, const shell_t **s) {
    if (i || !script_cwd)
        return NULL;
    *s = script_sh;
    return script_cwd;
}

// The running Lua script's (lua_host.c's lua_host_cwd()): its working directory, its shell.
static const char *lua_cwd;     // NULL: none runs
static const shell_t *lua_sh;

const char *lua_host_cwd(const shell_t **s) {
    *s = lua_sh;
    return lua_cwd;
}

static void run(const char *line) {
    char buf[512];
    char *argv[8];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 7; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
    log_lines = 0;
    logged[0] = '\0';
    asks = 0;
    blocked = false;
    static const shell_cmd_t *const tables[] = {rm_commands, files_commands};
    const shell_cmd_t *c = NULL;
    for (size_t t = 0; t < sizeof(tables) / sizeof(tables[0]) && !c; t++)
        for (const shell_cmd_t *k = tables[t]; k->name && !c; k++)
            if (!strcmp(k->name, argv[0]))
                c = k;
    CHECK(c != NULL && c->runv != NULL);    // the path commands take words
    if (c && c->runv)
        c->runv(&sh, argc, argv);
}

// `rm -r <path>` from another shell, while sh's job runs (from a hook): its output is added.
static void run_from(shell_t *other, const char *path) {
    char word[2][256] = {"rm", "-r"};
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    char *argv[] = {word[0], word[1], p, NULL};
    rm_commands[0].runv(other, 3, argv);
}

#define CHECK_OUT(expected) do {                                                            \
        CHECK(!strcmp(out, (expected)));                                                    \
        if (strcmp(out, (expected)))                                                        \
            fprintf(stderr, "  output: \"%s\"\n  wanted: \"%s\"\n", out, (expected));       \
    } while (0)

#define CHECK_HAS(text) do {                                                                \
        CHECK(strstr(out, (text)) != NULL);                                                 \
        if (!strstr(out, (text)))                                                           \
            fprintf(stderr, "  output: \"%s\"\n  lacks: \"%s\"\n", out, (text));            \
    } while (0)

// --- the card -------------------------------------------------------------------------------

static fsck_disk_t *disk;

static void card(BYTE fmt) {
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, fmt, 1, 0);
    CHECK(disk != NULL);
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    cancel_at = 0;
    cancel_ends = false;
    hook = NULL;
    no_room_every = 0;
    gen = 1;
    others[0] = others[1] = NULL;
    script_cwd = NULL;
    lua_cwd = NULL;
    lua_sh = NULL;
}

static void card_end(void) {
    fsck_disk_unmount();
    fsck_disk_free(disk);
}

static bool exists(const char *path) {
    FILINFO fi;
    return f_stat(path, &fi) == FR_OK;
}

static void put(const char *path) {
    CHECK(fsck_disk_put_file(path, 100, 1));
}

static void dir(const char *path) {
    CHECK(f_mkdir(path) == FR_OK);
}

// `n` files in `path`, named with a long prefix so each takes several directory slots.
static void wide(const char *path, int n) {
    char p[300];
    for (int i = 0; i < n; i++) {
        snprintf(p, sizeof(p), "%s/a file with a long name %04d.txt", path, i);
        put(p);
    }
}

// Files and directories under `path`, counted with the walker alone (no deleting).
static void count(const char *path, int *files, int *dirs) {
    static walk_t w;                        // static: zeroed, and off the C stack
    *files = *dirs = 0;
    CHECK(walk_start(&w, &FS_USER, path));
    for (int guard = 0; guard < 1000000; guard++) {
        fs_stat_t st;
        int err;
        walk_event_t e = walk_next(&w, &st, &err);
        CHECK(e != WALK_ERROR);
        if (e == WALK_FILE)
            (*files)++;
        else if (e == WALK_ENTER)
            (*dirs)++;
        else if (e == WALK_END)
            break;
    }
    walk_stop(&w);
}

// A tree under /t: files before and after each subdirectory, `depth` levels down.
static void deep(int depth) {
    char p[256] = "/t";
    dir(p);
    for (int d = 0; d < depth; d++) {
        char f[300];
        snprintf(f, sizeof(f), "%s/before", p);
        put(f);
        size_t len = strlen(p);
        snprintf(p + len, sizeof(p) - len, "/d%d", d);
        dir(p);
        p[len] = '\0';
        snprintf(f, sizeof(f), "%s/zafter%d", p, d);
        put(f);
        wide(p, 3);
        snprintf(p + len, sizeof(p) - len, "/d%d", d);
    }
}

// --- the tests ------------------------------------------------------------------------------

static void walk_deeper_than_open(BYTE fmt) {
    card(fmt);
    deep(12);                               // 12 levels, WALK_OPEN 4: levels opened again
    int files, dirs;
    count("/t", &files, &dirs);
    CHECK_EQ(files, 12 * 5);
    CHECK_EQ(dirs, 13);
    count("/t/before", &files, &dirs);      // a file as the start
    CHECK_EQ(files, 1);
    CHECK_EQ(dirs, 0);
    count("/", &files, &dirs);
    CHECK_EQ(files, 12 * 5);
    CHECK_EQ(dirs, 14);                     // and the root
    card_end();
}

TEST(walk_visits_each_entry_once) {
    walk_deeper_than_open(FM_EXFAT);
}

static void tree_deleted(BYTE fmt) {
    card(fmt);
    deep(12);
    dir("/t/empty");
    dir("/keep");
    put("/keep/f");
    run("rm -r /t");
    CHECK_OUT("rm: /t: 14 directories, 60 files deleted\n");
    CHECK_EQ(failed_calls, 0);
    CHECK(!exists("/t"));
    CHECK(exists("/keep/f"));
    CHECK_EQ(log_lines, 1);
    CHECK(!strcmp(logged, "rm -r: 14 directories, 60 files deleted: /t (from console)"));
    // Relative, with -v, a directory of one file.
    dir("/keep/one");
    put("/keep/one/x");
    strcpy(sh.cwd, "/keep");
    run("rm -rv one");
    CHECK_OUT("deleted /keep/one/x\ndeleted /keep/one/\nrm: one: 1 directory, 1 file deleted\n");
    CHECK(!exists("/keep/one") && exists("/keep/f"));
    card_end();
}

TEST(rm_r_deletes_a_tree) {
    tree_deleted(FM_EXFAT);
}

// More entries than one step takes, several directory sectors, deleted while being read.
static void wide_deleted(BYTE fmt) {
    card(fmt);
    dir("/w");
    wide("/w", 600);
    dir("/w/sub");
    wide("/w/sub", 70);
    run("rm -r /w");
    CHECK_OUT("rm: /w: 2 directories, 670 files deleted\n");
    CHECK(steps > 10);
    CHECK(!exists("/w"));
    card_end();
}

TEST(rm_r_a_directory_bigger_than_a_step) {
    wide_deleted(FM_EXFAT);
}

static void refusals(BYTE fmt) {
    card(fmt);
    deep(2);
    dir("/sys");
    put("/sys/f");
    dir("/var");
    dir("/var/mail");
    put("/var/mail/m");
    int files, dirs;
    count("/", &files, &dirs);
    run("rm -r /");
    CHECK_OUT("rm: /: is the current directory or above it\n");
    CHECK_EQ(failed_calls, 1);
    strcpy(sh.cwd, "/t/d0");
    run("rm -r /t");
    CHECK_OUT("rm: /t: is the current directory or above it\n");
    run("rm -r .");
    CHECK_OUT("rm: .: is the current directory or above it\n");
    strcpy(sh.cwd, "/");
    sh.io = &io_ssh;
    run("rm -r /sys");
    CHECK_OUT("rm: /sys: not allowed to change this path\n");
    run("rm -r /VAR.");
    CHECK_OUT("rm: /VAR.: not allowed to change this path\n");
    run("rm -r /var");
    CHECK_OUT("rm: /var: not allowed to change this path\n");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(log_lines, 0);
    int files2, dirs2;
    count("/", &files2, &dirs2);
    CHECK_EQ(files2, files);                // nothing deleted
    CHECK_EQ(dirs2, dirs);
    run("rm -r /var/mail");                 // the rest of /var isn't protected
    CHECK_OUT("rm: /var/mail: 1 directory, 1 file deleted\n");
    run("rm -r /nosuch");
    CHECK_OUT("rm: /nosuch: no such file\n");
    run("rm -x /t");
    CHECK_OUT("usage: rm [-r [-v]] <path>...\n");
    run("rm -r");                           // only options: still the usage (#987)
    CHECK_OUT("usage: rm [-r [-v]] <path>...\n");
    card_end();
}

// The file layer (#1196): rm deletes as its shell (files_cred()). The console may change /sys,
// and the layer's own write check lets it: as FS_USER it would refuse each entry.
static void as_the_shell(BYTE fmt) {
    card(fmt);
    dir("/sys");
    dir("/sys/d");
    put("/sys/d/f");
    put("/sys/g");
    sh.io = &io_console;
    run("rm /sys/g");
    CHECK_OUT("");
    CHECK(!exists("/sys/g"));
    run("rm -r /sys/d");
    CHECK_OUT("rm: /sys/d: 1 directory, 1 file deleted\n");
    CHECK(!exists("/sys/d"));
    CHECK_EQ(failed_calls, 0);
    card_end();
}

TEST(rm_deletes_as_its_shell) {
    as_the_shell(FM_EXFAT);
}

// Decision 25 (docs/design/ext4.md §12): a path with ':' or a control character is "invalid
// name". FatFs read the ':' as a drive (FR_INVALID_DRIVE, refused in its own words), and cut the
// path at the control character, so `rm f<^A>` deleted /f: now refused, and /f stays.
static void odd_names(BYTE fmt) {
    card(fmt);
    put("/f");
    dir("/d");
    run("rm a:b");
    CHECK_OUT("rm: a:b: invalid name\n");
    CHECK_EQ(failed_calls, 1);
    run("rm -r d/x:y");
    CHECK_OUT("rm: d/x:y: invalid name\n");
    CHECK_EQ(failed_calls, 1);
    run("rm f\x01");
    CHECK_OUT("rm: f\x01: invalid name\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/f") && exists("/d"));
    card_end();
}

TEST(a_colon_or_a_control_character_is_an_invalid_name) {
    odd_names(FM_EXFAT);
}

TEST(rm_r_refusals_delete_nothing) {
    refusals(FM_EXFAT);
}

static void plain_rm(BYTE fmt) {
    card(fmt);
    dir("/d");
    put("/d/f");
    run("rm /d");
    CHECK_OUT("rm: /d: directory not empty (rm -r deletes it and what's in it)\n");
    CHECK_EQ(failed_calls, 1);
    run("rm /d/f");
    CHECK_OUT("");
    run("rm -r /d");                        // empty now: -r on an empty directory
    CHECK_OUT("rm: /d: 1 directory, 0 files deleted\n");
    put("/f");
    run("rm -r /f");                        // a file: plain rm
    CHECK_OUT("");
    CHECK(!exists("/f"));
    put("/ro");
    CHECK(f_chmod("/ro", AM_RDO, AM_RDO) == FR_OK);
    run("rm /ro");
    CHECK_OUT("rm: /ro: read-only\n");
    CHECK(exists("/ro"));
    card_end();
}

// --- reads in a large directory (#1011) ----------------------------------------------------------

#define BIG_N 2000

static uint64_t n_reads;
static void count_read(LBA_t sector) {
    (void)sector;
    n_reads++;
}

typedef struct {
    uint64_t hit, rm, rm_missing;
} rm_reads_t;

// Reads of one f_stat() hit on the last entry, of `rm` of it, and of `rm` of a missing name,
// from a fresh mount, with the tables on or off.
static void rm_measure(bool tables, int last, rm_reads_t *r) {
    char name[64];
    FILINFO fi;
    dirtable_ff_enable(0, tables);
    dirtable_ff_verify(0);                      // a check scans: not what's measured
    fsck_disk_unmount();
    CHECK(fsck_disk_mount(disk));
    f_stat("/big/prime", &fi);                  // the table's build (one whole scan), if on
    snprintf(name, sizeof(name), "/big/f%04d", last);
    fsck_disk_on_read = count_read;
    n_reads = 0;
    CHECK_EQ(f_stat(name, &fi), FR_OK);
    r->hit = n_reads;
    char line[80];
    snprintf(line, sizeof(line), "rm %s", name);
    n_reads = 0;
    run(line);
    r->rm = n_reads;
    CHECK_OUT("");
    CHECK(!exists(name));
    n_reads = 0;
    run("rm /big/nosuch");
    r->rm_missing = n_reads;
    CHECK_OUT("rm: /big/nosuch: no such file\n");
    fsck_disk_on_read = NULL;
    dirtable_ff_verify(1);
    dirtable_ff_enable(0, 1);
}

static void rm_in_a_large_directory(BYTE fmt) {
    card(fmt);
    dir("/big");
    char name[64];
    for (int i = 0; i < BIG_N; i++) {
        FIL f;
        snprintf(name, sizeof(name), "/big/f%04d", i);
        CHECK(f_open(&f, name, FA_CREATE_NEW | FA_WRITE) == FR_OK);
        CHECK(f_close(&f) == FR_OK);
    }
    rm_reads_t off, on;
    rm_measure(false, BIG_N - 1, &off);
    rm_measure(true, BIG_N - 2, &on);
    printf("  reads in a %d-file directory, tables off / on:\n", BIG_N);
    printf("    f_stat hit (last) %llu / %llu, rm of it %llu / %llu, rm of a missing name "
           "%llu / %llu\n", (unsigned long long)off.hit, (unsigned long long)on.hit,
           (unsigned long long)off.rm, (unsigned long long)on.rm,
           (unsigned long long)off.rm_missing, (unsigned long long)on.rm_missing);
    // Tables off: one look at the path (samepath_move_stat()), then f_unlink()'s own: two
    // scans, with a few reads to spare (it used to be four: f_stat(), within()'s two, and
    // f_unlink()'s).
    CHECK(off.hit > 50);                        // the directory is large enough to tell
    CHECK(off.rm <= 2 * off.hit + 16);
    card_end();
}

TEST(rm_reads_a_large_directory_twice) {
    rm_in_a_large_directory(FM_EXFAT);
}

TEST(plain_rm_says_why) {
    plain_rm(FM_EXFAT);
}

// An open file and a read-only one mid-tree: reported, their parents kept, the rest deleted.
static void entries_that_stay(BYTE fmt) {
    card(fmt);
    deep(4);
    dir("/t/other");
    wide("/t/other", 5);
    FIL f;
    CHECK(f_open(&f, "/t/d0/d1/before", FA_READ) == FR_OK);
    CHECK(f_chmod("/t/d0/zafter1", AM_RDO, AM_RDO) == FR_OK);
    run("rm -r /t");
    CHECK_HAS("rm: /t/d0/d1/before: in use by another command\n");
    CHECK_HAS("rm: /t/d0/zafter1: read-only\n");
    CHECK_HAS("rm: /t: 3 directories, 23 files deleted, 5 left\n");
    CHECK(!strstr(out, "not empty"));       // a parent kept isn't an error of its own
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t/d0/d1/before") && exists("/t/d0/zafter1"));
    CHECK(!exists("/t/d0/d1/d2") && !exists("/t/other") && !exists("/t/before"));
    int files, dirs;
    count("/t", &files, &dirs);
    CHECK_EQ(files, 2);
    CHECK_EQ(dirs, 3);                      // /t, /t/d0, /t/d0/d1
    f_close(&f);
    CHECK(f_chmod("/t/d0/zafter1", 0, AM_RDO) == FR_OK);
    run("rm -r /t");
    CHECK_OUT("rm: /t: 3 directories, 2 files deleted\n");
    CHECK(!exists("/t"));
    card_end();
}

TEST(rm_r_keeps_what_cannot_go_and_its_parents) {
    entries_that_stay(FM_EXFAT);
}

// A name whose path doesn't fit PATH_LEN: reported, kept with its parents.
static void too_long(BYTE fmt) {
    card(fmt);
    char p[400] = "/t";
    dir(p);
    put("/t/short");
    for (int i = 0; i < 2; i++) {           // "/t" + 2 × 101 characters
        size_t len = strlen(p);
        p[len] = '/';
        memset(p + len + 1, 'a' + i, 100);
        p[len + 101] = '\0';
        dir(p);
    }
    size_t len = strlen(p);
    snprintf(p + len, sizeof(p) - len, "/%s", "a file name that is long enough to go past the path limit 256");
    CHECK(strlen(p) >= WALK_PATH_LEN);
    put(p);
    run("rm -r /t");
    CHECK_HAS(": path too long\n");
    CHECK_HAS("a file name that is long enough to go past the path limit 256: path too long\n");
    CHECK_HAS("rm: /t: 0 directories, 1 file deleted, 4 left\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists(p) && !exists("/t/short"));
    card_end();
}

TEST(rm_r_a_path_too_long_is_kept) {
    too_long(FM_EXFAT);
}

static void ctrl_c(BYTE fmt) {
    card(fmt);
    dir("/w");
    wide("/w", 300);
    cancel_at = 3;
    run("rm -r /w");
    CHECK_HAS("rm: /w: stopped (Ctrl-C): 0 directories, ");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(log_lines, 1);
    CHECK(strstr(logged, "stopped: Ctrl-C") != NULL);
    int files, dirs;
    count("/w", &files, &dirs);
    CHECK(files > 0 && files < 300);        // what's deleted stays deleted, the rest is there
    CHECK_EQ(dirs, 1);
    cancel_at = 0;
    run("rm -r /w");                        // and a second run finishes it
    CHECK(!exists("/w"));
    card_end();
}

TEST(rm_r_stops_on_ctrl_c) {
    ctrl_c(FM_EXFAT);
}

// --- the lock table -------------------------------------------------------------------------

// FF_FS_LOCK files in /locks, to fill FatFs's lock table with.
static FIL held[FF_FS_LOCK];
static int n_held;

static void lock_files(void) {
    dir("/locks");
    for (int i = 0; i < FF_FS_LOCK; i++) {
        char p[32];
        snprintf(p, sizeof(p), "/locks/%d", i);
        put(p);
    }
}

// Open lock files until the table is full: how many it took.
static int hold_all(void) {
    while (n_held < FF_FS_LOCK) {
        char p[32];
        snprintf(p, sizeof(p), "/locks/%d", n_held);
        if (f_open(&held[n_held], p, FA_READ) != FR_OK)
            break;
        n_held++;
    }
    return n_held;
}

static void release_all(void) {
    while (n_held)
        f_close(&held[--n_held]);
}

// Nothing left open: every slot of the lock table can be taken.
static void table_free(void) {
    CHECK_EQ(hold_all(), FF_FS_LOCK);
    release_all();
}

// --- more tests ------------------------------------------------------------------------------

// The card changed as the firmware sees it: between two steps (the main loop's card poll, a
// command's mount), and only by a mount, which FatFs makes afresh (its lock table emptied, every
// open DIR invalid). The ask says no room, so the step ends there.
static void change_card(int ask) {
    if (ask != 20)
        return;
    fsck_disk_unmount();
    CHECK(fsck_disk_mount(disk));
    gen = 2;                                // unmounted and mounted again
    no_room_now = true;
}

static void card_changed(BYTE fmt) {
    card(fmt);
    lock_files();
    deep(12);                               // more than one step's 64 entries
    hook = change_card;
    run("rm -r /t");
    CHECK_HAS("rm: /t: stopped (the card changed): ");
    CHECK_EQ(failed_calls, 1);
    CHECK(strstr(logged, "stopped: the card changed: /t") != NULL);
    CHECK(exists("/t"));
    table_free();                           // the walk's directories closed
    card_end();
}

TEST(rm_r_stops_when_the_card_changes) {
    card_changed(FM_EXFAT);
}

// Every third ask finds no room: nothing is written then (the stub checks), the job waits.
static void slow_client(BYTE fmt) {
    card(fmt);
    deep(6);
    no_room_every = 3;
    run("rm -rv /t");
    CHECK_HAS("deleted /t/d0/d1/d2/d3/d4/d5/\n");
    CHECK_HAS("rm: /t: 7 directories, 30 files deleted\n");
    CHECK(!exists("/t"));
    CHECK(steps > asks / 3);                // each ask with no room ended a step
    card_end();
}

TEST(rm_r_waits_for_a_slow_client) {
    slow_client(FM_EXFAT);
}

// Stopped with more levels than WALK_OPEN being walked: every directory closed.
static void stopped_deep(BYTE fmt) {
    card(fmt);
    lock_files();
    deep(12);
    char deepest[256] = "/t";
    for (int d = 0; d < 11; d++) {
        size_t len = strlen(deepest);
        snprintf(deepest + len, sizeof(deepest) - len, "/d%d", d);
    }
    cancel_at = 2;
    run("rm -r /t");
    CHECK_HAS("rm: /t: stopped (Ctrl-C): ");
    CHECK(strstr(logged, "stopped: Ctrl-C: /t (from console)") != NULL);
    CHECK(!exists(deepest));                // it was down there,
    CHECK(exists("/t/zafter0"));            // with the top still to finish
    table_free();
    cancel_at = 0;
    run("rm -r /t");                        // the rest, then a whole tree again
    CHECK(!exists("/t"));
    deep(12);
    cancel_ends = true;                     // the session ends: said as such
    cancel_at = 2;                          // (step 1 starts the tree)
    run("rm -r /t");
    CHECK_HAS("rm: /t: stopped (the session ended): ");
    CHECK(strstr(logged, "stopped: the session ended: /t") != NULL);
    CHECK_EQ(failed_calls, 1);
    table_free();
    card_end();
}

TEST(rm_r_stopped_deep_closes_every_directory) {
    stopped_deep(FM_EXFAT);
}

// At the 6th entry three levels are open (/t, d0, d1: f_readdir() gives no "." or ".."), and
// the next directory needs a fourth. (A walk with WALK_OPEN open only trades its own entries.)
static void fill_table(int ask) {
    if (ask == 6)
        hold_all();
}

// FatFs's lock table full (other commands, SFTP): the directories it can't open stay, with
// their parents; nothing leaks, and a second run finishes.
static void table_full(BYTE fmt) {
    card(fmt);
    lock_files();
    deep(6);
    hold_all();                             // before the start
    run("rm -r /t");
    CHECK_OUT("rm: /t: too many files open at once\nrm: /t: 0 directories, 0 files deleted, 1 left\n");
    CHECK_EQ(failed_calls, 1);
    release_all();
    hook = fill_table;                      // and during the walk
    run("rm -r /t");
    CHECK_HAS("too many files open at once\n");
    CHECK_HAS(" left\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t"));
    release_all();
    hook = NULL;
    table_free();
    run("rm -r /t");
    CHECK_HAS("rm: /t: ");
    CHECK(!strstr(out, "left"));
    CHECK(!exists("/t"));
    card_end();
}

TEST(rm_r_with_the_lock_table_full) {
    table_full(FM_EXFAT);
}

// A working directory spelled another way (case, an 8.3 alias), and another shell's.
static void cwd_spellings(BYTE fmt) {
    card(fmt);
    deep(2);
    dir("/long_directory_name");
    dir("/long_directory_name/sub");
    strcpy(sh.cwd, "/T/D0");
    run("rm -r /t");
    CHECK_OUT("rm: /t: is the current directory or above it\n");
    strcpy(sh.cwd, "/t");
    run("rm -r /T");
    CHECK_OUT("rm: /T: is the current directory or above it\n");
    strcpy(sh.cwd, "/");
    static shell_t other;
    memset(&other, 0, sizeof(other));
    other.io = &io_ssh;
    strcpy(other.cwd, "/T/d0/D1");
    others[0] = &other;
    run("rm -r /t");
    CHECK_OUT("rm: /t: another shell's working directory is in it (ssh)\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t/d0/before"));
    CHECK_EQ(log_lines, 0);
    run("rm -r /long_directory_name");      // not where the other shell is
    CHECK_OUT("rm: /long_directory_name: 2 directories, 0 files deleted\n");
    card_end();
}

TEST(rm_r_refuses_a_working_directory_however_spelled) {
    cwd_spellings(FM_EXFAT);
}

// A script's `cd` is its own, apart from its shell's between steps (#784): a background script
// of this very shell, or cron's task, working in /t/d0 keeps /t from going, spelled any way.
TEST(rm_r_refuses_a_running_scripts_working_directory) {
    card(FM_EXFAT);
    deep(2);
    strcpy(sh.cwd, "/");
    script_cwd = "/t/d0";
    script_sh = &sh;
    run("rm -r /T");
    CHECK_OUT("rm: /T: a running script's working directory is in it (console)\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t/d0/before"));
    static const shell_io_t io_cron = {.name = "cron", .admin = false};
    static shell_t runner;
    memset(&runner, 0, sizeof(runner));
    runner.io = &io_cron;
    script_sh = &runner;
    run("rm -r /t/d0");
    CHECK_OUT("rm: /t/d0: a running script's working directory is in it (cron)\n");
    script_cwd = NULL;                  // the script ended
    run("rm -r /t");
    CHECK(!exists("/t"));
    card_end();
}

// A Lua script resolves its relative paths against the directory it started in, for as long as
// it runs (#881): `lua -b` (no shell) or a script sent to this shell's background, after a cd.
TEST(rm_r_refuses_a_running_lua_scripts_working_directory) {
    card(FM_EXFAT);
    deep(2);
    strcpy(sh.cwd, "/");
    lua_cwd = "/t/d0";
    lua_sh = NULL;                      // lua -b
    run("rm -r /T");
    CHECK_OUT("rm: /T: a running Lua script's working directory is in it (lua -b)\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t/d0/before"));
    lua_sh = &sh;                       // lua x.lua &, this shell now in /
    run("rm -r /t/D0");
    CHECK_OUT("rm: /t/D0: a running Lua script's working directory is in it (console)\n");
    run("rm -r /t/d0/d1");              // below it: not in use
    CHECK(!exists("/t/d0/d1") && exists("/t/d0/before"));
    lua_cwd = NULL;                     // the script ended
    run("rm -r /t");
    CHECK(!exists("/t"));
    card_end();
}

static shell_t second;

static void overlapping(int ask) {
    if (ask != 3)
        return;
    run_from(&second, "/t");                // around the tree being deleted
    run_from(&second, "/t/d0/d1");          // in it
    run_from(&second, "/T/D0");             // it, spelled another way
}

static void overlap(BYTE fmt) {
    card(fmt);
    deep(4);
    memset(&second, 0, sizeof(second));
    second.io = &io_ssh;
    strcpy(second.cwd, "/");
    hook = overlapping;
    run("rm -r /t/d0");
    CHECK_HAS("rm: /t: another rm -r is deleting it, or a tree around it\n");
    CHECK_HAS("rm: /t/d0/d1: another rm -r is deleting it, or a tree around it\n");
    CHECK_HAS("rm: /T/D0: another rm -r is deleting it, or a tree around it\n");
    CHECK_HAS("rm: /t/d0: 4 directories, 15 files deleted\n");
    CHECK_EQ(failed_calls, 3);              // the refused three
    CHECK_EQ(log_lines, 1);
    CHECK(!exists("/t/d0") && exists("/t/before"));
    hook = NULL;
    run("rm -r /t");                        // the first one ended: no longer in the way
    CHECK_OUT("rm: /t: 1 directory, 5 files deleted\n");
    card_end();
}

TEST(rm_r_refuses_a_tree_another_rm_r_is_deleting) {
    overlap(FM_EXFAT);
}

// --- several paths (#987) ----------------------------------------------------------------------

// Each path in turn: one that can't go is said and the rest still go; the command fails.
TEST(rm_takes_several_paths) {
    card(FM_EXFAT);
    put("/a");
    put("/b");
    dir("/e");                              // empty: goes without -r
    dir("/full");
    put("/full/x");
    run("rm /a /full /e /b");
    CHECK_OUT("rm: /full: directory not empty (rm -r deletes it and what's in it)\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(!exists("/a") && !exists("/b") && !exists("/e") && exists("/full/x"));
    run("rm -v /full/x /full");
    CHECK_OUT("deleted /full/x\ndeleted /full/\n");
    CHECK_EQ(failed_calls, 0);
    card_end();
}

// A match gone by the time rm reaches it (another session, cron, or an earlier path of the same
// line) is "no such file"; the rest still go and the command fails.
TEST(rm_a_path_gone_before_its_turn) {
    card(FM_EXFAT);
    deep(2);
    put("/f");
    run("rm -r /t /t/d0 /f");               // /t/d0 went with /t (its parent too)
    CHECK_HAS("rm: /t: 3 directories, ");
    CHECK_HAS("rm: /t/d0: no such directory\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(!exists("/t") && !exists("/f"));
    CHECK_EQ(log_lines, 1);                 // one line per tree
    put("/g");
    run("rm /g /g");
    CHECK_OUT("rm: /g: no such file\n");
    card_end();
}

// rm -r with a directory among the paths (a pattern that matched one): the whole tree goes, the
// same as typing its name. Without -r only an empty one goes.
TEST(rm_r_a_matched_directory_goes_whole) {
    card(FM_EXFAT);
    deep(2);
    put("/a.log");
    dir("/logs");
    put("/logs/old.log");
    run("rm /a.log /logs /t");
    CHECK_HAS("rm: /logs: directory not empty");
    CHECK_HAS("rm: /t: directory not empty");
    CHECK(!exists("/a.log") && exists("/logs/old.log") && exists("/t/d0"));
    run("rm -r /logs /t");
    CHECK_HAS("rm: /logs: 1 directory, 1 file deleted\n");
    CHECK_HAS("rm: /t: 3 directories, ");
    CHECK(!exists("/logs") && !exists("/t"));
    CHECK_EQ(log_lines, 2);
    card_end();
}

// The refusals, each for its own path: the rest of the line still goes.
TEST(rm_refuses_path_by_path) {
    card(FM_EXFAT);
    deep(2);
    dir("/u");
    put("/u/f");
    put("/x");
    put("/y");
    put("/z");
    dir("/var");
    dir("/var/conf");
    strcpy(sh.cwd, "/t/d0");
    run("rm -r . .. /t /x");                // the working directory and above it
    CHECK_HAS("rm: .: is the current directory or above it\n");
    CHECK_HAS("rm: ..: is the current directory or above it\n");
    CHECK_HAS("rm: /t: is the current directory or above it\n");
    CHECK(!exists("/x") && exists("/t/d0/d1"));
    strcpy(sh.cwd, "/");
    run("rm -r / /y");
    CHECK_HAS("rm: /: is the current directory or above it\n");
    CHECK(!exists("/y"));
    static shell_t other;
    memset(&other, 0, sizeof(other));
    other.io = &io_ssh;
    strcpy(other.cwd, "/u");
    others[0] = &other;
    sh.io = &io_ssh;                        // protected paths: from SSH
    run("rm -r /u /var/conf /z");
    CHECK_HAS("rm: /u: another shell's working directory is in it (ssh)\n");
    CHECK_HAS("rm: /var/conf: not allowed to change this path\n");
    CHECK_EQ(failed_calls, 2);
    CHECK(exists("/u/f") && exists("/var/conf") && !exists("/z"));
    others[0] = NULL;
    sh.io = &io_console;
    card_end();
}

// Ctrl-C between paths: the paths not reached stay, and are counted.
TEST(rm_stops_between_paths) {
    card(FM_EXFAT);
    put("/a");
    put("/b");
    cancel_at = 1;
    run("rm /a /b");
    CHECK_OUT("rm: stopped (Ctrl-C): 2 paths not reached\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/a") && exists("/b"));
    deep(12);                               // more than a step's work
    cancel_at = 2;                          // step 1: /a, /b and the start of /t
    run("rm -r /a /b /t /later");
    CHECK_HAS("rm: /t: stopped (Ctrl-C): ");
    CHECK_HAS("rm: stopped (Ctrl-C): 1 path not reached\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(!exists("/a") && !exists("/b"));
    cancel_at = 0;
    card_end();
}

// More paths than a step starts (RM_STEP): several steps, each path deleted.
TEST(rm_many_paths_take_several_steps) {
    card(FM_EXFAT);
    char line[512] = "rm";
    for (int i = 0; i < 6; i++) {
        char p[16];
        snprintf(p, sizeof(p), "/f%d", i);
        put(p);
        snprintf(line + strlen(line), sizeof(line) - strlen(line), " %s", p);
    }
    run(line);                              // run() takes 7 words: rm and 6 paths
    CHECK_OUT("");
    for (int i = 0; i < 6; i++) {
        char p[16];
        snprintf(p, sizeof(p), "/f%d", i);
        CHECK(!exists(p));
    }
    card_end();
}

// mv <from>... <dir>: each source keeps its name in the directory.
TEST(mv_several_into_a_directory) {
    card(FM_EXFAT);
    put("/a");
    put("/b");
    dir("/d");
    put("/f");
    run("mv /a /b /f");                     // the last isn't a directory: nothing moves
    CHECK_OUT("mv: /f: not a directory (several sources go into one)\n");
    run("mv /a /b /nosuch");
    CHECK_OUT("mv: /nosuch: not a directory (several sources go into one)\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/a") && exists("/b"));
    run("mv /a /b /d");
    CHECK_OUT("");
    CHECK(exists("/d/a") && exists("/d/b") && !exists("/a") && !exists("/b"));
    card_end();
}

// `mv * d` with d among the sources, and d/sub into d/sub/x: that source is refused (FatFs would
// lose the tree, #492), the rest move.
TEST(mv_refuses_a_directory_into_itself_and_goes_on) {
    card(FM_EXFAT);
    put("/a");
    dir("/d");
    dir("/d/sub");
    dir("/d/sub/x");
    put("/y");
    run("mv /a /d /d");
    CHECK_OUT("mv: /d: can't move a directory into itself\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/d/a") && exists("/d/sub/x"));
    run("mv /d/sub /y /d/sub/x");
    CHECK_OUT("mv: /d/sub: can't move a directory into itself\n");
    CHECK(exists("/d/sub/x/y") && exists("/d/sub"));
    card_end();
}

// A source gone by its turn is said; the rest move. Ctrl-C: the sources not reached stay.
TEST(mv_a_source_gone_and_ctrl_c) {
    card(FM_EXFAT);
    put("/a");
    put("/c");
    dir("/d");
    run("mv /a /gone /c /d");
    CHECK_OUT("mv: /gone to /d/gone: no such file\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/d/a") && exists("/d/c"));
    put("/e");
    put("/g");
    cancel_at = 1;
    run("mv /e /g /d");
    CHECK_OUT("mv: stopped (Ctrl-C): 2 sources not reached\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/e") && exists("/g"));
    cancel_at = 0;
    card_end();
}

// cp <from>... <dir>: each copied by name; a directory, the same file, a gone source are said
// and skipped.
TEST(cp_several_into_a_directory) {
    card(FM_EXFAT);
    put("/a");
    put("/b");
    dir("/d");
    dir("/e");
    put("/d/in");
    put("/f");
    run("cp /a /b /f");
    CHECK_OUT("cp: /f: not a directory (several sources go into one)\n");
    CHECK(!exists("/f/a"));
    run("cp /a /e /gone /d/in /b /d");
    CHECK_HAS("/a: copied 100 bytes");
    CHECK_HAS("cp: /e: is a directory (cp copies files)\n");
    CHECK_HAS("cp: /gone: no such file\n");
    CHECK_HAS("cp: /d/in: source and destination are the same\n");
    CHECK_HAS("/b: copied 100 bytes");
    CHECK_EQ(failed_calls, 3);
    CHECK(exists("/d/a") && exists("/d/b") && exists("/a") && !exists("/d/e"));
    run("cp /d/in /d");                     // two paths: as before
    CHECK_OUT("cp: source and destination are the same\n");
    run("cp /d /e");
    CHECK_OUT("cp: /d: is a directory (cp copies files)\n");
    cancel_at = 1;
    run("cp /a /b /e");
    CHECK_OUT("cp: stopped (Ctrl-C): 2 sources not reached\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(!exists("/e/a"));
    cancel_at = 0;
    card_end();
}

// A job keeps the directory it started in (jobs.md §3): a `cd` while it runs (a background job,
// or Ctrl-Z, cd, fg) mustn't send its later names to the new directory. The hook cds to /b
// before the second path.
static void cd_to_b(int ask) {
    if (ask == 2)
        strcpy(sh.cwd, "/b");
}

TEST(jobs_resolve_names_where_they_started) {
    card(FM_EXFAT);
    dir("/a");
    dir("/b");
    put("/a/x");
    put("/a/y");
    put("/b/y");
    strcpy(sh.cwd, "/a");
    hook = cd_to_b;
    run("rm x y");
    CHECK_OUT("");
    CHECK(!exists("/a/x") && !exists("/a/y") && exists("/b/y"));
    strcpy(sh.cwd, "/a");
    run("mkdir m n");
    CHECK(exists("/a/m") && exists("/a/n") && !exists("/b/n"));
    put("/a/x");
    put("/a/y");
    strcpy(sh.cwd, "/a");
    run("cp x y m");
    CHECK(exists("/a/m/x") && exists("/a/m/y") && !exists("/b/m"));
    strcpy(sh.cwd, "/a");
    run("mv x y n");
    CHECK_OUT("");
    CHECK(exists("/a/n/x") && exists("/a/n/y") && exists("/b/y") && !exists("/b/n"));
    strcpy(sh.cwd, "/a");
    run("cat n/x n/y");                     // /b has no n/: names from /b would fail
    CHECK(strstr(out, "no such") == NULL);
    CHECK_EQ(failed_calls, 0);
    strcpy(sh.cwd, "/a");
    run("ls n/x n/y");
    CHECK(strstr(out, "no such") == NULL);
    CHECK_EQ(failed_calls, 0);
    hook = NULL;
    card_end();
}

// Two sources with one name: the second mustn't replace the copy the first just made. A file
// that was there before is replaced, as always.
TEST(cp_wont_overwrite_its_own_copy) {
    card(FM_EXFAT);
    dir("/p");
    dir("/q");
    dir("/d");
    put("/p/same");
    put("/q/same");
    run("cp /p/same /q/same /d");
    CHECK_HAS("/p/same: copied 100 bytes");
    CHECK_HAS("cp: /q/same: will not overwrite just-created /d/same\n");
    CHECK_EQ(failed_calls, 1);
    put("/p/other");
    run("cp /q/same /p/other /d");          // /d/same from an earlier cp: replaced
    CHECK_HAS("/q/same: copied 100 bytes");
    CHECK_EQ(failed_calls, 0);
    card_end();
}

// An empty directory another shell works in can't go without -r either (`rm *` reaches them).
TEST(rm_an_empty_directory_someone_is_in) {
    card(FM_EXFAT);
    dir("/e");
    put("/f");
    static shell_t other;
    memset(&other, 0, sizeof(other));
    other.io = &io_ssh;
    strcpy(other.cwd, "/e");
    others[0] = &other;
    run("rm /e /f");
    CHECK_OUT("rm: /e: another shell's working directory is in it (ssh)\n");
    CHECK(exists("/e") && !exists("/f"));
    others[0] = NULL;
    script_cwd = "/e";
    script_sh = &sh;
    run("rm /e");
    CHECK_HAS("a running script's working directory is in it");
    script_cwd = NULL;
    run("rm /e");
    CHECK_OUT("");
    CHECK(!exists("/e"));
    card_end();
}

// mv refuses a directory someone works in, per source: this shell's working directory or above
// it (`mv ../* /x` from /a/b), another shell's.
TEST(mv_refuses_a_working_directory) {
    card(FM_EXFAT);
    dir("/a");
    dir("/a/b");
    put("/a/f");
    dir("/x");
    dir("/m");
    strcpy(sh.cwd, "/a/b");
    run("mv /a/b /a/f /x");
    CHECK_OUT("mv: /a/b: is the current directory or above it\n");
    CHECK(exists("/a/b") && exists("/x/f"));
    run("mv /a /x");
    CHECK_OUT("mv: /a: is the current directory or above it\n");
    strcpy(sh.cwd, "/");
    static shell_t other;
    memset(&other, 0, sizeof(other));
    other.io = &io_ssh;
    strcpy(other.cwd, "/m");
    others[0] = &other;
    run("mv /m /x");
    CHECK_OUT("mv: /m: another shell's working directory is in it (ssh)\n");
    CHECK(exists("/m"));
    others[0] = NULL;
    run("mv /m /x");
    CHECK(exists("/x/m"));
    card_end();
}

// Several entries kept in each of 8 levels, before and after its subdirectory, so levels closed
// for deeper ones are opened again past entries that are still there.
static void kept_in_reopened(BYTE fmt) {
    card(fmt);
    char p[256] = "/t";
    dir(p);
    static const char *const before[] = {"k0", "k1", "k2", "f0"};
    static const char *const after[] = {"f1", "k3", "w0", "w1"};
    for (int d = 0; d < 8; d++) {
        char f[300];
        for (int i = 0; i < 4; i++) {
            snprintf(f, sizeof(f), "%s/%s", p, before[i]);
            put(f);
        }
        if (d < 7) {
            snprintf(f, sizeof(f), "%s/sub", p);
            dir(f);
        }
        for (int i = 0; i < 4; i++) {
            snprintf(f, sizeof(f), "%s/%s", p, after[i]);
            put(f);
        }
        for (int i = 0; i < 4; i++) {
            snprintf(f, sizeof(f), "%s/k%d", p, i);
            CHECK(f_chmod(f, AM_RDO, AM_RDO) == FR_OK);
        }
        strcat(p, "/sub");
    }
    run("rm -r /t");
    CHECK_HAS("rm: /t/sub/sub/sub/sub/sub/k1: read-only\n");
    CHECK_HAS("rm: /t: 0 directories, 32 files deleted, 40 left\n");
    int said = 0;
    for (const char *o = out; (o = strstr(o, ": read-only\n")); o++)
        said++;
    CHECK_EQ(said, 32);                     // each once: none read twice, none skipped
    int files, dirs;
    count("/t", &files, &dirs);
    CHECK_EQ(files, 32);
    CHECK_EQ(dirs, 8);
    card_end();
}

TEST(rm_r_reopened_levels_keep_their_place) {
    kept_in_reopened(FM_EXFAT);
}

// An argument near the path limit: lines past SHELL_PRINTF_MAX whole, the log line's counts first.
static void long_argument(BYTE fmt) {
    card(fmt);
    char p[256] = "/";
    memset(p + 1, 'n', 239);
    p[240] = '\0';
    dir(p);
    char f[300];
    snprintf(f, sizeof(f), "%s/f", p);
    put(f);
    char line[300], want[1024];
    snprintf(line, sizeof(line), "rm -rv %s", p);
    run(line);
    snprintf(want, sizeof(want), "deleted %s/f\ndeleted %s/\nrm: %s: 1 directory, 1 file deleted\n",
             p, p, p);
    CHECK_OUT(want);
    CHECK(!strncmp(logged, "rm -r: 1 directory, 1 file deleted: /nnn", 40));
    CHECK(!exists(p));
    card_end();
}

TEST(rm_r_long_lines_are_whole) {
    long_argument(FM_EXFAT);
}

// --- FR_DENIED's causes (#674) --------------------------------------------------------------

static void denied_causes(BYTE fmt) {
    card(fmt);
    dir("/d");
    put("/d/f");
    run("rm /d");
    CHECK_OUT("rm: /d: directory not empty (rm -r deletes it and what's in it)\n");
    put("/ro");
    CHECK(f_chmod("/ro", AM_RDO, AM_RDO) == FR_OK);
    run("rm /ro");
    CHECK_OUT("rm: /ro: read-only\n");
    dir("/rodir");
    CHECK(f_chmod("/rodir", AM_RDO, AM_RDO) == FR_OK);
    run("rm /rodir");
    CHECK_OUT("rm: /rodir: read-only\n");
    const char *why = NULL;                 // `> path`
    CHECK(pipe_file_open(&sh, "/d", false, 1, &why) == NULL);
    CHECK(why && !strcmp(why, "is a directory"));
    why = NULL;
    CHECK(pipe_file_open(&sh, "/ro", true, 1, &why) == NULL);
    CHECK(why && !strcmp(why, "read-only"));
    run("mkdir /d");
    CHECK_OUT("mkdir: /d: already exists\n");
    dir("/into");
    put("/into/f");
    run("mv /d/f /into");                   // into /into, where an f is
    CHECK_OUT("mv: /d/f to /into/f: already exists\n");
    CHECK(!strstr(out, "card"));
    char src[200] = "/", into[200] = "/", taken[512], line[512], want[1024];
    memset(src + 1, 's', 120);              // two long paths: past shell_eprintf()'s 256 bytes
    memset(into + 1, 'm', 120);
    put(src);
    dir(into);
    snprintf(taken, sizeof(taken), "%s%s", into, src);
    put(taken);
    snprintf(line, sizeof(line), "mv %s %s", src, into);
    run(line);
    snprintf(want, sizeof(want), "mv: %s to %s: already exists\n", src, taken);
    CHECK_OUT(want);                        // the why survives
    card_end();
}

TEST(fr_denied_says_which_cause) {
    denied_causes(FM_EXFAT);
}

// Fill the card: a file grows until a write comes up short.
static void fill_card(void) {
    FIL f;
    CHECK(f_open(&f, "/big", FA_WRITE | FA_CREATE_NEW) == FR_OK);
    static char chunk[1 << 16];
    for (;;) {
        UINT bw = 0;
        CHECK(f_write(&f, chunk, sizeof(chunk), &bw) == FR_OK);
        if (bw < sizeof(chunk))
            break;
    }
    CHECK(f_close(&f) == FR_OK);
}

static void card_full(BYTE fmt) {
    card(fmt);
    put("/small");                          // a cluster's worth, made before the card fills
    fill_card();
    run("mkdir /newdir");
    CHECK_OUT("mkdir: /newdir: the card is full\n");
    run("cp /small /copy");
    CHECK_HAS("cp: the card is full\n");
    CHECK(!exists("/copy") && !exists("/copy.part"));
    const char *why = NULL;
    pipe_file_t *pf = pipe_file_open(&sh, "/small", true, 1, &why);
    CHECK(pf != NULL);
    static char lots[1 << 16];
    why = pf ? pipe_file_write(pf, lots, sizeof(lots)) : NULL;
    CHECK(why && !strcmp(why, "the card is full"));
    if (pf)
        pipe_file_close(pf);
    card_end();
}

TEST(a_full_card_says_so) {
    card_full(FM_EXFAT);
}

// FAT16's root directory has a fixed number of entries: one more name doesn't fit, with room on
// the card. The layer says FS_NOSPC for both causes (ext4.md §12, decision 16): "the card is full".
TEST(a_full_directory_says_the_card_is_full) {
    disk = fsck_disk_format(FSCK_DISK_SMALL_SECTORS, FM_FAT, 1, 0);
    CHECK(disk != NULL);
    if (!disk)
        return;
    CHECK(fsck_disk_mount(disk));
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    int made = 0;
    for (; made < 2000; made++) {           // 8.3 names: one entry each
        char p[16];
        snprintf(p, sizeof(p), "/F%d", made);
        FIL f;
        FRESULT fr = f_open(&f, p, FA_WRITE | FA_CREATE_NEW);
        if (fr != FR_OK) {
            CHECK_EQ(fr, FR_DENIED);
            break;
        }
        f_close(&f);
    }
    CHECK(made > 100 && made < 2000);
    run("mkdir /one-more");
    CHECK_OUT("mkdir: /one-more: the card is full\n");
    card_end();
}

// cp to a name of 254 characters (the longest a path under "/" holds): its "<name>.part" would
// be past the 253 bytes a typed `rm <path>` holds, so the copy goes to the name cut to 247 +
// ".part" (files/partname.h, #882) and is put in place; one already there is someone's: refused,
// named, and `rm` can remove it (#882: the 256-byte temporary was "path too long" to rm; typed,
// test_shell_line's rm_of_the_longest_temporary_can_be_typed). Copied again over the name that
// now exists, the old file goes aside to the name cut to 248 + ".old" while
// the new one takes its place (#883: "<name>.old" was refused as too long, after the whole copy).
static void cp_long_name(BYTE fmt) {
    card(fmt);
    put("/small");
    char to[300] = "/", line[600], temp[300] = "/", old[300] = "/";
    memset(to + 1, 'c', 254);
    to[255] = '\0';
    snprintf(line, sizeof(line), "cp /small %s", to);
    run(line);
    CHECK_HAS("copied 100 bytes");
    CHECK(exists(to));
    memset(temp + 1, 'c', 247);
    strcpy(temp + 248, ".part");
    CHECK(!exists(temp));
    FIL f;
    UINT bw;
    CHECK(f_open(&f, "/big", FA_WRITE | FA_CREATE_NEW) == FR_OK);
    static char fill[300];
    memset(fill, 'b', sizeof(fill));
    CHECK(f_write(&f, fill, sizeof(fill), &bw) == FR_OK && bw == sizeof(fill));
    CHECK(f_close(&f) == FR_OK);
    snprintf(line, sizeof(line), "cp /big %s", to);
    run(line);
    CHECK_HAS("copied 300 bytes");
    FILINFO fi;
    CHECK(f_stat(to, &fi) == FR_OK && fi.fsize == 300);
    memset(old + 1, 'c', 248);
    strcpy(old + 249, ".old");
    CHECK(!exists(old) && !exists(temp));
    snprintf(line, sizeof(line), "cp /small %s", to);
    CHECK(f_unlink(to) == FR_OK);
    put(temp);                              // someone's
    run(line);
    char want[600];
    snprintf(want, sizeof(want), "cp: %s: exists (move or remove it)\n", temp + 1);
    CHECK_OUT(want);
    CHECK(!exists(to) && exists(temp));
    snprintf(line, sizeof(line), "rm %s", temp);   // 256 bytes: a typed line's limit
    CHECK_EQ(strlen(line), 256);
    run(line);
    CHECK(!exists(temp));
    run("cp /small /x");                    // and the name is writable again
    snprintf(line, sizeof(line), "cp /small %s", to);
    run(line);
    CHECK(exists(to) && !exists(temp));
    card_end();
}

TEST(cp_to_a_254_character_name) {
    cp_long_name(FM_EXFAT);
}

// Lines that carry a long name are written in pieces, so neither the name nor what follows it is
// cut at shell_printf()'s 256 bytes (#884): ls's lines (also into a pipe or a file), a refusal
// naming a typed path.
static void long_name_lines(BYTE fmt) {
    card(fmt);
    char file[300] = "/", sub[300] = "/", arg[300] = "/", line[600], want[1024];
    memset(file + 1, 'f', 254);             // 254 characters: the longest under "/"
    memset(sub + 1, 'e', 254);
    memset(arg + 1, 'a', 250);              // a typed path: `mkdir ` + 250 fills a line
    put(file);
    dir(sub);
    run("ls /");
    snprintf(want, sizeof(want), "  %s/\n", sub + 1);
    CHECK_HAS(want);
    snprintf(want, sizeof(want), "  %s\n", file + 1);
    CHECK_HAS(want);
    CHECK_HAS("1 files, 1 directories, 100 bytes\n");
    snprintf(line, sizeof(line), "ls %s", file);     // a file named: size and name
    run(line);
    snprintf(want, sizeof(want), "%12d  %s\n", 100, file + 1);
    CHECK_OUT(want);

    dir(arg);
    snprintf(line, sizeof(line), "mkdir %s", arg);
    run(line);
    snprintf(want, sizeof(want), "mkdir: %s: already exists\n", arg);
    CHECK_OUT(want);                        // the why survives
    snprintf(line, sizeof(line), "cp %sx /y", arg);
    run(line);
    snprintf(want, sizeof(want), "cp: %sx: no such file\n", arg);
    CHECK_OUT(want);
    card_end();
}

TEST(long_names_are_never_cut_from_a_line) {
    long_name_lines(FM_EXFAT);
}

// A refused create on a 64 GB card whose free count FatFs doesn't keep (exFAT after a mount): the
// bitmap is short, so it is counted and the cause is named.
static void unknown_count_is_not_scanned(BYTE fmt) {
    fsck_disk_t *d = fsck_disk_format(64ull * 1024 * 1024 * 2, fmt, 1, 0);
    CHECK(d != NULL);
    if (!d)
        return;
    CHECK(fsck_disk_mount(d));
    fsck_disk_reads_left = 1000000;
    const char *why = files_error_at(FR_DENIED, FILES_CREATE, "/new");
    int64_t reads = 1000000 - fsck_disk_reads_left;
    fsck_disk_reads_left = -1;
    CHECK(!strcmp(why, "its directory can't take another entry"));
    CHECK(reads <= 1024);
    fsck_disk_unmount();
    fsck_disk_free(d);
}

TEST(a_refused_create_never_counts_a_whole_fat) {
    unknown_count_is_not_scanned(FM_EXFAT);
}

TEST_MAIN(
    fs_init(&fs_fat_backend);   // the helpers on the layer (files.c, samepath.c) reach FatFs
    RUN(walk_visits_each_entry_once);
    RUN(rm_reads_a_large_directory_twice);
    RUN(cp_to_a_254_character_name);
    RUN(long_names_are_never_cut_from_a_line);
    RUN(a_refused_create_never_counts_a_whole_fat);
    RUN(rm_r_deletes_a_tree);
    RUN(rm_r_a_directory_bigger_than_a_step);
    RUN(rm_r_refusals_delete_nothing);
    RUN(rm_deletes_as_its_shell);
    RUN(a_colon_or_a_control_character_is_an_invalid_name);
    RUN(plain_rm_says_why);
    RUN(rm_r_keeps_what_cannot_go_and_its_parents);
    RUN(rm_r_a_path_too_long_is_kept);
    RUN(rm_r_stops_on_ctrl_c);
    RUN(rm_r_stops_when_the_card_changes);
    RUN(rm_r_waits_for_a_slow_client);
    RUN(rm_r_stopped_deep_closes_every_directory);
    RUN(rm_r_with_the_lock_table_full);
    RUN(rm_r_refuses_a_working_directory_however_spelled);
    RUN(rm_r_refuses_a_running_scripts_working_directory);
    RUN(rm_r_refuses_a_running_lua_scripts_working_directory);
    RUN(rm_r_refuses_a_tree_another_rm_r_is_deleting);
    RUN(rm_takes_several_paths);
    RUN(rm_a_path_gone_before_its_turn);
    RUN(rm_r_a_matched_directory_goes_whole);
    RUN(rm_refuses_path_by_path);
    RUN(rm_stops_between_paths);
    RUN(rm_many_paths_take_several_steps);
    RUN(mv_several_into_a_directory);
    RUN(mv_refuses_a_directory_into_itself_and_goes_on);
    RUN(mv_a_source_gone_and_ctrl_c);
    RUN(cp_several_into_a_directory);
    RUN(jobs_resolve_names_where_they_started);
    RUN(cp_wont_overwrite_its_own_copy);
    RUN(rm_an_empty_directory_someone_is_in);
    RUN(mv_refuses_a_working_directory);
    RUN(rm_r_reopened_levels_keep_their_place);
    RUN(rm_r_long_lines_are_whole);
    RUN(fr_denied_says_which_cause);
    RUN(a_full_card_says_so);
    RUN(a_full_directory_says_the_card_is_full);
)
