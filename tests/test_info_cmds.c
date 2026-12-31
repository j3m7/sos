// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// echo, free, uname, date, sleep and df (src/shell/info_cmds.c) over figures made up here: the columns are
// Linux's, an option or word that isn't known is refused, and sleep ends when it should.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/settings.h"
#include "core/version.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_backend.h"
#include "shell/charwidth.h"
#include "shell/info_cmds.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "pico/stdlib.h"
#include "test.h"
#include "time/timesync.h"
#include "time/tzshow.h"

static char out[4096];
static int failed;
static shell_t sh;

static void put(const char *fmt, va_list ap) {
    size_t n = strlen(out);
    vsnprintf(out + n, sizeof(out) - n, fmt, ap);
}
void shell_printf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    put(fmt, ap);
    va_end(ap);
}
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    put(fmt, ap);
    va_end(ap);
}
void shell_write(shell_t *s, const char *buf, size_t len) { shell_printf(s, "%.*s", (int)len, buf); }
void shell_ewrite(shell_t *s, const char *buf, size_t len) { shell_write(s, buf, len); }
void shell_job_failed(shell_t *s) { (void)s; failed++; }
void files_put_name(shell_t *s, int err, const char *name) { (void)err; shell_printf(s, "%s", name); }

// progline.c's, which draws nothing here.
bool shell_has_terminal(shell_t *s) { (void)s; return false; }
unsigned shell_width(shell_t *s) { (void)s; return 80; }
void shell_term_ctl(shell_t *s, const char *seq) { (void)s; (void)seq; }
int charwidth(uint32_t cp) { (void)cp; return 1; }
bool shell_errors_kept(shell_t *sh) { (void)sh; return false; }
bool shell_output_piped(const shell_t *s) { (void)s; return false; }
uint64_t time_us_64(void) { return 0; }
static int space = 4096;
int shell_write_space(shell_t *s) { (void)s; return space; }
static int room_waits;
void shell_job_wait_room(shell_t *s, uint64_t at) { (void)s, (void)at; room_waits++; space = 200; }

static bool psram;
static size_t largest = 300 * 1024;
heap_info_t heap_info(void) { return (heap_info_t){.total = 400 * 1024, .used = 60 * 1024 + 512}; }
size_t heap_largest_free(void) { return largest; }
size_t heap_free(void) { return largest; }
bool heap_pool_ready(heap_pool_t pool) { return pool == HEAP_POOL_PSRAM && psram; }
heap_pool_info_t heap_pool_info(heap_pool_t pool) {
    (void)pool;
    return (heap_pool_info_t){.total = 8u << 20, .used = 1u << 20, .free = 7u << 20, .largest = 6u << 20};
}
static bool no_memory;
static int blocks;
void *heap_alloc(heap_tag_t tag, size_t n) { (void)tag; blocks += !no_memory; return no_memory ? NULL : malloc(n); }
void heap_release(heap_tag_t tag, void *p) { (void)tag; blocks--; free(p); }

static sos_config_t config = {.hostname = "sos2"};
#include "settings_stub.h"
const char *const sos_version = "0123456789ab";
const char *const sos_describe = "v0.2.0-31-g0123456789ab";

static bool clock_set = true;
bool timesync_clock_set(void) { return clock_set; }
static const char *zone(void) { return "PST8PDT,M3.2.0,M11.1.0"; }
time_t time(time_t *t) {
    if (t)
        *t = 1798660203;
    return 1798660203;              // Wed Dec 30 19:50:03 UTC 2026
}

static uint64_t now;
static uint64_t waited_until;
static int steps, cancel_at;
uint64_t shell_now_us(void) { return now; }
void shell_job_wait_until(shell_t *s, uint64_t at) { (void)s; waited_until = at; }
void shell_run_job(shell_t *s, shell_job_fn step, void *arg) {
    for (steps = 1; step(s, arg, steps == cancel_at); steps++)
        now += (waited_until - now + 1) / 2;    // a wait may end early
}

static sdcard_info_t card = {.total = 30ull << 30, .free = 20ull << 30, .free_ok = true};
static bool card_in = true;
bool sdcard_mount(shell_t *s) {
    if (!card_in) {
        shell_eprintf(s, "no card\n");
        shell_job_failed(s);
    }
    return card_in;
}
bool sdcard_info(sdcard_info_t *in) { *in = card; return true; }
const fs_cred_t *files_cred(const shell_t *s) { (void)s; return NULL; }
fs_err_t fs_stat(const fs_cred_t *who, const char *path, fs_stat_t *st) {
    (void)who;
    memset(st, 0, sizeof(*st));
    st->kind = strcmp(path, "/file") ? FS_KIND_DIR : FS_KIND_FILE;
    return strstr(path, "gone") ? FS_NOENT : FS_OK;
}
bool fs_access_ok(const fs_cred_t *who, uint16_t uid, uint16_t gid, unsigned mode, bool dir, unsigned want) {
    (void)who, (void)uid, (void)gid, (void)mode, (void)dir, (void)want;
    return true;
}
const char *fs_strerror(fs_err_t e) { return e == FS_NOENT ? "no such file" : "not a directory"; }

static void run(const char *line) {
    char buf[300], *argv[16];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *p = buf; p && *p && argc < 15;) {    // words between '|'
        argv[argc++] = p;
        p = strchr(p, '|');
        if (p)
            *p++ = '\0';
    }
    argv[argc] = NULL;
    out[0] = '\0';
    failed = 0;
    sh.job.misused = false;
    strcpy(sh.cwd, "/");
    for (const shell_cmd_t *c = info_commands; c->name; c++)
        if (!strcmp(c->name, argv[0])) {
            c->runv(&sh, argc, argv);
            return;
        }
    CHECK(!"no such command");
}

#define SAYS(line, text) do { \
        run(line); \
        CHECK(!strcmp(out, (text)) && !failed); \
        if (strcmp(out, (text))) \
            fprintf(stderr, "  \"%s\" gave \"%s\"\n  wanted \"%s\"\n", line, out, (text)); \
    } while (0)

TEST(free_has_linuxs_columns) {
#define FREE_HEAD "               total        used        free     largest\n"
    SAYS("free", FREE_HEAD "Mem:             400          60         339         300\n");
    SAYS("free|-b", FREE_HEAD "Mem:          409600       61952      347648      307200\n");
    SAYS("free|-h", FREE_HEAD "Mem:           400Ki        61Ki       340Ki       300Ki\n");
    psram = true;
    SAYS("free|-m", FREE_HEAD "Mem:               0           0           0           0\n"
                    "PSRAM:             8           1           7           6\n");
    psram = false;
}

TEST(uname_prints_what_is_asked_in_its_own_order) {
    SAYS("uname", "SOS\n");
    SAYS("uname|-a", "SOS sos2 v0.2.0-31-g0123456789ab Pico 2 W armv8m SOS\n");
    SAYS("uname|-rn", "sos2 v0.2.0-31-g0123456789ab\n");
    SAYS("uname|-m|-s", "SOS armv8m\n");
}

TEST(date_shows_the_time_in_the_zone) {
    SAYS("date", "Wed Dec 30 11:50:03 PST 2026\n");
    SAYS("date|-u", "Wed Dec 30 19:50:03 UTC 2026\n");
    SAYS("date|+%F %T", "2026-12-30 11:50:03\n");
    SAYS("date|-u|+%s", "1798660203\n");
    SAYS("date|+", "\n");
    clock_set = false;
    run("date");
    CHECK(!strcmp(out, "date: the clock isn't set (timectl)\n") && failed == 1 && !sh.job.misused);
    clock_set = true;
}

TEST(sleep_ends_when_it_should) {
    static const struct { const char *line; uint64_t us; } S[] = {
        {"sleep|2", 2000000},       {"sleep|0", 0},             {"sleep|0.25", 250000},   {"sleep|.5", 500000},
        {"sleep|1.5m", 90000000},   {"sleep|1h", 3600000000u},  {"sleep|2d", 172800000000u},
        {"sleep|1|2s", 3000000},    {"sleep|0.00000099", 0},    {"sleep|999999999", 999999999000000u},
        {"sleep|11574d", 999993600000000u},
        {"sleep|0.1234567", 123456},
    };
    for (size_t i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        uint64_t from = now;
        run(S[i].line);
        CHECK_EQ(now - from, S[i].us);
        CHECK(!out[0] && !failed && !blocks);
    }
    cancel_at = 2;
    run("sleep|10");
    CHECK(steps == 2 && failed == 1 && !blocks);
    cancel_at = 0;
    no_memory = true;
    run("sleep|10");
    CHECK(!strcmp(out, "sleep: out of memory\n") && failed == 1 && !sh.job.misused);
    no_memory = false;
}

TEST(df_has_linuxs_columns) {
#define DF_HEAD  "Filesystem     1K-blocks     Used Available Use% Mounted on\n"
#define DF_ROW   "card            31457280 10485760  20971520  34% /\n"
#define DF_HHEAD "Filesystem      Size  Used Avail Use% Mounted on\n"
    SAYS("df", DF_HEAD DF_ROW);
    SAYS("df|-h", DF_HHEAD "card             30G   10G   20G  34% /\n");
    SAYS("df|/|file", DF_HEAD DF_ROW DF_ROW);
    run("df|gone|/|file/");
    CHECK(!strcmp(out, "df: gone: no such file\n" DF_HEAD DF_ROW "df: file/: not a directory\n"));
    CHECK(failed == 2 && !sh.job.misused);
    run("df|gone/..");
    CHECK(!strcmp(out, "df: gone/..: no such file\n") && failed == 1);
    run("df|gone");
    CHECK(!strcmp(out, "df: gone: no such file\n") && failed == 1);
    char df[] = "df", root[] = "/", *many[SHELL_WORDS_MAX + 2] = {df};     // a pattern's names
    for (int i = 1; i <= SHELL_WORDS_MAX; i++)
        many[i] = root;
    out[0] = '\0';
    sh.job.misused = false;
    for (const shell_cmd_t *c = info_commands; c->name; c++)
        if (!strcmp(c->name, "df"))
            c->runv(&sh, SHELL_WORDS_MAX + 1, many);
    CHECK(strstr(out, "df: too many paths") == out && !strstr(out, "Filesystem") && sh.job.misused);
    card_in = false;
    run("df");
    CHECK(!strcmp(out, "no card\n") && failed == 1);
    card_in = true;
    card.free_ok = false;
    run("df");
    CHECK(strstr(out, "can't be read") && failed == 1);
    card.free_ok = true;
}

TEST(what_is_typed_wrong_is_refused) {
    static const char *const bad[] = {
        "free|-x", "free|x", "uname|-z", "uname|x", "date|-s|10:00", "date|2020", "date|+%F|%T", "date|+%Q",
        "sleep", "sleep|x", "sleep|1x", "sleep|-1", "sleep|1.5.2", "sleep|.", "sleep|", "sleep|1000000000",
        "sleep|1|1|1|1|1|1|1|1|1", "sleep|1ms", "sleep|11575d", "sleep|213503983d", "sleep|999999999h", "df|-x",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        run(bad[i]);
        CHECK(strstr(out, "\nusage: ") && sh.job.misused && failed == 1 && !blocks);
        if (!sh.job.misused)
            fprintf(stderr, "  %s: %s\n", bad[i], out);
    }
    char longest[290] = "date|+";
    while (strlen(longest) < 280)
        strcat(longest, "%c");
    run(longest);
    CHECK(strstr(out, "too long") && sh.job.misused);
}

static void echo(int argc, char **argv) {
    out[0] = '\0';
    failed = 0;
    sh.job.misused = false;
    for (const shell_cmd_t *c = info_commands; c->name; c++)
        if (!strcmp(c->name, "echo"))
            c->runv(&sh, argc, argv);
}

// More words than a typed line holds are names in place of a pattern: written by a job, in pieces.
TEST(echo_prints_any_number_of_words) {
    char name[] = "echo", n[] = "-n", e[] = "-e", word[250][8], want[2000];
    char *argv[253] = {name};
    for (int bare = 0; bare < 2; bare++)
        for (int words = 0; words <= 250; words++) {
            int argc = 1;
            size_t len = 0;
            want[0] = '\0';
            if (bare)
                argv[argc++] = n;
            for (int i = 0; i < words; i++) {
                snprintf(word[i], sizeof(word[i]), "w%d", i);
                argv[argc++] = word[i];
                len += (size_t)snprintf(want + len, sizeof(want) - len, "%s%s", i ? " " : "", word[i]);
            }
            if (!bare)
                snprintf(want + len, sizeof(want) - len, "\n");
            argv[argc] = NULL;
            space = 100;                                // no room at first
            echo(argc, argv);
            CHECK(!strcmp(out, want) && !failed && !blocks);
        }
    CHECK(room_waits > 0);
    space = 4096;
    no_memory = true;
    echo(252, argv);
    CHECK(!strcmp(out, "echo: out of memory\n") && failed == 1);
    no_memory = false;
    argv[1] = e;
    echo(3, argv);
    CHECK(!strcmp(out, "echo: -e: unknown option\nusage: echo [-n] <text>\n") && sh.job.misused);
}

TEST_MAIN(
    tzshow_source(zone);
    RUN(free_has_linuxs_columns);
    RUN(uname_prints_what_is_asked_in_its_own_order);
    RUN(date_shows_the_time_in_the_zone);
    RUN(sleep_ends_when_it_should);
    RUN(df_has_linuxs_columns);
    RUN(what_is_typed_wrong_is_refused);
    RUN(echo_prints_any_number_of_words);
)
