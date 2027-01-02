// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/files.c: the file commands' arguments, run from typed lines the way
// the shell runs them (words_split(), then shell.c's dispatch), over the file layer's backend in
// memory (src/fs/fs_mem.c). And the command tables' rule (shell_tables_check(),
// src/shell/cmdcheck.c) over files_commands and over tables made to break it. ls's listing, and
// when a file that tee, `>` or cp is writing gets synced (#218), with the real src/shell/pipe.c
// for the redirect. And files_install_part() (fetch's and gunzip's .part put in place by one
// rename), with the rename refused or failing, and cp over a file that is there, stopped, failing
// and (over ext4) cut by the power anywhere.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/config.h"
#include "core/settings.h"
#include "files/files.h"
#include "files/holds.h"
#include "files/ls.h"
#include "files/modes.h"
#include "files/rm.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#ifdef SOS_EXT4_TWIN_TEST
#include "fs_mem_ext4.h"
#endif
#include "script/script_host.h"
#include "shell/complete.h"
#include "shell/fileform.h"
#include "make/make.h"
#include "shell/script.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "longtree.h"
#include "test.h"
#include "time/tzshow.h"

// --- the card: the file layer's backend in memory (src/fs/fs_mem.c) ----------------------------

// The card's clock (fs_mem_set_time()) dates what is made and what is written out: T_NOW.
#define T_OLD 1795801320        // 2026-11-27 17:42 UTC, a file already on the card
#define T_NOW 1795856700        // 2026-11-28 09:05 UTC, written out by sync or close

// What differs between the two cards this runs on: the _ext4 twin's root (#1268) holds
// lost+found, made by the format, and ls lists it. The card in memory starts empty.
#ifdef SOS_EXT4_TWIN_TEST
#define LOST_FOUND(without, with) with
#else
#define LOST_FOUND(without, with) without
#endif

// The syncs the layer asked for (fs_mem_watch()): the file, its length then, the clock then.
#define SYNCS_MAX 16
typedef struct {
    fs_id_t id;
    uint64_t len;
    uint64_t at;
} sync_t;
static sync_t syncs[SYNCS_MAX];
static int nsyncs;

// The clock moves `tick` on each reading (cp's steps end on it), and the test moves it on.
static uint64_t now, tick = 1000;

uint64_t time_us_64(void) {
    return now += tick;
}

static void watch_syncs(fs_mem_op_t op, fs_id_t id, uint64_t size) {
    if (op == FS_MEM_SYNC && nsyncs < SYNCS_MAX)
        syncs[nsyncs++] = (sync_t){id, size, now};
}

// Every sync from the next one fails as the card's I/O does (FS_IO), or none does.
static void syncs_fail(bool fail) {
    if (fail)
        fs_mem_fail_from(FS_MEM_SYNC, 1, FS_IO);
    else
        fs_mem_fail(FS_MEM_SYNC, 0, FS_OK);
}

// A file already on the card (dated T_OLD), or with `dir` a directory.
static void card_add(const char *path, bool dir, const char *data) {
    fs_mem_set_time(T_OLD);
    if (dir)
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    else
        CHECK_EQ(fs_mem_put(path, data ? data : "", data ? strlen(data) : 0), FS_OK);
    fs_mem_set_time(T_NOW);
}

static bool card_has(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

static bool card_dir(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK && st.kind == FS_KIND_DIR;
}

// The file's contents as a string (NULL if there is no such file), until the next call.
static const char *card_data(const char *path) {
    static char buf[4096];
    size_t n = 0;
    if (fs_mem_get(path, buf, sizeof(buf) - 1, &n) != FS_OK)
        return NULL;
    buf[n < sizeof(buf) - 1 ? n : sizeof(buf) - 1] = '\0';
    return buf;
}

// The size the file's directory entry has (what ls shows), 0 if there is no such file.
static uint64_t card_entry_len(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK ? st.size : 0;
}

// The file's identity (fs_file_id()), {0} if it can't be opened.
static fs_id_t card_id(const char *path) {
    fs_file_t f;
    fs_id_t id = {0, 0};
    if (fs_open(&f, &FS_SYSTEM, path, FS_O_READ) == FS_OK) {
        CHECK_EQ(fs_file_id(&f, &id), FS_OK);
        fs_close(&f);
    }
    return id;
}

// The card is pulled and put back after the step that made the read numbered swap_at_read since
// setup(): between two passes of the main loop, where the firmware mounts a card
// (shell_run_job() below).
static unsigned swap_at_read;
static bool swapped;

static unsigned mounts;
bool sdcard_mount(shell_t *sh) {
    (void)sh;
    mounts++;
    return true;
}

static bool card_in = true;         // false: the card dropped (no mount since)
bool sdcard_mounted(void) {
    return card_in;
}

// The card dropped: unmounted, as the board's fs_unmount() leaves it (fs_card_id() 0).
static void card_drop(void) {
    card_in = false;
    fs_unmount();
}

// --- a shell: its output, and jobs run to the end at once ---------------------------------------

static char out[4096];
static size_t out_len;

static void term_out(shell_t *s, const char *buf, size_t len);

static bool producing;          // run() is running a line's command into its stages

static longtree_room_t room;    // a slow client's room, when a test sets room.tight (longtree.h)

// As shell_core.c: the line's command writes into its pipeline.
void shell_write(shell_t *s, const char *buf, size_t len) {
    longtree_room_wrote(&room, len);
    if (producing && s->job.pipe.first)
        pipe_write(&s->job.pipe, buf, len);
    else
        term_out(s, buf, len);
}

// Messages: straight to the terminal, never into the line's stages, as shell_core.c does them;
// counted, with the command's failures.
static int messages, failed_calls;
static bool failed_cut;                     // the last one: before its output's end

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    longtree_room_wrote(&room, len);
    term_out(s, buf, len);
    messages++;
}

void shell_eprintf(shell_t *s, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_ewrite(s, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

void shell_job_failed(shell_t *s) {
    failed_calls++;
    failed_cut = !s->job.whole;
}

// As shell_core.c: a file form's marks go to the line's stages.
void shell_file_mark(shell_t *s, const char *name, bool many) {
    if (producing && s->job.pipe.first)
        pipe_file(&s->job.pipe, name, many);
}

bool shell_file_skip(shell_t *s) {
    return producing && s->job.pipe.file_skip;
}

#define SHELL_PIPE_STUB_OWN_MESSAGES
#define SHELL_PIPE_STUB_OWN_FILE_MARKS
#define SHELL_PIPE_STUB_OWN_PIPED
// ls asks where its output goes: a terminal this wide (0: none), or the line's stages.
static unsigned term_width;
bool shell_has_terminal(shell_t *s) {
    (void)s;
    return term_width != 0;
}

unsigned shell_width(shell_t *s) {
    (void)s;
    return term_width ? term_width : 80;
}

bool shell_errors_kept(shell_t *s) { (void)s; return false; }
bool shell_output_piped(const shell_t *s) {
    return producing && s->job.pipe.first;
}

int64_t ls_now(void) {
    return T_NOW;
}

#define SHELL_PIPE_STUB_OWN_INPUT
#include "shell_pipe_stub.h"

// The heap as core/heaptag.c reads it (weak there): no limit unless a test sets one.
static size_t files_free = SIZE_MAX;
size_t heap_free(void) {
    return files_free;
}

static void term_out(shell_t *s, const char *buf, size_t len) {
    (void)s;
    if (out_len + len >= sizeof(out))
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}

// pipe.c looks a stage up as a script by its name: this build has none.
byname_kind_t shell_byname(shell_t *sh, const char *word, int nwords, char *path, size_t psize,
                           script_opts_t *opts, char *msg, size_t msize) {
    (void)sh, (void)word, (void)nwords, (void)path, (void)psize, (void)opts, (void)msg, (void)msize;
    return BYNAME_NOT;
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

// progline.c's, linked for progline_human(): nothing is drawn.
void shell_term_ctl(shell_t *s, const char *seq) { (void)s; (void)seq; }

int shell_write_space(shell_t *sh) {
    (void)sh;
    return 1024;
}

// A job asks for its room here (stub_shell_waits.c's is weak): by the rule above, and by the
// slow client's.
bool shell_job_room(shell_t *s, int need) {
    return longtree_room_ask(&room, need, shell_write_space(s));
}

// rm -r's one line per run (rm.c); the tree itself is test_rm's, on this card and over ext4.
static char logged[512];
static char logged_all[2048];           // every line, each ended by a newline

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
    strncat(logged_all, logged, sizeof(logged_all) - strlen(logged_all) - 2);
    strncat(logged_all, "\n", sizeof(logged_all) - strlen(logged_all) - 1);
}

static int job_steps;           // the steps the last job took
static int hurries;             // its steps that asked for no sleep (#1079)

void shell_job_ready(shell_t *s) {
    (void)s;
    hurries++;
}

static int cancel_after;        // Ctrl-C comes after this many steps (0: never)
static void (*between)(int);    // another session's turn, between two passes of the main loop

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    job_steps = 1;
    hurries = 0;
    for (int steps = 1; step(sh, arg, false); steps++, job_steps++) {
        if (steps == cancel_after) {
            CHECK(!step(sh, arg, true));
            return;
        }
        if (steps >= 100000) {      // a job that never ends: one failure, not a loop forever
            CHECK(!"the job never ended");
            return;
        }
        if (between)
            between(steps);
        if (swap_at_read && !swapped && fs_mem_calls(FS_MEM_READ) >= swap_at_read) {
            swapped = true;         // a card pulled and put back between steps
            fs_mem_card_change(true);
        }
    }
}

static const shell_io_t io_console = {.name = "console", .console = true};
static const shell_io_t io_ssh_files = {.name = "ssh", .console = false};
static shell_t sh;

// rm -r's check of other shells' working directories (rm.c): this one alone.
shell_t *shell_nth(unsigned i) {
    return i == 0 ? &sh : NULL;
}

// ... and of running scripts' (script.c): none here.
const char *script_cwd_nth(unsigned i, const shell_t **s) {
    (void)i;
    (void)s;
    return NULL;
}

// ... nor a make's (make/make.c).
const char *make_cwd_nth(unsigned i, const shell_t **s) {
    (void)i;
    (void)s;
    return NULL;
}

// ... nor a Lua script's (script_host.c).
const char *script_host_cwd(unsigned i, const shell_t **s) {
    (void)i;
    *s = NULL;
    return NULL;
}

static void out_clear(void) {
    out_len = 0;
    out[0] = '\0';
}

// The stages of `rest` (`> /f`, `| tee /f`) as shell_core.c opens them for a line, to be fed with
// pipe_write() as a long command's output would be, and ended with pipe_end().
static bool open_stages(const char *rest) {
    static char buf[SHELL_LINE_MAX + 1];
    words_t w;
    snprintf(buf, sizeof(buf), "%s", rest);
    out_clear();
    CHECK(words_split(buf, &w) == NULL);
    if (!pipe_open(&sh, &sh.job.pipe, &w, 0))
        return false;
    sh.job.pipe.out = term_out;
    return true;
}

// The line as the shell runs it: split into words, the stages after the command opened, then
// shell.c's shell_execute() over files_commands (runv gets the words, run their join), and the
// stages ended (the jobs here run to the end at once). Stages opened with open_stages() stay as
// they are: what the line's command prints goes to the terminal.
// `echo` is shell.c's (built with or without a card): the same one-liner here, so the lines below
// can write files with a redirect.
static void echo_here(shell_t *s, char *args) {
    shell_printf(s, "%s\n", args ? args : "");
}
static const shell_cmd_t echo_commands[] = {{"echo", echo_here, NULL, NULL, 0}, {0}};
static const shell_cmd_t *const tables_run[] = {files_commands, ls_commands, rm_commands, modes_commands,
                                                 echo_commands, NULL};

static const shell_cmd_t *find_cmd(const char *name) {
    for (const shell_cmd_t *const *t = tables_run; *t; t++)
        for (const shell_cmd_t *c = *t; c->name; c++)
            if (!strcmp(name, c->name))
                return c;
    return NULL;
}

static bool redirect_first;             // the file of a `>` is opened before the command starts, as the shell does it

static void run(const char *line) {
    char buf[SHELL_LINE_MAX + 1];
    words_t w;
    snprintf(buf, sizeof(buf), "%s", line);
    out_clear();
    sh.lines++;                         // as run_line() does: the record of a root shell's changes
    snprintf(sh.job.pipe.name, sizeof(sh.job.pipe.name), "%s", line);   // is once per line
    CHECK(words_split(buf, &w) == NULL);
    int argc = 0;
    while (argc < w.n && w.v[argc])
        argc++;
    fileform_rewrite(&w, &argc);    // `grep x <file>...`: cat-files, as the shell runs it
    bool staged = argc < w.n;
    if (staged) {
        if (!pipe_open(&sh, &sh.job.pipe, &w, argc))
            return;
        sh.job.pipe.out = term_out;
        if (redirect_first && !pipe_redirect_open(&sh.job.pipe))
            return;
    }
    const shell_cmd_t *c = find_cmd(w.v[0]);
    if (!c) {
        CHECK(!"no such command");
        return;
    }
    producing = staged;
    if (c->runv)
        c->runv(&sh, argc, w.v);
    else
        c->run(&sh, words_join(argc, w.v));
    producing = false;
    if (staged)
        pipe_end(&sh.job.pipe);
}

static void setup(void) {
    fs_mem_reset();
    fs_mem_watch(watch_syncs);
    fs_init(&fs_mem_backend);
    nsyncs = 0;
    tick = 1000;
    card_in = true;
    swap_at_read = 0;
    swapped = false;
    term_width = 0;
    cancel_after = 0;
    files_free = SIZE_MAX;
    room = (longtree_room_t){0};
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    strcpy(sh.cwd, "/");
    card_add("/my file", false, "hello\n");
    card_add("/plain", false, "plain\n");
}

#define CHECK_OUT(expected) do {                                                            \
        CHECK(!strcmp(out, (expected)));                                                    \
        if (strcmp(out, (expected)))                                                        \
            fprintf(stderr, "  output: \"%s\"\n  wanted: \"%s\"\n", out, (expected));       \
    } while (0)

// --- the tables' rule ----------------------------------------------------------------------------

static void t_run(shell_t *s, char *args) { (void)s; (void)args; }
static void t_runv(shell_t *s, int argc, char **argv) { (void)s; (void)argc; (void)argv; }

TEST(files_commands_follow_the_table_rule) {
    CHECK(shell_tables_check(tables_run) == NULL);
    // The path commands of files.c and rm.c, by name (docs/design/shell-quoting.md §4): each
    // takes words.
    static const char *const paths[] = {"ls", "cd", "cat", "cp", "mv", "rm", "mkdir", "chmod",
                                        "chown", "rmdir"};
    int found = 0;
    for (const shell_cmd_t *const *t = tables_run; *t; t++) {
        for (const shell_cmd_t *c = *t; c->name; c++) {
            bool path = false;
            for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++)
                path |= !strcmp(c->name, paths[i]);
            CHECK_EQ(!!(c->flags & SHELL_PATH), path);
            CHECK(!path || c->runv);
            found += path;
        }
    }
    CHECK_EQ(found, 10);
}

TEST(table_check_finds_the_entry_that_breaks_the_rule) {
    static const shell_cmd_t good[] = {
        {"a", t_run, NULL, NULL, 0}, {"b", NULL, t_runv, NULL, SHELL_PATH}, {0}};
    static const shell_cmd_t both[] = {
        {"ok", t_run, NULL, NULL, 0}, {"both", t_run, t_runv, NULL, 0}, {0}};
    static const shell_cmd_t none[] = {{"none", NULL, NULL, NULL, 0}, {0}};
    static const shell_cmd_t flat_path[] = {
        {"flat", t_run, NULL, NULL, SHELL_PATH | SHELL_DIR}, {0}};
    const shell_cmd_t *const t_good[] = {good, files_commands, NULL};
    const shell_cmd_t *const t_both[] = {good, both, NULL};
    const shell_cmd_t *const t_none[] = {none, good, NULL};
    const shell_cmd_t *const t_flat[] = {good, flat_path, NULL};
    static const shell_cmd_t lone_dest[] = {
        {"cp", NULL, t_runv, NULL, SHELL_PATH | SHELL_GLOB | SHELL_GLOB_DEST},
        {"dest", NULL, t_runv, NULL, SHELL_PATH | SHELL_GLOB_DEST}, {0}};
    const shell_cmd_t *const t_empty[] = {NULL};
    const shell_cmd_t *const t_dest[] = {good, lone_dest, NULL};
    CHECK(shell_tables_check(t_dest) == &lone_dest[1]);   // a destination with no SHELL_GLOB
    CHECK(shell_tables_check(t_good) == NULL);
    CHECK(shell_tables_check(t_both) == &both[1]);
    CHECK(shell_tables_check(t_none) == &none[0]);
    CHECK(shell_tables_check(t_flat) == &flat_path[0]);
    CHECK(shell_tables_check(t_empty) == NULL);
}

// --- the commands' words -------------------------------------------------------------------------

TEST(cat_takes_a_quoted_or_escaped_name_with_a_space) {
    setup();
    run("cat 'my file'");
    CHECK_OUT("hello\n");
    run("cat my\\ file");
    CHECK_OUT("hello\n");
    run("cat \"/my file\"");
    CHECK_OUT("hello\n");
}

#define CAT_USAGE "usage: cat <file>..., or <command> | cat [-] [<file>...]\n"

// The names' copy refused: cat says so.
TEST(cat_short_of_memory_says_so) {
    setup();
    files_free = HEAP_RESERVE + 4;
    run("cat my file");
    CHECK_OUT("cat: out of memory\n");
    files_free = SIZE_MAX;
}

TEST(cat_takes_files) {
    setup();
    run("cat my file");             // two names, as in sh
    CHECK_OUT("cat: my: no such file\ncat: file: no such file\n");
    run("cat");
    CHECK_OUT(CAT_USAGE);
    run("cat ''");                  // an empty word names nothing
    CHECK_OUT(CAT_USAGE);
    run("cat /plain ''");
    CHECK_OUT(CAT_USAGE);
    run("cat nothing");
    CHECK_OUT("cat: nothing: no such file\n");
}

// #986: the files one after another; one that can't be opened is reported, the rest printed,
// and the command fails once.
TEST(cat_prints_several_files_and_goes_on_past_a_missing_one) {
    setup();
    run("cat /plain '/my file' plain");
    CHECK_OUT("plain\nhello\nplain\n");
    failed_calls = 0;
    run("cat /plain nothing '/my file'");
    CHECK_OUT("plain\ncat: nothing: no such file\nhello\n");
    CHECK(failed_calls == 1 && !failed_cut);    // the others are written whole
    failed_calls = 0;
    run("cat /plain | wc");
    CHECK_OUT("1 1 6\n");
    CHECK(failed_calls == 0);
}

// A file of CAT_BIG bytes (two blocks and a part of one), no two of its 512-byte pieces the same.
#define CAT_BIG 10000
static char cat_big[CAT_BIG];

static void cat_big_add(const char *path) {
    for (size_t i = 0; i < CAT_BIG; i++)
        cat_big[i] = i % 50 == 49 ? '\n' : (char)('a' + (i / 50 + i) % 26);
    CHECK_EQ(fs_mem_put(path, cat_big, CAT_BIG), FS_OK);
}

static bool same_as_big(const char *path) {
    static char got[CAT_BIG + 1];
    size_t n = 0;
    return fs_mem_get(path, got, sizeof(got), &n) == FS_OK && n == CAT_BIG &&
           !memcmp(got, cat_big, CAT_BIG);
}

// #1411: the card is read a block at a time though the output takes 512 bytes at a time; with no
// room for the block, in small pieces. The bytes are the same.
TEST(cat_reads_a_block_at_a_time) {
    setup();
    cat_big_add("/big");
    unsigned before = fs_mem_calls(FS_MEM_READ);
    run("cat /big > /copy");
    CHECK_EQ(fs_mem_calls(FS_MEM_READ) - before, 4);        // three, and the end
    CHECK(same_as_big("/copy"));
    files_free = HEAP_RESERVE + 1000;                       // the names fit, the block doesn't
    failed_calls = 0;
    before = fs_mem_calls(FS_MEM_READ);
    run("cat /big > /small");
    files_free = SIZE_MAX;
    CHECK_EQ(fs_mem_calls(FS_MEM_READ) - before, 21);
    CHECK(same_as_big("/small"));
    CHECK_EQ(failed_calls, 0);
}

// What a block read leaves waiting: dropped by Ctrl-C and by a stage that has enough of the file,
// never shown as the next file's. A writer is kept out while the file is read (FS_BUSY), so it
// can't change under what waits.
TEST(cat_with_part_of_a_block_unwritten) {
    setup();
    cat_big_add("/big");
    tick = 20000;                       // a step opens the file, or writes one piece
    cancel_after = 4;
    run("cat /big");
    CHECK_EQ(out_len, 3 * 512);
    CHECK(!memcmp(out, cat_big, out_len));
    cancel_after = 0;
    run("head 1 /big /plain");
    char want[128];
    snprintf(want, sizeof(want), "==> /big <==\n%.50s\n==> /plain <==\nplain\n", cat_big);
    CHECK_OUT(want);
    // A read that fails: what was read before it is written, then why.
    failed_calls = 0;
    fs_mem_fail(FS_MEM_READ, 2, FS_IO);
    run("cat /big > /part");
    fs_mem_fail(FS_MEM_READ, 0, FS_OK);
    CHECK_EQ(card_entry_len("/part"), 4096);
    CHECK(strstr(out, "\ncat: the card failed a read") == out && failed_calls == 1 && failed_cut);
}

// #986: the filters' file forms over several files, through the real stages (pipe.c): GNU's
// markers, a missing file named for the filter, and head leaving the rest of a file unread.
TEST(file_forms_over_several_files) {
    setup();
    card_add("/log", false, "boot ok\nwifi up\nwifi down\n");
    run("grep wifi /log /plain /log");
    CHECK_OUT("/log:wifi up\n/log:wifi down\n/log:wifi up\n/log:wifi down\n");
    run("grep -n wifi /log");       // one file: no prefix, as for a pipe
    CHECK_OUT("2:wifi up\n3:wifi down\n");
    run("wc /log /plain");
    CHECK_OUT("3 6 26 /log\n1 1 6 /plain\n4 7 32 total\n");
    run("wc /log");
    CHECK_OUT("3 6 26 /log\n");
    run("head 1 /log /plain");
    CHECK_OUT("==> /log <==\nboot ok\n\n==> /plain <==\nplain\n");
    failed_calls = 0;
    run("wc /log nothing /plain");
    CHECK_OUT("3 6 26 /log\nwc: nothing: no such file\n1 1 6 /plain\n4 7 32 total\n");
    CHECK(failed_calls == 1);
    // head has its line from /big's first read: the rest of /big isn't read.
    card_add("/big", false, "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\n");
    fs_mem_read_max(4);
    unsigned reads_before = fs_mem_calls(FS_MEM_READ);
    run("head 1 /big /plain");
    CHECK_OUT("==> /big <==\none\n\n==> /plain <==\nplain\n");
    CHECK(fs_mem_calls(FS_MEM_READ) - reads_before <= 4);  // /big: 1 read; /plain: 2 and its end
    fs_mem_read_max(0);
    // None readable: the total still shows, as GNU wc's.
    failed_calls = 0;
    run("wc nothing nada");
    CHECK_OUT("wc: nothing: no such file\nwc: nada: no such file\n0 0 0 total\n");
    CHECK(failed_calls >= 1);       // a flag (shell_job_failed()): the command failed
}

// #986 review: names that can't be read take a step each, not a burst of messages in one (a
// glob's 256 names over a big directory's O(n) lookups); ls's files count as its entries.
TEST(missing_names_take_a_step_each) {
    setup();
    failed_calls = 0;
    run("cat n1 n2 n3 n4 n5 /plain");
    CHECK(job_steps >= 6);
    CHECK_EQ(hurries, 0);           // cat doesn't ask for no sleep (#1079: not opted in)
    CHECK(strstr(out, "cat: n5: no such file\nplain\n") != NULL && failed_calls >= 1);
    failed_calls = 0;
    char line[256] = "ls";
    for (int i = 0; i < 20; i++)
        strcat(line, " /plain");
    run(line);                      // 20 file lines: more than one step's 16 entries
    CHECK(job_steps >= 2 && failed_calls == 0);
    CHECK_EQ(hurries, job_steps - 1);   // #1079: no sleep after each step but the last
    failed_calls = 0;
    strcpy(line, "ls");             // missing ones are entries too
    for (int i = 0; i < 20; i++)
        strcat(line, " nx");
    run(line);
    CHECK(job_steps >= 2 && failed_calls >= 1);
}

TEST(cp_and_mv_take_two_words_with_spaces) {
    setup();
    run("cp \"my file\" 'copy of it'");
    CHECK(!strncmp(out, "copied 6 bytes", 14));
    CHECK(card_has("/copy of it"));
    CHECK(!strcmp(card_data("/copy of it"), "hello\n"));
    run("mv 'copy of it' moved\\ here");
    CHECK_OUT("");
    CHECK(!card_has("/copy of it"));
    CHECK(card_has("/moved here"));
    run("cp plain");
    CHECK_OUT("usage: cp [-r] <from> <to>, cp [-r] <from>... <dir>\n");
    run("cp plain ''");
    CHECK_OUT("usage: cp [-r] <from> <to>, cp [-r] <from>... <dir>\n");
    run("mv 'my file'");
    CHECK_OUT("usage: mv [-fn] <from> <to>, mv [-fn] <from>... <dir>\n");
    run("cp a b c");                // several sources: c must be a directory (#987)
    CHECK_OUT("cp: c: not a directory (several sources go into one)\n");
    run("mv a b c");
    CHECK_OUT("mv: c: not a directory (several sources go into one)\n");
}

// A path that ends in '/' (or in "." or "..") names a directory, as on Linux. Each row is what
// GNU cp, mv, mkdir, cat, ls, chmod and redirection (bash) did with the same files on a
// PC (coreutils, 2026-12-30): "refused" rows changed nothing there, and change nothing here.
static void slash_card(void) {
    setup();
    card_add("/notes", false, "new notes");
    card_add("/backup", false, "precious");
    card_add("/d", true, NULL);
    card_add("/d/f", false, "x");
}

static void slash_untouched(void) {
    CHECK(card_has("/notes") && !strcmp(card_data("/notes"), "new notes"));
    CHECK(card_has("/backup") && !strcmp(card_data("/backup"), "precious"));
    CHECK(card_has("/d/f"));
    CHECK(!card_has("/nodir") && !card_has("/new") && !card_has("/x"));
}

TEST(a_trailing_slash_means_a_directory) {
    static const struct { const char *line, *says; } refused[] = {
        // Linux: cannot stat 'backup/': Not a directory
        {"cp notes backup/", "cp: backup/: not a directory\n"},
        {"cp notes backup/.", "cp: backup/.: not a directory\n"},
        {"mv notes backup/", "mv: backup/: not a directory\n"},
        // cannot create regular file 'nodir/': Not a directory
        {"cp notes nodir/", "cp: nodir/: not a directory\n"},
        {"mv notes nodir/", "mv: nodir/: not a directory\n"},
        {"cp notes nodir/.", "cp: nodir/.: no such file\n"},
        {"cp notes/ x", "cp: notes/: not a directory\n"},
        {"mv notes/ x", "mv: notes/: not a directory\n"},
        {"mv notes/ d", "mv: notes/: not a directory\n"},
        {"cp notes notes/", "cp: notes/: not a directory\n"},
        {"mv d backup/", "mv: backup/: not a directory\n"},
        // cannot move 'd/.' to 'new': Device or resource busy
        {"mv d/. new", "mv: d/.: '.' and '..' can't be moved\n"},
        {"mv d/typo/.. new", "mv: d/typo/..: '.' and '..' can't be moved\n"},
        {"mv . x", "mv: .: '.' and '..' can't be moved\n"},
        // cat: notes/: Not a directory
        {"cat notes/", "cat: notes/: not a directory\n"},
        {"cat notes/.", "cat: notes/.: not a directory\n"},
        {"ls notes/", "ls: notes/: not a directory\n"},
        {"ls notes/.", "ls: notes/.: not a directory\n"},
        {"chmod 600 notes/", "chmod: notes/: not a directory\n"},
        // bash: backup/: Is a directory
        {"echo hi > backup/", "backup/: is a directory\n"},
        {"echo hi >> backup/", "backup/: is a directory\n"},
        {"echo hi > nodir/", "nodir/: is a directory\n"},
        {"echo hi | tee backup/", "backup/: is a directory\n"},
        // mkdir: cannot create directory 'new/.': No such file or directory
        {"mkdir new/.", "mkdir: new/.: no such file\n"},
        {"mkdir nodir/..", "mkdir: nodir/..: no such file\n"},
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        slash_card();
        run(refused[i].line);
        CHECK_OUT(refused[i].says);
        slash_untouched();
    }
}

TEST(a_trailing_slash_on_a_directory_is_taken) {
    slash_card();
    run("cp notes d/");
    CHECK(!strcmp(card_data("/d/notes"), "new notes"));
    run("cp backup d/.");
    CHECK(card_has("/d/backup"));
    run("mkdir new/");                  // Linux makes it
    CHECK(card_has("/new"));
    run("ls new/");
    CHECK_OUT("");
    run("mv d/ e/");                    // a directory may be moved to a new name with a '/'
    CHECK(card_has("/e/f") && !card_has("/d"));
    run("mv e new/");
    CHECK(card_has("/new/e/f"));
    run("mv notes new/.");
    CHECK(card_has("/new/notes"));
    run("cat new/e/f");
    CHECK_OUT("x");
}

// What cp says about its partial copy is what happened to it.
TEST(cp_says_whether_the_partial_copy_went) {
    setup();
    char data[201] = {0};
    memset(data, 'x', 200);
    card_add("/big", false, data);
    fs_mem_read_max(1);
    fs_mem_fail(FS_MEM_WRITE, 3, FS_IO);
    run("cp big copy");
    CHECK(strstr(out, "bytes; partial copy removed\n") != NULL);
    CHECK(!card_has("/copy.part") && !card_has("/copy"));
    fs_mem_fail(FS_MEM_WRITE, 3, FS_IO);
    fs_mem_fail(FS_MEM_REMOVE, 1, FS_ROFS);
    run("cp big copy");
    CHECK(strstr(out, "bytes; partial copy left in /copy.part: ") != NULL);
    CHECK(!strstr(out, "removed"));
    CHECK(card_has("/copy.part"));
    fs_mem_read_max(0);
}

// `mv` replaces a file, as GNU mv does. Each case is what coreutils 9.12 did with the same files on
// a PC (2026-12-30); where this differs, the comment says so.
static void mv_card(void) {
    setup();
    card_add("/a", false, "new");
    card_add("/b", false, "old");
    card_add("/d", true, NULL);
    card_add("/d/f", false, "x");
    card_add("/p", true, NULL);
}

static bool card_is(const char *path, const char *data) {
    const char *got = card_data(path);
    return got && !strcmp(got, data);
}

TEST(mv_replaces_a_file_unless_n) {
    static const struct { const char *line; bool replaced; } rows[] = {
        {"mv a b", true},
        {"mv -f a b", true},
        {"mv -- a b", true},
        {"mv -n a b", false},               // silent, and no failure
        {"mv -n -f a b", true},             // the last of -f and -n counts
        {"mv -f -n a b", false},
        {"mv -fn a b", false},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        mv_card();
        failed_calls = 0;
        run(rows[i].line);
        CHECK_OUT("");
        CHECK_EQ(failed_calls, 0);
        CHECK(card_is("/b", rows[i].replaced ? "new" : "old"));
        CHECK(card_has("/a") == !rows[i].replaced);
    }
    mv_card();
    run("mv -n a new");                     // a free name is taken with -n too
    CHECK(card_is("/new", "new") && !card_has("/a"));
    mv_card();
    failed_calls = 0;
    run("mv -n nosuch b");                  // a missing source is still an error
    CHECK(strstr(out, "mv: nosuch") != NULL && failed_calls == 1);
    run("mv -n a a");
    CHECK_OUT("");
    failed_calls = 0;
    run("mv -n d d");                       // a directory into itself is refused, -n or not
    CHECK(failed_calls == 1 && card_has("/d/f"));
    run("mv a a");                          // 'a' and 'a' are the same file
    CHECK_OUT("mv: a: source and destination are the same\n");
    CHECK(card_is("/a", "new"));
    failed_calls = 0;
    run("mv -x a b");
    CHECK(strstr(out, "usage: mv") != NULL && failed_calls == 1);
    CHECK(card_is("/a", "new") && card_is("/b", "old"));
}

TEST(mv_several_into_a_directory_replaces_the_names_there) {
    mv_card();
    card_add("/p/a", false, "there");
    run("mv a b p");
    CHECK_OUT("");
    CHECK(card_is("/p/a", "new") && card_is("/p/b", "old") && !card_has("/a"));
    mv_card();
    card_add("/p/a", false, "there");
    run("mv -n a b p");
    CHECK(card_is("/p/a", "there") && card_is("/a", "new") && card_is("/p/b", "old"));
    // cannot overwrite directory 'p/a' with non-directory: the rest still go.
    mv_card();
    card_add("/p/a", true, NULL);
    failed_calls = 0;
    run("mv a b p");
    CHECK_OUT("mv: a to /p/a: is a directory\n");
    CHECK(card_is("/a", "new") && card_is("/p/b", "old") && failed_calls == 1);
}

// Two sources of one name: the second would replace what the first put there, and that would be
// nowhere. GNU mv: "will not overwrite just-created". One that didn't move is in no one's way.
TEST(mv_several_of_one_name_keeps_both) {
    mv_card();
    card_add("/d/a", false, "second");
    failed_calls = 0;
    run("mv a d/a p");
    CHECK_OUT("mv: d/a: not moved over /p/a, moved there just now\n");
    CHECK(card_is("/p/a", "new") && card_is("/d/a", "second") && failed_calls == 1);
    mv_card();
    card_add("/d/a", false, "second");
    run("mv nosuch/a d/a p");
    CHECK(card_is("/p/a", "second") && !card_has("/d/a"));
    mv_card();
    card_add("/d/a", false, "second");
    run("mv -n a d/a p");
    CHECK(card_is("/p/a", "new") && card_is("/d/a", "second"));
}

TEST(mv_replaces_no_directory_and_no_file_by_one) {
    mv_card();
    failed_calls = 0;
    run("mv d b");                          // cannot overwrite non-directory with directory
    CHECK_OUT("mv: d to /b: not a directory\n");
    CHECK(card_is("/b", "old") && card_has("/d/f"));
    // p/d not empty: "Directory not empty". Empty: GNU mv replaces it, this one doesn't.
    for (int full = 0; full < 2; full++) {
        mv_card();
        card_add("/p/d", true, NULL);
        if (full)
            card_add("/p/d/g", false, "y");
        run("mv d p");
        CHECK_OUT("mv: d to /p/d: a directory is there, and mv replaces none\n");
        CHECK(card_has("/d/f") && card_dir("/p/d") && card_has("/p/d/g") == (full != 0));
        run("mv -n d p");
        CHECK_OUT("");
        CHECK(card_has("/d/f") && !card_has("/p/d/f"));
    }
}

TEST(mv_that_fails_leaves_both_files) {
    mv_card();
    fs_mem_fail(FS_MEM_RENAME, 1, FS_IO);
    failed_calls = 0;
    run("mv a b");
    CHECK(strstr(out, "mv: a to /b: ") != NULL && failed_calls == 1);
    CHECK(card_is("/a", "new") && card_is("/b", "old"));
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    // A file open to be written can't be replaced: "in use".
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/b", FS_O_WRITE), FS_OK);
    run("mv a b");
    CHECK_OUT("mv: a to /b: in use by another command\n");
    CHECK(card_is("/a", "new"));
    fs_close(&f);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/b", FS_O_READ), FS_OK);
    run("mv a b");                          // Linux replaces one being read; here it is in use
    CHECK_OUT("mv: a to /b: in use by another command\n");
    CHECK(card_is("/a", "new") && card_is("/b", "old"));
    fs_close(&f);
    run("mv a b");
    CHECK(card_is("/b", "new") && !card_has("/a"));
}

TEST(mv_replaces_by_the_directorys_permission) {
    mv_card();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/own"), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/own", 1000, 1000), FS_OK);
    card_add("/own/a", false, "new");
    card_add("/own/b", false, "old");
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/own/a", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/own/b", 0400), FS_OK);     // root's, and nobody writes it
    sh.login_uid = 1000;
    run("mv /own/a /own/b");
    CHECK_OUT("");
    CHECK(card_is("/own/b", "new"));
    // A directory of another's: "Permission denied".
    failed_calls = 0;
    run("mv /own/b /p/b");
    CHECK(strstr(out, "permission denied") != NULL && failed_calls == 1);
    // A sticky directory: another's file there is not replaced.
    sh.login_uid = SHELL_UID_ROOT;
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/shared"), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/shared", 01777), FS_OK);
    card_add("/shared/theirs", false, "theirs");
    sh.login_uid = 1000;
    failed_calls = 0;
    run("mv /own/b /shared/theirs");
    CHECK(strstr(out, "permission denied") != NULL && failed_calls == 1);
    CHECK(card_is("/own/b", "new") && card_is("/shared/theirs", "theirs"));
    sh.login_uid = SHELL_UID_ROOT;
}

// "nosuch/../x" and "file/../x" are errors, as on Linux, though path_resolve() takes ".." off as
// text (asdir.h). Nothing is replaced, made or removed by such a path.
TEST(a_dotdot_after_what_is_no_directory_is_refused) {
    static const struct { const char *line, *said; } rows[] = {
        {"mv a nodir/../b", "mv: nodir/../b: no such file\n"},
        {"mv a a/../b", "mv: a/../b: not a directory\n"},
        {"mv nodir/../a new", "mv: nodir/../a: no such file\n"},
        {"cp a nodir/../b", "cp: nodir/../b: no such file\n"},
        {"cp nodir/../a a", "cp: nodir/../a: no such file\n"},
        {"mv a b nodir/../p", "mv: nodir/../p: no such file\n"},
        {"cp nodir/../a new", "cp: nodir/../a: no such file\n"},
        {"cat d/nodir/../../a", "cat: d/nodir/../../a: no such file\n"},
        {"mkdir nodir/../new", "mkdir: nodir/../new: no such file\n"},
        {"cd nodir/..", "cd: nodir/..: no such file\n"},
    };
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        mv_card();
        failed_calls = 0;
        run(rows[i].line);
        CHECK_OUT(rows[i].said);
        CHECK_EQ(failed_calls, 1);
        CHECK(card_is("/a", "new") && card_is("/b", "old") && !card_has("/new"));
    }
    // What is there is passed through: from the root, from below and by way of the parent.
    mv_card();
    run("mv d/../a p/../b");
    CHECK_OUT("");
    CHECK(card_is("/b", "new") && !card_has("/a"));
    run("cd d");
    run("mv ../b ../d/../c");
    CHECK_OUT("");
    CHECK(card_is("/c", "new"));
    // A directory the user may not pass through.
    mv_card();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/p", 0700), FS_OK);
    sh.login_uid = 1000;
    run("cat p/../a");
    CHECK(strstr(out, "cat: p/../a: permission denied") != NULL);
    failed_calls = 0;
    run("mkdir -p p/../never p/..");
    CHECK_OUT("mkdir: p/../never: permission denied\nmkdir: p/..: permission denied\n");
    CHECK(!card_has("/never") && failed_calls == 2);
    sh.login_uid = SHELL_UID_ROOT;
}

TEST(mv_by_root_or_the_owner_replaces_a_file_another_only_reads) {
    for (int owner = 0; owner < 2; owner++) {
        mv_card();
        if (owner) {
            CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/", 1000, 1000), FS_OK);
            CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/a", 1000, 1000), FS_OK);
            CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/b", 1000, 1000), FS_OK);
            sh.login_uid = 1000;
        }
        fs_cred_t other = FS_USER;
        fs_file_t f;
        CHECK_EQ(fs_open(&f, &other, "/b", FS_O_READ), FS_OK);
        failed_calls = 0;
        run("mv a b");
        CHECK_OUT("");
        CHECK(card_is("/b", "new") && !card_has("/a") && failed_calls == 0);
        char got[8];
        size_t n = 0;
        CHECK(fs_read(&f, got, sizeof(got), &n) != FS_OK);     // the reader's handle is revoked
        fs_close(&f);
        sh.login_uid = SHELL_UID_ROOT;
    }
}

// On a full card mv replaces the file or leaves both as they were.
TEST(mv_on_a_full_card_leaves_whole_files) {
    mv_card();
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/fill", FS_O_WRITE | FS_O_CREATE), FS_OK);
    static const char block[4096] = {1};
    size_t n;
    while (fs_write(&f, block, sizeof(block), &n) == FS_OK) {}
    while (fs_write(&f, block, 1, &n) == FS_OK) {}
    fs_close(&f);
    failed_calls = 0;
    run("mv a b");
    if (failed_calls) {
        CHECK(strstr(out, "mv: a to /b: ") != NULL);
        CHECK(card_is("/a", "new") && card_is("/b", "old"));
    } else {
        CHECK(card_is("/b", "new") && !card_has("/a"));
    }
}

TEST(cp_into_a_directory_with_a_space) {
    setup();
    card_add("/new dir", true, NULL);
    run("cp plain 'new dir'");
    CHECK(card_has("/new dir/plain"));
    run("mv 'my file' 'new dir'");
    CHECK(card_has("/new dir/my file"));
}

// A user's shell starts in their home, and `cd` alone goes there (permissions.md §5): a home that
// is theirs, else "/"; root's is /root. On a card that isn't adopted the user reaches no path, so "/".
TEST(cd_alone_goes_home) {
    setup();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home"), FS_OK);
    CHECK_EQ(fs_mkdir_flags(&FS_SYSTEM, "/home/alice", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/alice", 1000, 1000), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/home/bob"), FS_OK);           // left to root: not bob's
    char home[64];
    files_home_dir(1000, "alice", home, sizeof(home));
    CHECK(!strcmp(home, "/home/alice"));
    files_home_dir(1001, "bob", home, sizeof(home));
    CHECK(!strcmp(home, "/"));
    files_home_dir(1002, "carol", home, sizeof(home));            // none yet
    CHECK(!strcmp(home, "/"));
    files_home_dir(SHELL_UID_ROOT, "root", home, sizeof(home));   // none yet
    CHECK(!strcmp(home, "/"));
    CHECK_EQ(fs_mkdir_flags(&FS_SYSTEM, "/root", FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/root", 1000, 1000), FS_OK);     // not root's
    files_home_dir(SHELL_UID_ROOT, "root", home, sizeof(home));
    CHECK(!strcmp(home, "/"));
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/root", 0, 0), FS_OK);
    files_home_dir(SHELL_UID_ROOT, "root", home, sizeof(home));
    CHECK(!strcmp(home, "/root"));
    sh.login_uid = 1000;
    strcpy(sh.login_user, "alice");
    run("cd /home");
    run("cd");
    CHECK_OUT("");
    CHECK(!strcmp(sh.cwd, "/home/alice"));
    // What a ~ on the shell's line means (#1771)
    CHECK(!shell_home(&sh, 1000, "alice", false, home, sizeof(home)) && !strcmp(home, "/home/alice"));
    const char *no = shell_home(&sh, 1001, "bob", false, home, sizeof(home));
    CHECK(no && !strcmp(no, "~: you have no home directory"));
    fs_set_card_owners(FS_OWNERS_NONE);                             // not adopted: "/"
    files_home_dir(1000, "alice", home, sizeof(home));
    CHECK(!strcmp(home, "/"));
    files_home_dir(SHELL_UID_ROOT, "root", home, sizeof(home));
    CHECK(!strcmp(home, "/"));
    fs_set_card_owners(FS_OWNERS_OURS);
    sh.login_uid = SHELL_UID_ROOT;
    strcpy(sh.login_user, "root");
    run("cd");
    CHECK(!strcmp(sh.cwd, "/root"));
}

TEST(cd_takes_one_word) {
    setup();
    run("mkdir 'new dir'");
    CHECK_OUT("");
    CHECK(card_dir("/new dir"));
    run("cd 'new dir'");
    CHECK_OUT("");
    CHECK(!strcmp(sh.cwd, "/new dir"));
    run("cd");                      // no word: home, and there is no /root here
    CHECK(!strcmp(sh.cwd, "/"));
    run("cd new dir");
    CHECK_OUT("usage: cd [dir]\n");
    CHECK(!strcmp(sh.cwd, "/"));
    run("rm 'my file'");
    CHECK_OUT("");
    CHECK(!card_has("/my file"));
    run("rm");
    CHECK_OUT("usage: rm [-rfv] <path>...\n");
    run("mkdir");
    CHECK_OUT("usage: mkdir [-p] <dir>...\n");
    run("mkdir a ''");
    CHECK_OUT("usage: mkdir [-p] <dir>...\n");
    CHECK(!card_has("/a"));
}

// #987: several directories, a job; one that fails is reported and the rest are still made.
TEST(mkdir_makes_each_directory) {
    setup();
    failed_calls = 0;
    run("mkdir a 'b c' d e f g");
    CHECK_OUT("");
    CHECK_EQ(failed_calls, 0);
    const char *made[] = {"/a", "/b c", "/d", "/e", "/f", "/g"};
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); i++)
        CHECK(card_dir(made[i]));
    CHECK(job_steps >= 2);                      // MKDIR_STEP a step
    run("mkdir h a i");                         // a is there: said, then i still made
    CHECK(strstr(out, "mkdir: a: ") != NULL);
    CHECK(card_has("/h") && card_has("/i"));
    CHECK_EQ(failed_calls, 1);
    failed_calls = 0;
    sh.io = &io_ssh_files;
    sh.login_uid = 1000;
    card_add("/sys", true, NULL);               // root's 0755
    run("mkdir j /sys/x k");                    // a root's directory among them, from SSH
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    CHECK(strstr(out, "mkdir: /sys/x: permission denied\n") != NULL);
    CHECK(card_has("/j") && card_has("/k") && !card_has("/sys/x"));
    CHECK_EQ(failed_calls, 1);
    failed_calls = 0;
    sh.io = &io_ssh_files;                      // root over SSH: the same line makes /sys/x too
    run("mkdir l /sys/x m");
    sh.io = &io_console;
    CHECK(card_has("/l") && card_has("/m") && card_dir("/sys/x"));
    CHECK_EQ(failed_calls, 0);
}

// The record of a root shell's changes to a protected path (users.md §8.4), as SFTP's are: one
// line per command line, the first path, then once "more" if the line touches others; a
// redirect too; nothing for an ordinary user (refused), a path that is not protected, or a read.
static int record_lines(void) {
    int n = 0;
    for (const char *p = logged_all; *p; p++)
        n += *p == '\n';
    return n;
}

TEST(a_root_shells_changes_to_protected_paths_are_recorded) {
    setup();
    card_add("/var", true, NULL);
    card_add("/var/conf", true, NULL);
    card_add("/sys", true, NULL);
    logged_all[0] = '\0';
    run("mkdir /sys/r1");                       // one path, one line
    CHECK_EQ(record_lines(), 1);
    CHECK(strstr(logged_all, "files: mkdir: changing /sys/r1, by root on the console\n") != NULL);
    logged_all[0] = '\0';
    run("mkdir /sys/r2 /sys/r3 /sys/r4");       // three: the first, and "more" once
    CHECK_EQ(record_lines(), 2);
    CHECK(strstr(logged_all, "files: mkdir: changing /sys/r2, by") != NULL);
    CHECK(strstr(logged_all, "files: mkdir: changing more protected paths in the same line "
                             "(/sys/r3), by") != NULL);
    logged_all[0] = '\0';
    run("echo hi > /var/conf/f");               // a redirect: its sink opens through the same check
    CHECK_EQ(record_lines(), 1);
    CHECK(strstr(logged_all, "files: echo: changing /var/conf/f, by root on the console\n") != NULL);
    run("echo hi >> /var/conf/f");              // the next line: recorded again
    CHECK_EQ(record_lines(), 2);
    run("echo hi | tee /var/conf/g");           // and a tee
    CHECK_EQ(record_lines(), 3);
    logged_all[0] = '\0';
    run("cp /var/conf/f /var/conf/h");          // the copy and its part file: one path, then "more"
    CHECK(strstr(logged_all, "files: cp: changing /var/conf/h") != NULL);
    CHECK(record_lines() <= 2);
    logged_all[0] = '\0';
    run("mv /var/conf/h /var/conf/h2");
    CHECK(strstr(logged_all, "files: mv: changing /var/conf/h, by") != NULL);
    CHECK(strstr(logged_all, "more protected paths") != NULL);
    logged_all[0] = '\0';
    run("rm /var/conf/h2 /var/conf/g");
    CHECK(strstr(logged_all, "files: rm: changing /var/conf/h2, by") != NULL);
    logged_all[0] = '\0';
    run("cat /var/conf/f");                     // a read
    run("mkdir /home1");                        // not protected
    run("echo hi > /home1/f");
    CHECK_EQ(record_lines(), 0);
}

TEST(the_record_of_a_root_shells_changes_names_the_session_and_leaves_others_out) {
    setup();
    card_add("/var", true, NULL);
    card_add("/var/conf", true, NULL);
    card_add("/sys", true, NULL);
    logged_all[0] = '\0';
    sh.io = &io_ssh_files;                      // root over SSH: recorded, with its own tail
    snprintf(sh.login_user, sizeof(sh.login_user), "root");
    run("mkdir /sys/s1");
    CHECK(strstr(logged_all, "files: mkdir: changing /sys/s1, by root\n") != NULL);
    CHECK(card_dir("/sys/s1"));
    logged_all[0] = '\0';
    sh.login_uid = 1000;                              // an ordinary user over SSH: refused, nothing logged
    snprintf(sh.login_user, sizeof(sh.login_user), "alice");
    run("mkdir /sys/s2");
    run("echo hi > /var/conf/s");
    run("rm /sys/s1");
    CHECK(!card_dir("/sys/s2") && card_dir("/sys/s1"));
    CHECK_EQ(record_lines(), 0);
    sh.io = &io_console;                        // and on the console's channel
    run("mkdir /sys/s3");
    CHECK_EQ(record_lines(), 0);
    files_note_change(&sh, "/sys/s5");          // asked directly: an ordinary user's shell records nothing
    CHECK_EQ(record_lines(), 0);
    sh.login_uid = SHELL_UID_NOBODY;                  // cron's runner: no user, nothing recorded
    sh.login_user[0] = '\0';
    run("mkdir /sys/s4");
    CHECK_EQ(record_lines(), 0);
    sh.login_uid = SHELL_UID_ROOT;
    snprintf(sh.login_user, sizeof(sh.login_user), "root");
    files_note_change(NULL, "/sys/x");          // Lua's writes have no shell: nothing
    CHECK_EQ(record_lines(), 0);
}

#define LS_USAGE "usage: ls [-aAlnhFdtSr1] [<path>...]\n"

TEST(ls_takes_paths) {
    setup();
    run("ls 'my file'");
    CHECK_OUT("my file\n");
    unsigned opendirs = fs_mem_calls(FS_MEM_OPENDIR);
    run("ls");
    CHECK_OUT(LOST_FOUND("", "lost+found\n") "my file\nplain\n");
    // One directory opened: the root, the only one that holds setup()'s two files.
    CHECK_EQ(fs_mem_calls(FS_MEM_OPENDIR) - opendirs, 1);
    run("ls a b");
    CHECK_OUT("ls: a: no such file\nls: b: no such file\n");
    run("ls /plain ''");
    CHECK_OUT(LS_USAGE);
    failed_calls = 0;
    run("ls -lx /");
    CHECK_OUT("ls: -x: unknown option\n" LS_USAGE);
    CHECK_EQ(failed_calls, 1);
}

static void dated(const char *path, const char *data, int64_t sec, uint32_t nsec) {
    fs_time_t t = {.sec = sec, .nsec = nsec};
    CHECK_EQ(fs_mem_put(path, data, strlen(data)), FS_OK);
    CHECK_EQ(fs_set_times(&FS_ROOT, path, t), FS_OK);
}

// What GNU ls 9.12 lists for the same files.
TEST(ls_sorts_by_time_and_size) {
    setup();
    card_add("/d", true, NULL);
    card_add("/e", true, NULL);
    dated("/d/a", "1", 1000, 500000000);
    dated("/d/b", "1", 1000, 700000000);
    dated("/d/big", "12345", 500, 0);
    fs_time_t t = {.sec = 2000};
    CHECK_EQ(fs_set_times(&FS_ROOT, "/d", t), FS_OK);
    t.sec = 3000;
    CHECK_EQ(fs_set_times(&FS_ROOT, "/e", t), FS_OK);
    static const struct { const char *line, *out; } S[] = {
        {"ls -t /d", "b\na\nbig\n"},      {"ls -S /d", "big\na\nb\n"},   {"ls -rt /d", "big\na\nb\n"},
        {"ls -rS /d", "b\na\nbig\n"},     {"ls -r /d", "big\nb\na\n"},   {"ls /d -r", "big\nb\na\n"},
        {"ls -tS /d", "big\na\nb\n"},     {"ls -St /d", "b\na\nbig\n"},
        {"ls -t /d /e", "/e:\n\n/d:\nb\na\nbig\n"}, {"ls -rt /d /e", "/d:\nbig\na\nb\n\n/e:\n"},
        {"ls -r /d /e", "/e:\n\n/d:\nbig\nb\na\n"}, {"ls -d /d /e /d/a", "/d\n/d/a\n/e\n"},
        {"ls -dt /d /e /d/a", "/e\n/d\n/d/a\n"},     {"ls -dr /d /e", "/e\n/d\n"},
        {"ls -dF /d /e", "/d/\n/e/\n"},  {"ls -d", ".\n"},  {"ls -d /d/", "/d/\n"},  {"ls -d /", "/\n"},
    };
    for (size_t i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        run(S[i].line);
        CHECK_OUT(S[i].out);
    }
    CHECK(fs_mkdir(&FS_SYSTEM, "/f") == FS_OK && fs_mkdir(&FS_SYSTEM, "/g") == FS_OK);
    // Each path keeps its own time while they are put in order
    t.sec = 1000;
    CHECK_EQ(fs_set_times(&FS_ROOT, "/f", t), FS_OK);
    t.sec = 2500;
    CHECK_EQ(fs_set_times(&FS_ROOT, "/g", t), FS_OK);
    run("ls -t /f /e /d /g");
    CHECK_OUT("/e:\n\n/g:\n\n/d:\nb\na\nbig\n\n/f:\n");
    run("ls -t / /d");                          // the root has a time too
    CHECK(strstr(out, "/d:\nb\na\nbig\n") != NULL && strstr(out, "/:\n") != NULL);
    run("ls -n /d/a");
    CHECK(strstr(out, " 0 ") != NULL && strstr(out, "root") == NULL && strstr(out, "/d/a\n") != NULL);
    failed_calls = 0;
    run("ls -d /plain/ nothing");
    CHECK_OUT("ls: /plain/: not a directory\nls: nothing: no such file\n");
    CHECK(failed_calls > 0);
}

// An option a command doesn't know is refused, wherever it stands, and nothing is done.
TEST(unknown_options_are_refused) {
    setup();
    static const struct { const char *line, *says; } S[] = {
        {"cat -n /plain", "cat: -n: unknown option\nusage: cat"},
        {"cat /plain -n", "cat: -n: unknown option\nusage: cat"},
        {"cp -p /plain /new", "cp: -p: unknown option\nusage: cp"},
        {"cp /plain /new -ra", "cp: -a: unknown option\nusage: cp"},
        {"mv -v /plain /new", "mv: -v: unknown option\nusage: mv"},
        {"mkdir -m /new", "mkdir: -m: unknown option\nusage: mkdir"},
        {"mkdir --parents /new", "mkdir: --parents: unknown option\nusage: mkdir"},
        {"rm -rx /plain", "rm: -x: unknown option\nusage: rm"},
        {"rm /plain --force", "rm: --force: unknown option\nusage: rm"},
    };
    for (size_t i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        failed_calls = 0;
        run(S[i].line);
        CHECK(!strncmp(out, S[i].says, strlen(S[i].says)) && failed_calls == 1);
        CHECK(sh.job.misused);
        CHECK(card_has("/plain") && !card_has("/new"));
    }
    sh.job.misused = false;
    run("cat nothing");                         // ran, and failed
    CHECK(!sh.job.misused);
    run("mkdir -- -p");
    CHECK(card_has("/-p"));
    run("cp -- /plain -n");
    CHECK(card_has("/-n"));
    run("cat -- -n");
    CHECK_OUT("plain\n");
    run("rm -- -p -n");
    CHECK(!card_has("/-p") && !card_has("/-n"));
}

TEST(mkdir_p_makes_what_is_missing) {
    setup();
    failed_calls = 0;
    run("mkdir -p /a/b/c /a/b /a/x");
    CHECK_OUT("");
    CHECK(card_has("/a/b/c") && card_has("/a/x") && !failed_calls);
    run("mkdir -p / . /a/b/c/ rel/one");
    CHECK_OUT("");
    CHECK(card_has("/rel/one") && !failed_calls);
    run("mkdir -p /plain/x /plain /z/y");
    CHECK_OUT("mkdir: /plain/x: not a directory\nmkdir: /plain: already exists\n");
    CHECK(card_has("/z/y") && failed_calls == 2);
    card_add("/longdir", true, NULL);           // one that fails part way: the next from its start
    card_add("/longdir/f", false, "x");
    run("mkdir -p /longdir/f/x /q1/r/s/t/u/v");
    CHECK(card_has("/q1/r/s/t/u/v"));
    run("mkdir -p /v/w/../x/./y/ /v/new/..");      // by the path as typed: /v/w and /v/new too
    CHECK_OUT("");
    CHECK(card_has("/v/w") && card_has("/v/x/y") && card_has("/v/new"));
    failed_calls = 0;
    run("mkdir -p /plain/../never /v/..");
    CHECK_OUT("mkdir: /plain/../never: not a directory\n");
    CHECK(!card_has("/never") && failed_calls == 1);
    run("ls -d /v/w/.. /v/none/..");
    CHECK_OUT("ls: /v/none/..: no such file\n/v/w/..\n");
    run("ls -t /v/none/.. /");                   // sorted by time, and the root looked at
    CHECK(!strncmp(out, "ls: /v/none/..: no such file\n", 29));
    run("mkdir /q/r");                          // without -p as before
    CHECK(strstr(out, "mkdir: /q/r: ") == out && !card_has("/q"));
    char deep[200] = "mkdir -p ";               // more parts than one step makes
    for (int i = 0; i < 40; i++)
        strcat(deep, "/k");
    run(deep);
    CHECK_OUT("");
    CHECK(card_has(deep + 9));
}

TEST(rm_f_says_nothing_of_what_is_missing) {
    setup();
    failed_calls = 0;
    run("rm -f nothing /plain/x /no/dir/x 'my file'");
    CHECK_OUT("");
    CHECK(!card_has("/my file") && !failed_calls);
    run("rm -f");
    CHECK_OUT("");
    CHECK(!failed_calls);
    card_add("/d", true, NULL);
    card_add("/d/x", false, "x");
    run("rm -f /d");                            // not empty: still said
    CHECK(strstr(out, "rm: /d: ") == out && failed_calls == 1 && card_has("/d/x"));
    run("rm -rf /d nothing");
    CHECK(!card_has("/d") && failed_calls == 1);
    run("rm -rf /");
    CHECK(out[0] && failed_calls == 2 && card_has("/plain"));
}

static const char *piped;                       // what comes in through a pipe, or NULL
static int piped_end;
bool shell_input_piped(const shell_t *s) { (void)s; return piped != NULL; }
int shell_read_in(shell_t *s, void *buf, size_t len) {
    (void)s;
    static bool wait;
    if ((wait = !wait))
        return 0;                               // every other time none yet
    size_t k = strlen(piped);
    if (!k)
        return piped_end;
    k = k < 4 && k < len ? k : 4 < len ? 4 : len;
    memcpy(buf, piped, k);
    piped += k;
    return (int)k;
}

// A line that adds to the file it reads would never end: the file is open to be written, so nothing reads it.
TEST(a_line_that_adds_to_the_file_it_reads_ends) {
    static const char *const lines[] = {"cat f >> f", "cat f | grep o >> f", "grep o f >> f", "head -n 100 f >> f"};
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        setup();
        card_add("/f", false, "one\ntwo\n");
        failed_calls = 0;
        redirect_first = true;
        run(lines[i]);
        redirect_first = false;
        CHECK(strstr(out, ": f: in use by another command\n"));
        CHECK(!strcmp(card_data("/f"), "one\ntwo\n"));
        CHECK_EQ(failed_calls, 1);
    }
}

TEST(cat_reads_a_pipe) {
    setup();
    piped_end = SHELL_IN_END;
    failed_calls = 0;
    card_in = false;                            // no card is needed for it
    mounts = 0;
    piped = "what comes in\n";
    run("cat");
    CHECK_OUT("what comes in\n");
    CHECK_EQ(mounts, 0);
    card_in = true;
    piped = "x\n";
    run("cat - /plain");
    CHECK_OUT("x\nplain\n");
    piped = "x\n";
    run("cat /plain - 'my file'");
    CHECK_OUT("plain\nx\nhello\n");
    piped = "unread";
    run("cat /plain");
    CHECK_OUT("plain\n");
    CHECK(!failed_calls && !strcmp(piped, "unread"));
    piped = "half";                             // the command before failed: so does cat
    piped_end = SHELL_IN_FAILED;
    run("cat");
    CHECK_OUT("half");
    CHECK_EQ(failed_calls, 1);
    piped = NULL;
    run("cat - /plain");
    CHECK_OUT("cat: -: nothing is piped in\nplain\n");
    CHECK_EQ(failed_calls, 2);
}

// #986, as GNU ls: the files first, together and as typed, then each directory's listing, in
// order, under `<path>:` when there are several paths; one that can't be listed is reported, the
// rest still listed.
TEST(ls_lists_several_paths) {
    setup();
    card_add("/d", true, NULL);
    card_add("/d/x", false, "xx\n");
    card_add("/e", true, NULL);
    failed_calls = 0;
    run("ls /plain /e nothing /d 'my file'");
    CHECK_OUT("ls: nothing: no such file\n"
              "/plain\nmy file\n"
              "\n/d:\nx\n"
              "\n/e:\n");
    CHECK_EQ(failed_calls, 1);
    run("ls /d nothing");                       // no blank line with nothing before it
    CHECK_OUT("ls: nothing: no such file\n/d:\nx\n");
    run("ls /e");
    CHECK_OUT("");
    run("ls / /d");
    CHECK_OUT("/:\nd\ne\n" LOST_FOUND("", "lost+found\n") "my file\nplain\n\n/d:\nx\n");
}

// Names that start with a dot are left out; -A lists them, -a "." and ".." too. -F marks kinds.
TEST(ls_hides_dot_names_and_marks_kinds) {
    setup();
    card_add("/d", true, NULL);
    card_add("/d/.keep", false, "");
    card_add("/d/run", false, "x");
    card_add("/d/sub", true, NULL);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/d/run", 0755), FS_OK);
    run("ls /d");
    CHECK_OUT("run\nsub\n");
    run("ls -A /d");
    CHECK_OUT(".keep\nrun\nsub\n");
    run("ls -a /d");
    CHECK_OUT(".\n..\n.keep\nrun\nsub\n");
    run("ls -aF -- /d");
    CHECK_OUT("./\n../\n.keep\nrun*\nsub/\n");
    run("ls /d/.keep");                         // named: shown
    CHECK_OUT("/d/.keep\n");
    strcpy(sh.cwd, "/d");
    run("ls");
    CHECK_OUT("run\nsub\n");
}

// On a terminal the names go down columns, as many as stay narrower than it.
TEST(ls_makes_columns_on_a_terminal) {
    setup();
    card_add("/d", true, NULL);
    static const char *const names[] = {"golf", "a", "charlie", "bravo", "echo", "delta", "fox"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        char path[32];
        snprintf(path, sizeof(path), "/d/%s", names[i]);
        card_add(path, false, "");
    }
    term_width = 80;
    run("ls /d");
    CHECK_OUT("a  bravo  charlie  delta  echo  fox  golf\n");
    term_width = 41;                            // the line's own width: not narrower
    run("ls /d");
    CHECK_OUT("a      charlie  echo  golf\n"
              "bravo  delta    fox\n");
    term_width = 20;
    run("ls /d");
    CHECK_OUT("a        echo\nbravo    fox\ncharlie  golf\ndelta\n");
    term_width = 5;                             // narrower than a name: one column
    run("ls /d");
    CHECK_OUT("a\nbravo\ncharlie\ndelta\necho\nfox\ngolf\n");
    term_width = 80;
    run("ls -1 /d/a /d/fox");
    CHECK_OUT("/d/a\n/d/fox\n");
    run("ls /d > /list");                       // not to the terminal: a name a line
    CHECK(!strcmp(card_data("/list"), "a\nbravo\ncharlie\ndelta\necho\nfox\ngolf\n"));
}

// Columns count what the terminal shows, not bytes: wide characters take two, marks none.
TEST(ls_columns_fit_utf8_names) {
    setup();
    card_add("/d", true, NULL);
    card_add("/d/a\xc3\xb1o", false, "");               // a, n with a tilde, o
    card_add("/d/b", false, "");
    card_add("/d/\xe6\xbc\xa2\xe5\xad\x97", false, ""); // two wide characters
    card_add("/d/\xe6\xbc\xa2", false, "");
    term_width = 12;
    run("ls /d");
    CHECK_OUT("a\xc3\xb1o  \xe6\xbc\xa2\n"
              "b    \xe6\xbc\xa2\xe5\xad\x97\n");
}

// 60 entries: every one listed once and in order, whatever the memory; short of it, in parts.
TEST(ls_sorts_a_directory_in_parts_when_memory_is_short) {
    setup();
    card_add("/d", true, NULL);
    for (int i = 0; i < 55; i++) {
        char path[80];
        snprintf(path, sizeof(path), "/d/%02d-a-name-long-enough-to-fill-a-block", i * 23 % 55);
        card_add(path, false, "");
    }
    static char want[4096];
    size_t n = 0;
    for (int i = 0; i < 55; i++)
        n += (size_t)snprintf(want + n, sizeof(want) - n,
                              "%02d-a-name-long-enough-to-fill-a-block\n", i);
    failed_calls = messages = 0;
    size_t held = heap_tag_used(HEAP_FILES);
    run("ls /d");
    CHECK_OUT(want);
    CHECK(messages == 0 && job_steps > 1);
    CHECK_EQ(heap_tag_used(HEAP_FILES), held);
    files_free = HEAP_RESERVE + 1024;           // no second block over the reserve
    run("ls /d");
    CHECK_EQ(messages, 1);                      // said once, for more than two parts
    CHECK(strstr(out, "listed in sorted parts\n") != NULL);
    unsigned lines = 0, back = 0;
    int last = -1;
    for (const char *l = strchr(out, '\n') + 1; *l; l = strchr(l, '\n') + 1, lines++) {
        int k = atoi(l);
        back += k < last;
        last = k;
    }
    CHECK_EQ(lines, 55);
    CHECK(back >= 1 && back < 10);
    for (int i = 0; i < 55; i++) {
        char name[8];
        snprintf(name, sizeof(name), "%02d-a", i);
        const char *at = strstr(out, name);
        CHECK(at && !strstr(at + 1, name));
    }
    CHECK_EQ(failed_calls, 0);
    CHECK_EQ(heap_tag_used(HEAP_FILES), held);
    files_free = SIZE_MAX;
}

static const char *madrid(void) { return "CET-1CEST,M3.5.0,M10.5.0/3"; }
static const char *kolkata(void) { return "<+0530>-5:30"; }

// The card keeps UTC; ls -l shows the saved zone, named (#672).
TEST(ls_shows_the_saved_zone) {
    setup();
    tzshow_source(madrid);
    run("ls -l /plain");
    CHECK_OUT("-rw-r--r-- root root 6 Nov 27 18:42 CET /plain\n");
    tzshow_source(kolkata);
    run("ls -l /plain");
    CHECK_OUT("-rw-r--r-- root root 6 Nov 27 23:12 +0530 /plain\n");
    tzshow_source(madrid);                      // summer and winter: the names still line up
    CHECK_EQ(fs_set_times(&FS_SYSTEM, "/plain", fs_time_s(T_NOW - 150 * 86400)), FS_OK);
    run("ls -l /plain 'my file'");
    CHECK_OUT("-rw-r--r-- root root 6 Jul  1 11:05 CEST /plain\n"
              "-rw-r--r-- root root 6 Nov 27 18:42 CET  my file\n");
    tzshow_source(NULL);
}

// Ctrl-C at any step, while it reads, sorts or prints: everything it held is given back.
TEST(ls_stopped_at_any_step_gives_everything_back) {
    setup();
    card_add("/d", true, NULL);
    for (int i = 0; i < 50; i++) {
        char path[80];
        snprintf(path, sizeof(path), "/d/%02d-a-name-long-enough-to-fill-a-block", i * 23 % 50);
        card_add(path, false, "");
    }
    size_t held = heap_tag_used(HEAP_FILES);
    run("ls -la /d /");
    int steps = job_steps;
    CHECK(steps > 6);
    for (cancel_after = 1; cancel_after < steps; cancel_after++) {
        run("ls -la /d /");
        CHECK_EQ(job_steps, cancel_after);
        CHECK_EQ(heap_tag_used(HEAP_FILES), held);
        CHECK_EQ(fs_mem_dirs_open(NULL), 0);
        CHECK_EQ(files_holders(), 0);
    }
    cancel_after = 0;
}

// A card error in the middle of a directory: what was read is listed, and the paths after it.
TEST(ls_lists_what_it_read_before_an_error) {
    setup();
    card_add("/d", true, NULL);
    card_add("/d/b", false, "");
    card_add("/d/a", false, "");
    card_add("/d/c", false, "");
    card_add("/e", true, NULL);
    card_add("/e/x\033y", false, "");           // a control character: shown as '?'
    size_t held = heap_tag_used(HEAP_FILES);
    failed_calls = 0;
    fs_mem_fail(FS_MEM_READDIR, 3, FS_IO);
    run("ls /d /e");
    fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
    CHECK(strstr(out, "/d:\nls: /d: ") == out);
    CHECK(strstr(out, "\n\n/e:\nx?y\n") != NULL);
    int names = 0;
    for (const char *n = "abc"; *n; n++) {
        char line[4] = {'\n', *n, '\n', 0};
        names += strstr(out, line) != NULL;
    }
    CHECK_EQ(names, 2);
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
    CHECK_EQ(heap_tag_used(HEAP_FILES), held);
    run("ls -a /");                             // the root's ".." is the root
    CHECK_OUT(".\n..\nd\ne\n" LOST_FOUND("", "lost+found\n") "my file\nplain\n");
}

// ls -lh: GNU's sizes, rounded up; the columns fit them. Without -l it changes nothing.
TEST(ls_h_shows_sizes_in_units) {
    setup();
    card_add("/big", false, "");
    static const struct { uint64_t size; const char *shown; } sizes[] = {
        {0, "0"}, {1023, "1023"}, {1024, "1.0K"}, {1025, "1.1K"}, {10137, "9.9K"},
        {10138, "10K"}, {10240, "10K"}, {10241, "11K"}, {1023 * 1024, "1023K"},
        {1023 * 1024 + 1, "1.0M"}, {1024 * 1024, "1.0M"}, {1024 * 1024 + 1, "1.1M"},
        {3221225472, "3.0G"},
    };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        CHECK_EQ(fs_mem_set_size("/big", sizes[i].size), FS_OK);
        char want[80];
        snprintf(want, sizeof(want), "-rw-r--r-- root root %s Nov 27 17:42 UTC big\n",
                 sizes[i].shown);
        run("ls -lh big");
        CHECK_OUT(want);
    }
    run("ls -hl big plain");
    CHECK_OUT("-rw-r--r-- root root 3.0G Nov 27 17:42 UTC big\n"
              "-rw-r--r-- root root    6 Nov 27 17:42 UTC plain\n");
    run("ls -h big");
    CHECK_OUT("big\n");
}

// As GNU ls: a date more than about six months ago, or to come, has its year, not its time.
TEST(ls_shows_the_year_of_an_old_or_future_date) {
    setup();
    static const struct { int64_t t; const char *shown; } dates[] = {
        {T_NOW, "Nov 28 09:05 UTC"}, {T_NOW + 1, "Nov 28  2026 UTC"},
        {T_NOW - 15778475, "May 29 18:10 UTC"}, {T_NOW - 15778476, "May 29  2026 UTC"},
        {0, "Jan  1  1970 UTC"},                // 0 is a date (decision of 2026-12-14)
    };
    for (size_t i = 0; i < sizeof(dates) / sizeof(dates[0]); i++) {
        CHECK_EQ(fs_set_times(&FS_SYSTEM, "/plain", fs_time_s(dates[i].t)), FS_OK);
        char want[80];
        snprintf(want, sizeof(want), "-rw-r--r-- root root 6 %s plain\n", dates[i].shown);
        run("ls -l plain");
        CHECK_OUT(want);
    }
}

// --- a file being written (#218) -----------------------------------------------------------------

// A file being written has its size now and the date it was made (the inode holds both).
TEST(ls_shows_a_file_being_written) {
    setup();
    fs_file_t f;
    size_t put;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/new", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_write(&f, "abc", 3, &put), FS_OK);
    run("ls -l new plain");
    CHECK_OUT("-rw-r--r-- root root 3 Nov 28 09:05 UTC new\n"
              "-rw-r--r-- root root 6 Nov 27 17:42 UTC plain\n");
    fs_close(&f);
}

// --- owners and modes (docs/design/permissions.md §3, §10) -------------------------------------

// The users table, for ls -l's names and chown's (modes.c): root, alice (1000), bob (1001).
const sos_config_t *settings(void) {
    return NULL;
}

const char *config_user_name(const sos_config_t *cfg, uint16_t uid) {
    (void)cfg;
    return uid == 0 ? "root" : uid == 1000 ? "alice" : uid == 1001 ? "bob" : NULL;
}

int config_user_find(const sos_config_t *cfg, const char *name) {
    (void)cfg;
    return !strcmp(name, "root") ? 0 : !strcmp(name, "alice") ? 1000 : !strcmp(name, "bob") ? 1001
                                                                                            : -1;
}

// And the groups (docs/design/groups.md §3): dev, gid 1002.
const char *config_group_name(const sos_config_t *cfg, uint16_t gid) {
    (void)cfg;
    return gid == 1002 ? "dev" : NULL;
}

int config_group_find(const sos_config_t *cfg, const char *name) {
    (void)cfg;
    return !strcmp(name, "dev") ? 1002 : -1;
}

// A user's groups, for a credential (files_user_groups() in modes.c): bob is in dev.
unsigned config_user_groups(const sos_config_t *cfg, uint16_t uid, uint16_t *gids) {
    (void)cfg;
    if (uid != 1001)
        return 0;
    gids[0] = 1002;
    return 1;
}

static fs_stat_t stat_at(const char *path) {
    fs_stat_t st = { 0 };
    CHECK_EQ(fs_stat(&FS_SYSTEM, path, &st), FS_OK);
    return st;
}

TEST(chmod_parses_octal_and_symbolic_modes) {
    static const char *const good[] = { "644", "0755", "7", "1777", "u+w", "go-r", "a=r", "+x",
                                        "-w", "u=rw,go=", "ug+rwX", "+t", "o-t", "u+x-w",
                                        "a=", "=r" };
    for (size_t i = 0; i < sizeof good / sizeof *good; i++) {
        CHECK(modes_check(good[i]) == NULL);
        if (modes_check(good[i]))
            fprintf(stderr, "  refused: %s\n", good[i]);
    }
    static const struct { const char *spec, *why; } bad[] = {
        { "4755", "set-uid and set-gid are not used" },
        { "2755", "set-uid and set-gid are not used" },
        { "u+s", "set-uid and set-gid are not used" },
        { "77777", "an octal mode is up to four digits of 0 to 7" },
        { "8", "an octal mode is up to four digits of 0 to 7" },
        { "u", "expected +, - or = in the mode" },
        { "", "expected +, - or = in the mode" },
        { "x+r", "expected +, - or = in the mode" },
        { "u+q", "a mode's letters are r, w, x, X and t" },
        { "u+w,", "a mode ends in ','" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        const char *why = modes_check(bad[i].spec);
        CHECK(why && !strcmp(why, bad[i].why));
        if (!why || strcmp(why, bad[i].why))
            fprintf(stderr, "  %s: %s\n", bad[i].spec, why ? why : "(passed)");
    }
    static const struct { const char *spec; unsigned old; bool dir; unsigned want; } cases[] = {
        { "600", 0644, false, 0600 },
        { "0750", 0644, true, 0750 },
        { "644", 04755, false, 04644 },         // a set-uid bit from elsewhere is kept, shown
        { "u+w", 0444, false, 0644 },
        { "go-r", 0644, false, 0600 },
        { "a=r", 0755, false, 0444 },
        { "+x", 0644, false, 0755 },
        { "+w", 0444, false, 0644 },            // the mask: no class named, no group or other w
        { "a+w", 0444, false, 0666 },           // named: chmod widens past the mask
        { "-r", 0644, false, 0200 },
        { "=rw", 0777, false, 0644 },           // = without a class: all cleared, the mask's set
        { "=r", 0777, false, 0444 },
        { "=r", 0666, false, 0444 },            // as Unix's, not 0466
        { "u=rw,go=", 0755, false, 0600 },
        { "ug+X", 0640, true, 0750 },           // a directory: X is x
        { "ug+X", 0640, false, 0640 },          // a file with no x: nothing
        { "o+X", 0744, false, 0745 },           // a file with an x
        { "+t", 0755, true, 01755 },
        { "-t", 01777, true, 0777 },
        { "a=rwx", 01755, true, 0777 },         // = clears sticky unless t is in it
        { "u+x-w", 0644, false, 0544 },
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        unsigned got = modes_apply(cases[i].spec, cases[i].old, cases[i].dir);
        CHECK_EQ(got, cases[i].want);
        if (got != cases[i].want)
            fprintf(stderr, "  %s on %o: %o\n", cases[i].spec, cases[i].old, got);
    }
    char t[11];
    modes_text(0755, FS_KIND_DIR, t);
    CHECK(!strcmp(t, "drwxr-xr-x"));
    modes_text(0640, FS_KIND_FILE, t);
    CHECK(!strcmp(t, "-rw-r-----"));
    modes_text(01777, FS_KIND_DIR, t);
    CHECK(!strcmp(t, "drwxrwxrwt"));
    modes_text(07644, FS_KIND_FILE, t);
    CHECK(!strcmp(t, "-rwSr-Sr-T"));
    modes_text(06755, FS_KIND_FILE, t);
    CHECK(!strcmp(t, "-rwsr-sr-x"));
}


// ls -l: mode, owner, group, size and date in columns as wide as what is in them; a uid that is no
// user as its number.
TEST(ls_long_shows_mode_owner_and_group) {
    setup();
    card_add("/d", true, NULL);
    card_add("/d/f", false, "hi\n");
    card_add("/d/g", false, "a longer one");
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/d/f", 1000, 1001), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/d/f", 0600), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/d/g", 4242, 65534), FS_OK);   // "nobody", not its number
    term_width = 200;                           // a line each on a terminal too
    run("ls -l /d");
    CHECK_OUT("-rw------- alice bob     3 Nov 27 17:42 UTC f\n"
              "-rw-r--r-- 4242  nobody 12 Nov 27 17:42 UTC g\n");
    // A group's name where the gid is a group's; a removed group's gid (1003) shows as a number.
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/d/f", 1000, 1002), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/d/g", 4242, 1003), FS_OK);
    run("ls -l -l -- /d/f /d/g");
    CHECK_OUT("-rw------- alice dev   3 Nov 27 17:42 UTC /d/f\n"
              "-rw-r--r-- 4242  1003 12 Nov 27 17:42 UTC /d/g\n");
    card_add("/d/sub", true, NULL);             // a directory's size: the space it takes
    card_add("/d/sub/in", true, NULL);
    char want[120];
    snprintf(want, sizeof(want), "drwxr-xr-x root root %llu Nov 27 17:42 UTC in/\n",
             (unsigned long long)card_entry_len("/d/sub/in"));
    run("ls -lF /d/sub");
    CHECK_OUT(want);
    // A file a user makes is theirs, 0644; a directory 0755 (in a directory that lets them).
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/d", 0777), FS_OK);
    sh.login_uid = 1000;
    sh.io = &io_ssh_files;
    run("mkdir /d/mine");
    CHECK_EQ(stat_at("/d/mine").uid, 1000);
    CHECK_EQ(stat_at("/d/mine").mode, 0755);
    run("echo x > /d/mine/n");
    CHECK_EQ(stat_at("/d/mine/n").uid, 1000);
    CHECK_EQ(stat_at("/d/mine/n").gid, 1000);
    CHECK_EQ(stat_at("/d/mine/n").mode, 0644);
}

TEST(chmod_changes_modes_for_the_owner_and_root) {
    setup();
    card_add("/d", true, NULL);
    card_add("/d/f", false, "hi\n");
    card_add("/d/sub", true, NULL);
    card_add("/d/sub/x", false, "x");
    failed_calls = 0;
    logged_all[0] = '\0';
    run("chmod 600 /d/f");
    CHECK_OUT("");
    CHECK_EQ(stat_at("/d/f").mode, 0600);
    CHECK(!strstr(logged_all, "chmod"));        // root's own file: no record
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/d/sub/x", 1000, 1000), FS_OK);
    run("chmod -R o-r /d/sub");                 // a tree with alice's file in it: one line
    CHECK(strstr(logged_all, "files: chmod -R o-r /d/sub, by root on the console\n"));
    CHECK(!strstr(strstr(logged_all, "chmod -R") + 1, "chmod"));
    CHECK_EQ(stat_at("/d/sub/x").mode, 0640);
    run("chmod o+r /d/sub/x");
    CHECK(strstr(logged_all, "files: chmod o+r /d/sub/x, by root on the console\n"));
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/d/sub/x", 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/d/sub", 0755), FS_OK);
    run("chmod go+r,u+x /d/f");
    CHECK_EQ(stat_at("/d/f").mode, 0744);
    run("chmod -w /d/f");                       // a mode that looks like an option
    CHECK_EQ(stat_at("/d/f").mode, 0544);
    run("chmod -R a=rX /d");                    // the tree, directories first
    CHECK_EQ(stat_at("/d").mode, 0555);
    CHECK_EQ(stat_at("/d/sub").mode, 0555);
    CHECK_EQ(stat_at("/d/sub/x").mode, 0444);
    CHECK_EQ(stat_at("/d/f").mode, 0555);       // it had an x
    run("chmod 755 /d");                        // without -R the directory alone
    CHECK_EQ(stat_at("/d").mode, 0755);
    CHECK_EQ(stat_at("/d/sub").mode, 0555);
    run("chmod 1777 /d/sub");                   // sticky on a directory
    CHECK_EQ(stat_at("/d/sub").mode, 01777);
    run("chmod 1644 /d/sub/x");                 // not on a file
    CHECK_EQ(stat_at("/d/sub/x").mode, 0644);
    CHECK_EQ(failed_calls, 0);
    run("chmod 4755 /d/f");
    CHECK_OUT("chmod: 4755: set-uid and set-gid are not used\n");
    run("chmod u+s /d/f");
    CHECK_OUT("chmod: u+s: set-uid and set-gid are not used\n");
    run("chmod 644");
    CHECK_OUT("usage: chmod [-R] <mode> <path>...\n");
    run("chmod 644 /d/none /d/f");              // one missing, the other still changed
    CHECK_OUT("chmod: /d/none: no such file\n");
    CHECK_EQ(stat_at("/d/f").mode, 0644);
    CHECK_EQ(failed_calls, 4);
    // A user: their own file, not root's.
    sh.login_uid = 1000;
    sh.io = &io_ssh_files;
    run("echo x > /d/sub/mine");
    failed_calls = 0;
    run("chmod 600 /d/sub/mine /d/f");
    CHECK_OUT("chmod: /d/f: not the owner (or root)\n");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(stat_at("/d/sub/mine").mode, 0600);
    CHECK_EQ(stat_at("/d/f").mode, 0644);
    card_add("/sys/m", false, "x");
    run("chmod 600 /sys/m");
    CHECK_OUT("chmod: /sys/m: not the owner (or root)\n");
}

// A change of a gate's mode or owner is recorded, though the gate is root's own (groups.md §5):
// root opening /sys/bin/native is the most sensitive change there is. One line per argument.
TEST(a_change_of_a_gate_is_recorded) {
    setup();
    card_add("/sys", true, NULL);
    card_add("/sys/bin", true, NULL);
    card_add("/sys/bin/lua", false, "");
    card_add("/sys/other", false, "x");
    card_add("/sys/binx", false, "x");
    logged_all[0] = '\0';
    run("chmod 0750 /sys/bin/lua");
    CHECK_OUT("");
    CHECK_EQ(stat_at("/sys/bin/lua").mode, 0750);
    CHECK(strstr(logged_all, "files: chmod 0750 /sys/bin/lua, by root on the console\n"));
    logged_all[0] = '\0';
    run("chown :alice /sys/bin/lua");
    CHECK(strstr(logged_all, "files: chown :1000 /sys/bin/lua, by root on the console\n"));
    logged_all[0] = '\0';
    run("chmod 0755 /sys/bin");                 // the directory counts as under /sys/bin too
    CHECK(strstr(logged_all, "files: chmod 0755 /sys/bin, by root on the console\n"));
    logged_all[0] = '\0';
    run("chmod -R o-x /sys/bin");               // a walk of it: one line
    CHECK(strstr(logged_all, "files: chmod -R o-x /sys/bin, by root on the console\n"));
    CHECK(!strstr(strstr(logged_all, "chmod -R") + 1, "files: chmod"));
    // Other root files under /sys, and a name that only starts like /sys/bin: not recorded.
    logged_all[0] = '\0';
    run("chmod 0600 /sys/other /sys/binx");
    CHECK(!strstr(logged_all, "files: chmod 0600"));
    // A user's refusal is no change, so none is recorded.
    sh.login_uid = 1000;
    sh.io = &io_ssh_files;
    logged_all[0] = '\0';
    run("chmod 0777 /sys/bin/lua");
    CHECK(strstr(out, "chmod: /sys/bin/lua: "));
    CHECK(!strstr(logged_all, "files: chmod 0777"));
}

TEST(chown_is_roots_and_refuses_an_open_file) {
    setup();
    card_add("/d", true, NULL);
    card_add("/d/f", false, "hi\n");
    card_add("/d/sub", true, NULL);
    card_add("/d/sub/x", false, "x");
    failed_calls = 0;
    logged_all[0] = '\0';
    run("chown alice /d/f");
    CHECK_OUT("");
    CHECK_EQ(stat_at("/d/f").uid, 1000);
    CHECK(strstr(logged_all, "files: chown 1000 /d/f, by root on the console\n"));
    CHECK_EQ(stat_at("/d/f").gid, 0);
    run("chown :bob /d/f");
    CHECK_EQ(stat_at("/d/f").uid, 1000);
    CHECK_EQ(stat_at("/d/f").gid, 1001);
    run("chown bob: /d/f");
    CHECK_EQ(stat_at("/d/f").uid, 1001);
    CHECK_EQ(stat_at("/d/f").gid, 1001);
    run("chown -R root:alice /d");
    CHECK(strstr(logged_all, "files: chown -R 0:1000 /d, by root on the console\n"));
    CHECK(!strstr(strstr(logged_all, "chown -R") + 1, "chown"));
    CHECK_EQ(stat_at("/d").uid, 0);
    CHECK_EQ(stat_at("/d/f").gid, 1000);
    CHECK_EQ(stat_at("/d/sub/x").gid, 1000);
    run("chown alice /d");                      // without -R the directory alone
    CHECK_EQ(stat_at("/d").uid, 1000);
    CHECK_EQ(stat_at("/d/sub").uid, 0);
    CHECK_EQ(failed_calls, 0);
    run("chown carol /d/f");
    CHECK_OUT("chown: carol: no such user\n");
    run("chown alice:carol /d/f");
    CHECK_OUT("chown: carol: no such user or group\n");
    CHECK_EQ(stat_at("/d/f").uid, 0);
    run("chown : /d/f");
    CHECK_OUT("usage: chown [-R] <user>[:<group>] <path>...\n");
    // A group by its name: after the colon, with an owner or alone; a user's name is their own
    // group; "nobody" and a group as an owner are refused, and nothing is changed.
    logged_all[0] = '\0';
    run("chown :dev /d/f");
    CHECK_OUT("");
    CHECK_EQ(stat_at("/d/f").uid, 0);
    CHECK_EQ(stat_at("/d/f").gid, 1002);
    CHECK(strstr(logged_all, "files: chown :1002 /d/f, by root on the console\n"));
    run("chown alice:dev /d/f");
    CHECK_EQ(stat_at("/d/f").uid, 1000);
    CHECK_EQ(stat_at("/d/f").gid, 1002);
    run("chown bob:alice /d/f");
    CHECK_EQ(stat_at("/d/f").uid, 1001);
    CHECK_EQ(stat_at("/d/f").gid, 1000);
    run("chown :nobody /d/f");
    CHECK_OUT("chown: nobody: no such user or group\n");
    run("chown dev /d/f");
    CHECK_OUT("chown: dev: no such user\n");
    run("chown dev:dev /d/f");
    CHECK_OUT("chown: dev: no such user\n");
    CHECK_EQ(stat_at("/d/f").uid, 1001);
    CHECK_EQ(stat_at("/d/f").gid, 1000);
    run("chown root:alice /d/f");               // as it was
    // An open file is busy; the others still change.
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/d/f", FS_O_READ), FS_OK);
    failed_calls = 0;
    run("chown bob /d/f /d/sub/x");
    CHECK(strstr(out, "chown: /d/f: ") == out);
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(stat_at("/d/f").uid, 0);
    CHECK_EQ(stat_at("/d/sub/x").uid, 1001);
    CHECK_EQ(fs_close(&f), FS_OK);
    // Not for users, their own files included.
    sh.login_uid = 1000;
    sh.io = &io_ssh_files;
    failed_calls = 0;
    run("chown bob /d");
    CHECK_OUT("chown: only root changes owners\n");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(stat_at("/d").uid, 1000);
}

// chmod -R and chown -R over the walk's limits (#1427; the trees are tests/longtree.h's): entries
// at 511 bytes are changed; a name whose path would be 512 bytes is said whole and left as it
// was, the rest is changed and the command fails; renamed within reach, it is changed too.
TEST(chmod_and_chown_reach_511_bytes_and_say_what_is_past_it) {
    setup();
    longtree_t t;
    longtree_long(&t, true);
    char want[LONGTREE_PATH + 32];
    failed_calls = 0;
    run("chmod -R go-rx /t");
    snprintf(want, sizeof(want), "chmod: %s: path too long\n", t.over);
    CHECK_OUT(want);
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(stat_at("/t").mode, 0700);
    CHECK_EQ(stat_at(t.file).mode, 0600);
    CHECK_EQ(stat_at(t.empty).mode, 0700);
    failed_calls = 0;
    run("chown -R alice:dev /t");
    snprintf(want, sizeof(want), "chown: %s: path too long\n", t.over);
    CHECK_OUT(want);
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(stat_at(t.file).uid, 1000);
    CHECK_EQ(stat_at(t.empty).gid, 1002);
    longtree_shorten(&t);                   // the entry that was past reach: 511 bytes now
    CHECK_EQ(strlen(t.over), 511);
    CHECK_EQ(stat_at(t.over).mode, 0644);
    CHECK_EQ(stat_at(t.over).uid, 0);
    failed_calls = 0;
    run("chmod -R go-rx /t");
    CHECK_OUT("");
    CHECK_EQ(stat_at(t.over).mode, 0600);
    run("chown -R alice:dev /t");
    CHECK_OUT("");
    CHECK_EQ(stat_at(t.over).uid, 1000);
    CHECK_EQ(stat_at(t.over).gid, 1002);
    CHECK_EQ(failed_calls, 0);
}

// The directory `n` below /t in longtree_deep()'s tree, or the file in it.
static fs_stat_t deep_stat(int n, bool file) {
    char p[LONGTREE_PATH + 2];
    longtree_deep_path(p, n);
    if (file)
        strcat(p, "/f");
    return stat_at(p);
}

// A tree deeper than the walk goes (WALK_LEVELS: /t and 127 directories below it): the directory
// 128 below /t is said, and it and everything in it are left as they were; the rest is changed
// and the command fails. Started further down, -R reaches them.
TEST(chmod_and_chown_say_what_is_too_many_directories_deep) {
    setup();
    longtree_deep(130, 126);            // files at the far end only: a quicker tree
    char p[LONGTREE_PATH], line[LONGTREE_PATH + 96];
    longtree_deep_path(p, 128);
    failed_calls = 0;
    run("chmod -R go-rx /t");
    snprintf(line, sizeof(line), "chmod: %s: too many directories deep\n", p);
    CHECK_OUT(line);
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(deep_stat(127, false).mode, 0700);
    CHECK_EQ(deep_stat(127, true).mode, 0600);
    CHECK_EQ(deep_stat(128, false).mode, 0755);
    CHECK_EQ(deep_stat(128, true).mode, 0644);
    CHECK_EQ(deep_stat(130, true).mode, 0644);
    failed_calls = 0;
    run("chown -R alice /t");
    snprintf(line, sizeof(line), "chown: %s: too many directories deep\n", p);
    CHECK_OUT(line);
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(deep_stat(127, true).uid, 1000);
    CHECK_EQ(deep_stat(128, false).uid, 0);
    CHECK_EQ(deep_stat(130, true).uid, 0);
    longtree_deep_path(p, 100);             // 202 bytes: a path that can be typed
    failed_calls = 0;
    snprintf(line, sizeof(line), "chmod -R go-rx %s", p);
    run(line);
    CHECK_OUT("");
    CHECK_EQ(deep_stat(128, false).mode, 0700);
    CHECK_EQ(deep_stat(130, true).mode, 0600);
    snprintf(line, sizeof(line), "chown -R alice %s", p);
    run(line);
    CHECK_OUT("");
    CHECK_EQ(deep_stat(128, false).uid, 1000);
    CHECK_EQ(deep_stat(130, true).uid, 1000);
    CHECK_EQ(failed_calls, 0);
}

// The longest line chmod -R and chown -R write, to a slow client: a name of 255 bytes in a
// directory at 511 (longtree_worst()). The client offers one byte less than the line: the
// command waits, then writes the line whole, once, and no other. A step that asked for less room
// than its line needs would write past what it was given (longtree.h's room).
TEST(chmod_and_chown_wait_for_room_for_their_longest_line) {
    setup();
    longtree_t t;
    longtree_worst(&t);
    char worst[LONGTREE_PATH + 32];
    failed_calls = 0;
    snprintf(worst, sizeof(worst), "chmod: %s: path too long\n", t.over);
    CHECK_EQ(strlen(worst), 790);
    room.tight = (int)strlen(worst) - 1;
    run("chmod -R go-rx /t");
    CHECK(room.refused > 0);
    CHECK_OUT(worst);
    CHECK_EQ(stat_at(t.file).mode, 0600);
    CHECK_EQ(stat_at(t.empty).mode, 0700);
    snprintf(worst, sizeof(worst), "chown: %s: path too long\n", t.over);
    room.refused = 0;
    run("chown -R alice /t");
    CHECK(room.refused > 0);
    room.tight = 0;
    CHECK_OUT(worst);
    CHECK_EQ(stat_at(t.file).uid, 1000);
    CHECK_EQ(stat_at(t.empty).uid, 1000);
    CHECK_EQ(failed_calls, 2);
}

// What is typed stays at 255 bytes: a path that resolves to 256 is refused before anything is
// changed, with -R too.
TEST(chmod_and_chown_refuse_a_typed_path_of_256_bytes) {
    setup();
    char cwd[SHELL_PATH_MAX] = "/", p[300], line[SHELL_LINE_MAX + 1];
    memset(cwd + 1, 'w', 99);               // a working directory of 100 bytes
    longtree_dir(cwd);
    strcpy(sh.cwd, cwd);
    char name[160] = "";
    memset(name, 'n', 154);                 // 100 + '/' + 154: 255 bytes
    snprintf(p, sizeof(p), "%s/%s", cwd, name);
    longtree_dir(p);
    failed_calls = 0;
    snprintf(line, sizeof(line), "chmod -R 700 %s", name);
    run(line);
    CHECK_OUT("");
    CHECK_EQ(stat_at(p).mode, 0700);
    CHECK_EQ(failed_calls, 0);
    name[154] = 'n';                        // 256
    snprintf(p, sizeof(p), "%s/%s", cwd, name);
    longtree_dir(p);
    CHECK_EQ(strlen(p), 256);
    snprintf(line, sizeof(line), "chmod -R 700 %s", name);
    run(line);
    CHECK_OUT("chmod: path too long\n");
    snprintf(line, sizeof(line), "chown -R alice %s", name);
    run(line);
    CHECK_OUT("chown: path too long\n");
    CHECK_EQ(failed_calls, 2);
    CHECK_EQ(stat_at(p).mode, 0755);
    CHECK_EQ(stat_at(p).uid, 0);
    strcpy(sh.cwd, "/");
}

TEST(redirect_syncs_the_file_once_a_second_and_not_before) {
    setup();
    tick = 0;                       // the test moves the clock
    CHECK(open_stages("> /log"));
    pipe_write(&sh.job.pipe, "a\n", 2);  // opens the file: the second starts now
    run("ls -l log");
    CHECK_OUT("-rw-r--r-- root root 2 Nov 28 09:05 UTC log\n");
    now += 999999;
    pipe_write(&sh.job.pipe, "b\n", 2);
    CHECK_EQ(nsyncs, 0);            // not before a second has passed
    now += 1;
    pipe_write(&sh.job.pipe, "c\n", 2);
    CHECK_EQ(nsyncs, 1);
    CHECK_EQ(syncs[0].len, 6);
    run("ls -l log");
    CHECK_OUT("-rw-r--r-- root root 6 Nov 28 09:05 UTC log\n");
    out_clear();
    for (int k = 0; k < 50; k++) {  // a fast producer: no sync until the next second's mark
        now += 10000;
        pipe_write(&sh.job.pipe, "d\n", 2);
    }
    CHECK_EQ(nsyncs, 1);
    now += 500000;
    pipe_write(&sh.job.pipe, "e\n", 2);
    CHECK_EQ(nsyncs, 2);
    CHECK_EQ(syncs[1].at - syncs[0].at, 1000000);
    pipe_end(&sh.job.pipe);
    CHECK_EQ(nsyncs, 2);            // the close writes the rest out, without a sync
    CHECK_EQ(card_entry_len("/log"), 108);
    CHECK_OUT("");                  // nothing said, nothing passed on
}

TEST(a_stalled_stream_is_synced_by_the_tick_within_a_second) {
    setup();
    tick = 0;
    CHECK(open_stages("> /log"));
    pipe_tick(&sh.job.pipe);
    CHECK_EQ(nsyncs, 0);            // not open yet: nothing to sync
    pipe_write(&sh.job.pipe, "a\n", 2);
    now += 999999;
    pipe_tick(&sh.job.pipe);
    CHECK_EQ(nsyncs, 0);            // not a second yet
    now += 1;
    pipe_tick(&sh.job.pipe);            // the stream stalled: the tick syncs what was written
    CHECK_EQ(nsyncs, 1);
    CHECK_EQ(syncs[0].len, 2);
    now += 5000000;
    pipe_tick(&sh.job.pipe);            // nothing written since: no sync
    CHECK_EQ(nsyncs, 1);
    pipe_write(&sh.job.pipe, "b\n", 2); // a second old already: this write syncs itself
    CHECK_EQ(nsyncs, 2);
    pipe_tick(&sh.job.pipe);            // and leaves nothing for the tick
    CHECK_EQ(nsyncs, 2);
    now += 100;
    pipe_write(&sh.job.pipe, "c\n", 2); // not due: left for the tick
    now += 999899;
    pipe_tick(&sh.job.pipe);
    CHECK_EQ(nsyncs, 2);
    now += 1;
    pipe_tick(&sh.job.pipe);
    CHECK_EQ(nsyncs, 3);
    CHECK_EQ(syncs[2].len, 6);
    pipe_end(&sh.job.pipe);
    CHECK_OUT("");
}

TEST(tee_ends_once_when_the_ticks_sync_fails) {
    setup();
    tick = 0;
    CHECK(open_stages("| tee /log"));
    pipe_write(&sh.job.pipe, "a\n", 2);
    syncs_fail(true);
    now += 1000000;
    pipe_tick(&sh.job.pipe);            // said once, the line ends
    CHECK(sh.job.pipe.done);
    pipe_tick(&sh.job.pipe);
    pipe_end(&sh.job.pipe);
    CHECK_EQ(nsyncs, 1);
    CHECK_OUT("a\ntee: /log: the card failed a read or write (sd shows the counts)\n");
}

TEST(tee_ends_once_when_the_sync_fails) {
    setup();
    tick = 0;
    syncs_fail(true);
    CHECK(open_stages("| tee /log"));
    pipe_write(&sh.job.pipe, "a\n", 2);
    now += 1000000;
    pipe_write(&sh.job.pipe, "b\n", 2);  // passed on, then the sync fails: said once, the line ends
    pipe_write(&sh.job.pipe, "c\n", 2);
    pipe_end(&sh.job.pipe);
    CHECK_EQ(nsyncs, 1);
    CHECK_OUT("a\nb\ntee: /log: the card failed a read or write (sd shows the counts)\n");
}

TEST(a_typed_redirect_writes_the_file_and_dates_it) {
    setup();
    run("echo hello there > /f");
    CHECK_OUT("");
    CHECK(!strcmp(card_data("/f"), "hello there\n"));
    CHECK_EQ(nsyncs, 0);            // a short line: the close writes it out
    run("ls -l f");
    CHECK_OUT("-rw-r--r-- root root 12 Nov 28 09:05 UTC f\n");
}

static void fill(char *buf, size_t n) {
    for (size_t k = 0; k < n; k++)
        buf[k] = (char)('a' + k % 26);
    buf[n] = '\0';
}

TEST(cp_syncs_a_long_copy_once_a_second) {
    setup();
    char data[201];
    fill(data, 200);
    card_add("/big", false, data);
    fs_mem_read_max(1);                   // a byte a read and 5 ms a clock reading: about 25 ms and
    tick = 5000;                    // 3 bytes a step, 67 steps, 1.7 s in all
    uint64_t start = now;
    run("cp big copy");
    CHECK(!strncmp(out, "copied 200 bytes", 16));
    CHECK(!strcmp(card_data("/copy"), data));
    CHECK_EQ(nsyncs, 1);            // once, at the second's mark, mid-copy
    CHECK(syncs[0].at - start >= 1000000 && syncs[0].at - start < 1000000 + 30000);
    CHECK(syncs[0].len > 0 && syncs[0].len < 200);
    CHECK(syncs[0].id.ino != 0 && syncs[0].id.ino == card_id("/copy").ino);
}

TEST(cp_fails_when_the_sync_fails) {
    setup();
    char data[201];
    fill(data, 200);
    card_add("/big", false, data);
    fs_mem_read_max(1);
    tick = 5000;
    syncs_fail(true);
    run("cp big copy");
    CHECK(!strncmp(out, "cp: the card failed a read or write (sd shows the counts)\ncp: stopped after ",
                   strlen("cp: the card failed a read or write (sd shows the counts)\ncp: stopped after ")));
    CHECK(strstr(out, " of 200 bytes; partial copy removed\n") != NULL);
    CHECK(!card_has("/copy"));
}

// --- a card pulled and put back mid-job (#446) -----------------------------------------------------

TEST(cp_stops_when_the_card_changes_and_deletes_nothing) {
    setup();
    char data[201];
    fill(data, 200);
    card_add("/big", false, data);
    fs_mem_read_max(1);
    tick = 5000;                    // 3 bytes a step
    swap_at_read = 20;              // pulled and put back after the 7th step
    run("cp big copy");
    CHECK(strstr(out, "cp: stopped after ") != NULL);
    CHECK(strstr(out, " of 200 bytes: the card changed\n") != NULL);
    CHECK(strstr(out, "partial copy removed") == NULL);
    CHECK(card_has("/copy.part"));    // the name is the new card's: left alone
    CHECK(!card_has("/copy"));
}

// cp writes <to>.part and installs it once whole (#556): a copy that fails leaves the old <to>
// as it was, and a <to>.part that is already there is refused, not overwritten.
TEST(cp_keeps_the_old_destination_and_never_clobbers_a_part) {
    setup();
    char data[201];
    fill(data, 200);
    card_add("/big", false, data);
    card_add("/copy", false, "the old copy");
    fs_mem_read_max(1);
    tick = 5000;
    syncs_fail(true);                  // fails mid-copy
    run("cp big copy");
    CHECK(strstr(out, "partial copy removed") != NULL);
    CHECK(card_has("/copy") && !strcmp(card_data("/copy"), "the old copy"));
    CHECK(!card_has("/copy.part"));
    syncs_fail(false);
    fs_mem_read_max(0);
    run("cp big copy");                         // a whole copy replaces it
    CHECK(!strncmp(out, "copied 200 bytes", 16));
    CHECK(!strcmp(card_data("/copy"), data));
    CHECK(!card_has("/copy.part"));
    card_add("/other.part", false, "mine");
    run("cp big other");
    CHECK(strstr(out, "cp: other.part: exists (move or remove it)") != NULL);
    CHECK(!strcmp(card_data("/other.part"), "mine"));
    CHECK(!card_has("/other"));
}

// A copy's mode (permissions.md §5): a new name takes the source's bits under the mask, owned by
// the copier; a file it replaces keeps its own mode (a script stays one to run).
TEST(cp_gives_a_new_copy_the_sources_mode_and_keeps_a_replaced_ones) {
    setup();
    card_add("/wide", false, "w");
    card_add("/run.lua", false, "old");
    card_add("/text", false, "new");
    card_add("/home", true, NULL);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/wide", 0777), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/run.lua", 0755), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/home", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/run.lua", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/text", 0600), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/text", 1000, 1000), FS_OK);
    sh.login_uid = 1000;
    sh.io = &io_ssh_files;
    run("cp /wide /home/w");
    CHECK_EQ(stat_at("/home/w").mode, 0755);    // 0777 under 022
    CHECK_EQ(stat_at("/home/w").uid, 1000);
    run("cp /text /run.lua");                   // over a script: still one
    CHECK(!strcmp(card_data("/run.lua"), "new"));
    CHECK_EQ(stat_at("/run.lua").mode, 0755);
    CHECK_EQ(stat_at("/run.lua").uid, 1000);
    sh.login_uid = SHELL_UID_ROOT;
    sh.io = &io_console;
    run("cp /wide /run.lua");                   // root's over a user's: still the user's
    CHECK(!strcmp(card_data("/run.lua"), "w"));
    CHECK_EQ(stat_at("/run.lua").mode, 0755);
    CHECK_EQ(stat_at("/run.lua").uid, 1000);
    CHECK_EQ(stat_at("/run.lua").gid, 1000);
    run("cp /text /home/t");                    // a private source makes a private copy
    CHECK_EQ(stat_at("/home/t").mode, 0600);
    CHECK_EQ(stat_at("/home/t").uid, 0);
    CHECK(!card_has("/home/w.part") && !card_has("/run.lua.part"));
}

TEST(holds_from_an_older_card_no_longer_count) {
    setup();
    files_hold_t old = files_hold();
    CHECK(files_busy());
    CHECK(old == files_card());
    fs_mem_card_change(true);       // pulled, and a card mounted again
    CHECK(!files_busy());           // the old card's holder doesn't keep sd format refusing
    files_hold_t now_hold = files_hold();
    CHECK(files_busy());
    files_release(old);             // late: doesn't release the new card's holder
    CHECK(files_busy());
    files_release(now_hold);
    CHECK(!files_busy());
    CHECK(files_card_changed(old));
    CHECK(!files_card_changed(now_hold));
    // A card that dropped, before any new mount (no card detect): `sd format`, `sd check` and
    // `sd unmount` look at files_busy() before they mount (Reviewer's review of #453).
    files_hold_t held = files_hold();
    CHECK(files_busy());
    card_drop();
    CHECK(!files_busy());
    CHECK(files_card_changed(held));
}

TEST(tee_after_the_card_changed_opens_nothing) {
    setup();
    CHECK(open_stages("| tee /log"));
    fs_mem_card_change(true);       // between the line's parse and its first output
    pipe_write(&sh.job.pipe, "a\n", 2);
    CHECK(sh.job.pipe.done);
    pipe_end(&sh.job.pipe);
    CHECK(strstr(out, "tee: /log: the card changed\n") != NULL);
    CHECK(!card_has("/log"));   // nothing made on the new card
}

TEST(echo_and_pwd_still_get_the_joined_text) {
    setup();
    run("echo a   'b  c'");
    CHECK_OUT("a b  c\n");
    run("echo");
    CHECK_OUT("\n");
    run("pwd");
    CHECK_OUT("/\n");
}

// --- files_install_part(): a finished .part put in place --------------------------------------

// The identity files_open_new() would have given for `part`.
static const fs_id_t *id_of(const char *part) {
    static fs_id_t id;
    fs_stat_t st;
    id = (fs_id_t){0};
    if (fs_stat(&FS_ROOT, part, &st) == FS_OK)
        id = st.id;
    return &id;
}

static files_install_t install_at(const char *dest, bool replace, const char **why) {
    static char part[64];
    snprintf(part, sizeof(part), "%s.part", dest);
    out_clear();
    return files_install_part(&sh, "cmd", "output", part, id_of(part), dest, replace, FS_MODE_FILE,
                              why);
}

static files_install_t install(bool replace, const char **why) {
    return install_at("/f", replace, why);
}

TEST(install_puts_the_part_in_place) {
    const char *why;
    setup();
    card_add("/f.part", false, "new");
    CHECK_EQ(install(false, &why), FILES_INSTALLED);
    CHECK(why == NULL);
    CHECK(!strcmp(card_data("/f"), "new"));
    CHECK(!card_has("/f.part"));
    CHECK_OUT("");

    setup();                                // replacing: one rename, no other name on the way
    card_add("/f", false, "old");
    card_add("/f.old", false, "older");     // someone's: not in the way, not touched
    card_add("/f.part", false, "new");
    CHECK_EQ(install(true, &why), FILES_INSTALLED);
    CHECK(why == NULL);
    CHECK(!strcmp(card_data("/f"), "new"));
    CHECK(!strcmp(card_data("/f.old"), "older") && !card_has("/f.part"));
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), 1);
    CHECK_EQ(fs_mem_calls(FS_MEM_REMOVE), 0);
    CHECK_OUT("");

    setup();                                // asked to replace, and nothing there
    card_add("/f.part", false, "new");
    CHECK_EQ(install(true, &why), FILES_INSTALLED);
    CHECK(!strcmp(card_data("/f"), "new") && !card_has("/f.part"));
    CHECK_OUT("");
}

// Nothing changes, and the .part is the caller's to delete.
TEST(install_refuses_without_replace_or_onto_a_directory) {
    const char *why;
    setup();
    card_add("/f", false, "old");
    card_add("/f.part", false, "new");
    CHECK_EQ(install(false, &why), FILES_NOT_INSTALLED);
    CHECK(!strcmp(why, "exists (-f replaces it)"));
    CHECK(!strcmp(card_data("/f"), "old") && !strcmp(card_data("/f.part"), "new"));
    CHECK_OUT("");

    for (int replace = 0; replace < 2; replace++) {
        setup();
        card_add("/f", true, NULL);
        card_add("/f.part", false, "new");
        CHECK_EQ(install(replace, &why), FILES_NOT_INSTALLED);
        CHECK(!strcmp(why, "is a directory"));
        CHECK(card_dir("/f") && !strcmp(card_data("/f.part"), "new"));
        CHECK_OUT("");

        // Someone else's directory in a sticky directory: the rename says "permission denied"
        // there, and it is a directory all the same.
        setup();
        card_add("/tmp", true, NULL);
        card_add("/tmp/f", true, NULL);
        card_add("/tmp/f.part", false, "new");
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/tmp", 01777), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_ROOT, "/tmp/f", 1001, 1001), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_ROOT, "/tmp/f.part", 1000, 1000), FS_OK);
        sh.login_uid = 1000;
        sh.io = &io_ssh_files;
        CHECK_EQ(install_at("/tmp/f", replace, &why), FILES_NOT_INSTALLED);
        CHECK(!strcmp(why, "is a directory"));
        CHECK(card_dir("/tmp/f") && !strcmp(card_data("/tmp/f.part"), "new"));
        CHECK_OUT("");
    }
}

// The old file open by someone who doesn't give way (here root reads it): it isn't replaced. It
// stays, its reader reads on, the new file stays in its .part, and both are said. In /sys/log as
// anywhere: a replace takes no log file from its reader.
TEST(install_keeps_the_part_while_the_old_file_is_open) {
    static const char *const dests[] = {"/f", "/sys/log/f"};
    static const char *const said[] = {
        "cmd: /f: in use by another command\ncmd: the output is in /f.part\n",
        "cmd: /sys/log/f: in use by another command\ncmd: the output is in /sys/log/f.part\n"};
    for (int i = 0; i < 2; i++) {
        const char *why, *dest = dests[i];
        char part[32], got[4];
        size_t n = 0;
        fs_file_t f;
        setup();
        card_add("/sys", true, NULL);
        card_add("/sys/log", true, NULL);
        snprintf(part, sizeof(part), "%s.part", dest);
        card_add(dest, false, "old");
        card_add(part, false, "new");
        CHECK_EQ(fs_open(&f, &FS_ROOT, dest, FS_O_READ), FS_OK);
        CHECK_EQ(install_at(dest, true, &why), FILES_KEPT);
        CHECK(!strcmp(why, "not replaced"));
        CHECK_OUT(said[i]);
        CHECK(!strcmp(card_data(dest), "old") && !strcmp(card_data(part), "new"));
        CHECK_EQ(fs_read(&f, got, 3, &n), FS_OK);       // the reader still has its file
        CHECK(n == 3 && !memcmp(got, "old", 3));
        CHECK_EQ(fs_close(&f), FS_OK);
        CHECK_EQ(install_at(dest, true, &why), FILES_INSTALLED);    // and afterwards it goes
        CHECK(!strcmp(card_data(dest), "new") && !card_has(part));
        CHECK_OUT("");

        // An ordinary user's reader gives way to root, as for a remove: the file is replaced, and
        // the reader's next read says so.
        card_add(part, false, "newer");
        CHECK_EQ(fs_open(&f, &FS_USER, dest, FS_O_READ), FS_OK);
        CHECK_EQ(install_at(dest, true, &why), FILES_INSTALLED);
        CHECK(!strcmp(card_data(dest), "newer") && !card_has(part));
        CHECK_EQ(fs_read(&f, got, 3, &n), FS_REVOKED);
        fs_close(&f);

        // So does the file's owner reading it. A writer gives way to nobody: kept again.
        card_add(part, false, "newest");
        CHECK_EQ(fs_set_owner(&FS_ROOT, dest, FS_USER.uid, FS_USER.gid), FS_OK);
        CHECK_EQ(fs_open(&f, &FS_USER, dest, FS_O_READ), FS_OK);
        CHECK_EQ(install_at(dest, true, &why), FILES_INSTALLED);
        CHECK(!strcmp(card_data(dest), "newest") && !card_has(part));
        CHECK_EQ(stat_at(dest).uid, FS_USER.uid);
        CHECK_EQ(fs_read(&f, got, 3, &n), FS_REVOKED);
        fs_close(&f);
        card_add(part, false, "last");
        CHECK_EQ(fs_open(&f, &FS_ROOT, dest, FS_O_WRITE), FS_OK);
        CHECK_EQ(install_at(dest, true, &why), FILES_KEPT);
        CHECK_OUT(said[i]);
        CHECK(!strcmp(card_data(dest), "newest") && !strcmp(card_data(part), "last"));
        CHECK_EQ(fs_close(&f), FS_OK);
    }
}

// In a sticky directory another user's file isn't one's own to replace: kept and said the same way.
TEST(install_keeps_the_part_when_the_old_file_is_someone_elses) {
    const char *why;
    setup();
    card_add("/tmp", true, NULL);
    card_add("/tmp/f", false, "old");
    card_add("/tmp/f.part", false, "new");
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/tmp", 01777), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/tmp/f", 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/tmp/f.part", 1000, 1000), FS_OK);
    sh.login_uid = 1000;
    sh.io = &io_ssh_files;
    CHECK_EQ(install_at("/tmp/f", true, &why), FILES_KEPT);
    CHECK(!strcmp(why, "not replaced"));
    CHECK_OUT("cmd: /tmp/f: permission denied\ncmd: the output is in /tmp/f.part\n");
    CHECK(!strcmp(card_data("/tmp/f"), "old") && !strcmp(card_data("/tmp/f.part"), "new"));
    CHECK_EQ(stat_at("/tmp/f").uid, 1001);
}

// A replace goes ahead only when the old file's owner and mode were read and given to the new
// one (fs_take_mode()). Failing that, there is no rename: the old file is as it was, the new one
// is kept in its .part, private or the old file's owner's already, and both are said.
TEST(install_takes_the_old_files_owner_and_mode_first) {
    static const fs_mem_op_t ops[] = {FS_MEM_STAT, FS_MEM_SET_OWNER, FS_MEM_SET_MODE};
    const char *why = NULL;
    for (size_t o = 0; o <= sizeof(ops) / sizeof(ops[0]); o++) {
        setup();
        card_add("/f", false, "old");
        card_add("/f.part", false, "new");
        CHECK_EQ(fs_set_owner(&FS_ROOT, "/f", 1000, 1001), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/f", 0640), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_ROOT, "/f.part", 0, 0), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/f.part", 0600), FS_OK);
        if (o == sizeof(ops) / sizeof(ops[0])) {        // nothing fails: the new one, the user's
            CHECK_EQ(install(true, &why), FILES_INSTALLED);
            fs_stat_t st = stat_at("/f");
            CHECK(!strcmp(card_data("/f"), "new") && !card_has("/f.part"));
            CHECK(st.uid == 1000 && st.gid == 1001 && st.mode == 0640);
            break;
        }
        // STAT's 4th look is the old file's: id_of()'s and two at the .part come first.
        fs_mem_fail(ops[o], ops[o] == FS_MEM_STAT ? 4 : 1, FS_IO);
        CHECK_EQ(install(true, &why), FILES_KEPT);
        CHECK(why && !strcmp(why, "not replaced"));
        CHECK(strstr(out, "cmd: the output is in /f.part\n") != NULL);
        CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), 0);
        fs_stat_t st = stat_at("/f"), pt = stat_at("/f.part");
        CHECK(!strcmp(card_data("/f"), "old") && !strcmp(card_data("/f.part"), "new"));
        CHECK(st.uid == 1000 && st.gid == 1001 && st.mode == 0640);
        CHECK_EQ(pt.mode, 0600);
        CHECK_EQ(pt.uid, ops[o] == FS_MEM_SET_MODE ? 1000 : 0);
    }
    // A new name whose look fails: no rename either, and the caller deletes the .part.
    setup();
    card_add("/f.part", false, "new");
    fs_mem_fail(FS_MEM_STAT, 4, FS_IO);
    CHECK_EQ(install(true, &why), FILES_NOT_INSTALLED);
    CHECK(why && !strcmp(why, fs_strerror(FS_IO)));
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), 0);
    CHECK(!card_has("/f") && !strcmp(card_data("/f.part"), "new"));
    CHECK_OUT("");
    // No directory on the way to the name is a new name: the rename then says what is missing.
    setup();
    card_add("/f.part", false, "new");
    out_clear();
    CHECK_EQ(files_install_part(&sh, "cmd", "output", "/f.part", id_of("/f.part"), "/none/f", true,
                                FS_MODE_FILE, &why),
             FILES_NOT_INSTALLED);
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), 1);
    CHECK(!strcmp(card_data("/f.part"), "new"));
    CHECK_OUT("");
}

// The rename fails for any other reason. With an old file there, which is as it was, the new
// one is kept in its .part and both are said: a full card, no memory, a failed card, a card that
// can't be written. With nothing there, nothing is printed and the caller deletes the .part.
TEST(install_fails_and_leaves_the_old_file) {
#ifdef SOS_EXT4_TWIN_TEST                   // each run formats a card: two errors are enough where
    static const fs_err_t errs[] = {FS_NOSPC, FS_NOMEM};    // the helper decides
#else
    static const fs_err_t errs[] = {FS_NOSPC, FS_NOMEM, FS_IO, FS_ROFS};
#endif
    for (size_t e = 0; e < sizeof(errs) / sizeof(errs[0]); e++) {
        for (int old = 0; old < 2; old++) {
            const char *why = NULL;
            char said[160];
            setup();
            if (old)
                card_add("/f", false, "old");
            card_add("/f.part", false, "new");
            fs_mem_fail(FS_MEM_RENAME, 1, errs[e]);
            CHECK_EQ(install(true, &why), old ? FILES_KEPT : FILES_NOT_INSTALLED);
            CHECK(why && !strcmp(why, old ? "not replaced" : fs_strerror(errs[e])));
            CHECK(old ? !strcmp(card_data("/f"), "old") : !card_has("/f"));
            CHECK(!strcmp(card_data("/f.part"), "new"));
            CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), 1);
            snprintf(said, sizeof(said), "cmd: /f: %s\ncmd: the output is in /f.part\n",
                     fs_strerror(errs[e]));
            CHECK_OUT(old ? said : "");
        }
    }
    // No look at the name succeeds, before or after: taken as a file there, and the new one is
    // kept.
    const char *why = NULL;
    char said[160];
    setup();
    card_add("/f", false, "old");
    card_add("/f.part", false, "new");
    fs_mem_fail_from(FS_MEM_STAT, 1, FS_IO);
    CHECK_EQ(install(true, &why), FILES_KEPT);
    fs_mem_fail(FS_MEM_STAT, 0, FS_OK);
    snprintf(said, sizeof(said), "cmd: /f: %s\ncmd: the output is in /f.part\n",
             fs_strerror(FS_IO));
    CHECK_OUT(said);
    CHECK_EQ(fs_mem_calls(FS_MEM_RENAME), 0);
    CHECK(!strcmp(card_data("/f"), "old") && !strcmp(card_data("/f.part"), "new"));
    // The .part itself isn't there: nothing to keep, and nothing said to be anywhere.
    setup();
    card_add("/f", false, "old");
    CHECK_EQ(install(true, &why), FILES_NOT_INSTALLED);
    CHECK(why && !strcmp(why, fs_strerror(FS_NOENT)));
    CHECK(!strcmp(card_data("/f"), "old"));
    CHECK_OUT("");
    // Without -f a refusal of the rename is never "kept": there is no old file it protects.
    for (int old = 0; old < 2; old++) {
        setup();
        if (old)
            card_add("/f", false, "old");
        card_add("/f.part", false, "new");
        fs_mem_fail(FS_MEM_RENAME, 1, FS_BUSY);
        CHECK_EQ(install(false, &why), FILES_NOT_INSTALLED);
        CHECK(why && !strcmp(why, fs_strerror(FS_BUSY)));
        CHECK_OUT("");
    }
}

// --- cp over a file that is there: wherever it ends, the name has the old file or the new one,
// whole (the pattern of test_tar.c's xf_*_leaves_a_whole_file) ----------------------------------

static const char over_old[] = "the old copy, the longer one\n", over_new[] = "the new copy\n";

// /new to copy, as root, to /copy: over the old one, a user's, or (`over` false) to a new name.
// Someone's /copy.old is there: never in the way, never touched. A few steps to the copy.
static void over_setup(bool over) {
    setup();
    card_add("/new", false, over_new);
    if (over) {
        card_add("/copy", false, over_old);
        CHECK_EQ(fs_set_owner(&FS_ROOT, "/copy", 1000, 1001), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/copy", 0640), FS_OK);
    }
    card_add("/copy.old", false, "mine");
    fs_mem_read_max(1);
    tick = 5000;                            // 3 bytes a step
}

// What /copy is: 1 the old file, 2 the new one, 4 not there; 0 for anything else, and for a
// /copy.old that isn't as it was.
static unsigned over_is(bool over, unsigned *seen) {
    const char *d = card_data("/copy");
    unsigned got = !d ? 4 : !strcmp(d, over_old) ? 1 : !strcmp(d, over_new) ? 2 : 0;
    const char *o = card_data("/copy.old");
    if (!o || strcmp(o, "mine") || got == (over ? 4 : 1))
        got = 0;
    *seen |= got;
    return got;
}

// The file at /copy, the old one or the new, is the user's and has the old one's mode
// (fs_take_mode()).
static bool over_is_the_users(void) {
    fs_stat_t st = stat_at("/copy");
    return st.uid == 1000 && st.gid == 1001 && st.mode == 0640;
}

// Stops and failures are decided above the card: these two run on the card in memory only (each
// run formats a card on the twin), and the twin has the power cuts.
#ifndef SOS_EXT4_TWIN_TEST
TEST(cp_over_a_file_stopped_at_any_step_leaves_it_whole) {
    for (int over = 0; over < 2; over++) {
        unsigned seen = 0;
        int k = 1;
        for (; k < 100; k++) {
            over_setup(over);
            cancel_after = k;
            run("cp new copy");
            cancel_after = 0;
            unsigned got = over_is(over, &seen);
            CHECK(got != 0);
            CHECK_EQ(got == 2, strstr(out, "copied ") != NULL);
            CHECK(!over || over_is_the_users());
            CHECK(!card_has("/copy.part"));
            if (!strstr(out, "stopped"))
                break;
        }
        CHECK(k > 2 && k < 100);
        CHECK_EQ(seen, over ? 1 | 2 : 2 | 4);
    }
}

// Each call to the card failing once, and failing from then on. A .part is left only where cp
// said so, or where its removal is what failed; a copy that is kept fails the command and says
// that the old file wasn't replaced.
TEST(cp_over_a_file_with_any_call_failing_leaves_it_whole) {
    static const fs_mem_op_t ops[] = {FS_MEM_OPEN, FS_MEM_READ, FS_MEM_WRITE, FS_MEM_SYNC,
                                      FS_MEM_CLOSE, FS_MEM_STAT, FS_MEM_KEY_OF, FS_MEM_SET_MODE,
                                      FS_MEM_SET_OWNER, FS_MEM_RENAME, FS_MEM_REMOVE};
    static const fs_err_t errs[] = {FS_IO, FS_NOMEM, FS_NOSPC, FS_BUSY, FS_ACCES};
    unsigned kept = 0;
    for (size_t o = 0; o < sizeof(ops) / sizeof(ops[0]); o++) {
        for (size_t e = 0; e < 2 * sizeof(errs) / sizeof(errs[0]); e++) {
            bool from = e % 2;
            unsigned seen = 0, nth = 1;
            for (bool failed = true; failed && nth < 60; nth++) {
                over_setup(true);
                unsigned before = fs_mem_calls(ops[o]);
                (from ? fs_mem_fail_from : fs_mem_fail)(ops[o], nth, errs[e / 2]);
                failed_calls = 0;
                run("cp new copy");
                failed = fs_mem_calls(ops[o]) - before >= nth;
                fs_mem_fail(ops[o], 0, FS_OK);
                unsigned got = over_is(true, &seen);
                CHECK(got != 0);
                CHECK_EQ(got == 2, strstr(out, "copied ") != NULL);
                // The name has the old file as it was, or the new one with the user's owner and
                // the old mode, whichever call failed.
                CHECK(over_is_the_users());
                bool said = strstr(out, "cp: the copy is in /copy.part\n") != NULL;
                CHECK(card_has("/copy.part") || !said);
                if (card_has("/copy.part")) {
                    CHECK(said || ops[o] == FS_MEM_REMOVE);
                    CHECK(!said || !strcmp(card_data("/copy.part"), over_new));
                    CHECK(!said || (got == 1 && failed_calls == 1 &&
                                    strstr(out, "cp: /copy: not replaced\n") != NULL));
                    kept += said;
                }
                // The last steps, the old file's owner and mode and then the rename: whatever
                // one fails with, the copy is kept.
                CHECK((ops[o] != FS_MEM_RENAME && ops[o] != FS_MEM_SET_OWNER &&
                       ops[o] != FS_MEM_SET_MODE) || !failed || said);
            }
            CHECK(nth < 60);
        }
    }
    CHECK(kept >= 30);                      // those three, with each error, once and from then on
}
#else
// The power going after any write of a copy over a file: a .part may be left then, but the name
// never has less than a whole file, the old one or the new, and it is always the user's.
TEST(cp_over_a_file_cut_by_the_power_at_any_write_leaves_it_whole) {
    unsigned seen = 0;
    over_setup(true);
    fs_mem_ext4_record();
    run("cp new copy");
    CHECK(strstr(out, "copied ") != NULL);
    CHECK_EQ(fs_sync_all(), FS_OK);
    unsigned n = fs_mem_ext4_recorded();
    CHECK(n > 3);
    for (unsigned k = 0; k <= n; k++) {
        fs_mem_ext4_cut(k);
        CHECK(over_is(true, &seen) != 0);
        CHECK(over_is_the_users());
    }
    CHECK_EQ(seen, 1 | 2);
    CHECK(!card_has("/copy.part"));                 // after the last write: all of it
    CHECK_EQ(fs_mem_ext4_removing(), 0);            // the old file is gone, not queued
    CHECK(fs_mem_ext4_sound());
}
#endif

// files_cred(): the layer's cred for a shell, by whether the user is root (#1196). Root may
// change a protected path on any channel (the console's, or over SSH: step 5); an ordinary user's
// shell (SSH, or on the console's channel), a shell without its io and no shell at all (SFTP,
// Lua) may not (tests/test_cred.c has the rest of it).
TEST(files_cred_follows_the_write_rule) {
    static const shell_io_t io_none = {.name = "none"};
    setup();                                // sh: the console's
    shell_t other = sh;
    CHECK(files_cred(&sh) == &FS_ROOT);
    other.io = &io_ssh_files;               // root over SSH: uid 0, root's credential
    CHECK(files_cred(&other) == &FS_ROOT);
    other.login_uid = 1000;                       // an ordinary user over SSH
    CHECK(!(files_cred(&other)->flags & FS_CRED_ROOT));
    other.io = &io_console;                 // and on the console's channel: the channel gives nothing
    CHECK(!(files_cred(&other)->flags & FS_CRED_ROOT));
    other.login_uid = SHELL_UID_NOBODY;           // cron's runner and Lua's shell
    other.io = &io_ssh_files;
    CHECK(files_cred(&other) == &FS_USER);
    other.io = NULL;                        // never bound: nobody, whatever uid its memory holds
    other.login_uid = SHELL_UID_ROOT;
    CHECK(files_cred(&other) == &FS_USER);
    other.io = &io_none;
    other.login_uid = 1000;
    CHECK(!(files_cred(&other)->flags & FS_CRED_ROOT));
    CHECK(files_cred(NULL) == &FS_USER);
}

// A user's credential carries the groups modes.c reads from the configuration, and the file layer
// tests them (docs/design/groups.md §3.1): bob is in dev (1002), alice is not.
TEST(a_credential_carries_the_users_groups) {
    setup();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/d"), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d", 0755), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, "/d/f", FS_O_WRITE | FS_O_CREATE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/d/f", 0, 1002), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/d/f", 0640), FS_OK);
    files_cred_groups_changed();
    const fs_cred_t *bob = files_cred_own(1001), *alice = files_cred_own(1000);
    CHECK(bob && bob->ngroups == 1 && bob->groups[0] == 1002);
    CHECK(alice && alice->ngroups == 0);
    CHECK_EQ(fs_open(&f, bob, "/d/f", FS_O_READ), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK_EQ(fs_open(&f, bob, "/d/f", FS_O_WRITE), FS_ACCES);       // 0640: read only
    CHECK_EQ(fs_open(&f, alice, "/d/f", FS_O_READ), FS_ACCES);
}

// files_make_dirs() as `who` (#1196): the layer's access test refuses what `who` may not make,
// and nothing is made; a directory that is there already passes, whoever's it is, so a user may
// make a directory below /var/inbox (open to all) as before.
TEST(make_dirs_makes_as_its_cred) {
    setup();
    CHECK_EQ(files_make_dirs(&FS_ROOT, "/sys/man/ls.txt", false), FS_OK);
    CHECK(card_dir("/sys"));
    CHECK(card_has("/sys/man") && !card_has("/sys/man/ls.txt"));
    CHECK_EQ(files_make_dirs(&FS_USER, "/sys/man", true), FS_OK);     // both there already
    CHECK_EQ(files_make_dirs(&FS_USER, "/sys/other/x", false), FS_ACCES);   // root's 0755 /sys
    CHECK(!card_has("/sys/other"));
    CHECK_EQ(files_make_dirs(&FS_USER, "/sys/man/new", true), FS_ACCES);
    CHECK(!card_has("/sys/man/new"));
    CHECK_EQ(files_make_dirs(&FS_SYSTEM, "/sys/man/new", true), FS_OK);
    CHECK(card_has("/sys/man/new"));

    CHECK_EQ(files_make_dirs(&FS_ROOT, "/var/inbox", true), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/var/inbox", 01777), FS_OK);
    CHECK_EQ(files_make_dirs(&FS_USER, "/var/inbox/a", true), FS_OK);
    CHECK(card_dir("/var/inbox/a"));
    CHECK_EQ(files_make_dirs(&FS_USER, "/var/conf", true), FS_ACCES);
    CHECK(!card_has("/var/conf"));

    card_add("/f", false, "a file");                                   // in the way
    CHECK_EQ(files_make_dirs(&FS_USER, "/f/g", true), FS_EXIST);
    CHECK_EQ(files_make_dirs(&FS_USER, "relative", true), FS_INVAL);
}

// files_sync_if_due() (#1196, fetch's .part): a sync once a second has passed since the open or
// the last sync, not before, and the sync's failure comes back.
TEST(sync_if_due_syncs_a_layer_handle_once_a_second) {
    setup();
    tick = 0;
    fs_file_t f;
    size_t put;
    CHECK_EQ(fs_open(&f, &FS_USER, "/dl.part", FS_O_WRITE | FS_O_CREATE | FS_O_EXCL), FS_OK);
    uint64_t synced_at = now;
    CHECK_EQ(fs_write(&f, "ab", 2, &put), FS_OK);
    now += 999999;
    CHECK_EQ(files_sync_if_due(&f, &synced_at), FS_OK);
    CHECK_EQ(nsyncs, 0);                    // not a second yet
    now += 1;
    CHECK_EQ(files_sync_if_due(&f, &synced_at), FS_OK);
    CHECK_EQ(nsyncs, 1);
    CHECK_EQ(syncs[0].len, 2);
    CHECK_EQ(synced_at, now);
    CHECK_EQ(files_sync_if_due(&f, &synced_at), FS_OK);
    CHECK_EQ(nsyncs, 1);                    // just synced
    syncs_fail(true);
    now += 1000000;
    CHECK_EQ(files_sync_if_due(&f, &synced_at), FS_IO);
    CHECK_EQ(nsyncs, 2);
    syncs_fail(false);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// The shared refusals (#364): usage, a path too long, a protected path. Each is a message (on the
// terminal, never in the line's `>` file) and fails the command.
TEST(shared_refusals_are_messages_and_fail_the_command) {
    setup();
    messages = failed_calls = 0;
    run("cat '' > /f");                     // usage: an empty word
    CHECK(strstr(out, CAT_USAGE) != NULL);
    CHECK(messages >= 1 && failed_calls >= 1);
    CHECK(!card_has("/f") || !*card_data("/f"));       // the file got no message text
    messages = failed_calls = 0;
    char line[SHELL_LINE_MAX + 1];
    char lng[201];
    memset(lng, 'x', sizeof(lng) - 1);
    lng[sizeof(lng) - 1] = '\0';
    memset(sh.cwd, 'd', 100);               // a 100-character working directory and a
    sh.cwd[0] = '/';                        // 200-character name: over PATH_LEN together
    sh.cwd[100] = '\0';
    snprintf(line, sizeof(line), "cat %s > /g", lng);
    run(line);
    strcpy(sh.cwd, "/");
    CHECK(strstr(out, "path too long\n") != NULL);
    CHECK(messages >= 1 && failed_calls >= 1);
    CHECK(!card_has("/g") || !*card_data("/g"));
    messages = failed_calls = 0;
    sh.io = &io_ssh_files;
    sh.login_uid = 1000;
    card_add("/sys", true, NULL);
    run("mkdir /sys/x");                  // in a directory of root's, from SSH
    CHECK(strstr(out, "mkdir: /sys/x: permission denied\n") != NULL);
    CHECK(messages >= 1 && failed_calls >= 1);
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
}

// ls of something missing: a message and a failed command; a `>` file gets no error text and
// a mkdir/rm/mv failure fails the command too (#364 phase 2).
TEST(file_command_errors_are_messages) {
    setup();
    messages = failed_calls = 0;
    run("ls /nosuch > /f");
    CHECK(strstr(out, "ls: /nosuch: ") != NULL);
    CHECK(messages >= 1 && failed_calls >= 1);
    CHECK(!card_has("/f") || !*card_data("/f"));
    messages = failed_calls = 0;
    run("rm /nosuch");
    CHECK(strstr(out, "rm: /nosuch: ") != NULL && failed_calls == 1);
    failed_calls = 0;
    run("mv /nosuch /x");
    CHECK(strstr(out, "mv: /nosuch to /x: ") != NULL && failed_calls == 1);
    failed_calls = 0;
    run("cd /nosuch");
    CHECK(strstr(out, "cd: /nosuch: no such directory\n") != NULL && failed_calls == 1);
}

// The commands reach the card through the file layer as their shell (files_cred(), #1196): the
// console's changes a protected path, which the layer refuses to anyone else (FS_USER), so each
// of these would fail with another cred. The layer refuses an SSH shell with "permission denied"
// (shared_refusals_are_messages_and_fail_the_command).
TEST(the_commands_change_a_protected_path_as_the_console) {
    setup();                                // sh: the console's
    card_add("/sys", true, NULL);
    failed_calls = 0;
    run("mkdir /sys/d");
    CHECK_OUT("");
    CHECK(card_dir("/sys/d"));
    run("mv /plain /sys/d");
    CHECK_OUT("");
    CHECK(card_has("/sys/d/plain") && !card_has("/plain"));
    run("cp '/my file' /sys/copy");
    CHECK(!strncmp(out, "copied 6 bytes", 14));
    CHECK(card_has("/sys/copy") && !strcmp(card_data("/sys/copy"), "hello\n"));
    CHECK(!card_has("/sys/copy.part"));
    run("echo hi > /sys/f");
    CHECK_OUT("");
    CHECK(card_has("/sys/f") && !strcmp(card_data("/sys/f"), "hi\n"));
    run("echo more >> /sys/f");
    CHECK(!strcmp(card_data("/sys/f"), "hi\nmore\n"));
    CHECK_EQ(failed_calls, 0);
    // The same through the layer as FS_USER is refused: what files_cred() keeps from SSH.
    CHECK_EQ(fs_mkdir(&FS_USER, "/sys/e"), FS_ACCES);
    CHECK(!card_has("/sys/e"));
}

// A name is its bytes, as on Linux (#1426): ':', control characters and invalid UTF-8 name files
// and directories in every command. The shorter name FatFs cut such a path to is another file.
TEST(a_colon_or_a_control_character_is_a_names_byte) {
    setup();
    failed_calls = 0;
    run("mkdir a:b");
    CHECK(card_has("/a:b"));
    run("cp plain a:b/c:d");
    CHECK(card_has("/a:b/c:d") && !card_has("/a:b/c:d.part"));
    run("mv a:b/c:d p:q");
    CHECK(card_has("/p:q") && !card_has("/a:b/c:d"));
    run("mkdir x\001y");
    CHECK(card_has("/x\001y") && !card_has("/x"));
    run("cp plain \xff\xc3");
    CHECK(card_has("/\xff\xc3"));
    run("cd a:b");
    CHECK(!strcmp(sh.cwd, "/a:b"));
    run("cd /");
    CHECK_EQ(failed_calls, 0);
    run("cat x:y");
    CHECK_OUT("cat: x:y: no such file\n");
    CHECK_EQ(failed_calls, 1);
    const char *why = NULL;                 // `> r:s`
    pipe_file_t *pf = pipe_file_open(&sh, "/r:s", false, fs_card_id(), &why);
    CHECK(pf != NULL);
    if (pf)
        CHECK(pipe_file_close(pf) == NULL);
    CHECK(card_has("/r:s"));
}

static char tab_names[8][32];
static bool tab_dirs[8];
static int tab_n;

static void tab_entry(const char *name, bool is_dir, void *arg) {
    CHECK(arg == &tab_n);
    if (tab_n < 8) {
        snprintf(tab_names[tab_n], sizeof(tab_names[0]), "%s", name);
        tab_dirs[tab_n++] = is_dir;
    }
}

// Tab's lister (shell_list_dir()): a directory's entries through the layer, each with whether it
// is a directory; nothing for a directory that isn't there, and nothing while no card is mounted.
TEST(tab_lists_a_directory_through_the_layer) {
    setup();
    card_add("/d", true, NULL);
    card_add("/d/x", false, "x");
    card_add("/d/sub", true, NULL);
    tab_n = 0;
    CHECK_EQ(shell_list_dir(&sh, "d", tab_entry, &tab_n), COMPLETE_DIR_ALL);
    CHECK_EQ(tab_n, 2);
    int xi = !strcmp(tab_names[0], "x") ? 0 : 1;    // the directory's order: hash order over ext4
    CHECK(!strcmp(tab_names[xi], "x") && !tab_dirs[xi]);
    CHECK(!strcmp(tab_names[1 - xi], "sub") && tab_dirs[1 - xi]);
#ifndef SOS_EXT4_TWIN_TEST
    CHECK_EQ(xi, 0);                    // in memory, the order they were made in (none removed)
#endif
    tab_n = 0;
    CHECK_EQ(shell_list_dir(&sh, "/none", tab_entry, &tab_n), COMPLETE_DIR_NONE);
    CHECK_EQ(tab_n, 0);
    card_drop();
    CHECK_EQ(shell_list_dir(&sh, "/d", tab_entry, &tab_n), COMPLETE_DIR_NONE);
    CHECK_EQ(tab_n, 0);
}

// --- the .part is another file by the time it is done -------------------------------------------

// Root copies into a user's directory. After a few pieces the user, with rights of their own
// alone, renames the directories so that <to>.part leads to something of root's.
static const fs_cred_t user_1000 = {.uid = 1000, .gid = 1000};
static const char *moved_in;        // its name in /home/u/stash, moved to <to>.part
static bool moved;

static void move_dirs(int step) {
    if (step != 3 || moved)
        return;
    moved = true;
    char from[64];
    snprintf(from, sizeof(from), "/home/u/stash/%s", moved_in);
    CHECK_EQ(fs_rename(&user_1000, from, "/home/u/stash/x.part", 0), FS_OK);
    CHECK_EQ(fs_rename(&user_1000, "/home/u/in", "/home/u/in.old", 0), FS_OK);
    CHECK_EQ(fs_rename(&user_1000, "/home/u/stash", "/home/u/in", 0), FS_OK);
    fs_file_t f;
    CHECK_EQ(fs_open(&f, &user_1000, "/home/u/in/x",
                     FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

static void copy_while_moved(const char *name, bool dir, unsigned mode, int cancel) {
    setup();
    char data[201], path[64];
    fill(data, 200);
    card_add("/big", false, data);
    card_add("/home", true, NULL);
    card_add("/home/u", true, NULL);
    card_add("/home/u/in", true, NULL);
    card_add("/home/u/stash", true, NULL);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/home/u", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/home/u/in", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/home/u/stash", 1000, 1000), FS_OK);
    snprintf(path, sizeof(path), "/home/u/stash/%s", name);
    card_add(path, dir, dir ? NULL : "of root");
    CHECK_EQ(fs_set_mode(&FS_ROOT, path, mode), FS_OK);
    fs_mem_read_max(1);
    tick = 5000;
    moved_in = name;
    moved = false;
    between = move_dirs;
    cancel_after = cancel;
    run("cp /big /home/u/in/x");
    between = NULL;
    cancel_after = 0;
    fs_mem_read_max(0);
    CHECK(moved);
    // What was moved there is as it was, and still there.
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/home/u/in/x.part", &st), FS_OK);
    CHECK_EQ(st.uid, 0);
    CHECK_EQ(st.gid, 0);
    CHECK_EQ(st.mode & 07777, mode);
    CHECK_EQ(st.kind, dir ? FS_KIND_DIR : FS_KIND_FILE);
}

TEST(cp_installs_only_the_part_it_wrote) {
    copy_while_moved("s", false, 0600, 0);
    CHECK(strstr(out, "another file is in the temporary file's place"));
    copy_while_moved("d", true, 0700, 0);
    CHECK(strstr(out, "another file is in the temporary file's place"));
    // Stopped: it isn't removed either.
    copy_while_moved("s", false, 0600, 5);
    CHECK(strstr(out, "partial copy left in /home/u/in/x.part: another file is in"));
}

TEST(a_temporary_is_installed_and_removed_only_as_itself) {
    setup();
    fs_file_t f;
    fs_id_t made;
    const char *why = NULL;
    CHECK_EQ(files_open_new(&f, &FS_ROOT, "/f.part", &made), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
    CHECK(!files_not_made(&FS_ROOT, "/f.part", &made));
    CHECK_EQ(files_open_new(&f, &FS_ROOT, "/f.part", &made), FS_EXIST);
    CHECK_EQ(fs_rename(&FS_ROOT, "/f.part", "/gone", 0), FS_OK);
    // Nothing there; then a directory; then another file.
    CHECK(files_not_made(&FS_ROOT, "/f.part", &made));
    CHECK(!files_remove_made(&sh, "cmd", &FS_ROOT, "/f.part", &made));
    CHECK(strstr(out, "cmd: /f.part: the temporary file is gone\n") != NULL);
    card_add("/f.part", true, NULL);
    CHECK(!files_remove_made(&sh, "cmd", &FS_ROOT, "/f.part", &made));
    CHECK(strstr(out, "cmd: /f.part is left: another file is in") != NULL);
    CHECK_EQ(fs_take_mode(&FS_ROOT, "/f.part", "/f", FS_MODE_FILE), FS_ISDIR);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/f.part", &st), FS_OK);
    CHECK_EQ(st.mode & 07777, 0755);
    CHECK_EQ(fs_remove(&FS_ROOT, "/f.part"), FS_OK);
    card_add("/f.part", false, "other");
    card_add("/f", false, "old");
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/f", 1000, 1000), FS_OK);
    CHECK_EQ(files_install_part(&sh, "cmd", "output", "/f.part", &made, "/f", true, FS_MODE_FILE,
                                &why),
             FILES_NOT_INSTALLED);
    CHECK_EQ(fs_stat(&FS_ROOT, "/f.part", &st), FS_OK);
    CHECK_EQ(st.uid, 0);
    CHECK(!strcmp(card_data("/f"), "old"));
    CHECK(!files_remove_made(&sh, "cmd", &FS_ROOT, "/f.part", &made));
    CHECK(card_has("/f.part"));
}

// chmod -R and chown -R over a tree that its user rearranges between two passes: the decoys are
// the user's own, mode 0777, under the names of what root then finds there.
static int move_at;             // the step before which the tree is changed (0: never)
static bool moved_tree;

static void move_tree(int step) {
    if (step != move_at || moved_tree)
        return;
    moved_tree = true;
    CHECK_EQ(fs_rename(&user_1000, "/u/tree", "/u/old", 0), FS_OK);
    CHECK_EQ(fs_rename(&user_1000, "/u/other", "/u/tree", 0), FS_OK);
}

static void tree_scene(bool dir) {
    setup();
    logged_all[0] = '\0';         // many runs: the log is filled by one test after another
    card_add("/u", true, NULL);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/u", 1000, 1000), FS_OK);
    static const char *const dirs[] = {"/u/tree", "/u/tree/w", "/u/other", "/u/other/w"};
    for (size_t i = 0; i < 4; i++)
        CHECK_EQ(fs_mkdir(&user_1000, dirs[i]), FS_OK);
    card_add("/u/tree/w/first", false, "a");
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/u/tree/w/first", 1000, 1000), FS_OK);
    if (dir)
        CHECK_EQ(fs_mkdir(&user_1000, "/u/tree/w/key"), FS_OK);
    else
        card_add("/u/tree/w/key", false, "b");
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/u/tree/w/key", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&user_1000, "/u/tree/w/key", 0777), FS_OK);
    // Root's, moved in by the user: a directory only within its parent, as `w/key` is.
    if (dir)
        card_add("/u/other/w/key", true, NULL);
    else
        card_add("/u/other/w/key", false, "root's");
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/u/other/w/key", dir ? 0700 : 0600), FS_OK);
}

static void changed_while_moved(const char *line, bool dir) {
    unsigned met = 0;
    for (int at = 2; at < 20; at++) {
        tree_scene(dir);
        move_at = at;
        moved_tree = false;
        between = move_tree;
        tick = 30000;           // one step of the walk a pass
        failed_calls = 0;
        run(line);
        between = NULL;
        tick = 1000;
        move_at = 0;
        if (!moved_tree)
            break;
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_ROOT, "/u/tree/w/key", &st), FS_OK);
        CHECK_EQ(st.uid, 0);
        // Left alone, or given what it would have been given had it been there from the start.
        CHECK_EQ(st.mode & 0077, 0);
        met += strstr(out, "changed meanwhile") != NULL;
    }
    CHECK(met > 0);             // some step falls between an entry read and its change
}

// Its owner changes a directory that lacks r or x: chmod opens a directory only to go inside.
TEST(chmod_changes_a_directory_it_cant_open) {
    static const char *const modes[] = {"600", "644", "300", "000"};
    for (size_t i = 0; i < 4; i++) {
        for (int r = 0; r < 2; r++) {
            setup();
            card_add("/u", true, NULL);
            card_add("/u/d", true, NULL);
            card_add("/u/d/s", true, NULL);
            card_add("/u/d/s/f", false, "x");
            static const char *const all[] = {"/u/d/s/f", "/u/d/s", "/u/d", "/u"};
            for (size_t k = 0; k < 4; k++)
                CHECK_EQ(fs_set_owner(&FS_ROOT, all[k], 1000, 1000), FS_OK);
            CHECK_EQ(fs_set_mode(&user_1000, "/u/d/s", (unsigned)strtoul(modes[i], NULL, 8)),
                     FS_OK);
            CHECK_EQ(fs_set_mode(&user_1000, "/u/d", (unsigned)strtoul(modes[i], NULL, 8)), FS_OK);
            sh.login_uid = 1000;
            sh.io = &io_ssh_files;
            failed_calls = 0;
            run(r ? "chmod -R u+rwX /u/d" : "chmod 755 /u/d");
            CHECK_OUT("");
            CHECK_EQ(failed_calls, 0);
            fs_stat_t st;
            CHECK_EQ(fs_stat(&FS_ROOT, "/u/d", &st), FS_OK);
            CHECK_EQ(st.mode & 0700, 0700);
            if (r) {
                CHECK_EQ(fs_stat(&FS_ROOT, "/u/d/s", &st), FS_OK);
                CHECK_EQ(st.mode & 0700, 0700);
                CHECK_EQ(fs_stat(&FS_ROOT, "/u/d/s/f", &st), FS_OK);
                CHECK(st.mode & 0600);
            }
        }
    }
    // Shut above the directory, not at it: said once for each, as before.
    setup();
    card_add("/u", true, NULL);
    card_add("/u/s", true, NULL);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/u", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/u/s", 1000, 1000), FS_OK);
    sh.login_uid = 1000;
    sh.io = &io_ssh_files;
    run("chmod -R u-x /u");
    CHECK_OUT("chmod: /u/s: permission denied\n");
    // A change that still leaves it shut is made, and said once.
    setup();
    card_add("/u", true, NULL);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/u", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/u", 0000), FS_OK);
    sh.login_uid = 1000;
    sh.io = &io_ssh_files;
    failed_calls = 0;
    run("chmod -R u+r /u");
    CHECK_OUT("chmod: /u: permission denied\n");
    CHECK_EQ(failed_calls, 1);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_ROOT, "/u", &st), FS_OK);
    CHECK_EQ(st.mode & 07777, 0400);
    // Another's: left as it is.
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/u", 1001, 1001), FS_OK);
    run("chmod -R u+rwx /u");
    CHECK_OUT("chmod: /u: permission denied\n");
    CHECK_EQ(fs_stat(&FS_ROOT, "/u", &st), FS_OK);
    CHECK_EQ(st.mode & 07777, 0400);
}

TEST(a_recursive_change_is_worked_out_from_what_is_there) {
    for (int dir = 0; dir < 2; dir++) {
        changed_while_moved("chown -R :alice /u/tree", dir);
        changed_while_moved("chmod -R go-w /u/tree", dir);
        changed_while_moved("chmod -R g+X,o-w /u/tree", dir);
    }
}

// Reading names only changes nothing about who may list: the layer refuses the directory at
// opendir, without read or without search permission.
TEST(plain_ls_of_a_directory_without_permission) {
    setup();
    card_add("/r", true, NULL);
    card_add("/r/f", false, "x");
    card_add("/x", true, NULL);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/r", 0744), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/x", 0711), FS_OK);
    sh.login_uid = 1000;
    run("ls /r");
    CHECK_OUT("ls: /r: permission denied\n");
    run("ls /x");
    CHECK_OUT("ls: /x: permission denied\n");
}

// A listing that shows names only reads no inode: a card read for nearly every entry, on the
// card (#1335). The RAM disk under the ext4 twin counts them, with a Pico 2 W's 8 cache blocks.
#ifdef SOS_EXT4_TWIN_TEST
static void tab_count(const char *name, bool is_dir, void *arg) {
    (void)name;
    (void)is_dir;
    ++*(int *)arg;
}

// The card reads `line` takes, with the directory's blocks pushed out of the cache first. A NULL
// line is Tab in /d.
static uint64_t reads_of(const char *line) {
    run("ls -l /other");
    uint64_t before = fs_mem_ext4_reads();
    if (line) {
        run(line);
    } else {
        int n = 0;
        CHECK_EQ(shell_list_dir(&sh, "/d", tab_count, &n), COMPLETE_DIR_ALL);
        CHECK_EQ(n, 200);
    }
    return fs_mem_ext4_reads() - before;
}

TEST(plain_ls_and_tab_read_names_only) {
    setup();
    card_add("/d", true, NULL);
    card_add("/other", true, NULL);
    for (int i = 0; i < 200; i++) {
        char p[32];
        snprintf(p, sizeof(p), "/d/f%04d", i);
        card_add(p, false, "");
        snprintf(p, sizeof(p), "/other/f%04d", i);
        card_add(p, false, "");
    }
    CHECK_EQ(fs_sync_all(), FS_OK);
    // 2 and 143 when written: well apart, so that a change of lwext4's doesn't fail this.
    CHECK(reads_of("ls /d") < 20);
    CHECK(reads_of("ls -a -h -1 /d") < 20);
    CHECK(reads_of(NULL) < 20);
    CHECK(reads_of("ls -l /d") > 100);
    CHECK(reads_of("ls -F /d") > 100);       // the marks need each file's mode
}
#endif

// --- cp -r ---------------------------------------------------------------------------------------

static void cp(const char *line) {
    failed_calls = 0;
    run(line);
}

static void cp_tree_card(void) {
    setup();
    card_add("/s", true, NULL);
    card_add("/s/a", false, "aa");
    card_add("/s/d", true, NULL);
    card_add("/s/d/b", false, "bbb");
    card_add("/s/d/empty", true, NULL);
}

static unsigned mode_of(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK ? st.mode & 0777u : 0;
}

TEST(cp_r_copies_a_tree) {
    cp_tree_card();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s/a", 0755), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s/d", 0700), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s/d/empty", 0577), FS_OK);
    cp("cp -r s new");                             // new isn't there: it is the copy
    CHECK(strstr(out, "s: copied 2 files and 3 directories, 5 bytes in ") == out);
    CHECK(!strstr(out, "not all") && failed_calls == 0);
    CHECK(card_is("/new/a", "aa") && card_is("/new/d/b", "bbb") && card_has("/new/d/empty"));
    CHECK(card_is("/s/a", "aa") && !card_has("/new/a.part"));
    CHECK_EQ(mode_of("/new"), 0755);
    CHECK_EQ(mode_of("/new/a"), 0755);
    CHECK_EQ(mode_of("/new/d"), 0700);
    CHECK_EQ(mode_of("/new/d/empty"), 0555);        // as a file's: less group's and others' write
    cp("cp -R s/ new");                            // new is there: into it
    CHECK(card_is("/new/s/d/b", "bbb") && failed_calls == 0);
    cp("cp -r s/d s/a new/d");                     // several, a file among them; new/d is there
    CHECK(card_is("/new/d/d/b", "bbb") && card_is("/new/d/a", "aa") && failed_calls == 0);
    CHECK(strstr(out, "s/d: copied 1 file and 2 directories, 3 bytes in ") == out);
    cp("cp -r s/a one");                           // a file with -r is a file
    CHECK(card_is("/one", "aa") && !strncmp(out, "copied 2 bytes in ", 18));
    cp("cp s two");
    CHECK_OUT("cp: s: is a directory (-r copies it)\n");
    CHECK(!card_has("/two") && failed_calls == 1);
}

TEST(cp_r_merges_and_replaces) {
    cp_tree_card();
    card_add("/t", true, NULL);
    card_add("/t/a", false, "old");
    card_add("/t/keep", false, "k");
    card_add("/t/d", true, NULL);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/t/d", 0711), FS_OK);
    cp("cp -r s/. t");                             // what is in s, into t itself
    CHECK(card_is("/t/a", "aa") && card_is("/t/keep", "k") && card_is("/t/d/b", "bbb") && !card_has("/t/s"));
    CHECK_EQ(mode_of("/t/d"), 0711);                // it was there: its own
    CHECK_EQ(failed_calls, 0);
    cp("cp -r s/d/.. u");                          // not there: the same
    CHECK(card_is("/u/a", "aa") && failed_calls == 0);
    // A directory never replaces a file, nor a file a directory; the rest goes on.
    setup();
    cp_tree_card();
    card_add("/t", true, NULL);
    card_add("/t/s", true, NULL);
    card_add("/t/s/a", true, NULL);
    card_add("/t/s/d", false, "file");
    cp("cp -r s t");
    CHECK(strstr(out, "cp: /t/s/a: is a directory\n") && strstr(out, "cp: /t/s/d: not a directory\n"));
    CHECK(strstr(out, "s: copied 0 files and 1 directory, 0 bytes in ") && strstr(out, "; not all of it\n"));
    CHECK(card_is("/t/s/d", "file") && failed_calls == 2);
    card_add("/f", false, "f");
    cp("cp -r s f");
    CHECK(strstr(out, "cp: /f: not a directory\n") && card_is("/f", "f"));
}

TEST(cp_r_never_copies_a_directory_into_itself) {
    static const char *const lines[] = {"cp -r s s/new", "cp -r s s/d", "cp -r s s", "cp -r s/d/.. s/d", "cp -r s/. s/d",
                                        "cp -r . s", "cp -r / s", "cp -r s s/d/../new", "cp -r s/../s s/d/empty/x"};
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        cp_tree_card();
        cp(lines[i]);
        CHECK(strstr(out, "itself\n") || strstr(out, "are the same\n"));
        CHECK(!strstr(out, ": copied ") && failed_calls == 1);
        CHECK(!card_has("/s/new") && !card_has("/s/s") && !card_has("/s/d/s") && !card_has("/s/d/a") &&
              !card_has("/s/d/empty/x"));
    }
}

// Another shell renames directories while the copy runs, at every step it could: the copy ends, and nothing
// is copied into what is being copied.
static const char *move_from, *move_to;
static int rename_at;
static void move_dir(int step) {
    if (step == rename_at)
        (void)fs_rename(&FS_SYSTEM, move_from, move_to, 0);
}

TEST(cp_r_ends_when_directories_are_renamed_meanwhile) {
    static const char *const moves[][2] = {
        {"/t", "/s/d/t"}, {"/t/s", "/s/d/t"}, {"/s", "/t/s2"}, {"/s", "/t/s/d2"}, {"/s/d", "/t/s/z"}, {"/s/d", "/s/e"}};
    for (size_t m = 0; m < sizeof(moves) / sizeof(moves[0]); m++)
        for (rename_at = 1; rename_at < 40; rename_at++) {
            cp_tree_card();
            card_add("/t", true, NULL);
            move_from = moves[m][0];
            move_to = moves[m][1];
            tick = 30000;                           // one thing a step
            between = move_dir;
            cp("cp -r s t");
            between = NULL;
            CHECK(job_steps < 200);
            CHECK(strstr(out, "s: ") != NULL);
            CHECK_EQ(fs_mem_dirs_open(NULL), 0);
            CHECK(!card_has("/s/d/t/s/d/t") && !card_has("/t/s/d2/d2"));
        }
}

// The mode a made directory gets at the end is for that one, not for another that has its name by then.
static void swap_dir(int step) {
    if (step != rename_at)
        return;
    (void)fs_rename(&FS_SYSTEM, "/t/s/d", "/t/gone", 0);
    (void)fs_rename(&FS_SYSTEM, "/t/s/own", "/t/s/d", 0);
}

TEST(cp_r_gives_no_other_directory_the_mode) {
    int refused = 0;
    for (rename_at = 1; rename_at < 40; rename_at++) {
        cp_tree_card();
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s/d", 0555), FS_OK);
        card_add("/t", true, NULL);
        card_add("/t/s", true, NULL);
        card_add("/t/s/own", true, NULL);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/t/s/own", 0700), FS_OK);
        tick = 30000;                               // one thing a step
        between = swap_dir;
        cp("cp -r s t");
        between = NULL;
        const bool made = card_has("/t/gone"), left = card_has("/t/s/own");
        if (made && !left) {
            CHECK_EQ(mode_of("/t/s/d"), 0700);
            refused += strstr(out, "t/s/d: changed meanwhile: its mode is left as it is") != NULL && failed_calls;
        } else {
            CHECK_EQ(mode_of("/t/s/d"), left ? 0555 : 0700);
        }
    }
    CHECK(refused > 0);
}

TEST(cp_r_says_what_it_leaves_out_and_goes_on) {
    cp_tree_card();
    card_add("/s/zz", true, NULL);
    card_add("/s/zz/in", false, "x");
    card_add("/home", true, NULL);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/home", 0777), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s/a", 0600), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s/zz", 0700), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/s/d", 0555), FS_OK);     // no write for its owner: given last
    sh.login_uid = 1000;
    cp("cp -r s home");
    CHECK(strstr(out, "cp: /s/a: permission denied\n") && strstr(out, "cp: /s/zz: permission denied\n"));
    CHECK(strstr(out, "s: copied 1 file and 3 directories, 3 bytes in ") && strstr(out, "; not all of it\n"));
    CHECK_EQ(failed_calls, 2);
    CHECK(card_is("/home/s/d/b", "bbb") && !card_has("/home/s/a") && !card_has("/home/s/zz"));
    CHECK_EQ(mode_of("/home/s/d"), 0555);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/home/s/d/b", &st), FS_OK);
    CHECK_EQ(st.uid, 1000);                         // the copier's
    // Someone's .part in the way is left alone, and named by its path.
    cp_tree_card();
    card_add("/t", true, NULL);
    card_add("/t/a.part", false, "mine");
    cp("cp -r s/. t");
    CHECK(strstr(out, "cp: /t/a.part: exists (move or remove it)\n"));
    CHECK(card_is("/t/a.part", "mine") && !card_has("/t/a") && card_is("/t/d/b", "bbb") && failed_calls == 1);
    // Two sources with one name: their directories merge, a file isn't written twice.
    cp_tree_card();
    card_add("/q", true, NULL);
    card_add("/q/s", true, NULL);
    card_add("/q/s/a", false, "second");
    card_add("/q/s/c", false, "c");
    card_add("/t", true, NULL);
    cp("cp -r s q/s t");
    CHECK(strstr(out, "cp: /q/s/a: will not overwrite just-created /t/s/a\n"));
    CHECK(card_is("/t/s/a", "aa") && card_is("/t/s/c", "c") && failed_calls == 1);
}

// However many files came before.
TEST(cp_r_keeps_what_it_made_after_many_files) {
    setup();
    card_add("/pad", true, NULL);
    char name[32];
    for (int i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "/pad/%d", i);
        card_add(name, false, "p");
    }
    static const char *const dirs[] = {"/x", "/x/s", "/y", "/y/s", "/t"};
    for (int i = 0; i < 5; i++)
        card_add(dirs[i], true, NULL);
    card_add("/x/s/same", false, "first");
    card_add("/y/s/same", false, "second");
    cp("cp -r pad x/s y/s t");
    CHECK(strstr(out, "cp: /y/s/same: will not overwrite just-created /t/s/same\n") && failed_calls == 1);
    CHECK(card_is("/t/s/same", "first") && card_is("/t/pad/299", "p"));
    const size_t had = files_free;
    files_free = HEAP_RESERVE + 1024;               // no room to keep more: it stops, never goes on unprotected
    cp("cp -r pad x/s y/s t");
    files_free = had;
    CHECK(strstr(out, ": out of memory\n") && strstr(out, "cp: pad: stopped (out of memory): copied 256 files"));
    CHECK(strstr(out, "cp: stopped (out of memory): 2 sources not reached\n") && card_is("/t/s/same", "first"));
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
}

TEST(cp_r_stopped_at_any_step_leaves_whole_files) {
    int stopped = 0, n;
    for (n = 1; n < 200; n++) {
        cp_tree_card();
        fs_mem_read_max(1);
        tick = 30000;
        cancel_after = n;
        cp("cp -r s t");
        cancel_after = 0;
        CHECK(!card_has("/t/a.part") && !card_has("/t/d/b.part"));
        CHECK(!card_has("/t/a") || card_is("/t/a", "aa"));
        CHECK(!card_has("/t/d/b") || card_is("/t/d/b", "bbb"));
        CHECK_EQ(fs_mem_dirs_open(NULL), 0);
        if (failed_calls == 0)
            break;
        CHECK(strstr(out, "cp: s: stopped (Ctrl-C): copied ") && strstr(out, "; not all of it\n"));
        stopped++;
    }
    CHECK(n < 200 && stopped > 8);
    fs_mem_read_max(0);
    cp_tree_card();                                 // the card changes: nothing is deleted on the new one
    fs_mem_read_max(1);
    tick = 5000;
    swap_at_read = 2;
    cp("cp -r s t");
    CHECK(strstr(out, FILES_CARD_CHANGED) != NULL && strstr(out, "removed") == NULL && failed_calls > 0);
    fs_mem_read_max(0);
}

TEST(cp_r_has_the_walks_limits_and_the_paths) {
    setup();
    longtree_t t;
    longtree_worst(&t);                             // sources at 511 bytes, one name past that
    cp("cp -r /t /u");
    CHECK(strstr(out, ": path too long\n") && strstr(out, "; not all of it\n") && failed_calls == 1);
    CHECK_EQ(fs_mem_dirs_open(NULL), 0);
    room = (longtree_room_t){0};
    setup();
    longtree_deep(130, 126);
    cp("cp -r /t /");                              // the same directory
    CHECK(strstr(out, "are the same\n"));
    cp("cp -r /t /u");                             // 128 deep, short names: the copy's paths reach 253 at 125
    CHECK(strstr(out, ": path too long\n") || strstr(out, ": too many directories deep\n"));
    CHECK(failed_calls >= 1);
}

TEST(cp_r_stops_at_a_full_card) {
    static const fs_mem_op_t full[] = {FS_MEM_WRITE, FS_MEM_MKDIR, FS_MEM_RENAME};
    for (int i = 0; i < 3; i++) {                   // wherever it shows, and no later source is begun
        cp_tree_card();
        card_add("/q", true, NULL);
        card_add("/q/z", false, "z");
        card_add("/t", true, NULL);
        fs_mem_fail_from(full[i], 1, FS_NOSPC);
        cp("cp -r s q t");
        fs_mem_fail_from(full[i], 0, FS_OK);
        const char *first = strstr(out, "the card is full\n");
        CHECK(first && !strstr(first + 1, "the card is full\n"));
        CHECK(strstr(out, "cp: s: stopped (the card is full): copied "));
        CHECK(strstr(out, "cp: stopped (the card is full): 1 source not reached\n") && !card_has("/t/q"));
        CHECK_EQ(fs_mem_dirs_open(NULL), 0);
    }
    cp_tree_card();
    card_add("/s/d/big", false, "0123456789012345678901234567890123456789");
    fs_mem_fail(FS_MEM_WRITE, 1, FS_NOSPC);
    cp("cp -r s t");
    CHECK(strstr(out, ": the card is full\n") && strstr(out, "cp: s: stopped (the card is full): copied "));
    CHECK(failed_calls >= 1);
    CHECK(!card_has("/t/a.part") && !card_has("/t/d/b.part") && !card_has("/t/d/big.part"));
}

// The input of gzip and gunzip goes if it is the file that was read, and as it was then.
TEST(a_file_is_removed_only_as_it_was_seen) {
    for (int what = 0; what < 6; what++) {
        setup();
        const fs_time_t then = { 1700000000, 5 };
        CHECK_EQ(fs_mem_put("/in", "text", 4), FS_OK);
        CHECK_EQ(fs_set_times(&FS_SYSTEM, "/in", then), FS_OK);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_ROOT, "/in", &st), FS_OK);
        const files_seen_t seen = { st.id, st.size, st.mtime };
        fs_time_t date = then;
        switch (what) {
        case 1:                             // longer, of the same date
            CHECK_EQ(fs_mem_put("/in", "text and more", 13), FS_OK);
            break;
        case 2: date.sec++; break;           // another text as long
        case 3: date.nsec++; break;
        case 4:                             // another file, as long and of the same date
            CHECK_EQ(fs_rename(&FS_ROOT, "/in", "/away", 0), FS_OK);
            CHECK_EQ(fs_mem_put("/in", "TEXT", 4), FS_OK);
            break;
        case 5:
            CHECK_EQ(fs_rename(&FS_ROOT, "/in", "/away", 0), FS_OK);
            break;
        }
        if (what != 5)
            CHECK_EQ(fs_set_times(&FS_SYSTEM, "/in", date), FS_OK);
        CHECK_EQ(files_remove_same(&FS_ROOT, "/in", &seen), what == 0 ? FS_OK : what == 5 ? FS_NOENT : FS_REVOKED);
        CHECK_EQ(fs_stat(&FS_ROOT, "/in", &st), what == 0 || what == 5 ? FS_NOENT : FS_OK);
    }
}

TEST_MAIN(
    RUN(a_recursive_change_is_worked_out_from_what_is_there);
    RUN(chmod_changes_a_directory_it_cant_open);
    RUN(cp_installs_only_the_part_it_wrote);
    RUN(a_temporary_is_installed_and_removed_only_as_itself);
    RUN(plain_ls_of_a_directory_without_permission);
#ifdef SOS_EXT4_TWIN_TEST
    RUN(plain_ls_and_tab_read_names_only);
#endif
    RUN(the_commands_change_a_protected_path_as_the_console);
    RUN(a_colon_or_a_control_character_is_a_names_byte);
    RUN(cp_says_whether_the_partial_copy_went);
    RUN(a_trailing_slash_means_a_directory);
    RUN(a_trailing_slash_on_a_directory_is_taken);
    RUN(tab_lists_a_directory_through_the_layer);
    RUN(file_command_errors_are_messages);
    RUN(shared_refusals_are_messages_and_fail_the_command);
    RUN(files_commands_follow_the_table_rule);
    RUN(table_check_finds_the_entry_that_breaks_the_rule);
    RUN(cat_takes_a_quoted_or_escaped_name_with_a_space);
    RUN(cat_takes_files);
    RUN(cat_short_of_memory_says_so);
    RUN(cat_prints_several_files_and_goes_on_past_a_missing_one);
    RUN(cat_reads_a_block_at_a_time);
    RUN(cat_with_part_of_a_block_unwritten);
    RUN(file_forms_over_several_files);
    RUN(cp_and_mv_take_two_words_with_spaces);
    RUN(cp_into_a_directory_with_a_space);
    RUN(mv_replaces_a_file_unless_n);
    RUN(mv_several_into_a_directory_replaces_the_names_there);
    RUN(mv_several_of_one_name_keeps_both);
    RUN(mv_replaces_no_directory_and_no_file_by_one);
    RUN(mv_that_fails_leaves_both_files);
    RUN(a_dotdot_after_what_is_no_directory_is_refused);
    RUN(mv_by_root_or_the_owner_replaces_a_file_another_only_reads);
    RUN(mv_on_a_full_card_leaves_whole_files);
    RUN(mv_replaces_by_the_directorys_permission);
    RUN(cd_alone_goes_home);
    RUN(cd_takes_one_word);
    RUN(mkdir_makes_each_directory);
    RUN(a_root_shells_changes_to_protected_paths_are_recorded);
    RUN(the_record_of_a_root_shells_changes_names_the_session_and_leaves_others_out);
    RUN(ls_takes_paths);
    RUN(ls_sorts_by_time_and_size);
    RUN(unknown_options_are_refused);
    RUN(mkdir_p_makes_what_is_missing);
    RUN(rm_f_says_nothing_of_what_is_missing);
    RUN(cat_reads_a_pipe);
    RUN(a_line_that_adds_to_the_file_it_reads_ends);
    RUN(chmod_parses_octal_and_symbolic_modes);
    RUN(ls_long_shows_mode_owner_and_group);
    RUN(chmod_changes_modes_for_the_owner_and_root);
    RUN(a_change_of_a_gate_is_recorded);
    RUN(chown_is_roots_and_refuses_an_open_file);
    RUN(chmod_and_chown_reach_511_bytes_and_say_what_is_past_it);
    RUN(chmod_and_chown_say_what_is_too_many_directories_deep);
    RUN(chmod_and_chown_wait_for_room_for_their_longest_line);
    RUN(chmod_and_chown_refuse_a_typed_path_of_256_bytes);
    RUN(cp_gives_a_new_copy_the_sources_mode_and_keeps_a_replaced_ones);
    RUN(ls_lists_several_paths);
    RUN(missing_names_take_a_step_each);
    RUN(ls_shows_the_saved_zone);
    RUN(ls_h_shows_sizes_in_units);
    RUN(ls_lists_what_it_read_before_an_error);
    RUN(ls_stopped_at_any_step_gives_everything_back);
    RUN(ls_shows_the_year_of_an_old_or_future_date);
    RUN(ls_shows_a_file_being_written);
    RUN(ls_hides_dot_names_and_marks_kinds);
    RUN(ls_makes_columns_on_a_terminal);
    RUN(ls_columns_fit_utf8_names);
    RUN(ls_sorts_a_directory_in_parts_when_memory_is_short);
    RUN(redirect_syncs_the_file_once_a_second_and_not_before);
    RUN(a_stalled_stream_is_synced_by_the_tick_within_a_second);
    RUN(tee_ends_once_when_the_ticks_sync_fails);
    RUN(tee_ends_once_when_the_sync_fails);
    RUN(a_typed_redirect_writes_the_file_and_dates_it);
    RUN(cp_syncs_a_long_copy_once_a_second);
    RUN(cp_fails_when_the_sync_fails);
    RUN(cp_stops_when_the_card_changes_and_deletes_nothing);
    RUN(holds_from_an_older_card_no_longer_count);
    RUN(tee_after_the_card_changed_opens_nothing);
    RUN(echo_and_pwd_still_get_the_joined_text);
    RUN(install_puts_the_part_in_place);
    RUN(install_refuses_without_replace_or_onto_a_directory);
    RUN(install_keeps_the_part_while_the_old_file_is_open);
    RUN(install_keeps_the_part_when_the_old_file_is_someone_elses);
    RUN(install_takes_the_old_files_owner_and_mode_first);
    RUN(install_fails_and_leaves_the_old_file);
#ifndef SOS_EXT4_TWIN_TEST
    RUN(cp_over_a_file_stopped_at_any_step_leaves_it_whole);
    RUN(cp_over_a_file_with_any_call_failing_leaves_it_whole);
#else
    RUN(cp_over_a_file_cut_by_the_power_at_any_write_leaves_it_whole);
#endif
    RUN(cp_keeps_the_old_destination_and_never_clobbers_a_part);
    RUN(files_cred_follows_the_write_rule);
    RUN(a_credential_carries_the_users_groups);
    RUN(make_dirs_makes_as_its_cred);
    RUN(sync_if_due_syncs_a_layer_handle_once_a_second);
    RUN(cp_r_copies_a_tree);
    RUN(cp_r_merges_and_replaces);
    RUN(cp_r_never_copies_a_directory_into_itself);
    RUN(cp_r_ends_when_directories_are_renamed_meanwhile);
    RUN(cp_r_gives_no_other_directory_the_mode);
    RUN(cp_r_says_what_it_leaves_out_and_goes_on);
    RUN(cp_r_keeps_what_it_made_after_many_files);
    RUN(cp_r_stopped_at_any_step_leaves_whole_files);
    RUN(cp_r_has_the_walks_limits_and_the_paths);
    RUN(cp_r_stops_at_a_full_card);
    RUN(a_file_is_removed_only_as_it_was_seen);
)
