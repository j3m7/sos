// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/gzip.c: gunzip, zcat and gzip as the shell runs them, over a card in
// memory that stands in for FatFs (tests/stubs/ff.h), with the real files.c, gz.c, gzw.c,
// bigjob.c and zlib, on the files of tests/data/archives/. The output name, -k and -f, the .part
// renamed only on success and deleted on an error, Ctrl-C and a full card; trailing zeros;
// zcat's output paced by the terminal's space; gzip's levels, its refusals (.gz names,
// directories) and its output read back by gunzip; the memory check, the one-at-a-time rule,
// and the heap given back.

#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/gz.h"
#include "files/gzw.h"
#include "files/gzip.h"
#include "files/sdcard.h"
#include "shell/complete.h"
#include "shell/shell.h"
#include "fs_stub_backend.h"
#include "test.h"

#ifndef ARCHIVES_DIR
#error "ARCHIVES_DIR: tests/data/archives"
#endif

// --- a card in memory -------------------------------------------------------------------------

#define CARD_FILES 16

static struct {
    char path[256];             // absolute; "" for a free slot
    bool dir;
    uint8_t *data;
    size_t len;
} card[CARD_FILES];
static size_t card_room;        // bytes the card holds in all (a full card: writes stop short)
static int syncs;

static size_t card_used(void) {
    size_t n = 0;
    for (int i = 0; i < CARD_FILES; i++)
        if (card[i].path[0])
            n += card[i].len;
    return n;
}

static void card_clear(void) {
    for (int i = 0; i < CARD_FILES; i++)
        free(card[i].data);
    memset(card, 0, sizeof(card));
    card_room = 64u << 20;
    syncs = 0;
}

static int card_find(const char *path) {
    for (int i = 0; i < CARD_FILES; i++)
        if (card[i].path[0] && !strcmp(card[i].path, path))
            return i;
    return -1;
}

static int card_add(const char *path, bool dir, const void *data, size_t len) {
    for (int i = 0; i < CARD_FILES; i++)
        if (!card[i].path[0]) {
            snprintf(card[i].path, sizeof(card[i].path), "%s", path);
            card[i].dir = dir;
            free(card[i].data);
            card[i].data = malloc(len ? len : 1);
            memcpy(card[i].data, data, len);
            card[i].len = len;
            return i;
        }
    return -1;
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
    CHECK(card_add(path, false, buf, n) >= 0);
}

// Does the card's `path` hold what the fixture holds?
static bool card_is(const char *path, const char *fixture) {
    char name[512];
    snprintf(name, sizeof(name), "%s/%s", ARCHIVES_DIR, fixture);
    FILE *f = fopen(name, "rb");
    if (!f)
        return false;
    static uint8_t buf[1 << 20];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    int i = card_find(path);
    return i >= 0 && card[i].len == n && !memcmp(card[i].data, buf, n);
}

static uint64_t now, tick;      // the clock moves `tick` on each reading

uint64_t time_us_64(void) {
    return now += tick;
}

FSIZE_t test_f_size(const FIL *fp) {
    return card[fp->slot].len;
}

FRESULT f_open(FIL *fp, const char *path, uint8_t mode) {
    if (!strcmp(path, "/"))
        return FR_INVALID_NAME;             // FatFs reads no entry for the root
    int i = card_find(path);
    if (i >= 0 && card[i].dir)
        return FR_DENIED;
    if (i >= 0 && (mode & FA_CREATE_NEW) == FA_CREATE_NEW)
        return FR_EXIST;
    if (mode & FA_WRITE) {
        if (i < 0)
            i = card_add(path, false, "", 0);
        if (i < 0)
            return FR_DENIED;
        card[i].len = 0;
    } else if (i < 0) {
        return FR_NO_FILE;
    }
    fp->slot = i;
    fp->mode = mode;
    fp->pos = 0;
    return FR_OK;
}

FRESULT f_close(FIL *fp) {
    (void)fp;
    return FR_OK;
}

FRESULT f_sync(FIL *fp) {
    (void)fp;
    syncs++;
    return FR_OK;
}

FRESULT f_read(FIL *fp, void *buf, UINT btr, UINT *br) {
    size_t left = card[fp->slot].len - fp->pos;
    *br = btr < left ? btr : (UINT)left;
    memcpy(buf, card[fp->slot].data + fp->pos, *br);
    fp->pos += *br;
    return FR_OK;
}

FRESULT f_write(FIL *fp, const void *buf, UINT btw, UINT *bw) {
    size_t used = card_used();
    size_t room = card_room > used ? card_room - used : 0;
    *bw = btw < room ? btw : (UINT)room;
    size_t end = fp->pos + *bw;
    card[fp->slot].data = realloc(card[fp->slot].data, end ? end : 1);
    memcpy(card[fp->slot].data + fp->pos, buf, *bw);
    fp->pos = end;
    if (end > card[fp->slot].len)
        card[fp->slot].len = end;
    return FR_OK;
}

FRESULT f_stat(const char *path, FILINFO *fno) {
    if (!strcmp(path, "/"))
        return FR_INVALID_NAME;             // as FatFs: the root has no entry to read
    int i = card_find(path);
    if (i < 0)
        return FR_NO_FILE;
    memset(fno, 0, sizeof(*fno));
    fno->fsize = card[i].len;
    fno->fattrib = card[i].dir ? AM_DIR : 0;
    return FR_OK;
}

// swap_after: the card is pulled and one put back after that many steps (#446); deletes after it
// are counted in unlinks_after_swap (there must be none: the names are the new card's).
static int steps;
static int swap_after, unlinks_after_swap;

FRESULT f_unlink(const char *path) {
    if (swap_after && steps > swap_after)
        unlinks_after_swap++;
    int i = card_find(path);
    if (i < 0)
        return FR_NO_FILE;
    card[i].path[0] = '\0';
    return FR_OK;
}

// low_after_rename: heap_free() says this from the next rename on (a file done), 0: never.
static size_t heap_free_now, low_after_rename;

FRESULT f_rename(const char *path_old, const char *path_new) {
    if (low_after_rename)
        heap_free_now = low_after_rename;
    int i = card_find(path_old);
    if (i < 0)
        return FR_NO_FILE;
    if (card_find(path_new) >= 0)
        return FR_EXIST;
    snprintf(card[i].path, sizeof(card[i].path), "%s", path_new);
    return FR_OK;
}

// files.c's other commands aren't run here.
FRESULT f_lseek(FIL *fp, FSIZE_t ofs) { fp->pos = ofs; return FR_OK; }
FRESULT f_opendir(DIR *dp, const char *path) {
    (void)dp;
    return strcmp(path, "/") ? FR_NO_PATH : FR_OK;  // the root opens: the layer's stat of it
}
FRESULT f_readdir(DIR *dp, FILINFO *fno) { (void)dp; fno->fname[0] = '\0'; return FR_OK; }
FRESULT f_closedir(DIR *dp) { (void)dp; return FR_OK; }
FRESULT f_mkdir(const char *path) { (void)path; return FR_DENIED; }

const char *FRESULT_str(FRESULT i) {
    (void)i;
    return "error";
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}

bool sdcard_mounted(void) {
    return true;
}

// The mounted card (#446): a test bumps it to act out a card pulled and put back mid-job.
static uint32_t card_gen = 1;
uint32_t sdcard_generation(void) {
    return card_gen;
}

// heap_free_now (above): what heap_free() says

size_t heap_free(void) {
    return heap_free_now;
}

// The directory tables giving their memory back for an admission (core/heaptag.c's heap_reclaim()):
// `reclaimable` more bytes free.
void dirtable_reclaim(void);
static size_t reclaimable;
static unsigned reclaims;
void dirtable_reclaim(void) {
    reclaims++;
    heap_free_now += reclaimable;
    reclaimable = 0;
}

// --- a shell ------------------------------------------------------------------------------------

static char *out;
static size_t out_len, out_cap;
static int write_space;         // what shell_write_space() says
static int cancel_after;        // shell_run_job cancels the job after this many steps (0: never)
static int cd_after;            // ... and sets sh->cwd to cd_to after this many (a `cd` typed while
static const char *cd_to;       // a background job runs: it is stepped on the live shell)

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    CHECK(len <= (size_t)write_space);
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
static int failed_calls;

bool shell_input_piped(const shell_t *s) {
    (void)s;
    return in_piped;
}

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
    in_gap = !in_gap;
    if (in_gap)
        return 0;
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

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    zlib_at_start = heap_tag_used(HEAP_ZLIB);
    steps = 0;
    while (true) {
        if (cancel_after && steps == cancel_after) {
            CHECK(!step(sh, arg, true));
            return;
        }
        if (swap_after && steps == swap_after)
            card_gen++;
        if (cd_after && steps == cd_after)
            strcpy(sh->cwd, cd_to);
        steps++;
        if (!step(sh, arg, false))
            return;
        if (steps >= 100000) {      // a job that never ends: one failure, not one a step
            CHECK(!"the job never ended");
            return;
        }
    }
}

static const shell_io_t io_console = {.name = "console", .admin = true};
static const shell_io_t io_ssh = {.name = "ssh", .admin = false};
static shell_t sh;

static void out_clear(void) {
    out_len = 0;
    if (out)
        out[0] = '\0';
}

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
    for (const shell_cmd_t *c = gzip_commands; c->name; c++)
        if (!strcmp(argv[0], c->name)) {
            c->runv(&sh, argc, argv);
            return;
        }
    fprintf(stderr, "  no such command: %s\n", argv[0]);
    CHECK(false);
}

static void setup(void) {
    card_clear();
    fs_init(&fs_stub_backend);          // the helpers on the layer reach this card
    heap_free_now = 300 * 1024;
    low_after_rename = 0;
    zlib_at_start = 0;
    write_space = 4096;
    cancel_after = cd_after = 0;
    swap_after = unlinks_after_swap = 0;
    card_gen = 1;
    tick = 1000;
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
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
    CHECK(card_find("/text.txt.gz") < 0);
    CHECK(card_find("/text.txt.part") < 0);
    CHECK_HAS("text.txt: 28893 bytes in ");
    CHECK(steps > 1);                       // in steps, not all at once
    check_released();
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
        CHECK_EQ(unlinks_after_swap, 0);
        CHECK(card_find("/text.txt.gz") >= 0);  // the input stays
        CHECK(card_find("/text.txt") < 0);
        CHECK(card_find("/text.txt.part") >= 0);
        check_released();
    }
}

TEST(gunzip_k_keeps_the_input_and_tgz_gives_tar) {
    setup();
    card_put("/d.tgz", "multi.gz");
    run("gunzip -k /d.tgz");
    CHECK(card_is("/d.tar", "text.txt"));
    CHECK(card_find("/d.tgz") >= 0);
    check_released();
}

TEST(gunzip_does_not_replace_without_f) {
    setup();
    card_put("/a.gz", "text.txt.gz");
    card_add("/a", false, "old", 3);
    run("gunzip a.gz");
    CHECK_HAS("gunzip: a: already exists (-f replaces it)");
    CHECK(card_find("/a.gz") >= 0);
    CHECK_EQ(card[card_find("/a")].len, 3);
    run("gunzip -f a.gz");
    CHECK(card_is("/a", "text.txt"));
    CHECK(card_find("/a.gz") < 0);
    card_put("/c.gz", "text.txt.gz");       // -f never overwrites a .old: both kept
    card_add("/c", false, "old", 3);
    card_add("/c.old", false, "older", 5);
    run("gunzip -f c.gz");
    CHECK_HAS("gunzip: /c: can't move it aside to /c.old: already exists\n"
              "gunzip: the output is in /c.part\ngunzip: /c: not replaced\n");
    CHECK(card_is("/c.part", "text.txt"));
    CHECK_EQ(card[card_find("/c")].len, 3);
    CHECK_EQ(card[card_find("/c.old")].len, 5);
    CHECK(card_find("/c.gz") >= 0);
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
    CHECK_EQ(card[card_find("/a.part")].len, 4);
    CHECK(!memcmp(card[card_find("/a.part")].data, "mine", 4));
    CHECK(card_find("/a") < 0);
    CHECK(card_find("/a.gz") >= 0);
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
    CHECK(card_find("/bad") < 0 && card_find("/bad.part") < 0);
    CHECK(card_find("/bad.gz") >= 0);       // a failed input is kept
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
        CHECK(card_find("/f") < 0 && card_find("/f.part") < 0);
        CHECK(card_find("/f.gz") >= 0);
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
    CHECK(card_find("/big.part") < 0 && card_find("/big") < 0);
    CHECK(card_find("/big.gz") >= 0);
    check_released();
}

TEST(a_full_card_stops_with_card_full) {
    setup();
    card_put("/big.gz", "zeros1m.gz");
    card_room = card_used() + 300000;
    tick = 10000;                           // two readings a step: a second in ~30 writes
    run("gunzip big.gz");
    CHECK_HAS("gunzip: big.gz: card full\n");
    CHECK(card_find("/big.part") < 0 && card_find("/big") < 0);
    CHECK(card_find("/big.gz") >= 0);
    CHECK(syncs > 0);                       // synced once a second meanwhile
    check_released();
}

TEST(zcat_prints_paced_by_the_terminal) {
    setup();
    card_put("/m.gz", "multi.gz");
    write_space = 300;                      // 150 bytes a write ("\n" -> "\r\n")
    run("zcat m.gz");
    CHECK(card_find("/m.gz") >= 0);
    CHECK(card_find("/m") < 0);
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

    // The check is made again for each later file: each file's coder is freed at its end.
    card_put("/x.gz", "text.txt.gz");
    card_put("/y.gz", "text.txt.gz");
    low_after_rename = 100 * 1024;              // after x is in place: too little for y.gz
    run("gunzip x.gz y.gz");
    CHECK(card_find("/x") >= 0 && card_find("/x.gz") < 0);
    CHECK_HAS("gunzip: y.gz: not enough memory: needs 40 KB and keeps 64 KB free; 100 KB free\n");
    CHECK(card_find("/y.gz") >= 0 && card_find("/y") < 0 && card_find("/y.part") < 0);
    check_released();
    // A first file that never starts leaves the coder for the next.
    low_after_rename = 0;
    heap_free_now = 300 * 1024;
    card_put("/c.gz", "text.txt.gz");
    run("gunzip missing.gz c.gz");
    CHECK_HAS("gunzip: missing.gz: no such file\n");
    CHECK(card_find("/c") >= 0);
    check_released();
}

TEST(memory_and_one_at_a_time) {
    setup();
    card_put("/a.gz", "text.txt.gz");
    heap_free_now = 100 * 1024;
    run("gunzip a.gz");
    CHECK_HAS("gunzip: not enough memory: needs ");
    CHECK(card_find("/a.gz") >= 0 && card_find("/a") < 0);
    heap_free_now = 300 * 1024;
    CHECK(bigjob_try_begin("fetch", NULL) == NULL);
    run("zcat a.gz");
    CHECK_HAS("busy: fetch is running in another shell\n");
    run("gunzip a.gz");
    CHECK_HAS("busy: fetch is running in another shell\n");
    bigjob_end(NULL);
    CHECK(card_find("/a.gz") >= 0 && card_find("/a") < 0);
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
    run("gunzip /sys/r.gz");
    CHECK_HAS("gunzip: /sys/r: not allowed to change this path\n");
    run("zcat /sys/r.gz");                // reading is allowed
    CHECK_HAS("6000\n");
    sh.io = &io_console;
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
    int i = card_find(back);
    if (i >= 0)
        card[i].path[0] = '\0';
    return same;
}

TEST(gzip_replaces_x_with_x_gz) {
    setup();
    card_put("/text.txt", "text.txt");
    run("gzip text.txt");
    CHECK_HAS("text.txt.gz: ");
    CHECK_HAS(" bytes from 28893 (");
    CHECK(card_find("/text.txt") < 0);
    CHECK(card_find("/text.txt.gz.part") < 0);
    CHECK(card_find("/text.txt.gz") >= 0);
    CHECK(steps > 1);                       // in steps, not all at once
    check_released();
    CHECK(gunzips_to("/text.txt.gz", "text.txt"));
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
        int g = card_find("/t.gz");
        CHECK(g >= 0);
        if (g < 0)
            continue;
        if (size[levels[i]])
            CHECK_EQ(card[g].len, size[levels[i]]);     // the last level given counts
        size[levels[i]] = card[g].len;
        CHECK(gunzips_to("/t.gz", "text.txt"));
        check_released();
    }
    CHECK(size[1] > size[6] && size[6] >= size[9]);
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
    CHECK(card_find("/a/x.txt") >= 0 && card_find("/a/y.txt") >= 0);
    CHECK(card_find("/a/y.txt.gz") < 0);
    CHECK(card_find("/b/y.txt.gz") >= 0 && card_find("/b/y.txt") < 0);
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
    CHECK(card_find("/e") < 0 && card[card_find("/e.gz")].len == 20);
    CHECK(card_find("/a") < 0 && card_find("/a.gz") >= 0);
    CHECK(card_find("/b.gz.gz") < 0 && card_find("/b.gz") >= 0);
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
    CHECK_EQ(card[card_find("/a.gz")].len, 3);
    run("gzip -f a");
    CHECK(card_find("/a") < 0);
    CHECK(card[card_find("/a.gz")].len > 3);
    CHECK(gunzips_to("/a.gz", "text.txt"));
    card_put("/b", "text.txt");
    card_add("/b.gz", true, "", 0);
    run("gzip -f b");
    CHECK_HAS("gzip: b.gz: is a directory\n");
    CHECK(card_is("/b", "text.txt"));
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
    CHECK(card_find("/big.gz.part") < 0 && card_find("/big.gz") < 0);
    CHECK(card_find("/big") >= 0);
    check_released();

    cancel_after = 0;
    card_room = card_used() + 50000;
    run("gzip big");
    CHECK_HAS("gzip: big: card full\n");
    CHECK(card_find("/big.gz.part") < 0 && card_find("/big.gz") < 0);
    CHECK(card_find("/big") >= 0 && card[card_find("/big")].len == sizeof(big));
    check_released();
}

TEST(gzip_memory_protection_and_usage) {
    setup();
    card_put("/a", "text.txt");
    heap_free_now = 120 * 1024;             // gunzip would fit; gzip needs more
    reclaims = 0;
    run("gzip a");
    CHECK_HAS("gzip: not enough memory: needs ");
    CHECK(card_find("/a") >= 0 && card_find("/a.gz") < 0);
    CHECK(reclaims > 0);                    // the directory tables were asked first (#1008)
    // With the tables' 32 KB the same gzip fits: given back, it runs.
    heap_free_now = 120 * 1024;
    reclaimable = 300 * 1024 - 120 * 1024;
    run("gzip a");
    CHECK(card_find("/a.gz") >= 0);
    run("gunzip a.gz");
    CHECK(card_find("/a") >= 0 && card_find("/a.gz") < 0);
    reclaimable = 0;
    heap_free_now = 300 * 1024;
    CHECK(bigjob_try_begin("tar", NULL) == NULL);
    run("gzip a");
    CHECK_HAS("busy: tar is running in another shell\n");
    bigjob_end(NULL);
    CHECK(card_find("/a") >= 0 && card_find("/a.gz") < 0);
    card_put("/sys/r", "text.txt");
    sh.io = &io_ssh;
    run("gzip /sys/r");
    CHECK_HAS("gzip: /sys/r.gz: not allowed to change this path\n");
    run("gzip -k /sys/r");
    CHECK_HAS("gzip: /sys/r.gz: not allowed to change this path\n");
    sh.io = &io_console;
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
    CHECK(card_find("/-k.gz") >= 0 && card_find("/-k") < 0);
    check_released();
}

// The file layer is asked as the shell (files_cred()): the console writes, renames and deletes
// under /sys, where the layer would refuse an SSH shell's cred.
TEST(gunzip_and_gzip_change_a_protected_path_as_the_console) {
    setup();
    card_put("/sys/r.gz", "text.txt.gz");
    run("gunzip /sys/r.gz");
    CHECK(card_is("/sys/r", "text.txt"));
    CHECK(card_find("/sys/r.gz") < 0);
    run("gzip /sys/r");
    CHECK(card_find("/sys/r.gz") >= 0 && card_find("/sys/r") < 0);
    CHECK(gunzips_to("/sys/r.gz", "text.txt"));
    check_released();
}

// Decision 25 (docs/design/ext4.md §12): a path with ':' (FatFs's drive prefix) or a control
// character (where FatFs ended the path) is an invalid name, refused before the card is asked.
TEST(a_colon_or_a_control_character_is_an_invalid_name) {
    setup();
    run("gunzip a:b.gz");
    CHECK_HAS("gunzip: a:b.gz: invalid name\n");
    run("zcat a\001.gz");
    CHECK_HAS("zcat: a\001.gz: invalid name\n");
    run("gzip a:b");
    CHECK_HAS("gzip: a:b: invalid name\n");
    check_released();
}

// The root is not looked up for gzip's directory check, as f_stat() refused it (FatFs reads no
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
        CHECK(card_find("/-") < 0 && card_find("/-.part") < 0);
        check_released();
    }
    pipe_reset();
}

// A bad stream says why and tells the line; a failed input is said as such.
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
    CHECK(card_find("/t") >= 0 && card_find("/t.gz") < 0 && card_find("/t.gz.part") < 0);
    check_released();

    setup();
    card_put("/t.gz", "text.txt.gz");
    run("gunzip -c t.gz");                  // to the output; the input stays
    CHECK_EQ(out_len, tlen);
    CHECK(card_find("/t.gz") >= 0 && card_find("/t") < 0);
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

TEST_MAIN(
    RUN(the_table_follows_the_rule);
    RUN(gunzip_and_zcat_decode_a_pipe_to_their_output);
    RUN(gunzip_of_a_bad_pipe_fails_the_line);
    RUN(gzip_encodes_a_pipe_and_c_a_file);
    RUN(gzip_refuses_the_terminal);
    RUN(no_pipe_means_usage);
    RUN(a_bomb_through_a_pipe_is_paced);
    RUN(ctrl_c_stops_gunzip_of_a_pipe);
    RUN(gunzip_replaces_x_gz_with_x);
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
    RUN(memory_and_one_at_a_time);
    RUN(connections_opening_raise_the_keep);
    RUN(protected_paths_and_usage);
    RUN(gzip_replaces_x_with_x_gz);
    RUN(gzip_levels_and_k);
    RUN(gzip_empty_and_many_files);
    RUN(gunzip_many_files_keep_the_starting_directory);
    RUN(gzip_does_not_replace_without_f);
    RUN(gzip_ctrl_c_and_card_full_leave_no_part);
    RUN(gunzip_and_gzip_change_a_protected_path_as_the_console);
    RUN(a_colon_or_a_control_character_is_an_invalid_name);
    RUN(gzip_of_the_root_says_what_it_said);
    RUN(gzip_memory_protection_and_usage);
    card_clear();
    free(out);
)
