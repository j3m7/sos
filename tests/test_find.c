// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// find (src/files/find.c) through the file layer over its card in memory (src/fs/fs_mem.c), and over
// ext4 as test_find_ext4: the lines GNU find prints for the same tree, unordered; -name and -type;
// what is refused; what can't be read; the walk's limits, a directory bigger than one step, a slow
// client, Ctrl-C and a card change.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/log.h"
#include "fs/fs.h"
#include "files/files.h"
#include "files/find.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#include "shell/shell.h"
#include "longtree.h"
#ifdef SOS_EXT4_TWIN_TEST
#include <ext4.h>
#endif
#include "test.h"

// --- what find needs around it ----------------------------------------------------------------

static uint64_t now;

uint64_t time_us_64(void) {
    return now += 100;
}

bool sdcard_mount(shell_t *sh) { (void)sh; return true; }
bool sdcard_mounted(void) { return true; }

static char out[1 << 17];
static size_t out_len;
static bool blocked;            // shell_write_space() said 0 and wasn't asked since

static longtree_room_t room;    // a slow client's room, when a test sets room.tight (longtree.h)

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    CHECK(!blocked);
    longtree_room_wrote(&room, len);
    if (len > sizeof(out) - 1 - out_len)
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out[out_len += len] = '\0';
}

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    shell_write(s, buf, len);
}

// As shell_core.c's shell_printf(): 256 bytes, a longer line cut to end in a newline.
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

static int asks;
static int no_room_every;       // every n-th ask says no room (0: never)
static int card_change_at;      // the ask that changes the card (0: none)

// A card change as the firmware sees it: between two steps, and only by a mount, after which
// every open directory is stale. The ask says no room, so the step ends there.
int shell_write_space(shell_t *sh) {
    (void)sh;
    asks++;
    bool changed = card_change_at && asks == card_change_at;
    if (changed)
        fs_mem_card_change(true);
    blocked = no_room_every && asks % no_room_every == 0;
    // A change ends the step but isn't a full terminal: the next step's stop message is written
    // without asking, as at any stop.
    return blocked || changed ? 0 : 4096;
}

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

static int steps;
static int cancel_at;           // the step that gets Ctrl-C (0: none)

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 1;; steps++) {
        bool cancel = cancel_at && steps == cancel_at;
        if (!step(sh, arg, cancel))
            return;
        if (cancel || steps >= 1000000) {
            CHECK(!"the job went on");
            return;
        }
    }
}

// --- the shell ------------------------------------------------------------------------------

static const shell_io_t io_ssh = {.name = "ssh", .console = false};
static shell_t sh;

// find asks for its room here (stub_shell_waits.c's is weak): by the rule above, and by the slow
// client's.
bool shell_job_room(shell_t *s, int need) {
    return longtree_room_ask(&room, need, shell_write_space(s));
}

static void run(const char *line) {
    char buf[512];
    char *argv[32];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 31; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_len = 0;
    out[0] = '\0';
    failed_calls = 0;
    asks = 0;
    blocked = false;
    find_commands[0].runv(&sh, argc, argv);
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

static void card(void) {
    fs_mem_reset();
    fs_mem_set_capacity(64u << 20);
    fs_mem_set_time(1798329600);            // 2026-12-27 00:00 UTC
    fs_init(&fs_mem_backend);
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_ssh;
    strcpy(sh.cwd, "/");
    cancel_at = no_room_every = card_change_at = 0;
    room = (longtree_room_t){0};
}

static void card_end(void) {
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);    // find holds no directory once it has ended
}

static void put(const char *path) { CHECK_EQ(fs_mem_put(path, (const uint8_t *)"x", 1), FS_OK); }
static void dir(const char *path) { CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK); }

static int by_text(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

// The output's lines, sorted, against `want` with a blank between them.
static void lines_are(const char *want) {
    static char text[sizeof(out)], got[sizeof(out)];
    char *line[64];
    int n = 0;
    strcpy(text, out);
    for (char *l = strtok(text, "\n"); l && n < 64; l = strtok(NULL, "\n"))
        line[n++] = l;
    qsort(line, (size_t)n, sizeof(line[0]), by_text);
    got[0] = '\0';
    for (int i = 0; i < n; i++)
        strcat(strcat(got, i ? " " : ""), line[i]);
    CHECK(!strcmp(got, want));
    if (strcmp(got, want))
        fprintf(stderr, "  got:    \"%s\"\n  wanted: \"%s\"\n", got, want);
}

#define FINDS(line, want) do {          \
        run(line);                      \
        lines_are(want);                \
        CHECK_EQ(failed_calls, 0);      \
    } while (0)

static void tree(void) {
    card();
    dir("/t");
    put("/t/a.log");
    put("/t/.hid.log");
    dir("/t/d.log");
    put("/t/d.log/b.txt");
    dir("/t/d.log/e");
    put("/t/d.log/e/a.log");
}

// --- the tests ------------------------------------------------------------------------------

TEST(paths_are_printed_as_typed_and_down) {
    tree();
    FINDS("find /t", "/t /t/.hid.log /t/a.log /t/d.log /t/d.log/b.txt /t/d.log/e /t/d.log/e/a.log");
    FINDS("find /t/", "/t/ /t/.hid.log /t/a.log /t/d.log /t/d.log/b.txt /t/d.log/e /t/d.log/e/a.log");
    strcpy(sh.cwd, "/t/d.log");
    FINDS("find", ". ./b.txt ./e ./e/a.log");
    FINDS("find .", ". ./b.txt ./e ./e/a.log");
    FINDS("find e ../a.log", "../a.log e e/a.log");
    FINDS("find ..//d.log/e", "..//d.log/e ..//d.log/e/a.log");
    strcpy(sh.cwd, "/");
    FINDS("find / -name *.*", "/t/.hid.log /t/a.log /t/d.log /t/d.log/b.txt /t/d.log/e/a.log");
    FINDS("find / -name t", "/t");
    FINDS("find t/d.log/e", "t/d.log/e t/d.log/e/a.log");
    card_end();
}

TEST(name_and_type_choose) {
    tree();
    FINDS("find /t -name *.log", "/t/.hid.log /t/a.log /t/d.log /t/d.log/e/a.log");  // '*' takes a '.' too
    FINDS("find /t -name *.log -type f", "/t/.hid.log /t/a.log /t/d.log/e/a.log");
    FINDS("find /t -type d -name *.log", "/t/d.log");
    FINDS("find /t -type d", "/t /t/d.log /t/d.log/e");
    FINDS("find /t -name ?", "/t /t/d.log/e");
    FINDS("find /t/ -name t", "/t/");
    FINDS("find /t -name A.log", "");
    FINDS("find /t -name ./e", "/t/d.log/e");       // as the shell gives a name like 2026 or -x
}

TEST(the_start_is_matched_by_its_last_part) {
    tree();
    strcpy(sh.cwd, "/t");
    FINDS("find . -name .", ".");
    FINDS("find -name e", "./d.log/e");
    FINDS("find a.log -name a*", "a.log");
    FINDS("find / -name /", "/");
    FINDS("find /t/d.log/e -name e", "/t/d.log/e");
}

TEST(what_is_typed_wrong_is_refused) {
    tree();
#define USE "usage: find [<dir>...] [-name <pattern>] [-type f|d]\n"
    static const char *const wrong[][2] = {
        {"find /t -maxdepth 1", "find: -maxdepth: unknown option\n" USE},
        {"find /t -name a -o -name b", "find: -o: unknown option\n" USE},
        {"find /t ! -name a", "find: !: unknown option\n" USE},
        {"find /t )", "find: ): unknown option\n" USE},
        {"find /t -name", "find: -name: a value is missing\n" USE},
        {"find /t -type", "find: -type: a value is missing\n" USE},
        {"find /t -type l", "find: l: -type takes f (a file) or d (a directory)\n" USE},
        {"find /t -name a.log b.log", "find: b.log: paths come first (and a pattern in quotes)\n" USE},
        {"find -name a /t", "find: /t: paths come first (and a pattern in quotes)\n" USE},
        {"find -name a -name b", "find: -name: given twice\n" USE},
        {"find -name d/a", "find: d/a: -name looks at the last part of a path only, which has no '/'\n" USE},
    };
    for (size_t i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        sh.job.misused = false;
        run(wrong[i][0]);
        CHECK_OUT(wrong[i][1]);
        CHECK(sh.job.misused);
    }
}

TEST(what_cant_be_read_is_said_and_the_rest_searched) {
    tree();
    run("find /none /t/d.log/e /t/a.log/ /none/../t");
    CHECK_OUT("find: /none: no such file\n/t/d.log/e\n/t/d.log/e/a.log\n"
              "find: /t/a.log/: not a directory\nfind: /none/../t: no such file\n");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/t/d.log/e", 0700), FS_OK);
    sh.login_uid = 1000;
    run("find /t/d.log");                       // the directory itself is there, as GNU shows it
    CHECK_HAS("/t/d.log/e\nfind: /t/d.log/e: permission denied\n");
    CHECK_HAS("/t/d.log/b.txt\n");
    CHECK_EQ(out_lines(), 4);
    CHECK_EQ(failed_calls, 1);
    run("find /t/d.log/e -type f");
    CHECK_OUT("find: /t/d.log/e: permission denied\n");
    CHECK_EQ(failed_calls, 1);
    strcpy(sh.cwd, "/t/d.log");                 // the path in an error is as typed too
    run("find -type d");
    CHECK_OUT(".\n./e\nfind: ./e: permission denied\n");
    run("find e/ -name zz");
    CHECK_OUT("find: e/: permission denied\n");
    card_end();
}

#ifdef SOS_EXT4_TWIN_TEST
// SOS makes no links, but a card written elsewhere can have them.
TEST(links_are_neither_and_not_followed) {
    tree();
    CHECK_EQ(ext4_fsymlink("/t/d.log", "/t/l"), 0);
    FINDS("find /t/l", "/t/l");
    FINDS("find /t -name l", "/t/l");
    FINDS("find /t -name l -type f", "");
    FINDS("find /t -name l -type d", "");
    card_end();
}
#endif

TEST(a_big_directory_and_a_slow_client) {
    tree();
    dir("/w");
    char p[64];
    for (int i = 0; i < 600; i++) {
        snprintf(p, sizeof(p), "/w/f%04d", i);
        put(p);
    }
    run("find /w");
    CHECK_EQ(out_lines(), 601);
    CHECK(steps > 5);
    no_room_every = 3;
    run("find /w -name f*");
    CHECK_EQ(out_lines(), 600);
    no_room_every = 0;
    cancel_at = 3;
    run("find /w");
    CHECK_HAS("find: stopped: Ctrl-C\n");
    CHECK(out_lines() < 300 && failed_calls == 1);
    cancel_at = 0;
    card_change_at = 40;
    run("find /w");
    CHECK_HAS("find: stopped: " FILES_CARD_CHANGED "\n");
    CHECK_EQ(failed_calls, 1);
    card_end();
}

TEST(the_walks_limits_are_said) {
    card();
    longtree_t t;
    char want[2000], p[LONGTREE_PATH];
    longtree_worst(&t);                         // a name past 511 bytes, and the room for its line
    run("find /t -name n*");
    snprintf(want, sizeof(want), "find: %s: path too long\n", t.over);
    CHECK_OUT(want);
    CHECK_EQ(failed_calls, 1);
    room.tight = (int)strlen(want) - 1;
    run("find /t -name n*");
    CHECK_OUT(want);
    CHECK(room.refused > 0);
    room = (longtree_room_t){.tight = 512};     // the longest path: 511 bytes and the newline
    run("find /t -type f");
    snprintf(want, sizeof(want), "%s\n", t.file);
    CHECK_HAS(want);
    card();
    longtree_deep(130, 200);
    run("find /t");
    longtree_deep_path(p, 128);                 // shown, and not entered
    snprintf(want, sizeof(want), "\n%s\nfind: %s: too many directories deep\n", p, p);
    CHECK_HAS(want);
    CHECK_EQ(out_lines(), 130);
    CHECK_EQ(failed_calls, 1);
    char line[300] = "find /";
    memset(line + 6, 'a', 255);
    run(line);
    CHECK_HAS(": ");
    CHECK_EQ(failed_calls, 1);
    card();                                     // typed long, an error far down: the card's own path
    longtree_worst(&t);
    strcpy(line, "find ");
    for (int i = 0; i < 120; i++)
        strcat(line, "./");
    strcat(line, "t -name zz");
    snprintf(want, sizeof(want), "find: %s: path too long\n", t.over);
    room = (longtree_room_t){.tight = (int)strlen(want) - 1};
    run(line);
    CHECK_OUT(want);
    card_end();
}

TEST_MAIN(
    RUN(paths_are_printed_as_typed_and_down);
    RUN(name_and_type_choose);
    RUN(the_start_is_matched_by_its_last_part);
    RUN(what_is_typed_wrong_is_refused);
    RUN(what_cant_be_read_is_said_and_the_rest_searched);
#ifdef SOS_EXT4_TWIN_TEST
    RUN(links_are_neither_and_not_followed);
#endif
    RUN(a_big_directory_and_a_slow_client);
    RUN(the_walks_limits_are_said);
)
