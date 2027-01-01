// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/gzip.c: gunzip, zcat and gzip as the shell runs them, over the file
// layer's backend in memory (src/fs/fs_mem.c), with the real files.c, gz.c, gzw.c,
// bigjob.c and zlib, on the files of tests/data/archives/. The output name, -k and -f, the .part
// renamed only on success and deleted on an error, Ctrl-C and a full card; trailing zeros;
// zcat's output paced by the terminal's space; gzip's levels, its refusals (.gz names,
// directories) and its output read back by gunzip; the memory check, the one-at-a-time rule,
// and the heap given back.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#ifdef SOS_GZIP_PSRAM
#include "core/psheap.h"
#endif
#include "files/bigjob.h"
#include "files/files.h"
#include "files/gz.h"
#include "files/gzw.h"
#include "files/gzip.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "shell/complete.h"
#include "shell/shell.h"
#include "test.h"
#include "unz_late.h"
#ifdef SOS_TAR_PROGRAM                  // the program in the command's place (apps/gzip)
#include "tar_program.h"
#include "files/openfiles_abi.h"
#include "native/abi.h"
#endif

#ifndef ARCHIVES_DIR
#error "ARCHIVES_DIR: tests/data/archives"
#endif

// --- the card: the file layer's backend in memory (src/fs/fs_mem.c) ----------------------------

#define CARD_ROOM (64u << 20)   // the card's size unless a test fills it (fs_mem_set_capacity())

// Bytes the card's files hold now.
static size_t card_used(void) {
    uint64_t total = 0, free_bytes = 0;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    return (size_t)(total - free_bytes);
}

// A file (or with `dir`, a directory) put on the card.
static void card_add(const char *path, bool dir, const void *data, size_t len) {
    if (dir)
        CHECK_EQ(fs_mkdir(&FS_SYSTEM, path), FS_OK);
    else
        CHECK_EQ(fs_mem_put(path, data, len), FS_OK);
}

// A file of tests/data/archives/ put on the card as `path`.
static void card_put(const char *path, const char *fixture) {
    char name[512];
    snprintf(name, sizeof(name), "%s/%s", ARCHIVES_DIR, fixture);
    FILE *f = fopen(name, "rb");
    if (!f) {
        fprintf(stderr, "%s: can't open\n", name);
        exit(1);
    }
    static uint8_t buf[1 << 20];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    card_add(path, false, buf, n);
}

// Is `path` on the card, a file or a directory?
static bool card_has(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

// The size of the file at `path` (0 if there is none).
static size_t card_len(const char *path) {
    uint8_t one;
    size_t n = 0;
    return fs_mem_get(path, &one, 0, &n) == FS_OK ? n : 0;
}

// Does the card's `path` hold what the fixture holds?
static bool card_is(const char *path, const char *fixture) {
    char name[512];
    snprintf(name, sizeof(name), "%s/%s", ARCHIVES_DIR, fixture);
    FILE *f = fopen(name, "rb");
    if (!f)
        return false;
    static uint8_t buf[1 << 20], got[1 << 20];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    size_t len = 0;
    return fs_mem_get(path, got, sizeof(got), &len) == FS_OK && len == n && !memcmp(got, buf, n);
}

static uint64_t now, tick;      // the clock moves `tick` on each reading

uint64_t time_us_64(void) {
    return now += tick;
}

// swap_after: the card is pulled and one put back after that many steps (#446); deletes after it
// must be none (the names are the new card's): unlinks_after_swap() counts them.
static int steps;
static int swap_after;
static int dirs_move_after;     // the directory is moved and another takes its name (0: never)
static bool swapped;
static unsigned removes_at_swap;

static unsigned unlinks_after_swap(void) {
    return swapped ? fs_mem_calls(FS_MEM_REMOVE) - removes_at_swap : 0;
}

// low_after_rename: heap_free() says this from the next rename on (a file done), 0: never.
static size_t heap_free_now, low_after_rename;
static unsigned renames_before_low;

static void low_from_the_next_rename(size_t bytes) {
    low_after_rename = bytes;
    renames_before_low = fs_mem_calls(FS_MEM_RENAME);
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}

bool sdcard_mounted(void) {
    return true;
}

// heap_free_now (above): what heap_free() says

size_t heap_free(void) {
    if (low_after_rename && fs_mem_calls(FS_MEM_RENAME) > renames_before_low)
        heap_free_now = low_after_rename;
    return heap_free_now;
}

// --- a shell ------------------------------------------------------------------------------------

static char *out;
static size_t out_len, out_cap;
static int write_space;         // what shell_write_space() says
static int cancel_after;        // shell_run_job cancels the job after this many steps (0: never)
static int cd_after;            // ... and sets sh->cwd to cd_to after this many (a `cd` typed while
static bool put_another;        // (that other file)
static int move_after;          // ... and renames the input, putting another file at its name, after this many
static const char *cd_to;       // a background job runs: it is stepped on the live shell)

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
#ifndef SOS_TAR_PROGRAM                 // its write waits for room (native/run_host.c)
    CHECK(len <= (size_t)write_space);
#endif
    while (out_len + len + 1 > out_cap)
        out = realloc(out, out_cap = out_cap ? 2 * out_cap : 4096);
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}

// A message: on the terminal like output, but never paced; also counted apart.
static int messages;

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    int keep = write_space;
    write_space = 1 << 20;
    shell_write(s, buf, len);
    write_space = keep;
    messages++;
}

// The pipe in (`in_data`, `in_chunk` bytes a read, a read that finds nothing between pieces),
// whether the output is piped, and shell_job_failed() calls.
static const unsigned char *in_data;
static size_t in_len, in_pos, in_chunk = 1000;
static bool in_piped, in_fails, in_gap, out_piped;
static size_t in_quiet_at;          // the pipe is silent for a while once this much was read (0: never)
static int in_quiet;                // so many reads more
static size_t out_at_quiet;         // what the command had written by then
static int failed_calls;

bool shell_input_piped(const shell_t *s) {
    (void)s;
    return in_piped;
}

bool shell_errors_kept(shell_t *s) { (void)s; return false; }
bool shell_output_piped(const shell_t *s) {
    (void)s;
    return out_piped;
}

int shell_read_in(shell_t *s, void *buf, size_t len) {
    (void)s;
    if (!in_piped)
        return SHELL_IN_END;
    if (in_pos == in_len)
        return in_fails ? SHELL_IN_FAILED : SHELL_IN_END;
    if (in_quiet_at && in_pos == in_quiet_at && in_quiet) {
        in_quiet--;
        out_at_quiet = out_len;
        return 0;
    }
    in_gap = !in_gap;
    if (in_gap)
        return 0;
    size_t n = (in_pos < in_quiet_at ? in_quiet_at : in_len) - in_pos;
    if (n > in_chunk)
        n = in_chunk;
    if (n > len)
        n = len;
    memcpy(buf, in_data + in_pos, n);
    in_pos += n;
    return (int)n;
}

void shell_job_failed(shell_t *s) {
    (void)s;
    failed_calls++;
}

// files.c's cat-files (a file form's producer): nothing here has stages to tell.
void shell_file_mark(shell_t *s, const char *name, bool many) {
    (void)s;
    (void)name;
    (void)many;
}

bool shell_file_skip(shell_t *s) {
    (void)s;
    return false;
}

static void pipe_in(const void *data, size_t len, bool fails) {
    in_data = data;
    in_len = len;
    in_pos = 0;
    in_piped = true;
    in_fails = fails;
    in_gap = false;
    failed_calls = 0;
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

// The shell's line identity (shell_core.c): the shell itself here, as one line per shell.
const void *shell_job_owner(shell_t *sh) {
    return sh;
}

void shell_bigjob_busy(shell_t *sh, const char *prefix, const char *other) {
    shell_eprintf(sh, "%sbusy: %s is running in another shell\n", prefix, other);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    int keep = write_space;
    write_space = 1 << 20;                  // messages aren't paced in this test
    if (n > 0)
        shell_write(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
    write_space = keep;
}

int shell_write_space(shell_t *sh) {
    (void)sh;
    return write_space;
}


static size_t zlib_at_start;     // HEAP_ZLIB held when the command handed over its job
static size_t files_pool_most;   // the most the files tag held in the PSRAM pool while it ran
static size_t files_sram_most;   // ... and in SRAM

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    zlib_at_start = heap_tag_used(HEAP_ZLIB);
    files_pool_most = 0;
    files_sram_most = 0;
    steps = 0;
    while (true) {
        if (cancel_after && steps == cancel_after) {
            CHECK(!step(sh, arg, true));
            return;
        }
        if (swap_after && steps == swap_after) {
            removes_at_swap = fs_mem_calls(FS_MEM_REMOVE);
            swapped = true;
            fs_mem_card_change(true);
        }
        if (dirs_move_after && steps == dirs_move_after) {
            CHECK_EQ(fs_rename(&FS_ROOT, "/u/in", "/u/old", 0), FS_OK);
            CHECK_EQ(fs_rename(&FS_ROOT, "/u/stash", "/u/in", 0), FS_OK);
        }
        if (cd_after && steps == cd_after)
            strcpy(sh->cwd, cd_to);
        if (move_after && steps == move_after) {
            CHECK_EQ(fs_rename(&FS_ROOT, "/text.txt.gz", "/moved.gz", 0), FS_OK);
            if (put_another)
                card_put("/text.txt.gz", "junk.gz");
        }
        steps++;
        if (heap_tag_used_in(HEAP_FILES, HEAP_POOL_PSRAM) > files_pool_most)
            files_pool_most = heap_tag_used_in(HEAP_FILES, HEAP_POOL_PSRAM);
        if (heap_tag_used_in(HEAP_FILES, HEAP_POOL_SRAM) > files_sram_most)
            files_sram_most = heap_tag_used_in(HEAP_FILES, HEAP_POOL_SRAM);
        if (!step(sh, arg, false))
            return;
        if (steps >= 100000) {      // a job that never ends: one failure, not one a step
            CHECK(!"the job never ended");
            return;
        }
    }
}

static const shell_io_t io_console = {.name = "console", .console = true};
static const shell_io_t io_ssh = {.name = "ssh", .console = false};
static shell_t sh;

static void out_clear(void) {
    out_len = 0;
    if (out)
        out[0] = '\0';
}

#ifdef SOS_TAR_PROGRAM
// Here a "step" is a call of the program, and a stop ends it as a Ctrl-C does.
static int at_call;                 // before this one, once:
static void (*at_call_do)(void);    // NULL: nothing
static bool (*each_call)(int number, const char *path);     // NULL: before_call()

static int first_look, first_open;  // the call that says which card it is, and the one that opens the input

static bool before_call(int number, const char *path) {
    (void)path;
    if (number == SOS_CALL_STAT && !first_look)
        first_look = steps;
    if (number == SOS_CALL_OPEN && !first_open)
        first_open = steps;
    if (at_call_do && steps == at_call) {
        void (*it)(void) = at_call_do;
        at_call_do = NULL;
        it();
    }
    return steps++ == cancel_after && cancel_after;
}
#endif

// Run a line: split at spaces (the names here have none), then gzip_commands' handler.
static void run(const char *line) {
    char buf[256];
    char *argv[16];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 15; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_clear();
#ifdef SOS_TAR_PROGRAM
    steps = first_look = first_open = 0;
    tar_program_before = each_call ? each_call : before_call;
    if (tar_program_run(SOS_TAR_PROGRAM, &sh, argc, argv))
        shell_job_failed(&sh);
    return;
#endif
    for (const shell_cmd_t *c = gzip_commands; c->name; c++)
        if (!strcmp(argv[0], c->name)) {
            c->runv(&sh, argc, argv);
            return;
        }
    fprintf(stderr, "  no such command: %s\n", argv[0]);
    CHECK(false);
}

static void setup(void) {
    fs_mem_reset();
    fs_mem_set_capacity(CARD_ROOM);
    fs_init(&fs_mem_backend);
    heap_free_now = 300 * 1024;
    low_after_rename = 0;
    zlib_at_start = 0;
    write_space = 4096;
    cancel_after = cd_after = move_after = 0;
    swap_after = 0;
    swapped = false;
    dirs_move_after = 0;
    tick = 1000;
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    strcpy(sh.cwd, "/");
}

#define CHECK_HAS(text) do {                                                                \
        CHECK(out && strstr(out, (text)));                                                  \
        if (!out || !strstr(out, (text)))                                                   \
            fprintf(stderr, "  output: \"%s\"\n  wanted in it: \"%s\"\n", out ? out : "", (text)); \
    } while (0)

// Nothing held when no job runs: heap, open files, the one-job slot.
static void check_released(void) {
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    CHECK(!files_busy());
    CHECK(bigjob_running() == NULL);
}

// --- tests --------------------------------------------------------------------------------------

TEST(the_table_follows_the_rule) {
    const shell_cmd_t *const tables[] = {gzip_commands, NULL};
    CHECK(shell_tables_check(tables) == NULL);
}

TEST(gunzip_replaces_x_gz_with_x) {
    setup();
    card_put("/text.txt.gz", "text.txt.gz");
    run("gunzip text.txt.gz");
    CHECK(card_is("/text.txt", "text.txt"));
    CHECK(!card_has("/text.txt.gz"));
    CHECK(!card_has("/text.txt.part"));
    CHECK_HAS("text.txt: 28893 bytes in ");
    CHECK(steps > 1);                       // in steps, not all at once
    check_released();
}

// The input renamed while it is read, with or without another file at its name: it is read to its end,
// and what is at the name isn't the one that was read, so it isn't deleted.
TEST(gunzip_deletes_only_the_file_it_read) {
    for (int another = 0; another < 2; another++) {
        setup();
        tick = 5000;
        card_put("/text.txt.gz", "text.txt.gz");
        move_after = 1;
        put_another = another;
        run("gunzip text.txt.gz");
        CHECK(steps > 1);
        CHECK(card_is("/text.txt", "text.txt"));
        CHECK(card_has("/moved.gz"));
        CHECK_EQ(card_has("/text.txt.gz"), another);
        CHECK_HAS(another ? "not deleted: it is another file now" : "not deleted: no such file");
        check_released();
    }
}

// A card pulled and one put back mid-gunzip, at each step in turn (#446): stopped, said, nothing
// deleted (the .part's and the input's names are the new card's) and nothing put in place.
TEST(gunzip_stops_when_the_card_changes_and_deletes_nothing) {
    setup();
    tick = 5000;                            // little work a step: many steps
    card_put("/text.txt.gz", "text.txt.gz");
    run("gunzip text.txt.gz");
    int all = steps;
    CHECK(all > 2);
    for (int k = 1; k < all; k++) {
        setup();
        tick = 5000;                        // little work a step: many steps
        card_put("/text.txt.gz", "text.txt.gz");
        swap_after = k;
        run("gunzip text.txt.gz");
        CHECK_HAS("gunzip: stopped: the card changed\n");
        CHECK_EQ(unlinks_after_swap(), 0);
        check_released();
        if (k == all - 1 && !card_has("/text.txt.gz")) {
            CHECK(card_is("/text.txt", "text.txt"));    // its last step only ends the job
            continue;
        }
        CHECK(card_has("/text.txt.gz"));  // the input stays
        CHECK(!card_has("/text.txt"));
        CHECK(card_has("/text.txt.part"));
    }
}

TEST(gunzip_k_keeps_the_input_and_tgz_gives_tar) {
    setup();
    card_put("/d.tgz", "multi.gz");
    run("gunzip -k /d.tgz");
    CHECK(card_is("/d.tar", "text.txt"));
    CHECK(card_has("/d.tgz"));
    check_released();
}

TEST(gunzip_does_not_replace_without_f) {
    setup();
    card_put("/a.gz", "text.txt.gz");
    card_add("/a", false, "old", 3);
    run("gunzip a.gz");
    CHECK_HAS("gunzip: a: already exists (-f replaces it)");
    CHECK(card_has("/a.gz"));
    CHECK_EQ(card_len("/a"), 3);
    run("gunzip -f a.gz");
    CHECK(card_is("/a", "text.txt"));
    CHECK(!card_has("/a.gz"));
    card_put("/c.gz", "text.txt.gz");       // someone's c.old isn't in the way, nor touched
    card_add("/c", false, "old", 3);
    card_add("/c.old", false, "older", 5);
    run("gunzip -f c.gz");
    CHECK(card_is("/c", "text.txt"));
    CHECK_EQ(card_len("/c.old"), 5);
    CHECK(!card_has("/c.part") && !card_has("/c.gz"));
    card_put("/e.gz", "text.txt.gz");       // an old file in use stays: the output is kept, and
    card_add("/e", false, "old", 3);        // said, in its .part, and the input stays too
    fs_file_t reader;
    CHECK_EQ(fs_open(&reader, &FS_ROOT, "/e", FS_O_READ), FS_OK);
    failed_calls = 0;
    run("gunzip -f e.gz");
    CHECK_HAS("gunzip: /e: in use by another command\n"
              "gunzip: the output is in /e.part\ngunzip: /e: not replaced\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(card_is("/e.part", "text.txt"));
    CHECK_EQ(card_len("/e"), 3);
    CHECK(card_has("/e.gz"));
    CHECK_EQ(fs_close(&reader), FS_OK);
    card_put("/b.gz", "text.txt.gz");
    card_add("/b", true, "", 0);
    run("gunzip -kf b.gz");
    CHECK_HAS("gunzip: b: is a directory");
    check_released();
}

// A .part already there is someone's file: gunzip refuses and leaves it as it was (#556).
TEST(gunzip_never_overwrites_a_part) {
    setup();
    card_put("/a.gz", "text.txt.gz");
    card_add("/a.part", false, "mine", 4);
    run("gunzip a.gz");
    CHECK_HAS("gunzip: a.part: exists (move or remove it)\n");
    CHECK_EQ(card_len("/a.part"), 4);
    char mine[8];
    size_t n = 0;
    CHECK(fs_mem_get("/a.part", mine, sizeof(mine), &n) == FS_OK && n == 4 &&
          !memcmp(mine, "mine", 4));
    CHECK(!card_has("/a"));
    CHECK(card_has("/a.gz"));
    check_released();
}

TEST(gunzip_goes_on_after_a_bad_file) {
    setup();
    card_put("/x.zip", "text.txt.gz");
    card_put("/bad.gz", "badcrc.gz");
    card_put("/good.gz", "text.txt.gz");
    run("gunzip x.zip bad.gz missing.gz good.gz");
    CHECK_HAS("gunzip: x.zip: unknown suffix (.gz or .tgz)\n");
    CHECK_HAS("gunzip: bad.gz: CRC error: the data is corrupt\n");
    CHECK_HAS("gunzip: missing.gz: no such file\n");
    CHECK(!card_has("/bad") && !card_has("/bad.part"));
    CHECK(card_has("/bad.gz"));       // a failed input is kept
    CHECK(card_is("/good", "text.txt"));
    check_released();
}

// #554 (F074): file mode fails the command on a bad file (it did only on a pipe), and on an
// output it can't put in place.
TEST(gunzip_file_mode_failures_fail_the_command) {
    setup();
    failed_calls = 0;
    card_put("/bad.gz", "badcrc.gz");
    run("gunzip bad.gz");
    CHECK_HAS("gunzip: bad.gz: CRC error: the data is corrupt\n");
    CHECK_EQ(failed_calls, 1);
    setup();
    failed_calls = 0;
    card_put("/a.gz", "text.txt.gz");
    card_add("/a", false, "old", 3);
    run("gunzip a.gz");                         // not replaced without -f
    CHECK_HAS("gunzip: a: already exists (-f replaces it)");
    CHECK_EQ(failed_calls, 1);
    setup();
    failed_calls = 0;
    card_put("/good.gz", "text.txt.gz");
    run("gunzip good.gz");
    CHECK_EQ(failed_calls, 0);
    check_released();
}

TEST(gunzip_errors_delete_the_output) {
    static const char *const bad[] = {"junk.gz", "zerosjunk.gz", "badlen.gz", "truncated.gz",
                                      "empty.gz", "notgz.gz", "baddata.gz", "badmember.gz"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        setup();
        card_put("/f.gz", bad[i]);
        run("gunzip f.gz");
        CHECK_HAS("gunzip: f.gz: ");
        CHECK(!card_has("/f") && !card_has("/f.part"));
        CHECK(card_has("/f.gz"));
        check_released();
    }
}

TEST(gunzip_notes_trailing_zeros) {
    setup();
    card_put("/z.gz", "zeros.gz");
    run("gunzip z.gz");
    CHECK_HAS("gunzip: z.gz: ignoring trailing zeros\n");
    CHECK(card_is("/z", "text.txt"));
    check_released();
}

TEST(ctrl_c_leaves_no_part) {
    setup();
    card_put("/big.gz", "zeros1m.gz");
    cancel_after = 3;
    run("gunzip big.gz");
    CHECK_HAS("gunzip: stopped; big.part removed\n");
    CHECK(!card_has("/big.part") && !card_has("/big"));
    CHECK(card_has("/big.gz"));
    check_released();
}

TEST(a_full_card_stops_with_card_full) {
    setup();
    card_put("/big.gz", "zeros1m.gz");
    fs_mem_set_capacity(card_used() + 300000);
    tick = 10000;                           // two readings a step: a second in ~30 writes
    run("gunzip big.gz");
    CHECK_HAS("gunzip: big.gz: card full\n");
    CHECK(!card_has("/big.part") && !card_has("/big"));
    CHECK(card_has("/big.gz"));
#ifndef SOS_TAR_PROGRAM                 // it looks at the clock less often than the test's runs
    CHECK(fs_mem_calls(FS_MEM_SYNC) > 0);   // synced once a second meanwhile
#endif
    check_released();
}

TEST(zcat_prints_paced_by_the_terminal) {
    setup();
    card_put("/m.gz", "multi.gz");
    write_space = 300;                      // 150 bytes a write ("\n" -> "\r\n")
    run("zcat m.gz");
    CHECK(card_has("/m.gz"));
    CHECK(!card_has("/m"));
    char name[512];
    snprintf(name, sizeof(name), "%s/text.txt", ARCHIVES_DIR);
    FILE *f = fopen(name, "rb");
    static char want[65536];
    size_t n = fread(want, 1, sizeof(want), f);
    fclose(f);
    CHECK_EQ(out_len, n);
    CHECK(out_len == n && !memcmp(out, want, n));
    check_released();

    setup();
    card_put("/z.gz", "zeros.gz");          // quiet about padding: the output is the data
    run("zcat z.gz");
    CHECK_EQ(out_len, n);
    card_put("/j.gz", "junk.gz");
    run("zcat j.gz");
    CHECK_EQ(out_len, n + strlen("\nzcat: j.gz: trailing garbage after the data\n"));
    CHECK_HAS("\nzcat: j.gz: trailing garbage after the data\n");
    check_released();
}

// zlib's heap is taken when the command starts, after its check, not at its first step: a
// command started after it in the same line sees it gone (#761). The decoder's 32 KB window
// too, which zlib itself takes only at the first output: nothing more is taken while it runs.
TEST(zlib_heap_is_taken_at_the_start) {
    setup();
    card_put("/a.gz", "text.txt.gz");
    card_put("/a", "text.txt");
    size_t peak = heap_tag_peak(HEAP_ZLIB);
    run("zcat a.gz");
    CHECK(zlib_at_start >= GZ_WINDOW && zlib_at_start <= GZ_HEAP);
    CHECK(heap_tag_peak(HEAP_ZLIB) <= (peak > zlib_at_start ? peak : zlib_at_start));
    check_released();
    run("gzip -c a > a2.gz");
    CHECK(zlib_at_start > 0 && zlib_at_start <= GZW_HEAP);
    check_released();

    // gunzip has one decoder for all its files; gzip's encoder is freed at each file's end, and the
    // check is made again for the next.
    card_put("/x.gz", "text.txt.gz");
    card_put("/y.gz", "text.txt.gz");
    low_from_the_next_rename(100 * 1024);       // after x is in place: too little for a new one
    run("gunzip x.gz y.gz");
    CHECK(card_is("/x", "text.txt") && card_is("/y", "text.txt"));
    CHECK(!card_has("/x.gz") && !card_has("/y.gz"));
    check_released();
    heap_free_now = 300 * 1024;
    low_from_the_next_rename(100 * 1024);
    run("gzip x y");
    CHECK(card_has("/x.gz") && !card_has("/x"));
    CHECK_HAS("gzip: y: not enough memory: needs ");
    CHECK(card_has("/y") && !card_has("/y.gz") && !card_has("/y.gz.part"));
    check_released();
    // A first file that never starts leaves the coder for the next.
    low_after_rename = 0;
    heap_free_now = 300 * 1024;
    card_put("/c.gz", "text.txt.gz");
    run("gunzip missing.gz c.gz");
    CHECK_HAS("gunzip: missing.gz: no such file\n");
    CHECK(card_has("/c"));
    check_released();
}

// A decoder that is gone ends the file it had; the next one gets a new one.
TEST(a_lost_decoder_ends_one_file) {
    if (!unz_late_lose)
        return;                                 // only the stand-in can lose one
    setup();
    card_put("/a.gz", "text.txt.gz");
    card_put("/b.gz", "text.txt.gz");
    card_put("/c.gz", "text.txt.gz");
    unz_late_lose(3);
    run("gunzip a.gz b.gz c.gz");
    CHECK_HAS("gunzip: a.gz: the decoder was stopped\n");
    CHECK(card_has("/a.gz") && !card_has("/a") && !card_has("/a.part"));
    CHECK(card_is("/b", "text.txt") && card_is("/c", "text.txt"));
    check_released();
}

TEST(memory_and_one_at_a_time) {
    setup();
    card_put("/a.gz", "text.txt.gz");
    heap_free_now = 100 * 1024;
    run("gunzip a.gz");
    CHECK_HAS("gunzip: not enough memory: needs ");
    CHECK(card_has("/a.gz") && !card_has("/a"));
    heap_free_now = 300 * 1024;
    CHECK(bigjob_try_begin("fetch", NULL) == NULL);
    run("zcat a.gz");
    CHECK_HAS("busy: fetch is running in another shell\n");
    run("gunzip a.gz");
    CHECK_HAS("busy: fetch is running in another shell\n");
    bigjob_end(NULL);
    CHECK(card_has("/a.gz") && !card_has("/a"));
    check_released();
}

// A TLS connection still opening was promised 64 KB for its handshake (tls_admit): a job started
// meanwhile keeps that free too, and once the connection is through it doesn't (#914, D5).
TEST(connections_opening_raise_the_keep) {
    setup();
    card_put("/a.gz", "text.txt.gz");
    heap_free_now = 150 * 1024;
    heap_reserve_opening(1);
    run("zcat a.gz");
    CHECK_HAS(" KB and keeps 128 KB free; 150 KB free\n");
    heap_reserve_opening(0);
    run("zcat a.gz");
    CHECK_HAS("6000\n");
    check_released();
}

TEST(protected_paths_and_usage) {
    setup();
    card_put("/sys/r.gz", "text.txt.gz");
    sh.io = &io_ssh;
    sh.login_uid = 1000;
    run("gunzip /sys/r.gz");
    CHECK_HAS("gunzip: r.part: permission denied\n");   // the layer: /sys is root's
    run("zcat /sys/r.gz");                // reading is allowed
    CHECK_HAS("6000\n");
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    run("gunzip");
    CHECK_HAS("usage: gunzip [-c] [-k] [-f] <file>...\n");
    run("gunzip -x a.gz");
    CHECK_HAS("usage: gunzip");
    run("gunzip -k");
    CHECK_HAS("usage: gunzip");
    run("zcat");
    CHECK_HAS("usage: zcat <file>\n");
    run("zcat a b");
    CHECK_HAS("usage: zcat <file>\n");
    card_put("/-k.gz", "text.txt.gz");
    run("gunzip -- -k.gz");
    CHECK(card_is("/-k", "text.txt"));
    check_released();
}

// --- gzip ---------------------------------------------------------------------------------------

// The card's `path` (a gzip file) gunzipped back by the command: does it give `fixture`?
static bool gunzips_to(const char *path, const char *fixture) {
    char line[300];
    snprintf(line, sizeof(line), "gunzip -k %s", path);
    run(line);
    size_t len = strlen(path) - 3;
    char back[256];
    snprintf(back, sizeof(back), "%.*s", (int)len, path);
    bool same = card_is(back, fixture);
    if (card_has(back))
        CHECK_EQ(fs_remove(&FS_SYSTEM, back), FS_OK);
    return same;
}

TEST(gzip_replaces_x_with_x_gz) {
    setup();
    card_put("/text.txt", "text.txt");
    run("gzip text.txt");
    CHECK_HAS("text.txt.gz: ");
    CHECK_HAS(" bytes from 28893 (");
    CHECK(!card_has("/text.txt"));
    CHECK(!card_has("/text.txt.gz.part"));
    CHECK(card_has("/text.txt.gz"));
    CHECK(steps > 1);                       // in steps, not all at once
    check_released();
    CHECK(gunzips_to("/text.txt.gz", "text.txt"));
    check_released();
}

// Writes that begin where the file's size isn't whole 4 KB pieces: none, if every write but a
// file's last is a whole piece.
static unsigned ragged_writes;
static void whole_pieces(fs_mem_op_t op, fs_id_t id, uint64_t size) {
    (void)id;
    if (op == FS_MEM_WRITE && size % 4096)
        ragged_writes++;
}

// A file's output goes to the card in whole 4 KB pieces and, at the end, what is left: as many
// writes as its size needs, each beginning at a multiple of 4 KB, and no empty one after a size
// that is whole pieces (docs/design/ext4.md §19.5).
TEST(a_files_output_is_written_in_whole_pieces) {
    setup();
    ragged_writes = 0;
    fs_mem_watch(whole_pieces);
    card_put("/text.txt.gz", "text.txt.gz");
    unsigned before = fs_mem_calls(FS_MEM_WRITE);
    run("gunzip text.txt.gz");
    CHECK(card_is("/text.txt", "text.txt"));
    CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, (28893 + 4095) / 4096);
    card_put("/big.gz", "zeros1m.gz");
    before = fs_mem_calls(FS_MEM_WRITE);
    run("gunzip big.gz");
    CHECK_EQ(card_len("/big"), 1u << 20);
    CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, (1u << 20) / 4096);
    before = fs_mem_calls(FS_MEM_WRITE);
    run("gzip -1 text.txt");
    CHECK(!card_has("/text.txt"));
    size_t z = card_len("/text.txt.gz");
    CHECK(z > 2 * 4096);
    CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, (z + 4095) / 4096);
    CHECK_EQ(ragged_writes, 0);
    fs_mem_watch(NULL);
    CHECK(gunzips_to("/text.txt.gz", "text.txt"));
    check_released();
}

static unsigned said(const char *text) {
    unsigned n = 0;
    for (const char *p = out; (p = strstr(p, text)); p += strlen(text))
        n++;
    return n;
}

// The last write, of what was left, fails: said once, no output, no .part, the input kept.
TEST(a_failed_last_write_fails_the_file) {
    setup();
    card_put("/text.txt.gz", "text.txt.gz");
    fs_mem_fail(FS_MEM_WRITE, (28893 + 4095) / 4096, FS_IO);
    run("gunzip text.txt.gz");
    CHECK_EQ(said("gunzip: "), 1);
    CHECK_HAS("gunzip: text.txt.gz: ");
    CHECK(!card_has("/text.txt") && !card_has("/text.txt.part"));
    CHECK(card_has("/text.txt.gz"));
    check_released();

    setup();
    card_put("/text.txt", "text.txt");
    run("gzip -1 -k text.txt");
    size_t z = card_len("/text.txt.gz");
    CHECK(z % 4096);
    out_clear();
    fs_mem_fail(FS_MEM_WRITE, (unsigned)((z + 4095) / 4096), FS_IO);
    run("gzip -1 -k -f text.txt");
    CHECK_EQ(said("gzip: "), 1);
    CHECK_HAS("gzip: text.txt: ");
    CHECK(!card_has("/text.txt.gz.part"));
    CHECK_EQ(card_len("/text.txt.gz"), z);      // the one there before stays
    CHECK(card_is("/text.txt", "text.txt"));
    check_released();
}

// An input cut short (truncated.gz: all of text.txt's 28893 bytes, no trailer) is found out
// before what was left is written: the whole pieces went out, the last 221 bytes don't.
TEST(a_cut_input_writes_nothing_more) {
    setup();
    card_put("/f.gz", "truncated.gz");
    unsigned before = fs_mem_calls(FS_MEM_WRITE);
    run("gunzip f.gz");
    CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, 28893 / 4096);
    CHECK_EQ(said("gunzip: "), 1);
    CHECK_HAS("gunzip: f.gz: ");
    CHECK(!card_has("/f") && !card_has("/f.part"));
    CHECK(card_has("/f.gz"));
    check_released();

    // And after a good file in the same command: each file's end is judged for itself.
    setup();
    card_put("/a.gz", "text.txt.gz");
    card_put("/f.gz", "truncated.gz");
    run("gunzip a.gz f.gz");
    CHECK(card_is("/a", "text.txt") && !card_has("/a.gz"));
    CHECK_EQ(said("gunzip: "), 1);
    CHECK_HAS("gunzip: f.gz: ");
    CHECK(!card_has("/f") && !card_has("/f.part"));
    CHECK(card_has("/f.gz"));
    check_released();
}

TEST(gzip_levels_and_k) {
    size_t size[10] = {0};
    static const char *const lines[] = {"gzip -k1 /t", "gzip -k -6 /t", "gzip -9 -k /t",
                                        "gzip -k5 -9 /t"};
    static const int levels[] = {1, 6, 9, 9};
    for (size_t i = 0; i < 4; i++) {
        setup();
        card_put("/t", "text.txt");
        run(lines[i]);
        CHECK(card_is("/t", "text.txt"));   // kept
        CHECK(card_has("/t.gz"));
        if (!card_has("/t.gz"))
            continue;
        if (size[levels[i]])
            CHECK_EQ(card_len("/t.gz"), size[levels[i]]);   // the last level given counts
        size[levels[i]] = card_len("/t.gz");
        CHECK(gunzips_to("/t.gz", "text.txt"));
        check_released();
    }
#ifdef SOS_TAR_PROGRAM                  // another window, which isn't better for every text
    CHECK(size[1] > size[6] && size[6] != size[9]);
#else
    CHECK(size[1] > size[6] && size[6] >= size[9]);
#endif
}

// The names are relative to the directory the command started in: a `cd` while a background
// job decodes the first file doesn't send the later ones to another directory.
TEST(gunzip_many_files_keep_the_starting_directory) {
    setup();
    tick = 5000;                            // little work a step: many steps
    card_add("/a", true, "", 0);
    card_add("/b", true, "", 0);
    card_put("/a/x.txt.gz", "text.txt.gz");
    card_put("/a/y.txt.gz", "text.txt.gz");
    card_put("/b/y.txt.gz", "text.txt.gz");
    strcpy(sh.cwd, "/a");
    cd_after = 2;
    cd_to = "/b";
    run("gunzip x.txt.gz y.txt.gz");
    CHECK(card_has("/a/x.txt") && card_has("/a/y.txt"));
    CHECK(!card_has("/a/y.txt.gz"));
    CHECK(card_has("/b/y.txt.gz") && !card_has("/b/y.txt"));
    CHECK(!strcmp(sh.cwd, "/b"));
    check_released();
}

TEST(gzip_empty_and_many_files) {
    setup();
    card_add("/e", false, "", 0);
    card_put("/a", "text.txt");
    card_put("/b.gz", "text.txt.gz");
    card_add("/dir", true, "", 0);
    run("gzip e b.gz dir missing a");
    CHECK_HAS("e.gz: 20 bytes from 0 (100%)");
    CHECK_HAS("gzip: b.gz: already has a .gz suffix\n");
    CHECK_HAS("gzip: dir: is a directory\n");
    CHECK_HAS("gzip: missing: no such file\n");
    CHECK(!card_has("/e") && card_len("/e.gz") == 20);
    CHECK(!card_has("/a") && card_has("/a.gz"));
    CHECK(!card_has("/b.gz.gz") && card_has("/b.gz"));
    check_released();
    CHECK(gunzips_to("/a.gz", "text.txt"));
    run("gzip X.TGZ");
    CHECK_HAS("gzip: X.TGZ: already has a .gz suffix\n");
    check_released();
}

TEST(gzip_does_not_replace_without_f) {
    setup();
    card_put("/a", "text.txt");
    card_add("/a.gz", false, "old", 3);
    run("gzip a");
    CHECK_HAS("gzip: a.gz: already exists (-f replaces it)\n");
    CHECK(card_is("/a", "text.txt"));
    CHECK_EQ(card_len("/a.gz"), 3);
    run("gzip -f a");
    CHECK(!card_has("/a"));
    CHECK(card_len("/a.gz") > 3);
    CHECK(gunzips_to("/a.gz", "text.txt"));
    card_put("/b", "text.txt");
    card_add("/b.gz", true, "", 0);
    run("gzip -f b");
    CHECK_HAS("gzip: b.gz: is a directory\n");
    CHECK(card_is("/b", "text.txt"));
    card_put("/e", "text.txt");             // an old e.gz in use stays: the output is kept, and
    card_add("/e.gz", false, "old", 3);     // said, in its .part; the input stays, gzip fails
    fs_file_t reader;
    CHECK_EQ(fs_open(&reader, &FS_ROOT, "/e.gz", FS_O_READ), FS_OK);
    failed_calls = 0;
    run("gzip -f e");
    CHECK_HAS("gzip: /e.gz: in use by another command\n"
              "gzip: the output is in /e.gz.part\ngzip: /e.gz: not replaced\n");
    CHECK_EQ(failed_calls, 1);
    CHECK(card_len("/e.gz.part") > 3);
    CHECK_EQ(card_len("/e.gz"), 3);
    CHECK(card_is("/e", "text.txt"));
    CHECK_EQ(fs_close(&reader), FS_OK);
    check_released();
}

TEST(gzip_ctrl_c_and_card_full_leave_no_part) {
    setup();
    static uint8_t big[1 << 20];
    uint32_t x = 2463534242u;
    for (size_t i = 0; i < sizeof(big); i++) {  // random letters: ~2:1
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        big[i] = (uint8_t)("abcdefgh\n"[x % 9]);
    }
    card_add("/big", false, big, sizeof(big));
    cancel_after = 3;
    run("gzip big");
    CHECK_HAS("gzip: stopped; big.gz.part removed\n");
    CHECK(!card_has("/big.gz.part") && !card_has("/big.gz"));
    CHECK(card_has("/big"));
    check_released();

    cancel_after = 0;
    fs_mem_set_capacity(card_used() + 50000);
    run("gzip big");
    CHECK_HAS("gzip: big: card full\n");
    CHECK(!card_has("/big.gz.part") && !card_has("/big.gz"));
    CHECK(card_has("/big") && card_len("/big") == sizeof(big));
    check_released();
}

TEST(gzip_memory_protection_and_usage) {
    setup();
    card_put("/a", "text.txt");
    heap_free_now = 120 * 1024;             // gunzip would fit; gzip needs more
    run("gzip a");
    CHECK_HAS("gzip: not enough memory: needs ");
    CHECK(card_has("/a") && !card_has("/a.gz"));
    heap_free_now = 300 * 1024;             // with room, the same gzip runs
    run("gzip a");
    CHECK(card_has("/a.gz"));
    run("gunzip a.gz");
    CHECK(card_has("/a") && !card_has("/a.gz"));
    CHECK(bigjob_try_begin("tar", NULL) == NULL);
    run("gzip a");
    CHECK_HAS("busy: tar is running in another shell\n");
    bigjob_end(NULL);
    CHECK(card_has("/a") && !card_has("/a.gz"));
    card_put("/sys/r", "text.txt");
    sh.io = &io_ssh;
    sh.login_uid = 1000;
    run("gzip /sys/r");
    CHECK_HAS("gzip: r.gz.part: permission denied\n");   // the layer: /sys is root's
    run("gzip -k /sys/r");
    CHECK_HAS("gzip: r.gz.part: permission denied\n");   // the layer: /sys is root's
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    run("gzip");
    CHECK_HAS("usage: gzip [-c] [-k] [-f] [-1..-9] <file>...\n");
    run("gzip -0 a");
    CHECK_HAS("usage: gzip");
    run("gzip -x a");
    CHECK_HAS("usage: gzip");
    run("gunzip -9 a.gz");                  // levels are gzip's only
    CHECK_HAS("usage: gunzip");
    card_put("/-k", "text.txt");
    run("gzip -- -k");
    CHECK(card_has("/-k.gz") && !card_has("/-k"));
    check_released();
}

// The file layer is asked as the shell (files_cred()): the console writes, renames and deletes
// under /sys, where the layer would refuse an SSH shell's cred.
TEST(gunzip_and_gzip_change_a_protected_path_as_the_console) {
    setup();
    card_put("/sys/r.gz", "text.txt.gz");
    run("gunzip /sys/r.gz");
    CHECK(card_is("/sys/r", "text.txt"));
    CHECK(!card_has("/sys/r.gz"));
    run("gzip /sys/r");
    CHECK(card_has("/sys/r.gz") && !card_has("/sys/r"));
    CHECK(gunzips_to("/sys/r.gz", "text.txt"));
    check_released();
}

// ':' and control characters are a name's bytes (#1426), through both ways and `zcat`.
TEST(a_colon_or_a_control_character_is_a_names_byte) {
    setup();
    card_put("/a:b\001", "text.txt");
    run("gzip a:b\001");
    CHECK(card_has("/a:b\001.gz") && !card_has("/a:b\001"));
    CHECK(gunzips_to("/a:b\001.gz", "text.txt"));
    run("gunzip a:b\001.gz");
    CHECK(card_has("/a:b\001") && !card_has("/a:b\001.gz"));
    run("zcat a\001.gz");
    CHECK_HAS("zcat: a\001.gz: no such file\n");
    check_released();
}

// The root is not looked up for gzip's directory check, as FatFs's f_stat() refused it (it read no
// entry for it): gzip goes on to the output's name as before, where the layer's stat would have
// called the root a directory.
TEST(gzip_of_the_root_says_what_it_said) {
    setup();
    run("gzip /");
    CHECK_HAS("gzip: /: path too long\n");
    CHECK(!strstr(out, "is a directory"));
    check_released();
}

// --- pipes (docs/design/binary-pipes.md, phase 2) ----------------------------------------------

// A fixture's bytes (a static buffer of its own per call site is not needed: one at a time).
static uint8_t *fixture(const char *name, size_t *len) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", ARCHIVES_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "%s: can't open\n", path);
        exit(1);
    }
    static uint8_t buf[2][1 << 20];
    static int which;
    uint8_t *b = buf[which ^= 1];
    *len = fread(b, 1, sizeof(buf[0]), f);
    fclose(f);
    return b;
}

static void pipe_reset(void) {
    in_piped = out_piped = false;
    messages = 0;
}

TEST(gunzip_and_zcat_decode_a_pipe_to_their_output) {
    static const char *const lines[] = {"gunzip", "gunzip -", "zcat", "zcat -", "gunzip -c"};
    size_t zlen, tlen;
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        setup();
        const uint8_t *z = fixture("text.txt.gz", &zlen);
        const uint8_t *text = fixture("text.txt", &tlen);
        pipe_in(z, zlen, false);
        out_piped = true;
        write_space = 700;                  // the next command's room: the output waits for it
        run(lines[i]);
        if (!strcmp(lines[i], "gunzip -c")) {     // -c and no file: the pipe too
            CHECK_EQ(out_len, tlen);
        }
        CHECK_EQ(out_len, tlen);
        CHECK(out_len == tlen && !memcmp(out, text, tlen));
        CHECK_EQ(in_pos, zlen);
        CHECK_EQ(failed_calls, 0);
        CHECK_EQ(messages, 0);
        CHECK(!card_has("/-") && !card_has("/-.part"));
        check_released();
    }
    pipe_reset();
}

// A bad stream says why and tells the line; a failed input is said as such.
// All that came is decoded and written before the pipe is asked again: its next piece may never come.
TEST(a_silent_pipe_holds_nothing_back) {
    size_t zlen, tlen;
    const uint8_t *z = fixture("text.txt.gz", &zlen);
    static uint8_t two[1 << 18];
    CHECK(2 * zlen <= sizeof(two));
    memcpy(two, z, zlen);
    memcpy(two + zlen, z, zlen);
    fixture("text.txt", &tlen);
    for (in_chunk = 700; in_chunk < 1500; in_chunk += 37) {
        setup();
        pipe_in(two, 2 * zlen, false);
        out_piped = true;
        in_quiet_at = zlen;
        in_quiet = 1;                       // the first time it is asked again
        run("gunzip");
        CHECK_EQ(out_at_quiet, tlen);
        CHECK_EQ(out_len, 2 * tlen);
        check_released();
    }
    in_chunk = 1000;
    in_quiet_at = 0;
    pipe_reset();
}

TEST(gunzip_of_a_bad_pipe_fails_the_line) {
    setup();
    size_t len;
    const uint8_t *z = fixture("baddata.gz", &len);
    pipe_in(z, len, false);
    out_piped = true;
    run("gunzip");
    CHECK_HAS("gunzip: -: ");
    CHECK_EQ(failed_calls, 1);
    check_released();

    setup();
    z = fixture("text.txt.gz", &len);
    pipe_in(z, len / 2, true);              // the writer failed halfway
    out_piped = true;
    run("zcat");
    CHECK_HAS("zcat: -: input failed\n");
    CHECK_EQ(failed_calls, 1);
    check_released();

    setup();
    pipe_in(z, len / 2, false);             // ended cleanly, but in the middle of the member
    out_piped = true;
    run("gunzip");
    CHECK_EQ(failed_calls, 1);
    check_released();
    pipe_reset();
}

// gzip of a pipe: what comes out is a gzip stream of exactly the input.
static bool gunzips_back(const uint8_t *z, size_t zlen, const uint8_t *want, size_t wlen) {
    gz_t g;
    if (!gz_init(&g))
        return false;
    static uint8_t got[1 << 20];
    size_t total = 0;
    const uint8_t *in = z;
    size_t left = zlen;
    bool ok = true;
    while (ok && (left || gz_pending(&g))) {
        size_t n;
        ok = gz_feed(&g, &in, &left, got + total, sizeof(got) - total, &n);
        total += n;
    }
    ok = ok && gz_finish(&g);
    gz_end(&g);
    return ok && total == wlen && !memcmp(got, want, wlen);
}

TEST(gzip_encodes_a_pipe_and_c_a_file) {
    setup();
    size_t tlen;
    const uint8_t *text = fixture("text.txt", &tlen);
    pipe_in(text, tlen, false);
    out_piped = true;
    write_space = 500;
    run("gzip -9");
    CHECK(out_len > 0 && out_len < tlen);
    CHECK(gunzips_back((const uint8_t *)out, out_len, text, tlen));
    CHECK_EQ(failed_calls, 0);
    check_released();

    setup();
    in_piped = false;
    card_put("/t", "text.txt");
    out_piped = true;
    run("gzip -c t");
    CHECK(gunzips_back((const uint8_t *)out, out_len, text, tlen));
    CHECK(card_has("/t") && !card_has("/t.gz") && !card_has("/t.gz.part"));
    check_released();

    setup();
    card_put("/t.gz", "text.txt.gz");
    run("gunzip -c t.gz");                  // to the output; the input stays
    CHECK_EQ(out_len, tlen);
    CHECK(card_has("/t.gz") && !card_has("/t"));
    check_released();
    pipe_reset();
}

// gzip refuses to write compressed data to the terminal, as GNU gzip does (no -f override).
TEST(gzip_refuses_the_terminal) {
    setup();
    size_t tlen;
    const uint8_t *text = fixture("text.txt", &tlen);
    pipe_in(text, tlen, false);
    out_piped = false;
    run("gzip");
    CHECK_HAS("gzip: compressed data not written to the terminal; use > <file> or | <command>\n");
    CHECK_EQ(in_pos, 0);
    CHECK_EQ(failed_calls, 1);
    card_put("/t", "text.txt");
    in_piped = false;
    run("gzip -c t");
    CHECK_HAS("compressed data not written to the terminal");
    check_released();
    pipe_reset();
}

// No pipe in: the usage, never the keyboard; `-` is then a name like any other.
TEST(no_pipe_means_usage) {
    setup();
    pipe_reset();
    run("gunzip");
    CHECK_HAS("usage: gunzip [-c] [-k] [-f] <file>...\n       <command> | gunzip\n");
    run("zcat");
    CHECK_HAS("usage: zcat <file>\n       <command> | zcat\n");
    run("gzip");
    CHECK_HAS("usage: gzip [-c]");
    run("gunzip -");
    CHECK_HAS("gunzip: -: unknown suffix (.gz or .tgz)\n");
    check_released();
}

// A small input that inflates to a lot only makes many steps, each output waiting for room.
TEST(a_bomb_through_a_pipe_is_paced) {
    setup();
    size_t zlen;
    const uint8_t *z = fixture("zeros1m.gz", &zlen);
    pipe_in(z, zlen, false);
    out_piped = true;
    write_space = 1000;
    run("gunzip");
    CHECK_EQ(out_len, 1u << 20);
    CHECK(steps > 1);                       // each write within the room (shell_write checks)
    check_released();
    pipe_reset();
}

TEST(ctrl_c_stops_gunzip_of_a_pipe) {
    setup();
    size_t zlen;
    const uint8_t *z = fixture("zeros1m.gz", &zlen);
    pipe_in(z, zlen, false);
    out_piped = true;
    write_space = 1000;
    cancel_after = 5;
    run("gunzip");
    CHECK(out_len < (1u << 20));
    check_released();
    pipe_reset();
}

#ifdef SOS_GZIP_PSRAM
// --- over a PSRAM pool, as on the Plus 2 W (test_gzip_psram; psram.md §5, §8.1) ---------------
//
// The job holds file handles but stays in SRAM: the coder's state in it is touched for every byte
// (zcat was 22 % slower with it in the pool). So the start's check counts all of it, and only
// inflate's window goes to the pool (gz_heap_sram()).

#define POOL (2u << 20)
static _Alignas(16) uint8_t region[POOL];
static void *fill[64];

TEST(the_job_stays_in_sram_and_is_counted_the_window_goes_to_the_pool) {
    setup();
    card_put("/a.gz", "text.txt.gz");
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
    size_t fb = heap_bulk_fallbacks();
    heap_free_now = 300 * 1024;
    run("zcat a.gz");
    CHECK_HAS("6000\n");
    CHECK_EQ(files_pool_most, 0);           // the job: SRAM
    size_t job = files_sram_most;           // the job and the names' copy (the window is HEAP_ZLIB's)
    CHECK(job >= 4096);
    CHECK_EQ(heap_bulk_fallbacks(), fb);    // the window: the pool
    check_released();
    // Room for the reserve, zlib's SRAM part and half the job: refused, the job counts whole.
    heap_free_now = heap_reserve() + gz_heap_sram() + job / 2;
    run("zcat a.gz");
    CHECK_HAS("zcat: not enough memory: needs ");
    pipe_reset();
    // Room for all of it: admitted.
    heap_free_now = heap_reserve() + gz_heap_sram() + job;
    run("zcat a.gz");
    CHECK_HAS("6000\n");
    CHECK(!strstr(out, "not enough memory"));
    CHECK_EQ(files_pool_most, 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    check_released();
    // A full pool: the window would land in SRAM too, so the same room no longer does.
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free());
    run("zcat a.gz");
    CHECK_HAS("zcat: not enough memory: needs ");
    for (int i = 0; i < 64; i++)
        heap_release(HEAP_HEALTH, fill[i]);
    check_released();
    psheap_reset_for_test();
    pipe_reset();                           // the refusal's message
}
#endif

// The output file has the input's mode under the mask, and root's keeps the owner.
static void has_perm(const char *path, unsigned mode, unsigned uid, unsigned gid) {
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, path, &st), FS_OK);
    CHECK_EQ(st.mode & 07777, mode);
    CHECK_EQ(st.uid, uid);
    CHECK_EQ(st.gid, gid);
}

TEST(the_output_keeps_the_inputs_mode_and_owner) {
    setup();
    card_add("/notes", false, "text\n", 5);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/notes", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/notes", 0600), FS_OK);
    run("gzip /notes");
    has_perm("/notes.gz", 0600, 1000, 1000);
    run("gunzip /notes.gz");
    has_perm("/notes", 0600, 1000, 1000);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/notes", 0700), FS_OK);
    run("gzip -k /notes");
    has_perm("/notes.gz", 0700, 1000, 1000);
    // Over an existing output: the input's, not the old file's.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/notes.gz", 0, 0), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/notes.gz", 0644), FS_OK);
    run("gzip -f /notes");
    has_perm("/notes.gz", 0700, 1000, 1000);
    // Under the mask, as a copy.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/notes.gz", 0666), FS_OK);
    run("gunzip /notes.gz");
    has_perm("/notes", 0644, 1000, 1000);
    // A user's output is their own. A group that isn't theirs gets no more than others.
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/notes", 1000, 1001), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/notes", 0640), FS_OK);
    sh.io = &io_ssh;
    sh.login_uid = 1000;
    run("gzip -k /notes");
    has_perm("/notes.gz", 0600, 1000, 1000);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/notes", 0, 1000), FS_OK);
    run("gzip -f /notes");
    has_perm("/notes.gz", 0640, 1000, 1000);
}

// Another file in the temporary's place keeps its own mode and owner, and nothing is installed.
TEST(another_file_in_the_temporarys_place_is_left_as_it_is) {
    setup();
    static uint8_t data[64 << 10];
    memset(data, 'a', sizeof(data));
    card_add("/u", true, NULL, 0);
    card_add("/u/in", true, NULL, 0);
    card_add("/u/stash", true, NULL, 0);
    card_add("/u/in/x", false, data, sizeof(data));
    card_add("/u/stash/x.gz.part", false, "of root", 7);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/u/in/x", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/u/stash/x.gz.part", 0600), FS_OK);
    dirs_move_after = 1;
    run("gzip -k /u/in/x");
    CHECK(out && strstr(out, "another file is in the temporary file's place"));
    has_perm("/u/in/x.gz.part", 0600, 0, 0);
    CHECK(!card_has("/u/in/x.gz"));
}

// gunzip too, and a stopped one says the temporary is left.
TEST(gunzip_leaves_another_file_in_the_temporarys_place) {
    for (int stop = 0; stop < 2; stop++) {
        setup();
        static uint8_t data[64 << 10];
        memset(data, 'a', sizeof(data));
        card_add("/u", true, NULL, 0);
        card_add("/u/in", true, NULL, 0);
        card_add("/u/stash", true, NULL, 0);
        card_add("/u/in/x", false, data, sizeof(data));
        run("gzip /u/in/x");
        card_add("/u/stash/x.part", false, "theirs", 6);
        dirs_move_after = 1;
        cancel_after = stop ? 2 : 0;
        run("gunzip /u/in/x.gz");
        CHECK(out && strstr(out, "gunzip: /u/in/x.part is left: another file is in"));
        CHECK(card_has("/u/in/x.part") && !card_has("/u/in/x"));
        CHECK(!strstr(out, "not removed") && !strstr(out, "x.part removed"));
        CHECK(!stop || strstr(out, "gunzip: stopped\n"));
    }
}

// The mode and owner can't be given: the input stays and no .part is left; with -f over an
// output, that one stays.
TEST(an_output_that_cannot_take_the_mode_is_not_installed) {
    setup();
    card_add("/notes", false, "text\n", 5);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/notes", 0700), FS_OK);
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    run("gzip /notes");
    fs_mem_fail(FS_MEM_SET_MODE, 0, FS_OK);
    CHECK(card_has("/notes") && !card_has("/notes.gz") && !card_has("/notes.gz.part"));
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/notes", 1000, 1000), FS_OK);
    fs_mem_fail(FS_MEM_SET_OWNER, 1, FS_IO);
    run("gzip /notes");
    fs_mem_fail(FS_MEM_SET_OWNER, 0, FS_OK);
    CHECK(card_has("/notes") && !card_has("/notes.gz") && !card_has("/notes.gz.part"));
    // Over an output that is there: it stays as it was, and the new one is kept and said.
    card_add("/notes.gz", false, "old", 3);
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    run("gzip -f /notes");
    fs_mem_fail(FS_MEM_SET_MODE, 0, FS_OK);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/notes.gz", &st), FS_OK);
    CHECK_EQ(st.size, 3);
    CHECK(card_has("/notes") && card_has("/notes.gz.part"));
}

#ifdef SOS_TAR_PROGRAM
// --- the program, between its calls --------------------------------------------------------------

#define THEIRS 1001                 // somebody else's uid and gid
static const struct { const char *line, *in, *out, *part, *text, *made; bool force; } WORK[] = {
    { "gzip /d/x", "/d/x", "/d/x.gz", "/d/x.gz.part", "text.txt", NULL, false },
    { "gzip -f /d/x", "/d/x", "/d/x.gz", "/d/x.gz.part", "text.txt", NULL, true },
    { "gunzip /d/x.gz", "/d/x.gz", "/d/x", "/d/x.part", "text.txt.gz", "text.txt", false },
    { "gunzip -f /d/x.gz", "/d/x.gz", "/d/x", "/d/x.part", "text.txt.gz", "text.txt", true },
};
#define WORKS (sizeof WORK / sizeof *WORK)

static void work_setup(size_t w) {
    setup();
    card_add("/d", true, NULL, 0);
    card_put(WORK[w].in, WORK[w].text);
    CHECK_EQ(fs_set_owner(&FS_ROOT, WORK[w].in, 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, WORK[w].in, 0640), FS_OK);
    if (WORK[w].force)
        card_add(WORK[w].out, false, "the old one", 11);
}

static bool card_text(const char *path, const char *text) {
    char got[32];
    size_t n = 0;
    return fs_mem_get(path, got, sizeof got, &n) == FS_OK && n == strlen(text) && !memcmp(got, text, n);
}

// The whole result, with the input's mode and owner.
static bool is_result(size_t w, const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_ROOT, path, &st) == FS_OK && st.uid == 1000 && st.gid == 1000 && (st.mode & 07777) == 0640 &&
           (WORK[w].made ? card_is(path, WORK[w].made) : gunzips_to(path, WORK[w].text));
}

TEST(program_stopped_at_each_call_leaves_the_input_or_the_output) {
    for (size_t w = 0; w < WORKS; w++) {
        int all = 2;
        for (int k = 0; k < all; k++) {     // the first: whole
            work_setup(w);
            cancel_after = k;
            run(WORK[w].line);
            cancel_after = 0;
            if (!k)
                all = steps;
            CHECK(!card_has(WORK[w].part));
            bool there = card_has(WORK[w].out), old = there && card_text(WORK[w].out, "the old one");
            CHECK_EQ(there && !old, is_result(w, WORK[w].out));
            CHECK(card_has(WORK[w].in) ? card_is(WORK[w].in, WORK[w].text) : is_result(w, WORK[w].out));
            CHECK(k || (!old && there && !card_has(WORK[w].in)));
            CHECK(!WORK[w].force || there);
            check_released();
        }
        CHECK(all > 20);
    }
}

static size_t work;                 // the one under way
static bool bare;                   // the new card has none of its names
static void new_card(void) {
    fs_mem_card_change(false);
    card_add("/d", true, NULL, 0);
    for (int i = 0; !bare && i < 3; i++) {
        const char *path = i == 0 ? WORK[work].in : i == 1 ? WORK[work].out : WORK[work].part;
        card_add(path, false, "theirs", 6);
        CHECK_EQ(fs_set_owner(&FS_ROOT, path, THEIRS, THEIRS), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_ROOT, path, 0606), FS_OK);
    }
}

TEST(program_changes_nothing_on_another_card) {
    for (work = 0; work < WORKS; work++)
        for (int none = 0; none < 2; none++) {
            bare = none;
            work_setup(work);
            run(WORK[work].line);
            int all = steps, from = first_look + 1;
            CHECK(first_look > 0 && from < all);
            for (int k = from; k < all; k++) {
                work_setup(work);
                at_call = k;
                at_call_do = new_card;
                run(WORK[work].line);
                CHECK(!at_call_do);
                for (int i = 0; i < 3; i++) {
                    const char *path = i == 0 ? WORK[work].in : i == 1 ? WORK[work].out : WORK[work].part;
                    fs_stat_t st;
                    bool as_it_was = bare ? !card_has(path) : card_text(path, "theirs") && fs_stat(&FS_ROOT, path, &st) == FS_OK &&
                                                                  st.uid == THEIRS && (st.mode & 07777) == 0606;
                    if (!as_it_was)
                        fprintf(stderr, "  %s, call %d of %d, %s: %s\n", WORK[work].line, k, all, path, out);
                    CHECK(as_it_was);
                }
                check_released();
            }
        }
}

// Nor does it show what is there.
TEST(program_reads_nothing_of_another_card) {
    static const char *const LINE[] = { "zcat /d/x.gz", "gunzip -c /d/x.gz", "gunzip -c /d/y.gz /d/x.gz" };
    work = 2;                               // whose input it is
    bare = false;
    for (size_t i = 0; i < sizeof LINE / sizeof *LINE; i++)
        for (int k = 0, all = 1, from = 0; k < all; k++) {
            if (k && k < from)
                continue;
            work_setup(work);
            card_put("/d/y.gz", "text.txt.gz");
            at_call = k;
            at_call_do = k ? new_card : NULL;
            run(LINE[i]);
            if (!k)
                all = steps, from = first_look + 1;
            CHECK(!strstr(out, "not in gzip format") && !strstr(out, "theirs"));
            check_released();
        }
}

// Somebody who may change names there puts a file of their own at one of the three, the one that was there away.
static const char *seized;
static bool placed;
static void seize(void) {
    placed = false;
    if (card_has(seized) && fs_rename(&FS_ROOT, seized, "/d/away.gz", 0) != FS_OK)
        return;                             // it is being written
    card_add(seized, false, "theirs", 6);
    CHECK_EQ(fs_set_owner(&FS_ROOT, seized, THEIRS, THEIRS), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, seized, 0606), FS_OK);
    placed = true;
}

// Each file is theirs as they made it, or not theirs at all and no wider than the input.
static void nothing_given(const char *path) {
    fs_stat_t st;
    if (fs_stat(&FS_ROOT, path, &st) != FS_OK)
        return;
    if (card_text(path, "theirs")) {
        CHECK(st.uid == THEIRS && (st.mode & 07777) == 0606);
        return;
    }
    CHECK(st.uid != THEIRS && st.gid != THEIRS);
    CHECK(!(st.mode & 07777 & ~(card_text(path, "the old one") ? 0644 : 0640)));
}
static const char *watched[4];
static bool watch(int number, const char *path) {
    for (size_t i = 0; i < 4; i++)
        nothing_given(watched[i]);
    return before_call(number, path);
}

TEST(program_gives_nothing_to_a_file_put_there_meanwhile) {
    for (size_t w = 0; w < WORKS; w++)
        for (int which = 0; which < 3; which++) {
            work_setup(w);
            run(WORK[w].line);
            int all = steps, from = which ? 1 : first_open + 1;      // before that, theirs is the input
            unsigned put_there = 0;
            for (int k = from; k < all; k++) {
                work_setup(w);
                seized = which == 0 ? WORK[w].in : which == 1 ? WORK[w].part : WORK[w].out;
                watched[0] = WORK[w].in, watched[1] = WORK[w].part, watched[2] = WORK[w].out, watched[3] = "/d/away.gz";
                at_call = k;
                at_call_do = seize;
                each_call = watch;
                run(WORK[w].line);
                each_call = NULL;
                CHECK(!at_call_do);
                for (size_t i = 0; i < 4; i++)
                    nothing_given(watched[i]);
                bool stays = card_has(seized) && card_text(seized, "theirs");
                put_there += stays;
                // Theirs is replaced at the output's name with -f alone, and never deleted.
                if (placed && !stays && !(which == 2 && WORK[w].force)) {
                    fprintf(stderr, "  %s, call %d of %d: %s\n", WORK[w].line, k, all, out);
                    CHECK(!"theirs is gone");
                }
                // What was read is still somewhere, or the result is.
                if (which == 0 && stays)            // in the way of the look into the result
                    CHECK_EQ(fs_remove(&FS_ROOT, WORK[w].in), FS_OK);
                CHECK(card_is(WORK[w].in, WORK[w].text) || card_is("/d/away.gz", WORK[w].text) || is_result(w, WORK[w].out) ||
                      is_result(w, "/d/away.gz"));
                check_released();
            }
            CHECK(put_there > 0);
        }
}

// Somebody dates the input anew while it is read, which works though it is open: it may be another text by then, and stays.
static bool dated;
static void date_input(void) { dated = fs_set_times(&FS_ROOT, WORK[work].in, (fs_time_t){ 1700000000, 0 }) == FS_OK; }

TEST(program_keeps_an_input_that_changed_while_it_was_read) {
    for (work = 0; work < WORKS; work++) {
        work_setup(work);
        run(WORK[work].line);
        int from = first_open + 2, all = steps;        // after the look at the open file
        unsigned kept = 0;
        for (int k = from; k < all - 1; k++) {
            work_setup(work);
            at_call = k;
            at_call_do = date_input;
            run(WORK[work].line);
            CHECK(!dated || card_has(WORK[work].in));       // not: it was deleted by then
            kept += strstr(out, "or was written to") != NULL;
        }
        CHECK(kept > 10);
    }
}

// Its own user writes to the input, which works once the program has closed it: it isn't deleted then.
static bool added;
static void add_to_input(void) {
    fs_file_t f;
    if ((added = fs_open(&f, &FS_ROOT, WORK[work].in, FS_O_WRITE | FS_O_APPEND) == FS_OK)) {
        size_t n;
        CHECK_EQ(fs_write(&f, "more", 4, &n), FS_OK);
        CHECK_EQ(fs_close(&f), FS_OK);
    }
}

TEST(program_keeps_an_input_that_was_written_to) {
    for (work = 0; work < WORKS; work++) {
        work_setup(work);
        run(WORK[work].line);
        int all = steps, from = first_open + 1;
        unsigned kept = 0;
        for (int k = from; k < all; k++) {
            work_setup(work);
            at_call = k;
            at_call_do = add_to_input;
            run(WORK[work].line);
            CHECK(!at_call_do);
            if (added && card_has(WORK[work].in)) {
                kept++;
                CHECK_HAS("or was written to");
            } else if (added) {
                CHECK(k == all - 1);            // after it was deleted: a file of its own, by then without the text
            }
        }
        CHECK(kept > 0);
    }
}

TEST(program_by_another_name_does_nothing) {
    work_setup(0);
    char other[] = "/var/bin/unpack", right[] = "/var/bin/gzip", file[] = "/d/x", *argv[] = { other, file, NULL };
    out_clear();
    tar_program_before = NULL;
    CHECK_EQ(tar_program_run(SOS_TAR_PROGRAM, &sh, 2, argv), 2);
    CHECK_HAS("gzip, gunzip or zcat");
    argv[0] = right;
    CHECK_EQ(tar_program_run(SOS_TAR_PROGRAM, &sh, 2, argv), 0);
    CHECK(is_result(0, "/d/x.gz"));
}

TEST(program_says_that_its_output_is_cut) {
    size_t n;
    const uint8_t *gz = fixture("text.txt.gz", &n);
    for (int cut = 0; cut < 2; cut++) {
        setup();
        out_piped = true;
        pipe_in(gz, cut ? n / 2 : n, false);
        run("zcat");
        CHECK_EQ(tar_program_cut, cut);
        pipe_reset();
    }
}
#endif

TEST_MAIN(
#ifdef SOS_GZIP_PSRAM
    RUN(the_job_stays_in_sram_and_is_counted_the_window_goes_to_the_pool);
#endif
    RUN(the_table_follows_the_rule);
    RUN(gunzip_and_zcat_decode_a_pipe_to_their_output);
    RUN(a_silent_pipe_holds_nothing_back);
    RUN(gunzip_of_a_bad_pipe_fails_the_line);
    RUN(gzip_encodes_a_pipe_and_c_a_file);
    RUN(gzip_refuses_the_terminal);
    RUN(no_pipe_means_usage);
    RUN(a_bomb_through_a_pipe_is_paced);
    RUN(ctrl_c_stops_gunzip_of_a_pipe);
    RUN(gunzip_replaces_x_gz_with_x);
    RUN(gunzip_deletes_only_the_file_it_read);
    RUN(gunzip_stops_when_the_card_changes_and_deletes_nothing);
    RUN(gunzip_k_keeps_the_input_and_tgz_gives_tar);
    RUN(gunzip_does_not_replace_without_f);
    RUN(gunzip_never_overwrites_a_part);
    RUN(gunzip_goes_on_after_a_bad_file);
    RUN(gunzip_file_mode_failures_fail_the_command);
    RUN(gunzip_errors_delete_the_output);
    RUN(gunzip_notes_trailing_zeros);
    RUN(ctrl_c_leaves_no_part);
    RUN(a_full_card_stops_with_card_full);
    RUN(zcat_prints_paced_by_the_terminal);
    RUN(zlib_heap_is_taken_at_the_start);
    RUN(a_lost_decoder_ends_one_file);
    RUN(memory_and_one_at_a_time);
    RUN(connections_opening_raise_the_keep);
    RUN(protected_paths_and_usage);
    RUN(gzip_replaces_x_with_x_gz);
    RUN(a_files_output_is_written_in_whole_pieces);
    RUN(a_failed_last_write_fails_the_file);
    RUN(a_cut_input_writes_nothing_more);
    RUN(gzip_levels_and_k);
    RUN(gzip_empty_and_many_files);
    RUN(gunzip_many_files_keep_the_starting_directory);
    RUN(gzip_does_not_replace_without_f);
    RUN(gzip_ctrl_c_and_card_full_leave_no_part);
    RUN(gunzip_and_gzip_change_a_protected_path_as_the_console);
    RUN(a_colon_or_a_control_character_is_a_names_byte);
    RUN(gzip_of_the_root_says_what_it_said);
    RUN(gzip_memory_protection_and_usage);
    RUN(the_output_keeps_the_inputs_mode_and_owner);
    RUN(an_output_that_cannot_take_the_mode_is_not_installed);
    RUN(another_file_in_the_temporarys_place_is_left_as_it_is);
    RUN(gunzip_leaves_another_file_in_the_temporarys_place);
#ifdef SOS_TAR_PROGRAM
    RUN(program_stopped_at_each_call_leaves_the_input_or_the_output);
    RUN(program_changes_nothing_on_another_card);
    RUN(program_reads_nothing_of_another_card);
    RUN(program_gives_nothing_to_a_file_put_there_meanwhile);
    RUN(program_keeps_an_input_that_was_written_to);
    RUN(program_keeps_an_input_that_changed_while_it_was_read);
    RUN(program_by_another_name_does_nothing);
    RUN(program_says_that_its_output_is_cut);
#endif
    fs_mem_reset();
    free(out);
)
