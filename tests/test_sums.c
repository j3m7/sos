// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/sums.c: sha1sum, sha256sum and sha512sum run from typed lines the
// way the shell runs them, with wolfCrypt built for the host. sums.c reads through the file layer
// (src/fs), here over its card in memory (src/fs/fs_mem.c, an ext4 card as the ext4 backend
// shows it), opened to read only and never written, listed or changed. Digests against FIPS 180
// vectors; -c with each result, names relative to the list, --ignore-missing, waiting for output
// room, Ctrl-C, and the files released at the end. The SHA-256 block (files/sha256hw.c over
// tests/fake_sha256.c) is taken by "someone else" unless a test frees it, so most tests hash
// with wolfCrypt as before; the block's own tests check sha256sum uses it when free, only for
// SHA-256, and releases it on every end.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include "core/loopwake.h"
#include "fake_sha256.h"

#include "pico/stdlib.h"

#include "core/log.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/sums.h"
#include "files/sums_parse.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "shell/shell.h"
#include "shell/words.h"
#include "test.h"

// --- the layer's card in memory (src/fs/fs_mem.c) ------------------------------------------------

static void card_put(const char *path, const char *data, size_t len) {
    CHECK_EQ(fs_mem_put(path, data, len), FS_OK);
}

// A file with `text`, or for NULL a directory.
static void card_add(const char *path, const char *text) {
    if (text)
        card_put(path, text, strlen(text));
    else
        CHECK_EQ(fs_mkdir(&FS_ROOT, path), FS_OK);
}

static uint64_t now, tick = 1000;

uint64_t time_us_64(void) {
    return now += tick;
}

// The card is read only to sums: what it never calls (a write, a listing, a change), and how
// many times it called each before a command, so that run() sees none was made.
static const fs_mem_op_t not_reached[] = {
    FS_MEM_WRITE, FS_MEM_TRUNCATE, FS_MEM_SYNC, FS_MEM_OPENDIR, FS_MEM_READDIR, FS_MEM_CLOSEDIR,
    FS_MEM_MKDIR, FS_MEM_REMOVE, FS_MEM_RENAME, FS_MEM_SET_TIMES, FS_MEM_SET_MODE,
    FS_MEM_SET_OWNER,
};
#define NOT_REACHED (sizeof(not_reached) / sizeof(not_reached[0]))

// --- what sums.c uses from files.c and sdcard.c --------------------------------------------------

static int holders;

files_hold_t files_hold(void) {
    holders++;
    return 7;                           // a token: given back unchanged
}

void files_release(files_hold_t hold) {
    CHECK_EQ(hold, 7);
    holders--;
}

// files.c's rule (FS_ROOT for a root shell, else FS_USER), and which shell asked last.
static int cred_calls;
static const shell_t *cred_shell;

const fs_cred_t *files_cred(const shell_t *s) {
    cred_calls++;
    cred_shell = s;
    return shell_is_root(s) ? &FS_ROOT : &FS_USER;
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

// --- a shell: its output, and jobs stepped to the end --------------------------------------------

static char out[16384];
static size_t out_len;
static int space = 1024;        // shell_write_space()
static int steps, cancel_at;    // cancel_at: Ctrl-C before this step (0: never)
static int cd_at;               // sh->cwd becomes "/" before this step (a `cd` meanwhile)
static int swap_at;             // the card is pulled and one put back before this step (#446)

bool files_card_changed(files_card_t c) {
    (void)c;
    return swap_at && steps >= swap_at;
}

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    if (out_len + len >= sizeof(out))
        len = sizeof(out) - 1 - out_len;
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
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

int shell_write_space(shell_t *sh) {
    (void)sh;
    return space;
}

// As shell_core.c's: no more is asked for than the output offers when empty (space_max).
static int space_max = 1024;

bool shell_has_room(shell_t *s, int need) {
    return shell_write_space(s) >= (need < space_max ? need : space_max);
}

// Messages reach the terminal too (out, in order with the output), and are also kept apart in
// err, so a test can tell them from output.
static char err[4096];
static size_t err_len;

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    shell_write(s, buf, len);           // on the terminal, among the output
    if (err_len + len >= sizeof(err))
        len = sizeof(err) - 1 - err_len;
    memcpy(err + err_len, buf, len);
    err_len += len;
    err[err_len] = '\0';
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_ewrite(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

// The pipe into the command: `in_data` comes `in_chunk` bytes a read, with a read that finds
// nothing yet between pieces (as when the writer is slower), then the end, or a failure when
// `in_fails`.
static const char *in_data;
static size_t in_len, in_pos, in_chunk = 1000;
static bool in_piped, in_fails, in_gap;
static int failed_calls, empty_reads;
static bool failed_cut;                     // ... one of them before its output's end

bool shell_input_piped(const shell_t *s) {
    (void)s;
    return in_piped;
}

int shell_read_in(shell_t *s, void *buf, size_t len) {
    (void)s;
    if (!in_piped)
        return SHELL_IN_END;
    if (in_pos == in_len)
        return in_fails ? SHELL_IN_FAILED : SHELL_IN_END;
    in_gap = !in_gap;
    if (in_gap) {
        empty_reads++;
        return 0;
    }
    size_t n = in_len - in_pos;
    if (n > in_chunk)
        n = in_chunk;
    if (n > len)
        n = len;
    memcpy(buf, in_data + in_pos, n);
    in_pos += n;
    return (int)n;
}

void shell_job_failed(shell_t *s) {
    failed_calls++;
    failed_cut |= !s->job.whole;
}

static void pipe_in(const char *data, size_t len, bool fails) {
    in_data = data;
    in_len = len;
    in_pos = 0;
    in_piped = true;
    in_fails = fails;
    in_gap = false;
    failed_calls = empty_reads = 0;
}

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    for (steps = 1;; steps++) {
        if (cancel_at && steps == cancel_at) {
            CHECK(!step(sh, arg, true));
            return;
        }
        if (cd_at && steps == cd_at)
            strcpy(sh->cwd, "/");
        if (!step(sh, arg, false))
            return;
        if (steps >= 100000) {      // a job that never ends: one failure, not one a step
            CHECK(!"the job never ended");
            return;
        }
    }
}

static const shell_io_t io_console = {.name = "console", .console = true};
static shell_t sh;

static void run(const char *line) {
    char buf[SHELL_LINE_MAX + 1];
    words_t w;
    snprintf(buf, sizeof(buf), "%s", line);
    out_len = 0;
    out[0] = '\0';
    err_len = 0;
    err[0] = '\0';
    CHECK(words_split(buf, &w) == NULL);
    unsigned before[NOT_REACHED];
    for (size_t i = 0; i < NOT_REACHED; i++)
        before[i] = fs_mem_calls(not_reached[i]);
    for (const shell_cmd_t *c = sums_commands; c->name; c++)
        if (!strcmp(w.v[0], c->name)) {
            c->runv(&sh, w.n, w.v);
            CHECK_EQ(holders, 0);           // released at the end
            CHECK_EQ(fs_mem_open_files(), 0);
            CHECK(!fake_sha256.locked);     // the block released too
            CHECK_EQ(fs_mem_write_opens(), 0);          // every open to read only
            for (size_t i = 0; i < NOT_REACHED; i++)    // nothing written, listed or changed
                CHECK_EQ(fs_mem_calls(not_reached[i]), before[i]);
            return;
        }
    CHECK(!"no such command");
}

#define CHECK_OUT(expected) do {                                                            \
        CHECK(!strcmp(out, (expected)));                                                    \
        if (strcmp(out, (expected)))                                                        \
            fprintf(stderr, "  output: \"%s\"\n  wanted: \"%s\"\n", out, (expected));       \
    } while (0)

#define ABC1   "a9993e364706816aba3e25717850c26c9cd0d89d"
#define ABC256 "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
#define ABC512 "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a" \
               "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"
#define EMPTY256 "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
#define MILLION256 "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"

static void setup(void) {
    fs_mem_reset();                     // an empty card, no failure set
    fs_init(&fs_mem_backend);    // the layer forgets every handle
    cred_calls = 0;
    cred_shell = NULL;
    holders = 0;
    space = space_max = 1024;
    cancel_at = cd_at = 0;
    swap_at = 0;
    tick = 1000;
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
    fake_sha256_reset();
    fake_sha256.taken = true;           // wolfCrypt, unless a test frees the block
    card_add("/abc", "abc");
    card_add("/empty", "");
    card_add("/apps", NULL);
    card_add("/apps/abc", "abc");
}

// --- the table ----------------------------------------------------------------------------------

TEST(commands_follow_the_table_rule) {
    const shell_cmd_t *const tables[] = {sums_commands, NULL};
    CHECK(shell_tables_check(tables) == NULL);
    int n = 0;
    for (const shell_cmd_t *c = sums_commands; c->name; c++, n++)
        CHECK(c->runv && (c->flags & SHELL_PATH) && (c->flags & SHELL_STDIN));
    CHECK_EQ(n, 3);
}

// --- printing -----------------------------------------------------------------------------------

TEST(each_algorithm_prints_the_fips_vector) {
    setup();
    run("sha1sum abc");
    CHECK_OUT(ABC1 "  abc\n");
    run("sha256sum abc");
    CHECK_OUT(ABC256 "  abc\n");
    run("sha512sum abc");
    CHECK_OUT(ABC512 "  abc\n");
    run("sha256sum empty");
    CHECK_OUT(EMPTY256 "  empty\n");
}

// A card pulled and put back between files (#446): the rest aren't opened on the new card.
TEST(a_card_change_stops_the_files_still_to_hash) {
    setup();
    tick = 4000;                    // a few reads a step: the files in more than one
    strcpy(sh.cwd, "/apps");
    run("sha256sum abc ../abc /abc");
    int all = steps;
    CHECK(all >= 2);
    setup();
    tick = 4000;
    strcpy(sh.cwd, "/apps");
    swap_at = 2;
    run("sha256sum abc ../abc /abc");
    CHECK(strstr(out, "sha256sum: stopped: the card changed\n") != NULL);
    CHECK(strstr(out, "  /abc\n") == NULL);
    CHECK_EQ(holders, 0);
}

// The names are relative to the directory the command started in, not to one a `cd` gives the
// shell while a background job hashes the first files.
TEST(later_names_keep_the_starting_directory) {
    setup();
    tick = 4000;                    // a few reads a step: the files in more than one
    card_add("/apps/only", "abc");
    strcpy(sh.cwd, "/apps");
    cd_at = 2;
    run("sha256sum abc abc only");
    CHECK(steps >= 2);
    CHECK(strstr(out, "  only\n") != NULL);
    CHECK(strstr(out, "no such file") == NULL);
    CHECK_EQ(holders, 0);
}

TEST(names_are_printed_as_given_and_the_rest_continue) {
    setup();
    strcpy(sh.cwd, "/apps");
    run("sha256sum abc ../abc nothing /abc");
    CHECK_OUT(ABC256 "  abc\n" ABC256 "  ../abc\nsha256sum: nothing: no such file\n"
              ABC256 "  /abc\n");
    run("sha256sum /apps");
    CHECK_OUT("sha256sum: /apps: is a directory\n");
    // The root is no name to open: the layer says FS_INVAL for it (as FatFs's f_open() said
    // FR_INVALID_NAME); open_file()'s "/" case looks only at FS_NOENT.
    run("sha256sum /");
    CHECK_OUT("sha256sum: /: invalid name\n");
}

TEST(a_big_file_is_hashed_over_many_steps) {
    setup();
    static char million[1000000];
    memset(million, 'a', sizeof(million));
    card_put("/big", million, sizeof(million));
    run("sha256sum big");
    CHECK_OUT(MILLION256 "  big\n");
    CHECK(steps > 10);                  // 4 KB per read, 20 ms per step, 1 ms per clock read
}

// Someone typing the whole time (wake-on-event.md §3.5): every step gives way after one round,
// but each still hashes, so the job ends, one read a step, not stalled.
static bool always_typing(uint32_t own) {
    (void)own;
    return true;
}

TEST(a_hash_still_moves_while_someone_types) {
    setup();
    static char million[1000000];
    memset(million, 'a', sizeof(million));
    card_put("/big", million, sizeof(million));
    loop_typing_check(LOOP_TYPING_SSH, always_typing);
    run("sha256sum big");
    loop_typing_check(LOOP_TYPING_SSH, NULL);
    CHECK_OUT(MILLION256 "  big\n");
    CHECK(steps >= 1000000 / 4096);     // a read a step
    CHECK(steps < 1000000 / 4096 + 10);
}

// A '\\' is a byte of a name, so 'a\\b' names the file a\b; the name is said escaped.
TEST(names_with_backslash_are_escaped) {
    setup();
    card_add("/a\\b", "abc");
    run("sha256sum 'a\\b'");
    CHECK_OUT("\\" ABC256 "  a\\\\b\n");
}

// #554 (F072): the setup's refusals fail the command, so `sha256sum -c missing | wc` stops its
// reader: usage, a list that doesn't open.
TEST(setup_refusals_fail_the_command) {
    setup();
    failed_calls = 0;
    run("sha256sum -c missing.sha256");
    CHECK_EQ(failed_calls, 1);
    setup();
    failed_calls = 0;
    run("sha256sum");
    CHECK_EQ(failed_calls, 1);
    setup();
    failed_calls = 0;
    run("sha256sum -c a b");
    CHECK_EQ(failed_calls, 1);
    setup();
    failed_calls = 0;
    run("sha256sum abc");
    CHECK_EQ(failed_calls, 0);
}

// The file layer (#1196): every open is made as the shell (files_cred()), a file to hash and a
// -c list alike, in an SSH shell (FS_USER) as on the console.
static const shell_io_t io_ssh = {.name = "ssh", .console = false};

TEST(files_are_opened_as_the_shell) {
    setup();
    sh.io = &io_ssh;
    run("sha256sum abc empty");
    CHECK_OUT(ABC256 "  abc\n" EMPTY256 "  empty\n");
    CHECK_EQ(cred_calls, 2);
    CHECK(cred_shell == &sh);
    setup();
    card_add("/SUMS", ABC256 "  abc\n");
    run("sha256sum -c SUMS");
    CHECK_OUT("abc: OK\n1 OK\n");
    CHECK_EQ(cred_calls, 2);                // the list, then abc
    CHECK(cred_shell == &sh);
}

// ':' and control characters are a name's bytes (#1426): hashed, and the list made checks. The
// list holds the name's bytes; a message or a -c result shows a control character as '?'.
TEST(a_name_with_a_colon_or_a_control_character_is_hashed) {
    setup();
    card_add("/a:b", "abc");
    card_add("/a\x1b\xff", "abc");
    card_add("/a\rb", "abc");
    run("sha256sum a:b a\x1b\xff");
    CHECK_OUT(ABC256 "  a:b\n" ABC256 "  a\x1b\xff\n");
    card_add("/L", ABC256 "  a:b\n" ABC256 "  a\x1b\xff\n\\" ABC256 "  a\\rb\n");
    run("sha256sum -c L");
    CHECK_OUT("a:b: OK\na?\xff: OK\n\\a\\rb: OK\n3 OK\n");
    run("sha256sum x:\x1b");
    CHECK_OUT("sha256sum: x:?: no such file\n");
}

TEST(a_read_error_is_said) {
    setup();
    fs_mem_fail_from(FS_MEM_READ, 2, FS_IO);    // one good read, then the card fails every one
    static char data[10000];
    memset(data, 'x', sizeof(data));
    card_put("/long", data, sizeof(data));
    run("sha256sum long abc");
    CHECK_OUT("sha256sum: long: the card failed a read or write (sd shows the counts)\nsha256sum: abc: the card failed a read or write (sd shows the counts)\n");
}

TEST(output_waits_for_room) {
    setup();
    space = 10;
    cancel_at = 50;                     // never gets room: Ctrl-C ends it
    run("sha256sum abc");
    CHECK_OUT("");
    CHECK_EQ(steps, 50);
    space = 1024;
    cancel_at = 0;
    run("sha256sum abc");
    CHECK_OUT(ABC256 "  abc\n");
}

// An output that never offers a line's OUT_ROOM (cron's log: 480) is enough (#1377), printing and
// checking.
TEST(an_output_with_little_room_is_enough) {
    setup();
    space = space_max = 480;
    run("sha256sum abc nope");
    CHECK(!strncmp(out, ABC256 "  abc\n", strlen(ABC256 "  abc\n")));
    CHECK(strstr(err, "sha256sum: nope: ") != NULL);
    card_add("/list", ABC256 "  abc\n");
    run("sha256sum -c list");
    CHECK(strstr(out, "abc: OK\n") != NULL);
}

TEST(ctrl_c_stops_a_hash) {
    setup();
    static char million[1000000];
    card_put("/big", million, sizeof(million));
    cancel_at = 3;
    run("sha256sum big abc");
    CHECK_OUT("");
}

TEST(usage_and_options) {
    setup();
    run("sha256sum");
    CHECK_OUT("usage: sha256sum <file>...\n       sha256sum -c [--ignore-missing] <list>\n       <command> | sha256sum [-c [--ignore-missing]]\n");
    run("sha256sum ''");
    CHECK_OUT("usage: sha256sum <file>...\n       sha256sum -c [--ignore-missing] <list>\n       <command> | sha256sum [-c [--ignore-missing]]\n");
    run("sha1sum -x abc");
    CHECK_OUT("sha1sum: unknown option -x\n"
              "usage: sha1sum <file>...\n       sha1sum -c [--ignore-missing] <list>\n       <command> | sha1sum [-c [--ignore-missing]]\n");
    run("sha256sum -c a b");
    CHECK_OUT("usage: sha256sum <file>...\n       sha256sum -c [--ignore-missing] <list>\n       <command> | sha256sum [-c [--ignore-missing]]\n");
    run("sha256sum --ignore-missing abc");
    CHECK_OUT("sha256sum: --ignore-missing is for -c\n"
              "usage: sha256sum <file>...\n       sha256sum -c [--ignore-missing] <list>\n       <command> | sha256sum [-c [--ignore-missing]]\n");
    card_add("/-c", "abc");
    run("sha256sum -- -c");
    CHECK_OUT(ABC256 "  -c\n");
}

// --- a pipe (docs/design/binary-pipes.md, phase 1) ---------------------------------------------

TEST(a_pipe_is_hashed_as_dash) {
    setup();
    static char million[1000000];
    memset(million, 'a', sizeof(million));
    pipe_in(million, sizeof(million), false);
    run("sha256sum");
    CHECK_OUT(MILLION256 "  -\n");
    CHECK(empty_reads > 100);           // it waited for the writer, a pass at a time
    CHECK_EQ(failed_calls, 0);
    pipe_in("abc", 3, false);
    run("sha1sum -");
    CHECK_OUT(ABC1 "  -\n");
    pipe_in("", 0, false);
    run("sha512sum");
    CHECK(strstr(out, "  -\n") != NULL);
    in_piped = false;
}

// The writer failed or was stopped: no hash of what came, a message, and the line knows.
TEST(a_failed_pipe_gives_no_hash) {
    setup();
    pipe_in("abc", 3, true);
    run("sha256sum");
    CHECK_OUT("sha256sum: -: input failed\n");
    CHECK(!strcmp(err, out));           // a message, not output
    CHECK_EQ(failed_calls, 1);
    in_piped = false;
}

// Files named with a pipe in are hashed as usual; `-` without a pipe is a file name, and no
// file with no pipe is the usage (the keyboard is never an input).
TEST(names_with_a_pipe_in_are_files) {
    setup();
    pipe_in("xyz", 3, false);
    run("sha256sum abc");
    CHECK_OUT(ABC256 "  abc\n");
    CHECK_EQ(in_pos, 0);                // the pipe wasn't read
    in_piped = false;
    run("sha256sum");
    CHECK(strstr(err, "usage: sha256sum") == err);
    run("sha256sum -");
    CHECK_OUT("sha256sum: -: no such file\n");
    pipe_in("xyz", 3, false);
    run("sha256sum --ignore-missing");      // a bad option isn't ignored with a pipe in
    CHECK(strstr(out, "sha256sum: --ignore-missing is for -c\n") == out);
    CHECK_EQ(in_pos, 0);
    in_piped = false;
}

TEST(ctrl_c_stops_hashing_a_pipe) {
    setup();
    static char million[1000000];
    pipe_in(million, sizeof(million), false);
    cancel_at = 3;
    run("sha256sum");
    CHECK_OUT("");
    in_piped = false;
}

// --- checking -----------------------------------------------------------------------------------

TEST(check_says_each_result_and_sums_them_up) {
    setup();
    card_add("/apps/bad", "not abc");
    card_add("/apps/SUMS",
             "# made by hand\n"
             ABC256 "  abc\n"
             "\n"
             ABC256 " *bad\n"
             ABC256 "  gone\n"
             "SHA256 (abc) = " ABC256 "\r\n"
             "garbage\n"
             "SHA1 (abc) = " ABC1 "\n"
             ABC256 "  ../abc\n"
             ABC256 "  /abc\n");
    run("sha256sum -c /apps/SUMS");
    CHECK_OUT("abc: OK\nbad: FAILED\ngone: missing\nabc: OK\n../abc: unsafe path\n"
              "/abc: unsafe path\n2 OK, 1 FAILED, 1 missing, 2 unsafe, 2 improperly formatted\n");
}

// -c with the list piped in (#385): names relative to the working directory, the same rules.
TEST(check_reads_the_list_from_a_pipe) {
    setup();
    card_add("/apps/bad", "not abc");
    strcpy(sh.cwd, "/apps");
    static const char list[] = ABC256 "  abc\n" ABC256 "  bad\n" ABC256 "  gone\n"
                               ABC256 "  /abc\n";
    pipe_in(list, sizeof(list) - 1, false);
    run("sha256sum -c");
    CHECK_OUT("abc: OK\nbad: FAILED\ngone: missing\n/abc: unsafe path\n"
              "1 OK, 1 FAILED, 1 missing, 1 unsafe\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(empty_reads > 0);             // it waited for the writer
    pipe_in(list, sizeof(list) - 1, false);
    run("sha256sum -c --ignore-missing -");
    CHECK_OUT("abc: OK\nbad: FAILED\n/abc: unsafe path\n1 OK, 1 FAILED, 1 unsafe\n");
    in_piped = false;
}

// Long lines in a piped list: one of 600 characters is a bad line like any other, one past
// SUMS_LINE_MAX is said and skipped; the list goes on after both (room never runs out).
TEST(check_piped_list_with_long_lines) {
    setup();
    strcpy(sh.cwd, "/apps");
    static char list[8000];
    size_t n = 0;
    memset(list + n, 'x', 600);
    n += 600;
    list[n++] = '\n';
    memset(list + n, 'y', 5000);
    n += 5000;
    list[n++] = '\n';
    n += (size_t)snprintf(list + n, sizeof(list) - n, ABC256 "  abc\n");
    pipe_in(list, n, false);
    run("sha256sum -c");
    CHECK_OUT("line 2: too long\nabc: OK\n1 OK, 2 improperly formatted\n");
    CHECK_EQ(failed_calls, 0);
    in_piped = false;
}

// A list cut by a failed writer never reads as all verified.
TEST(check_of_a_failed_piped_list_fails) {
    setup();
    strcpy(sh.cwd, "/apps");
    static const char list[] = ABC256 "  abc\n" ABC256 "  ab";
    pipe_in(list, sizeof(list) - 1, true);
    run("sha256sum -c");
    CHECK(strstr(out, "abc: OK\n") != NULL);
    CHECK(strstr(out, "sha256sum: -: input failed: the list is incomplete\n") != NULL);
    CHECK(failed_calls > 0 && failed_cut);
    pipe_in("", 0, true);
    run("sha256sum -c");
    CHECK_OUT("sha256sum: -: input failed: the list is incomplete\n");
    CHECK(failed_calls > 0);
    in_piped = false;
    run("sha256sum -c");                // no pipe: the usage (never the keyboard)
    CHECK(strstr(err, "usage: sha256sum") == err);
}

TEST(check_names_are_relative_to_the_list) {
    setup();
    card_add("/apps/SUMS", ABC256 "  abc\n");
    run("sha256sum -c apps/SUMS");
    CHECK_OUT("abc: OK\n1 OK\n");
    strcpy(sh.cwd, "/apps");
    card_add("/SUMS", ABC256 "  apps/abc\n");
    run("sha256sum -c ../SUMS");
    CHECK_OUT("apps/abc: OK\n1 OK\n");
    run("sha256sum -c SUMS");
    CHECK_OUT("abc: OK\n1 OK\n");
}

TEST(check_ignore_missing) {
    setup();
    card_add("/SUMS", ABC256 "  abc\n" ABC256 "  other-platform.tar.gz\n");
    run("sha256sum -c --ignore-missing SUMS");
    CHECK_OUT("abc: OK\n1 OK\n");
    card_add("/NONE", ABC256 "  x\n" ABC256 "  y\n");
    run("sha256sum --ignore-missing -c NONE");
    CHECK_OUT("sha256sum: NONE: no file was verified (all missing)\n");
    // A file on the way is missing too: FS_NOTDIR (#1268).
    card_add("/UNDER", ABC256 "  abc/x\n");
    run("sha256sum -c UNDER");
    CHECK_OUT("abc/x: missing\n0 OK, 1 missing\n");
    run("sha256sum --ignore-missing -c UNDER");
    CHECK_OUT("sha256sum: UNDER: no file was verified (all missing)\n");
}

TEST(check_with_no_usable_line) {
    setup();
    card_add("/EMPTY", "");
    run("sha256sum -c EMPTY");
    CHECK_OUT("sha256sum: EMPTY: no checksums found\n");
    card_add("/JUNK", "# only\nnot a line\n" ABC1 "  abc\n");
    run("sha256sum -c JUNK");
    CHECK_OUT("sha256sum: JUNK: no checksums found\n");
    run("sha1sum -c JUNK");
    CHECK_OUT("abc: OK\n1 OK, 1 improperly formatted\n");
    run("sha256sum -c NOLIST");
    CHECK_OUT("sha256sum: NOLIST: no such file\n");
}

TEST(check_bsd_lines_for_each_algorithm) {
    setup();
    card_add("/S1", "SHA1 (abc) = " ABC1 "\n");
    card_add("/S512", "SHA512 (abc) = " ABC512 "\nSHA256 (abc) = " ABC256 "\n");
    run("sha1sum -c S1");
    CHECK_OUT("abc: OK\n1 OK\n");
    run("sha512sum -c S512");
    CHECK_OUT("abc: OK\n1 OK, 1 improperly formatted\n");
}

TEST(check_escaped_names) {
    setup();
    card_add("/a\\b", "abc");
    card_add("/SUMS", "\\" ABC256 "  a\\\\b\n\\" ABC256 "  new\\nline\n");
    run("sha256sum -c SUMS");
    CHECK_OUT("\\a\\\\b: OK\n\\new\\nline: missing\n1 OK, 1 missing\n");
}

TEST(check_long_lines_are_said) {
    setup();
    static char list[SUMS_LINE_MAX + 200];
    memset(list, 'x', SUMS_LINE_MAX + 1);
    snprintf(list + SUMS_LINE_MAX + 1, 100, "\n%s  abc\n", ABC256);
    card_add("/SUMS", list);
    run("sha256sum -c SUMS");
    CHECK_OUT("line 1: too long\nabc: OK\n1 OK, 1 improperly formatted\n");
}

TEST(check_list_from_a_file_name_with_control_characters_is_shown_safely) {
    setup();
    card_add("/SUMS", ABC256 "  a\x1b[2Jb\n");
    run("sha256sum -c SUMS");
    CHECK_OUT("a?[2Jb: missing\n0 OK, 1 missing\n");
}

TEST(check_ctrl_c_says_stopped) {
    setup();
    static char million[1000000];
    card_put("/big", million, sizeof(million));
    card_add("/SUMS", ABC256 "  big\n");
    cancel_at = 3;
    failed_calls = 0;
    run("sha256sum -c SUMS");
    CHECK_OUT("sha256sum: stopped\n");
    // A stop isn't a failure here: it is also how `head` ends a command that has said enough.
    CHECK_EQ(failed_calls, 0);
}

TEST(check_read_error_of_a_listed_file) {
    setup();
    static char data[10000];
    card_put("/long", data, sizeof(data));
    card_add("/SUMS", ABC256 "  long\n");
    fs_mem_fail_from(FS_MEM_READ, 3, FS_IO);    // the list, then the file's first block
    run("sha256sum -c SUMS");
    CHECK_OUT("long: the card failed a read or write (sd shows the counts)\nsha256sum: SUMS: the card failed a read or write (sd shows the counts)\n0 OK, 1 unreadable\n");
}

// --- the SHA-256 block --------------------------------------------------------------------------

TEST(the_block_is_used_by_sha256sum_when_free) {
    setup();
    fake_sha256.taken = false;
    static char million[1000000];
    memset(million, 'a', sizeof(million));
    card_put("/big", million, sizeof(million));
    run("sha256sum abc big empty");
    CHECK_OUT(ABC256 "  abc\n" MILLION256 "  big\n" EMPTY256 "  empty\n");
    CHECK_EQ(fake_sha256.starts, 2 + 3);    // the self-check's two vectors, then one per file
    CHECK_EQ(fake_sha256.finished, 2 + 3);
    CHECK_EQ(fake_sha256.abandoned, 0);
    card_add("/SUMS", ABC256 "  abc\n" ABC256 "  big\n");
    run("sha256sum -c SUMS");
    CHECK_OUT("abc: OK\nbig: FAILED\n1 OK, 1 FAILED\n");
    CHECK_EQ(fake_sha256.starts, 7);
}

TEST(the_block_is_not_used_for_sha1_or_sha512) {
    setup();
    fake_sha256.taken = false;
    run("sha1sum abc");
    CHECK_OUT(ABC1 "  abc\n");
    run("sha512sum abc");
    CHECK_OUT(ABC512 "  abc\n");
    CHECK_EQ(fake_sha256.starts, 0);
    CHECK_EQ(fake_sha256.refused, 0);
}

TEST(a_taken_block_means_wolfcrypt_with_the_same_answer) {
    setup();                            // taken: another shell's sha256sum or fetch
    run("sha256sum abc");
    CHECK_OUT(ABC256 "  abc\n");
    CHECK(fake_sha256.refused >= 1);
    CHECK_EQ(fake_sha256.starts, 0);
}

TEST(ctrl_c_releases_the_block) {
    setup();
    fake_sha256.taken = false;
    static char million[1000000];
    card_put("/big", million, sizeof(million));
    cancel_at = 3;
    run("sha256sum big abc");           // run() checks the block was released
    CHECK_OUT("");
    CHECK_EQ(fake_sha256.abandoned, 1);
    card_add("/SUMS", ABC256 "  big\n");
    run("sha256sum -c SUMS");
    CHECK_OUT("sha256sum: stopped\n");
    CHECK_EQ(fake_sha256.abandoned, 2);
    cancel_at = 0;
    run("sha256sum abc");               // and it's free for the next one
    CHECK_OUT(ABC256 "  abc\n");
    CHECK_EQ(fake_sha256.finished, 1);      // (the self-check ran in an earlier test)
}

TEST(a_read_error_releases_the_block) {
    setup();
    fake_sha256.taken = false;
    static char data[10000];
    card_put("/long", data, sizeof(data));
    fs_mem_fail_from(FS_MEM_READ, 2, FS_IO);
    run("sha256sum long");
    CHECK_OUT("sha256sum: long: the card failed a read or write (sd shows the counts)\n");
    CHECK_EQ(fake_sha256.abandoned, 1);
}

// A list that names nothing to hash, or nothing that is there: however long, a step ends on time.
TEST(check_of_a_long_list_takes_many_steps) {
    enum { LINES = 10000 };
    static char list[LINES * 80];
    static const struct { const char *line, *args; } kinds[] = {
        {"# a comment\n", ""},
        {"\n", ""},
        {"not a checksum line\n", ""},
        {"da39a3ee5e6b4b0d3255bfef95601890afd80709  gone.txt\n", "--ignore-missing "},
    };
    cancel_at = 0;
    for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        size_t len = strlen(kinds[k].line);
        for (unsigned i = 0; i < LINES; i++)
            memcpy(list + i * len, kinds[k].line, len);
        fs_mem_reset();
        fs_init(&fs_mem_backend);
        CHECK_EQ(fs_mem_put("/list", list, LINES * len), FS_OK);
        char line[64];
        snprintf(line, sizeof(line), "sha1sum -c %s/list", kinds[k].args);
        run(line);
        CHECK(strstr(err, "no ") != NULL);      // none found, or none verified
        CHECK(steps > LINES / 40);
        cancel_at = 3;                          // and Ctrl-C is heard on the way
        run(line);
        CHECK(strstr(err, "stopped") != NULL);
        cancel_at = 0;
    }
    memset(list, 'x', sizeof(list));            // one line without an end
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    CHECK_EQ(fs_mem_put("/list", list, sizeof(list)), FS_OK);
    run("sha1sum -c /list");
    CHECK(strstr(err, "line 1: too long") != NULL);
    CHECK(steps > 5);
}

// As coreutils' exit status (`man sh`: a script stops at the first line that fails).
static bool fails(const char *line) {
    failed_cut = false;
    failed_calls = 0;
    run(line);
    return failed_calls > 0;
}

// None of these is said to have been cut: a `>` file of the line is whole.
TEST(a_file_not_verified_fails_the_command) {
    setup();
    card_add("/apps/bad", "not abc");
    card_add("/apps/good", ABC256 "  abc\n");
    card_add("/apps/differs", ABC256 "  abc\n" ABC256 "  bad\n");
    card_add("/apps/gone", ABC256 "  abc\n" ABC256 "  nosuch\n");
    card_add("/apps/allgone", ABC256 "  nosuch\n");
    card_add("/apps/nolines", "garbage\n");
    card_add("/apps/extra", ABC256 "  abc\ngarbage\n");
    card_add("/apps/unsafe", ABC256 "  abc\n" ABC256 "  ../abc\n");
    card_add("/apps/secrets", ABC256 "  abc\n" ABC256 "  secret\n");
    card_add("/apps/secret", "abc");
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/apps/secret", 0600), FS_OK);
    CHECK(!fails("sha256sum -c /apps/good"));
    CHECK(!fails("sha256sum /abc /apps/abc"));
    CHECK(!fails("sha256sum -c /apps/extra"));         // as GNU without --strict
    CHECK(!fails("sha256sum -c --ignore-missing /apps/gone"));
    CHECK(fails("sha256sum -c /apps/differs"));
    CHECK(fails("sha256sum -c /apps/gone"));
    CHECK(fails("sha256sum -c /apps/allgone"));
    CHECK(fails("sha256sum -c --ignore-missing /apps/allgone"));
    CHECK(fails("sha256sum -c /apps/nolines"));
    CHECK(fails("sha256sum -c /apps/unsafe"));
    CHECK(!failed_cut);
    CHECK(fails("sha256sum /nosuch"));
    CHECK(fails("sha256sum /abc /nosuch"));
    CHECK(fails("sha256sum /nosuch /abc"));
    CHECK(fails("sha256sum /apps"));
    CHECK(fails("sha256sum -x /abc"));
    sh.io = &io_ssh;
    sh.login_uid = 1000;
    CHECK(fails("sha256sum -c /apps/secrets"));
    CHECK(fails("sha256sum /apps/secret"));
}

TEST(a_file_named_with_a_slash_after_it_is_not_hashed) {
    setup();
    run("sha256sum /abc/");                         // as sha256sum: Not a directory
    CHECK(strstr(err, "sha256sum: /abc/: not a directory") != NULL);
    run("sha256sum -c /abc/");
    CHECK(strstr(err, "sha256sum: /abc/: not a directory") != NULL);
    card_add("/apps/list", ABC256 "  abc/\n");
    run("sha256sum -c /apps/list");
    CHECK(strstr(out, "abc/: missing") != NULL || strstr(out, "abc/: not a directory") != NULL);
}

TEST_MAIN(
    RUN(a_file_not_verified_fails_the_command);
    RUN(a_file_named_with_a_slash_after_it_is_not_hashed);
    RUN(commands_follow_the_table_rule);
    RUN(each_algorithm_prints_the_fips_vector);
    RUN(a_card_change_stops_the_files_still_to_hash);
    RUN(later_names_keep_the_starting_directory);
    RUN(names_are_printed_as_given_and_the_rest_continue);
    RUN(a_pipe_is_hashed_as_dash);
    RUN(a_failed_pipe_gives_no_hash);
    RUN(names_with_a_pipe_in_are_files);
    RUN(ctrl_c_stops_hashing_a_pipe);
    RUN(a_big_file_is_hashed_over_many_steps);
    RUN(a_hash_still_moves_while_someone_types);
    RUN(names_with_backslash_are_escaped);
    RUN(a_read_error_is_said);
    RUN(files_are_opened_as_the_shell);
    RUN(a_name_with_a_colon_or_a_control_character_is_hashed);
    RUN(setup_refusals_fail_the_command);
    RUN(output_waits_for_room);
    RUN(an_output_with_little_room_is_enough);
    RUN(ctrl_c_stops_a_hash);
    RUN(usage_and_options);
    RUN(check_says_each_result_and_sums_them_up);
    RUN(check_reads_the_list_from_a_pipe);
    RUN(check_of_a_failed_piped_list_fails);
    RUN(check_piped_list_with_long_lines);
    RUN(check_names_are_relative_to_the_list);
    RUN(check_ignore_missing);
    RUN(check_with_no_usable_line);
    RUN(check_bsd_lines_for_each_algorithm);
    RUN(check_escaped_names);
    RUN(check_long_lines_are_said);
    RUN(check_list_from_a_file_name_with_control_characters_is_shown_safely);
    RUN(check_ctrl_c_says_stopped);
    RUN(check_of_a_long_list_takes_many_steps);
    RUN(check_read_error_of_a_listed_file);
    RUN(the_block_is_used_by_sha256sum_when_free);
    RUN(the_block_is_not_used_for_sha1_or_sha512);
    RUN(a_taken_block_means_wolfcrypt_with_the_same_answer);
    RUN(ctrl_c_releases_the_block);
    RUN(a_read_error_releases_the_block);
    fs_mem_reset();
)
