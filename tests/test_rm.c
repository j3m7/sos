// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// rm and rm -r (src/files/rm.c, #675) over the tree walker (src/files/walk.c), through the file
// layer over its card in memory (src/fs/fs_mem.c), and over ext4 as test_rm_ext4
// (tests/fs_mem_ext4.c): deleting entries of a directory while it is being read, trees deeper
// than the walk keeps open, a directory bigger than one step, the refusals that delete nothing
// (a working directory, another shell's, a script's, another rm -r's tree, the protected
// paths), entries that can't go (open, one the card fails to remove, a path over 511 bytes, a
// directory too many levels down: tests/longtree.h) keeping
// their parents, a card change, a slow client, Ctrl-C and a session that ends; and `mv` and `cp`
// into a directory, long names, the full card. Output is cut at 256 bytes per printf and log
// lines at LOG_LINE_MAX, as on the board. Each case ends with no file and no directory left
// open on the card.
//
// The card lists a directory in the order its entries were made, ext4 in its hash order: no
// expectation here depends on which entry comes first. An ext4 root has lost+found.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "files/files.h"
#include "files/ls.h"
#include "files/rm.h"
#include "files/sdcard.h"
#include "files/walk.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "script/script_host.h"
#include "shell/pipe.h"
#include "make/make.h"
#include "pkg/pkgpack.h"
#include "shell/script.h"
#include "shell/shell.h"
#include "longtree.h"
#include "test.h"

// An ext4 root has lost+found, where the in-memory card starts empty.
#ifdef SOS_EXT4_TWIN_TEST
#define LOST_FOUND(without, with) with
#else
#define LOST_FOUND(without, with) without
#endif

// --- what rm needs around it ----------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now += 100;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }

static bool blocked;            // shell_write_space() said 0 and wasn't asked since

static char out[1 << 16];
static size_t out_len;

static longtree_room_t room;    // a slow client's room, when a test sets room.tight (longtree.h)

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    CHECK(!blocked);                        // written with no room said
    longtree_room_wrote(&room, len);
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

// progline.c's, linked for progline_human(): nothing is drawn.
void shell_term_ctl(shell_t *s, const char *seq) { (void)s; (void)seq; }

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

// rm asks for its room here (stub_shell_waits.c's is weak): by the rule above, and by the slow
// client's.
bool shell_job_room(shell_t *s, int need) {
    return longtree_room_ask(&room, need, shell_write_space(s));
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
static unsigned cancel_open;    // else Ctrl-C at the first step with a directory open, once the
                                // walk has held this many at once
static unsigned open_at_cancel; // the directories open when Ctrl-C came

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

static bool open_now_after(unsigned held) {
    unsigned most = 0;
    return fs_mem_dirs_open(&most) > 0 && most >= held;
}

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 1;; steps++) {
        bool cancel = (cancel_at && steps == cancel_at) ||
                      (cancel_open && open_now_after(cancel_open));
        if (cancel) {
            open_at_cancel = fs_mem_dirs_open(NULL);
            blocked = false;                // the stop's own line, written as the job ends
        }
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

static const shell_io_t io_console = {.name = "console", .console = true};
static const shell_io_t io_ssh = {.name = "ssh", .console = false};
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

// A running make's (make.c's make_cwd_nth()).
static const char *make_cwd;    // NULL: none

const char *make_cwd_nth(unsigned i, const shell_t **s) {
    if (i || !make_cwd)
        return NULL;
    *s = NULL;
    return make_cwd;
}

// A running `pkg build`'s (pkgpack.c's pkgpack_cwd_nth()).
static const char *build_cwd;   // NULL: none
static const char *list_cwd;    // a background line's (shell_core.c's list_cwd_nth())

const char *list_cwd_nth(unsigned i, const shell_t **s) {
    if (i || !list_cwd)
        return NULL;
    *s = NULL;
    return list_cwd;
}

const char *pkgpack_cwd_nth(unsigned i, const shell_t **s) {
    if (i || !build_cwd)
        return NULL;
    *s = NULL;
    return build_cwd;
}

// The running Lua script's (script_host.c's script_host_cwd()): its working directory, its shell.
static const char *lua_cwd;     // NULL: none runs
static const shell_t *lua_sh;

const char *script_host_cwd(unsigned i, const shell_t **s) {      // the second of two
    *s = i ? lua_sh : NULL;
    return !lua_cwd ? NULL : i == 0 ? "/elsewhere" : i == 1 ? lua_cwd : NULL;
}

// ls asks for its columns: no terminal here, so a name a line.
bool shell_has_terminal(shell_t *s) {
    (void)s;
    return false;
}

unsigned shell_width(shell_t *s) {
    (void)s;
    return 80;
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
    static const shell_cmd_t *const tables[] = {rm_commands, files_commands, ls_commands};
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

// The lines of the output.
static int out_lines(void) {
    int n = 0;
    for (const char *o = out; (o = strchr(o, '\n')); o++)
        n++;
    return n;
}

// --- the card -------------------------------------------------------------------------------

// Paths whose removal the card fails (FS_IO), however many times it is asked: an entry that
// can't go, whatever order the walk reaches it in. The backend the layer is given is the card's
// own with its remove wrapped, as test_mail_save.c wraps the card id.
#define STAYS_MAX 40
static char stays[STAYS_MAX][WALK_PATH_LEN];
static int n_stays;
static fs_backend_t layer_backend;

#define CARD_FAILED "the card failed a read or write (sd shows the counts)"

static fs_err_t remove_or_stay(const fs_cred_t *who, const char *path) {
    for (int i = 0; i < n_stays; i++)
        if (!strcmp(stays[i], path))
            return FS_IO;
    return fs_mem_backend.remove(who, path);
}

static void stay(const char *path) {
    CHECK(n_stays < STAYS_MAX);
    if (n_stays < STAYS_MAX)
        snprintf(stays[n_stays++], sizeof(stays[0]), "%s", path);
}

static void card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(16u << 20);
    layer_backend = fs_mem_backend;
    layer_backend.remove = remove_or_stay;
    n_stays = 0;
    fs_init(&layer_backend);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    strcpy(sh.cwd, "/");
    cancel_at = 0;
    cancel_ends = false;
    cancel_open = 0;
    hook = NULL;
    no_room_every = 0;
    room = (longtree_room_t){0};
    others[0] = others[1] = NULL;
    script_cwd = NULL;
    lua_cwd = NULL;
    lua_sh = NULL;
}

// Nothing left open, however the case's commands ended: no file, no directory.
static void card_end(void) {
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
}

static bool exists(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

static void put_n(const char *path, size_t n) {
    static char bytes[1024];
    memset(bytes, 'x', sizeof(bytes));
    CHECK(n <= sizeof(bytes));
    CHECK_EQ(fs_mem_put(path, bytes, n), FS_OK);
}

static void put(const char *path) {
    put_n(path, 100);
}

static void dir(const char *path) {
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
}

// `n` files in `path`, named with a long prefix so a directory of many takes several blocks.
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

TEST(walk_visits_each_entry_once) {
    card();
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
    CHECK_EQ(dirs, LOST_FOUND(14, 15));     // and the root (and lost+found)
    card_end();
}

TEST(rm_r_deletes_a_tree) {
    card();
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

// More entries than one step takes, several directory blocks, deleted while being read.
TEST(rm_r_a_directory_bigger_than_a_step) {
    card();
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

TEST(rm_r_refusals_delete_nothing) {
    card();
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
    CHECK_OUT("rm: .: '.' and '..' can't be removed\n");
    strcpy(sh.cwd, "/");
    sh.io = &io_ssh;
    sh.login_uid = 1000;
    run("rm -r /sys");
    CHECK_OUT("rm: /sys/f: permission denied\nrm: /sys: 0 directories, 0 files deleted, 2 left\n");
    run("rm -r /var");
    CHECK_OUT("rm: /var/mail/m: permission denied\nrm: /var: 0 directories, 0 files deleted, 3 left\n");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(log_lines, 1);                 // the tree's one line: nothing was deleted
    int files2, dirs2;
    count("/", &files2, &dirs2);
    CHECK_EQ(files2, files);                // nothing deleted
    CHECK_EQ(dirs2, dirs);
    run("rm -r /var/mail");                 // root's too: refused for the user, whatever its name
    CHECK_OUT("rm: /var/mail/m: permission denied\nrm: /var/mail: 0 directories, 0 files deleted, 2 left\n");
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    run("rm -r /var/mail");
    CHECK_OUT("rm: /var/mail: 1 directory, 1 file deleted\n");
    run("rm -r /nosuch");
    CHECK_OUT("rm: /nosuch: no such file\n");
    run("rm -x /t");
    CHECK_OUT("rm: -x: unknown option\nusage: rm [-rfv] <path>...\n");
    run("rm -r");                           // only options: still the usage (#987)
    CHECK_OUT("usage: rm [-rfv] <path>...\n");
    card_end();
}

// The caller's own home, typed as a ~ meant for a file of that name (#1771), and root's under sudo.
TEST(rm_refuses_a_home) {
    card();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home/alice"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/root"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/root", 0, 0), FS_OK);
    sh.login_uid = 1000;
    strcpy(sh.login_user, "alice");
    run("rm -r /home/alice");
    CHECK_OUT("rm: /home/alice: is your home directory or above it\n");
    run("rm /home/alice");
    CHECK_OUT("rm: /home/alice: is your home directory or above it\n");
    sh.job.elevated = SHELL_ELEVATED;
    run("rm -r /home");
    CHECK_OUT("rm: /home: is your home directory or above it\n");
    run("rm -r /root");
    CHECK_OUT("rm: /root: is root's home directory or above it\n");
    sh.job.elevated = 0;
    sh.login_uid = SHELL_UID_ROOT;
    strcpy(sh.login_user, "root");
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home/alice/d"), FS_OK);
    run("rm -r /home/alice/d");             // what is in one goes
    run("rm -r /home/alice");               // and root may remove a user's
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/home/alice", &st), FS_NOENT);
}

// The file layer (#1196): rm deletes as its shell (files_cred()). The console may change /sys,
// and the layer's own write check lets it: as FS_USER it would refuse each entry.
TEST(rm_deletes_as_its_shell) {
    card();
    dir("/sys");
    dir("/sys/d");
    put("/sys/d/f");
    put("/sys/g");
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    run("rm /sys/g");
    CHECK_OUT("");
    CHECK(!exists("/sys/g"));
    run("rm -r /sys/d");
    CHECK_OUT("rm: /sys/d: 1 directory, 1 file deleted\n");
    CHECK(!exists("/sys/d"));
    CHECK_EQ(failed_calls, 0);
    card_end();
}

// ':' and control characters are a name's bytes (#1426), over every backend.
TEST(a_colon_or_a_control_character_is_a_names_byte) {
    card();
    put("/f");
    put("/a:b");
    put("/f\x01");
    dir("/d");
    dir("/d/x:y");
    put("/d/x:y/\xff");
    run("rm a:b");
    CHECK(!exists("/a:b"));
    run("rm f\x01");
    CHECK(!exists("/f\x01") && exists("/f"));      // not cut to "f"
    run("rm -r d/x:y");
    CHECK(!exists("/d/x:y") && exists("/d"));
    CHECK_EQ(failed_calls, 0);
    card_end();
}

// rm looks a path up once (#1011): samepath_move_stat() answers both "is it the working
// directory or above it" and "what is it", then the removal looks it up itself. In a large
// directory every lookup is a scan on the card (over ext4 a hash lookup, still a read), so a
// second look is a cost the counts here show: the card's stats and removes, around one rm.
static void lookups(const char *line, unsigned *stats, unsigned *removes) {
    unsigned s0 = fs_mem_calls(FS_MEM_STAT), r0 = fs_mem_calls(FS_MEM_REMOVE);
    unsigned o0 = fs_mem_calls(FS_MEM_OPEN) + fs_mem_calls(FS_MEM_OPENDIR);
    run(line);
    *stats = fs_mem_calls(FS_MEM_STAT) - s0;
    *removes = fs_mem_calls(FS_MEM_REMOVE) - r0;
    // nor a lookup made another way: no file or directory opened to look
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN) + fs_mem_calls(FS_MEM_OPENDIR) - o0, 0);
}

TEST(rm_looks_a_path_up_once) {
    card();
    dir("/big");
    for (int i = 0; i < 300; i++) {
        char name[32];
        snprintf(name, sizeof(name), "/big/f%04d", i);
        put(name);
    }
    unsigned stats, removes;
    // A file there: the path looked up once (samepath_move_stat(), the working directory the
    // root, which isn't), then the removal.
    lookups("rm /big/f0299", &stats, &removes);
    CHECK_EQ(stats, 1);
    CHECK_EQ(removes, 1);
    CHECK(!exists("/big/f0299"));
    // Not there: the same look, then one more to say why (stat_dir(), as f_stat() said it).
    lookups("rm /big/nosuch", &stats, &removes);
    CHECK_EQ(stats, 2);
    CHECK_EQ(removes, 0);
    CHECK_OUT("rm: /big/nosuch: no such file\n");
    // From inside /big: the working directory looked up as well.
    strcpy(sh.cwd, "/big");
    lookups("rm f0298", &stats, &removes);
    CHECK_EQ(stats, 2);
    CHECK_EQ(removes, 1);
    strcpy(sh.cwd, "/");
    card_end();
}

TEST(plain_rm_says_why) {
    card();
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
    put("/bad");
    fs_mem_fail(FS_MEM_REMOVE, 1, FS_IO);   // the card fails the removal: said, the file stays
    run("rm /bad");
    CHECK_OUT("rm: /bad: " CARD_FAILED "\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/bad"));
    card_end();
}

// An open file and one the card fails to remove, mid-tree: reported, their parents kept, the
// rest deleted.
TEST(rm_r_keeps_what_cannot_go_and_its_parents) {
    card();
    deep(4);
    dir("/t/other");
    wide("/t/other", 5);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/t/d0/d1/before", FS_O_READ), FS_OK);
    stay("/t/d0/zafter1");
    run("rm -r /t");
    CHECK_HAS("rm: /t/d0/d1/before: in use by another command\n");
    CHECK_HAS("rm: /t/d0/zafter1: " CARD_FAILED "\n");
    CHECK_HAS("rm: /t: 3 directories, 23 files deleted, 5 left\n");
    CHECK(!strstr(out, "not empty"));       // a parent kept isn't an error of its own
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t/d0/d1/before") && exists("/t/d0/zafter1"));
    CHECK(!exists("/t/d0/d1/d2") && !exists("/t/other") && !exists("/t/before"));
    int files, dirs;
    count("/t", &files, &dirs);
    CHECK_EQ(files, 2);
    CHECK_EQ(dirs, 3);                      // /t, /t/d0, /t/d0/d1
    CHECK_EQ(fs_close(&f), FS_OK);
    n_stays = 0;                            // the card removes it now
    run("rm -r /t");
    CHECK_OUT("rm: /t: 3 directories, 2 files deleted\n");
    CHECK(!exists("/t"));
    card_end();
}

// A tree whose deepest entries are at 511 bytes, the longest path the card takes (#1427): rm -r
// deletes all of it, from a short typed path, and -v's lines are whole.
TEST(rm_r_deletes_a_tree_that_reaches_511_bytes) {
    card();
    longtree_t t;
    longtree_long(&t, false);
    run("rm -rv /t");
    char want[LONGTREE_PATH + 32];
    snprintf(want, sizeof(want), "deleted %s\n", t.file);
    CHECK_HAS(want);
    snprintf(want, sizeof(want), "deleted %s/\n", t.empty);
    CHECK_HAS(want);
    CHECK_HAS("rm: /t: 4 directories, 2 files deleted\n");
    CHECK_EQ(out_lines(), 7);               // a line for each entry and the summary: no other
    CHECK_EQ(failed_calls, 0);
    CHECK(!exists("/t"));
    card_end();
}

// A name whose path would be 512 bytes: reported whole, kept with its parents, the rest goes.
// With a directory above it renamed shorter (`mv`), it goes too.
TEST(rm_r_a_path_too_long_is_kept) {
    card();
    longtree_t t;
    longtree_long(&t, true);
    run("rm -r /t");
    char want[LONGTREE_PATH + 96];          // the two lines, and no other: its parents aren't tried
    snprintf(want, sizeof(want), "rm: %s: path too long\n"
             "rm: /t: 1 directory, 2 files deleted, 4 left\n", t.over);
    CHECK_OUT(want);
    CHECK_EQ(failed_calls, 1);
    CHECK(!exists("/t/short") && !exists(t.file) && !exists(t.empty) && exists(t.b));
    longtree_t s;                           // the way out: a directory above it, renamed shorter
    longtree_paths(&s, 199, true);
    char line[2 * LONGTREE_PATH + 8];
    snprintf(line, sizeof(line), "mv %s %s", t.a, s.a);
    run(line);
    CHECK_OUT("");
    CHECK_EQ(strlen(s.over), 511);
    CHECK(exists(s.over));                  // as it was
    run("rm -r /t");
    CHECK_OUT("rm: /t: 3 directories, 1 file deleted\n");
    CHECK(!exists("/t"));
    card_end();
}

// A tree deeper than the walk goes (WALK_LEVELS: /t and 127 directories below it): the directory
// 128 below /t is not entered, and it and everything in it stay, with the directories above;
// the rest goes. A directory from down there moved to a shorter place (`mv`), or rm -r started
// further down, reaches them.
TEST(rm_r_leaves_what_is_too_many_directories_deep) {
    card();
    longtree_deep(130, 0);
    run("rm -r /t");
    char p[LONGTREE_PATH], line[LONGTREE_PATH + 96];
    longtree_deep_path(p, 128);
    // The two lines, and no other: the 128 directories above it are kept without being tried
    // (a removal tried would say "directory not empty" for each).
    snprintf(line, sizeof(line), "rm: %s: too many directories deep\n"
             "rm: /t: 0 directories, 128 files deleted, 129 left\n", p);
    CHECK_OUT(line);
    CHECK_EQ(failed_calls, 1);
    CHECK(!longtree_deep_has(0) && !longtree_deep_has(127));
    CHECK(longtree_deep_has(128) && longtree_deep_has(129) && longtree_deep_has(130));
    longtree_deep_path(p, 120);             // one way out: a directory from down there, moved
    snprintf(line, sizeof(line), "mv %s /m", p);        // to a shorter place
    run(line);
    CHECK_OUT("");
    run("rm -r /m");
    CHECK_OUT("rm: /m: 11 directories, 3 files deleted\n");
    CHECK_EQ(failed_calls, 0);
    longtree_deep_path(p, 100);             // the other: started further down, at a path that
    snprintf(line, sizeof(line), "rm -r %s", p);        // can be typed (202 bytes)
    run(line);
    snprintf(line, sizeof(line), "rm: %s: 20 directories, 0 files deleted\n", p);
    CHECK_OUT(line);
    CHECK_EQ(failed_calls, 0);
    run("rm -r /t");
    CHECK_OUT("rm: /t: 100 directories, 0 files deleted\n");
    CHECK(!exists("/t"));
    card_end();
}

// The longest line rm -r writes, to a slow client: a name of 255 bytes in a directory at 511
// (longtree_worst()). The client offers one byte less than the line: rm waits, then writes the
// line whole, once. A step that asked for less room than its line needs would write past what it
// was given (longtree.h's room).
TEST(rm_r_waits_for_room_for_its_longest_line) {
    card();
    longtree_t t;
    longtree_worst(&t);
    char worst[LONGTREE_PATH + 32], gone[LONGTREE_PATH + 32];
    snprintf(worst, sizeof(worst), "rm: %s: path too long\n", t.over);
    CHECK_EQ(strlen(worst), 787);
    snprintf(gone, sizeof(gone), "deleted %s\n", t.file);
    static const char sum[] = "rm: /t: 0 directories, 1 file deleted, 5 left\n";
    room.tight = (int)strlen(worst) - 1;
    run("rm -rv /t");
    CHECK(room.refused > 0);
    room.tight = 0;
    CHECK_HAS(worst);
    CHECK_HAS(gone);
    CHECK_EQ(out_len, strlen(worst) + strlen(gone) + strlen(sum));  // each once, and no other
    CHECK(out_len >= strlen(sum) && !strcmp(out + out_len - strlen(sum), sum));
    CHECK_EQ(failed_calls, 1);
    card_end();
}

// What is typed stays at 255 bytes: a path of 256 is refused by name, with -r too, and nothing
// of it is deleted.
TEST(rm_refuses_a_typed_path_of_256_bytes) {
    card();
    char p[300] = "/", f[304], line[320], want[352];
    memset(p + 1, 'n', 254);                // 255 bytes
    dir(p);
    snprintf(f, sizeof(f), "%s/f", p);
    put(f);
    snprintf(line, sizeof(line), "rm -r %s", p);
    run(line);
    snprintf(want, sizeof(want), "rm: %s: 1 directory, 1 file deleted\n", p);
    CHECK_OUT(want);
    p[255] = 'n';                           // 256
    dir(p);
    snprintf(f, sizeof(f), "%s/f", p);
    put(f);
    snprintf(want, sizeof(want), "rm: %s: path too long\n", p);
    snprintf(line, sizeof(line), "rm -r %s", p);
    run(line);
    CHECK_OUT(want);
    CHECK_EQ(failed_calls, 1);
    snprintf(line, sizeof(line), "rm %s", f);
    run(line);
    snprintf(want, sizeof(want), "rm: %s: path too long\n", f);
    CHECK_OUT(want);
    CHECK_EQ(failed_calls, 1);
    CHECK(exists(f));
    snprintf(line, sizeof(line), "rm -r %s", p + 1);    // by its name alone, from "/": 255
    run(line);
    snprintf(want, sizeof(want), "rm: %s: path too long\n", p + 1);
    CHECK_OUT(want);
    CHECK(exists(f));
    card_end();
}

TEST(rm_r_stops_on_ctrl_c) {
    card();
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

// The card changed as the firmware sees it: between two steps (the main loop's card poll, a
// command's mount), and only by a mount, after which every open directory is stale. The ask
// says no room, so the step ends there.
static unsigned dirs_at_change;

static void change_card(int ask) {
    if (ask != 20)
        return;
    dirs_at_change = fs_mem_dirs_open(NULL);
    fs_mem_card_change(true);               // unmounted and mounted again
    no_room_now = true;
}

TEST(rm_r_stops_when_the_card_changes) {
    card();
    deep(12);                               // more than one step's 64 entries
    hook = change_card;
    dirs_at_change = 0;
    run("rm -r /t");
    CHECK_HAS("rm: /t: stopped (the card changed): ");
    CHECK_EQ(failed_calls, 1);
    CHECK(strstr(logged, "stopped: the card changed: /t") != NULL);
    CHECK(exists("/t"));
    CHECK(dirs_at_change > 0);              // the walk had directories open at the change
    card_end();                             // and opened none on the card mounted since
}

// Someone moves a directory the walk is in out of the tree: its old paths lead nowhere from then
// on, and nothing of it is deleted at its new place.
static int moved_files, moved_dirs;

static void move_away(int ask) {
    if (ask != 24)
        return;
    CHECK(exists("/t/d0/d1/d2"));
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/t/d0/d1", "/saved", 0), FS_OK);
    count("/saved", &moved_files, &moved_dirs);
}

TEST(rm_r_leaves_what_is_moved_out_of_its_tree) {
    card();
    deep(12);
    hook = move_away;
    moved_files = moved_dirs = 0;
    run("rm -r /t");
    hook = NULL;
    int files, dirs;
    count("/saved", &files, &dirs);
    CHECK(moved_files > 0 && moved_dirs > 1);
    CHECK_EQ(files, moved_files);
    CHECK_EQ(dirs, moved_dirs);
    CHECK_HAS("no such");                   // rm said what it no longer found
    CHECK_EQ(failed_calls, 1);
    card_end();
}

// Every third ask finds no room: nothing is written then (the stub checks), the job waits.
TEST(rm_r_waits_for_a_slow_client) {
    card();
    deep(6);
    no_room_every = 3;
    run("rm -rv /t");
    CHECK_HAS("deleted /t/d0/d1/d2/d3/d4/d5/\n");
    CHECK_HAS("rm: /t: 7 directories, 30 files deleted\n");
    CHECK(!exists("/t"));
    CHECK(steps > asks / 3);                // each ask with no room ended a step
    card_end();
}

// Stopped with more levels than WALK_OPEN being walked: every directory closed.
TEST(rm_r_stopped_deep_closes_every_directory) {
    card();
    deep(12);
    // Ctrl-C at the first step that finds the walk holding a level open once it has been
    // WALK_OPEN deep (the card's order decides which step that is): the stop has directories
    // to close. A slow client ends the steps mid-walk (on ext4 one step would otherwise take
    // the whole tree).
    cancel_open = WALK_OPEN;
    open_at_cancel = 0;
    no_room_every = 2;
    run("rm -rv /t");
    no_room_every = 0;
    cancel_open = 0;
    CHECK_HAS("rm: /t: stopped (Ctrl-C): ");
    CHECK(strstr(logged, "stopped: Ctrl-C: /t (from console)") != NULL);
    CHECK(open_at_cancel > 0);              // stopped with levels open,
    unsigned most = 0;
    CHECK_EQ(fs_mem_dirs_open(&most), 0);   // and every one closed,
    CHECK_EQ(most, WALK_OPEN);              // of the most the walk holds
    CHECK(exists("/t"));
    int files, dirs;                        // with the top still to finish (which of /t's
    count("/t", &files, &dirs);             // entries are left is the card's order)
    CHECK(files > 0 && dirs > 1);
    run("rm -r /t");                        // the rest, then a whole tree again
    CHECK(!exists("/t"));
    deep(12);
    cancel_ends = true;                     // the session ends: said as such
    cancel_at = 2;                          // (step 1 starts the tree)
    run("rm -r /t");
    CHECK_HAS("rm: /t: stopped (the session ended): ");
    CHECK(strstr(logged, "stopped: the session ended: /t") != NULL);
    CHECK_EQ(failed_calls, 1);
    card_end();
}

// A working directory spelled another way (`..`), and another shell's.
TEST(rm_r_refuses_a_working_directory_however_spelled) {
    card();
    deep(2);
    dir("/long_directory_name");
    dir("/long_directory_name/sub");
    strcpy(sh.cwd, "/t/d0");
    run("rm -r /t");
    CHECK_OUT("rm: /t: is the current directory or above it\n");
    run("rm -r ../d0/..");
    CHECK_OUT("rm: ../d0/..: '.' and '..' can't be removed\n");
    strcpy(sh.cwd, "/");
    static shell_t other;
    memset(&other, 0, sizeof(other));
    other.io = &io_ssh;
    other.login_uid = 1000;
    strcpy(other.cwd, "/t/d0/d1");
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

// A make works where it was started, whatever its shell does meanwhile.
TEST(rm_r_refuses_a_running_makes_directory) {
    card();
    deep(2);
    strcpy(sh.cwd, "/");
    make_cwd = "/t/d0";
    run("rm -r /t");
    CHECK_OUT("rm: /t: a running make's working directory is in it (?)\n");
    CHECK(exists("/t/d0/before"));
    make_cwd = NULL;
    build_cwd = "/t/d0";
    run("rm -r /t");
    CHECK_OUT("rm: /t: a running pkg build's working directory is in it (?)\n");
    CHECK(exists("/t/d0/before"));
    build_cwd = NULL;
    list_cwd = "/t/d0";
    run("rm -r /t");
    CHECK_OUT("rm: /t: a background line's working directory is in it (?)\n");
    CHECK(exists("/t/d0/before"));
    list_cwd = NULL;
    card_end();
}

// A script's `cd` is its own, apart from its shell's between steps (#784): a background script
// of this very shell, or cron's task, working in /t/d0 keeps /t from going.
TEST(rm_r_refuses_a_running_scripts_working_directory) {
    card();
    deep(2);
    strcpy(sh.cwd, "/");
    script_cwd = "/t/d0";
    script_sh = &sh;
    run("rm -r /t");
    CHECK_OUT("rm: /t: a running script's working directory is in it (console)\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t/d0/before"));
    static const shell_io_t io_cron = {.name = "cron", .console = false};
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
    card();
    deep(2);
    strcpy(sh.cwd, "/");
    lua_cwd = "/t/d0";
    lua_sh = NULL;                      // lua -b
    run("rm -r /t");
    CHECK_OUT("rm: /t: a running Lua script's working directory is in it (lua -b)\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(exists("/t/d0/before"));
    lua_sh = &sh;                       // lua x.lua &, this shell now in /
    run("rm -r /t/d0");
    CHECK_OUT("rm: /t/d0: a running Lua script's working directory is in it (console)\n");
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
    run_from(&second, "/t/d0");             // it
}

TEST(rm_r_refuses_a_tree_another_rm_r_is_deleting) {
    card();
    deep(4);
    memset(&second, 0, sizeof(second));
    second.io = &io_ssh;
    second.login_uid = 1000;
    strcpy(second.cwd, "/");
    hook = overlapping;
    run("rm -r /t/d0");
    CHECK_HAS("rm: /t: another rm -r is deleting it, or a tree around it\n");
    CHECK_HAS("rm: /t/d0/d1: another rm -r is deleting it, or a tree around it\n");
    CHECK_HAS("rm: /t/d0: another rm -r is deleting it, or a tree around it\n");
    CHECK_HAS("rm: /t/d0: 4 directories, 15 files deleted\n");
    CHECK_EQ(failed_calls, 3);              // the refused three
    CHECK_EQ(log_lines, 1);
    CHECK(!exists("/t/d0") && exists("/t/before"));
    hook = NULL;
    run("rm -r /t");                        // the first one ended: no longer in the way
    CHECK_OUT("rm: /t: 1 directory, 5 files deleted\n");
    card_end();
}

// --- several paths (#987) ----------------------------------------------------------------------

// Each path in turn: one that can't go is said and the rest still go; the command fails.
TEST(rm_takes_several_paths) {
    card();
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
    card();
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
    card();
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
    card();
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
    CHECK_HAS("rm: .: '.' and '..' can't be removed\n");
    CHECK_HAS("rm: ..: '.' and '..' can't be removed\n");
    CHECK_HAS("rm: /t: is the current directory or above it\n");
    CHECK(!exists("/x") && exists("/t/d0/d1"));
    strcpy(sh.cwd, "/");
    run("rm -r / /y");
    CHECK_HAS("rm: /: is the current directory or above it\n");
    CHECK(!exists("/y"));
    static shell_t other;
    memset(&other, 0, sizeof(other));
    other.io = &io_ssh;
    other.login_uid = 1000;
    strcpy(other.cwd, "/u");
    others[0] = &other;
    sh.io = &io_ssh;                        // protected paths: from SSH
    sh.login_uid = 1000;
    run("rm -r /u /var/conf /z");
    CHECK_HAS("rm: /u: another shell's working directory is in it (ssh)\n");
    CHECK_HAS("rm: /var/conf: permission denied\n");
    CHECK_EQ(failed_calls, 2);
    CHECK(exists("/u/f") && exists("/var/conf") && !exists("/z"));
    others[0] = NULL;
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    card_end();
}

// As Linux's rm: a path that ends in '/' names a directory, and one whose last component is "."
// or ".." is refused (POSIX; coreutils' "refusing to remove '.' or '..' directory"). rm resolves
// ".." as text, so "proj/biuld/..", a typing mistake, was all of proj.
TEST(rm_takes_a_trailing_slash_and_dots_as_linux_does) {
    card();
    dir("/proj");
    put("/proj/work");
    put("/notes");
    static const char *const dots[] = {
        "proj/biuld/..", "proj/..", "proj/.", "proj/./", "proj/work/..", "proj/biuld/.",
    };
    for (size_t i = 0; i < sizeof(dots) / sizeof(dots[0]); i++) {
        char line[64], says[96];
        snprintf(line, sizeof(line), "rm -r %s", dots[i]);
        snprintf(says, sizeof(says), "rm: %s: '.' and '..' can't be removed\n", dots[i]);
        run(line);
        CHECK_OUT(says);
        CHECK(exists("/proj/work") && exists("/notes"));
    }
    run("rm notes/");               // lstat("notes/") is ENOTDIR
    CHECK_OUT("rm: notes/: not a directory\n");
    run("rm -r notes/");
    CHECK_OUT("rm: notes/: not a directory\n");
    CHECK(exists("/notes"));
    run("rm nodir/");
    CHECK_OUT("rm: nodir/: no such file\n");
    dir("/empty");
    run("rm empty/");
    CHECK(!exists("/empty"));
    run("rm -r proj/");
    CHECK(!exists("/proj"));
    // Names that begin with dots are names.
    dir("/..a");
    put("/..a/.hid");
    dir("/...");
    put("/a..");
    run("rm -r ..a/.hid ..a/ ... a..");
    CHECK(!exists("/..a") && !exists("/...") && !exists("/a.."));
    card_end();
}

// Ctrl-C between paths: the paths not reached stay, and are counted.
TEST(rm_stops_between_paths) {
    card();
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
    card();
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
    card();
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
    // Into a directory where the name is taken: said, nothing replaced (moved here from
    // test_rm_fatfs's FR_DENIED case, whose other checks were FAT's).
    put("/a");
    dir("/e");
    dir("/e/a");
    put("/a");
    run("mv /a /e");                        // a directory has the name: said, nothing replaced
    CHECK_OUT("mv: /a to /e/a: is a directory\n");
    CHECK(!strstr(out, "card"));
    CHECK(exists("/a"));
    char src[200] = "/", into[200] = "/", taken[512], line[512], want[1024];
    memset(src + 1, 's', 120);              // two long paths: past shell_eprintf()'s 256 bytes
    memset(into + 1, 'm', 120);
    put(src);
    dir(into);
    snprintf(taken, sizeof(taken), "%s%s", into, src);
    dir(taken);
    snprintf(line, sizeof(line), "mv %s %s", src, into);
    run(line);
    snprintf(want, sizeof(want), "mv: %s to %s: is a directory\n", src, taken);
    CHECK_OUT(want);                        // the why survives
    CHECK(exists(src));
    card_end();
}

// `mv * d` with d among the sources, and d/sub into d/sub/x: that source is refused (FatFs
// lost the tree, #492), the rest move.
TEST(mv_refuses_a_directory_into_itself_and_goes_on) {
    card();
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
    card();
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
    card();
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
    CHECK_HAS("cp: /e: is a directory (-r copies it)\n");
    CHECK_HAS("cp: /gone: no such file\n");
    CHECK_HAS("cp: /d/in: source and destination are the same\n");
    CHECK_HAS("/b: copied 100 bytes");
    CHECK_EQ(failed_calls, 3);
    CHECK(exists("/d/a") && exists("/d/b") && exists("/a") && !exists("/d/e"));
    run("cp /d/in /d");                     // two paths: as before
    CHECK_OUT("cp: source and destination are the same\n");
    run("cp /d /e");
    CHECK_OUT("cp: /d: is a directory (-r copies it)\n");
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
    card();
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
    card();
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
    card();
    dir("/e");
    put("/f");
    static shell_t other;
    memset(&other, 0, sizeof(other));
    other.io = &io_ssh;
    other.login_uid = 1000;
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
    card();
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
    other.login_uid = 1000;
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
TEST(rm_r_reopened_levels_keep_their_place) {
    card();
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
            stay(f);
        }
        strcat(p, "/sub");
    }
    run("rm -r /t");
    CHECK_HAS("rm: /t/sub/sub/sub/sub/sub/k1: " CARD_FAILED "\n");
    CHECK_HAS("rm: /t: 0 directories, 32 files deleted, 40 left\n");
    int said = 0;
    for (const char *o = out; (o = strstr(o, ": " CARD_FAILED "\n")); o++)
        said++;
    CHECK_EQ(said, 32);                     // each once: none read twice, none skipped
    int files, dirs;
    count("/t", &files, &dirs);
    CHECK_EQ(files, 32);
    CHECK_EQ(dirs, 8);
    card_end();
}

// An argument near the path limit: lines past SHELL_PRINTF_MAX whole, the log line's counts first.
TEST(rm_r_long_lines_are_whole) {
    card();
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

// Fill the card: a file grows until a write comes up short. The card's capacity is its files'
// bytes (fs_mem.h), on the twin too.
static void fill_card(void) {
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/big", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL), FS_OK);
    static char chunk[1 << 16];
    for (int guard = 0; guard < 1000; guard++) {
        size_t put = 0;
        fs_err_t err = fs_write(&f, chunk, sizeof(chunk), &put);
        if (err != FS_OK) {
            CHECK_EQ(err, FS_NOSPC);
            CHECK(put < sizeof(chunk));
            break;
        }
        CHECK_EQ(put, sizeof(chunk));
    }
    CHECK_EQ(fs_close(&f), FS_OK);
    uint64_t total = 0, free_bytes = 1;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    CHECK_EQ(free_bytes, 0);
}

TEST(a_full_card_says_so) {
    card();
    fs_mem_set_capacity(256u << 10);
    put("/small");                          // made before the card fills
    fill_card();
    // A directory takes no bytes of the card's ledger: the card's refusal is made to happen.
    fs_mem_fail(FS_MEM_MKDIR, 1, FS_NOSPC);
    run("mkdir /newdir");
    CHECK_OUT("mkdir: /newdir: the card is full\n");
    CHECK(!exists("/newdir"));
    run("cp /small /copy");
    CHECK_HAS("cp: the card is full\n");
    CHECK(!exists("/copy") && !exists("/copy.part"));
    const char *why = NULL;
    pipe_file_t *pf = pipe_file_open(&sh, "/small", true, fs_card_id(), &why);
    CHECK(pf != NULL);
    static char lots[1 << 16];
    why = pf ? pipe_file_write(pf, lots, sizeof(lots)) : NULL;
    CHECK(why && !strcmp(why, "the card is full"));
    if (pf)
        pipe_file_close(pf);
    card_end();
}

// cp to a name of 254 characters (the longest a path under "/" holds): its "<name>.part" would
// be past the 253 bytes a typed `rm <path>` holds, so the copy goes to the name cut to 247 +
// ".part" (files/partname.h, #882) and is put in place; one already there is someone's: refused,
// named, and `rm` can remove it (#882: the 256-byte temporary was "path too long" to rm; typed,
// test_shell_line's rm_of_the_longest_temporary_can_be_typed). Copied again over the name that
// now exists, the new file takes the old one's place and leaves no other name behind.
TEST(cp_to_a_254_character_name) {
    card();
    put("/small");
    char to[300] = "/", line[600], temp[300] = "/";
    memset(to + 1, 'c', 254);
    to[255] = '\0';
    snprintf(line, sizeof(line), "cp /small %s", to);
    run(line);
    CHECK_HAS("copied 100 bytes");
    CHECK(exists(to));
    memset(temp + 1, 'c', 247);
    strcpy(temp + 248, ".part");
    CHECK(!exists(temp));
    put_n("/big", 300);
    snprintf(line, sizeof(line), "cp /big %s", to);
    run(line);
    CHECK_HAS("copied 300 bytes");
    fs_stat_t st;
    CHECK(fs_stat(&FS_SYSTEM, to, &st) == FS_OK && st.size == 300);
    CHECK(!exists(temp));
    snprintf(line, sizeof(line), "cp /small %s", to);
    CHECK_EQ(fs_remove(&FS_SYSTEM, to), FS_OK);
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

// Lines that carry a long name are written in pieces, so neither the name nor what follows it is
// cut at shell_printf()'s 256 bytes (#884): ls's lines (also into a pipe or a file), a refusal
// naming a typed path.
TEST(long_names_are_never_cut_from_a_line) {
    card();
    char file[300] = "/", sub[300] = "/", arg[300] = "/", line[600], want[1024];
    memset(file + 1, 'f', 254);             // 254 characters: the longest under "/"
    memset(sub + 1, 'e', 254);
    memset(arg + 1, 'a', 250);              // a typed path: `mkdir ` + 250 fills a line
    put(file);
    dir(sub);
    run("ls -F /");
    snprintf(want, sizeof(want), "%s/\n%s\n" LOST_FOUND("", "lost+found/\n"), sub + 1, file + 1);
    CHECK_OUT(want);
    snprintf(line, sizeof(line), "ls %s", file);     // a file named: as typed
    run(line);
    snprintf(want, sizeof(want), "%s\n", file);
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

// "..", as on Linux: what stands left of it must be there, and with -f it is no failure if not.
TEST(rm_f_says_nothing_of_a_dotdot_from_nowhere) {
    card();
    CHECK_EQ(fs_mem_put("/kept", (const uint8_t *)"x", 1), FS_OK);
    run("rm -f nosuch/../kept kept/../kept");
    CHECK_OUT("");
    CHECK_EQ(failed_calls, 0);
    run("rm nosuch/../kept");
    CHECK_OUT("rm: nosuch/../kept: no such file\n");
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/kept", &st), FS_OK);
}

// rmdir is rm for directories alone, under the same guards.
TEST(rmdir_removes_empty_directories_only) {
    card();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/e"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/full"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/full/in"), FS_OK);
    CHECK_EQ(fs_mem_put("/file", (const uint8_t *)"x", 1), FS_OK);
    run("rmdir file full gone e");
    CHECK_OUT("rmdir: file: not a directory\nrmdir: full: directory not empty (rm -r deletes it and what's in it)\n"
              "rmdir: gone: no such file\n");
    CHECK_EQ(failed_calls, 3);
    fs_stat_t st;
    CHECK(fs_stat(&FS_SYSTEM, "/file", &st) == FS_OK && fs_stat(&FS_SYSTEM, "/full/in", &st) == FS_OK);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/e", &st), FS_NOENT);
    run("rmdir -r full");
    CHECK_OUT("rmdir: -r: unknown option\nusage: rmdir [-v] <dir>...\n");
    CHECK(sh.job.misused);
    run("rmdir");
    CHECK_OUT("usage: rmdir [-v] <dir>...\n");
    run("rmdir /");
    CHECK_OUT("rmdir: /: is the current directory or above it\n");
    run("rmdir gone/../full/in");
    CHECK_OUT("rmdir: gone/../full/in: no such file\n");
    run("rmdir -v full/in/ full");
    CHECK_OUT("deleted /full/in/\ndeleted /full/\n");
    CHECK_EQ(failed_calls, 0);
}

TEST_MAIN(
    RUN(walk_visits_each_entry_once);
    RUN(cp_to_a_254_character_name);
    RUN(long_names_are_never_cut_from_a_line);
    RUN(rm_r_deletes_a_tree);
    RUN(rm_r_a_directory_bigger_than_a_step);
    RUN(rm_r_refusals_delete_nothing);
    RUN(rm_refuses_a_home);
    RUN(rm_deletes_as_its_shell);
    RUN(a_colon_or_a_control_character_is_a_names_byte);
    RUN(rm_looks_a_path_up_once);
    RUN(plain_rm_says_why);
    RUN(rm_r_keeps_what_cannot_go_and_its_parents);
    RUN(rm_r_deletes_a_tree_that_reaches_511_bytes);
    RUN(rm_r_a_path_too_long_is_kept);
    RUN(rm_r_leaves_what_is_too_many_directories_deep);
    RUN(rm_r_waits_for_room_for_its_longest_line);
    RUN(rm_refuses_a_typed_path_of_256_bytes);
    RUN(rm_r_stops_on_ctrl_c);
    RUN(rm_r_stops_when_the_card_changes);
    RUN(rm_r_leaves_what_is_moved_out_of_its_tree);
    RUN(rm_r_waits_for_a_slow_client);
    RUN(rm_r_stopped_deep_closes_every_directory);
    RUN(rm_r_refuses_a_working_directory_however_spelled);
    RUN(rm_r_refuses_a_running_makes_directory);
    RUN(rm_r_refuses_a_running_scripts_working_directory);
    RUN(rm_r_refuses_a_running_lua_scripts_working_directory);
    RUN(rm_r_refuses_a_tree_another_rm_r_is_deleting);
    RUN(rm_takes_several_paths);
    RUN(rm_a_path_gone_before_its_turn);
    RUN(rm_r_a_matched_directory_goes_whole);
    RUN(rm_refuses_path_by_path);
    RUN(rm_takes_a_trailing_slash_and_dots_as_linux_does);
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
    RUN(a_full_card_says_so);
    RUN(rm_f_says_nothing_of_a_dotdot_from_nowhere);
    RUN(rmdir_removes_empty_directories_only);
)
