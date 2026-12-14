// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/tar.c: tar tf and tar xf as the shell runs them, over a card in memory
// that stands in for FatFs (tests/stubs/ff.h; names compared ignoring case, as FAT does), with the
// real tar_parse.c, gz.c, files.c, bigjob.c and zlib, on the archives of tests/data/archives/tar/.
// Listing (plain and gzipped, paced by the terminal); extracting GNU, pax, ustar, v7 and bsdtar
// archives with their dates; the safety rules on crafted archives (.., leading /, FAT names, case
// clashes, links, devices, protected paths, the archive itself); existing files without and with
// -f; Ctrl-C, a full card, damaged archives; -C; the memory check, the one-at-a-time rule, and the
// heap given back.

#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <strings.h>

#include <zlib.h>

#include "ff.h"
#include "f_util.h"
#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/log.h"
#include "core/heaptag.h"
#include "files/bigjob.h"
#include "fs/fat/fattime.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/tar.h"
#include "files/tar_write.h"
#include "shell/shell.h"
#include "tar_tools.h"
#include "fs_stub_backend.h"
#include "test.h"
#include "time/tzshow.h"

#ifndef ARCHIVES_DIR
#error "ARCHIVES_DIR: tests/data/archives"
#endif

// --- a card in memory -------------------------------------------------------------------------

#define CARD_FILES 4200      // room for an archive past the 4096 paths tar remembers (#687)
#define CARD_PATH  1100

static struct {
    char path[CARD_PATH];       // absolute; "" for a free slot
    bool dir;
    bool locked;                // open for writing elsewhere: f_open() says FR_LOCKED
    uint8_t *data;
    size_t len;
    uint16_t fdate, ftime;
} card[CARD_FILES];
static size_t card_room;        // bytes the card holds in all (a full card: writes stop short)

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
}

// FAT: names compare ignoring case.
static int card_find(const char *path) {
    for (int i = 0; i < CARD_FILES; i++)
        if (card[i].path[0] && !strcasecmp(card[i].path, path))
            return i;
    return -1;
}

// Exactly this spelling.
static int card_exact(const char *path) {
    int i = card_find(path);
    return i >= 0 && !strcmp(card[i].path, path) ? i : -1;
}

// Does the parent of `path` exist as a directory?
static bool parent_ok(const char *path) {
    char p[CARD_PATH];
    snprintf(p, sizeof(p), "%s", path);
    char *slash = strrchr(p, '/');
    if (slash == p)
        return true;
    *slash = '\0';
    int i = card_find(p);
    return i >= 0 && card[i].dir;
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
            card[i].fdate = card[i].ftime = 0;
            card[i].locked = false;
            return i;
        }
    fprintf(stderr, "  the card is out of slots\n");
    return -1;
}

static uint8_t *fixture(const char *name, size_t *len) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", ARCHIVES_DIR, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "%s: can't open\n", path);
        exit(1);
    }
    static uint8_t buf[1 << 20];
    *len = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    return buf;
}

static void card_put(const char *path, const char *name) {
    size_t n;
    uint8_t *d = fixture(name, &n);
    CHECK(card_add(path, false, d, n) >= 0);
}

// Does the card's `path` (exactly spelled) hold `len` bytes of `data`?
static bool card_holds(const char *path, const void *data, size_t len) {
    int i = card_exact(path);
    return i >= 0 && !card[i].dir && card[i].len == len && !memcmp(card[i].data, data, len);
}

static bool card_text(const char *path, const char *text) {
    return card_holds(path, text, strlen(text));
}

static bool card_dir(const char *path) {
    int i = card_exact(path);
    return i >= 0 && card[i].dir;
}

static bool card_has_part(void) {
    for (int i = 0; i < CARD_FILES; i++) {
        size_t n = strlen(card[i].path);
        if (n > 5 && !strcmp(card[i].path + n - 5, ".part"))
            return true;
    }
    return false;
}

static uint64_t now, tick;

uint64_t time_us_64(void) {
    return now += tick;
}

FSIZE_t test_f_size(const FIL *fp) {
    return card[fp->slot].len;
}

// Name lookups by the FatFs calls below: each is a scan of a directory on a card (#681).
static unsigned lookups;

FRESULT f_open(FIL *fp, const char *path, uint8_t mode) {
    lookups++;
    int i = card_find(path);
    if (i >= 0 && card[i].dir)
        return FR_DENIED;
    if (i >= 0 && card[i].locked)
        return FR_LOCKED;
    if (i >= 0 && (mode & FA_CREATE_NEW) == FA_CREATE_NEW)
        return FR_EXIST;
    if (mode & FA_WRITE) {
        if (!parent_ok(path))
            return FR_NO_PATH;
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

#define NOW_DATE ((2026 - 1980) << 9 | 11 << 5 | 27)    // what FatFs dates a file it closes

// fattime.c's wrapper reaches this as the SD library's get_fattime().
uint32_t __real_get_fattime(void);
uint32_t __real_get_fattime(void) {
    return (uint32_t)NOW_DATE << 16;
}

// FatFs dates a file it closes with get_fattime(): a date pinned for the close (#681) or now.
FRESULT f_close(FIL *fp) {
    if ((fp->mode & FA_WRITE) && card[fp->slot].path[0]) {
        uint32_t t = fattime_pinned() ? fattime_pinned() : __real_get_fattime();
        card[fp->slot].fdate = (uint16_t)(t >> 16);
        card[fp->slot].ftime = (uint16_t)t;
    }
    return FR_OK;
}

FRESULT f_sync(FIL *fp) {
    (void)fp;
    return FR_OK;
}

static int short_read = -1;     // f_read of this slot gives nothing (a file that shrank)

FRESULT f_read(FIL *fp, void *buf, UINT btr, UINT *br) {
    if (fp->slot == short_read) {
        *br = 0;
        return FR_OK;
    }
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
    lookups++;
    int i = card_find(path);
    if (i < 0)
        return FR_NO_FILE;
    memset(fno, 0, sizeof(*fno));
    fno->fsize = card[i].len;
    fno->fattrib = card[i].dir ? AM_DIR : 0;
    fno->fdate = card[i].fdate;
    fno->ftime = card[i].ftime;
    snprintf(fno->fname, sizeof(fno->fname), "%s", strrchr(card[i].path, '/') + 1);
    return FR_OK;
}

// Directories: the slots whose parent is the directory, in slot order. The DIR holds where the
// next one is looked for; the directory's path is kept here by DIR.
#define OPEN_DIRS 20
static struct {
    const DIR *dp;
    char path[CARD_PATH];
} open_dirs[OPEN_DIRS];
static int dirs_open, dirs_open_max;
static int readdir_fail_at = -1;   // f_readdir fails when it reaches this slot (-1: never)

FRESULT f_opendir(DIR *dp, const char *path) {
    int i = card_find(path);
    if (strcmp(path, "/") && (i < 0 || !card[i].dir))
        return FR_NO_PATH;
    for (int k = 0; k < OPEN_DIRS; k++)
        if (!open_dirs[k].dp) {
            open_dirs[k].dp = dp;
            snprintf(open_dirs[k].path, sizeof(open_dirs[k].path), "%s", path);
            dp->next = 0;
            dirs_open++;
            if (dirs_open > dirs_open_max)
                dirs_open_max = dirs_open;
            return FR_OK;
        }
    return FR_TOO_MANY_OPEN_FILES;
}

FRESULT f_readdir(DIR *dp, FILINFO *fno) {
    int k = 0;
    while (k < OPEN_DIRS && open_dirs[k].dp != dp)
        k++;
    CHECK(k < OPEN_DIRS);
    if (k == OPEN_DIRS)
        return FR_INVALID_OBJECT;
    const char *dir = open_dirs[k].path;
    size_t dl = strcmp(dir, "/") ? strlen(dir) : 0;
    for (; dp->next < CARD_FILES; dp->next++) {
        const char *p = card[dp->next].path;
        if (!p[0] || strncasecmp(p, dir, dl) || p[dl] != '/' || strchr(p + dl + 1, '/'))
            continue;
        if (dp->next == readdir_fail_at)
            return FR_DISK_ERR;
        f_stat(p, fno);
        dp->next++;
        return FR_OK;
    }
    fno->fname[0] = '\0';
    return FR_OK;
}

// The card pulled and one put back (#446): the mount forgets every directory open on the card
// before, as FatFs empties its lock table and the old DIRs are invalid (FR_INVALID_OBJECT to
// f_closedir(), which the layer's stale handles no longer reach).
static bool remounted;

static void dirs_remounted(void) {
    memset(open_dirs, 0, sizeof(open_dirs));
    dirs_open = 0;
    remounted = true;
}

FRESULT f_closedir(DIR *dp) {
    for (int k = 0; k < OPEN_DIRS; k++)
        if (open_dirs[k].dp == dp) {
            open_dirs[k].dp = NULL;
            dirs_open--;
            return FR_OK;
        }
    if (remounted)
        return FR_INVALID_OBJECT;           // a DIR of the card before
    CHECK(!"closedir of a directory not open");
    return FR_INVALID_OBJECT;
}

// swap_after: the card is pulled and one put back after that many steps (#446); deletes after it
// are counted in unlinks_after_swap (there must be none: the names are the new card's).
static int steps;
static int swap_after, unlinks_after_swap;

FRESULT f_unlink(const char *path) {
    if (swap_after && steps > swap_after)
        unlinks_after_swap++;
    lookups++;
    int i = card_find(path);
    if (i < 0)
        return FR_NO_FILE;
    card[i].path[0] = '\0';
    return FR_OK;
}

FRESULT f_rename(const char *path_old, const char *path_new) {
    lookups += 2;
    int i = card_find(path_old);
    if (i < 0)
        return FR_NO_FILE;
    if (card_find(path_new) >= 0)
        return FR_EXIST;
    snprintf(card[i].path, sizeof(card[i].path), "%s", path_new);
    return FR_OK;
}

FRESULT f_mkdir(const char *path) {
    lookups++;
    if (card_find(path) >= 0)
        return FR_EXIST;
    if (!parent_ok(path))
        return FR_NO_PATH;
    return card_add(path, true, "", 0) >= 0 ? FR_OK : FR_DENIED;
}

FRESULT f_utime(const char *path, const FILINFO *fno) {
    lookups++;
    int i = card_find(path);
    if (i < 0)
        return FR_NO_FILE;
    card[i].fdate = fno->fdate;
    card[i].ftime = fno->ftime;
    return FR_OK;
}

// files.c's other commands aren't run here.
FRESULT f_lseek(FIL *fp, FSIZE_t ofs) { fp->pos = ofs; return FR_OK; }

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

static size_t heap_free_now;
static bool heap_counts;        // free shrinks with what the files tag holds (#687)

size_t heap_free(void) {
    size_t used = heap_counts ? heap_tag_used(HEAP_FILES) : 0;
    return heap_free_now > used ? heap_free_now - used : 0;
}

// --- a shell ------------------------------------------------------------------------------------

static char *out;
static size_t out_len, out_cap;
static int write_space;         // what shell_write_space() says
static int cancel_after;        // shell_run_job cancels the job after this many steps (0: never)
static bool paced;              // shell_write must fit write_space (tf's lines)

void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    if (paced)
        CHECK(len < (size_t)write_space);
    while (out_len + len + 1 > out_cap)
        out = realloc(out, out_cap = out_cap ? 2 * out_cap : 4096);
    memcpy(out + out_len, buf, len);
    out_len += len;
    out[out_len] = '\0';
}

// Messages: on the terminal like output, never paced; with `msgs_apart`, kept in `err` instead
// (the output is then data, as when it goes down a pipe).
static bool msgs_apart;
static char err[4096];
static size_t err_len;

void shell_ewrite(shell_t *s, const char *buf, size_t len) {
    if (msgs_apart) {
        if (err_len + len >= sizeof(err))
            len = sizeof(err) - 1 - err_len;
        memcpy(err + err_len, buf, len);
        err[err_len += len] = '\0';
        return;
    }
    bool keep = paced;
    paced = false;
    shell_write(s, buf, len);
    paced = keep;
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

// The pipe in: `in_data`, `in_chunk` bytes a read, with a read that finds nothing between
// pieces; then the end, or a failure when `in_fails`.
static uint8_t in_data[1 << 20];
static size_t in_len, in_pos, in_chunk = 700;
static bool in_piped, in_fails, in_gap;
static int failed_calls;

bool shell_input_piped(const shell_t *s) {
    (void)s;
    return in_piped;
}

static bool out_piped;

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
    bool keep = paced;
    paced = false;
    if (n > 0)
        shell_write(sh, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
    paced = keep;
}

int shell_write_space(shell_t *sh) {
    (void)sh;
    return write_space;
}

// The terminal (#679): `term_cols` < 0, none (ssh -T, detached: the default), else its width. The
// progress line's "\r ESC[K" shows in `out` as "<CL>", and not into a pipe (shell.h).
static int term_cols = -1;

bool shell_has_terminal(shell_t *s) {
    (void)s;
    return term_cols >= 0;
}

unsigned shell_width(shell_t *s) {
    (void)s;
    return term_cols > 0 ? (unsigned)term_cols : 80;
}

void shell_term_ctl(shell_t *s, const char *seq) {
    CHECK(!strcmp(seq, "\r\x1b[K"));
    if (out_piped)
        return;
    shell_ewrite(s, "<CL>", 4);
}

// The log: each line tar writes (user facility, info), the last one kept.
static unsigned log_lines;
static char log_last[LOG_LINE_MAX + 1];

void log_msg(int priority, const char *fmt, ...) {
    CHECK_EQ(priority, SOS_LOG_USER | SOS_LOG_INFO);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log_last, sizeof(log_last), fmt, ap);
    va_end(ap);
    log_lines++;
}


// What one 4 KB block of path hashes counts as on the files tag: heaptag.c counts
// malloc_usable_size(), which is 4096 under ASan and a little more under glibc's own malloc (the
// Fortify build, tests/CMakeLists.txt SOS_TEST_FORTIFY).
static size_t hash_block(void) {
    void *p = malloc(4096);
    size_t n = malloc_usable_size(p);
    free(p);
    return n;
}

static size_t files_most;        // the most the files tag held while the last job ran
static int heap_more_at;         // at this step the heap frees up to heap_more (0: never)
static size_t heap_more;
static int said_at;              // the step at which "too many names" was first printed

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    steps = 0;
    files_most = 0;
    said_at = 0;
    while (true) {
        if (cancel_after && steps == cancel_after) {
            CHECK(!step(sh, arg, true));
            return;
        }
        if (swap_after && steps == swap_after) {
            card_gen++;
            dirs_remounted();
        }
        steps++;
        if (heap_more_at && steps == heap_more_at)
            heap_free_now = heap_more;
        if (!said_at && out && strstr(out, "too many names"))
            said_at = steps;
        if (heap_tag_used(HEAP_FILES) > files_most)
            files_most = heap_tag_used(HEAP_FILES);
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

// Run a line: split at spaces (the names here have none), then tar_commands' handler.
static void run(const char *line) {
    char buf[256];
    char *argv[16];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 15; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_clear();
    CHECK(!strcmp(argv[0], tar_commands[0].name));
    tar_commands[0].runv(&sh, argc, argv);
}

static void setup(void) {
    card_clear();
    fs_init(&fs_stub_backend);          // the helpers on the layer reach this card
    heap_free_now = 300 * 1024;
    heap_counts = false;
    write_space = 4096;
    paced = false;
    cancel_after = 0;
    swap_after = unlinks_after_swap = 0;
    card_gen = 1;
    remounted = false;
    tick = 1000;
    term_cols = -1;
    log_lines = 0;
    log_last[0] = '\0';
    memset(&sh, 0, sizeof(sh));
    sh.io = &io_console;
    strcpy(sh.cwd, "/");
}

#define CHECK_HAS(text) do {                                                                \
        CHECK(out && strstr(out, (text)));                                                  \
        if (!out || !strstr(out, (text)))                                                   \
            fprintf(stderr, "  output: \"%s\"\n  wanted in it: \"%s\"\n", out ? out : "", (text)); \
    } while (0)

#define CHECK_NOT(text) do {                                                                \
        CHECK(!out || !strstr(out, (text)));                                                \
        if (out && strstr(out, (text)))                                                     \
            fprintf(stderr, "  output: \"%s\"\n  not wanted in it: \"%s\"\n", out, (text)); \
    } while (0)

// The output without its last line: tf's listing without the summary, whose time differs between
// runs (#679).
static char *listing(void) {
    char *copy = strdup(out ? out : "");
    size_t len = strlen(copy);
    if (len && copy[len - 1] == '\n')
        copy[--len] = '\0';
    char *nl = strrchr(copy, '\n');
    if (nl)
        nl[1] = '\0';
    return copy;
}

static void check_released(void) {
    CHECK_EQ(heap_tag_used(HEAP_FILES), 0);
    CHECK_EQ(heap_tag_used(HEAP_ZLIB), 0);
    CHECK(!files_busy());
    CHECK(bigjob_running() == NULL);
    CHECK_EQ(dirs_open, 0);
}

static char deep[256];          // dir/d<88 x>/f<48 y>.txt
static char longname[256];      // long/l<150 z>.txt

static void names(void) {
    strcpy(deep, "dir/d");
    memset(deep + 5, 'x', 88);
    strcpy(deep + 93, "/f");
    memset(deep + 95, 'y', 48);
    strcpy(deep + 143, ".txt");
    strcpy(longname, "long/l");
    memset(longname + 6, 'z', 150);
    strcpy(longname + 156, ".txt");
}

// The tree of make-archive-fixtures.sh under `base` ("" or "/out"), and its dates.
static void check_tree(const char *base, bool with_long) {
    char p[400];
    size_t n;
    uint8_t *text = fixture("text.txt", &n);
    snprintf(p, sizeof(p), "%s/dir/lines.txt", base);
    CHECK(card_holds(p, text, 10000));
    int i = card_exact(p);
    // 2026-03-04 05:06:07 UTC: FAT keeps seconds / 2.
    CHECK(i >= 0 && card[i].fdate == ((2026 - 1980) << 9 | 3 << 5 | 4));
    CHECK(i >= 0 && card[i].ftime == (5 << 11 | 6 << 5 | 3));
    uint8_t *rnd = fixture("random.bin", &n);
    snprintf(p, sizeof(p), "%s/dir/random.bin", base);
    CHECK(card_holds(p, rnd, 3000));
    snprintf(p, sizeof(p), "%s/dir/sub/empty", base);
    CHECK(card_holds(p, "", 0));
    snprintf(p, sizeof(p), "%s/dir/sub", base);
    CHECK(card_dir(p));
    i = card_exact(p);
    CHECK(i >= 0 && card[i].fdate == ((2026 - 1980) << 9 | 3 << 5 | 4));
    snprintf(p, sizeof(p), "%s/%s", base, deep);
    CHECK(card_text(p, "deep\n"));
    if (with_long) {
        snprintf(p, sizeof(p), "%s/%s", base, longname);
        CHECK(card_text(p, "long\n"));
    }
    CHECK(!card_has_part());
}

// --- tests --------------------------------------------------------------------------------------

TEST(the_table_follows_the_rule) {
    const shell_cmd_t *const tables[] = {tar_commands, NULL};
    CHECK(shell_tables_check(tables) == NULL);
}

TEST(xf_each_format) {
    static const struct {
        const char *file;
        bool with_long;
        const char *summary;
    } cases[] = {
        {"ustar.tar", false, "4 files, 3 directories, 0 skipped: "},
        {"ustar.tgz", false, "4 files, 3 directories, 0 skipped: "},
        {"gnu.tar", true, "5 files, 4 directories, 0 skipped: "},
        {"gnu.tar.gz", true, "5 files, 4 directories, 0 skipped: "},
        {"pax.tar", true, "5 files, 4 directories, 0 skipped: "},
        {"bsd-pax.tar", true, "5 files, 4 directories, 0 skipped: "},
        {"bsd-ustar.tar", false, "4 files, 3 directories, 0 skipped: "},
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        char a[64], line[128];
        setup();
        snprintf(a, sizeof(a), "/%s", cases[k].file);
        snprintf(line, sizeof(line), "tar/%s", cases[k].file);
        card_put(a, line);
        card_add("/out", true, "", 0);
        snprintf(line, sizeof(line), "tar xf %s -C /out", a);
        run(line);
        CHECK_HAS(cases[k].summary);
        CHECK_NOT("stopped");
        check_tree("/out", cases[k].with_long);
        CHECK(card_find(a) >= 0);               // the archive is kept
        CHECK(steps > 1);
        check_released();
    }
}

// A card pulled and one put back mid-extraction, at each step in turn (#446): the job stops and
// says so, and deletes nothing (the .part's name is the new card's), whether a .part was open.
TEST(xf_stops_when_the_card_changes_and_deletes_nothing) {
    setup();
    tick = 5000;                            // little work a step: many steps
    card_put("/a.tar", "tar/ustar.tar");
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    int all = steps;
    CHECK(all > 3);
    bool part_seen = false;
    for (int k = 1; k < all; k++) {
        setup();
        tick = 5000;                        // little work a step: many steps
        card_put("/a.tar", "tar/ustar.tar");
        card_add("/out", true, "", 0);
        swap_after = k;
        run("tar xf /a.tar -C /out");
        CHECK_HAS("stopped: the card changed\n");
        CHECK_EQ(unlinks_after_swap, 0);
        part_seen |= card_has_part();
        check_released();
    }
    CHECK(part_seen);                       // some swap caught a file half written
}

// A .part already there is someone's file: that entry is skipped, the .part kept as it was and
// the rest extracted (#556).
TEST(xf_never_overwrites_a_part) {
    setup();
    card_put("/a.tar", "tar/ustar.tar");
    card_add("/out", true, "", 0);
    card_add("/out/dir", true, "", 0);
    card_add("/out/dir/random.bin.part", false, "mine", 4);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("dir/random.bin: random.bin.part exists (move or remove it)\n");
    CHECK_HAS("3 files, 2 directories, 1 skipped: ");  // dir/ was already there
    CHECK(card_text("/out/dir/random.bin.part", "mine"));
    CHECK(card_exact("/out/dir/random.bin") < 0);
    CHECK(card_exact("/out/dir/lines.txt") >= 0);
    check_released();
}

TEST(xf_v7_b256_signed_global) {
    setup();
    card_put("/v7.tar", "tar/v7.tar");
    card_put("/b.tar", "tar/b256.tar");
    card_put("/s.tar", "tar/signed.tar");
    card_put("/g.tar", "tar/global.tar");
    card_put("/o.tar", "tar/old.tar");
    run("tar xf v7.tar");
    CHECK_HAS("3 files, 2 directories, 0 skipped: ");    // dir/ made for dir/lines.txt
    CHECK(card_dir("/dir/sub"));
    CHECK(card_holds("/dir/sub/empty", "", 0));
    run("tar -xvf b.tar");
    CHECK_HAS("b256.txt\n1 files, 0 directories, 0 skipped: ");
    CHECK(card_text("/b256.txt", "base-256 size\n"));
    run("tar xzf s.tar");
    CHECK(card_text("/caf\xc3\xa9.txt", "signed\n"));
    run("tar xf g.tar");
    CHECK(card_find("/ignored.txt") < 0);
    CHECK(card_dir("/g"));
    run("tar xf o.tar");                    // 1901: FAT can't hold it; extraction time kept
    int i = card_exact("/old.txt");
    CHECK(i >= 0 && card[i].fdate == NOW_DATE);
    check_released();
}

static const char *tokyo(void) { return "JST-9"; }

TEST(tf_lists_and_says_what_xf_would_skip) {
    setup();
    card_put("/u.tar", "tar/ustar.tar");
    card_put("/u.tgz", "tar/ustar.tgz");
    card_put("/l.tar", "tar/links.tar");
    card_put("/e.tar", "tar/evil.tar");
    run("tar tf u.tar");
    CHECK_HAS("d            0  2026-03-04 05:06 UTC     dir/\n");
    CHECK_HAS("-        10000  2026-03-04 05:06 UTC     dir/lines.txt\n");
    CHECK_HAS("-            0  2026-03-04 05:06 UTC     dir/sub/empty\n");
    CHECK_HAS("\n4 files, 3 directories: 12.7 KB in ");    // a message, after the listing
    CHECK_NOT(" from ");
    char *plain = listing();
    run("tar tf u.tgz");
    CHECK_HAS("\n4 files, 3 directories: 12.7 KB from ");  // gzipped: the archive's size too
    char *gz = listing();
    CHECK(!strcmp(gz, plain));
    free(gz);
    free(plain);
    run("tar tf l.tar");
    CHECK_HAS("p            0  2026-03-04 05:06 UTC     dir/fifo  (FIFO skipped)\n");
    CHECK_HAS("l            0  2026-03-04 05:06 UTC     dir/sym -> lines.txt  "
              "(link skipped (FAT has no links))\n");
    CHECK_HAS("h            0  2026-03-04 05:06 UTC     dir/lines.txt -> dir/hard  (link skipped");
    tzshow_source(tokyo);                   // the saved zone, named (#672)
    run("tar tf u.tar");
    CHECK_HAS("d            0  2026-03-04 14:06 JST     dir/\n");
    tzshow_source(NULL);
    run("tar tf e.tar");
    CHECK_HAS("  ../evil.txt  (unsafe path)\n");
    CHECK_HAS("  /abs.txt\n");
    CHECK_HAS("  ctl?.txt  (not a valid FAT name)\n");
    CHECK_HAS("  cdev  (character device skipped)\n");
    CHECK_HAS("  bdev  (block device skipped)\n");
    CHECK_HAS("/../../long-up.txt  (unsafe path)\n");
    CHECK(card_find("/abs.txt") < 0);       // tf creates nothing
    check_released();
}

TEST(tf_is_paced_by_the_terminal) {
    setup();
    card_put("/g.tar", "tar/gnu.tar");
    write_space = 2048;
    run("tar tf g.tar");
    char *whole = listing();
    write_space = 220;                      // a line at a time (the longest is 202 bytes)
    tick = 20000;                           // a piece of work a step
    paced = true;
    run("tar tf g.tar");
    paced = false;
    CHECK(steps > 9);
    write_space = 400;
    paced = true;
    run("tar tf g.tar");
    paced = false;
    char *paced_out = listing();
    CHECK(!strcmp(paced_out, whole));
    free(paced_out);
    free(whole);
    check_released();
}

TEST(xf_safety_rules) {
    setup();
    card_put("/e.tar", "tar/evil.tar");
    card_add("/t", true, "", 0);
    run("tar xf /e.tar -C /t");
    CHECK_HAS("tar: ../evil.txt: unsafe path\n");
    CHECK_HAS("tar: removing leading / from names\n");
    CHECK_HAS("tar: ok/../../up.txt: unsafe path\n");
    CHECK_HAS("tar: bad:name.txt: not a valid FAT name\n");
    CHECK_HAS("tar: trail.: not a valid FAT name\n");
    CHECK_HAS("tar: ctl?.txt: not a valid FAT name\n");
    CHECK_HAS("tar: back\\..\\slash.txt: not a valid FAT name\n");
    CHECK_HAS("tar: README.TXT: same name as Readme.txt on FAT\n");
    CHECK_HAS("tar: hl: link skipped (FAT has no links)\n");
    CHECK_HAS("tar: sl: link skipped (FAT has no links)\n");
    CHECK_HAS("tar: cdev: character device skipped\n");
    CHECK_HAS("tar: bdev: block device skipped\n");
    CHECK_HAS("tar: fifo: FIFO skipped\n");
    CHECK_HAS("/../../long-up.txt: unsafe path\n");
    CHECK_HAS("6 files, 3 directories, 13 skipped: ");    // same.txt twice
    CHECK(card_text("/t/abs.txt", "abs\n"));
    CHECK(card_text("/t/ok/x/y.txt", "y\n"));
    CHECK(card_text("/t/Readme.txt", "first\n"));
    CHECK(card_text("/t/same.txt", "two\n"));          // the later one wins
    CHECK(card_text("/t/certs/evil.pem", "not a certificate\n"));   // only /certs was ever special
    CHECK(card_find("/evil.txt") < 0 && card_find("/up.txt") < 0 && card_find("/t/hl") < 0);
    CHECK(card_find("/t/sl") < 0 && card_find("/t/cdev") < 0 && card_find("/long-up.txt") < 0);
    CHECK(card_find("/t/a") < 0);                       // nothing made for a refused name
    CHECK(!card_has_part());
    // Only once: "removing leading /".
    const char *first = strstr(out, "removing leading /");
    CHECK(first && !strstr(first + 1, "removing leading /"));
    check_released();

    setup();                                // extracted into /sys over SSH: /sys is protected
    card_put("/e.tar", "tar/evil.tar");
    card_add("/sys", true, "", 0);
    sh.io = &io_ssh;
    run("tar xf e.tar -C /sys");
    CHECK_HAS("tar: certs/evil.pem: not allowed to change this path\n");
    CHECK(card_find("/sys/certs") < 0);
    sh.io = &io_console;
    run("tar xf e.tar -C /sys -f");         // the console may
    CHECK(card_text("/sys/certs/evil.pem", "not a certificate\n"));
    check_released();
}

TEST(xf_pax_and_long_names) {
    setup();
    card_put("/p.tar", "tar/pax-evil.tar");
    card_put("/t.tar", "tar/toolong.tar");
    card_put("/b.tar", "tar/paxbig.tar");
    run("tar xf p.tar");
    CHECK_HAS("tar: ../pax-up.txt: unsafe path\n");
    CHECK_HAS("tar: removing leading / from names\n");
    CHECK_HAS("tar: sl: link skipped");
    CHECK_HAS("2 files, 1 directories, 2 skipped: ");
    CHECK(card_text("/pax-ok.txt", "ok\n"));
    run("tar xf t.tar");
    CHECK_HAS(".txt: name too long\n");
    CHECK_HAS("1 files, 0 directories, 2 skipped: ");
    CHECK(card_text("/ok.txt", "ok\n"));
    run("tar xf b.tar -f");
    CHECK_HAS("tar: big-pax.txt: pax header too large\n");
    CHECK(card_find("/big-pax.txt") < 0);
    check_released();
}

TEST(existing_files_need_f) {
    setup();
    card_put("/u.tar", "tar/ustar.tar");
    card_add("/dir", true, "", 0);
    card_add("/dir/lines.txt", false, "old", 3);
    card_add("/dir/random.bin", true, "", 0);           // a directory where a file goes
    run("tar xf u.tar");
    CHECK_HAS("tar: dir/lines.txt: exists (-f replaces it)\n");
    CHECK_HAS("tar: dir/random.bin: is a directory\n");
    CHECK_HAS("2 files, 2 directories, 2 skipped: ");
    CHECK(card_text("/dir/lines.txt", "old"));
    run("tar xf u.tar -f");
    CHECK_HAS("3 files, 0 directories, 1 skipped: ");
    size_t n;
    uint8_t *text = fixture("text.txt", &n);
    CHECK(card_holds("/dir/lines.txt", text, 10000));
    CHECK(card_find("/dir/lines.txt.old") < 0);
    // A file where a directory goes.
    setup();
    card_put("/u.tar", "tar/ustar.tar");
    card_add("/dir", false, "file", 4);
    run("tar xf u.tar -f");
    CHECK_HAS("tar: dir/: a file is in the way\n");
    CHECK_HAS("tar: dir/lines.txt: a file is in the way of its directory\n");
    CHECK_HAS("0 files, 0 directories, 7 skipped: ");
    CHECK(card_text("/dir", "file"));
    // The archive itself, among the entries.
    setup();
    card_add("/out", true, "", 0);
    card_add("/out/dir", true, "", 0);
    card_put("/out/dir/lines.txt", "tar/ustar.tar");
    run("tar xf /out/dir/lines.txt -C /out -f");
    CHECK_HAS("tar: dir/lines.txt: is the archive itself\n");
    CHECK(card_holds("/out/dir/random.bin", fixture("random.bin", &n), 3000));
    check_released();
}

TEST(stops_leave_no_part) {
    setup();
    card_put("/g.tgz", "tar/gnu.tar.gz");
    tick = 20000;                           // a piece of work a step
    cancel_after = 6;
    run("tar xf g.tgz");
    CHECK_HAS("stopped: Ctrl-C\n");
    CHECK_HAS(" files, ");
    CHECK(!card_has_part());
    check_released();

    setup();
    card_put("/b.tar", "tar/badsum.tar");
    run("tar xf b.tar");
    CHECK_HAS("0 files, 2 directories, 0 skipped: ");
    CHECK_HAS(")\nstopped: bad header at 1024\n");
    check_released();

    setup();
    card_put("/c.tar", "tar/cut.tar");
    run("tar xf c.tar");
    CHECK_HAS("stopped: archive ends early\n");
    CHECK(!card_has_part());
    CHECK(card_find("/dir/lines.txt") < 0);             // cut in its data: not installed
    check_released();

    setup();
    card_put("/n.tar", "tar/noend.tar");
    run("tar xf n.tar");
    CHECK_HAS("4 files, 3 directories, 0 skipped: ");
    CHECK_HAS(")\nstopped: archive ends early\n");
    check_released();

    setup();
    card_put("/c.tgz", "tar/cut.tgz");
    run("tar tf c.tgz");
    CHECK_HAS("\n2 files, 2 directories: ");                 // the counts so far
    CHECK_HAS("\nstopped: ");
    check_released();

    setup();                                // a full card
    card_put("/u.tar", "tar/ustar.tar");
    card_room = card_used() + 5000;
    run("tar xf u.tar");
    CHECK_HAS("stopped: card full\n");
    CHECK(!card_has_part());
    check_released();
}

TEST(no_size_limit_on_exfat) {
    // A header for a 5 GB file (base-256 size), and no data: exFAT holds it, so nothing refuses it
    // for its size; the archive just ends early.
    static uint8_t a[2048];
    memset(a, 0, sizeof(a));
    strcpy((char *)a, "huge.bin");
    a[124] = 0x80;
    uint64_t size = 5ull << 30;
    for (int i = 0; i < 8; i++)
        a[135 - i] = (uint8_t)(size >> (8 * i));
    a[156] = '0';
    memcpy(a + 257, "ustar\0" "00", 8);
    memset(a + 148, ' ', 8);
    unsigned s = 0;
    for (int i = 0; i < 512; i++)
        s += a[i];
    snprintf((char *)a + 148, 8, "%06o", s);
    setup();
    card_add("/h.tar", false, a, sizeof(a));
    run("tar xf h.tar");
    CHECK_NOT("too large");
    CHECK(!card_has_part());
    check_released();
}

TEST(usage_dirs_memory_one_at_a_time) {
    setup();
    card_put("/u.tar", "tar/ustar.tar");
    static const char *const bad[] = {"tar", "tar tf", "tar t u.tar", "tar xtf u.tar",
                                      "tar cf u.tar", "tar ctf u.tar x", "tar cf u.tar -C", "tar tf u.tar -f", "tar xf u.tar -C",
                                      "tar xf u.tar -q", "tar xf u.tar -C /a -C /b"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        run(bad[i]);
        CHECK_HAS("usage: tar tf <archive>\n");
    }
    run("tar xf u.tar -C /nowhere");
    CHECK_HAS("tar: /nowhere: no such directory\n");
    run("tar xf missing.tar");
    CHECK_HAS("tar: missing.tar: no such file\n");
    heap_free_now = 70 * 1024;
    run("tar tf u.tar");
    CHECK_HAS("tar: not enough memory: needs ");
    card_put("/u.tgz", "tar/ustar.tgz");
    heap_free_now = 100 * 1024;             // enough for plain, not with gzip's 40 KB
    run("tar tf u.tgz");
    CHECK_HAS("tar: not enough memory: gzip needs 40 KB more");
    heap_free_now = 300 * 1024;
    CHECK(bigjob_try_begin("gunzip", NULL) == NULL);
    run("tar tf u.tar");
    CHECK_HAS("busy: gunzip is running in another shell\n");
    bigjob_end(NULL);
    strcpy(sh.cwd, "/sub");
    card_add("/sub", true, "", 0);
    card_put("/sub/x.tar", "tar/b256.tar");
    run("tar -xf x.tar -C .");
    CHECK(card_text("/sub/b256.txt", "base-256 size\n"));
    check_released();
}

// --- creating ------------------------------------------------------------------------------------

#define C_DATE ((2026 - 1980) << 9 | 3 << 5 | 4)   // 2026-03-04 05:06:06 UTC
#define C_TIME (5 << 11 | 6 << 5 | 3)
#define C_T0   1772600766

// A file or directory as a finished one is: dated (a file without a date is being written).
static int card_mk(const char *path, bool dir, const void *data, size_t len) {
    int i = card_add(path, dir, data, len);
    if (i >= 0) {
        card[i].fdate = C_DATE;
        card[i].ftime = C_TIME;
    }
    return i;
}

static uint8_t c_random[10000];
static char c_long[300];        // t/<120 L>/<110 M>.txt: a pax name
static char c_deep[300];        // t/deep/d1/.../d12/f.txt

// The tree under /t, and the entries a tar made of `t` from / holds (names from "t").
static size_t c_tree(tt_entry_t *e) {
    for (size_t i = 0; i < sizeof(c_random); i++)
        c_random[i] = (uint8_t)(i * 7919 >> 3 ^ i);
    char *p = c_long + sprintf(c_long, "t/");
    memset(p, 'L', 120);
    p += 120;
    *p++ = '/';
    memset(p, 'M', 110);
    strcpy(p + 110, ".txt");
    p = c_deep + sprintf(c_deep, "t/deep");
    size_t n = 0;
    char path[CARD_PATH];
    e[n++] = (tt_entry_t){"t", true, NULL, 0, 0};
    card_mk("/t", true, "", 0);
    e[n++] = (tt_entry_t){"t/a.txt", false, (const uint8_t *)"hello\n", 6, C_T0};
    card_mk("/t/a.txt", false, "hello\n", 6);
    e[n++] = (tt_entry_t){"t/empty", false, (const uint8_t *)"", 0, C_T0};
    card_mk("/t/empty", false, "", 0);
    e[n++] = (tt_entry_t){"t/emptydir", true, NULL, 0, 0};
    card_mk("/t/emptydir", true, "", 0);
    e[n++] = (tt_entry_t){"t/rnd.bin", false, c_random, sizeof(c_random), C_T0};
    card_mk("/t/rnd.bin", false, c_random, sizeof(c_random));
    e[n++] = (tt_entry_t){"t/caf\xc3\xa9.txt", false, (const uint8_t *)"caf\xc3\xa9\n", 6, C_T0};
    card_mk("/t/caf\xc3\xa9.txt", false, "caf\xc3\xa9\n", 6);
    static char dirs[13][300];
    for (int d = 0; d <= 12; d++) {
        if (d)
            p += sprintf(p, "/d%d", d);
        strcpy(dirs[d], c_deep);
        e[n++] = (tt_entry_t){dirs[d], true, NULL, 0, 0};
        snprintf(path, sizeof(path), "/%s", c_deep);
        card_mk(path, true, "", 0);
    }
    strcpy(p, "/f.txt");
    e[n++] = (tt_entry_t){c_deep, false, (const uint8_t *)"deep\n", 5, C_T0};
    snprintf(path, sizeof(path), "/%s", c_deep);
    card_mk(path, false, "deep\n", 5);
    static char long_dir[300];
    snprintf(long_dir, sizeof(long_dir), "%.122s", c_long);
    e[n++] = (tt_entry_t){long_dir, true, NULL, 0, 0};
    snprintf(path, sizeof(path), "/%s", long_dir);
    card_mk(path, true, "", 0);
    e[n++] = (tt_entry_t){c_long, false, (const uint8_t *)"long\n", 5, C_T0};
    snprintf(path, sizeof(path), "/%s", c_long);
    card_mk(path, false, "long\n", 5);
    return n;
}

// Every file and directory under `from` is under `to` too, with the same contents and dates.
static bool same_tree(const char *from, const char *to) {
    size_t fl = strlen(from);
    bool ok = true;
    for (int i = 0; i < CARD_FILES && ok; i++) {
        if (!card[i].path[0] || strncmp(card[i].path, from, fl) ||
            (card[i].path[fl] && card[i].path[fl] != '/'))
            continue;
        char p[CARD_PATH];
        snprintf(p, sizeof(p), "%s%s", to, card[i].path + fl);
        int k = card_exact(p);
        ok = k >= 0 && card[k].dir == card[i].dir && card[k].len == card[i].len &&
             (!card[i].len || !memcmp(card[k].data, card[i].data, card[i].len)) &&
             card[k].fdate == card[i].fdate && card[k].ftime == card[i].ftime;
        if (!ok)
            fprintf(stderr, "  %s: not the same as %s\n", p, card[i].path);
    }
    return ok;
}

static const uint8_t *card_data(const char *path, size_t *len) {
    int i = card_exact(path);
    *len = i >= 0 ? card[i].len : 0;
    return i >= 0 ? card[i].data : NULL;
}

TEST(cf_round_trip) {
    setup();
    static tt_entry_t e[32];
    size_t n = c_tree(e);
    run("tar cf a.tar t");
    char want[96];
    snprintf(want, sizeof(want), "a.tar: %zu files, %zu directories, 0 skipped: ", (size_t)6,
             n - 6);
    CHECK_HAS(want);
    size_t len;
    const uint8_t *a = card_data("/a.tar", &len);
    CHECK(a && len % 10240 == 0 && len >= 10240);
    snprintf(want, sizeof(want), "), %zu bytes made\n", len);
    CHECK_HAS(want);
    CHECK(!card_has_part());
    check_released();
    CHECK(tt_check("tar", a, len, e, n));
    CHECK(tt_check("bsdtar", a, len, e, n));
    // Ours, back: the same files with the same dates.
    card_mk("/out", true, "", 0);
    run("tar xf a.tar -C /out");
    CHECK_HAS("6 files, 16 directories, 0 skipped: ");
    CHECK(same_tree("/t", "/out/t"));
    check_released();
}

// A .part already there is someone's file: refused, kept as it was, no archive (#556).
TEST(cf_never_overwrites_a_part) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    card_add("/a.tar.part", false, "mine", 4);
    run("tar cf a.tar t");
    CHECK_HAS("tar: a.tar.part: exists (move or remove it)\n");
    CHECK(card_text("/a.tar.part", "mine"));
    CHECK(card_exact("/a.tar") < 0);
    check_released();
}

TEST(cf_stops_when_the_card_changes_and_deletes_nothing) {
    setup();
    tick = 5000;                            // little work a step: many steps
    static tt_entry_t e[32];
    c_tree(e);
    run("tar cf a.tar t");
    int all = steps;
    CHECK(all > 2);
    for (int k = 1; k < all; k++) {
        setup();
        tick = 5000;                        // little work a step: many steps
        c_tree(e);
        swap_after = k;
        run("tar cf a.tar t");
        CHECK_HAS("stopped: the card changed; a.tar not made\n");
        CHECK_EQ(unlinks_after_swap, 0);
        CHECK(card_has_part());             // left on the old card's name: not deleted
        CHECK(card_find("/a.tar") < 0);
        check_released();
    }
}

TEST(czf_round_trip) {
    setup();
    static tt_entry_t e[32];
    size_t n = c_tree(e);
    run("tar -czvf /a.tgz t");
    CHECK_HAS("t/\nt/a.txt\n");
    CHECK_HAS("a.tgz: 6 files, 16 directories, ");
    size_t len;
    const uint8_t *a = card_data("/a.tgz", &len);
    CHECK(a && len > 2 && a[0] == 0x1f && a[1] == 0x8b && len < 10240);
    check_released();
    CHECK(tt_check("tar", a, len, e, n));
    CHECK(tt_check("bsdtar", a, len, e, n));
    card_mk("/out", true, "", 0);
    run("tar xzf a.tgz -C /out");
    CHECK_HAS("6 files, 16 directories, 0 skipped: ");
    CHECK(same_tree("/t", "/out/t"));
    // Not enough memory for gzip's encoder, enough for plain.
    heap_free_now = 100 * 1024;
    run("tar czf b.tgz t");
    CHECK_HAS("tar: not enough memory: needs ");
    run("tar cf b.tar t");
    CHECK_HAS("b.tar: 6 files");
    check_released();
}

TEST(cf_names_as_given) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    // -C: names relative to it; v lists them.
    run("tar cvf /b.tar -C /t a.txt emptydir");
    CHECK_HAS("a.txt\nemptydir/\n/b.tar: 1 files, 1 directories, ");
    size_t len;
    const uint8_t *a = card_data("/b.tar", &len);
    const tt_entry_t b[] = {{"a.txt", false, (const uint8_t *)"hello\n", 6, C_T0},
                            {"emptydir", true, NULL, 0, 0}};
    CHECK(tt_check("tar", a, len, b, 2));
    // A leading '/' is removed, and said once; "." is -C's directory, with no entry of its own.
    strcpy(sh.cwd, "/t");
    run("tar cf /c.tar /t/a.txt /t/empty");
    CHECK_HAS("tar: removing leading / from names\n/c.tar: 2 files, 0 directories, ");
    a = card_data("/c.tar", &len);
    const tt_entry_t c[] = {{"t/a.txt", false, (const uint8_t *)"hello\n", 6, C_T0},
                            {"t/empty", false, (const uint8_t *)"", 0, C_T0}};
    CHECK(tt_check("tar", a, len, c, 2));
    run("tar cf /d.tar -C deep/d1/d2/d3/d4/d5/d6/d7/d8/d9/d10/d11 .");
    CHECK_HAS("d.tar: 1 files, 1 directories, ");
    a = card_data("/d.tar", &len);
    const tt_entry_t d[] = {{"d12", true, NULL, 0, 0},
                            {"d12/f.txt", false, (const uint8_t *)"deep\n", 5, C_T0}};
    CHECK(tt_check("tar", a, len, d, 2));
    // ".." is refused, as tar xf would refuse it; a missing path is said; the rest goes in.
    run("tar cf /e.tar ../t/a.txt nope a.txt");
    CHECK_HAS("tar: ../t/a.txt: unsafe path\n");
    CHECK_HAS("tar: nope: no such file or directory\n");
    CHECK_HAS("e.tar: 1 files, 0 directories, 2 skipped: ");
    // The whole card from the root.
    strcpy(sh.cwd, "/");
    run("tar cf /t/emptydir/all.tar /");
    CHECK_HAS("tar: t/emptydir/all.tar.part: the archive itself, skipped\n");
    CHECK_HAS("/t/emptydir/all.tar: 10 files, 16 directories, ");
    check_released();
}

TEST(cf_skips) {
    setup();
    static tt_entry_t e[32];
    size_t n = c_tree(e);
    // Being written: no date yet, or locked by FatFs while open for writing; the archive itself
    // (an old one replaced with -f, and the .part); a directory that can't be read on.
    card_add("/t/new.log", false, "growing", 7);
    int i = card_mk("/t/open.log", false, "open", 4);
    card[i].locked = true;
    card_mk("/t/self.tar", false, "old", 3);
    run("tar cf t/self.tar t");
    CHECK_HAS("tar: t/self.tar: already exists (-f replaces it)\n");
    run("tar cf t/self.tar t -f");
    CHECK_HAS("tar: t/new.log: being written, skipped\n");
    CHECK_HAS("tar: t/open.log: being written, skipped\n");
    CHECK_HAS("tar: t/self.tar: the archive itself, skipped\n");
    CHECK_HAS("tar: t/self.tar.part: the archive itself, skipped\n");
    CHECK_HAS("self.tar: 6 files, ");
    CHECK_HAS(", 4 skipped: ");
    size_t len;
    const uint8_t *a = card_data("/t/self.tar", &len);
    CHECK(len > 3);
    CHECK(tt_check("tar", a, len, e, n));
    CHECK(!card_has_part());
    check_released();
    // A directory read error: said, the rest archived.
    readdir_fail_at = card_find("/t/rnd.bin");
    run("tar cf x.tar t");
    readdir_fail_at = -1;
    CHECK_HAS("tar: t: the card failed a read or write (sd shows the counts)\n");
    CHECK_HAS("x.tar: 2 files, 2 directories, 1 skipped: ");
    CHECK_HAS("), 10240 bytes made\n");
    check_released();
    // Nothing to archive: nothing made.
    run("tar cf y.tar nope t/new.log");
    CHECK_HAS("tar: nothing to archive; y.tar not made\n");
    CHECK(card_find("/y.tar") < 0 && !card_has_part());
    check_released();
}

TEST(cf_depth_and_name_limits) {
    setup();
    char path[CARD_PATH] = "/z";
    card_mk(path, true, "", 0);
    for (int d = 1; d <= 17; d++) {
        sprintf(path + strlen(path), "/l%d", d);
        card_mk(path, true, "", 0);
    }
    strcat(path, "/f");
    card_mk(path, false, "x", 1);
    run("tar cf a.tar z");
    CHECK_HAS("tar: z/l1/l2/l3/l4/l5/l6/l7/l8/l9/l10/l11/l12/l13/l14/l15/l16: more than 16 "
              "directories deep, skipped\n");
    CHECK_HAS("a.tar: 0 files, 16 directories, ");
    CHECK_EQ(dirs_open, 0);
    CHECK_EQ(dirs_open_max, 4);             // FatFs's lock table is shared: 4 at most
    // Levels closed to keep to that are opened again and read on past what was taken.
    card_mk("/w", true, "", 0);
    char want_path[64] = "/w";
    for (const char *d = "abcde"; *d; d++) {
        sprintf(want_path + strlen(want_path), "/%c", *d);
        card_mk(want_path, true, "", 0);
    }
    card_mk("/w/a/b/c/d/e/f.txt", false, "f", 1);
    card_mk("/w/a/b/c/d/after", false, "4", 1);
    card_mk("/w/a/after", false, "1", 1);
    card_mk("/w/after", false, "0", 1);
    run("tar cf w.tar w");
    CHECK_HAS("w.tar: 4 files, 6 directories, ");
    size_t len;
    const uint8_t *a = card_data("/w.tar", &len);
    const tt_entry_t w[] = {{"w", true, NULL, 0, 0},
                            {"w/a", true, NULL, 0, 0},
                            {"w/a/b", true, NULL, 0, 0},
                            {"w/a/b/c", true, NULL, 0, 0},
                            {"w/a/b/c/d", true, NULL, 0, 0},
                            {"w/a/b/c/d/e", true, NULL, 0, 0},
                            {"w/a/b/c/d/e/f.txt", false, (const uint8_t *)"f", 1, C_T0},
                            {"w/a/b/c/d/after", false, (const uint8_t *)"4", 1, C_T0},
                            {"w/a/after", false, (const uint8_t *)"1", 1, C_T0},
                            {"w/after", false, (const uint8_t *)"0", 1, C_T0}};
    CHECK(tt_check("tar", a, len, w, sizeof(w) / sizeof(w[0])));
    // A name longer than tar xf can restore (#557: "/" + the name under 256 bytes): skipped,
    // with what's below it. (Components of 250: the second makes 503.)
    char name[CARD_PATH] = "/n";
    card_mk(name, true, "", 0);
    for (int d = 0; d < 3; d++) {
        strcat(name, "/");
        memset(name + strlen(name), 'a' + d, 250);
        card_mk(name, true, "", 0);
    }
    strcat(name, "/ffffffffffff");
    card_mk(name, false, "x", 1);
    run("tar cf b.tar n");
    CHECK_HAS("tar: n/aaaa");
    CHECK_HAS("bbbb: name too long, skipped\n");
    CHECK_HAS("b.tar: 0 files, 2 directories, ");
    check_released();
}

// #557 (F067): what tar cf stores, tar xf restores. A 254-byte name (the most "/" + name fits in
// 256) goes through cf and back through xf; one byte more is skipped at cf with the message.
TEST(cf_names_xf_can_restore) {
    setup();
    char name[300] = "/r/";
    card_mk("/r", true, "", 0);
    memset(name + 3, 'k', 252);                         // "r/" + 252: 254 bytes stored
    name[255] = '\0';
    card_mk(name, false, "kept", 4);
    char longer[300] = "/s/";
    card_mk("/s", true, "", 0);
    memset(longer + 3, 'l', 253);                       // 255 bytes stored: one too many
    longer[256] = '\0';
    card_mk(longer, false, "x", 1);
    run("tar cf r.tar r s");
    CHECK_HAS("name too long, skipped\n");
    CHECK_HAS("r.tar: 1 files, 2 directories, ");
    int i = card_find(name);
    CHECK(i >= 0);
    if (i >= 0)
        card[i].path[0] = '\0';                        // gone: xf must bring it back
    run("tar xf r.tar");
    size_t n = 0;
    const uint8_t *got = card_data(name, &n);
    CHECK(got && n == 4 && !memcmp(got, "kept", 4));
    check_released();
}

// #557 (F061): a .tar.gz whose data was corrupted in a way inflate can't see (here a stored
// block: the bytes are as they are) and whose tar end marker is intact fails on the gzip trailer's
// CRC. It used to end at the end marker, before the trailer, with a clean summary.
static voidpf z_alloc(voidpf opaque, uInt items, uInt size) {
    (void)opaque;
    return calloc(items, size);
}
static void z_free(voidpf opaque, voidpf p) {
    (void)opaque;
    free(p);
}

static size_t gzip_stored(const uint8_t *in, size_t n, uint8_t *dst, size_t cap) {
    z_stream z;
    memset(&z, 0, sizeof(z));
    z.zalloc = z_alloc;                                 // the build's zlib has no default one
    z.zfree = z_free;
    if (deflateInit2(&z, 0, Z_DEFLATED, 31, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return 0;
    z.next_in = (Bytef *)(uintptr_t)in;
    z.avail_in = (uInt)n;
    z.next_out = dst;
    z.avail_out = (uInt)cap;
    int r = deflate(&z, Z_FINISH);
    size_t len = cap - z.avail_out;
    deflateEnd(&z);
    return r == Z_STREAM_END ? len : 0;
}

TEST(xf_checks_the_gzip_trailer_after_the_end_marker) {
    setup();
    card_mk("/d", true, "", 0);
    card_mk("/d/f.txt", false, "PAYLOAD-PAYLOAD", 15);
    run("tar cf p.tar d");
    size_t n = 0;
    const uint8_t *tar = card_data("/p.tar", &n);
    CHECK(tar && n > 0);
    static uint8_t gz[64 << 10];
    size_t gn = tar ? gzip_stored(tar, n, gz, sizeof(gz)) : 0;
    CHECK(gn > 0);
    uint8_t *hit = gn ? memmem(gz, gn, "PAYLOAD-PAYLOAD", 15) : NULL;
    CHECK(hit != NULL);
    if (hit)
        hit[3] ^= 0x20;                                 // "PAYload": inflate can't tell
    card_add("/p.tgz", false, gz, gn);
    card_mk("/out", true, "", 0);
    run("tar xf p.tgz -C out");
    CHECK_HAS("CRC error");
    if (hit)
        hit[3] ^= 0x20;                                 // the same archive, whole: extracts
    int i = card_find("/p.tgz");
    if (i >= 0)
        card[i].path[0] = '\0';
    card_add("/q.tgz", false, gz, gn);
    card_mk("/out2", true, "", 0);
    run("tar xf q.tgz -C out2");
    CHECK(!strstr(out ? out : "", "CRC error"));
    size_t fl = 0;
    const uint8_t *f = card_data("/out2/d/f.txt", &fl);
    CHECK(f && fl == 15 && !memcmp(f, "PAYLOAD-PAYLOAD", 15));
    check_released();
}

// tar xf looks each new file's name up as few times as the .part rules allow (#681): FatFs has
// no directory index, so every lookup is a scan of the directory, and 6 or 7 of them per file
// made a large directory's extraction quadratic. In a directory the run made: the .part's create
// (1) and the rename (2: the .part, then the free name). Dated as the archive says, all the same.
TEST(xf_looks_names_up_few_times) {
    setup();
    card_mk("/src", true, "", 0);
    card_mk("/src/d", true, "", 0);
    char path[64];
    for (int k = 0; k < 40; k++) {
        snprintf(path, sizeof(path), "/src/d/f%02d.txt", k);
        card_mk(path, false, "x", 1);
    }
    run("tar cf /a.tar -C /src d");
    CHECK_HAS("40 files, 1 directories, ");
    card_mk("/out", true, "", 0);
    lookups = 0;
    run("tar xf /a.tar -C /out");
    CHECK_HAS("40 files, 1 directories, 0 skipped: ");
    // The directory: its mkdir; each file: its .part's create and the rename; the archive's
    // own opening and the target's checks are a handful more.
    CHECK(lookups <= 40 * 3 + 12);
    if (lookups > 40 * 3 + 12)
        fprintf(stderr, "  %u lookups for 40 files\n", lookups);
    CHECK(same_tree("/src/d", "/out/d"));
    CHECK(!card_has_part());
    check_released();
}

// In a directory the run made, a new name isn't looked up before its file is written (#681): a
// name differing only in case from one written before is caught when the rename finds the name
// taken, and skipped. The same name twice is known from the paths this run made, so it's checked
// before writing as before, and the later one wins. No .part is left either way.
TEST(xf_decides_at_the_rename_in_a_new_directory) {
    setup();
    static uint8_t a[16 << 10];
    size_t n = 0;
    static const struct {
        const char *name, *data;
    } e[] = {{"d/Readme.txt", "first\n"}, {"d/README.TXT", "second\n"},
             {"d/same.txt", "one\n"}, {"d/same.txt", "two\n"}};
    n += tarw_header(a + n, "d", true, 0, 1700000000);
    for (size_t k = 0; k < sizeof(e) / sizeof(e[0]); k++) {
        size_t len = strlen(e[k].data);
        n += tarw_header(a + n, e[k].name, false, len, 1700000000);
        memcpy(a + n, e[k].data, len);
        n += len;
        memset(a + n, 0, tarw_pad(len));
        n += tarw_pad(len);
    }
    size_t end = (size_t)tarw_end(n);
    memset(a + n, 0, end);
    n += end;
    card_add("/c.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /c.tar -C /out");
    CHECK_HAS("tar: d/README.TXT: same name as d/Readme.txt on FAT\n");
    CHECK_HAS("3 files, 1 directories, 1 skipped: ");
    CHECK(card_text("/out/d/Readme.txt", "first\n"));
    CHECK(card_text("/out/d/same.txt", "two\n"));
    CHECK(card_find("/out/d/same.txt.old") < 0);
    CHECK(!card_has_part());
    check_released();
}

// #557 (F070): a huge GNU base-256 mtime wrapped in the calendar conversion and could land in
// FAT's range; it's out of range, so the file keeps its extraction date.
TEST(xf_ignores_an_mtime_past_fats_range) {
    setup();
    card_mk("/m.txt", false, "m", 1);
    run("tar cf m.tar m.txt");
    size_t n = 0;
    const uint8_t *tar = card_data("/m.tar", &n);
    CHECK(tar && n >= 512);
    static uint8_t a[64 << 10];
    if (!tar || n > sizeof(a))
        return;
    memcpy(a, tar, n);
    // mtime: 12 bytes, base-256 form. 2000-06-15 in the year 2^32 + 2000, which an int year
    // wraps to 2000: inside FAT's range, so the old code dated the file 2000-06-15.
    uint8_t *mt = a + 136;
    memset(mt, 0, 12);
    mt[0] = 0x80;
    uint64_t t = 135536077762574400ull;
    for (int k = 0; k < 8; k++)
        mt[11 - k] = (uint8_t)(t >> (8 * k));
    memset(a + 148, ' ', 8);                            // the header's checksum again
    unsigned sum = 0;
    for (int k = 0; k < 512; k++)
        sum += a[k];
    snprintf((char *)a + 148, 8, "%06o", sum);
    a[155] = ' ';
    int i = card_find("/m.txt");
    if (i >= 0)
        card[i].path[0] = '\0';
    card_add("/m2.tar", false, a, n);
    run("tar xf m2.tar");
    i = card_find("/m.txt");
    CHECK(i >= 0 && card[i].fdate == NOW_DATE);         // the extraction's date, not a wrapped one
    check_released();
}

// The file layer is asked as the shell (files_cred()): the console makes a directory under
// /sys, dates it (fs_set_times() has the layer's write check too), writes and renames a file
// there, and makes an archive there, where the layer would refuse an SSH shell's cred.
TEST(x_and_c_change_a_protected_path_as_the_console) {
    setup();
    static uint8_t a[16 << 10];
    size_t n = 0;
    n += tarw_header(a + n, "d", true, 0, C_T0);
    n += tarw_header(a + n, "d/f.txt", false, 3, C_T0);
    memcpy(a + n, "hi\n", 3);
    n += 3;
    memset(a + n, 0, tarw_pad(3));
    n += tarw_pad(3);
    size_t end = (size_t)tarw_end(n);
    memset(a + n, 0, end);
    n += end;
    card_add("/c.tar", false, a, n);
    card_mk("/sys", true, "", 0);
    run("tar xf /c.tar -C /sys");
    CHECK_HAS("1 files, 1 directories, 0 skipped: ");
    CHECK(card_dir("/sys/d"));
    CHECK(card_text("/sys/d/f.txt", "hi\n"));
    int i = card_exact("/sys/d");
    CHECK(i >= 0 && card[i].fdate == C_DATE && card[i].ftime == C_TIME);
    i = card_exact("/sys/d/f.txt");
    CHECK(i >= 0 && card[i].fdate == C_DATE && card[i].ftime == C_TIME);
    run("tar cf /sys/x.tar -C /sys d");
    CHECK_HAS("x.tar: 1 files, 1 directories, 0 skipped: ");
    CHECK(card_find("/sys/x.tar") >= 0);
    CHECK(!card_has_part());
    check_released();
}

// Decision 25 (docs/design/ext4.md §12): a path with ':' (FatFs's drive prefix) or a control
// character (where FatFs ended the path) is an invalid name, refused before the card is asked.
TEST(a_colon_or_a_control_character_is_an_invalid_name) {
    setup();
    card_mk("/m.txt", false, "m", 1);
    run("tar xf a:b.tar");
    CHECK_HAS("tar: a:b.tar: invalid name\n");
    run("tar tf a\001.tar");
    CHECK_HAS("tar: a\001.tar: invalid name\n");
    run("tar cf a:b.tar m.txt");
    CHECK_HAS("tar: a:b.tar.part: invalid name\n");
    CHECK(card_find("/a:b.tar") < 0 && !card_has_part());
    card_mk("/out", true, "", 0);
    run("tar xf m.tar -C out:x");
    CHECK_HAS("tar: out:x: no such directory\n");
    run("tar cf m.tar -C out:x m.txt");
    CHECK_HAS("tar: out:x: no such directory\n");
    check_released();
}

TEST(cf_stops) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    // A file that shrinks while read: zeros to its header's size.
    short_read = card_find("/t/rnd.bin");
    run("tar cf a.tar t/rnd.bin");
    short_read = -1;
    CHECK_HAS("tar: t/rnd.bin: shrank while read\ntar: t/rnd.bin: padded with zeros to its size\n");
    size_t len;
    const uint8_t *a = card_data("/a.tar", &len);
    static const uint8_t zeros10k[10000];
    const tt_entry_t z[] = {{"t/rnd.bin", false, zeros10k, sizeof(zeros10k), C_T0}};
    CHECK(tt_check("tar", a, len, z, 1));
    // Ctrl-C, a full card: no .part, no archive.
    cancel_after = 3;
    tick = 30000;                           // a piece of work a step
    run("tar czf b.tgz t");
    tick = 1000;
    CHECK_HAS("stopped: Ctrl-C; b.tgz not made\n");
    CHECK(card_find("/b.tgz") < 0 && !card_has_part());
    check_released();
    cancel_after = 0;
    card_room = card_used() + 3000;
    run("tar cf b.tar t");
    CHECK_HAS("stopped: card full; b.tar not made\n");
    CHECK(card_find("/b.tar") < 0 && !card_has_part());
    check_released();
    card_room = 64u << 20;
    // Busy; protected paths; no -C directory; a directory in the archive's place.
    CHECK(bigjob_try_begin("gzip", NULL) == NULL);
    run("tar cf b.tar t");
    CHECK_HAS("busy: gzip is running in another shell\n");
    bigjob_end(NULL);
    sh.io = &io_ssh;
    run("tar cf /sys/x.tar t");
    CHECK_HAS("tar: /sys/x.tar: not allowed to change this path\n");
    sh.io = &io_console;
    run("tar cf b.tar -C /nowhere t");
    CHECK_HAS("tar: /nowhere: no such directory\n");
    run("tar cf t t");
    CHECK_HAS("tar: t: is a directory\n");
    check_released();
}

// --- from a pipe (docs/design/binary-pipes.md, phase 3) ----------------------------------------

// A fixture as what is piped in, the first `cut` bytes of it (all with 0).
static void pipe_fixture(const char *name, size_t cut, bool fails) {
    size_t n;
    const uint8_t *d = fixture(name, &n);
    in_len = cut && cut < n ? cut : n;
    memcpy(in_data, d, in_len);
    in_pos = 0;
    in_piped = true;
    in_fails = fails;
    in_gap = false;
    failed_calls = 0;
}

TEST(x_and_t_from_a_pipe) {
    static const struct {
        const char *file;
        bool with_long;
        const char *summary;
    } cases[] = {
        {"tar/ustar.tar", false, "4 files, 3 directories, 0 skipped: "},
        {"tar/ustar.tgz", false, "4 files, 3 directories, 0 skipped: "},
        {"tar/gnu.tar.gz", true, "5 files, 4 directories, 0 skipped: "},
        {"tar/pax.tar", true, "5 files, 4 directories, 0 skipped: "},
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        setup();
        card_add("/out", true, "", 0);
        pipe_fixture(cases[k].file, 0, false);
        run(k % 2 ? "tar x -C /out" : "tar xf - -C /out");
        CHECK_HAS(cases[k].summary);
        CHECK_NOT("stopped");
        check_tree("/out", cases[k].with_long);
        CHECK(in_pos > 0);                  // up to the archive's end: the padding after it
        CHECK_EQ(failed_calls, 0);          // isn't read (the line stops the writer)
        CHECK(card_find("/-") < 0);
        check_released();
    }
    setup();                                // the listing is the one a file gives
    card_put("/u.tgz", "tar/ustar.tgz");
    run("tar tf u.tgz");
    char *want = listing();
    pipe_fixture("tar/ustar.tgz", 0, false);
    run("tar t");
    char *got = listing();
    CHECK(!strcmp(got, want));
    free(got);
    free(want);
    in_piped = false;
    check_released();
}

// The rules for names from the archive hold for a pipe too.
TEST(x_from_a_pipe_keeps_the_safety_rules) {
    setup();
    pipe_fixture("tar/evil.tar", 0, false);
    run("tar x");
    CHECK_HAS("../evil.txt: unsafe path");
    CHECK(card_find("/evil.txt") < 0 && card_find("/../evil.txt") < 0);
    in_piped = false;
    check_released();
}

// A cut stream, a failed writer: the entry being written is removed, and the line knows.
TEST(x_from_a_failed_pipe_leaves_no_part) {
    setup();
    pipe_fixture("tar/ustar.tar", 3000, true);  // the writer failed in the middle of a file
    run("tar x");
    CHECK_HAS("stopped: input failed\n");
    CHECK(!card_has_part());
    CHECK(failed_calls >= 1);
    check_released();

    setup();
    pipe_fixture("tar/cut.tgz", 0, false);       // ended cleanly, but the archive is cut
    run("tar x");
    CHECK_HAS("stopped: ");
    CHECK(!card_has_part());
    CHECK(failed_calls >= 1);
    check_released();

    setup();
    pipe_fixture("tar/ustar.tar", 0, false);
    tick = 20000;
    cancel_after = 4;
    run("tar x");
    CHECK_HAS("stopped: Ctrl-C\n");
    CHECK(!card_has_part());
    in_piped = false;
    check_released();
}

// No pipe and no f: say so. With a pipe in, the worst case (gzip's decoder too) must fit at the
// start, though the archive may turn out to be plain.
TEST(x_from_a_pipe_usage_and_memory) {
    setup();
    in_piped = false;
    failed_calls = 0;
    run("tar x");
    CHECK_HAS("tar: no archive: give f <archive>, or pipe one in\n");
    CHECK(failed_calls >= 1);               // a usage error fails the command: a reader after
    failed_calls = 0;                       // it is stopped, not fed an empty input
    run("tar q");
    CHECK_EQ(failed_calls, 1);
    CHECK_HAS("       <command> | tar t|x [-C <dir>] [-f]\n");
    run("tar c dir");
    CHECK_HAS("tar: an archive is not written to the terminal; use > <file>, | <command> or "
              "f <archive>\n");
    pipe_fixture("tar/ustar.tar", 0, false);
    heap_free_now = 100 * 1024;             // enough for a plain file archive, not the worst case
    run("tar x");
    CHECK_HAS("tar: not enough memory: needs ");
    CHECK_EQ(in_pos, 0);
    CHECK_EQ(failed_calls, 1);
    in_piped = false;
    check_released();
}

// --- to the output (docs/design/binary-pipes.md, phase 4) ---------------------------------------

// tar c with no f (or f -) writes the same bytes tar cf would put in the file, paced by the
// next command's room; its messages stay apart.
TEST(c_to_the_output_is_the_archive) {
    static const char *const forms[][2] = {
        {"tar cf a.tar t", "tar c t"}, {"tar czf a.tar t", "tar czf - t"},
    };
    for (size_t k = 0; k < 2; k++) {
        setup();
        static tt_entry_t e[32];
        c_tree(e);
        run(forms[k][0]);
        size_t len;
        const uint8_t *a = card_data("/a.tar", &len);
        uint8_t *want = malloc(len);
        memcpy(want, a, len);
        out_piped = msgs_apart = true;
        err_len = 0;
        write_space = 700;
        run(forms[k][1]);
        CHECK_EQ(out_len, len);
        CHECK(out_len == len && !memcmp(out, want, len));
        CHECK(strstr(err, "-: 6 files, 16 directories, ") != NULL);
        CHECK(!card_has_part() && card_find("/-") < 0);
        free(want);
        out_piped = msgs_apart = false;
        check_released();
    }
}

// -v with the archive as the output: the names go to the terminal, never into the stream (#363).
TEST(cv_to_the_output_keeps_the_names_out_of_the_archive) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    run("tar cf a.tar t");
    size_t len;
    const uint8_t *a = card_data("/a.tar", &len);
    uint8_t *want = malloc(len);
    memcpy(want, a, len);
    out_piped = msgs_apart = true;
    err_len = 0;
    run("tar cv t");
    CHECK_EQ(out_len, len);
    CHECK(out_len == len && !memcmp(out, want, len));
    CHECK(strstr(err, "t/\nt/a.txt\n") != NULL);
    free(want);
    out_piped = msgs_apart = false;
    check_released();
}

// Back through a pipe: tar c | tar x makes the same tree.
TEST(c_to_the_output_reads_back) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    out_piped = msgs_apart = true;
    err_len = 0;
    run("tar cz t");
    CHECK(out_len > 2 && (uint8_t)out[0] == 0x1f);
    in_len = out_len;
    memcpy(in_data, out, out_len);
    in_pos = 0;
    in_piped = true;
    in_fails = in_gap = false;
    out_piped = msgs_apart = false;
    card_mk("/back", true, "", 0);
    run("tar x -C /back");
    CHECK_HAS("6 files, 16 directories, 0 skipped: ");
    CHECK(same_tree("/t", "/back/t"));
    in_piped = false;
    check_released();
}

// Stopped (Ctrl-C) or with nothing to archive: said, and the line is told the archive is cut.
TEST(c_to_the_output_stopped) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    out_piped = msgs_apart = true;
    err_len = 0;
    failed_calls = 0;
    write_space = 100;
    tick = 20000;
    cancel_after = 3;
    run("tar c t");
    CHECK(strstr(err, "stopped: Ctrl-C; the archive is incomplete\n") != NULL);
    CHECK_EQ(failed_calls, 1);
    cancel_after = 0;
    err_len = 0;
    failed_calls = 0;
    run("tar c nothing-here");
    CHECK(strstr(err, "nothing to archive") != NULL);
    CHECK_EQ(failed_calls, 1);
    out_piped = msgs_apart = false;
    check_released();
}

// --- progress, summary and log (#679) ----------------------------------------------------------

// Each progress line drawn ("<CL>", its text, and the next "<CL>": a summary after the last one
// ends in a newline instead) fits in `cols` - 1 columns (the fixtures' names are ASCII). Returns
// how many were drawn.
static unsigned lines_fit(unsigned cols) {
    unsigned drawn = 0;
    for (const char *p = out ? strstr(out, "<CL>") : NULL; p; p = strstr(p, "<CL>")) {
        p += 4;
        size_t len = strcspn(p, "<\n");
        if (len && p[len] == '<') {
            drawn++;
            CHECK(len <= cols - 1);
            if (len > cols - 1)
                fprintf(stderr, "  too wide (%zu): \"%.*s\"\n", len, (int)len, p);
        }
    }
    return drawn;
}

TEST(xf_draws_a_progress_line_on_a_terminal) {
    setup();
    card_put("/g.tar", "tar/gnu.tar");
    card_add("/out", true, "", 0);
    term_cols = 80;
    tick = 100000;                          // 0.1 s a clock read: lines are due
    run("tar xf g.tar -C /out");
    CHECK(lines_fit(80) > 0);
    CHECK_HAS("% of the archive, ");
    CHECK_HAS(" KB/s: dir");                // the directory being written
    CHECK_HAS("<CL>5 files, 4 directories, 0 skipped: ");  // cleared before the summary
    CHECK_HAS(" KB/s, ");
    CHECK_HAS(" files/s)\n");
    CHECK_NOT("stopped");
    check_released();

    setup();                                // narrow: the directory is cut from its start
    card_put("/u.tar", "tar/ustar.tar");
    card_add("/out", true, "", 0);
    term_cols = 60;
    tick = 100000;
    run("tar xf u.tar -C /out");
    CHECK(lines_fit(60) > 0);
    CHECK_HAS(": ...xxxx");
    term_cols = 30;                         // narrower than the counts: they are cut instead
    run("tar xf u.tar -C /out -f");
    CHECK(lines_fit(30) > 0);
    check_released();

    setup();                                // from a pipe: no size, so no percentage
    card_add("/out", true, "", 0);
    pipe_fixture("tar/gnu.tar", 0, false);
    term_cols = 80;
    tick = 100000;
    run("tar x -C /out");
    CHECK(lines_fit(80) > 0);
    CHECK_NOT("% of the archive");
    CHECK_HAS("<CL>5 files, 4 directories, 0 skipped: ");
    in_piped = false;
    check_released();
}

TEST(no_progress_line_without_a_terminal_with_v_into_a_pipe_or_listing) {
    static const struct {
        const char *line;
        int cols;
        bool piped;
    } cases[] = {
        {"tar xf g.tar -C /out", -1, false},    // ssh -T, or detached
        {"tar xvf g.tar -C /out", 80, false},   // v shows each name
        {"tar xf g.tar -C /out", 80, true},     // into a pipe
        {"tar tf g.tar", 80, false},            // the listing is the output
        {"tar cvf a.tar out", 80, false},
    };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        setup();
        card_put("/g.tar", "tar/gnu.tar");
        card_add("/out", true, "", 0);
        if (!strncmp(cases[k].line, "tar c", 5))
            run("tar xf g.tar -C /out");        // something to archive
        term_cols = cases[k].cols;
        out_piped = cases[k].piped;
        tick = 100000;
        run(cases[k].line);
        out_piped = false;
        CHECK_NOT("<CL>");
        CHECK_NOT("% of the archive");
        // The summary still comes.
        CHECK_HAS(strstr(cases[k].line, " tf ") ? " KB/s)\n" : " files/s)");
        check_released();
    }
}

TEST(cf_draws_a_progress_line_and_says_its_rate) {
    setup();
    card_put("/g.tar", "tar/gnu.tar");
    card_add("/out", true, "", 0);
    run("tar xf g.tar -C /out");
    term_cols = 80;
    tick = 100000;
    run("tar cf a.tar out");
    CHECK(lines_fit(80) > 0);
    CHECK_HAS("<CL>a.tar: 5 files, 5 directories, 0 skipped: ");
    CHECK_HAS(" read in ");
    CHECK_HAS(" bytes made\n");
    check_released();
}

TEST(one_log_line_at_the_end) {
    setup();
    card_put("/g.tar", "tar/gnu.tar");
    card_add("/out", true, "", 0);
    run("tar xf g.tar -C /out");
    CHECK_EQ(log_lines, 1);
    CHECK(log_last == strstr(log_last, "tar: 5 files, 4 directories, 0 skipped, "));
    CHECK(strstr(log_last, ": /g.tar into /out") != NULL);
    CHECK(strstr(log_last, "stopped") == NULL);

    log_lines = 0;
    run("tar tf g.tar");                    // a listing changes nothing: no log line
    CHECK_EQ(log_lines, 0);

    setup();                                // stopped: said how
    card_put("/g.tar", "tar/gnu.tar");
    card_add("/out", true, "", 0);
    cancel_after = 3;
    tick = 20000;                           // a piece of work a step
    run("tar xf g.tar -C /out");
    CHECK_EQ(log_lines, 1);
    CHECK(strstr(log_last, ", stopped: Ctrl-C: /g.tar into /out") != NULL);
    CHECK_HAS(")\nstopped: Ctrl-C\n");
    check_released();

    setup();                                // cf: what was made, from where
    card_put("/g.tar", "tar/gnu.tar");
    card_add("/out", true, "", 0);
    run("tar xf g.tar -C /out");
    log_lines = 0;
    run("tar cf a.tar out");
    CHECK_EQ(log_lines, 1);
    CHECK(strstr(log_last, ": /a.tar from /") != NULL);
    log_lines = 0;
    cancel_after = 2;
    tick = 20000;
    run("tar cf b.tar out");
    CHECK_EQ(log_lines, 1);
    CHECK(strstr(log_last, ", stopped: Ctrl-C: /b.tar from /") != NULL);
    check_released();
}

// --- the hashes of the paths created, in 4 KB blocks (#687) -------------------------------------

// A plain archive: directory d, then `files` files d/f0000.txt ..., then the extra `more` entries.
static size_t many_files(uint8_t *a, size_t cap, unsigned files, const char *const *more,
                         size_t n_more) {
    size_t n = tarw_header(a, "d", true, 0, 1700000000);
    for (unsigned k = 0; k < files + n_more; k++) {
        char name[32];
        if (k < files)
            snprintf(name, sizeof(name), "d/f%04u.txt", k);
        else
            snprintf(name, sizeof(name), "%s", more[k - files]);
        CHECK(n + 1024 + 10240 < cap);
        n += tarw_header(a + n, name, false, 1, 1700000000);
        a[n] = 'x';
        memset(a + n + 1, 0, 511);
        n += 512;
    }
    size_t end = (size_t)tarw_end(n);
    memset(a + n, 0, end);
    return n + end;
}

// Past one block (512 hashes) and the next, a case clash and a repeated name are still known,
// whichever block remembers the first one.
TEST(xf_remembers_paths_across_blocks) {
    setup();
    static uint8_t a[1300 * 1024];
    static const char *const more[] = {"d/F0007.TXT", "d/f0600.txt", "d/F1090.txt"};
    size_t n = many_files(a, sizeof(a), 1100, more, 3);
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    CHECK_HAS("tar: d/F0007.TXT: same name as d/f0007.txt on FAT\n");     // block 0
    CHECK_HAS("tar: d/F1090.txt: same name as d/f1090.txt on FAT\n");     // block 2
    CHECK_HAS("1101 files, 1 directories, 2 skipped: ");                    // f0600 twice: replaced
    CHECK_NOT("too many names");
    CHECK(files_most > 3 * 4096);                                           // three blocks held
    CHECK(!card_has_part());
    check_released();
}

// With room on the heap, tar remembers 4096 paths (8 blocks) and no more: the heap is kept for
// TLS and mail during a long run. Past the cap it says so once, with the count.
TEST(xf_remembers_at_most_4096_paths) {
    setup();
    static uint8_t a[4300 * 1024];
    // Paths 1 to 4096 (d, f0000 ... f4094) are remembered, f4095 on not.
    static const char *const more[] = {"d/f0010.txt", "d/F4000.TXT", "d/f4098.txt"};
    size_t n = many_files(a, sizeof(a), 4100, more, 3);
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    CHECK_HAS("tar: too many names to remember (4096): from here an existing file is replaced "
              "only with -f, and case clashes aren't caught\n");
    CHECK_NOT("tar: d/f0010.txt");                                          // remembered: replaced
    CHECK_HAS("tar: d/F4000.TXT: same name as d/f4000.txt on FAT\n");     // block 7, the last
    CHECK_HAS("tar: d/f4098.txt: exists (-f replaces it)\n");             // past the cap
    CHECK_HAS("4101 files, 1 directories, 2 skipped: ");
    size_t most = files_most;
    CHECK(!card_has_part());
    check_released();

    setup();                                    // the job's own size, with one block of hashes
    n = many_files(a, sizeof(a), 1, NULL, 0);
    card_add("/one.tar", false, a, n);
    card_mk("/o1", true, "", 0);
    tick = 20000;                               // a piece of work a step: the job is seen whole
    run("tar xf /one.tar -C /o1");
    tick = 1000;
    CHECK(most == files_most - hash_block() + 8 * hash_block());                            // 8 blocks, not 9
    check_released();
}

// On a busy heap a block that would leave less than HEAP_KEEP free isn't taken: the run says how
// many paths it remembers, and goes on. Past that, an existing file is skipped without -f.
TEST(xf_remembers_what_the_heap_allows) {
    setup();                                    // the job's own size, with one block of hashes
    static uint8_t a[1300 * 1024];
    size_t n = many_files(a, sizeof(a), 1, NULL, 0);
    card_add("/one.tar", false, a, n);
    card_mk("/o1", true, "", 0);
    tick = 20000;                               // a piece of work a step: the job is seen whole
    run("tar xf /one.tar -C /o1");
    tick = 1000;
    size_t job = files_most - hash_block();
    check_released();

    setup();                                    // room for the job and two blocks, not three
    heap_counts = true;
    heap_free_now = job + 64 * 1024 + 4096 + 4096 + 2048;
    // Paths 1 to 1024 (d, f0000 ... f1022) are remembered, the rest not.
    static const char *const more[] = {"d/f0005.txt", "d/f1060.txt", "d/F1050.TXT"};
    n = many_files(a, sizeof(a), 1100, more, 3);
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    CHECK_HAS("tar: too many names to remember (1024): from here an existing file is replaced "
              "only with -f, and case clashes aren't caught\n");
    CHECK_NOT("tar: d/f0005.txt");              // remembered: the later one wins, as before
    CHECK_HAS("tar: d/f1060.txt: exists (-f replaces it)\n");   // not remembered: the first wins
    CHECK_HAS("tar: d/F1050.TXT: exists (-f replaces it)\n");   // a clash, not caught as one
    CHECK_HAS("1101 files, 1 directories, 2 skipped: ");
    CHECK(files_most <= job + 2 * hash_block() + 512);    // two blocks, never a third
    int said = said_at;
    CHECK(said > 0);
    check_released();

    // Once said, tar doesn't start remembering again when the heap frees up: "from here" holds.
    setup();
    heap_counts = true;
    heap_free_now = job + 64 * 1024 + 4096 + 4096 + 2048;
    heap_more = 300 * 1024;
    heap_more_at = said + 10;
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    heap_more_at = 0;
    CHECK_HAS("too many names to remember (1024)");
    CHECK_HAS("tar: d/f1060.txt: exists (-f replaces it)\n");
    CHECK(files_most <= job + 2 * hash_block() + 512);
    check_released();
}

#ifdef SOS_TEST_COMMANDS
#include "core/memlimit.h"

// A test build's `mem limit tar` (#1111 phase 1c): past the default 8 blocks, and below them.
TEST(xf_remembers_what_mem_limit_tar_sets) {
    const char *why;
    setup();                                    // the job's own size, with one block of hashes
    static uint8_t a[4300 * 1024];
    size_t n = many_files(a, sizeof(a), 1, NULL, 0);
    card_add("/one.tar", false, a, n);
    card_mk("/o1", true, "", 0);
    tick = 20000;
    run("tar xf /one.tar -C /o1");
    tick = 1000;
    size_t job = files_most - hash_block();
    check_released();

    // 9 blocks: the 4101 paths are all remembered, where the default stops at 4096.
    CHECK(memlimit_set("tar", 4608, NULL, &why));
    setup();
    static const char *const more[] = {"d/f0010.txt", "d/F4000.TXT", "d/f4098.txt"};
    n = many_files(a, sizeof(a), 4100, more, 3);
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    CHECK_NOT("too many names");
    CHECK_NOT("tar: d/f4098.txt");                                          // remembered: replaced
    CHECK_HAS("tar: d/F4000.TXT: same name as d/f4000.txt on FAT\n");
    CHECK_HAS("4102 files, 1 directories, 1 skipped: ");
    CHECK(files_most >= job + 9 * hash_block());                             // a ninth block
    CHECK(files_most <= job + 9 * hash_block() + 512);
    check_released();

    // 2 blocks, with the heap to spare: the limit, not the heap, stops it at 1024.
    CHECK(memlimit_set("tar", 1024, NULL, &why));
    setup();
    static const char *const few[] = {"d/f0005.txt", "d/f1060.txt"};
    n = many_files(a, sizeof(a), 1100, few, 2);
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    CHECK_HAS("tar: too many names to remember (1024): ");
    CHECK_NOT("tar: d/f0005.txt");
    CHECK_HAS("tar: d/f1060.txt: exists (-f replaces it)\n");
    CHECK(files_most <= job + 2 * hash_block() + 512);
    check_released();
    memlimit_reset();
}
#endif

TEST_MAIN(
#ifdef SOS_TEST_COMMANDS
    RUN(xf_remembers_what_mem_limit_tar_sets);
#endif
    names();
    RUN(the_table_follows_the_rule);
    RUN(c_to_the_output_is_the_archive);
    RUN(cv_to_the_output_keeps_the_names_out_of_the_archive);
    RUN(c_to_the_output_reads_back);
    RUN(c_to_the_output_stopped);
    RUN(x_and_t_from_a_pipe);
    RUN(x_from_a_pipe_keeps_the_safety_rules);
    RUN(x_from_a_failed_pipe_leaves_no_part);
    RUN(x_from_a_pipe_usage_and_memory);
    RUN(xf_each_format);
    RUN(xf_stops_when_the_card_changes_and_deletes_nothing);
    RUN(xf_never_overwrites_a_part);
    RUN(cf_never_overwrites_a_part);
    RUN(xf_v7_b256_signed_global);
    RUN(tf_lists_and_says_what_xf_would_skip);
    RUN(tf_is_paced_by_the_terminal);
    RUN(xf_safety_rules);
    RUN(xf_pax_and_long_names);
    RUN(existing_files_need_f);
    RUN(stops_leave_no_part);
    RUN(no_size_limit_on_exfat);
    RUN(usage_dirs_memory_one_at_a_time);
    RUN(cf_round_trip);
    RUN(cf_stops_when_the_card_changes_and_deletes_nothing);
    RUN(czf_round_trip);
    RUN(cf_names_as_given);
    RUN(cf_skips);
    RUN(cf_depth_and_name_limits);
    RUN(cf_names_xf_can_restore);
    RUN(xf_checks_the_gzip_trailer_after_the_end_marker);
    RUN(xf_looks_names_up_few_times);
    RUN(xf_decides_at_the_rename_in_a_new_directory);
    RUN(xf_ignores_an_mtime_past_fats_range);
    RUN(cf_stops);
    RUN(x_and_c_change_a_protected_path_as_the_console);
    RUN(a_colon_or_a_control_character_is_an_invalid_name);
    RUN(xf_draws_a_progress_line_on_a_terminal);
    RUN(no_progress_line_without_a_terminal_with_v_into_a_pipe_or_listing);
    RUN(cf_draws_a_progress_line_and_says_its_rate);
    RUN(one_log_line_at_the_end);
    RUN(xf_remembers_paths_across_blocks);
    RUN(xf_remembers_at_most_4096_paths);
    RUN(xf_remembers_what_the_heap_allows);
    card_clear();
    free(out);
)
