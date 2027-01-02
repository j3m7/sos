// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/files/tar.c: tar tf and tar xf as the shell runs them, over the file layer's
// backend in memory (src/fs/fs_mem.c; names are their bytes, as on ext4), with the real
// tar_parse.c, gz.c, files.c, bigjob.c and zlib, on the archives of tests/data/archives/tar/.
// Listing (plain and gzipped, paced by the terminal); extracting GNU, pax, ustar, v7 and bsdtar
// archives with their dates; the safety rules on crafted archives (.., leading /, names FAT
// refused, case clashes, links, devices, protected paths, the archive itself); existing files
// without and with -f; Ctrl-C, a full card, damaged archives; -C; the memory check, the
// one-at-a-time rule, and the heap given back.

#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <strings.h>
#include <time.h>

#include <zlib.h>

#include "pico/rand.h"
#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/log.h"
#include "core/heaptag.h"
#include "core/memlimit.h"
#include "core/wdog.h"
#ifdef SOS_TAR_PSRAM
#include "core/psheap.h"
#endif
#include "files/bigjob.h"
#include "files/extract.h"
#include "files/files.h"
#include "files/partname.h"
#include "files/rm.h"
#include "files/sdcard.h"
#include "fs/fs_mem.h"
#include "files/tar.h"
#include "files/tar_write.h"
#include "shell/shell.h"
#include "tar_tools.h"
#include "longtree.h"
#ifdef SOS_EXT4_TWIN_TEST
#include "fs_mem_ext4.h"
#include "ext4.h"
#endif
#include "test.h"
#ifdef SOS_TAR_PROGRAM
#include "tar_program.h"
#include "files/openfiles_abi.h"
#include "native/abi.h"
#define A_PROGRAM 1
#define DIRS_AT_MOST 2              // its own
#else
#define A_PROGRAM 0
#define DIRS_AT_MOST 4
#endif
#include "time/tzshow.h"

#ifndef ARCHIVES_DIR
#error "ARCHIVES_DIR: tests/data/archives"
#endif

// --- the card: the file layer's backend in memory (src/fs/fs_mem.c) ----------------------------

// FS_MEM_ENTRIES is 4200 for this program, 16,500 for test_tar_psram (tests/CMakeLists.txt): room
// for an archive past the paths tar remembers, 4096 (#687) or, in the Plus 2 W build, 16,384
// (#1171).
#define CARD_PATH  1100
#define CARD_ROOM  (64u << 20)  // the card's size unless a test fills it (fs_mem_set_capacity())
#define T_NOW 1795737600        // 2026-11-27 00:00:00 UTC: fs_mem's clock, what a file closed gets

// Bytes the card's files hold now.
static size_t card_used(void) {
    uint64_t total = 0, free_bytes = 0;
    CHECK_EQ(fs_space(&total, &free_bytes), FS_OK);
    return (size_t)(total - free_bytes);
}

// A file (or with `dir`, a directory) put on the card dated `t` (0: none, as a file being
// written has).
static bool card_put_at(const char *path, bool dir, const void *data, size_t len, int64_t t) {
    fs_mem_set_time(t);
    fs_err_t err = dir ? fs_mkdir(&FS_SYSTEM, path) : fs_mem_put(path, data, len);
    fs_mem_set_time(T_NOW);
    if (err != FS_OK)
        fprintf(stderr, "  %s: can't put it on the card: %s\n", path, fs_strerror(err));
    return err == FS_OK;
}

static bool card_add(const char *path, bool dir, const void *data, size_t len) {
    return card_put_at(path, dir, data, len, 0);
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
    CHECK(card_add(path, false, d, n));
}

// Both cards this runs on tell names apart by case (a name differing only in case is a file of
// its own: a name is its bytes) and stamp a directory whenever an entry in it changes.

// The longest path the card takes: the ext4 backend stops at FS_EXT4_PATH_MAX - 1 bytes, and the
// card in memory with it.
#define CARD_PATH_MOST (FS_MEM_PATH_MAX - 1)

// Is `path` on the card?
static bool card_has(const char *path) {
    fs_stat_t st;
    return fs_stat(&FS_SYSTEM, path, &st) == FS_OK;
}

// Is `path` on the card exactly so spelled, each name as the card keeps it? Its stat in *st.
static bool card_exact(const char *path, fs_stat_t *st) {
    char p[CARD_PATH];
    snprintf(p, sizeof(p), "%s", path);
    for (char *slash = p + 1;; slash++) {
        slash = strchr(slash, '/');
        if (slash)
            *slash = '\0';
        const char *name = strrchr(p, '/') + 1;
        if (fs_stat(&FS_SYSTEM, p, st) != FS_OK || strcmp(st->name, name))
            return false;
        if (!slash)
            return true;
        *slash = '/';
    }
}

// The file's contents (exactly spelled), in a buffer of its own until the next call; NULL if
// there is no such file.
static const uint8_t *card_data(const char *path, size_t *len) {
    static uint8_t *buf;
    static size_t cap;
    fs_stat_t st;
    *len = 0;
    if (!card_exact(path, &st) || st.kind != FS_KIND_FILE)
        return NULL;
    if (st.size + 1 > cap)
        buf = realloc(buf, cap = (size_t)st.size + 1);
    CHECK_EQ(fs_mem_get(path, buf, cap, len), FS_OK);
    return buf;
}

// Does the card's `path` (exactly spelled) hold `len` bytes of `data`?
static bool card_holds(const char *path, const void *data, size_t len) {
    size_t n;
    const uint8_t *got = card_data(path, &n);
    return got && n == len && !memcmp(got, data, len);
}

static bool card_text(const char *path, const char *text) {
    return card_holds(path, text, strlen(text));
}

static bool card_dir(const char *path) {
    fs_stat_t st;
    return card_exact(path, &st) && st.kind == FS_KIND_DIR;
}

// The modification time of `path` (exactly spelled), UTC seconds; -1 for no such path.
static int64_t card_mtime(const char *path) {
    fs_stat_t st;
    return card_exact(path, &st) ? st.mtime.sec : -1;
}

static void card_remove(const char *path) {
    CHECK_EQ(fs_remove(&FS_SYSTEM, path), FS_OK);
}

// Calls `fn` for each entry under the directory `dir` (its path), depth first; true while `fn`
// says go on. A directory is read whole and closed before the walk goes into its entries, so
// that the walk holds one directory handle at a time.
typedef bool card_walk_fn(const char *path, const fs_stat_t *st, void *arg);

static bool card_walk(const char *dir, card_walk_fn *fn, void *arg) {
    fs_dir_t d;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return true;
    size_t n = 0, cap = 0;
    fs_stat_t *all = NULL;
    fs_stat_t st;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0]) {
        if (n == cap)
            all = realloc(all, (cap = cap ? 2 * cap : 16) * sizeof(*all));
        all[n++] = st;
    }
    fs_closedir(&d);
    bool go = true;
    for (size_t i = 0; i < n && go; i++) {
        char p[CARD_PATH];
        snprintf(p, sizeof(p), "%s/%s", strcmp(dir, "/") ? dir : "", all[i].name);
        go = fn(p, &all[i], arg) && (all[i].kind != FS_KIND_DIR || card_walk(p, fn, arg));
    }
    free(all);
    return go;
}

static bool not_a_part(const char *path, const fs_stat_t *st, void *arg) {
    (void)st;
    bool *found = arg;
    size_t n = strlen(path);
    *found = n > 5 && !strcmp(path + n - 5, ".part");
    return !*found;
}

static bool card_has_part(void) {
    bool found = false;
    card_walk("/", not_a_part, &found);
    return found;
}

static uint64_t now, tick;

uint64_t time_us_64(void) {
    return now += tick;
}

// Name lookups the layer asked the card for: each is a scan of a directory on a card (#681). A
// rename looks up two names; the open-file table's key is a lookup too.
static unsigned lookups_at;

static unsigned lookups_now(void) {
    return fs_mem_calls(FS_MEM_OPEN) + fs_mem_calls(FS_MEM_STAT) + fs_mem_calls(FS_MEM_REMOVE) +
           2 * fs_mem_calls(FS_MEM_RENAME) + fs_mem_calls(FS_MEM_MKDIR) +
           fs_mem_calls(FS_MEM_SET_TIMES) + fs_mem_calls(FS_MEM_SET_MODE) +
           fs_mem_calls(FS_MEM_KEY_OF);
}

static unsigned lookups(void) {
    return lookups_now() - lookups_at;
}

// A file that shrinks while read (fs_mem_watch()): at the first read of the file whose identity
// is short_read (0: none), it is emptied, dated as it was.
static fs_id_t short_read;
static char short_path[CARD_PATH];

static void shrink_at_read(fs_mem_op_t op, fs_id_t id, uint64_t size) {
    (void)size;
    if (op == FS_MEM_READ && short_read.ino && id.ino == short_read.ino) {
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_SYSTEM, short_path, &st), FS_OK);
        CHECK(card_put_at(short_path, false, "", 0, st.mtime.sec));
        short_read.ino = 0;
    }
}

static void shrinks_while_read(const char *path) {
    fs_file_t f;
    snprintf(short_path, sizeof(short_path), "%s", path);
    CHECK_EQ(fs_open(&f, &FS_SYSTEM, path, FS_O_READ), FS_OK);
    CHECK_EQ(fs_file_id(&f, &short_read), FS_OK);
    fs_close(&f);
    fs_mem_watch(shrink_at_read);
}

// Directory handles open now, and the most at once since setup() (the layer's handle records).
static unsigned dirs_open(void) {
    return fs_mem_dirs_open(NULL);
}

static unsigned dirs_open_max(void) {
    unsigned most = 0;
    fs_mem_dirs_open(&most);
    return most;
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return true;
}

bool sdcard_mounted(void) {
    return true;
}

// swap_after: the card is pulled and one put back after that many steps (#446); deletes after it
// must be none (the names are the new card's): unlinks_after_swap() counts them.
static int steps;
static unsigned step_lookups;   // the most name lookups one step made
static int feeds;               // of the watchdog
static int swap_after;
static bool swapped;
static unsigned removes_at_swap;

static unsigned unlinks_after_swap(void) {
    return swapped ? fs_mem_calls(FS_MEM_REMOVE) - removes_at_swap : 0;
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
static int appears_at;          // someone else makes /out/d/f before this step (0: never)
static int dirs_move_after;     // /u/in is moved and /u/stash takes its name (0: never)
static const char *appears_path;    // or this file in its place
// Someone else removes this file, once it is there, and the directory it is in (NULL: nobody).
static const char *vanish_file, *vanish_dir;
static int cancel_after;        // shell_run_job cancels the job after this many steps (0: never)
static const char *cancel_at;   // or before the first step that finds this path on the card
// A directory's name is given to something else during the run. Before the first step that
// finds `gone_when` on the card (or, with `gone_mkdirs`, before the first step after that many
// calls to make a directory), each directory of `gone_dir` is removed from it, with the one
// "f" it holds if any (GONE); or moved away, to "/away0" and "/away1", and another directory
// (OTHER_DIR) or a file (OTHER_FILE) put under its name, with the owner `gone_uid` (OTHER_UID
// unless a test sets it), the mode OTHER_MODE and the date T_OTHER; or removed in that way, and
// such a directory or file made under its name (REMADE_DIR, REMADE_FILE), which may get the
// number the directory had.
typedef enum { GONE, OTHER_DIR, OTHER_FILE, REMADE_DIR, REMADE_FILE } gone_as_t;
static const char *gone_when, *gone_dir[2];
static unsigned gone_mkdirs;
static gone_as_t gone_as;
static uint16_t gone_uid;
#define OTHER_UID  1002
#define OTHER_MODE 0711
#define T_OTHER    1600000000   // 2020-09-13 12:26:40 UTC
// What the pass that stopped the job asked of the card: dates set, modes set, names in all
// (lookups_now()).
static unsigned stop_times, stop_modes, stop_looks, stop_lookups;
// The temporary a run makes in its target directory for a deep file (far_next() names it), looked
// at before each step: at how many steps it was there, and at how many of them not private.
static char far_path[300];      // "": not looked at
static unsigned far_seen, far_open_to_others;
// For the rule that only the file the run wrote is renamed: once that temporary is closed, its
// name gets another file, with this text ("": no file). NULL: it stays the run's.
static const char *far_swap;
static const char *far_swap_from;   // not NULL: that file is this one, renamed over the name
static const char *far_aside;       // not NULL: the run's file is kept, under this name
static bool far_swapped;        // done
static bool far_stop;           // and the run is stopped before its next step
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
static int failed_calls, failed_cut;    // and those that say the output is cut

bool shell_input_piped(const shell_t *s) {
    (void)s;
    return in_piped;
}

static bool out_piped;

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
    failed_calls++;
    failed_cut += !s->job.whole;            // shell_job_failed_whole()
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

// The log: each line tar writes (user facility, info), the first and the last one kept.
static unsigned log_lines;
static char log_first[LOG_LINE_MAX + 1], log_last[LOG_LINE_MAX + 1];

static char record_last[LOG_LINE_MAX + 1];             // the record of a root shell's change

void log_msg(int priority, const char *fmt, ...) {
    if (priority == (SOS_LOG_AUTH | SOS_LOG_NOTICE)) {  // not tar's own line: users.md §8.4
        va_list rp;
        va_start(rp, fmt);
        vsnprintf(record_last, sizeof(record_last), fmt, rp);
        va_end(rp);
        return;
    }
    if (priority == (SOS_LOG_USER | SOS_LOG_NOTICE))    // `rm -r`'s line, not tar's
        return;
    CHECK_EQ(priority, SOS_LOG_USER | SOS_LOG_INFO);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(log_last, sizeof(log_last), fmt, ap);
    va_end(ap);
    if (!log_lines)
        strcpy(log_first, log_last);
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
static size_t files_sram_most;   // ... of it in SRAM
static int heap_more_at;         // at this step the heap frees up to heap_more (0: never)
static size_t heap_more;
static int said_at;              // the step at which "too many names" was first printed

void shell_job_ready(shell_t *s) { (void)s; }  // the main loop's sleep (#1079): none here
bool shell_job_room(shell_t *s, int need) {     // rm's lines always have room
    (void)s;
    (void)need;
    return true;
}
void wdog_feed(void) { feeds++; }

// What others do before a step, or before a program's call: first what comes before a stop there.
static void others_first(void) {
    if (swap_after && steps == swap_after) {    // before a stop at the same step
        removes_at_swap = fs_mem_calls(FS_MEM_REMOVE);
        swapped = true;
        fs_mem_card_change(true);       // the mount forgets every directory open before
    }
    if ((gone_when && card_has(gone_when)) ||
        (gone_mkdirs && fs_mem_calls(FS_MEM_MKDIR) >= gone_mkdirs)) {
        for (unsigned k = 0; k < 2 && gone_dir[k]; k++) {
            char p[64];
            const char *dir = gone_dir[k];
            if (gone_as != OTHER_DIR && gone_as != OTHER_FILE) {
                snprintf(p, sizeof(p), "%.60s/f", dir);
                if (card_has(p))
                    card_remove(p);
                card_remove(dir);
                if (gone_as == GONE)
                    continue;
            } else {
                snprintf(p, sizeof(p), "/away%u", k);
                CHECK_EQ(fs_rename(&FS_SYSTEM, dir, p, 0), FS_OK);
            }
            bool as_dir = gone_as == OTHER_DIR || gone_as == REMADE_DIR;
            CHECK(card_put_at(dir, as_dir, "other", 5, T_OTHER));
            CHECK_EQ(fs_set_owner(&FS_ROOT, dir, gone_uid, gone_uid), FS_OK);
            CHECK_EQ(fs_set_mode(&FS_ROOT, dir, OTHER_MODE), FS_OK);
        }
        gone_when = NULL;
        gone_mkdirs = 0;
    }
}

// And the rest. true: the run is to be stopped here (far_stop).
static bool others_then(void) {
    if (dirs_move_after && steps == dirs_move_after) {
        dirs_move_after = 0;
        CHECK_EQ(fs_rename(&FS_ROOT, "/u/in", "/u/old", 0), FS_OK);
        CHECK_EQ(fs_rename(&FS_ROOT, "/u/stash", "/u/in", 0), FS_OK);
    }
    if (steps == appears_at)
        CHECK_EQ(fs_mem_put(appears_path ? appears_path : "/out/d/f", "theirs\n", 7), FS_OK);
    if (vanish_file && card_has(vanish_file)) {
        card_remove(vanish_file);
        card_remove(vanish_dir);
        vanish_file = NULL;
    }
    fs_stat_t far_st;
    if (far_path[0] && !far_swapped && fs_stat(&FS_SYSTEM, far_path, &far_st) == FS_OK) {
        far_seen++;
        far_open_to_others += (far_st.mode & 07777) != 0600;
        // While the run writes it, it can't be taken away (FS_BUSY).
        fs_err_t gone = !far_swap ? FS_BUSY :
                        far_aside ? fs_rename(&FS_SYSTEM, far_path, far_aside, 0) :
                        far_swap_from ? fs_rename(&FS_SYSTEM, far_swap_from, far_path,
                                                  FS_RENAME_REPLACE) :
                        fs_remove(&FS_SYSTEM, far_path);
        if (gone == FS_OK) {
            far_swapped = true;
            if (far_aside && far_swap_from)
                CHECK_EQ(fs_rename(&FS_SYSTEM, far_swap_from, far_path, 0), FS_OK);
            if (far_swap[0] && !far_swap_from)
                CHECK_EQ(fs_mem_put(far_path, far_swap, strlen(far_swap)), FS_OK);
            if (far_stop)
                return true;
        }
    }
    return false;
}

static bool stop_here(void) {
    return (cancel_after && steps == cancel_after) || (cancel_at && card_has(cancel_at));
}

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    steps = 0;
    step_lookups = 0;
    feeds = 0;
    files_most = 0;
    files_sram_most = 0;
    said_at = 0;
    while (true) {
        others_first();
        if (stop_here()) {
            unsigned times = fs_mem_calls(FS_MEM_SET_TIMES), modes = fs_mem_calls(FS_MEM_SET_MODE);
            unsigned stats = fs_mem_calls(FS_MEM_STAT), before = lookups_now();
            CHECK(!step(sh, arg, true));
            stop_times = fs_mem_calls(FS_MEM_SET_TIMES) - times;
            stop_modes = fs_mem_calls(FS_MEM_SET_MODE) - modes;
            // Each of the two sets asks for the owner first (a stat): the rest are looks.
            stop_looks = fs_mem_calls(FS_MEM_STAT) - stats - stop_times - stop_modes;
            stop_lookups = lookups_now() - before;
            return;
        }
        steps++;
        if (others_then()) {
            CHECK(!step(sh, arg, true));
            return;
        }
        if (heap_more_at && steps == heap_more_at)
            heap_free_now = heap_more;
        if (!said_at && out && strstr(out, "too many names"))
            said_at = steps;
        if (heap_tag_used(HEAP_FILES) > files_most)
            files_most = heap_tag_used(HEAP_FILES);
        if (heap_tag_used_in(HEAP_FILES, HEAP_POOL_SRAM) > files_sram_most)
            files_sram_most = heap_tag_used_in(HEAP_FILES, HEAP_POOL_SRAM);
        unsigned before = lookups_now();
        bool more = step(sh, arg, false);
        if (lookups_now() - before > step_lookups)
            step_lookups = lookups_now() - before;
        if (!more)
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

#ifdef SOS_TAR_PROGRAM                  // a program leaves no line in the log
#define NO_LOG true
#define LOGGED(n) 0
#else
#define NO_LOG false
#define LOGGED(n) (n)
#endif

static void out_clear(void) {
    out_len = 0;
    if (out)
        out[0] = '\0';
}

#ifdef SOS_TAR_PROGRAM
// Before a call of the program: here a "step" is a call, and a stop ends the program as a Ctrl-C does.
static bool stop_first;             // at the first one
static int at_call;                 // before this one, once:
static void (*at_call_do)(void);    // NULL: nothing
static void (*each_call_do)(void);  // before each, NULL: nothing

static int writes, last_read;        // how many writes; the call that was the last read

static bool before_call(int number, const char *path) {
    if (number == SOS_CALL_READ)
        last_read = steps;
    if (number == SOS_CALL_WRITE)
        writes++;
    (void)path;
    others_first();
    if (stop_here() || stop_first)
        return true;
    if (each_call_do)
        each_call_do();
    if (at_call_do && steps == at_call) {
        void (*it)(void) = at_call_do;
        at_call_do = NULL;
        it();
    }
    steps++;
    return others_then();
}
#endif

// Run a line: split at spaces (the names here have none), then tar_commands' handler.
static void run(const char *line) {
    char buf[1024];
    char *argv[16];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 15; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_clear();
    CHECK(!strcmp(argv[0], tar_commands[0].name));
#ifdef SOS_TAR_PROGRAM                  // the program in the command's place (tests/tar_program.h)
    steps = 0;
    tar_program_before = before_call;
    int status = tar_program_run(SOS_TAR_PROGRAM, &sh, argc, argv);
    if (status > 0 && !tar_program_cut) // native/run_host.c, report()
        shell_job_failed_whole(&sh);
    else if (status)
        shell_job_failed(&sh);
#else
    tar_commands[0].runv(&sh, argc, argv);
#endif
}

// `rm` on what a run unpacked: the line's words to rm.c's handler.
static void rm_line(const char *line) {
    char buf[1024];
    char *argv[8];
    int argc = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *w = strtok(buf, " "); w && argc < 7; w = strtok(NULL, " "))
        argv[argc++] = w;
    argv[argc] = NULL;
    out_clear();
    CHECK(!strcmp(argv[0], rm_commands[0].name));
    rm_commands[0].runv(&sh, argc, argv);
}

// The random numbers start over from this (pico/rand.h), so that a test knows the name of the
// temporary a run makes in its target directory.
uint64_t rand_stub_restart;
#define FAR_SEED 0x7461722d66617221ull

// The path of the temporary that the next run of `cmd` makes in `target` for its first deep
// file, until the next call: the run draws two numbers for its key (extract_init()), then the
// name's. Call it just before the run.
static const char *far_next(const char *cmd, const char *target) {
    static char path[300];
    rand_stub_restart = FAR_SEED;
    get_rand_64();
    get_rand_64();
    uint32_t r = (uint32_t)get_rand_64();
    rand_stub_restart = FAR_SEED;
    snprintf(path, sizeof(path), "%s/%s-%08x.part", strcmp(target, "/") ? target : "", cmd,
             (unsigned)r);
    return path;
}

static void setup(void) {
    far_path[0] = '\0';
    far_seen = far_open_to_others = 0;
    far_swap = far_swap_from = far_aside = NULL;
    far_swapped = far_stop = false;
    fs_mem_reset();
    fs_mem_set_capacity(CARD_ROOM);
    fs_mem_set_time(T_NOW);
    fs_init(&fs_mem_backend);
    heap_free_now = 300 * 1024;
    heap_counts = false;
    write_space = 4096;
    paced = false;
    cancel_after = 0;
    cancel_at = NULL;
    gone_when = gone_dir[0] = gone_dir[1] = NULL;
    gone_mkdirs = 0;
    gone_as = GONE;
    gone_uid = OTHER_UID;
    stop_times = stop_modes = stop_looks = stop_lookups = 0;
    swap_after = 0;
    swapped = false;
    tick = 1000;
    term_cols = -1;
    log_lines = 0;
    log_first[0] = log_last[0] = '\0';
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
    CHECK_EQ(dirs_open(), 0);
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

// The fixtures' date (make-archive-fixtures.sh): 2026-03-04 05:06:07 UTC.
#define T_FIXTURES 1772600767

// The tree of make-archive-fixtures.sh under `base` ("" or "/out"), and its dates.
static void check_tree(const char *base, bool with_long) {
    char p[400];
    size_t n;
    uint8_t *text = fixture("text.txt", &n);
    snprintf(p, sizeof(p), "%s/dir/lines.txt", base);
    CHECK(card_holds(p, text, 10000));
    CHECK_EQ(card_mtime(p), T_FIXTURES);
    uint8_t *rnd = fixture("random.bin", &n);
    snprintf(p, sizeof(p), "%s/dir/random.bin", base);
    CHECK(card_holds(p, rnd, 3000));
    snprintf(p, sizeof(p), "%s/dir/sub/empty", base);
    CHECK(card_holds(p, "", 0));
    snprintf(p, sizeof(p), "%s/dir/sub", base);
    CHECK(card_dir(p));
    CHECK_EQ(card_mtime(p), T_FIXTURES);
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
        CHECK_NOT("can't be read");         // every date here is one the parser reads
        check_tree("/out", cases[k].with_long);
        CHECK(card_has(a));               // the archive is kept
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
        CHECK_EQ(unlinks_after_swap(), 0);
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
    fs_stat_t st;
    CHECK(!card_exact("/out/dir/random.bin", &st));
    CHECK(card_exact("/out/dir/lines.txt", &st));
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
    CHECK(!card_has("/ignored.txt"));
    CHECK(card_dir("/g"));
    run("tar xf o.tar");                    // 1901: the card can't hold it; extraction time kept
    CHECK_EQ(card_mtime("/old.txt"), T_NOW);
    check_released();
}

// Is `text` in the output exactly once?
static bool said_once(const char *text) {
    const char *at = out ? strstr(out, text) : NULL;
    return at && !strstr(at + strlen(text), text);
}

// Entries whose date field can't be read (#1330): extracted with the time of extraction on
// the card, not the parser's 0 (1970), and said once an archive. A date of 0 that the header
// does give is a date, and kept.
TEST(xf_an_unreadable_date_gets_the_extraction_time) {
    static const char said[] =
        "tar: an entry's date can't be read: such entries get the time of extraction\n";
    setup();
    card_put("/n.tar", "tar/nodate.tar");
    run("tar xf n.tar");
    CHECK(said_once(said));                 // for four entries
    CHECK_HAS("4 files, 2 directories, 0 skipped: ");
    CHECK(card_text("/nd/junk.txt", "junk\n"));
    CHECK_EQ(card_mtime("/nd/junk.txt"), T_NOW);
    CHECK_EQ(card_mtime("/nd/big.txt"), T_NOW);
    CHECK_EQ(card_mtime("/nd/kept.txt"), T_FIXTURES);
    CHECK_EQ(card_mtime("/nd"), T_NOW);
    CHECK_EQ(card_mtime("/twice"), T_NOW);       // dated, then not: the later entry decides
    fs_stat_t st;
    CHECK(card_exact("/nd/zero.txt", &st));
    CHECK_EQ(st.mtime.sec, 0);
    // With v the message is still said once; tf shows which entries they are, and says nothing.
    run("tar xvf n.tar -C /nd");
    CHECK(said_once(said));
    // Either kind alone says it: a file whose directory is only made on the way (the fixture's
    // nd/junk.txt and its data, then the end's zero blocks), and a directory (its nd/).
    size_t n;
    const uint8_t *arc = fixture("tar/nodate.tar", &n);
    static uint8_t one[4 * 512];
    CHECK(n >= 3 * 512);
    memcpy(one, arc + 512, 2 * 512);
    CHECK(card_add("/file.tar", false, one, sizeof(one)));
    memset(one, 0, sizeof(one));
    memcpy(one, arc, 512);
    CHECK(card_add("/dir.tar", false, one, 3 * 512));
    CHECK(card_add("/f", true, "", 0) && card_add("/d", true, "", 0));
    run("tar xf file.tar -C /f");
    CHECK(said_once(said));
    CHECK_EQ(card_mtime("/f/nd/junk.txt"), T_NOW);
    run("tar xf dir.tar -C /d");
    CHECK(said_once(said));
    CHECK(card_dir("/d/nd"));
    run("tar tf n.tar");
    CHECK_NOT("can't be read");
    CHECK_HAS("d            0  (date unreadable)        nd/\n");
    CHECK_HAS("-            5  (date unreadable)        nd/junk.txt\n");
    CHECK_HAS("-            4  (date unreadable)        nd/big.txt\n");
    CHECK_HAS("-            5  2026-03-04 05:06 UTC     nd/kept.txt\n");
    CHECK_HAS("-            5  1970-01-01 00:00 UTC     nd/zero.txt\n");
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
              "(link skipped (SOS makes no links))\n");
    CHECK_HAS("h            0  2026-03-04 05:06 UTC     dir/lines.txt -> dir/hard  (link skipped");
    tzshow_source(tokyo);                   // the saved zone, named (#672)
    setenv("TZ", tokyo(), 1);              // a program's
    run("tar tf u.tar");
    CHECK_HAS("d            0  2026-03-04 14:06 JST     dir/\n");
    unsetenv("TZ");
    tzshow_source(NULL);
    run("tar tf e.tar");
    CHECK_HAS("  ../evil.txt  (unsafe path)\n");
    CHECK_HAS("  /abs.txt\n");
    CHECK_HAS("  ctl?.txt\n");              // extracted by its bytes, shown safely
    CHECK_HAS("  cdev  (character device skipped)\n");
    CHECK_HAS("  bdev  (block device skipped)\n");
    CHECK_HAS("/../../long-up.txt  (unsafe path)\n");
    CHECK(!card_has("/abs.txt"));       // tf creates nothing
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
    CHECK_NOT("not a valid name");          // a name is its bytes: ':' and controls are the name's,
    CHECK(card_has("/t/bad:name.txt"));
    CHECK_NOT("trail.");                    // a trailing dot too,
    CHECK_NOT("slash.txt");                 // and '\' a byte of it ("back\..\slash.txt": one name)
    CHECK_HAS("tar: hl: link skipped (SOS makes no links)\n");
    CHECK_HAS("tar: sl: link skipped (SOS makes no links)\n");
    CHECK_HAS("tar: cdev: character device skipped\n");
    CHECK_HAS("tar: bdev: block device skipped\n");
    CHECK_HAS("tar: fifo: FIFO skipped\n");
    CHECK_HAS("/../../long-up.txt: unsafe path\n");
    CHECK_NOT("README.TXT");
    CHECK_HAS("11 files, 3 directories, 8 skipped: ");    // same.txt twice
    CHECK(card_text("/t/README.TXT", "second\n"));
    CHECK(card_text("/t/abs.txt", "abs\n"));
    CHECK(card_text("/t/ok/x/y.txt", "y\n"));
    CHECK(card_text("/t/Readme.txt", "first\n"));
    CHECK(card_text("/t/same.txt", "two\n"));          // the later one wins
    CHECK(card_has("/t/trail.") && !card_has("/t/trail"));
    CHECK(card_has("/t/back\\..\\slash.txt") && !card_has("/t/slash.txt"));
    CHECK(card_text("/t/certs/evil.pem", "not a certificate\n"));   // only /certs was ever special
    CHECK(!card_has("/evil.txt") && !card_has("/up.txt") && !card_has("/t/hl"));
    CHECK(!card_has("/t/sl") && !card_has("/t/cdev") && !card_has("/long-up.txt"));
    CHECK(!card_has("/t/a"));                       // nothing made for a refused name
    CHECK(!card_has_part());
    // Only once: "removing leading /".
    const char *first = strstr(out, "removing leading /");
    CHECK(first && !strstr(first + 1, "removing leading /"));
    check_released();

    setup();                                // extracted into /sys over SSH: /sys is protected
    card_put("/e.tar", "tar/evil.tar");
    card_add("/sys", true, "", 0);
    sh.io = &io_ssh;
    sh.login_uid = 1000;
    run("tar xf e.tar -C /sys");
    CHECK_HAS("tar: certs/evil.pem: permission denied\n");
    CHECK(!card_has("/sys/certs"));
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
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
    CHECK(!card_has("/big-pax.txt"));
    check_released();
}

// A header block of a ustar entry at `p`.
static void raw_header(uint8_t *p, const char *name, char type, unsigned size) {
    memset(p, 0, 512);
    memcpy(p, name, strlen(name));
    snprintf((char *)p + 100, 8, "%07o", 0644u);
    snprintf((char *)p + 124, 12, "%011o", size);
    snprintf((char *)p + 136, 12, "%011o", 1u);
    p[156] = (uint8_t)type;
    memcpy(p + 257, "ustar\0" "00", 8);
    memset(p + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; i++)
        sum += p[i];
    snprintf((char *)p + 148, 8, "%06o", sum);
}

// The line's result: an entry that should be there and isn't fails it, and the rest is extracted;
// what the archive or the user chose to leave out doesn't.
TEST(xf_fails_when_an_entry_is_missing_afterwards) {
    setup();
    // As bsdtar stores a file with holes, then a plain file.
    static uint8_t a[512 * 8];
    static const char recs[] = "22 GNU.sparse.major=1\n28 GNU.sparse.name=disk.img\n";
    memset(a, 0, sizeof(a));
    raw_header(a, "PaxHeader/disk.img", 'x', sizeof(recs) - 1);
    memcpy(a + 512, recs, sizeof(recs) - 1);
    raw_header(a + 1024, "GNUSparseFile.0/disk.img", '0', 3);
    memcpy(a + 1536, "map", 3);
    raw_header(a + 2048, "ok.txt", '0', 3);
    memcpy(a + 2560, "ok\n", 3);
    card_add("/s.tar", false, a, sizeof(a));
    failed_calls = 0;
    run("tar xf s.tar");
    CHECK_HAS("tar: disk.img: sparse file (not supported)\n");
    CHECK_HAS("1 files, 0 directories, 1 skipped");
    CHECK_EQ(failed_calls, 1);
    CHECK(card_text("/ok.txt", "ok\n"));
    CHECK(!card_has("/disk.img") && !card_has("/GNUSparseFile.0"));

    // An existing file with -k fails the line; a link and a label are left out by choice.
    memset(a, 0, sizeof(a));
    raw_header(a, "ok.txt", '0', 3);
    memcpy(a + 512, "no\n", 3);
    raw_header(a + 1024, "l", '2', 0);
    raw_header(a + 1536, "label", 'V', 0);
    card_add("/b.tar", false, a, 512 * 6);
    failed_calls = 0;
    run("tar xkf b.tar");
    CHECK_HAS("tar: ok.txt: exists, kept (-k)\n");
    CHECK_HAS("3 skipped");
    CHECK_EQ(failed_calls, 1);
    CHECK(card_text("/ok.txt", "ok\n"));
    card_remove("/ok.txt");
    card_add("/ok.txt", false, "ok\n", 3);
    card_add("/e.tar", false, a + 1024, 512 * 4);
    failed_calls = 0;
    run("tar xf e.tar");
    CHECK_HAS("2 skipped");
    CHECK_EQ(failed_calls, 0);

    // A file where a directory goes, and a type that isn't read: the line fails.
    memset(a, 0, sizeof(a));
    raw_header(a, "ok.txt/", '5', 0);
    card_add("/c.tar", false, a, 512 * 3);
    failed_calls = 0;
    run("tar xkf c.tar");
    CHECK_HAS("exists, kept (-k)");
    CHECK_EQ(failed_calls, 0);
    memset(a, 0, sizeof(a));
    raw_header(a, "s", 'S', 0);
    card_add("/d.tar", false, a, 512 * 3);
    failed_calls = 0;
    run("tar xf d.tar");
    CHECK_HAS("tar: s: type 'S' skipped\n");
    CHECK_EQ(failed_calls, 1);
    check_released();
}

TEST(cf_fails_when_an_entry_is_missing_from_the_archive) {
    setup();
    card_add("/d", true, "", 0);
    card_add("/d/a", false, "aaaa", 4);
    failed_calls = 0;
    run("tar cf g.tar d/a nope");
    CHECK_HAS("tar: nope: no such file or directory\n");
    CHECK_HAS("g.tar: 1 files, 0 directories, 1 skipped");
    CHECK_EQ(failed_calls, 1);
    size_t len;
    CHECK(card_data("/g.tar", &len) && len);
    failed_calls = 0;
    fs_mem_fail(FS_MEM_READDIR, 1, FS_IO);
    run("tar cf g.tar -f d/a d");
    fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
    CHECK_HAS("1 skipped");
    CHECK(failed_calls > 0);
    // The archive itself is left out, and that is no failure.
    failed_calls = 0;
    run("tar cf d/self.tar d");
    CHECK_HAS("the archive itself, skipped");
    CHECK_EQ(failed_calls, 0);
    check_released();
}

TEST(existing_files_are_replaced_unless_k) {
    setup();
    card_put("/u.tar", "tar/ustar.tar");
    card_add("/dir", true, "", 0);
    card_add("/dir/lines.txt", false, "old", 3);
    card_add("/dir/random.bin", true, "", 0);           // a directory where a file goes
    run("tar xkf u.tar");
    CHECK_HAS("tar: dir/lines.txt: exists, kept (-k)\n");
    CHECK_HAS("tar: dir/random.bin: is a directory\n");
    CHECK_HAS("2 files, 2 directories, 2 skipped: ");
    CHECK(card_text("/dir/lines.txt", "old"));
    failed_calls = 0;
    run("tar xf u.tar");                                 // the empty directory gives way too
    CHECK_HAS("4 files, 0 directories, 0 skipped: ");
    CHECK_EQ(failed_calls, 0);
    size_t n;
    uint8_t *text = fixture("text.txt", &n);
    CHECK(card_holds("/dir/lines.txt", text, 10000));
    CHECK(!card_has("/dir/lines.txt.old") && !card_dir("/dir/random.bin"));
    run("tar xf u.tar -f");                              // -f is taken, and changes nothing
    CHECK_HAS("4 files, 0 directories, 0 skipped: ");
    // A file where a directory goes: kept with -k, and what is under it can't go in.
    setup();
    card_put("/u.tar", "tar/ustar.tar");
    card_add("/dir", false, "file", 4);
    run("tar xkf u.tar");
    CHECK_HAS("tar: dir/: exists, kept (-k)\n");
    CHECK_HAS("tar: dir/lines.txt: a file is in the way of its directory\n");
    CHECK_HAS("0 files, 0 directories, 7 skipped: ");
    CHECK(card_text("/dir", "file"));
    failed_calls = 0;
    run("tar xf u.tar");                                 // the directory's entry takes its place
    CHECK_HAS("4 files, 3 directories, 0 skipped: ");
    CHECK_EQ(failed_calls, 0);
    CHECK(card_dir("/dir"));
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
    CHECK(!card_has("/dir/lines.txt"));             // cut in its data: not installed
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
    fs_mem_set_capacity(card_used() + 5000);
    run("tar xf u.tar");
    CHECK_HAS("stopped: card full\n");
    CHECK(!card_has_part());
    check_released();
}

TEST(no_size_limit_on_the_card) {
    // A header for a 5 GB file (base-256 size), and no data: the card holds it, so nothing refuses
    // it for its size; the archive just ends early.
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
        CHECK_NOT("one archive");
    }
    static const char *const two[] = {"tar xf u.tar v.tar", "tar tf u.tar v.tar", "tar xf u.tar -C / v.tar"};
    for (size_t i = 0; i < sizeof(two) / sizeof(two[0]); i++) {
        run(two[i]);
        CHECK_HAS("tar: v.tar: one archive at a time, and no names of entries after it\n");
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
    // The archive one directory up, as `tar xf ../man.tgz` run in /tmp: found there, extracted
    // here.
    card_add("/sub/in", true, "", 0);
    strcpy(sh.cwd, "/sub/in");
    run("tar xf ../x.tar");
    CHECK(card_text("/sub/in/b256.txt", "base-256 size\n"));
    CHECK(card_has("/sub/x.tar"));
    check_released();
}

// --- creating ------------------------------------------------------------------------------------

#define C_T0   1772600766       // 2026-03-04 05:06:06 UTC

// A file or directory dated C_T0.
static bool card_mk(const char *path, bool dir, const void *data, size_t len) {
    return card_put_at(path, dir, data, len, C_T0);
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
typedef struct {
    size_t from_len;
    const char *to;
    bool ok;
} same_t;

static bool same_entry(const char *path, const fs_stat_t *st, void *arg) {
    same_t *s = arg;
    char p[CARD_PATH];
    snprintf(p, sizeof(p), "%s%s", s->to, path + s->from_len);
    fs_stat_t to;
    s->ok = card_exact(p, &to) && to.kind == st->kind && to.size == st->size &&
            fs_time_same(to.mtime, st->mtime);
    if (s->ok && st->kind == FS_KIND_FILE && st->size) {
        uint8_t *a = malloc(st->size), *b = malloc(st->size);
        size_t na = 0, nb = 0;
        s->ok = fs_mem_get(path, a, st->size, &na) == FS_OK &&
                fs_mem_get(p, b, st->size, &nb) == FS_OK && na == nb && !memcmp(a, b, na);
        free(a);
        free(b);
    }
    if (!s->ok)
        fprintf(stderr, "  %s: not the same as %s\n", p, path);
    return s->ok;
}

// `to` the same as `from`: the top entry itself (its kind and date), then everything under it.
static bool same_tree(const char *from, const char *to) {
    same_t s = {strlen(from), to, true};
    fs_stat_t top;
    if (!card_exact(from, &top) || !same_entry(from, &top, &s))
        return false;
    card_walk(from, same_entry, &s);
    return s.ok;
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
TEST(cf_leaves_another_file_in_the_temporarys_place) {
    static uint8_t data[64 << 10];
    for (int stop = 0; stop < 2; stop++) {
        setup();
        card_add("/u", true, "", 0);
        card_add("/u/in", true, "", 0);
        card_add("/u/stash", true, "", 0);
        card_add("/u/big", false, data, sizeof(data));
        card_add("/u/stash/a.tar.part", false, "theirs", 6);
        dirs_move_after = 2;
        cancel_after = stop ? 3 : 0;
        tick = 20000;                               // a piece of work a step
        run("tar cf /u/in/a.tar -C /u big");
        dirs_move_after = cancel_after = 0;
        tick = 1000;
        CHECK_HAS("tar: /u/in/a.tar.part is left: another file is in");
        CHECK(card_text("/u/in/a.tar.part", "theirs") && !card_has("/u/in/a.tar"));
        check_released();
    }
}

TEST(cf_never_overwrites_a_part) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    card_add("/a.tar.part", false, "mine", 4);
    run("tar cf a.tar t");
    CHECK_HAS("tar: a.tar.part: exists (move or remove it)\n");
    CHECK(card_text("/a.tar.part", "mine"));
    fs_stat_t st;
    CHECK(!card_exact("/a.tar", &st));
    check_released();
}

// With -f the new archive takes the old one's place by one rename. An old one that someone has
// open stays, and the new one is kept in its .part, which is said.
TEST(cf_f_replaces_an_archive_and_keeps_the_new_one_while_the_old_is_open) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    card_mk("/a.tar", false, "old", 3);
    fs_file_t reader;
    CHECK_EQ(fs_open(&reader, &FS_ROOT, "/a.tar", FS_O_READ), FS_OK);
    run("tar cf a.tar t -f");
    CHECK_HAS("tar: /a.tar: in use by another command\ntar: the archive is in /a.tar.part\n");
    CHECK_HAS("tar: a.tar: not replaced\n");
    CHECK(card_text("/a.tar", "old"));
    size_t len = 0;
    CHECK(card_data("/a.tar.part", &len) && len >= 10240);
    CHECK_EQ(fs_close(&reader), FS_OK);
    check_released();
    card_remove("/a.tar.part");
    run("tar cf a.tar t -f");
    CHECK_HAS("a.tar: 6 files, ");
    CHECK(card_data("/a.tar", &len) && len >= 10240);
    CHECK(!card_has_part());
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
        CHECK_EQ(unlinks_after_swap(), 0);
        CHECK(card_has_part());             // left on the old card's name: not deleted
        CHECK(!card_has("/a.tar"));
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
#ifndef SOS_TAR_PROGRAM                 // its memory is its own
    // Not enough memory for gzip's encoder, enough for plain.
    heap_free_now = 100 * 1024;
    run("tar czf b.tgz t");
    CHECK_HAS("tar: not enough memory: needs ");
    run("tar cf b.tar t");
    CHECK_HAS("b.tar: 6 files");
    check_released();
#endif
}

// Writes that begin where the file's size isn't whole 4 KB pieces: none, if every write but a
// file's last is a whole piece.
static unsigned ragged_writes;
static void whole_pieces(fs_mem_op_t op, fs_id_t id, uint64_t size) {
    (void)id;
    if (op == FS_MEM_WRITE && size % 4096)
        ragged_writes++;
}

// An archive is written in whole 4 KB pieces and what is left at its end, and so is each file
// taken out of one, from a file and from a pipe, gzipped and plain: as many writes as the
// sizes need, each beginning at a multiple of 4 KB.
TEST(archives_and_their_files_are_written_in_whole_pieces) {
    static const struct {
        const char *name;
        size_t size;
    } files[] = {
        {"/w/a.bin", 40000}, {"/w/b4096", 4096}, {"/w/c.txt", 4}, {"/w/d5000", 5000},
        {"/w/e8192", 8192}, {"/w/empty", 0}, {"/w/f.bin", 30001}, {"/w/g100", 100},
        {"/w/h4097", 4097}, {"/w/i600", 600},
    };
    static uint8_t data[40000];
    for (int gz = 1; gz >= 0; gz--) {
        setup();
        card_mk("/w", true, "", 0);
        unsigned pieces = 0;
        for (size_t k = 0; k < sizeof(files) / sizeof(files[0]); k++) {
            for (size_t i = 0; i < files[k].size; i++)  // compresses a little, and not evenly
                data[i] = (uint8_t)(i % 97 < 40 ? 'a' + k : i * 7 + i / 251 + (i >> 11) * (i % 13) + k);
            CHECK(card_mk(files[k].name, false, data, files[k].size));
            pieces += (unsigned)((files[k].size + 4095) / 4096);
        }
        ragged_writes = 0;
        fs_mem_watch(whole_pieces);
        unsigned before = fs_mem_calls(FS_MEM_WRITE);
        run(gz ? "tar czf /a w" : "tar cf /a w");
        CHECK_HAS("a: 10 files, 1 directories, ");
        size_t len;
        const uint8_t *a = card_data("/a", &len);
        CHECK(a && len > 3 * 4096);
        CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, (len + 4095) / 4096);
        CHECK_EQ(ragged_writes, 0);

        card_mk("/out", true, "", 0);
        before = fs_mem_calls(FS_MEM_WRITE);
        run("tar xf a -C /out");
        CHECK_HAS("10 files, 1 directories, 0 skipped: ");
        CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, pieces);
        CHECK_EQ(ragged_writes, 0);
        CHECK(same_tree("/w", "/out/w"));
        check_released();

        // From a pipe, 700 bytes a read with nothing between them.
        a = card_data("/a", &len);
        memcpy(in_data, a, len);
        in_len = len;
        in_pos = 0;
        in_piped = true;
        in_fails = in_gap = false;
        card_mk("/out2", true, "", 0);
        before = fs_mem_calls(FS_MEM_WRITE);
        run("tar x -C /out2");
        in_piped = false;
        fs_mem_watch(NULL);
        CHECK_HAS("10 files, 1 directories, 0 skipped: ");
        CHECK_EQ(fs_mem_calls(FS_MEM_WRITE) - before, pieces);
        CHECK_EQ(ragged_writes, 0);
        CHECK(same_tree("/w", "/out2/w"));
        check_released();
    }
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
    // The whole card from the root (with ext4's lost+found, a directory more).
    strcpy(sh.cwd, "/");
    run("tar cf /t/emptydir/all.tar /");
    CHECK_HAS("tar: t/emptydir/all.tar.part: the archive itself, skipped\n");
    CHECK_HAS(card_has("/lost+found") ? "/t/emptydir/all.tar: 10 files, 17 directories, "
                                      : "/t/emptydir/all.tar: 10 files, 16 directories, ");
    check_released();
}

TEST(cf_skips) {
    setup();
    static tt_entry_t e[32];
    size_t n = c_tree(e);
    // Being written: open for writing (a file of date 0 is not: it goes in); the archive itself
    // (an old one replaced with -f, and the .part); a directory that can't be read on.
    card_add("/t/new.log", false, "growing", 7);
    card_mk("/t/open.log", false, "open", 4);
    fs_file_t open_log;                     // open to write: the layer refuses a reader (FS_BUSY)
    CHECK_EQ(fs_open(&open_log, &FS_SYSTEM, "/t/open.log", FS_O_WRITE), FS_OK);
    card_mk("/t/self.tar", false, "old", 3);
    run("tar cf t/self.tar t");
    CHECK_HAS("tar: t/self.tar: already exists (-f replaces it)\n");
    run("tar cf t/self.tar t -f");
    // new.log's date of 0 is 1970-01-01, a date: archived, not skipped.
    e[n++] = (tt_entry_t){"t/new.log", false, (const uint8_t *)"growing", 7, 0};
    CHECK(!strstr(out, "t/new.log: being written"));
    CHECK_HAS("tar: t/open.log: being written, skipped\n");
    CHECK_HAS("tar: t/self.tar: the archive itself, skipped\n");
    CHECK_HAS("tar: t/self.tar.part: the archive itself, skipped\n");
    CHECK_HAS("self.tar: 7 files, ");
    CHECK_HAS(", 3 skipped: ");
    size_t len;
    const uint8_t *a = card_data("/t/self.tar", &len);
    CHECK(len > 3);
    CHECK(tt_check("tar", a, len, e, n));
    CHECK(!card_has_part());
    check_released();
    // A directory read error: said, the rest archived. Which read is the 5th depends on the
    // order a card lists in, the one thing here that differs between the two cards.
    // The card in memory lists in the order entries were made: the read that reaches rnd.bin
    // fails, after /t's a.txt, empty and emptydir and emptydir's end (the walk goes into a
    // directory as it meets it), so t's own read fails.
    // ext4 lists in hash order (the directory's own: the user's choice, 2026-12-15), and the 5th
    // read is inside t/emptydir: that directory's read fails, said the same way, and the rest of
    // t is archived around it.
    fs_mem_fail(FS_MEM_READDIR, 5, FS_IO);
    run("tar cf x.tar t");
    fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
#ifdef SOS_EXT4_TWIN_TEST
    CHECK_HAS("tar: t/emptydir: the card failed a read or write (sd shows the counts)\n");
    CHECK_HAS("x.tar: 8 files, 16 directories, 2 skipped: ");   // new.log archived
    CHECK_HAS("), 61440 bytes made\n");
#else
    CHECK_HAS("tar: t: the card failed a read or write (sd shows the counts)\n");
    CHECK_HAS("x.tar: 2 files, 2 directories, 1 skipped: ");
    CHECK_HAS("), 10240 bytes made\n");
#endif
    check_released();
    // Nothing to archive: nothing made.
    run("tar cf y.tar nope t/open.log");
    CHECK_HAS("tar: nothing to archive; y.tar not made\n");
    CHECK(!card_has("/y.tar") && !card_has_part());
    check_released();
    CHECK_EQ(fs_close(&open_log), FS_OK);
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
    CHECK_EQ(dirs_open(), 0);
    CHECK_EQ(dirs_open_max(), DIRS_AT_MOST);  // the handle records are shared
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
    // An entry whose path on the card is past the 511 bytes its calls take (#1427; it got there
    // when a directory above it was renamed): skipped by the name it would have, never cut, and
    // the rest is archived. Its stored name would be 511 bytes, one more than `tar xf` restores
    // into the root (#557).
    setup();
    static longtree_t t;
    longtree_long(&t, true);
    run("tar cf b.tar t");
    static char want[900];
    snprintf(want, sizeof(want), "tar: %s: name too long, skipped\n", t.over + 1);
    CHECK_HAS(want);
    CHECK_HAS("b.tar: 2 files, 4 directories, 1 skipped: ");
    // From a directory further down its stored name would be short enough (509 bytes): it is
    // the path on the card that no call takes.
    static char line[700];
    snprintf(line, sizeof(line), "tar cf /c.tar -C /t %.300s", t.a + 3);
    CHECK(strlen(line) < 256);
    run(line);
    CHECK_EQ(strlen(t.over + 3), 509);
    snprintf(want, sizeof(want), "tar: %s: name too long, skipped\n", t.over + 3);
    CHECK_HAS(want);
    CHECK_HAS("/c.tar: 1 files, 3 directories, 1 skipped: ");
    check_released();
}

// How many entries `dir` holds, the card's own lost+found aside.
static int card_count(const char *dir) {
    fs_dir_t d;
    fs_stat_t st;
    int n = 0;
    if (fs_opendir(&d, &FS_SYSTEM, dir) != FS_OK)
        return -1;
    while (fs_readdir(&d, &st) == FS_OK && st.name[0])
        n += strcmp(st.name, "lost+found") != 0;
    fs_closedir(&d);
    return n;
}

// #557 (F067), #1427: what tar cf stores, tar xf restores. A tree whose deepest file and
// directory are at 511 bytes, the longest path the card takes (stored names of 510 bytes, in pax
// records), goes through cf, is read by GNU tar and bsdtar, and comes back through xf the same.
TEST(cf_names_xf_can_restore) {
    setup();
    static longtree_t t;
    longtree_long(&t, false);
    run("tar cf /r.tar t");
    CHECK_HAS("r.tar: 2 files, 4 directories, 0 skipped: ");
    size_t len = 0;
    const uint8_t *a = card_data("/r.tar", &len);
    CHECK(a != NULL);
    static const uint8_t ten[] = "0123456789";
    const tt_entry_t e[] = {{"t", true, NULL, 0, 0},
                            {"t/short", false, ten, LONGTREE_FILE, T_NOW},
                            {t.a + 1, true, NULL, 0, 0},
                            {t.b + 1, true, NULL, 0, 0},
                            {t.file + 1, false, ten, LONGTREE_FILE, T_NOW},
                            {t.empty + 1, true, NULL, 0, T_NOW}};
    CHECK_EQ(strlen(e[4].name), 510);
    CHECK(a && tt_check("tar", a, len, e, sizeof(e) / sizeof(e[0])));
    CHECK(a && tt_check("bsdtar", a, len, e, sizeof(e) / sizeof(e[0])));
    // Back, into the root, where the tree was: moved aside first, to a name as long.
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/t", "/u", 0), FS_OK);
    run("tar xf /r.tar");
    CHECK_HAS("2 files, 4 directories, 0 skipped: ");
    CHECK(same_tree("/u", "/t"));
    CHECK(!card_has_part());
    CHECK_EQ(card_count("/"), 3);                       // the archive and the two trees
    check_released();
}

// A name of 254 bytes at the root (the longest PATH_LEN holds): "<name>.part" would be 259
// bytes, past any name a card keeps, so the temporary's name is cut (files/partname.h). Under -f
// the file there is replaced in one step, with no name of its own in between.
TEST(a_254_byte_names_temporary_is_cut) {
    setup();
    char name[300] = "/";
    memset(name + 1, 'n', 254);
    name[255] = '\0';
    card_mk(name, false, "long\n", 5);
    char line[600];
    snprintf(line, sizeof(line), "tar cf /a.tar %s", name);
    run(line);
    CHECK_HAS("0 skipped");
    card_remove(name);
    // Its temporary there already, someone's: skipped, both names whole on the line (#886: the
    // reason was cut at 256 bytes).
    char temp[300], old[300], want[700];
    CHECK(part_name(temp, sizeof(temp), name));
    CHECK(strlen(temp) < strlen(name));                 // cut: shorter than the name itself
    card_mk(temp, false, "", 0);
    run("tar xf /a.tar");
    snprintf(want, sizeof(want), "tar: %s: %s exists (move or remove it)\n", name + 1, temp + 1);
    CHECK_HAS(want);
    CHECK_HAS("1 skipped");
    CHECK(!card_has(name));
    card_remove(temp);
    failed_calls = 0;
    run("tar xf /a.tar");
    CHECK_HAS("1 files, 0 directories, 0 skipped");
    CHECK_EQ(failed_calls, 0);
    CHECK(card_text(name, "long\n"));
    CHECK_EQ(card_count("/"), 2);                       // the archive and the file: no temporary
    // Over the file that is there now, -f. Someone's file named as this one, cut, with ".old" is
    // neither in the way nor touched.
    card_mk(name, false, "older and longer\n", 17);
    snprintf(old, sizeof(old), "%.249s.old", name);
    card_mk(old, false, "mine", 4);
    run("tar xf /a.tar -f");
    CHECK_HAS("1 files, 0 directories, 0 skipped");
    CHECK(card_text(name, "long\n"));
    CHECK(card_text(old, "mine"));
    CHECK_EQ(card_count("/"), 3);
    check_released();
}

// An archive whose directory leaves no byte for the temporary's name (#882): "/<249 d>/a" is
// 252 bytes, under PATH_LEN, but "<dir>/" is 251 and ".part" needs 5 more, past 253. tar cf
// refuses it up front as too long and writes nothing.
TEST(cf_refuses_an_archive_with_no_room_for_its_temporary) {
    setup();
    char dir[300] = "/";
    memset(dir + 1, 'd', 249);
    dir[250] = '\0';
    card_mk(dir, true, "", 0);
    card_mk("/src", true, "", 0);
    char line[600];
    snprintf(line, sizeof(line), "tar cf %s/a /src", dir);
    failed_calls = 0;
    run(line);
    CHECK_HAS("tar: path too long\n");
    CHECK_EQ(failed_calls, 1);
    CHECK_EQ(card_count(dir), 0);                       // nothing written in the directory
    check_released();
}

// Every write followed by a sync (files_sync_if_due(), once a second: the clock here jumps 2 s a
// clock call), so the close has nothing new to write: the file carries the archive's date all the
// same (#681), to the second.
TEST(xf_dates_a_file_synced_just_before_its_close) {
    setup();
    card_put("/g.tar", "tar/gnu.tar");
    tick = 2000000;
    unsigned syncs = fs_mem_calls(FS_MEM_SYNC);
    run("tar xf g.tar");
    tick = 1000;
    CHECK_HAS("5 files, 4 directories, 0 skipped: ");
    CHECK(fs_mem_calls(FS_MEM_SYNC) > syncs);
    check_tree("", true);
    static const char *const dated[] = {"/dir/lines.txt", "/dir/random.bin", "/dir/sub/empty",
                                        "/dir/sub", "/dir"};
    for (size_t i = 0; i < sizeof(dated) / sizeof(dated[0]); i++) {
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_SYSTEM, dated[i], &st), FS_OK);
        CHECK_EQ((long long)st.mtime.sec, 1772600767ll);    // 2026-03-04 05:06:07 UTC
    }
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

// A gzipped archive damaged inside a large file's data, where the decoder sees it (a stored
// block whose length doesn't match its complement), with decoded bytes of the file still held:
// the run stops with the decoder's words, waits for nothing, and the file isn't left behind.
TEST(xf_stops_at_a_decode_error_inside_a_file) {
    static uint8_t data[100000], gz[128 << 10];
    setup();
    card_mk("/w", true, "", 0);
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7 + i / 251);
    CHECK(card_mk("/w/a.bin", false, data, sizeof(data)));
    CHECK(card_mk("/w/b.txt", false, "after\n", 6));
    run("tar cf /p.tar w");
    size_t n;
    const uint8_t *tar = card_data("/p.tar", &n);
    size_t gn = tar ? gzip_stored(tar, n, gz, sizeof(gz)) : 0;
    CHECK(gn > n);
    // The stored blocks: a byte, the length and its complement, the data. The second one's
    // complement is spoiled; it begins inside a.bin's data, whichever file comes first.
    size_t at = 10 + 5 + ((size_t)gz[11] | (size_t)gz[12] << 8);
    CHECK(at > 4096 && at + 5 < sizeof(data));
    if (at + 5 < sizeof(data))
        gz[at + 3] ^= 0xff;
    card_remove("/p.tar");
    CHECK(card_add("/p.tgz", false, gz, gn));
    card_mk("/out", true, "", 0);
    run("tar xf p.tgz -C /out");
    CHECK_HAS("stopped: invalid stored block lengths");
    CHECK(!card_has("/out/w/a.bin"));       // (b.txt comes before or after it, as the card lists)
    CHECK(!card_has_part());
    check_released();
}

// A file whose last bytes have come is written and put in place without waiting for what
// follows it: here the pipe fails right behind its data (a gzip of stored blocks, so the cut
// is at a known place).
TEST(x_from_a_pipe_does_not_wait_past_a_files_end) {
    static uint8_t data[5000], gz[32 << 10];
    setup();
    card_mk("/w", true, "", 0);
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7 + i / 251);
    CHECK(card_mk("/w/a.bin", false, data, sizeof(data)));
    run("tar cf /p.tar w");
    size_t n;
    const uint8_t *tar = card_data("/p.tar", &n);
    size_t gn = tar ? gzip_stored(tar, n, gz, sizeof(gz)) : 0;
    CHECK(gn > n);
    // The gzip header, the stored block's five bytes, w/'s header, a.bin's header, its data.
    in_len = 10 + 5 + 512 + 512 + sizeof(data);
    memcpy(in_data, gz, in_len);
    in_pos = 0;
    in_piped = true;
    in_fails = true;
    in_gap = false;
    card_mk("/out", true, "", 0);
    run("tar x -C /out");
    in_piped = in_fails = false;
    CHECK_HAS("input failed");
    CHECK(card_holds("/out/w/a.bin", data, sizeof(data)));
    CHECK(!card_has_part());
    check_released();
}

// The same for a plain archive: the pipe fails right behind the file's data, before the
// padding to its 512 bytes.
TEST(x_plain_from_a_pipe_does_not_wait_past_a_files_end) {
    static uint8_t data[5000];
    setup();
    card_mk("/w", true, "", 0);
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7 + i / 251);
    CHECK(card_mk("/w/a.bin", false, data, sizeof(data)));
    run("tar cf /p.tar w");
    size_t n;
    const uint8_t *tar = card_data("/p.tar", &n);
    in_len = 512 + 512 + sizeof(data);      // w/'s header, a.bin's header, its data
    CHECK(tar && n > in_len);
    if (tar)
        memcpy(in_data, tar, in_len);
    in_pos = 0;
    in_piped = true;
    in_fails = true;
    in_gap = false;
    card_mk("/out", true, "", 0);
    run("tar x -C /out");
    in_piped = in_fails = false;
    CHECK_HAS("input failed");
    CHECK(card_holds("/out/w/a.bin", data, sizeof(data)));
    CHECK(!card_has_part());
    check_released();
}

// The last write of a plain archive, what was left after its whole pieces, fails: no archive,
// no .part.
TEST(cf_whose_last_write_fails_makes_no_archive) {
    static uint8_t data[20000];
    setup();
    card_mk("/w", true, "", 0);
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7 + i / 251);
    CHECK(card_mk("/w/a.bin", false, data, sizeof(data)));
    run("tar cf /a.tar w");
    size_t len;
    CHECK(card_data("/a.tar", &len) && len > 4096 && len % 4096);
    fs_mem_fail(FS_MEM_WRITE, (unsigned)((len + 4095) / 4096), FS_IO);
    run("tar cf /b.tar w");
    fs_mem_fail(FS_MEM_WRITE, 0, FS_OK);
    CHECK_HAS("b.tar not made");
    CHECK(!card_has("/b.tar"));
    CHECK(!card_has_part());
    check_released();
}

// The last write of a gzipped archive, what was left of the encoder's output, fails: no
// archive, no .part.
TEST(czf_whose_last_write_fails_makes_no_archive) {
    static uint8_t data[30000];
    setup();
    card_mk("/w", true, "", 0);
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i % 97 < 40 ? 'a' : i * 7 + i / 251 + (i >> 11) * (i % 13));
    CHECK(card_mk("/w/a.bin", false, data, sizeof(data)));
    run("tar czf /a.tgz w");
    size_t len;
    CHECK(card_data("/a.tgz", &len) && len > 4096 && len % 4096);
    fs_mem_fail(FS_MEM_WRITE, (unsigned)((len + 4095) / 4096), FS_IO);
    run("tar czf /b.tgz w");
    fs_mem_fail(FS_MEM_WRITE, 0, FS_OK);
    CHECK_HAS("b.tgz not made");
    CHECK(!card_has("/b.tgz"));
    CHECK(!card_has_part());
    check_released();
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
    if (card_has("/p.tgz"))
        card_remove("/p.tgz");
    card_add("/q.tgz", false, gz, gn);
    card_mk("/out2", true, "", 0);
    run("tar xf q.tgz -C out2");
    CHECK(!strstr(out ? out : "", "CRC error"));
    size_t fl = 0;
    const uint8_t *f = card_data("/out2/d/f.txt", &fl);
    CHECK(f && fl == 15 && !memcmp(f, "PAYLOAD-PAYLOAD", 15));
    check_released();
}

// tar xf looks each new file's name up as few times as the .part rules allow (#681): FatFs had
// no directory index, so every lookup was a scan of the directory, and 6 or 7 of them per file
// made a large directory's extraction quadratic. In a directory the run made: the .part's create
// (1) and the rename (2: the .part, then the free name). Dated as the archive says, and with the
// archive's mode, all the same: both are the close's (fs_close_as()), which asks for no name.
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
    lookups_at = lookups_now();
    run("tar xf /a.tar -C /out");
    CHECK_HAS("40 files, 1 directories, 0 skipped: ");
    // The directory: its mkdir; each file: its .part's create and the rename; the archive's
    // own opening and the target's checks are a handful more. The layer's table is the referee
    // (the card has no lock of its own), so it looks one name up per file besides: the rename's
    // source, which must not be open (none before the .part's create, FS_O_EXCL, and none of
    // the free name, which a plain rename can't take). The .part's mode, the archive's, is not
    // among them: its close gives it, to the open file.
    const unsigned most = 40 * 4 + 12;
    unsigned looked = lookups();
    CHECK(looked <= most);
    if (looked > most)
        fprintf(stderr, "  %u lookups for 40 files\n", looked);
    CHECK(same_tree("/src/d", "/out/d"));
    CHECK(!card_has_part());
    check_released();
}

// In a directory the run made, a new name isn't looked up before its file is written (#681): a
// name differing only in case from one written before is another file. The same name twice is
// known from the paths this run made, so it's checked before writing as before, and the later
// one wins. No .part is left either way.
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
    CHECK_NOT("README.TXT");
    CHECK_HAS("4 files, 1 directories, 0 skipped: ");
    CHECK(card_text("/out/d/README.TXT", "second\n"));
    CHECK(card_text("/out/d/Readme.txt", "first\n"));
    CHECK(card_text("/out/d/same.txt", "two\n"));
    CHECK(!card_has("/out/d/same.txt.old"));
    CHECK(!card_has_part());
    check_released();
}

// #557 (F070): a huge GNU base-256 mtime wrapped in the calendar conversion and could land in
// the card's range (FAT's, then); it's out of range, so the file keeps its extraction date.
TEST(xf_ignores_an_mtime_past_the_cards_range) {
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
    // wraps to 2000: inside the card's range, so the old code dated the file 2000-06-15.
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
    if (card_has("/m.txt"))
        card_remove("/m.txt");
    card_add("/m2.tar", false, a, n);
    run("tar xf m2.tar");
    // The extraction's date, not a wrapped one.
    CHECK(card_has("/m.txt") && card_mtime("/m.txt") == T_NOW);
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
    record_last[0] = '\0';
    run("tar xf /c.tar -C /sys");
    CHECK_HAS("1 files, 1 directories, 0 skipped: ");
    CHECK(strstr(record_last, "a command: changing more protected paths in the same line (/sys/d), "
                           "by root on the console") != NULL);   // /sys first, then more
    CHECK(card_dir("/sys/d"));
    CHECK(card_text("/sys/d/f.txt", "hi\n"));
    CHECK_EQ(card_mtime("/sys/d"), C_T0);
    CHECK_EQ(card_mtime("/sys/d/f.txt"), C_T0);
    run("tar cf /sys/x.tar -C /sys d");
    CHECK_HAS("x.tar: 1 files, 1 directories, 0 skipped: ");
    CHECK(card_has("/sys/x.tar"));
    CHECK(!card_has_part());
    check_released();
}

// ':' and control characters are a name's bytes (#1426): the archive's own name, -C's, and the
// names stored and extracted.
TEST(a_colon_or_a_control_character_is_a_names_byte) {
    setup();
    card_mk("/Foo::Bar.3pm", false, "m", 1);
    card_mk("/c\001\xff", false, "c", 1);
    run("tar cf a:b.tar Foo::Bar.3pm c\001\xff");
    CHECK(card_has("/a:b.tar") && !card_has_part());
    card_mk("/out:x", true, "", 0);
    run("tar xf a:b.tar -C out:x");
    CHECK_HAS("2 files, 0 directories, 0 skipped: ");
    CHECK(card_text("/out:x/Foo::Bar.3pm", "m"));
    CHECK(card_text("/out:x/c\001\xff", "c"));
    run("tar tf a\001.tar");
    CHECK_HAS("tar: a\001.tar: no such file\n");
    check_released();
}

TEST(cf_stops) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    // A file that shrinks while read: zeros to its header's size.
    shrinks_while_read("/t/rnd.bin");
    failed_calls = 0;
    run("tar cf a.tar t/rnd.bin");
    fs_mem_watch(NULL);
    CHECK_HAS("tar: t/rnd.bin: shrank while read\ntar: t/rnd.bin: padded with zeros to its size\n");
    CHECK_EQ(failed_calls, 1);              // the archive is made, the command fails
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
    CHECK(!card_has("/b.tgz") && !card_has_part());
    check_released();
    cancel_after = 0;
    fs_mem_set_capacity(card_used() + 3000);
    run("tar cf b.tar t");
    CHECK_HAS("stopped: card full; b.tar not made\n");
    CHECK(!card_has("/b.tar") && !card_has_part());
    check_released();
    fs_mem_set_capacity(CARD_ROOM);
    // Busy; protected paths; no -C directory; a directory in the archive's place.
    CHECK(bigjob_try_begin("gzip", NULL) == NULL);
    run("tar cf b.tar t");
    CHECK_HAS("busy: gzip is running in another shell\n");
    bigjob_end(NULL);
    sh.io = &io_ssh;
    sh.login_uid = 1000;
    card_add("/sys", true, "", 0);          // root's 0755
    run("tar cf /sys/x.tar t");
    CHECK_HAS("tar: x.tar.part: permission denied\n");   // the part file, in root's /sys
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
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
        CHECK(!card_has("/-"));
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
    CHECK(!card_has("/evil.txt") && !card_has("/../evil.txt"));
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
    CHECK_HAS("       <command> | tar t|x [-C <dir>] [-k]\n");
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
        CHECK(!card_has_part() && !card_has("/-"));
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
    failed_cut = 0;
    run("tar c nothing-here");
    CHECK(strstr(err, "nothing to archive") != NULL);
    CHECK_EQ(failed_cut, 1);
    out_piped = msgs_apart = false;
    check_released();
}

// To the output a skipped path is said and the command fails, but what it writes is a whole archive of the rest: the
// next command gets it all and isn't told that it is cut. One that is stopped after that is cut.
TEST(c_to_the_output_past_a_skipped_path) {
    setup();
    static tt_entry_t e[32];
    c_tree(e);
    out_piped = msgs_apart = true;
    for (int z = 0; z < 2; z++) {
        run(z ? "tar cz t" : "tar c t");
        size_t len = out_len;
        uint8_t *want = malloc(len);
        memcpy(want, out, len);
        err_len = 0;
        failed_calls = failed_cut = 0;
        run(z ? "tar cz nothing-here t" : "tar c nothing-here t");
        CHECK(strstr(err, "tar: nothing-here: no such file or directory\n") != NULL);
        CHECK(strstr(err, "6 files, 16 directories, 1 skipped: ") != NULL);
        CHECK(len && out_len == len && !memcmp(out, want, len));
        CHECK_EQ(failed_calls, 1);
        CHECK_EQ(failed_cut, 0);
        free(want);
    }
    err_len = 0;
    failed_calls = failed_cut = 0;
    fs_mem_fail(FS_MEM_READDIR, 1, FS_IO);      // a directory that can't be read
    run("tar c t/a.txt t");
    fs_mem_fail(FS_MEM_READDIR, 0, FS_OK);
    CHECK(strstr(err, "1 skipped: ") != NULL);
    CHECK(failed_calls > 0);
    CHECK_EQ(failed_cut, 0);
    err_len = 0;
    failed_calls = failed_cut = 0;
    write_space = 100;
    tick = 20000;
    cancel_after = 5;
    run("tar c nothing-here t");
    CHECK(strstr(err, "stopped: Ctrl-C; the archive is incomplete\n") != NULL);
    CHECK_EQ(failed_calls, 2);
    CHECK_EQ(failed_cut, 1);
    cancel_after = 0;
    failed_calls = failed_cut = 0;
    run("tar c t");
    CHECK_EQ(failed_calls, 0);
    out_piped = msgs_apart = false;
    check_released();
}

#ifdef SOS_EXT4_TWIN_TEST
// A card written elsewhere can have links: left out of an archive, and no failure.
TEST(c_leaves_a_link_out) {
    setup();
    card_add("/d", true, NULL, 0);
    card_add("/d/f", false, "x", 1);
    CHECK_EQ(ext4_fsymlink("f", "/d/l"), 0);
    failed_calls = 0;
    run("tar cf a.tar d");
    CHECK_HAS("tar: d/l: link or special file skipped");
    CHECK_EQ(failed_calls, 0);
    check_released();
}
#endif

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
    CHECK_EQ(log_lines, LOGGED(1));
    CHECK(NO_LOG || log_last == strstr(log_last, "tar: 5 files, 4 directories, 0 skipped, "));
    CHECK(NO_LOG || strstr(log_last, ": /g.tar into /out") != NULL);
    CHECK(NO_LOG || strstr(log_last, "stopped") == NULL);

    log_lines = 0;
    run("tar tf g.tar");                    // a listing changes nothing: no log line
    CHECK_EQ(log_lines, LOGGED(0));

    setup();                                // stopped: said how
    card_put("/g.tar", "tar/gnu.tar");
    card_add("/out", true, "", 0);
    cancel_after = 3;
    tick = 20000;                           // a piece of work a step
    run("tar xf g.tar -C /out");
    CHECK_EQ(log_lines, LOGGED(1));
    CHECK(NO_LOG || strstr(log_last, ", stopped: Ctrl-C: /g.tar into /out") != NULL);
    CHECK_HAS(")\nstopped: Ctrl-C\n");
    check_released();

    setup();                                // cf: what was made, from where
    card_put("/g.tar", "tar/gnu.tar");
    card_add("/out", true, "", 0);
    run("tar xf g.tar -C /out");
    log_lines = 0;
    run("tar cf a.tar out");
    CHECK_EQ(log_lines, LOGGED(1));
    CHECK(NO_LOG || strstr(log_last, ": /a.tar from /") != NULL);
    log_lines = 0;
    cancel_after = 2;
    tick = 20000;
    run("tar cf b.tar out");
    CHECK_EQ(log_lines, LOGGED(1));
    CHECK(NO_LOG || strstr(log_last, ", stopped: Ctrl-C: /b.tar from /") != NULL);
    check_released();
}

// --- directories' dates, after the last entry (#1269) -------------------------------------------

// An entry of an archive: a directory (data NULL) or a file, and its date.
typedef struct {
    const char *name, *data;
    int64_t mtime;
} entry_t;

// The archive of the n entries `e` into a[], its length returned.
static size_t archive_of(uint8_t *a, size_t cap, const entry_t *e, size_t n) {
    size_t len = 0;
    for (size_t k = 0; k < n; k++) {
        size_t size = e[k].data ? strlen(e[k].data) : 0;
        CHECK(len + 2048 + size + 10240 < cap);
        len += tarw_header(a + len, e[k].name, !e[k].data, size, e[k].mtime);
        if (size) {
            memcpy(a + len, e[k].data, size);
            memset(a + len + size, 0, tarw_pad(size));
            len += size + tarw_pad(size);
        }
    }
    size_t end = (size_t)tarw_end(len);
    memset(a + len, 0, end);
    return len + end;
}

#define T_ARC 1700000000        // 2023-11-14 22:13:20 UTC: the archives' dates below

// Each directory the run makes from an entry has the archive's date at the end, also when files
// and directories were made in it after it, though the card stamps a directory whenever an entry
// in it changes. A directory that was there has the time of the run (an entry was made in it),
// and never takes the archive's; one made on the way to a name (make_parents()) has the time it
// was extracted. The log has the summary alone.
TEST(xf_dates_directories_after_the_last_entry) {
    static const entry_t e[] = {
        {"d", NULL, T_ARC},
        {"d/e", NULL, T_ARC + 2},
        {"d/f.txt", "f\n", T_ARC + 4},
        {"d/e/g.txt", "g\n", T_ARC + 6},
        {"d/x/y.txt", "y\n", T_ARC + 8},       // d/x: made on the way, by make_parents()
        {"old", NULL, T_ARC + 10},              // there already: merged into
        {"old/h.txt", "h\n", T_ARC + 12},
        {"d/e/later", NULL, T_ARC + 14},        // a directory made in d/e after it
    };
    static uint8_t a[64 << 10];
    setup();
    size_t n = archive_of(a, sizeof(a), e, sizeof(e) / sizeof(e[0]));
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    CHECK(card_put_at("/out/old", true, "", 0, T_ARC - 1000));
    run("tar xf /a.tar -C /out");
    CHECK_HAS("4 files, 4 directories, 0 skipped: ");
    CHECK_EQ(card_mtime("/out/d"), T_ARC);
    CHECK_EQ(card_mtime("/out/d/e"), T_ARC + 2);
    CHECK_EQ(card_mtime("/out/d/e/later"), T_ARC + 14);
    CHECK_EQ(card_mtime("/out/d/f.txt"), T_ARC + 4);
    CHECK_EQ(card_mtime("/out/d/e/g.txt"), T_ARC + 6);
    CHECK_EQ(card_mtime("/out/d/x"), T_NOW);
    CHECK_EQ(card_mtime("/out/old"), T_NOW);
    CHECK_EQ(card_mtime("/out/old/h.txt"), T_ARC + 12);
    CHECK_EQ(log_lines, LOGGED(1));
    CHECK(NO_LOG || log_first == strstr(log_first, "tar: 4 files, 4 directories, 0 skipped, "));
    check_released();
}

// A name with many directories above it: one of them a piece of work, whether they are made, are
// there already, or are dated at the end; and a stop on the way leaves what was made.
TEST(xf_takes_deep_names_a_directory_at_a_time) {
    static char path[92], dirs[16][92];
    static entry_t e[17];
    static uint8_t a[64 << 10];
    for (unsigned k = 0; k < 30; k++)
        memcpy(path + 2 * k, "d/", 3);
    strcat(path, "f");
    setup();
    e[0] = (entry_t){path, "deep\n", T_ARC};
    size_t n = archive_of(a, sizeof(a), e, 1);
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    card_add("/two", true, "", 0);
    tick = 20000;                           // each step is one piece of work
    char out_path[128];
    snprintf(out_path, sizeof(out_path), "/out/%s", path);
    unsigned mkdirs = fs_mem_calls(FS_MEM_MKDIR), stats = fs_mem_calls(FS_MEM_STAT);
    run("tar xf /a.tar -C /out");
    CHECK_EQ(fs_mem_calls(FS_MEM_MKDIR) - mkdirs, 30);
    // The archive and /out; then the identity of each one made.
    CHECK_EQ(fs_mem_calls(FS_MEM_STAT) - stats, 2 + 30);
    CHECK_HAS("1 files, 30 directories, 0 skipped: ");
    CHECK(card_text(out_path, "deep\n"));
    CHECK(steps > 30);
    CHECK(step_lookups <= 4);
    run("tar xf /a.tar -C /out -f");        // all there: looked up only
    CHECK_HAS("1 files, 0 directories, 0 skipped: ");
    CHECK(steps > 30);
    CHECK(step_lookups <= 5);               // a look at the temporary, and one rename
    check_released();

    cancel_after = 20;
    run("tar xf /a.tar -C /two");
    CHECK_HAS("stopped: ");
    CHECK(card_dir("/two/d/d"));
    CHECK(!card_has_part());
    check_released();
    cancel_after = 0;

    // 16 directories to date at the end: one a step, and all at once at a stop.
    setup();
    for (unsigned k = 0; k < 16; k++) {
        snprintf(dirs[k], sizeof(dirs[k]), "%.*s", (int)(2 * k + 1), path);
        e[k] = (entry_t){dirs[k], NULL, T_ARC + 2 * k};
    }
    n = archive_of(a, sizeof(a), e, 16);
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    card_add("/two", true, "", 0);
    tick = 20000;
    run("tar xf /a.tar -C /out");
    CHECK_HAS("0 files, 16 directories, 0 skipped: ");
    // A directory's end is the step with the most: the look at it, then its date and its mode,
    // each of which asks for the owner first.
    CHECK(step_lookups <= 5);
    CHECK_EQ(card_mtime("/out/d"), T_ARC);
    CHECK_EQ(card_mtime("/out/d/d/d"), T_ARC + 4);
    int whole = steps;
    CHECK_NOT("stopped");
    cancel_after = whole - 8;               // while they are being dated: the rest at once
    run("tar xf /a.tar -C /two");
    CHECK_HAS("0 files, 16 directories, 0 skipped: ");
    CHECK_NOT("stopped");                   // every entry was extracted before it
    CHECK(feeds > 0);
    CHECK_EQ(card_mtime("/two/d"), T_ARC);
    CHECK_EQ(card_mtime("/two/d/d/d"), T_ARC + 4);
    check_released();
}

// 32 directories in all, the target's among them, and no more: past them an entry is skipped, and
// nothing of it is made. A listing says so of a name too deep for any target.
TEST(xf_at_most_32_directories_deep) {
    static char at_most[128], dir_at_most[128], file_past[131], dir_past[131];
    static uint8_t a[64 << 10];
    for (unsigned k = 0; k < 30; k++)
        memcpy(at_most + 2 * k, "d/", 3);
    strcpy(dir_at_most, at_most);
    strcat(at_most, "d/f");                 // 31 below /out
    strcat(dir_at_most, "e");
    snprintf(file_past, sizeof(file_past), "d/%s", at_most);
    snprintf(dir_past, sizeof(dir_past), "d/%s", dir_at_most);
    entry_t e[] = {{file_past, "f\n", T_ARC}, {dir_past, NULL, T_ARC}, {at_most, "deep\n", T_ARC},
                   {dir_at_most, NULL, T_ARC}, {"after", "after\n", T_ARC}};
    setup();
    card_add("/a.tar", false, a, archive_of(a, sizeof(a), e, 2));
    card_add("/out", true, "", 0);
    failed_calls = 0;
    run("tar xf /a.tar -C /out");
    CHECK_EQ(failed_calls, 1);
    CHECK_HAS("/f: more than 32 directories deep\n");
    CHECK_HAS("/e/: more than 32 directories deep\n");
    CHECK_HAS("0 files, 0 directories, 2 skipped: ");
    CHECK(!card_dir("/out/d"));
    check_released();

    setup();
    card_add("/a.tar", false, a, archive_of(a, sizeof(a), e, 5));
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("2 files, 32 directories, 2 skipped: ");
    char path[140];
    snprintf(path, sizeof(path), "/out/%s", at_most);
    CHECK(card_text(path, "deep\n"));
    CHECK(card_text("/out/after", "after\n"));
    // What was unpacked at the limit, `rm -r` removes from the first directory of its path:
    // the tree walk goes deeper than this (EXTRACT_DEPTH_MAX, WALK_LEVELS).
    rm_line("rm -r /out");
    CHECK(!strcmp(out, "rm: /out: 33 directories, 2 files deleted\n"));
    CHECK(!card_has("/out"));
    check_released();
    run("tar tf /a.tar");                   // in the root file_past has 32, dir_past too
    CHECK_NOT("directories deep");
    run("tar xf /a.tar -C /");
    CHECK_NOT("directories deep");
    CHECK_HAS("3 files, 34 directories, 0 skipped: ");
    snprintf(path, sizeof(path), "/%s", file_past);
    CHECK(card_text(path, "f\n"));
    snprintf(path, sizeof(path), "/%s", dir_past);
    CHECK(card_dir(path));
    card_remove("/after");
    rm_line("rm -r /d");
    CHECK(!strcmp(out, "rm: /d: 34 directories, 2 files deleted\n"));
    CHECK(!card_has("/d"));
    CHECK_EQ(card_count("/"), 1);           // the archive
    check_released();

    static char any[134];
    snprintf(any, sizeof(any), "d/%s", file_past);
    entry_t one = {any, "f\n", T_ARC};
    setup();
    card_add("/a.tar", false, a, archive_of(a, sizeof(a), &one, 1));
    run("tar tf /a.tar");
    CHECK_HAS("/f  (more than 32 directories deep)\n");
    check_released();
}

// The end of a file is several pieces of work. The archive's d/f, onto one that is there with -f,
// or twice in the archive (the later one wins), or new: wherever the run ends, d/f is the old file
// or a new one, whole, and no .part is left. And AWAY (#1427): a file onto one that is there with
// -f, in a directory whose path leaves no room for a temporary beside it, so that its temporary
// is written in the target directory, /out, and renamed from there.
enum { OVER_OLD, TWICE, NEW, AWAY, END_CASES };
static const char end_old[] = "the old one, longer\n", end_new[] = "new\n";
static const char end_last[] = "last one\n";
#ifdef SOS_EXT4_TWIN_TEST                   // each run formats a card: the first case is enough where
#define END_MOST 1                          // the layer above decides
#else
#define END_MOST END_CASES
#endif

// AWAY's file under /out, "<121 a>/<121 b>/f": its directory's path with its '/' is 249 bytes,
// one more than leaves a byte for a name before ".part" within 253.
static const char *end_far(void) {
    static char name[5 + 121 + 1 + 121 + 2 + 1];
    if (!name[0]) {
        strcpy(name, "/out/");
        memset(name + 5, 'a', 121);
        name[126] = '/';
        memset(name + 127, 'b', 121);
        strcpy(name + 248, "/f");
        char part[300];
        CHECK(!part_name(part, sizeof(part), name));
    }
    return name;
}

// The file's path on the card.
static const char *end_path(int which) {
    return which == AWAY ? end_far() : "/out/d/f";
}

// /out, and in it the two directories above AWAY's file.
static void end_setup_dirs(void) {
    char dir[300];
    card_mk("/out", true, "", 0);
    snprintf(dir, sizeof(dir), "%.126s", end_far());
    card_mk(dir, true, "", 0);
    snprintf(dir, sizeof(dir), "%.248s", end_far());
    card_mk(dir, true, "", 0);
}

static void end_setup(int which) {
    static uint8_t a[32 << 10];
    const char *name = end_path(which) + 5;
    entry_t e[] = {{name, end_new, T_ARC}, {name, end_last, T_ARC + 2}};
    setup();
    card_add("/a.tar", false, a, archive_of(a, sizeof(a), e, which == TWICE ? 2 : 1));
    card_mk("/out", true, "", 0);
    if (which == OVER_OLD) {
        card_mk("/out/d", true, "", 0);
        card_mk("/out/d/f", false, end_old, sizeof(end_old) - 1);
    }
    if (which == AWAY) {
        card_remove("/out");
        end_setup_dirs();
        card_mk(end_far(), false, end_old, sizeof(end_old) - 1);
    }
    tick = 20000;                           // each step is one piece of work
}

static bool end_over(int which) {
    return which == OVER_OLD || which == AWAY;
}

static void end_run(int which) {
    run(end_over(which) ? "tar xf /a.tar -C /out -f" : "tar xf /a.tar -C /out");
}

static fs_stat_t mode_of(const char *path);

// What is at the file's path: one of the whole files, or nothing where there was none. `seen`
// notes which.
static bool end_whole(int which, unsigned *seen) {
    const char *path = end_path(which);
    int got = card_text(path, end_old) ? 1 : card_text(path, end_new) ? 2 :
              card_text(path, end_last) ? 4 : !card_has(path) ? 8 : 0;
    *seen |= (unsigned)got;
    return end_over(which) ? got == 1 || got == 2 : got == 2 || got == 8 ||
           (got == 4 && which == TWICE);
}

// A temporary left in the target directory /out, "tar-<8 hex digits>.part": its whole path in
// `path` (300 bytes), or false if there is none. /out holds nothing else but AWAY's first
// directory.
static bool far_left(char *path) {
    fs_dir_t d;
    fs_stat_t st;
    bool found = false;
    CHECK_EQ(fs_opendir(&d, &FS_SYSTEM, "/out"), FS_OK);
    while (fs_readdir(&d, &st) == FS_OK && st.name[0]) {
        if (st.name[0] == 'a' || !strcmp(st.name, "lost+found"))
            continue;
        CHECK(!found);                      // one temporary at a time
        found = true;
        CHECK_EQ(strlen(st.name), 17);
        CHECK(!strncmp(st.name, "tar-", 4) && !strcmp(st.name + 12, ".part"));
        CHECK_EQ(strspn(st.name + 4, "0123456789abcdef"), 8);
        CHECK_EQ(st.kind, FS_KIND_FILE);
        CHECK_EQ(st.mode & 07777, 0600);    // private for as long as it is there
        snprintf(path, 300, "/out/%s", st.name);
    }
    fs_closedir(&d);
    return found;
}

TEST(xf_stopped_at_any_piece_leaves_a_whole_file) {
    for (int which = 0; which < END_CASES; which++) {
        unsigned seen = 0;
        int k = 1;
        for (; k < 100; k++) {
            end_setup(which);
            cancel_after = k;
            end_run(which);
            cancel_after = 0;
            CHECK(end_whole(which, &seen));
            CHECK(!card_has_part());
            check_released();
            if (!strstr(out, "stopped"))
                break;
        }
        CHECK(k > 5 && k < 100);
        CHECK_EQ(seen, end_over(which) ? 1 | 2 : which == TWICE ? 2 | 4 | 8 : 2 | 8);
        // A replacement looks at its temporary first. A file from the
        // target directory gets its name and then its mode in one pass: of its seven, three are of
        // the temporary's own path, in the target directory.
        CHECK(step_lookups <= (which == AWAY ? 7 : 5));
    }
}

// The card pulled and put back between any two pieces: the run stops, the file is whole. A .part may
// stay then, since the name may be another card's.
TEST(xf_a_card_change_at_any_piece_leaves_a_whole_file) {
    for (int which = 0; which < END_MOST; which++) {
        unsigned seen = 0;
        int k = 1;
        do {
            end_setup(which);
            swap_after = k;
            end_run(which);
            swap_after = 0;
            CHECK(end_whole(which, &seen));
            CHECK(!swapped || strstr(out, "stopped: "));
            check_released();
        } while (swapped && ++k < 100);
        CHECK(k > 5 && k < 100);
    }
}

// Someone else makes the file while the run writes its own, in a directory the run made, so that
// nothing was asked before: theirs stays with -k, and is replaced without it.
TEST(xf_a_file_that_appears_meanwhile) {
    for (int force = 0; force < 2; force++) {
        unsigned kept = 0, replaced = 0;
        for (int k = 3; k < 12; k++) {
            end_setup(NEW);
            appears_at = k;
            run(force ? "tar xf /a.tar -C /out" : "tar xkf /a.tar -C /out");
            appears_at = 0;
            bool theirs = card_text("/out/d/f", "theirs\n");
            CHECK(theirs || card_text("/out/d/f", end_new));
            if (strstr(out, "exists, kept (-k)")) {
                CHECK(!force && theirs);
                kept++;
            } else if (!theirs) {
                replaced++;
            }
            CHECK(!card_has_part());
            check_released();
        }
        CHECK(force ? replaced > 0 : kept > 0);
    }
}

// Each call to the card failing once, and failing from then on.
TEST(xf_a_failure_at_any_piece_leaves_a_whole_file) {
    static const fs_mem_op_t ops[] = {FS_MEM_OPEN, FS_MEM_WRITE, FS_MEM_CLOSE, FS_MEM_STAT,
                                      FS_MEM_MKDIR, FS_MEM_KEY_OF, FS_MEM_SET_MODE, FS_MEM_RENAME,
                                      FS_MEM_REMOVE, FS_MEM_FSTAT};
#ifdef SOS_EXT4_TWIN_TEST
    static const fs_err_t errs[] = {FS_NOMEM};
#else
    static const fs_err_t errs[] = {FS_NOMEM, FS_IO, FS_NOSPC, FS_BUSY};
#endif
    for (int which = 0; which < END_MOST; which++) {
        for (size_t o = 0; o < sizeof(ops) / sizeof(ops[0]); o++) {
            for (size_t e = 0; e < 2 * sizeof(errs) / sizeof(errs[0]); e++) {
                bool from = e % 2;
                unsigned seen = 0, nth = 1;
                for (bool failed = true; failed && nth < 60; nth++) {
                    end_setup(which);
                    unsigned before = fs_mem_calls(ops[o]);
                    (from ? fs_mem_fail_from : fs_mem_fail)(ops[o], nth, errs[e / 2]);
                    end_run(which);
                    failed = fs_mem_calls(ops[o]) - before >= nth;
                    fs_mem_fail(ops[o], 0, FS_OK);
                    CHECK(end_whole(which, &seen));
                    if (card_has_part()) {          // only if it couldn't be deleted, and then said
                        CHECK_HAS(which == AWAY ? ": /out/tar-" : "f.part is left (remove it)\n");
                        CHECK_HAS(".part is left (remove it)\n");
                    }
                    check_released();
                }
                CHECK(nth < 60);
            }
        }
    }
    // The one that matters most: a .part whose name can't be given, nor the .part deleted.
    end_setup(OVER_OLD);
    fs_mem_fail_from(FS_MEM_RENAME, 1, FS_NOMEM);
    fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_NOMEM);
    end_run(OVER_OLD);
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    fs_mem_fail(FS_MEM_REMOVE, 0, FS_OK);
    CHECK_HAS("tar: d/f: f.part is left (remove it)\n");
    CHECK_HAS("0 files, 0 directories, 1 skipped: ");
    CHECK(card_text("/out/d/f", end_old));
    CHECK(card_has("/out/d/f.part"));
    // The same with the temporary in the target directory: said with its whole path, which one
    // typed `rm` line takes. Left there, it is in nobody's way: the next run draws another name.
    end_setup(AWAY);
    fs_mem_fail_from(FS_MEM_RENAME, 1, FS_NOMEM);
    fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_NOMEM);
    end_run(AWAY);
    fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
    fs_mem_fail(FS_MEM_REMOVE, 0, FS_OK);
    char left[300], want[700];
    CHECK(far_left(left));
    snprintf(want, sizeof(want), "tar: %s: %s is left (remove it)\n", end_far() + 5, left);
    CHECK_HAS(want);
    CHECK_HAS("0 files, 0 directories, 1 skipped: ");
    CHECK(strlen("rm ") + strlen(left) <= SHELL_LINE_MAX);
    CHECK(card_text(end_far(), end_old));
    CHECK(card_text(left, end_new));
    end_run(AWAY);
    CHECK_HAS("1 files, 0 directories, 0 skipped: ");
    CHECK(card_text(end_far(), end_new));
    CHECK(card_text(left, end_new));                    // someone's file now: not touched
    card_remove(left);
    CHECK(!card_has_part());
    check_released();
}

#ifdef SOS_EXT4_TWIN_TEST
// The power going after any write: a .part may be left then, as documented, but never no file where
// there was one, nor a piece of one.
TEST(xf_a_power_cut_at_any_write_leaves_a_whole_file) {
    for (int which = 0; which < END_CASES; which++) {
        unsigned seen = 0;
        end_setup(which);
        fs_mem_ext4_record();
        end_run(which);
        CHECK_EQ(fs_sync_all(), FS_OK);
        unsigned n = fs_mem_ext4_recorded();
        CHECK(n > 3);
        unsigned in_target = 0, private_in_place = 0;
        for (unsigned k = 0; k <= n; k++) {
            fs_mem_ext4_cut(k);
            CHECK(end_whole(which, &seen));
            // A new file in its place has the archive's mode: it had it under its temporary's
            // name. AWAY: it is private until it has it (the rename, then the mode).
            const char *path = end_path(which);
            if (card_text(path, end_new) || card_text(path, end_last)) {
                unsigned mode = mode_of(path).mode;
                CHECK(mode == 0644 || (mode == 0600 && which == AWAY && k < n));
                private_in_place += mode == 0600;
            }
            // AWAY: what a cut leaves in the target directory is the one temporary, under a name
            // that `rm` takes, and it can be removed.
            char left[300];
            if (which == AWAY && far_left(left)) {
                in_target++;
                CHECK(strlen("rm ") + strlen(left) <= SHELL_LINE_MAX);
                card_remove(left);
            }
        }
        CHECK(which != AWAY || in_target > 0);
        CHECK_EQ(private_in_place > 0, which == AWAY);
        CHECK(seen & (which == TWICE ? 4u : 2u));
        CHECK(seen & (end_over(which) ? 1u : 8u));
    }
}
#endif

// Twenty directories made from entries are all dated after the last entry (until #1427 the
// first sixteen were): the pool of dates holds a short path in few bytes. The log has the summary
// alone.
TEST(xf_dates_twenty_directories_after_the_last_entry) {
    static entry_t e[2 * 20];
    static char names[2 * 20][16];
    for (unsigned k = 0; k < 20; k++) {
        snprintf(names[2 * k], sizeof(names[0]), "d%02u", k);
        snprintf(names[2 * k + 1], sizeof(names[0]), "d%02u/f.txt", k);
        e[2 * k] = (entry_t){names[2 * k], NULL, T_ARC + 2 * k};
        e[2 * k + 1] = (entry_t){names[2 * k + 1], "f\n", T_ARC};
    }
    static uint8_t a[64 << 10];
    setup();
    size_t n = archive_of(a, sizeof(a), e, sizeof(e) / sizeof(e[0]));
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("20 files, 20 directories, 0 skipped: ");
    for (unsigned k = 0; k < 20; k++) {
        char path[32];
        snprintf(path, sizeof(path), "/out/d%02u", k);
        int64_t want = T_ARC + 2 * k;
        CHECK_EQ(card_mtime(path), want);
        if (card_mtime(path) != want)
            fprintf(stderr, "  %s: %lld, wanted %lld\n", path, (long long)card_mtime(path),
                    (long long)want);
    }
    CHECK_EQ(log_lines, LOGGED(1));
    CHECK(NO_LOG || log_first == strstr(log_first, "tar: 20 files, 20 directories, 0 skipped, "));
    check_released();
}

// Sixteen directories whose paths below the target are 252 bytes, "w000/<247 w>" to
// "w015/<247 w>": with the 20 bytes each takes besides (EXTRACT_DATE_HEAD) they fill the pool of
// dates (EXTRACT_DATES_POOL, 4,352 bytes) to its last byte. The "w0xx" above them are made on the
// way and have no entry, so they take none.
#define POOL_FILL 16
#define POOL_PATH 252
static const char *pool_name(unsigned k) {
    static char names[POOL_FILL][264];
    if (!names[k][0]) {
        snprintf(names[k], sizeof(names[k]), "w%03u/", k);
        memset(names[k] + 5, 'w', POOL_PATH - 5);
    }
    return names[k];
}

_Static_assert(POOL_FILL * (EXTRACT_DATE_HEAD + POOL_PATH) == EXTRACT_DATES_POOL, "they fill it");

// A directory that the pool of dates has no room for is dated as it is made, and the log says so
// once: the card stamps a directory as its entries change, so it keeps the time it was extracted.
// Those in the pool keep the archive's.
TEST(xf_dates_a_directory_as_it_is_made_when_the_pool_is_full) {
    static entry_t e[POOL_FILL + 6];
    static uint8_t a[128 << 10];
    for (unsigned k = 0; k < POOL_FILL; k++)
        e[k] = (entry_t){pool_name(k), NULL, T_ARC + 2 * k};
    static const char *const late[] = {"late0", "late0/f.txt", "late1", "late1/f.txt", "late2",
                                       "late2/f.txt"};
    for (unsigned k = 0; k < 6; k++)
        e[POOL_FILL + k] = (entry_t){late[k], k % 2 ? "f\n" : NULL, T_ARC + 100};
    setup();
    size_t n = archive_of(a, sizeof(a), e, sizeof(e) / sizeof(e[0]));
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("3 files, 35 directories, 0 skipped: ");
    for (unsigned k = 0; k < POOL_FILL; k++) {
        char path[280];
        snprintf(path, sizeof(path), "/out/%s", pool_name(k));
        CHECK_EQ(card_mtime(path), T_ARC + 2 * k);
    }
    CHECK_EQ(card_mtime("/out/late0"), T_NOW);
    CHECK_EQ(card_mtime("/out/late1"), T_NOW);
    CHECK_EQ(card_mtime("/out/late2"), T_NOW);
    CHECK_EQ(card_mtime("/out/late2/f.txt"), T_ARC + 100);
    CHECK_EQ(log_lines, LOGGED(2));                 // once, and the summary
    CHECK(NO_LOG || strstr(log_first, "tar: more directories than it keeps dates for: the rest may not "
                            "keep the archive's dates or modes") != NULL);
    CHECK(NO_LOG || log_last == strstr(log_last, "tar: 3 files, 35 directories, 0 skipped, "));
    check_released();
}

// The pool's room is counted to the byte. After fifteen of those directories 272 bytes are left:
// one whose path is a byte longer (253, so 273 with its 20) doesn't fit, is dated as it is made
// and logged, and has the time of the run once a file is made in it; the sixteenth of the others
// after it still fits, and keeps the archive's date. Both files are in directories too deep for
// a temporary beside them.
TEST(xf_fits_a_directory_into_the_pool_to_the_byte) {
    static entry_t e[POOL_FILL + 3];
    static uint8_t a[128 << 10];
    static char longer[264], in_longer[268], in_last[268], path[280];
    snprintf(longer, sizeof(longer), "y0000/");
    memset(longer + 6, 'y', POOL_PATH - 5);
    CHECK_EQ(strlen(longer), POOL_PATH + 1);
    snprintf(in_longer, sizeof(in_longer), "%s/f", longer);
    snprintf(in_last, sizeof(in_last), "%s/f", pool_name(POOL_FILL - 1));
    for (unsigned k = 0; k < POOL_FILL - 1; k++)
        e[k] = (entry_t){pool_name(k), NULL, T_ARC + 2 * k};
    e[POOL_FILL - 1] = (entry_t){longer, NULL, T_ARC + 100};
    e[POOL_FILL] = (entry_t){in_longer, "f\n", T_ARC + 102};
    e[POOL_FILL + 1] = (entry_t){pool_name(POOL_FILL - 1), NULL, T_ARC + 104};
    e[POOL_FILL + 2] = (entry_t){in_last, "f\n", T_ARC + 106};
    setup();
    size_t n = archive_of(a, sizeof(a), e, sizeof(e) / sizeof(e[0]));
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("2 files, 34 directories, 0 skipped: ");
    snprintf(path, sizeof(path), "/out/%s", longer);
    CHECK_EQ(card_mtime(path), T_NOW);
    snprintf(path, sizeof(path), "/out/%s", pool_name(POOL_FILL - 1));
    CHECK_EQ(card_mtime(path), T_ARC + 104);
    snprintf(path, sizeof(path), "/out/%s", pool_name(0));
    CHECK_EQ(card_mtime(path), T_ARC);
    CHECK_EQ(log_lines, LOGGED(2));                 // once, and the summary
    CHECK(NO_LOG || strstr(log_first, "tar: more directories than it keeps dates for") != NULL);
    CHECK(!card_has_part());
    check_released();
}

// How many the pool holds, as extract.h and `man tar` say: 87 directories whose paths below the
// target are 30 bytes (4,352 / 50); the 88th is dated as it is made. Arithmetic of the job's own:
// the card in memory is enough.
#ifndef SOS_EXT4_TWIN_TEST
TEST(xf_dates_87_directories_with_paths_of_30_bytes) {
    enum { N = 88 };
    static entry_t e[N];
    static char names[N][32];
    static uint8_t a[128 << 10];
    for (unsigned k = 0; k < N; k++) {
        snprintf(names[k], sizeof(names[k]), "p%03u-", k);
        memset(names[k] + 5, 'p', 25);
        e[k] = (entry_t){names[k], NULL, T_ARC + 2 * k};
    }
    setup();
    size_t n = archive_of(a, sizeof(a), e, N);
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("0 files, 88 directories, 0 skipped: ");
    for (unsigned k = 0; k < N; k++) {
        char path[40];
        snprintf(path, sizeof(path), "/out/%.31s", names[k]);
        // The last one's date is set as it is made, and nothing is made in it afterwards: it
        // has the archive's all the same. What tells it apart is the log's line.
        CHECK_EQ(card_mtime(path), T_ARC + 2 * k);
    }
    CHECK_EQ(log_lines, LOGGED(2));
    CHECK(NO_LOG || strstr(log_first, "tar: more directories than it keeps dates for") != NULL);
    setup();                            // one fewer: all in the pool, nothing logged but the end
    n = archive_of(a, sizeof(a), e, N - 1);
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("0 files, 87 directories, 0 skipped: ");
    CHECK_EQ(log_lines, LOGGED(1));
    check_released();
}
#endif

// A directory's own entry after its files (find -depth's order): the run made the directory on
// the way to the first file (make_parents()), and its entry, when it comes, gives it the date,
// set after the last entry. So does an entry after a directory made on the way to a
// subdirectory's file. A directory that was there before the run still keeps its own date.
TEST(xf_dates_a_directory_whose_entry_comes_after_its_files) {
    static const entry_t e[] = {
        {"p/q/f.txt", "f\n", T_ARC},
        {"p/q", NULL, T_ARC + 2},
        {"p/g.txt", "g\n", T_ARC + 4},
        {"p", NULL, T_ARC + 6},
        {"old/h.txt", "h\n", T_ARC + 8},
        {"old", NULL, T_ARC + 10},
    };
    static uint8_t a[64 << 10];
    setup();
    size_t n = archive_of(a, sizeof(a), e, sizeof(e) / sizeof(e[0]));
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    CHECK(card_put_at("/out/old", true, "", 0, T_ARC - 1000));
    run("tar xf /a.tar -C /out");
    CHECK_HAS("3 files, 2 directories, 0 skipped: ");
    CHECK_EQ(card_mtime("/out/p/q"), T_ARC + 2);
    CHECK_EQ(card_mtime("/out/p"), T_ARC + 6);
    CHECK_EQ(card_mtime("/out/old"), T_NOW);
    CHECK_EQ(log_lines, LOGGED(1));
    check_released();
}

// A directory listed twice: the later entry's date wins, and it takes one place among the 16
// kept, not two: with 15 more directories, every one is dated after the last entry and the log
// has the summary alone.
TEST(xf_dates_a_directory_listed_twice_by_its_later_entry) {
    static entry_t e[3 + 2 * 15];
    static char names[2 * 15][16];
    size_t k = 0;
    e[k++] = (entry_t){"d", NULL, T_ARC};
    e[k++] = (entry_t){"d/f.txt", "f\n", T_ARC};
    e[k++] = (entry_t){"d", NULL, T_ARC + 100};
    for (unsigned i = 0; i < 15; i++) {
        snprintf(names[2 * i], sizeof(names[0]), "e%02u", i);
        snprintf(names[2 * i + 1], sizeof(names[0]), "e%02u/f.txt", i);
        e[k++] = (entry_t){names[2 * i], NULL, T_ARC + 2 * i};
        e[k++] = (entry_t){names[2 * i + 1], "f\n", T_ARC};
    }
    static uint8_t a[64 << 10];
    setup();
    size_t n = archive_of(a, sizeof(a), e, k);
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("16 files, 16 directories, 0 skipped: ");
    CHECK_EQ(card_mtime("/out/d"), T_ARC + 100);
    for (unsigned i = 0; i < 15; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/out/e%02u", i);
        CHECK_EQ(card_mtime(path), T_ARC + 2 * i);
    }
    CHECK_EQ(log_lines, LOGGED(1));
    check_released();
}

// A stopped run dates the directories it made all the same (Ctrl-C here); after a card change
// their paths are another card's, and none is dated.
TEST(xf_dates_directories_when_stopped) {
    static const entry_t e[] = {
        {"d", NULL, T_ARC},
        {"d/f.txt", "f\n", T_ARC},
        {"d/g.txt", "g\n", T_ARC},
        {"d/h.txt", "h\n", T_ARC},
    };
    static uint8_t a[64 << 10];
    size_t n = archive_of(a, sizeof(a), e, sizeof(e) / sizeof(e[0]));
    setup();
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    cancel_after = 7;                       // f.txt has its name
    tick = 20000;                           // a piece of work a step
    run("tar xf /a.tar -C /out");
    CHECK_HAS("stopped: Ctrl-C\n");
    CHECK(card_has("/out/d/f.txt"));
    CHECK_EQ(card_mtime("/out/d"), T_ARC);
    check_released();

    setup();
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    swap_after = 7;
    tick = 20000;
    run("tar xf /a.tar -C /out");
    CHECK(swapped);
    CHECK(card_has("/out/d/f.txt"));
    CHECK_EQ(card_mtime("/out/d"), T_NOW);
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

// Two names that a hash without a key may take for one: each is its own, so the file that was
// there before the run stays with -k.
TEST(xf_tells_a_made_path_from_another) {
    setup();
    static uint8_t a[16 * 1024];
    card_add("/notes.txt", false, "mine\n", 5);
    size_t n = 0;
    static const char *const names[] = {"b4s4lyuaxl22c4", "notes.txt"};
    for (int i = 0; i < 2; i++) {
        n += tarw_header(a + n, names[i], false, 1, 1700000000);
        memset(a + n, 0, 512);
        a[n] = 'x';
        n += 512;
    }
    size_t end = (size_t)tarw_end(n);
    memset(a + n, 0, end);
    card_add("/m.tar", false, a, n + end);
    run("tar xkf /m.tar -C /");
    CHECK_HAS("notes.txt: exists, kept (-k)\n");
    CHECK(card_text("/notes.txt", "mine\n"));
    CHECK(card_text("/b4s4lyuaxl22c4", "x"));
}

// Past one block (512 hashes) and the next, a repeated name is still known, whichever block
// remembers the first one; a name differing only in case is another file.
TEST(xf_remembers_paths_across_blocks) {
    setup();
    static uint8_t a[1300 * 1024];
    static const char *const more[] = {"d/F0007.TXT", "d/f0600.txt", "d/F1090.txt"};
    size_t n = many_files(a, sizeof(a), 1100, more, 3);
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    CHECK_HAS("1103 files, 1 directories, 0 skipped: ");                // f0600 twice: replaced
    CHECK(card_text("/out/d/F0007.TXT", "x") && card_text("/out/d/F1090.txt", "x"));
    CHECK_NOT("too many names");
    CHECK(files_most > 3 * 4096);                                           // three blocks held
    CHECK(!card_has_part());
    check_released();
}

// With room on the heap, tar remembers the board's default (memlimit.h) and no more: on the Pico
// 2 W 4096 paths (8 blocks), so the heap is kept for TLS and mail during a long run; on the Plus 2
// W 16,384 (32 blocks, in PSRAM; test_tar_psram is a Plus build). Past the cap it says so once,
// with the count.
#if defined(SOS_BOARD_PLUS2) && SOS_BOARD_PLUS2
_Static_assert(MEMLIMIT_TAR_PATHS_DEFAULT == 16384u, "the Plus 2 W's tar default (#1171)");
#else
_Static_assert(MEMLIMIT_TAR_PATHS_DEFAULT == 4096u, "the Pico 2 W's tar default (#687)");
#endif
#define CAP         MEMLIMIT_TAR_PATHS_DEFAULT
#define CAP_BLOCKS  (CAP / 512)
TEST(xf_remembers_at_most_the_boards_default) {
    setup();
    static uint8_t a[(CAP + 300) * 1024];
    // Paths 1 to CAP (d, f0000 ... f<CAP-2>) are remembered, f<CAP-1> on not.
    char first[32], again[32], past[32], counts[64];
    snprintf(first, sizeof(first), "d/f%04u.txt", 10u);
    snprintf(again, sizeof(again), "d/F%04u.TXT", CAP - 96);
    snprintf(past, sizeof(past), "d/f%04u.txt", CAP + 2);
    const char *const more[] = {first, again, past};
    size_t n = many_files(a, sizeof(a), CAP + 4, more, 3);
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    CHECK_NOT("too many names");
    snprintf(counts, sizeof(counts), "%u files, 1 directories, 0 skipped: ", CAP + 7);
    CHECK_HAS(counts);
    char again_path[48];
    snprintf(again_path, sizeof(again_path), "/out/%s", again);
    CHECK(card_text(again_path, "x"));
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
    // CAP_BLOCKS, not one more. Not to the byte: glibc's malloc rounds a block up by 16 bytes when
    // what is left of the chunk it reuses is too small to split (hash_block()).
    size_t expected = files_most - hash_block() + CAP_BLOCKS * hash_block();
    CHECK(most + 512 >= expected && most <= expected + 512);
    check_released();
}

// A directory this run made and can't remember is found again when its parent is one it does
// remember; a file there is still in the way.
TEST(xf_finds_a_directory_it_no_longer_remembers) {
    setup();                                    // the job's own size, with one block of hashes
    static uint8_t a[600 * 1024];
    size_t n = many_files(a, sizeof(a), 1, NULL, 0);
    card_add("/one.tar", false, a, n);
    card_mk("/o1", true, "", 0);
    tick = 20000;                               // a piece of work a step: the job is seen whole
    run("tar xf /one.tar -C /o1");
    tick = 1000;
    size_t job = files_most - hash_block();
    check_released();

    setup();                                    // room for the job and one block, not two
    heap_counts = true;
    heap_free_now = job + 64 * 1024 + 4096 + 2048;
    // d and f0000 ... f0510 are remembered, the rest not.
    static const char *const more[] = {"d/x/a.txt", "d/y.txt", "d/x/b.txt", "d/y.txt/z"};
    n = many_files(a, sizeof(a), 511, more, 4);
    card_add("/m.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /m.tar -C /out");
    CHECK_NOT("too many names");
    CHECK_HAS("tar: d/y.txt/z: a file is in the way of its directory\n");
    CHECK_HAS("514 files, 2 directories, 1 skipped: ");
    CHECK(card_text("/out/d/x/a.txt", "x"));
    CHECK(card_text("/out/d/x/b.txt", "x"));
    check_released();
}

// On a busy heap a block that would leave less than HEAP_KEEP free isn't taken: the run goes
// on, and files past what it remembers are replaced as any other.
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
    CHECK_NOT("too many names");                // tar replaces, remembered or not
    CHECK_HAS("1103 files, 1 directories, 0 skipped: ");
    CHECK(card_text("/out/d/F1050.TXT", "x"));
    CHECK(files_most <= job + 2 * hash_block() + 512);    // two blocks, never a third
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
    CHECK_HAS("4103 files, 1 directories, 0 skipped: ");
    CHECK(card_text("/out/d/F4000.TXT", "x"));
    // A ninth block. At least its 4096 bytes each: what hash_block() finds is a little more, and
    // not the same each time under glibc's malloc (it may get a freed chunk not worth splitting).
    CHECK(files_most >= job + 9 * 4096);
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
    CHECK_NOT("too many names");                            // tar replaces, remembered or not
    CHECK_HAS("1102 files, 1 directories, 0 skipped: ");
    CHECK(files_most <= job + 2 * hash_block() + 512);
    check_released();
    memlimit_reset();
}
#endif

#ifdef SOS_TAR_PSRAM
// --- over a PSRAM pool, as on the Plus 2 W (test_tar_psram; psram.md §7 phase 4) ----------------
//
// The jobs hold file handles and their buffers: FS_HEAP_FILES, HEAP_BULK on the Plus 2 W, so they
// go to the pool, and the start's check counts only what lands in SRAM (heap_bulk_sram()).

#define POOL (2u << 20)
static _Alignas(16) uint8_t region[POOL];
static void *fill[64];

static void fresh_pool(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

// Take all the pool will give, under HEAP_HEALTH; give it back with drain().
static void fill_pool(void) {
    for (int i = 0; i < 64 && psheap_largest_free(); i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free());
    CHECK_EQ(psheap_largest_free(), 0);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}

TEST(the_jobs_are_in_the_pool_and_not_counted_against_sram) {
    setup();
    card_put("/u.tar", "tar/ustar.tar");
    fresh_pool();
    size_t fb = heap_bulk_fallbacks();
    heap_free_now = 70 * 1024;              // under the job and HEAP_KEEP, were the job SRAM's
    static const char *const lines[] = {"tar tf u.tar", "tar xf u.tar -C /", "tar cf c.tar u.tar"};
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        run(lines[i]);
        CHECK_NOT("not enough memory");
        CHECK(files_most >= 12 * 1024);     // the job, in the pool
        CHECK(files_sram_most < 4 * 1024);
        CHECK_EQ(heap_bulk_fallbacks(), fb);
        check_released();
    }
    // A full pool: the job would land in SRAM, and the check counts it again.
    fill_pool();
    run("tar tf u.tar");
    CHECK_HAS("tar: not enough memory: needs ");
    heap_free_now = 300 * 1024;
    fb = heap_bulk_fallbacks();
    run("tar tf u.tar");
    CHECK_NOT("not enough memory");
    CHECK(files_sram_most >= 12 * 1024);    // the fallback, keeping the reserve
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    drain();
    check_released();
    psheap_reset_for_test();
}
#endif

// Modes and owners (docs/design/permissions.md §10): the archive records each entry's, and an
// extraction gives everything to whoever extracts, with the archive's bits under the mask.
static fs_stat_t mode_of(const char *path) {
    fs_stat_t st = { 0 };
    CHECK_EQ(fs_stat(&FS_SYSTEM, path, &st), FS_OK);
    return st;
}

// The header block of the archive's entry `name` (a short ustar name), or NULL.
static const uint8_t *header_of(const uint8_t *a, size_t len, const char *name) {
    for (size_t at = 0; at + 512 <= len; at += 512)
        if (!strcmp((const char *)a + at, name) && !memcmp(a + at + 257, "ustar", 5))
            return a + at;
    return NULL;
}

TEST(tar_keeps_modes_and_gives_files_to_the_extractor) {
    setup();
    CHECK(card_mk("/src", true, "", 0));
    CHECK(card_mk("/src/m", true, "", 0));
    CHECK(card_mk("/src/m/plain", false, "a", 1));
    CHECK(card_mk("/src/m/script", false, "b", 1));
    CHECK(card_mk("/src/m/secret", false, "c", 1));
    CHECK(card_mk("/src/m/wide", false, "d", 1));
    CHECK(card_mk("/src/m/priv", true, "", 0));
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/src/m/script", 0755), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/src/m/secret", 0600), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/src/m/wide", 0777), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/src/m/priv", 0700), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/src/m/secret", 1000, 1000), FS_OK);
    run("tar cf /a.tar -C /src m");
    size_t len = 0;
    const uint8_t *a = card_data("/a.tar", &len);
    CHECK(a != NULL);
    const uint8_t *h = a ? header_of(a, len, "m/secret") : NULL;
    CHECK(h && !memcmp(h + 100, "0000600", 8) && !memcmp(h + 108, "0001750", 8) &&
          !memcmp(h + 116, "0001750", 8));             // mode, uid 1000, gid 1000 (octal)
    h = a ? header_of(a, len, "m/wide") : NULL;
    CHECK(h && !memcmp(h + 100, "0000777", 8));
    h = a ? header_of(a, len, "m/priv/") : NULL;
    CHECK(h && !memcmp(h + 100, "0000700", 8));
    // Extracted by bob (1001), over SSH.
    CHECK(card_mk("/out", true, "", 0));
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/out", 1001, 1001), FS_OK);
    sh.io = &io_ssh;
    sh.login_uid = 1001;
    run("tar xf /a.tar -C /out");
    CHECK_HAS("4 files, 2 directories, 0 skipped: ");
    static const struct { const char *path; unsigned mode; } want[] = {
        { "/out/m", 0755 }, { "/out/m/plain", 0644 }, { "/out/m/script", 0755 },
        { "/out/m/secret", 0600 }, { "/out/m/wide", 0755 }, { "/out/m/priv", 0700 },
    };
    for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
        fs_stat_t st = mode_of(want[i].path);
        CHECK_EQ(st.mode, want[i].mode);
        CHECK_EQ(st.uid, 1001);
        CHECK_EQ(st.gid, 1001);
        if (st.mode != want[i].mode || st.uid != 1001)
            fprintf(stderr, "  %s: %o %u\n", want[i].path, st.mode, st.uid);
    }
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    check_released();
}

// A crafted archive: a file at 06777 and a directory at 01777 lose set-uid and set-gid, the
// directory keeps the sticky bit and the file doesn't get one; a directory at 0500 is filled
// first and given its mode at the end; one that was there and is the extractor's is narrowed to
// its entry's bits, never widened, and another's is left as it was.
TEST(xf_strips_set_id_and_keeps_sticky_on_directories_only) {
    static uint8_t a[16 << 10];
    size_t n = 0;
    n += tarw_header_owned(a + n, "m", true, 0, 1700000000, 01777, 0, 0);
    n += tarw_header_owned(a + n, "m/suid", false, 1, 1700000000, 06777, 0, 0);
    memcpy(a + n, "x", 1);
    memset(a + n + 1, 0, tarw_pad(1));
    n += 1 + tarw_pad(1);
    n += tarw_header_owned(a + n, "m/sticky", false, 1, 1700000000, 01644, 0, 0);
    memcpy(a + n, "y", 1);
    memset(a + n + 1, 0, tarw_pad(1));
    n += 1 + tarw_pad(1);
    n += tarw_header_owned(a + n, "ro", true, 0, 1700000000, 0500, 0, 0);
    n += tarw_header_owned(a + n, "ro/f", false, 1, 1700000000, 0644, 0, 0);
    memcpy(a + n, "z", 1);
    memset(a + n + 1, 0, tarw_pad(1));
    n += 1 + tarw_pad(1);
    n += tarw_header_owned(a + n, "mine", true, 0, 1700000000, 06751, 0, 0);
    n += tarw_header_owned(a + n, "theirs", true, 0, 1700000000, 0700, 0, 0);
    size_t end = (size_t)tarw_end(n);
    memset(a + n, 0, end);
    n += end;
    setup();
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    card_add("/out/mine", true, "", 0);
    card_add("/out/theirs", true, "", 0);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/out/theirs", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/out/mine", 0775), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/out/theirs", 0755), FS_OK);
    run("tar xf /a.tar -C /out");                  // as root: everything it makes is uid 0's
    CHECK_HAS("3 files, 2 directories, 0 skipped: ");
    CHECK_EQ(mode_of("/out/m").mode, 01755);       // sticky kept, under the mask
    CHECK_EQ(mode_of("/out/m/suid").mode, 0755);   // no set-uid, no set-gid
    CHECK_EQ(mode_of("/out/m/sticky").mode, 0644); // no sticky bit on a file
    CHECK_EQ(mode_of("/out/ro").mode, 0500);       // its mode at the end: its file went in first
    CHECK(card_has("/out/ro/f"));
    CHECK_EQ(mode_of("/out/mine").mode, 0751);     // narrowed: 0775 & 0751, no set-id
    CHECK_EQ(mode_of("/out/theirs").mode, 0755);   // another's: left
    check_released();
}

// Past the directories kept for the end (the pool of dates is full), a directory's mode is set
// at once only if it keeps the owner's rwx: a 0500 one stays private (0700) so that its own file
// goes in.
TEST(xf_past_the_kept_directories_a_mode_that_shuts_the_owner_out_waits_for_nothing) {
    static uint8_t a[128 << 10];
    size_t n = 0;
    for (unsigned k = 0; k < POOL_FILL; k++)
        n += tarw_header_owned(a + n, pool_name(k), true, 0, 1700000000, 0755, 0, 0);
    n += tarw_header_owned(a + n, "ro", true, 0, 1700000000, 0500, 0, 0);
    n += tarw_header_owned(a + n, "ro/f", false, 1, 1700000000, 0644, 0, 0);
    memcpy(a + n, "z", 1);
    memset(a + n + 1, 0, tarw_pad(1));
    n += 1 + tarw_pad(1);
    n += tarw_header_owned(a + n, "wide", true, 0, 1700000000, 0750, 0, 0);
    size_t end = (size_t)tarw_end(n);
    memset(a + n, 0, end);
    n += end;
    setup();
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("1 files, 34 directories, 0 skipped: ");
    CHECK(card_has("/out/ro/f"));                  // it was let in
    CHECK_EQ(mode_of("/out/ro").mode, 0700);       // private, not 0500
    CHECK_EQ(mode_of("/out/wide").mode, 0750);     // keeps the owner's rwx: set now
    char last[280];
    snprintf(last, sizeof(last), "/out/%s", pool_name(POOL_FILL - 1));
    CHECK_EQ(mode_of(last).mode, 0755);
    check_released();
}

// --- paths past 255 bytes (#1427) ---------------------------------------------------------------

// Names for an archive extracted into /out, whose paths there come to the card's limit:
//   <200 a>                    a directory
//   <200 a>/<200 b>            a directory, at 406 bytes
//   <200 a>/<200 b>/<104 f>    a file at 511 bytes, the longest path the card takes
//   <200 a>/<200 b>/<104 e>    a directory at 511
//   <200 a>/<200 b>/<105 x>    a file that would be at 512
typedef struct {
    char a[204], b[408], file[512], empty[512], over[512];
} deep_t;

static void deep_names(deep_t *d) {
    memset(d, 0, sizeof(*d));
    memset(d->a, 'a', 200);
    snprintf(d->b, sizeof(d->b), "%s/", d->a);
    memset(d->b + 201, 'b', 200);
    snprintf(d->file, sizeof(d->file), "%s/", d->b);
    memset(d->file + 402, 'f', 104);
    snprintf(d->empty, sizeof(d->empty), "%s/", d->b);
    memset(d->empty + 402, 'e', 104);
    snprintf(d->over, sizeof(d->over), "%s/", d->b);
    memset(d->over + 402, 'x', 105);
    CHECK_EQ(strlen("/out/") + strlen(d->file), 511);
    CHECK_EQ(strlen("/out/") + strlen(d->over), 512);
}

// "/out/<name>", until the next call.
static const char *in_out(const char *name) {
    static char path[600];
    snprintf(path, sizeof(path), "/out/%s", name);
    return path;
}

// A file's header and data into a[], at *n.
static void put_file(uint8_t *a, size_t *n, const char *name, const char *text, int64_t mtime,
                     unsigned mode) {
    size_t size = strlen(text);
    size_t head = tarw_header_owned(a + *n, name, false, size, mtime, mode, 0, 0);
    CHECK(head > 0);
    *n += head;
    memcpy(a + *n, text, size);
    memset(a + *n + size, 0, tarw_pad(size));
    *n += size + tarw_pad(size);
}

static void put_dir(uint8_t *a, size_t *n, const char *name, int64_t mtime, unsigned mode) {
    size_t head = tarw_header_owned(a + *n, name, true, 0, mtime, mode, 0, 0);
    CHECK(head > 0);
    *n += head;
}

static size_t put_end(uint8_t *a, size_t n) {
    size_t end = (size_t)tarw_end(n);
    memset(a + n, 0, end);
    return n + end;
}

// What GNU tar 1.35 does with what is there, run as a user on a PC, and SOS the same:
//   a file over a file: the old one removed, a new one made (status 0); -k: kept, "Cannot
//     open: File exists", status 2, the other entries extracted
//   a directory that exists: merged, its contents kept, 0; with -k too, its mode left
//   a directory over a file with -k: the file kept, 0
//   a file over an empty directory: the file, 0. Over one with something in it: 2
//   a directory over a file: the directory, 0
//   a read-only file: replaced, with the archive's mode, 0
//   in a directory one can't write: 2, the old file kept
//   a name twice in the archive: the later one, 0; -k: the first, 2
// Where SOS differs, on purpose: an existing directory's mode is only ever narrowed (GNU sets
// the archive's); a file that a command has open stays ("in use"), where GNU leaves the reader
// the old one; and -k with a file where a directory goes fails (GNU: 0, the file kept).
TEST(x_over_what_is_there_as_gnu_tar) {
    static uint8_t a[32 << 10];
    size_t n = 0;
    put_dir(a, &n, "x", T_ARC, 0750);
    put_file(a, &n, "x/n", "n", T_ARC, 0644);
    put_file(a, &n, "f", "new", T_ARC, 0640);
    put_file(a, &n, "e", "file", T_ARC, 0644);
    put_dir(a, &n, "d", T_ARC, 0755);
    put_file(a, &n, "two", "one", T_ARC, 0644);
    put_file(a, &n, "two", "second", T_ARC, 0644);
    n = put_end(a, n);
    for (int keep = 0; keep < 2; keep++) {
        setup();
        card_add("/a.tar", false, a, n);
        card_add("/out", true, "", 0);
        card_add("/out/x", true, "", 0);
        card_add("/out/x/o", false, "o", 1);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/out/x", 0700), FS_OK);
        card_add("/out/f", false, "old", 3);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/out/f", 0400), FS_OK);
        card_add("/out/e", true, "", 0);
        card_add("/out/d", false, "was", 3);
        failed_calls = 0;
        run(keep ? "tar xkf /a.tar -C /out" : "tar xf /a.tar -C /out");
        CHECK(card_text("/out/x/o", "o") && card_text("/out/x/n", "n"));
        CHECK_EQ(mode_of("/out/x").mode, 0700);
        CHECK_EQ(failed_calls, keep);
        CHECK(!card_has_part());
        if (keep) {
            CHECK_HAS("tar: f: exists, kept (-k)\n");
            CHECK_HAS("tar: e: is a directory\n");
            CHECK_HAS("tar: d/: exists, kept (-k)\n");
            CHECK_HAS("tar: two: exists, kept (-k)\n");
            CHECK(card_text("/out/f", "old") && card_dir("/out/e") && card_text("/out/d", "was"));
            CHECK(card_text("/out/two", "one"));
        } else {
            CHECK(card_text("/out/f", "new") && card_text("/out/e", "file") && card_dir("/out/d"));
            CHECK_EQ(mode_of("/out/f").mode, 0640);
            CHECK(card_text("/out/two", "second"));
        }
        check_released();
    }
    // A directory with something in it stays, and so does a file where one may not be written.
    setup();
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    card_add("/out/e", true, "", 0);
    card_add("/out/e/k", false, "k", 1);
    failed_calls = 0;
    run("tar xf /a.tar -C /out");
    CHECK_HAS("tar: e: directory not empty\n");
    CHECK(card_text("/out/e/k", "k") && card_text("/out/f", "new"));
    CHECK_EQ(failed_calls, 1);
    CHECK(!card_has_part());
    check_released();
    // An empty directory somebody works in stays, and a rename that fails for another reason
    // removes nothing.
    for (int io = 0; io < 2; io++) {
        setup();
        card_add("/a.tar", false, a, n);
        card_add("/out", true, "", 0);
        card_add("/out/e", true, "", 0);
        if (io)
            fs_mem_fail(FS_MEM_RENAME, 3, FS_IO);       // e's: after x/n's and f's
        else
            strcpy(sh.cwd, "/out/e");
        failed_calls = 0;
        run("tar xf /a.tar -C /out");
        fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
        strcpy(sh.cwd, "/");
        CHECK(card_dir("/out/e"));
        CHECK_EQ(failed_calls, 1);
        CHECK(!card_has_part());
        if (!io)
            CHECK_HAS("tar: e: is the current directory or above it\n");
        check_released();
    }
    // Another user's file, in a directory one may write: replaced, and one's own. In one that
    // may not be written: kept.
    for (int writable = 0; writable < 2; writable++) {
        setup();
        card_add("/a.tar", false, a, n);
        card_add("/out", true, "", 0);
        card_add("/out/f", false, "old", 3);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/a.tar", 0644), FS_OK);
        if (writable)
            CHECK_EQ(fs_set_owner(&FS_ROOT, "/out", 1000, 1000), FS_OK);
        sh.io = &io_ssh;
        sh.login_uid = 1000;
        failed_calls = 0;
        run("tar xf /a.tar -C /out");
        sh.io = &io_console;
        sh.login_uid = SHELL_UID_ROOT;
        CHECK(card_text("/out/f", writable ? "new" : "old"));
        CHECK_EQ(mode_of("/out/f").uid, writable ? 1000 : 0);
        CHECK_EQ(failed_calls, !writable);
        CHECK(!card_has_part());
        check_released();
    }
}

// A stopped run is not stepped again: its last pass gives the first 16 directories that wait
// (EXTRACT_STOP_DIRS, in the archive's order) their date and mode, two calls to the card each,
// the watchdog fed between them. The others stay as they were made, private and with the time
// of extraction; one whose mode takes a right from the owner (0500, 0000; 0550 and 01500 with
// their other bits) gets that mode, in one call, and no date. The log says how many were left,
// once (#1748).
//
// `n` directories "<prefix>NNN" with dates T_ARC + 2k and mode 0750, then a file; `narrow` lists
// the ones with another mode (index, mode; ended by a mode over 07777). The run is stopped once
// the last directory is made.
typedef struct {
    unsigned at, mode;
} stop_dir_t;

static const char *stop_name(const char *prefix, unsigned k) {
    static char name[40];
    snprintf(name, sizeof(name), "%s%03u", prefix, k);
    return name;
}

static unsigned stop_mode(const stop_dir_t *narrow, unsigned k) {
    for (; narrow->mode <= 07777; narrow++)
        if (narrow->at == k)
            return narrow->mode;
    return 0750;
}

static void stop_run(const char *prefix, unsigned n, const stop_dir_t *narrow) {
    static uint8_t a[256 << 10];
    static char last[64];
    size_t len = 0;
    for (unsigned k = 0; k < n; k++)
        put_dir(a, &len, stop_name(prefix, k), T_ARC + 2 * k, stop_mode(narrow, k));
    put_file(a, &len, "f", "x", T_ARC, 0644);
    len = put_end(a, len);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    snprintf(last, sizeof(last), "/out/%s", stop_name(prefix, n - 1));
    cancel_at = last;
    tick = 20000;                           // a piece of work a step
    run("tar xf /a.tar -C /out");
    CHECK_HAS("stopped: Ctrl-C\n");
    CHECK(!card_has("/out/f"));
    CHECK(!card_has_part());
}

// What the stop left of those directories: the first 16 as the archive has them, the others
// private with the time of the run, unless the archive's mode is narrower for the owner.
static void stop_check(const char *prefix, unsigned n, const stop_dir_t *narrow) {
    for (unsigned k = 0; k < n; k++) {
        char path[64];
        snprintf(path, sizeof(path), "/out/%s", stop_name(prefix, k));
        unsigned mode = stop_mode(narrow, k);
        bool whole = k < EXTRACT_STOP_DIRS;
        CHECK_EQ(card_mtime(path), whole ? T_ARC + 2 * k : T_NOW);
        CHECK_EQ(mode_of(path).mode, whole || (mode & 0700) != 0700 ? mode : 0700);
    }
}

TEST(xf_stopped_dates_sixteen_directories_and_leaves_the_rest_as_made) {
    static const stop_dir_t narrow[] = {{3, 0500}, {20, 0500}, {21, 0000}, {22, 0700}, {23, 0755},
                                        {24, 0550}, {25, 01500}, {0, 010000}};
    stop_run("k", 40, narrow);
    CHECK_HAS("0 files, 40 directories, 0 skipped: ");
    stop_check("k", 40, narrow);
    CHECK_EQ(stop_times, EXTRACT_STOP_DIRS);
    CHECK_EQ(stop_modes, EXTRACT_STOP_DIRS + 4);    // and the four past them that are narrower
    CHECK_EQ(stop_looks, EXTRACT_STOP_DIRS + 4);    // one look for each of the twenty
    CHECK(feeds >= EXTRACT_STOP_DIRS + 4);
    CHECK_EQ(log_lines, LOGGED(2));                 // what was left, and the summary
    CHECK(NO_LOG || !strcmp(log_first, "tar: stopped: 24 directories keep the time of extraction; they stay "
                             "as they were made, or have the archive's mode where it is narrower"));
    check_released();
}

// A directory made on the way to a file in it is made as any directory, 0755, and gets its date
// and mode from its own entry when that comes later. At a clean end it has the entry's mode,
// whichever: 0700 too. At a stop, past the first 16 that wait, it stays 0755 only where the
// entry's mode has all of that; with a mode that lacks a bit of it (0750, 0711, 0700, 0500) it
// gets the entry's, in one call. A later entry for a directory doesn't change how it was made:
// "w5" (on the way, then 0755, then 0750) is set, "p0" (by its entry, then 0711) stays private.
static const struct {
    const char *name;
    unsigned mode, stopped;         // the entry's; what a stop past the 16 leaves
} way_dirs[] = {
    {"w0", 0750, 0750}, {"w1", 0711, 0711}, {"w2", 0700, 0700}, {"w3", 0755, 0755},
    {"w4", 0500, 0500}, {"w5", 0755, 0755}, {"w5", 0750, 0750}, {"p0", 0750, 0700},
    {"p0", 0711, 0700}, {"p1", 0755, 0700}, {"z", 0750, 0700},
};
#define WAY_DIRS (sizeof(way_dirs) / sizeof(way_dirs[0]))
#define WAY_MADE 6                  // w0 to w5: made on the way

static void way_setup(bool sixteen_first) {
    static uint8_t a[64 << 10];
    char name[16];
    size_t len = 0;
    for (unsigned k = 0; sixteen_first && k < EXTRACT_STOP_DIRS; k++)
        put_dir(a, &len, stop_name("k", k), T_ARC + 2 * k, 0750);
    for (unsigned k = 0; k < WAY_MADE; k++) {
        snprintf(name, sizeof(name), "w%u/f", k);
        put_file(a, &len, name, "x", T_ARC, 0600);      // a private file: no mode to set
    }
    for (unsigned k = 0; k < WAY_DIRS; k++)
        put_dir(a, &len, way_dirs[k].name, T_ARC + 100, way_dirs[k].mode);
    put_file(a, &len, "f", "x", T_ARC, 0600);
    len = put_end(a, len);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    tick = 20000;                           // a piece of work a step
}

TEST(xf_gives_a_directory_made_on_the_way_its_entrys_mode) {
    char path[16];
    way_setup(false);
    unsigned modes = fs_mem_calls(FS_MEM_SET_MODE);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("7 files, 9 directories, 0 skipped: ");
    for (unsigned k = 0; k < WAY_DIRS; k++) {
        bool last = k + 1 == WAY_DIRS || strcmp(way_dirs[k].name, way_dirs[k + 1].name);
        snprintf(path, sizeof(path), "/out/%s", way_dirs[k].name);
        if (last) {
            CHECK_EQ(mode_of(path).mode, way_dirs[k].mode);
            CHECK_EQ(card_mtime(path), T_ARC + 100);
        }
    }
    // A mode it was made with is not set again: w3's 0755; all the others are.
    CHECK_EQ(fs_mem_calls(FS_MEM_SET_MODE) - modes, 8);
    check_released();

    way_setup(true);
    cancel_at = "/out/z";
    run("tar xf /a.tar -C /out");
    CHECK_HAS("6 files, 25 directories, 0 skipped: ");
    CHECK_HAS("stopped: Ctrl-C\n");
    for (unsigned k = 0; k < WAY_DIRS; k++) {
        bool last = k + 1 == WAY_DIRS || strcmp(way_dirs[k].name, way_dirs[k + 1].name);
        snprintf(path, sizeof(path), "/out/%s", way_dirs[k].name);
        if (last) {
            CHECK_EQ(mode_of(path).mode, way_dirs[k].stopped);
            CHECK_EQ(card_mtime(path), T_NOW);
        }
    }
    CHECK_EQ(mode_of("/out/k015").mode, 0750);
    CHECK_EQ(card_mtime("/out/k015"), T_ARC + 30);
    CHECK_EQ(stop_times, EXTRACT_STOP_DIRS);
    CHECK_EQ(stop_modes, EXTRACT_STOP_DIRS + 5);    // w0, w1, w2, w4, w5
    CHECK_EQ(stop_looks, EXTRACT_STOP_DIRS + 5);
    CHECK(NO_LOG || strstr(log_first, "tar: stopped: 9 directories keep the time of extraction; ") != NULL);
    check_released();
}

// --- the same directory at the end ---------------------------------------------------------------

// What the hook put under a directory's name is as the hook left it.
static void check_other(const char *path, bool dir) {
    fs_stat_t st = mode_of(path);
    CHECK_EQ(st.kind, dir ? FS_KIND_DIR : FS_KIND_FILE);
    CHECK_EQ(st.mode, OTHER_MODE);
    CHECK_EQ(st.uid, OTHER_UID);
    CHECK_EQ(st.mtime.sec, T_OTHER);
    if (!dir)
        CHECK(card_text(path, "other"));
}

// The run as the user 1001, over SSH, into a target they own, from an archive they may read.
static void as_user(void) {
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/a.tar", 0644), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/out", 1001, 1001), FS_OK);
    sh.io = &io_ssh;
    sh.login_uid = 1001;
}

#define OTHER_LINE "tar: a directory is no longer the one this run made: its date and mode are " \
                   "left as they are"

// The end gives a directory its date and mode only if the name still leads to the directory the
// run made. Two of four are moved away during the run, or removed, and something else is under
// their names, another directory or a file: those keep their own mode, owner and date, the two
// moved away stay as they were made, the other two are finished as always, and the log says it
// once. The same for root and for a user.
TEST(xf_finishes_only_the_directory_it_made) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_dir(a, &len, "a", T_ARC + 2, 0750);
    put_dir(a, &len, "b", T_ARC + 4, 0750);
    put_dir(a, &len, "c", T_ARC + 6, 0750);
    put_dir(a, &len, "d", T_ARC + 8, 0750);
    put_dir(a, &len, "then", T_ARC + 10, 0700);
    put_file(a, &len, "f", "x", T_ARC, 0600);
    len = put_end(a, len);
    for (unsigned user = 0; user < 2; user++) {
        for (gone_as_t as = OTHER_DIR; as <= REMADE_FILE; as++) {
            bool dir = as == OTHER_DIR || as == REMADE_DIR, away = as <= OTHER_FILE;
            setup();
            card_add("/a.tar", false, a, len);
            card_add("/out", true, "", 0);
            if (user)
                as_user();
            gone_when = "/out/then";
            gone_dir[0] = "/out/b";
            gone_dir[1] = "/out/d";
            gone_as = as;
            tick = 20000;                   // a piece of work a step
            failed_calls = 0;
            run("tar xf /a.tar -C /out");
            CHECK_HAS("1 files, 5 directories, 0 skipped: ");
            CHECK_EQ(failed_calls, 0);      // the run is not a failed one
            check_other("/out/b", dir);
            check_other("/out/d", dir);
            CHECK_EQ(mode_of("/out/a").mode, 0750);
            CHECK_EQ(card_mtime("/out/a"), T_ARC + 2);
            CHECK_EQ(mode_of("/out/c").mode, 0750);
            CHECK_EQ(card_mtime("/out/c"), T_ARC + 6);
            CHECK_EQ(away ? mode_of("/away0").mode : 0700, 0700);
            CHECK_EQ(away ? card_mtime("/away0") : T_NOW, T_NOW);
            CHECK_EQ(away ? mode_of("/away1").mode : 0700, 0700);
            CHECK_EQ(log_lines, LOGGED(2));         // once, and the summary
            CHECK(NO_LOG || !strcmp(log_first, OTHER_LINE));
            check_released();
        }
    }
}

// A second entry for a directory leaves its record with the identity it has: the directory the
// run made. Here another directory has the name when the second entry comes; it is left as it
// is at the end.
TEST(xf_keeps_the_identity_of_the_directory_it_made_when_its_entry_comes_again) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_dir(a, &len, "b", T_ARC + 4, 0750);
    put_dir(a, &len, "then", T_ARC + 10, 0700);
    put_dir(a, &len, "b", T_ARC + 6, 0755);
    len = put_end(a, len);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    gone_when = "/out/then";
    gone_dir[0] = "/out/b";
    gone_as = OTHER_DIR;
    tick = 20000;
    run("tar xf /a.tar -C /out");
    CHECK_HAS("0 files, 2 directories, 0 skipped: ");
    check_other("/out/b", true);
    CHECK_EQ(mode_of("/away0").mode, 0700);
    CHECK_EQ(log_lines, LOGGED(2));
    CHECK(NO_LOG || !strcmp(log_first, OTHER_LINE));
    check_released();
}

// At a stop too: one of the first 16 that wait and one past them whose mode the stop would set
// (0500) are no longer the directories the run made. Both are left as they are, and the others
// get what a stop gives them.
TEST(xf_stopped_finishes_only_the_directories_it_made) {
    static const stop_dir_t narrow[] = {{20, 0500}, {21, 0500}, {0, 010000}};
    enum { N = 40 };
    static uint8_t a[64 << 10];
    size_t len = 0;
    for (unsigned k = 0; k < N; k++)
        put_dir(a, &len, stop_name("k", k), T_ARC + 2 * k, stop_mode(narrow, k));
    put_dir(a, &len, "then", T_ARC, 0700);
    put_dir(a, &len, "last", T_ARC, 0700);
    put_file(a, &len, "f", "x", T_ARC, 0600);
    len = put_end(a, len);
    for (unsigned user = 0; user < 2; user++) {
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        if (user)
            as_user();
        gone_when = "/out/then";
        gone_dir[0] = "/out/k003";
        gone_dir[1] = "/out/k020";
        gone_as = OTHER_DIR;
        cancel_at = "/out/last";
        tick = 20000;
        run("tar xf /a.tar -C /out");
        CHECK_HAS("stopped: Ctrl-C\n");
        check_other("/out/k003", true);
        check_other("/out/k020", true);
        for (unsigned k = 0; k < N; k++) {
            char path[16];
            snprintf(path, sizeof(path), "/out/%.8s", stop_name("k", k));
            if (k == 3 || k == 20)
                continue;
            CHECK_EQ(card_mtime(path), k < EXTRACT_STOP_DIRS ? T_ARC + 2 * k : T_NOW);
            CHECK_EQ(mode_of(path).mode, k < EXTRACT_STOP_DIRS ? 0750 : k == 21 ? 0500 : 0700);
        }
        CHECK_EQ(mode_of("/away0").mode, 0700);
        CHECK_EQ(mode_of("/away1").mode, 0700);
        // Sixteen looks and the two past them; the date and the mode of fifteen, and one mode.
        CHECK_EQ(stop_looks, EXTRACT_STOP_DIRS + 2);
        CHECK_EQ(stop_times, EXTRACT_STOP_DIRS - 1);
        CHECK_EQ(stop_modes, EXTRACT_STOP_DIRS - 1 + 1);
        CHECK_EQ(log_lines, LOGGED(3));             // that line once, what the stop left, the summary
        CHECK(NO_LOG || !strcmp(log_first, OTHER_LINE));
        check_released();
    }
}

// A directory made on the way to a file is remembered by its path with its identity, so its own
// entry, when it comes, is that directory's only while the name still leads to it. Here the
// name leads to another directory before the entry comes, moved in or made anew: the entry
// takes that one as a directory that was there before the run. It keeps its date, and its mode
// where its owner is another; one whose owner is the extractor is narrowed to the bits the entry
// allows, as any directory that was there. The directory the run made, where it was moved to,
// stays as it was made. Nothing is logged: no directory of the run's was to finish there.
TEST(xf_takes_an_entry_for_a_directory_made_on_the_way_only_with_its_identity) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_file(a, &len, "w/f", "x", T_ARC, 0600);
    put_dir(a, &len, "then", T_ARC, 0700);
    put_dir(a, &len, "w", T_ARC + 100, 0750);
    len = put_end(a, len);
    for (unsigned which = 0; which < 8; which++) {
        bool user = which & 1, own = which & 2, anew = which & 4;
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        if (user)
            as_user();
        gone_when = "/out/then";
        gone_dir[0] = "/out/w";
        gone_as = anew ? REMADE_DIR : OTHER_DIR;
        if (own)
            gone_uid = user ? 1001 : 0;
        tick = 20000;
        failed_calls = 0;
        run("tar xf /a.tar -C /out");
        sh.io = &io_console;
        sh.login_uid = SHELL_UID_ROOT;
        CHECK_HAS("1 files, 2 directories, 0 skipped: ");
        CHECK(!gone_when);
        CHECK_EQ(failed_calls, 0);
        fs_stat_t st = mode_of("/out/w");
        CHECK_EQ(st.kind, FS_KIND_DIR);
        CHECK_EQ(st.uid, gone_uid);
        CHECK_EQ(st.mode, own ? OTHER_MODE & 0750 : OTHER_MODE);
        CHECK_EQ(st.mtime.sec, T_OTHER);
        if (!anew) {
            CHECK_EQ(mode_of("/away0").mode, 0755);
            CHECK_EQ(card_mtime("/away0"), T_NOW);
        }
        CHECK_EQ(mode_of("/out/then").mode, 0700);
        CHECK_EQ(card_mtime("/out/then"), T_ARC);
        CHECK_EQ(log_lines, LOGGED(1));             // the summary
        check_released();
    }
}

// The run asks a made directory's identity as it makes it, in that same pass. So when the name
// leads to another directory from the very next step on, the directory remembered is the one
// made: the file goes where the name leads, and the entry that comes for the name takes what
// is there as a directory from before the run. It keeps its owner and mode, and the directory
// the run made, where it was moved to, stays as it was made.
TEST(xf_asks_a_made_directorys_identity_as_it_makes_it) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_file(a, &len, "w/f", "x", T_ARC, 0600);
    put_dir(a, &len, "w", T_ARC + 100, 0750);
    len = put_end(a, len);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    gone_when = "/out/w";                   // before the step after the one that made it
    gone_dir[0] = "/out/w";
    gone_as = OTHER_DIR;
    tick = 20000;
    run("tar xf /a.tar -C /out");
    CHECK_HAS("1 files, 1 directories, 0 skipped: ");
    CHECK(!gone_when);
    fs_stat_t st = mode_of("/out/w");
    CHECK_EQ(st.kind, FS_KIND_DIR);
    CHECK_EQ(st.uid, OTHER_UID);
    CHECK_EQ(st.mode, OTHER_MODE);
    CHECK(st.mtime.sec != T_ARC + 100);
    CHECK(card_text("/out/w/f", "x"));
    CHECK_EQ(mode_of("/away0").mode, 0755);
    CHECK_EQ(log_lines, LOGGED(1));                 // the summary
    check_released();
}

// The line is also for a directory that is not there any more: its name gone, the directory
// above it gone, or the name above it leading to a file by then. p is made on the way to p/f,
// a directory with an entry; nothing of p/f is left to finish, the log says so once, and the
// rest is finished as always.
TEST(xf_says_once_that_a_directory_it_made_is_gone) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_dir(a, &len, "p/f", T_ARC + 2, 0750);
    put_dir(a, &len, "then", T_ARC + 4, 0750);
    len = put_end(a, len);
    for (unsigned which = 0; which < 3; which++) {
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        gone_when = "/out/then";
        gone_dir[0] = which ? "/out/p" : "/out/p/f";    // the name; the one above it; a file there
        gone_as = which == 2 ? REMADE_FILE : GONE;
        tick = 20000;
        failed_calls = 0;
        run("tar xf /a.tar -C /out");
        CHECK_HAS("0 files, 3 directories, 0 skipped: ");
        CHECK(!gone_when);
        CHECK(!card_has("/out/p/f"));
        CHECK_EQ(card_has("/out/p"), which != 1);
        if (which == 2)
            check_other("/out/p", false);
        CHECK_EQ(mode_of("/out/then").mode, 0750);
        CHECK_EQ(card_mtime("/out/then"), T_ARC + 4);
        CHECK_EQ(log_lines, LOGGED(2));             // once, and the summary
        CHECK(NO_LOG || !strcmp(log_first, OTHER_LINE));
        check_released();
    }
}

// The log's line is for a directory found to be another one, or gone. A look the file layer
// refuses says nothing: a user's archive whose entries close a directory to its owner (0000,
// 0600) leaves what is in it as it was made, at a clean end and at a stop, as its date and mode
// were refused there before. As root nothing is refused, and all are finished.
TEST(xf_says_nothing_of_a_directory_it_may_not_look_at) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_dir(a, &len, "par0", T_ARC + 50, 0000);
    put_dir(a, &len, "par0/c", T_ARC + 60, 0750);
    put_dir(a, &len, "par6", T_ARC + 52, 0600);
    put_dir(a, &len, "par6/c", T_ARC + 62, 0750);
    put_dir(a, &len, "ok", T_ARC + 54, 0500);
    put_dir(a, &len, "ok/c", T_ARC + 64, 0750);
    put_dir(a, &len, "zlast", T_ARC + 110, 0755);
    put_file(a, &len, "zf", "x", T_ARC, 0600);
    len = put_end(a, len);
    for (unsigned which = 0; which < 4; which++) {
        bool user = which & 1, stop = which & 2;
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        if (user)
            as_user();
        if (stop)
            cancel_at = "/out/zlast";
        tick = 20000;
        run("tar xf /a.tar -C /out");
        sh.io = &io_console;
        sh.login_uid = SHELL_UID_ROOT;
        CHECK_EQ(log_lines, LOGGED(1));             // the summary
        CHECK(!strstr(log_first, "no longer"));
        CHECK_EQ(mode_of("/out/par0").mode, 0000);
        CHECK_EQ(mode_of("/out/par6").mode, 0600);
        CHECK_EQ(mode_of("/out/ok").mode, 0500);
        CHECK_EQ(mode_of("/out/par0/c").mode, user ? 0700 : 0750);
        CHECK_EQ(card_mtime("/out/par0/c"), user ? T_NOW : T_ARC + 60);
        CHECK_EQ(mode_of("/out/par6/c").mode, user ? 0700 : 0750);
        CHECK_EQ(card_mtime("/out/par6/c"), user ? T_NOW : T_ARC + 62);
        CHECK_EQ(mode_of("/out/ok/c").mode, 0750);
        CHECK_EQ(card_mtime("/out/ok/c"), T_ARC + 64);
        check_released();
    }
}

#ifndef SOS_EXT4_TWIN_TEST
// The header at `h` with a date field that can't be read, its checksum redone.
static void undate(uint8_t *h) {
    memset(h + 136, 'z', 11);
    memset(h + 148, ' ', 8);
    unsigned sum = 0;
    for (unsigned i = 0; i < 512; i++)
        sum += h[i];
    snprintf((char *)h + 148, 7, "%06o", sum);
    h[155] = ' ';
}

// With no room in the pool a directory gets its date and mode in the pass after the one that
// made it, or after the one its entry came in: also only if it is still the same directory.
// "late" is made by its entry and is another directory by the next pass; "w" was made on the
// way, and is another one in the pass after its entry.
TEST(xf_finishes_only_the_directory_it_made_when_the_pool_is_full) {
    static uint8_t a[128 << 10];
    for (unsigned which = 0; which < 2; which++) {
        size_t len = 0;
        for (unsigned k = 0; k < POOL_FILL; k++)
            put_dir(a, &len, pool_name(k), T_ARC, 0755);
        put_file(a, &len, "w/f", "x", T_ARC, 0600);
        put_dir(a, &len, which ? "w" : "late", T_ARC + 100, 0750);
        put_file(a, &len, "g", "x", T_ARC, 0600);
        len = put_end(a, len);
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        gone_as = OTHER_DIR;
        gone_dir[0] = which ? "/out/w" : "/out/late";
        if (which)                          // the pool's 32, w, and the call that finds w there
            gone_mkdirs = fs_mem_calls(FS_MEM_MKDIR) + 2 * POOL_FILL + 2;
        else
            gone_when = "/out/late";
        tick = 20000;
        unsigned times = fs_mem_calls(FS_MEM_SET_TIMES);
        run("tar xf /a.tar -C /out");
        CHECK_HAS(which ? "2 files, 33 directories, 0 skipped: " :
                          "2 files, 34 directories, 0 skipped: ");
        CHECK(!gone_when && !gone_mkdirs);
        check_other(gone_dir[0], true);
        CHECK_EQ(mode_of("/away0").mode, which ? 0755 : 0700);
        CHECK_EQ(card_mtime("/away0"), T_NOW);
        CHECK_EQ(fs_mem_calls(FS_MEM_SET_TIMES) - times, POOL_FILL);    // the pool's own
        CHECK_EQ(log_lines, LOGGED(3));             // no room, that line, the summary
        CHECK(NO_LOG || strstr(log_first, "tar: more directories than it keeps dates for") != NULL);
        check_released();
    }
}

// A stop in the step between a directory's entry and its date and mode (no room in the pool)
// finishes that directory in its one pass, and looks first there too: with another directory
// under the name by then, that one is left as it is.
TEST(xf_stopped_finishes_the_directory_under_way_only_if_it_is_the_one_it_made) {
    static uint8_t a[128 << 10];
    for (unsigned other = 0; other < 2; other++) {
        size_t len = 0;
        for (unsigned k = 0; k < POOL_FILL; k++)
            put_dir(a, &len, pool_name(k), T_ARC, 0755);
        put_dir(a, &len, "late", T_ARC + 100, 0750);
        put_file(a, &len, "g", "x", T_ARC, 0600);
        len = put_end(a, len);
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        if (other) {
            gone_as = OTHER_DIR;
            gone_dir[0] = "/out/late";
            gone_when = "/out/late";
        }
        cancel_at = "/out/late";            // the stop is the step after the one that made it
        tick = 20000;
        run("tar xf /a.tar -C /out");
        CHECK_HAS("stopped: Ctrl-C\n");
        CHECK(!card_has("/out/g"));
        if (other) {
            check_other("/out/late", true);
            CHECK_EQ(mode_of("/away0").mode, 0700);
            CHECK_EQ(card_mtime("/away0"), T_NOW);
        } else {
            CHECK_EQ(mode_of("/out/late").mode, 0750);
            CHECK_EQ(card_mtime("/out/late"), T_ARC + 100);
        }
        CHECK_EQ(stop_looks, 1 + POOL_FILL);    // the one under way, then the pool's
        CHECK_EQ(log_lines, LOGGED(other ? 3 : 2));     // no room, that line, the summary
        check_released();
    }
}

// A directory its own entry made when the pool had no room has no record, so it is remembered
// by its path with its identity, as one made on the way is: an entry that comes for it again
// is its own only while the name still leads to it. Then it gets the later entry's date and
// mode, as always. With another directory under the name by then, moved in or made anew, the
// entry takes that one as a directory that was there: it keeps its date and mode, and the
// directory the run made, where it was moved to, has what its first entry gave it.
TEST(xf_takes_a_later_entry_for_a_directory_made_with_no_room_only_with_its_identity) {
    static uint8_t a[128 << 10];
    static const gone_as_t as[] = {GONE, OTHER_DIR, REMADE_DIR};    // GONE: nothing happens
    for (unsigned which = 0; which < 3; which++) {
        size_t len = 0;
        for (unsigned k = 0; k < POOL_FILL; k++)
            put_dir(a, &len, pool_name(k), T_ARC, 0755);
        put_dir(a, &len, "late", T_ARC + 100, 0750);
        put_file(a, &len, "g", "x", T_ARC, 0600);
        put_dir(a, &len, "late", T_ARC + 200, 0755);
        put_file(a, &len, "h", "x", T_ARC, 0600);
        len = put_end(a, len);
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        if (which) {
            gone_as = as[which];
            gone_dir[0] = "/out/late";
            gone_when = "/out/g";
        }
        tick = 20000;
        run("tar xf /a.tar -C /out");
        CHECK_HAS("2 files, 33 directories, 0 skipped: ");
        CHECK(!gone_when);
        if (which) {
            check_other("/out/late", true);
        } else {
            CHECK_EQ(mode_of("/out/late").mode, 0755);
            CHECK_EQ(card_mtime("/out/late"), T_ARC + 200);
        }
        if (as[which] == OTHER_DIR) {
            CHECK_EQ(mode_of("/away0").mode, 0750);
            CHECK_EQ(card_mtime("/away0"), T_ARC + 100);
        }
        CHECK_EQ(log_lines, LOGGED(2));             // no room, the summary
        check_released();
    }
}

// A directory made on the way whose identity the card doesn't give is remembered by its path
// alone: the run goes on into it and says nothing, and its own entry takes it as a directory
// that was there: narrowed to the bits the entry allows, its date the extraction's.
TEST(xf_takes_a_directory_made_on_the_way_without_its_identity_as_one_that_was_there) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_file(a, &len, "w/f", "x", T_ARC, 0600);
    put_dir(a, &len, "w", T_ARC + 100, 0750);
    len = put_end(a, len);
    for (unsigned fails = 0; fails < 2; fails++) {
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        if (fails)                          // the target, whether w is there, w's identity
            fs_mem_fail(FS_MEM_STAT, 3, FS_IO);
        run("tar xf /a.tar -C /out");
        CHECK_NOT("tar: w");
        CHECK_HAS("1 files, 1 directories, 0 skipped: ");
        CHECK(card_text("/out/w/f", "x"));
        CHECK_EQ(mode_of("/out/w").mode, 0750);
        CHECK_EQ(card_mtime("/out/w"), fails ? T_NOW : T_ARC + 100);
        CHECK_EQ(log_lines, LOGGED(1));
        check_released();
    }
}

// What the run remembers of a directory it made: one hash for one its own entry made with room
// in the pool (its record has the identity), two for one made on the way to a file (its path,
// and its path with its identity). So an archive of files with no entries for their directories
// reaches the limit sooner. Here 50 of each, then files up to one short of the limit: the last
// hash that fits is the path of z, made on the way to z/g. With no room for z's second, its own
// entry takes it as a directory that was there (narrowed, its date the extraction's), and the
// names from there on are not remembered.
TEST(xf_remembers_a_directory_made_on_the_way_twice_and_one_from_an_entry_once) {
    enum { E = 50, P = 50, K = CAP - (E + 2 * P + P) - 1 };
    static uint8_t a[(CAP + 300) * 1024];
    char name[48], last[32], said[64];
    size_t len = 0;
    for (unsigned k = 0; k < E; k++) {
        snprintf(name, sizeof(name), "e%02u", k);
        put_dir(a, &len, name, T_ARC, 0755);
    }
    for (unsigned k = 0; k < P; k++) {
        snprintf(name, sizeof(name), "p%02u/f", k);
        put_file(a, &len, name, "x", T_ARC, 0600);
    }
    for (unsigned k = 0; k < K; k++) {
        snprintf(name, sizeof(name), "t%05u", k);
        put_file(a, &len, name, "x", T_ARC, 0600);
    }
    snprintf(last, sizeof(last), "t%05u", (unsigned)K - 1);
    put_file(a, &len, "z/g", "x", T_ARC, 0600);
    put_dir(a, &len, "z", T_ARC + 100, 0750);
    put_file(a, &len, last, "y", T_ARC, 0600);
    put_file(a, &len, "z/g", "y", T_ARC, 0600);
    len = put_end(a, len);
    CHECK(len < sizeof(a));
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_NOT("too many names");
    snprintf(name, sizeof(name), "/out/%s", last);
    CHECK(card_text(name, "y"));
    CHECK(card_text("/out/z/g", "y"));                      // past the limit: replaced too
    snprintf(said, sizeof(said), "%u files, %u directories, 0 skipped: ", P + K + 3, E + P + 1);
    CHECK_HAS(said);
    CHECK_EQ(mode_of("/out/z").mode, 0750);
    CHECK_EQ(card_mtime("/out/z"), T_NOW);
    CHECK_EQ(mode_of("/out/p00").mode, 0755);
    check_released();
}

// A deep file, written through the target directory, whose name gets a file while its data is
// written: the rename finds it, and the look that follows decides as for any file. The
// temporary is still the run's to move into place (without -k) or to remove: the look at the
// file's name leaves the temporary's identity as it is.
TEST(xf_a_deep_file_whose_name_is_taken_meanwhile_is_still_moved_or_removed) {
    static deep_t d;
    static uint8_t a[32 << 10];
    static char path[600];
    deep_names(&d);
    size_t n = 0;
    put_file(a, &n, d.file, "deep\n", T_ARC, 0640);
    n = put_end(a, n);
    snprintf(path, sizeof(path), "%s", in_out(d.file));
    bool late[12] = {false};        // the name was taken after the temporary was made
    unsigned lates = 0;
    for (int force = 0; force < 2; force++) {
        for (int k = 1; k < 12; k++) {
            setup();
            card_add("/a.tar", false, a, n);
            card_mk("/out", true, "", 0);
            card_mk(in_out(d.a), true, "", 0);
            card_mk(in_out(d.b), true, "", 0);
            appears_path = path;
            appears_at = k;
            tick = 20000;                   // a piece of work a step
            unsigned opens = fs_mem_calls(FS_MEM_OPEN);
            run(force ? "tar xf /a.tar -C /out" : "tar xkf /a.tar -C /out");
            appears_at = 0;
            appears_path = NULL;
            bool stays = card_text(path, "theirs\n");      // what the hook put there
            CHECK(stays || card_text(path, "deep\n"));
            if (!force && strstr(out, "exists, kept (-k)")) {
                CHECK(stays);
                late[k] = fs_mem_calls(FS_MEM_OPEN) - opens == 2;   // the archive, the temporary
                lates += late[k];
            }
            if (force && late[k])
                CHECK(card_text(path, "deep\n"));
            CHECK(!card_has_part());
            CHECK_EQ(card_count("/out"), 1);        // the first directory: no temporary stays
            check_released();
        }
    }
    CHECK(lates > 0);
}

// A directory whose identity the card doesn't give as it is made is not the run's to finish:
// its entry is skipped, saying why, and it stays as it was made.
TEST(xf_skips_a_directory_whose_identity_it_cannot_read) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_dir(a, &len, "a", T_ARC + 2, 0750);
    put_dir(a, &len, "b", T_ARC + 4, 0750);
    len = put_end(a, len);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    unsigned stats = fs_mem_calls(FS_MEM_STAT);
    run("tar xf /a.tar -C /out");
    stats = fs_mem_calls(FS_MEM_STAT) - stats;
    CHECK_EQ(mode_of("/out/b").mode, 0750);
    // The target; for each directory its identity, the look, the owner twice.
    CHECK_EQ(stats, 1 + 2 * 4);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    fs_mem_fail(FS_MEM_STAT, 3, FS_IO);     // b's identity
    run("tar xf /a.tar -C /out");
    CHECK_HAS("tar: b/: the card failed a read or write");
    CHECK_HAS("1 directories, 1 skipped: ");
    CHECK_EQ(mode_of("/out/a").mode, 0750);
    CHECK_EQ(card_mtime("/out/a"), T_ARC + 2);
    CHECK_EQ(mode_of("/out/b").mode, 0700);
    CHECK_EQ(card_mtime("/out/b"), T_NOW);
    check_released();
}

// What the end asks of the card for each directory on a clean run: one look, then its date and
// its mode, in one step; only the look and the date when it was made with the entry's mode;
// nothing at all when there is neither to set. And one question at its making, for its identity.
TEST(xf_asks_the_card_three_times_for_a_directory_at_the_end) {
    enum { N = 10 };
    static uint8_t a[32 << 10];
    for (unsigned which = 0; which < 3; which++) {
        size_t len = 0;
        for (unsigned k = 0; k < N; k++)
            put_dir(a, &len, stop_name("k", k), T_ARC + 2 * k, which ? 0700 : 0750);
        len = put_end(a, len);
        if (which == 2)                     // no dates in the headers
            for (unsigned k = 0; k < N; k++)
                undate(a + 512 * k);
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        tick = 20000;
        unsigned times = fs_mem_calls(FS_MEM_SET_TIMES), modes = fs_mem_calls(FS_MEM_SET_MODE);
        unsigned stats = fs_mem_calls(FS_MEM_STAT);
        run("tar xf /a.tar -C /out");
        CHECK_HAS("0 files, 10 directories, 0 skipped: ");
        times = fs_mem_calls(FS_MEM_SET_TIMES) - times;
        modes = fs_mem_calls(FS_MEM_SET_MODE) - modes;
        // Not the target's, nor the two sets' own, which ask for the owner.
        unsigned asked = fs_mem_calls(FS_MEM_STAT) - stats - times - modes - 1;
        CHECK_EQ(times, which == 2 ? 0 : N);
        CHECK_EQ(modes, which ? 0 : N);
        CHECK_EQ(asked, which == 2 ? N : 2 * N);    // the identity, and the look
        CHECK(step_lookups <= 5);
        check_released();
    }
}
#endif


#ifndef SOS_EXT4_TWIN_TEST
// With the pool full that pass asks the card for sixteen directories: three calls each (a look,
// the date, the mode), two for each narrower directory past them (a look, the mode), and the few
// of the entry under way. In lookups: five for each of the sixteen (each set asks for the owner
// first), three for each of the others. With 87 directories of 30 bytes, and with the most the
// names here allow: 199, of one and two bytes (207 would fit with a name of one byte each).
TEST(xf_stopped_with_the_pool_full_asks_the_card_no_more_than_for_sixteen) {
    static const stop_dir_t some[] = {{5, 0500}, {50, 0500}, {60, 0000}, {0, 010000}};
    stop_run("pppppppppppppppppppppppppp-", 87, some);
    CHECK_HAS("0 files, 87 directories, 0 skipped: ");
    stop_check("pppppppppppppppppppppppppp-", 87, some);
    CHECK_EQ(stop_times, EXTRACT_STOP_DIRS);
    CHECK_EQ(stop_modes, EXTRACT_STOP_DIRS + 2);
    CHECK_EQ(stop_looks, EXTRACT_STOP_DIRS + 2);
    CHECK(stop_lookups <= 5 * EXTRACT_STOP_DIRS + 3 * 2 + 4);
    CHECK_EQ(log_lines, LOGGED(2));
    CHECK(NO_LOG || strstr(log_first, "tar: stopped: 71 directories keep the time of extraction; ") != NULL);
    check_released();

    enum { ONE = 36, N = ONE + (EXTRACT_DATES_POOL - ONE * (EXTRACT_DATE_HEAD + 1)) /
                             (EXTRACT_DATE_HEAD + 2) };
    _Static_assert(N == 199, "the count the comment gives");
    static const char set[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    static uint8_t a[256 << 10];
    static char names[N][4], path[16];
    size_t len = 0;
    for (unsigned k = 0; k < N; k++) {
        unsigned two = k - ONE;
        if (k < ONE)
            snprintf(names[k], sizeof(names[k]), "%c", set[k]);
        else
            snprintf(names[k], sizeof(names[k]), "%c%c", set[two / ONE], set[two % ONE]);
        unsigned mode = k == 100 ? 0500 : k == 150 ? 0000 : k == N - 2 ? 0300 : 0755;
        put_dir(a, &len, names[k], T_ARC + 2 * k, mode);
    }
    put_file(a, &len, "file", "x", T_ARC, 0644);
    len = put_end(a, len);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    snprintf(path, sizeof(path), "/out/%.3s", names[N - 1]);
    cancel_at = path;
    tick = 20000;
    run("tar xf /a.tar -C /out");
    CHECK_HAS("0 files, 199 directories, 0 skipped: ");
    CHECK_HAS("stopped: Ctrl-C\n");
    CHECK_EQ(log_lines, LOGGED(2));                 // all of them were in the pool: no line about room
    CHECK(NO_LOG || strstr(log_first, "tar: stopped: 183 directories keep the time of extraction; ") != NULL);
    CHECK_EQ(stop_times, EXTRACT_STOP_DIRS);
    CHECK_EQ(stop_modes, EXTRACT_STOP_DIRS + 3);
    CHECK_EQ(stop_looks, EXTRACT_STOP_DIRS + 3);
    CHECK(stop_lookups <= 5 * EXTRACT_STOP_DIRS + 3 * 3 + 4);
    for (unsigned k = 0; k < N; k++) {
        unsigned mode = k == 100 ? 0500 : k == 150 ? 0000 : k == N - 2 ? 0300 : 0700;
        snprintf(path, sizeof(path), "/out/%.3s", names[k]);
        CHECK_EQ(card_mtime(path), k < EXTRACT_STOP_DIRS ? T_ARC + 2 * k : T_NOW);
        CHECK_EQ(mode_of(path).mode, k < EXTRACT_STOP_DIRS ? 0755u : mode);
    }
    check_released();
}

// A directory made on the way has its entry, then someone removes it, and a later entry for it
// makes it again, private: at the end it has that entry's mode like any directory its entry
// made, 0755 too (its record no longer says that it was made on the way).
TEST(xf_gives_a_directory_made_again_by_its_entry_the_entrys_mode) {
    static uint8_t a[16 << 10];
    size_t len = 0;
    put_file(a, &len, "w/f", "x", T_ARC, 0600);
    put_dir(a, &len, "w", T_ARC + 100, 0755);
    put_dir(a, &len, "then", T_ARC + 100, 0755);
    put_dir(a, &len, "w", T_ARC + 102, 0755);
    len = put_end(a, len);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    gone_when = "/out/then";
    gone_dir[0] = "/out/w";
    tick = 20000;                           // a piece of work a step
    run("tar xf /a.tar -C /out");
    CHECK_HAS("1 files, 3 directories, 0 skipped: ");
    CHECK(!gone_when && !card_has("/out/w/f"));
    CHECK_EQ(mode_of("/out/w").mode, 0755);
    CHECK_EQ(card_mtime("/out/w"), T_ARC + 102);
    check_released();
}

// With no room in the pool a directory's date and mode are set as its entry comes, and entries
// may still come into it: the owner's rwx stays. One made on the way to a file (0755) gets the
// entry's bits with those three: 0700 for 0500 and for 0700. So does one that an earlier entry
// of its own made ("q", 0750 then 0500; "r", 0500 then 0755). One its entry makes then stays
// private ("n"; "m", whose 0700 it has already: no call).
TEST(xf_sets_the_mode_of_a_directory_made_before_when_the_pool_is_full) {
    static uint8_t a[128 << 10];
    static const struct {
        const char *name;
        unsigned mode, has;
    } d[] = {{"w0", 0500, 0700}, {"w1", 0700, 0700}, {"w2", 0750, 0750}, {"w3", 0755, 0755},
             {"w4", 0540, 0740}, {"q", 0750, 0750}, {"q", 0500, 0700}, {"r", 0500, 0700},
             {"r", 0755, 0755}, {"n", 0500, 0700}, {"m", 0700, 0700}};
    char name[16];
    size_t len = 0;
    for (unsigned k = 0; k < POOL_FILL; k++)
        put_dir(a, &len, pool_name(k), T_ARC, 0755);
    for (unsigned k = 0; k < 5; k++) {
        snprintf(name, sizeof(name), "w%u/f", k);
        put_file(a, &len, name, "x", T_ARC, 0600);
    }
    for (unsigned k = 0; k < sizeof(d) / sizeof(d[0]); k++)
        put_dir(a, &len, d[k].name, T_ARC + 100, d[k].mode);
    for (unsigned k = 0; k < 5; k++) {      // and more comes into each
        snprintf(name, sizeof(name), "w%u/g", k);
        put_file(a, &len, name, "y", T_ARC, 0600);
    }
    put_file(a, &len, "q/g", "y", T_ARC, 0600);
    put_file(a, &len, "r/g", "y", T_ARC, 0600);
    put_file(a, &len, "n/g", "y", T_ARC, 0600);
    put_file(a, &len, "m/g", "y", T_ARC, 0600);
    len = put_end(a, len);
    setup();
    card_add("/a.tar", false, a, len);
    card_add("/out", true, "", 0);
    unsigned modes = fs_mem_calls(FS_MEM_SET_MODE);
    run("tar xf /a.tar -C /out");
    CHECK_HAS("14 files, 41 directories, 0 skipped: ");
    // One call for each entry of "w0" to "r" but r's first (0500: it stays private), none for
    // "n" and "m"; and one for each of the pool's own at the end (made private, 0755 asked).
    CHECK_EQ(fs_mem_calls(FS_MEM_SET_MODE) - modes, 8 + POOL_FILL);
    for (unsigned k = 0; k < sizeof(d) / sizeof(d[0]); k++) {
        if (k + 1 < sizeof(d) / sizeof(d[0]) && !strcmp(d[k].name, d[k + 1].name))
            continue;                       // the later entry decides
        snprintf(name, sizeof(name), "/out/%s", d[k].name);
        CHECK_EQ(mode_of(name).mode, d[k].has);
        snprintf(name, sizeof(name), "/out/%s/g", d[k].name);
        CHECK(card_text(name, "y"));
    }
    check_released();
}

// A run that an error ended keeps the error as its reason when it is stopped while it dates
// its directories, also with more than 16 of them waiting.
TEST(xf_stopped_after_an_error_keeps_the_errors_reason) {
    enum { N = 40 };
    static uint8_t a[64 << 10];
    size_t len = 0;
    for (unsigned k = 0; k < N; k++)
        put_dir(a, &len, stop_name("k", k), T_ARC + 2 * k, 0750);
    memset(a + len, 'x', 512);              // no header
    len = put_end(a, len + 512);
    int all = 0;
    for (int stopped = 0; stopped < 2; stopped++) {
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        tick = 20000;
        cancel_after = stopped ? all - 20 : 0;         // a directory a step at the end
        run("tar xf /a.tar -C /out");
        all = steps;
        CHECK_HAS("0 files, 40 directories, 0 skipped: ");
        CHECK_HAS("stopped: bad header at 20480\n");
        CHECK_NOT("Ctrl-C");
    }
    CHECK_EQ(stop_times, EXTRACT_STOP_DIRS);
    CHECK_EQ(mode_of("/out/k039").mode, 0700);
    CHECK_EQ(log_lines, LOGGED(2));
    check_released();
}

// The card changed while the directories are dated, and the run stopped before its next step:
// the reason is the card's change, with more than 16 waiting as with fewer.
TEST(a_card_changed_and_a_stop_while_directories_are_dated_is_the_cards_change) {
    enum { N = 40 };
    static uint8_t a[64 << 10];
    size_t len = 0;
    for (unsigned k = 0; k < N; k++)
        put_dir(a, &len, stop_name("k", k), T_ARC + 2 * k, 0750);
    len = put_end(a, len);
    int all = 0;
    for (int left = 0; left <= 20; left += 10) {    // 0: neither
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        tick = 20000;
        swap_after = cancel_after = left ? all - left : 0;
        failed_calls = 0;
        run("tar xf /a.tar -C /out");
        if (!left) {
            all = steps;
            continue;
        }
        CHECK(swapped);
        CHECK_HAS("stopped: " FILES_CARD_CHANGED "\n");
        CHECK_NOT("Ctrl-C");
        CHECK_EQ(failed_calls, 1);
        CHECK_EQ(stop_times + stop_modes, 0);       // its paths are another card's
        CHECK_EQ(log_lines, LOGGED(1));
    }
}

// The log's line is about directories left as they were made. With 16 waiting, or fewer, the
// stop finishes them all and the log has the summary alone; with 17 it names the one. A run
// stopped while it is dating them after the last entry, one a pass, does 16 more: with 17 left
// that is a stop, said and failed; with 16 left all have their dates and the run ended well.
TEST(xf_stopped_says_in_the_log_only_what_it_left) {
    static const stop_dir_t none[] = {{0, 010000}};
    stop_run("k", 16, none);
    stop_check("k", 16, none);
    CHECK_EQ(log_lines, LOGGED(1));
    CHECK(NO_LOG || strstr(log_first, "0 files, 16 directories") != NULL);
    stop_run("k", 17, none);
    stop_check("k", 17, none);
    CHECK_EQ(log_lines, LOGGED(2));
    CHECK(NO_LOG || strstr(log_first, "tar: stopped: 1 directories keep the time of extraction; ") != NULL);
    check_released();

    enum { N = 40 };
    static uint8_t a[64 << 10];
    size_t len = 0;
    for (unsigned k = 0; k < N; k++)
        put_dir(a, &len, stop_name("k", k), T_ARC + 2 * k, 0750);
    len = put_end(a, len);
    int all = 0;
    for (unsigned left = 0; left <= 17; left = left ? left + 1 : 16) {  // 0: not stopped
        setup();
        card_add("/a.tar", false, a, len);
        card_add("/out", true, "", 0);
        tick = 20000;
        cancel_after = left ? all - (int)left : 0;          // a pass for each
        failed_calls = 0;
        run("tar xf /a.tar -C /out");
        if (!left)
            all = steps;
        unsigned dated = 0;
        for (unsigned k = 0; k < N; k++) {
            char path[16];
            snprintf(path, sizeof(path), "/out/%.8s", stop_name("k", k));
            bool whole = card_mtime(path) == T_ARC + 2 * k;
            CHECK(whole ? dated == k : card_mtime(path) == T_NOW);  // the first ones
            CHECK_EQ(mode_of(path).mode, whole ? 0750 : 0700);
            dated += whole;
        }
        CHECK_EQ(dated, left == 17 ? N - 1 : N);
        CHECK_EQ(stop_times, left ? EXTRACT_STOP_DIRS : 0);
        CHECK_EQ(stop_modes, stop_times);
        CHECK_EQ(log_lines, LOGGED(left == 17 ? 2 : 1));
        CHECK_EQ(failed_calls, left == 17);
        if (left == 17) {
            CHECK_HAS("stopped: Ctrl-C\n");
            CHECK(NO_LOG || strstr(log_first, "tar: stopped: 1 directories keep the time of ") != NULL);
        } else {
            CHECK_NOT("stopped");
        }
        check_released();
    }
}
#endif

// An archive whose deepest file lands at exactly 511 bytes under the target is extracted whole,
// with its bytes, modes and dates; an entry that would land at 512 is refused by its name and the
// rest goes on. Plain and gzipped. The file at 511 is in a directory too deep for a temporary
// beside it: it comes through the target directory, where nothing is left.
TEST(xf_extracts_an_entry_at_511_bytes_and_refuses_one_at_512) {
    static deep_t d;
    static uint8_t a[64 << 10], z[64 << 10];
    static char want[700];
    deep_names(&d);
    size_t n = 0;
    put_dir(a, &n, d.a, T_ARC, 0750);
    put_dir(a, &n, d.b, T_ARC + 2, 0755);
    put_file(a, &n, d.file, "deep\n", T_ARC + 4, 0640);
    put_file(a, &n, d.over, "over\n", T_ARC + 6, 0644);
    put_dir(a, &n, d.empty, T_ARC + 8, 0700);
    put_file(a, &n, "after.txt", "after\n", T_ARC + 10, 0644);
    n = put_end(a, n);
    size_t zn = gzip_stored(a, n, z, sizeof(z));
    CHECK(zn > 0);
    for (int gz = 0; gz < 2; gz++) {
        setup();
        card_add(gz ? "/a.tgz" : "/a.tar", false, gz ? z : a, gz ? zn : n);
        card_add("/out", true, "", 0);
        run(gz ? "tar xf /a.tgz -C /out" : "tar xf /a.tar -C /out");
        snprintf(want, sizeof(want), "tar: %s: name too long\n", d.over);
        CHECK_HAS(want);
        CHECK_HAS("2 files, 3 directories, 1 skipped: ");
        CHECK(card_text(in_out(d.file), "deep\n"));
        CHECK_EQ(mode_of(in_out(d.file)).mode, 0640);
        CHECK_EQ(card_mtime(in_out(d.file)), T_ARC + 4);
        CHECK_EQ(mode_of(in_out(d.a)).mode, 0750);
        CHECK_EQ(card_mtime(in_out(d.a)), T_ARC);
        CHECK_EQ(mode_of(in_out(d.b)).mode, 0755);
        CHECK_EQ(card_mtime(in_out(d.b)), T_ARC + 2);
        CHECK(card_dir(in_out(d.empty)));
        CHECK_EQ(mode_of(in_out(d.empty)).mode, 0700);
        CHECK_EQ(card_mtime(in_out(d.empty)), T_ARC + 8);
        CHECK(card_text("/out/after.txt", "after\n"));
        CHECK_EQ(card_mtime("/out/after.txt"), T_ARC + 10);
        CHECK(!card_has(in_out(d.over)));
        CHECK(!card_has_part());
        CHECK_EQ(card_count("/out"), 2);            // the first directory and after.txt
        CHECK_EQ(card_count(in_out(d.b)), 2);       // the file and the directory at 511
        check_released();
    }
}

// The temporary of a file too deep for one beside it, in the target directory: what is in the
// file's way decides as it does for any file, and nothing stays in the target.
TEST(xf_a_deep_file_through_the_target_directory_meets_what_is_in_its_way) {
    static deep_t d;
    static uint8_t a[32 << 10];
    static char want[900];
    deep_names(&d);
    size_t n = 0;
    put_file(a, &n, d.file, "deep\n", T_ARC, 0640);
    put_file(a, &n, "after.txt", "after\n", T_ARC, 0644);
    n = put_end(a, n);
    // A file there, not this run's: kept with -k, and nothing is written for it.
    setup();
    card_add("/a.tar", false, a, n);
    card_mk("/out", true, "", 0);
    card_mk(in_out(d.a), true, "", 0);
    card_mk(in_out(d.b), true, "", 0);
    card_mk(in_out(d.file), false, "old\n", 4);
    unsigned opens = fs_mem_calls(FS_MEM_OPEN);
    run("tar xkf /a.tar -C /out");
    snprintf(want, sizeof(want), "tar: %s: exists, kept (-k)\n", d.file);
    CHECK_HAS(want);
    CHECK_HAS("1 files, 0 directories, 1 skipped: ");
    CHECK_EQ(fs_mem_calls(FS_MEM_OPEN) - opens, 2);     // the archive and after.txt's temporary
    CHECK(card_text(in_out(d.file), "old\n"));
    CHECK(!card_has_part());
    // Without -k it is replaced, and has the archive's mode and date.
    card_remove("/out/after.txt");
    run("tar xf /a.tar -C /out -f");
    CHECK_HAS("2 files, 0 directories, 0 skipped: ");
    CHECK(card_text(in_out(d.file), "deep\n"));
    CHECK_EQ(mode_of(in_out(d.file)).mode, 0640);
    CHECK_EQ(card_mtime(in_out(d.file)), T_ARC);
    CHECK(!card_has_part());
    CHECK_EQ(card_count("/out"), 2);
    // While a running command has the old file open: it stays, the entry is skipped
    // with the reason, the temporary is removed from the target, and the rest goes on.
    card_remove(in_out(d.file));
    card_mk(in_out(d.file), false, "old\n", 4);
    card_remove("/out/after.txt");
    fs_file_t reader;
    CHECK_EQ(fs_open(&reader, &FS_ROOT, in_out(d.file), FS_O_READ), FS_OK);
    run("tar xf /a.tar -C /out -f");
    snprintf(want, sizeof(want), "tar: %s: in use by another command\n", d.file);
    CHECK_HAS(want);
    CHECK_HAS("1 files, 0 directories, 1 skipped: ");
    CHECK_EQ(fs_close(&reader), FS_OK);
    CHECK(card_text(in_out(d.file), "old\n"));
    CHECK(card_text("/out/after.txt", "after\n"));
    CHECK(!card_has_part());
    CHECK_EQ(card_count("/out"), 2);
    check_released();
    // A directory where the file should be.
    setup();
    card_add("/a.tar", false, a, n);
    card_mk("/out", true, "", 0);
    card_mk(in_out(d.a), true, "", 0);
    card_mk(in_out(d.b), true, "", 0);
    card_mk(in_out(d.file), true, "", 0);
    run("tar xf /a.tar -C /out");                   // an empty one gives way
    CHECK_HAS("2 files, 0 directories, 0 skipped: ");
    CHECK(card_text(in_out(d.file), "deep\n"));
    CHECK(!card_has_part());
    check_released();
    // A file under the name its temporary would have: it is someone's, so the entry is skipped,
    // the name said whole, and that file is as it was.
    setup();
    card_add("/a.tar", false, a, n);
    card_mk("/out", true, "", 0);
    static char taken[300];
    snprintf(taken, sizeof(taken), "%s", far_next("tar", "/out"));
    card_mk(taken, false, "theirs\n", 7);
    run("tar xf /a.tar -C /out");
    snprintf(want, sizeof(want), "tar: %s: %s exists (move or remove it)\n", d.file, taken);
    CHECK_HAS(want);
    CHECK_HAS("1 files, 2 directories, 1 skipped: ");
    CHECK(!card_has(in_out(d.file)));
    CHECK(card_text(taken, "theirs\n"));
    CHECK(card_text("/out/after.txt", "after\n"));
    CHECK_EQ(card_count("/out"), 3);                    // theirs, the directory made, after.txt
    check_released();
}

// The temporary in the target directory is private (0600) at every step of the run, whatever
// mode the archive gives the file: the file has that mode once it is in its place, and nothing
// is left in the target. So too when the run is stopped at any step (the first mode's runs).
TEST(xf_a_deep_files_temporary_stays_private_until_it_is_in_place) {
    static uint8_t a[64 << 10];
    static char text[10001];
    memset(text, 'x', sizeof(text) - 1);
    const char *name = end_far() + strlen("/out/");
    static const unsigned modes[] = {0755, 0644, 0600, 0444};
    for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
        size_t n = 0;
        put_file(a, &n, name, text, T_ARC, modes[m]);
        n = put_end(a, n);
        int k = 0;
        for (bool stopped = true; stopped && k < (m ? 1 : 100); k++) {
            setup();
            card_add("/a.tar", false, a, n);
            card_add("/out", true, "", 0);
            snprintf(far_path, sizeof(far_path), "%s", far_next("tar", "/out"));
            tick = 20000;                   // a piece of work a step
            cancel_after = k;               // 0: not stopped
            run("tar xf /a.tar -C /out");
            stopped = !k || strstr(out, "stopped") != NULL;
            CHECK_EQ(far_open_to_others, 0);
            CHECK(!card_has(far_path));
            CHECK(!card_has_part());
            if (!card_has(end_far()))
                continue;
            CHECK(card_text(end_far(), text));
            // Stopped between its rename and the summary it has its mode too: one pass.
            CHECK_EQ(mode_of(end_far()).mode, modes[m]);
            CHECK_EQ(card_mtime(end_far()), T_ARC);
            if (!k)
                CHECK(far_seen >= 4);       // while it was written (three pieces), and closed
            check_released();
        }
        CHECK(m ? k == 1 : k > 6 && k < 100);
    }
    // The mode can't be set once the file is in its place: it is there, whole and private.
    size_t n = 0;
    put_file(a, &n, name, "deep\n", T_ARC, 0644);
    n = put_end(a, n);
    setup();
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    fs_mem_fail(FS_MEM_SET_MODE, 1, FS_IO);
    run("tar xf /a.tar -C /out");
    fs_mem_fail(FS_MEM_SET_MODE, 0, FS_OK);
    CHECK_HAS("1 files, 2 directories, 0 skipped: ");
    CHECK(card_text(end_far(), "deep\n"));
    CHECK_EQ(mode_of(end_far()).mode, 0600);
    CHECK(!card_has_part());
    check_released();
    // The card doesn't say which file the temporary is: no temporary, the entry is skipped with
    // the reason, and nothing stays in the target for it.
    static char want[900];
    setup();
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    snprintf(want, sizeof(want), "tar: %s: can't make its temporary %s: %s\n", name,
             far_next("tar", "/out"), fs_strerror(FS_IO));
    fs_mem_fail(FS_MEM_FILE_ID, 1, FS_IO);
    run("tar xf /a.tar -C /out");
    fs_mem_fail(FS_MEM_FILE_ID, 0, FS_OK);
    CHECK_HAS(want);
    CHECK_HAS("0 files, 2 directories, 1 skipped: ");
    CHECK(!card_has(end_far()));
    CHECK_EQ(card_count("/out"), 1);        // the first of the two directories made
    check_released();
}

// Only the file the run wrote goes from the target directory into place. With another file
// under the temporary's name by the time of the rename, or none, the entry is skipped and says
// so, what is at the name stays as it is, the destination is as it was, and the rest of the
// archive is extracted; a run stopped then leaves that file alone too. The other file is a new
// one under the name, or one that was on the card before, renamed to it.
TEST(xf_puts_only_the_file_it_wrote_in_place_from_the_target_directory) {
    static uint8_t a[64 << 10];
    static char want[900], second[300];
    const char *name = end_far() + strlen("/out/");
    snprintf(second, sizeof(second), "%s2", name);
    size_t n = 0;
    put_file(a, &n, name, "deep\n", T_ARC, 0644);
    put_file(a, &n, second, "second\n", T_ARC, 0644);
    put_file(a, &n, "after.txt", "after\n", T_ARC, 0644);
    n = put_end(a, n);
    // 0: another file, nothing at the destination; 1: the same with -f over an old file;
    // 2: no file under the name any more; 3: another file, and the run stopped at once;
    // 4: a file made before the run, renamed over the name.
    for (int which = 0; which < 5; which++) {
        setup();
        card_add("/a.tar", false, a, n);
        end_setup_dirs();
        if (which == 1)
            card_mk(end_far(), false, end_old, sizeof(end_old) - 1);
        snprintf(far_path, sizeof(far_path), "%s", far_next("tar", "/out"));
        far_swap = which == 2 ? "" : "theirs\n";
        far_stop = which == 3;
        if (which == 4) {
            far_swap_from = "/theirs";
            card_mk(far_swap_from, false, far_swap, strlen(far_swap));
        }
        tick = 20000;                       // a piece of work a step
        run(which == 1 ? "tar xf /a.tar -C /out -f" : "tar xf /a.tar -C /out");
        CHECK(far_swapped);
        CHECK(far_seen >= 2);               // it was there while written: not taken away then
        CHECK_EQ(far_open_to_others, 0);
        if (which == 1)
            CHECK(card_text(end_far(), end_old));
        else
            CHECK(!card_has(end_far()));
        if (which == 2)
            CHECK(!card_has(far_path));
        else
            CHECK(card_text(far_path, "theirs\n"));
        CHECK(!card_has("/theirs"));
        if (which == 3) {
            CHECK_HAS("0 files, 0 directories, 0 skipped: ");
            CHECK_HAS("stopped: Ctrl-C\n");
            CHECK_NOT(".part");             // nothing to say of a file that isn't the run's
        } else {
            snprintf(want, sizeof(want),
                     "tar: %s: %s is no longer the file written for it: skipped\n", name,
                     far_path);
            CHECK_HAS(want);
            CHECK_HAS("2 files, 0 directories, 1 skipped: ");
            CHECK(card_text(in_out(second), "second\n"));
            CHECK(card_text("/out/after.txt", "after\n"));
        }
        check_released();
    }
}

// A file's mode is the archive's from the close of its temporary on, and it is given to the file
// the run wrote: no mode is set by a name. The temporary is seen with its mode before the
// rename. With the name given to another file after the close (the hook), the file the run wrote
// has the archive's mode and date all the same. As root and as a user.
TEST(xf_sets_a_files_mode_as_it_closes_it) {
    static uint8_t a[16 << 10];
    size_t n = 0;
    put_file(a, &n, "d/f", "new\n", T_ARC, 0640);
    n = put_end(a, n);
    for (int user = 0; user < 2; user++) {
        for (int other = 0; other < 2; other++) {
            setup();
            card_add("/a.tar", false, a, n);
            card_mk("/out", true, "", 0);
            CHECK(card_put_at("/theirs", false, "other", 5, T_OTHER));
            CHECK_EQ(fs_set_owner(&FS_ROOT, "/theirs", OTHER_UID, OTHER_UID), FS_OK);
            CHECK_EQ(fs_set_mode(&FS_ROOT, "/theirs", OTHER_MODE), FS_OK);
            if (user)
                as_user();
            snprintf(far_path, sizeof(far_path), "/out/d/f.part");
            if (other) {
                far_swap = "other";
                far_swap_from = "/theirs";
                far_aside = "/aside";
            }
            tick = 20000;                   // a piece of work a step
            unsigned modes = fs_mem_calls(FS_MEM_SET_MODE);
            run("tar xf /a.tar -C /out");
            CHECK_HAS("1 files, 1 directories, 0 skipped: ");
            CHECK_EQ(fs_mem_calls(FS_MEM_SET_MODE) - modes, 0);
            CHECK(far_seen >= 2);           // while it was written, and closed
            CHECK_EQ(far_open_to_others, 1);    // closed, it had its mode
            CHECK_EQ(far_swapped, other);
            fs_stat_t st = mode_of(other ? "/aside" : "/out/d/f");
            CHECK(card_text(other ? "/aside" : "/out/d/f", "new\n"));
            CHECK_EQ(st.mode, 0640);
            CHECK_EQ(st.mtime.sec, T_ARC);
            CHECK_EQ(st.uid, user ? 1001 : 0);
            CHECK(!card_has_part());
            sh.io = &io_console;
            sh.login_uid = SHELL_UID_ROOT;
            check_released();
        }
    }
}

// A file whose close fails, or whose close gives it no mode (the answer here is the one a mode
// that is refused gets), is skipped and said, as any file that can't be put in place: its
// temporary goes, what is at its name stays, and the rest of the archive is extracted. As root,
// over an old file too, and as a user.
TEST(xf_skips_a_file_whose_close_with_its_mode_fails) {
    static const fs_mem_op_t ops[] = {FS_MEM_CLOSE, FS_MEM_FSTAT};
    static const fs_err_t errs[] = {FS_IO, FS_ACCES};
    static uint8_t a[16 << 10];
    static char said[160];
    size_t n = 0;
    put_file(a, &n, "d/f", "new\n", T_ARC, 0640);
    put_file(a, &n, "after.txt", "after\n", T_ARC, 0644);
    n = put_end(a, n);
    for (int how = 0; how < 3; how++) {     // root; root, over an old file with -f; a user
        for (size_t o = 0; o < sizeof(ops) / sizeof(ops[0]); o++) {
            unsigned hit = 0;
            snprintf(said, sizeof(said), "tar: d/f: %s\n", fs_strerror(errs[o]));
            for (unsigned nth = 1, reached = 1; reached && nth < 20; nth++) {
                setup();
                card_add("/a.tar", false, a, n);
                card_mk("/out", true, "", 0);
                if (how == 1) {
                    card_mk("/out/d", true, "", 0);
                    card_mk("/out/d/f", false, end_old, sizeof(end_old) - 1);
                }
                if (how == 2)
                    as_user();
                tick = 20000;
                unsigned before = fs_mem_calls(ops[o]);
                fs_mem_fail(ops[o], nth, errs[o]);
                run(how == 1 ? "tar xf /a.tar -C /out -f" : "tar xf /a.tar -C /out");
                reached = fs_mem_calls(ops[o]) - before >= nth;
                fs_mem_fail(ops[o], 0, FS_OK);
                sh.io = &io_console;
                sh.login_uid = SHELL_UID_ROOT;
                CHECK(!card_has_part());
                check_released();
                if (!strstr(out, said))
                    continue;
                hit++;
                CHECK_HAS(how == 1 ? "1 files, 0 directories, 1 skipped: "
                                   : "1 files, 1 directories, 1 skipped: ");
                CHECK(how == 1 ? card_text("/out/d/f", end_old) : !card_has("/out/d/f"));
                CHECK(card_text("/out/after.txt", "after\n"));
                CHECK_EQ(mode_of("/out/after.txt").mode, 0644);
            }
            CHECK_EQ(hit, 1 + (ops[o] == FS_MEM_FSTAT && A_PROGRAM));   // a program asks once more, after the open
        }
    }
}

// A file named "x.part" in a directory whose path leaves room for one byte of a name before
// ".part": the name cut to fit would be the file's own, so it has no temporary beside it and
// comes through the target directory as any deep file. One that is there stays without -f, and
// with -f is the old one or the new one, whole, wherever the run is stopped.
TEST(xf_a_file_whose_cut_temporary_would_be_itself_comes_through_the_target) {
    static uint8_t a[32 << 10];
    static char name[260], dest[270], dir[270], probe[300];
    memset(name, 'a', 120);
    name[120] = '/';
    memset(name + 121, 'b', 120);
    strcpy(name + 241, "/x.part");
    snprintf(dest, sizeof(dest), "/out/%s", name);
    CHECK_EQ(strlen(dest), PARTNAME_PATH_BYTES);
    CHECK(!part_name(probe, sizeof(probe), dest));
    CHECK(!strcmp(probe, dest));            // what part_name() leaves: the file's own path
    size_t n = 0;
    put_file(a, &n, name, "new\n", T_ARC, 0640);
    n = put_end(a, n);
    setup();
    card_add("/a.tar", false, a, n);
    card_add("/out", true, "", 0);
    snprintf(far_path, sizeof(far_path), "%s", far_next("tar", "/out"));
    tick = 20000;
    run("tar xf /a.tar -C /out");
    CHECK_HAS("1 files, 2 directories, 0 skipped: ");
    CHECK(far_seen > 0);
    CHECK(card_text(dest, "new\n"));
    CHECK_EQ(mode_of(dest).mode, 0640);
    CHECK_EQ(card_count("/out"), 1);
    check_released();
    int k = 1;
    for (int force = 0; force < 2; force++) {
        for (k = 1; k < 100; k++) {
            setup();
            card_add("/a.tar", false, a, n);
            card_mk("/out", true, "", 0);
            snprintf(dir, sizeof(dir), "%.125s", dest);
            card_mk(dir, true, "", 0);
            snprintf(dir, sizeof(dir), "%.246s", dest);
            card_mk(dir, true, "", 0);
            card_mk(dest, false, "old\n", 4);
            tick = 20000;
            cancel_after = force ? k : 0;   // with -k: the one run, not stopped
            run(force ? "tar xf /a.tar -C /out" : "tar xkf /a.tar -C /out");
            CHECK(card_text(dest, "old\n") || (force && card_text(dest, "new\n")));
            CHECK_EQ(card_count("/out"), 1);
            CHECK_EQ(card_count(dir), 1);
            check_released();
            if (!strstr(out, "stopped"))
                break;
        }
        CHECK(force ? k > 2 && k < 100 : k == 1);
        CHECK(card_text(dest, force ? "new\n" : "old\n"));
        if (!force)
            CHECK_HAS("x.part: exists, kept (-k)\n");
    }
}

// Root extracting into a protected directory: the temporary made there for a deep file is a
// change to a protected path like the file itself, and is recorded.
TEST(xf_records_the_temporary_it_makes_in_a_protected_target) {
    static uint8_t a[32 << 10];
    static char dir[300], want[400];
    const char *name = end_far() + strlen("/out/");
    size_t n = 0;
    put_file(a, &n, name, "deep\n", T_ARC, 0644);
    n = put_end(a, n);
    setup();
    card_add("/a.tar", false, a, n);
    card_mk("/sys", true, "", 0);
    snprintf(dir, sizeof(dir), "/sys/%.121s", name);    // its directories are there: nothing
    card_mk(dir, true, "", 0);                          // else is changed
    snprintf(dir, sizeof(dir), "/sys/%.243s", name);
    card_mk(dir, true, "", 0);
    record_last[0] = '\0';
    sh.lines = 1;                           // a new line: the file's path is its first change
    snprintf(want, sizeof(want), "changing more protected paths in the same line (%s), ",
             far_next("tar", "/sys"));
    run("tar xf /a.tar -C /sys");
    CHECK_HAS("1 files, 0 directories, 0 skipped: ");
    CHECK(strstr(record_last, want) != NULL);
    if (!strstr(record_last, want))
        fprintf(stderr, "  recorded: \"%s\"\n  wanted in it: \"%s\"\n", record_last, want);
    snprintf(dir, sizeof(dir), "/sys/%s", name);
    CHECK(card_text(dir, "deep\n"));
    check_released();
}

// A directory that was there before the run is asked for once, not for each file in it: the
// last parent found whole is remembered (by its hash, #1427), near or deep.
TEST(xf_asks_for_a_files_directory_once) {
    static uint8_t a[64 << 10];
    static char far[300], name[320], path[320];
    snprintf(far, sizeof(far), "%s", end_far() + strlen("/out/"));
    *strrchr(far, '/') = '\0';             // <121 a>/<121 b>
    const char *const in[] = { "p/q", far };
    for (int k = 0; k < 2; k++) {
        size_t n = 0;
        for (int f = 0; f < 20; f++) {
            snprintf(name, sizeof(name), "%s/f%02d", in[k], f);
            put_file(a, &n, name, "x\n", T_ARC, 0644);
        }
        n = put_end(a, n);
        setup();
        card_add("/a.tar", false, a, n);
        card_add("/out", true, "", 0);
        snprintf(path, sizeof(path), "/out/%s", in[k]);
        *strchr(path + 5, '/') = '\0';
        card_add(path, true, "", 0);
        snprintf(path, sizeof(path), "/out/%s", in[k]);
        card_add(path, true, "", 0);
        unsigned stats = fs_mem_calls(FS_MEM_STAT);
        run("tar xf /a.tar -C /out");
        CHECK_HAS("20 files, 0 directories, 0 skipped: ");
        // Two a file (is it there, is its temporary's rename free), and the two directories
        // once; asked for at each file, they would be two more a file. A temporary in the
        // target directory is looked at once more, before its rename.
        CHECK(fs_mem_calls(FS_MEM_STAT) - stats <= 20 * (k ? 3 : 2) + 5);
        check_released();
    }
}

// The parent of the last file is remembered as there by its hash, and not asked for again. When
// it is not there after all (someone removed it; or, once in 2^64 pairs, another directory of
// the same length has its hash), the next file in it is skipped and said, nothing is left and
// nothing is written anywhere else: beside its name, where the temporary can't be made, and
// through the target directory, where the rename has nowhere to go.
TEST(xf_skips_a_file_whose_remembered_directory_is_gone) {
    static uint8_t a[64 << 10];
    static char far1[300], far2[300], file[320], dir[320], msg[400], left[600];
    snprintf(far1, sizeof(far1), "%s1", end_far() + strlen("/out/"));   // <121 a>/<121 b>/f1
    snprintf(far2, sizeof(far2), "%s2", end_far() + strlen("/out/"));
    const char *const first[] = { "d/f1", far1 }, *const second[] = { "d/f2", far2 };
    for (int k = 0; k < 2; k++) {
        size_t n = 0;
        put_file(a, &n, first[k], "one\n", T_ARC, 0644);
        put_file(a, &n, second[k], "two\n", T_ARC, 0644);
        put_file(a, &n, "after.txt", "last\n", T_ARC, 0644);
        n = put_end(a, n);
        setup();
        card_add("/a.tar", false, a, n);
        card_add("/out", true, "", 0);
        snprintf(file, sizeof(file), "/out/%s", first[k]);
        snprintf(dir, sizeof(dir), "/out/%s", first[k]);
        *strrchr(dir, '/') = '\0';
        vanish_file = file;
        vanish_dir = dir;
        tick = 20000;                       // a piece of work a step
        run("tar xf /a.tar -C /out");
        CHECK(!vanish_file);                // it was there, and was removed
        snprintf(msg, sizeof(msg), "tar: %s: no such directory\n", second[k]);
        CHECK_HAS(msg);
        CHECK_HAS(k ? "2 files, 2 directories, 1 skipped: "
                    : "2 files, 1 directories, 1 skipped: ");
        CHECK(!card_has(dir));
        CHECK(card_text("/out/after.txt", "last\n"));
        // what is left: after.txt, and of the deep one the directory above the removed one
        CHECK_EQ(card_count("/out"), k ? 2 : 1);
        if (k)
            CHECK(!far_left(left));
        check_released();
        vanish_file = NULL;
    }
}

// A target directory the extractor may not write in, with a deep directory in it that is theirs:
// the deep file has nowhere for its temporary and is refused by name, saying where it was to be;
// a file with room for a temporary beside it is extracted.
TEST(xf_a_deep_file_needs_a_target_directory_it_can_write_in) {
    static deep_t d;
    static uint8_t a[32 << 10];
    static char want[900], near[420];
    deep_names(&d);
    snprintf(near, sizeof(near), "%s/near.txt", d.a);
    size_t n = 0;
    put_file(a, &n, d.file, "deep\n", T_ARC, 0644);
    put_file(a, &n, near, "near\n", T_ARC, 0644);
    n = put_end(a, n);
    setup();
    card_add("/a.tar", false, a, n);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/a.tar", 0644), FS_OK);
    card_mk("/out", true, "", 0);                       // root's, 0755
    card_mk(in_out(d.a), true, "", 0);
    card_mk(in_out(d.b), true, "", 0);
    CHECK_EQ(fs_set_owner(&FS_ROOT, in_out(d.a), 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_ROOT, in_out(d.b), 1001, 1001), FS_OK);
    sh.io = &io_ssh;
    sh.login_uid = 1001;
    snprintf(want, sizeof(want), "tar: %s: can't make its temporary %s: permission denied\n",
             d.file, far_next("tar", "/out"));
    run("tar xf /a.tar -C /out");
    sh.io = &io_console;
    sh.login_uid = SHELL_UID_ROOT;
    CHECK_HAS(want);
    CHECK_HAS("1 files, 0 directories, 1 skipped: ");
    CHECK(!card_has(in_out(d.file)));
    CHECK(card_text(in_out(near), "near\n"));
    CHECK(!card_has_part());
    CHECK_EQ(card_count("/out"), 1);
    check_released();
}

// The target directory's own path decides whether the temporary written there can be removed
// with one typed line: "<target>/tar-<8 hex digits>.part" within 253 bytes, so a target of up to
// 235. One byte more and a deep file is refused before anything is made for it, with what to do;
// files with room beside them are extracted as ever, and so is a deep directory, which needs no
// temporary. The temporary left at the limit is removed by `rm` with a line of 256 bytes, the
// longest that can be typed; with quotes around its path (a space in it) the line would have
// two more, and Lua's os.remove() takes such a path, of up to 255 bytes (docs/files.md).
TEST(xf_a_deep_file_needs_a_target_path_with_room_for_its_temporary) {
    static uint8_t a[32 << 10];
    static char target[260], line[320], want[900], left[600];
    size_t n = 0;
    put_file(a, &n, "dddddddddddd/f", "deep\n", T_ARC, 0644);  // no room beside it at either
    put_dir(a, &n, "eeeeeeeeeeee/sub", T_ARC, 0755);
    put_file(a, &n, "near.txt", "near\n", T_ARC, 0644);
    n = put_end(a, n);
    for (size_t tlen = 235; tlen <= 236; tlen++) {
        setup();
        card_add("/a.tar", false, a, n);
        strcpy(target, "/");
        memset(target + 1, 't', tlen - 1);
        target[tlen] = '\0';
        card_mk(target, true, "", 0);
        snprintf(line, sizeof(line), "tar xf /a.tar -C %s", target);
        // The file's temporary left behind, to see where it was: its delete fails.
        fs_mem_fail_from(FS_MEM_RENAME, 1, FS_NOMEM);
        fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_NOMEM);
        run(line);
        fs_mem_fail(FS_MEM_RENAME, 0, FS_OK);
        fs_mem_fail(FS_MEM_REMOVE, 0, FS_OK);
        snprintf(want, sizeof(want), "%s/eeeeeeeeeeee/sub", target);
        CHECK(card_dir(want));
        CHECK_EQ(card_mtime(want), T_ARC);
        snprintf(want, sizeof(want), "%s/dddddddddddd", target);
        if (tlen == 236) {
            CHECK_HAS("tar: dddddddddddd/f: path too long: no room for its temporary (extract "
                      "into a directory with a shorter path)\n");
            CHECK_HAS("0 files, 2 directories, 2 skipped: ");   // the deep file; near.txt, whose
            CHECK(!card_has(want));                     // rename was made to fail
            CHECK_EQ(card_count(target), 2);            // near.txt's temporary, and eeeeeeeeeeee
            continue;
        }
        CHECK(card_dir(want));
        CHECK_EQ(card_count(want), 0);
        // In the target: near.txt's own temporary and the deep file's, 253 bytes with its path.
        fs_dir_t dir;
        fs_stat_t st;
        left[0] = '\0';
        CHECK_EQ(fs_opendir(&dir, &FS_SYSTEM, target), FS_OK);
        while (fs_readdir(&dir, &st) == FS_OK && st.name[0])
            if (!strncmp(st.name, "tar-", 4))
                snprintf(left, sizeof(left), "%s/%s", target, st.name);
        fs_closedir(&dir);
        CHECK_EQ(strlen(left), PARTNAME_PATH_BYTES);
        snprintf(want, sizeof(want), "tar: dddddddddddd/f: %s is left (remove it)\n", left);
        CHECK_HAS(want);
        CHECK(card_text(left, "deep\n"));
        snprintf(line, sizeof(line), "rm %.300s", left);
        CHECK_EQ(strlen(line), SHELL_LINE_MAX);
        CHECK(strlen("rm \"\"") + strlen(left) > SHELL_LINE_MAX);
        CHECK(strlen(left) <= 255);
        rm_line(line);
        CHECK_EQ(out_len, 0);
        CHECK(!card_has(left));
    }
    check_released();
}

// The card changed while the directories are dated, all the entries being there: said, and failed.
TEST(a_card_changed_while_directories_are_dated_is_a_stop) {
    static uint8_t a[64 << 10];
    static char dirs[16][8];
    static entry_t e[16];
    for (int left = 1; left <= 8; left += 7) {
        setup();
        for (unsigned k = 0; k < 16; k++) {
            snprintf(dirs[k], sizeof(dirs[k]), "d%u", k);
            e[k] = (entry_t){dirs[k], NULL, T_ARC + 2 * k};
        }
        size_t n = archive_of(a, sizeof(a), e, 16);
        card_add("/a.tar", false, a, n);
        card_add("/out", true, "", 0);
        card_add("/two", true, "", 0);
        tick = 20000;
        int failed = failed_calls;
        run("tar xf /a.tar -C /out");
        CHECK_EQ(failed_calls, failed);
        swap_after = steps - left;
        run("tar xf /a.tar -C /two");
        CHECK(swapped);
        CHECK_HAS("stopped: " FILES_CARD_CHANGED);
        CHECK_EQ(failed_calls, failed + 1);
    }
}

// A directory made on the way, then its entry, then a wider one: as the last says.
TEST(x_a_later_wider_entry_of_a_directory_made_on_the_way) {
    static uint8_t a[16 << 10];
    size_t n = 0;
    setup();
    put_file(a, &n, "d/key", "secret\n", T_ARC, 0644);
    put_dir(a, &n, "d", T_ARC, 0700);
    put_dir(a, &n, "d", T_ARC, 0755);
    put_file(a, &n, "e/key", "secret\n", T_ARC, 0644);
    put_dir(a, &n, "e", T_ARC, 0755);
    put_dir(a, &n, "e", T_ARC, 0500);
    n = put_end(a, n);
    card_add("/a.tar", false, a, n);
    card_mk("/out", true, "", 0);
    run("tar xf /a.tar -C /out");
    CHECK_EQ(mode_of("/out/d").mode, 0755);
    CHECK_EQ(mode_of("/out/e").mode, 0500);
    CHECK_EQ(mode_of("/out/d").mtime.sec, T_ARC);
    check_released();
}

#ifdef SOS_TAR_PROGRAM
// --- pkg's last step with a program (tests/put_program.c): over the one it replaces, and no more open than root left that ---
static int put_it(char *to) {
    static char put[] = "put", from[] = "/new", root[] = "0";
    char *argv[] = {put, from, to, root, NULL};
    return tar_program_run(SOS_PUT_PROGRAM, &sh, 4, argv);
}
TEST(program_pkg_puts_in_place_stays_closed) {
    static const struct { uint16_t gid; unsigned had, has; } was[] = {
        {0, 0755, 0755}, {0, 0700, 0700}, {0, 0750, 0750}, {0, 0777, 0755}, {0, 0644, 0644},
        {1005, 0750, 0750}, {1005, 0705, 0705}, {1005, 0755, 0755}, {1005, 0770, 0750}, {1005, 06750, 0750},
    };
    for (unsigned i = 0; i < sizeof(was) / sizeof(was[0]); i++) {
        setup();
        card_mk("/b", true, "", 0);
        card_mk("/b/p", false, "old\n", 4);
        card_mk("/new", false, "new\n", 4);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/new", 0755), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_ROOT, "/b/p", 0, was[i].gid), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_ROOT, "/b/p", was[i].had), FS_OK);
        CHECK_EQ(put_it((char[]){"/b/p"}), FS_OK);
        fs_stat_t st;
        CHECK_EQ(fs_stat(&FS_ROOT, "/b/p", &st), FS_OK);
        CHECK_EQ(st.mode, was[i].has);
        CHECK_EQ(st.gid, was[i].gid);
        CHECK_EQ(st.uid, 0);
        CHECK(card_text("/b/p", "new\n") && !card_has("/new"));
    }
    setup();                                            // none there yet
    card_mk("/new", false, "new\n", 4);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/new", 0755), FS_OK);
    CHECK_EQ(put_it((char[]){"/p"}), FS_OK);
    CHECK_EQ(mode_of("/p").mode, 0755);
}

// --- the program: what comes between two of its calls ---
//
// On the card each of its calls is whole and another command may run before the next. These go through a run call by call: at each one
// in turn the run ends, or the card is another, or somebody does something to a name it works on.

static const char *far_dir(void) {      // a deep one: its temporary is made in the target directory
    static char name[300];
    snprintf(name, sizeof(name), "%.*s", (int)(strrchr(end_far(), '/') - end_far() - 5), end_far() + 5);
    return name;
}

// /out as it is before, and /a.tar over it: a file replaced, one in an empty directory's place, a directory in a file's place, a new
// file, a deep one and a directory made on the way.
static void calls_setup(void) {
    static uint8_t a[16 << 10];
    static char name[320];
    setup();
    size_t n = 0;
    put_dir(a, &n, "d", T_ARC, 0750);
    put_file(a, &n, "d/f", "new f\n", T_ARC, 0640);
    put_file(a, &n, "e", "new e\n", T_ARC, 0640);
    put_dir(a, &n, "g", T_ARC, 0750);
    put_file(a, &n, "n/x", "new x\n", T_ARC, 0640);
    snprintf(name, sizeof(name), "%s/f", far_dir());
    put_file(a, &n, name, "new deep\n", T_ARC, 0640);
    n = put_end(a, n);
    card_add("/a.tar", false, a, n);
    card_mk("/out", true, "", 0);
    card_mk("/out/d", true, "", 0);
    card_mk("/out/d/f", false, "old f\n", 6);
    card_mk("/out/e", true, "", 0);
    card_mk("/out/g", false, "old g\n", 6);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/out/d/f", 0600), FS_OK);
}

// What may be at `path` during a run or after a stop: nothing, what was there before (`old`, NULL: nothing was), or the whole new file
// with its date, and with its mode or still private.
static void old_or_new(const char *path, const char *old, const char *new) {
    fs_stat_t st;
    if (!card_has(path) || fs_stat(&FS_ROOT, path, &st) != FS_OK)
        return;
    if (st.kind == FS_KIND_DIR || (old && card_text(path, old)))
        return;
    CHECK(card_text(path, new));
    CHECK_EQ(st.mtime.sec, T_ARC);
    CHECK(st.mode == 0640 || st.mode == 0600);
}

TEST(program_stopped_at_each_call_leaves_whole_files) {
    calls_setup();
    run("tar xf /a.tar -C /out");
    CHECK_HAS("4 files, ");
    CHECK_HAS(" 0 skipped: ");
    static char far[330];
    snprintf(far, sizeof(far), "/out/%s/f", far_dir());
    CHECK(card_text("/out/d/f", "new f\n") && card_text("/out/e", "new e\n") && card_text("/out/n/x", "new x\n"));
    CHECK(card_text(far, "new deep\n") && card_dir("/out/g"));
    CHECK_EQ(mode_of(far).mode, 0640);
    CHECK_EQ(mode_of("/out/g").mode, 0750);
    const int all = steps;
    CHECK(all > 30);
    for (int k = 0; k < all; k++) {
        calls_setup();
        cancel_after = k;
        stop_first = !k;
        run("tar xf /a.tar -C /out");
        stop_first = false;
        CHECK(!card_has_part());
        old_or_new("/out/d/f", "old f\n", "new f\n");
        CHECK(card_has("/out/d/f"));        // one takes the other's place
        old_or_new("/out/e", NULL, "new e\n");
        old_or_new("/out/g", "old g\n", "");
        old_or_new("/out/n/x", NULL, "new x\n");
        old_or_new(far, NULL, "new deep\n");
        check_released();
    }
}

TEST(program_stopped_at_each_call_leaves_the_old_archive_or_the_new) {
    static tt_entry_t e[32];
    for (int force = 0; force < 2; force++) {
        int all = 1;
        for (int k = -1; k < all; k++) {    // the first: whole
            setup();
            c_tree(e);
            if (force) {
                card_mk("/a.tar", false, "the old one", 11);
                CHECK_EQ(fs_set_owner(&FS_ROOT, "/a.tar", 1001, 1001), FS_OK);
                CHECK_EQ(fs_set_mode(&FS_ROOT, "/a.tar", 0640), FS_OK);
            }
            cancel_after = k > 0 ? k : 0;
            stop_first = !k;
            run(force ? "tar cf a.tar -f t" : "tar cf a.tar t");
            stop_first = false;
            if (k < 0)
                all = steps;
            CHECK(!card_has_part());
            bool there = card_has("/a.tar");
            CHECK(there || (!force && k >= 0));
            if (there && !(force && card_text("/a.tar", "the old one"))) {
                fs_stat_t st = mode_of("/a.tar");
                CHECK(st.size % 10240 == 0 && st.size > 20480);
                CHECK_EQ(st.mode, force ? 0640 : 0644);
                CHECK_EQ(st.uid, force ? 1001 : 0);
            }
            check_released();
        }
        CHECK(all > 100);
    }
}

// What is on the card, in one number: names, kinds, modes, owners, a file's date and content. Not a directory's date: a file that was
// made and has gone changes it.
static uint64_t card_sum(const char *dir) {
    uint64_t sum = 0;
    fs_dir_t d;
    static fs_stat_t e;
    CHECK_EQ(fs_opendir(&d, &FS_ROOT, dir), FS_OK);
    while (fs_readdir(&d, &e) == FS_OK && e.name[0]) {
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", strcmp(dir, "/") ? dir : "", e.name);
        bool is_dir = e.kind == FS_KIND_DIR;
        uint64_t h = 1469598103934665603ull;
        for (const char *p = path; *p; p++)
            h = (h ^ (uint8_t)*p) * 1099511628211ull;
        h = (h ^ e.mode ^ (uint64_t)e.uid << 16 ^ (uint64_t)e.gid << 32 ^ (uint64_t)e.kind << 48) * 1099511628211ull;
        if (!is_dir) {
            size_t len;
            const uint8_t *data = card_data(path, &len);
            h = (h ^ (uint64_t)e.mtime.sec) * 1099511628211ull;
            for (size_t i = 0; data && i < len; i++)
                h = (h ^ data[i]) * 1099511628211ull;
        }
        sum += h;
        if (is_dir)
            sum += card_sum(path);
    }
    fs_closedir(&d);
    return sum;
}

static uint64_t new_card_sum;
static bool bare;                       // it has the directories alone: no name that a file would take is taken

// Another card, with the same names on it.
static void new_card(void) {
    fs_mem_card_change(false);
    static const char *const files[] = { "/a.tar", "/a.tar.part", "/out/d/f", "/out/d/f.part", "/out/n/x", "/out/g", "/t/a.txt" };
    static const char *const dirs[] = { "/out", "/out/d", "/out/n", "/out/e", "/t" };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(*dirs); i++) {
        CHECK_EQ(fs_mkdir(&FS_ROOT, dirs[i]), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_ROOT, dirs[i], OTHER_MODE), FS_OK);
    }
    for (size_t i = 0; !bare && i < sizeof(files) / sizeof(*files); i++) {
        CHECK_EQ(fs_mem_put(files[i], "theirs", 6), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_ROOT, files[i], OTHER_UID, OTHER_UID), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_ROOT, files[i], 0604), FS_OK);
    }
    new_card_sum = card_sum("/");
}

// One call is between the look at what is in an entry's way and its removal, which names no card: a file and an empty directory that
// have just that name on a card put in there are lost. Nothing else, and at no other call.
TEST(program_changes_nothing_on_another_card) {
    static tt_entry_t e[32];
    int lost = 0;
    for (int make = 0; make < 2; make++) {
        int all = 1;
        for (int k = 0; k < all; k++) {
            if (make) {
                setup();
                c_tree(e);
                card_mk("/a.tar", false, "the old one", 11);
            } else {
                calls_setup();
            }
            at_call = k;
            at_call_do = k ? new_card : NULL;
            run(make ? "tar cf a.tar -f t" : "tar xf /a.tar -C /out");
            if (!k) {
                all = steps;
                continue;
            }
            CHECK_EQ(at_call_do == NULL, 1);
            uint64_t was = new_card_sum;
            if (!card_has("/out/g") || !card_has("/out/e")) {
                lost++;
                bool file = !card_has("/out/g");
                CHECK(file ? card_has("/out/e") : card_has("/out/g"));
                CHECK_EQ(file ? fs_mem_put("/out/g", "theirs", 6) : fs_mkdir(&FS_ROOT, "/out/e"), FS_OK);
                CHECK_EQ(fs_set_owner(&FS_ROOT, "/out/g", OTHER_UID, OTHER_UID), FS_OK);
                CHECK_EQ(fs_set_mode(&FS_ROOT, file ? "/out/g" : "/out/e", file ? 0604 : OTHER_MODE), FS_OK);
            }
            if (card_sum("/") != was)
                fprintf(stderr, "  %s, call %d of %d: %s\n", make ? "c" : "x", k, all, out);
            CHECK(card_sum("/") == was);
            CHECK_NOT("the card failed");
            check_released();
        }
    }
    CHECK_EQ(lost, 2);
}

// The same with no name taken there, and the archive from the card or from a pipe, which goes on after the change: nothing of it is
// written there. Only the empty directory in an entry's way is lost, as above.
TEST(program_writes_nothing_on_another_card) {
    bare = true;
    for (int piped = 0; piped < 2; piped++) {
        int all = 1, lost = 0;
        for (int k = 0; k < all; k++) {
            calls_setup();
            if (piped) {
                size_t len;
                const uint8_t *a = card_data("/a.tar", &len);
                memcpy(in_data, a, len);
                in_len = len, in_pos = 0, in_piped = true;
            }
            at_call = k;
            at_call_do = k ? new_card : NULL;
            run(piped ? "tar x -C /out" : "tar xf /a.tar -C /out");
            in_piped = false;
            if (!k) {
                all = steps;
                CHECK_HAS("4 files, ");
                k += piped;                 // before the second call it hasn't looked yet: then the other is the one it begins on
                continue;
            }
            CHECK_EQ(at_call_do == NULL, 1);
            if (!card_has("/out/e")) {
                lost++;
                CHECK_EQ(fs_mkdir(&FS_ROOT, "/out/e"), FS_OK);
                CHECK_EQ(fs_set_mode(&FS_ROOT, "/out/e", OTHER_MODE), FS_OK);
            }
            if (card_sum("/") != new_card_sum)
                fprintf(stderr, "  %s, call %d of %d: %s\n", piped ? "pipe" : "file", k, all, out);
            CHECK(card_sum("/") == new_card_sum);
            check_released();
        }
        CHECK_EQ(lost, 1);
    }
    bare = false;
}

// An entry for a directory that an entry in it had made before: as soon as the next entry is there, it is as narrow as it says.
TEST(program_stopped_leaves_no_directory_wider_than_its_entry) {
    static uint8_t a[16 << 10];
    size_t n = 0;
    put_file(a, &n, "d/key", "secret\n", T_ARC, 0644);
    put_dir(a, &n, "d", T_ARC, 0700);
    put_file(a, &n, "z", "z\n", T_ARC, 0644);
    n = put_end(a, n);
    int all = 1, seen = 0;
    for (int k = 0; k < all; k++) {
        setup();
        card_add("/a.tar", false, a, n);
        card_mk("/out", true, "", 0);
        cancel_after = k ? k : 100000;
        run("tar xf /a.tar -C /out");
        if (!k)
            all = steps;
        if (card_has("/out/z")) {
            seen++;
            CHECK_EQ(mode_of("/out/d").mode, 0700);
        }
    }
    CHECK(seen > 1);
}

// The same while it works and waits for nothing: after a quarter of a second.
TEST(program_says_names_while_it_works) {
    int pieces[2];
    for (int slow = 0; slow < 2; slow++) {
        calls_setup();
        tick = slow ? 300000 : 0;
        writes = 0;
        run("tar tf /a.tar");
        CHECK_HAS("UTC     d/f\n");
        pieces[slow] = writes;
    }
    CHECK(pieces[1] > pieces[0] + 1);
}

// Somebody puts a thing back in an entry's way each time: the entry is skipped and the run goes on with the next.
static const char *put_back;
static bool put_back_dir;
static void puts_back(void) {
    if (!card_has(put_back))
        CHECK_EQ(put_back_dir ? fs_mkdir(&FS_ROOT, put_back) : fs_mem_put(put_back, "theirs", 6), FS_OK);
}

TEST(program_does_not_clear_a_way_for_ever) {
    for (int dir = 0; dir < 2; dir++) {
        calls_setup();
        put_back = dir ? "/out/e" : "/out/g";   // a directory in a file's way, a file in a directory's
        put_back_dir = dir;
        each_call_do = puts_back;
        cancel_after = 2000;
        run("tar xf /a.tar -C /out");
        each_call_do = NULL;
        CHECK(steps < 2000);
        CHECK_HAS(dir ? "tar: e: something is in the way again\n" : "tar: g/: something is in the way again\n");
        CHECK_HAS(" 1 skipped: ");
        CHECK(card_text("/out/n/x", "new x\n"));
        CHECK(!card_has_part());
        check_released();
    }
}

// What somebody puts under a file's name after the look at it stays, where nothing may be replaced.
static bool did_put;
static void put_theirs(void) {
    did_put = !card_has("/out/n/x") && card_dir("/out/n");
    if (did_put)
        CHECK_EQ(fs_mem_put("/out/n/x", "theirs", 6), FS_OK);
}

TEST(program_replaces_nothing_put_there_meanwhile_with_k) {
    int all = 1, put = 0;
    for (int k = 0; k < all; k++) {
        calls_setup();
        did_put = false;
        at_call = k;
        at_call_do = k ? put_theirs : NULL;
        run("tar xkf /a.tar -C /out");
        if (!k)
            all = steps;
        if (did_put) {
            put++;
            CHECK(card_text("/out/n/x", "theirs"));
            CHECK(!card_has_part());
        }
        check_released();
    }
    CHECK(put > 3);
}

// The archive that is replaced gets another name meanwhile: it is known by what it is.
static void rename_old(void) {
    CHECK_EQ(fs_rename(&FS_ROOT, "/t/a.tar", "/t/zz.tar", 0), FS_OK);
}

TEST(program_knows_the_old_archive_by_another_name) {
    int all = 1, known = 0;
    for (int k = 0; k < all; k++) {
        setup();
        card_mk("/t", true, "", 0);
        card_mk("/t/one", false, "1", 1);
        card_mk("/t/a.tar", false, "the old one", 11);
        at_call = k;
        at_call_do = k && k < all - 2 ? rename_old : NULL;
        run("tar cf /t/a.tar -f t");
        if (!k)
            all = steps / 2;                // later its name is the new one's
        known += out && strstr(out, "tar: t/zz.tar: the archive itself, skipped\n") != NULL;
        check_released();
    }
    CHECK(known > 0);
}

// Somebody takes the file away or writes it anew, and a reader without their rights gives way.
static bool take_writes;
static void take(void) {
    if (!take_writes) {
        CHECK_EQ(fs_remove(&FS_ROOT, "/t/theirs"), FS_OK);
        return;
    }
    static fs_file_t f;
    size_t put;
    CHECK_EQ(fs_open(&f, &FS_ROOT, "/t/theirs", FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC), FS_OK);
    CHECK_EQ(fs_write(&f, "written anew", 12, &put), FS_OK);
    CHECK_EQ(fs_close(&f), FS_OK);
}

// It is in the archive with its text, or the run has failed and says so: never as an empty one.
TEST(program_packs_no_file_taken_meanwhile_as_an_empty_one) {
    for (int w = 0; w < 2; w++) {
        int all = 1, said = 0;
        for (int k = 0; k < all; k++) {
            setup();
            card_mk("/t", true, "", 0);
            card_mk("/t/theirs", false, "their text", 10);
            CHECK_EQ(fs_set_mode(&FS_ROOT, "/t/theirs", 0644), FS_OK);
            card_mk("/mine", true, "", 0);
            CHECK_EQ(fs_set_mode(&FS_ROOT, "/mine", 0777), FS_OK);
            sh.io = &io_ssh;
            sh.login_uid = 1001;
            take_writes = w;
            at_call = k;
            at_call_do = k ? take : NULL;
            int failed = failed_calls;
            run("tar cf /mine/a.tar -C / t");
            sh.io = &io_console;
            sh.login_uid = SHELL_UID_ROOT;
            if (!k)
                all = steps;
            size_t len = 0;
            const uint8_t *a = card_data("/mine/a.tar", &len);
            for (size_t at = 0; a && at + 512 <= len; at += 512)
                if (!strcmp((const char *)a + at, "t/theirs"))
                    CHECK(strtoul((const char *)a + at + 124, NULL, 8) >= 10);
            if (failed_calls > failed) {
                CHECK_HAS("t/theirs: ");
                said++;
            }
            check_released();
        }
        CHECK(said > 0);
    }
}

// Another directory of the runner's, private, gets the name of one that the run made.
static void swap_dirs(void) {
    if (card_has("/out/d"))
        CHECK_EQ(fs_rename(&FS_ROOT, "/out/d", "/out/away", 0), FS_OK);
    CHECK_EQ(fs_rename(&FS_ROOT, "/out/mine", "/out/d", 0), FS_OK);
}

TEST(program_opens_no_directory_that_it_did_not_make) {
    for (int wide = 0; wide < 2; wide++) {
        static uint8_t a[16 << 10];
        size_t n = 0;
        put_file(a, &n, "d/key", "secret\n", T_ARC, 0644);
        put_dir(a, &n, "d", T_ARC, wide ? 0755 : 0700);
        put_dir(a, &n, "d", T_ARC, wide ? 0750 : 0755);
        put_file(a, &n, "z", "z\n", T_ARC, 0644);
        n = put_end(a, n);
        int all = 1;
        for (int k = 0; k < all; k++) {
            setup();
            card_add("/a.tar", false, a, n);
            card_mk("/out", true, "", 0);
            card_mk("/out/mine", true, "", 0);
            CHECK_EQ(fs_set_mode(&FS_ROOT, "/out/mine", 0700), FS_OK);
            at_call = k;
            at_call_do = k ? swap_dirs : NULL;
            run("tar xf /a.tar -C /out");
            if (!k)
                all = steps;
            CHECK_EQ(mode_of(k ? "/out/d" : "/out/mine").mode, 0700);
            check_released();
        }
    }
}

// No archive named, no pipe and no terminal (a script's line with its output in a file).
TEST(program_without_an_archive_or_a_pipe_says_so) {
    setup();
    run("tar x");
    CHECK_HAS("tar: no archive: give f <archive>, or pipe one in\n");
    CHECK_NOT("archive ends early");
}

// Names are out before it waits for more of the pipe; and when nobody reads them it ends.
TEST(program_says_names_before_it_waits) {
    calls_setup();
    tick = 0;                           // no quarter of a second goes by
    size_t len;
    const uint8_t *a = card_data("/a.tar", &len);
    memcpy(in_data, a, len);
    int all = 0;
    for (int k = 0; k < 2; k++) {
        in_len = len, in_pos = 0, in_piped = true;
        cancel_after = k ? all : 100000;
        run("tar t");
        if (k)
            CHECK_HAS("bbb/f\n");         // the last one
        all = last_read;                    // the end of the pipe, which it waits for
    }
    in_pos = 0;
    cancel_after = 100000;
    tar_program_write_fails = true;
    writes = 0;
    run("tar t");
    tar_program_write_fails = false;
    in_piped = false;
    CHECK_EQ(writes, 1);                    // it ends there
    CHECK_NOT("d/");
    CHECK(failed_calls > 0);
}

// What comes after it is told that the output isn't whole, but not because a path was skipped.
TEST(program_says_that_its_output_is_cut) {
    calls_setup();
    size_t len;
    const uint8_t *a = card_data("/a.tar", &len);
    memcpy(in_data, a, len);
    in_len = 1300, in_pos = 0, in_piped = true;     // in the first file
    cancel_after = 100000;
    failed_calls = failed_cut = 0;
    run("tar t");
    in_piped = false;
    CHECK(failed_calls > 0 && failed_cut > 0);
    out_piped = msgs_apart = true;
    failed_calls = failed_cut = 0;
    run("tar c nothing-here a.tar");
    CHECK(failed_calls > 0 && !failed_cut);
    failed_calls = failed_cut = 0;
    run("tar c a.tar");
    CHECK(!failed_calls);
    out_piped = msgs_apart = false;
}

// Somebody else moves what is at `seized` away, if anything is, and puts something of their own there.
static const char *seized;
static bool seized_dir;

static void seize(void) {
    if (card_has(seized))
        (void)fs_rename(&FS_ROOT, seized, "/out/away", 0);
    if (card_has(seized))
        return;                             // the run writes it: it can't be taken away
    if (fs_mem_put("/made", "theirs", 6) != FS_OK || (seized_dir && (fs_remove(&FS_ROOT, "/made"), fs_mkdir(&FS_ROOT, "/made")) != FS_OK))
        CHECK(!"no such thing made");
    CHECK_EQ(fs_set_owner(&FS_ROOT, "/made", OTHER_UID, OTHER_UID), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_ROOT, "/made", 0604), FS_OK);
    if (fs_rename(&FS_ROOT, "/made", seized, 0) != FS_OK)
        card_remove("/made");               // its directory isn't there yet
}

// Whose it is and its mode are as they were: for a file with their text, and for a directory with their owner.
static void theirs_kept(const char *dir) {
    fs_dir_t d;
    static fs_stat_t e;
    CHECK_EQ(fs_opendir(&d, &FS_ROOT, dir), FS_OK);
    while (fs_readdir(&d, &e) == FS_OK && e.name[0]) {
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", strcmp(dir, "/") ? dir : "", e.name);
        const fs_stat_t is = e;
        bool theirs = is.kind == FS_KIND_DIR ? is.uid == OTHER_UID : card_text(path, "theirs");
        if (theirs) {
            CHECK_EQ(is.uid, OTHER_UID);
            CHECK_EQ(is.gid, OTHER_UID);
            CHECK_EQ(is.mode, 0604);
        }
        if (is.kind == FS_KIND_DIR)
            theirs_kept(path);
    }
    fs_closedir(&d);
}

TEST(program_leaves_what_somebody_puts_there_meanwhile) {
    static tt_entry_t e[32];
    static char far_part[300];
    calls_setup();
    snprintf(far_part, sizeof(far_part), "%s", far_next("tar", "/out"));
    static const struct { const char *path; bool make, keeps; } NAMES[] = {
        { "/out/d", false, true }, { "/out/d/f", false, false }, { "/out/d/f.part", false, true }, { "/out/e", false, false },
        { "/out/g", false, false }, { "/out/n", false, false }, { "/out/n/x", false, false }, { "/out/n/x.part", false, true },
        { far_part, false, true }, { "/a.tar.part", true, true }, { "/a.tar", true, false },
    };
    for (size_t i = 0; i < 2 * (sizeof(NAMES) / sizeof(*NAMES)); i++) {
        const char *path = NAMES[i / 2].path;
        bool make = NAMES[i / 2].make;
        int all = 1, put = 0;
        for (int k = 0; k < all; k++) {
            if (make) {
                setup();
                c_tree(e);
                card_mk("/a.tar", false, "the old one", 11);
                card_mk("/out", true, "", 0);
            } else {
                calls_setup();
                (void)far_next("tar", "/out");
            }
            seized = path;
            seized_dir = i % 2;
            at_call = k;
            at_call_do = k ? seize : NULL;
            run(make ? "tar cf a.tar -f t" : "tar xf /a.tar -C /out");
            if (!k) {
                all = steps;
                continue;
            }
            theirs_kept("/");
            CHECK(!card_has("/made"));
            if (card_has(path) && mode_of(path).uid == OTHER_UID)
                put++;
            else if (!strcmp(path + strlen(path) - 5, ".part"))
                CHECK(!card_has_part());    // their name may be gone with its directory; ours is never left
            if (out && strstr(out, " is left: "))
                fprintf(stderr, "  %s call %d: %s", path, k, out);
            CHECK_NOT("the card failed");
            check_released();
        }
        CHECK(put > 0);
    }
}
#endif

TEST_MAIN(
    RUN(xf_stopped_dates_sixteen_directories_and_leaves_the_rest_as_made);
    RUN(xf_gives_a_directory_made_on_the_way_its_entrys_mode);
    RUN(xf_finishes_only_the_directory_it_made);
    RUN(xf_keeps_the_identity_of_the_directory_it_made_when_its_entry_comes_again);
    RUN(xf_stopped_finishes_only_the_directories_it_made);
    RUN(xf_takes_an_entry_for_a_directory_made_on_the_way_only_with_its_identity);
    RUN(xf_asks_a_made_directorys_identity_as_it_makes_it);
    RUN(xf_says_once_that_a_directory_it_made_is_gone);
    RUN(xf_says_nothing_of_a_directory_it_may_not_look_at);
#ifndef SOS_EXT4_TWIN_TEST
    RUN(xf_finishes_only_the_directory_it_made_when_the_pool_is_full);
    RUN(xf_stopped_finishes_the_directory_under_way_only_if_it_is_the_one_it_made);
    RUN(xf_takes_a_later_entry_for_a_directory_made_with_no_room_only_with_its_identity);
    RUN(xf_takes_a_directory_made_on_the_way_without_its_identity_as_one_that_was_there);
    RUN(xf_remembers_a_directory_made_on_the_way_twice_and_one_from_an_entry_once);
    RUN(xf_a_deep_file_whose_name_is_taken_meanwhile_is_still_moved_or_removed);
    RUN(xf_skips_a_directory_whose_identity_it_cannot_read);
    RUN(xf_asks_the_card_three_times_for_a_directory_at_the_end);
    RUN(xf_stopped_with_the_pool_full_asks_the_card_no_more_than_for_sixteen);
    RUN(xf_gives_a_directory_made_again_by_its_entry_the_entrys_mode);
    RUN(xf_sets_the_mode_of_a_directory_made_before_when_the_pool_is_full);
    RUN(xf_stopped_after_an_error_keeps_the_errors_reason);
    RUN(a_card_changed_and_a_stop_while_directories_are_dated_is_the_cards_change);
    RUN(xf_stopped_says_in_the_log_only_what_it_left);
#endif
    RUN(xf_extracts_an_entry_at_511_bytes_and_refuses_one_at_512);
    RUN(xf_a_deep_file_through_the_target_directory_meets_what_is_in_its_way);
    RUN(xf_a_deep_files_temporary_stays_private_until_it_is_in_place);
    RUN(xf_puts_only_the_file_it_wrote_in_place_from_the_target_directory);
    RUN(xf_sets_a_files_mode_as_it_closes_it);
    RUN(xf_skips_a_file_whose_close_with_its_mode_fails);
    RUN(xf_a_file_whose_cut_temporary_would_be_itself_comes_through_the_target);
    RUN(xf_records_the_temporary_it_makes_in_a_protected_target);
    RUN(xf_asks_for_a_files_directory_once);
    RUN(xf_skips_a_file_whose_remembered_directory_is_gone);
    RUN(xf_a_deep_file_needs_a_target_directory_it_can_write_in);
    RUN(xf_a_deep_file_needs_a_target_path_with_room_for_its_temporary);
    RUN(a_card_changed_while_directories_are_dated_is_a_stop);
#ifdef SOS_TEST_COMMANDS
    RUN(xf_remembers_what_mem_limit_tar_sets);
#endif
#ifdef SOS_TAR_PSRAM
    RUN(the_jobs_are_in_the_pool_and_not_counted_against_sram);
#endif
    names();
    RUN(the_table_follows_the_rule);
    RUN(c_to_the_output_is_the_archive);
    RUN(cv_to_the_output_keeps_the_names_out_of_the_archive);
    RUN(c_to_the_output_reads_back);
    RUN(c_to_the_output_stopped);
    RUN(c_to_the_output_past_a_skipped_path);
#ifdef SOS_EXT4_TWIN_TEST
    RUN(c_leaves_a_link_out);
#endif
    RUN(x_and_t_from_a_pipe);
    RUN(x_from_a_pipe_keeps_the_safety_rules);
    RUN(x_from_a_failed_pipe_leaves_no_part);
    RUN(x_from_a_pipe_usage_and_memory);
    RUN(xf_each_format);
    RUN(xf_past_the_kept_directories_a_mode_that_shuts_the_owner_out_waits_for_nothing);
    RUN(xf_strips_set_id_and_keeps_sticky_on_directories_only);
    RUN(xf_stops_when_the_card_changes_and_deletes_nothing);
    RUN(xf_never_overwrites_a_part);
    RUN(cf_never_overwrites_a_part);
    RUN(cf_leaves_another_file_in_the_temporarys_place);
    RUN(cf_f_replaces_an_archive_and_keeps_the_new_one_while_the_old_is_open);
    RUN(xf_v7_b256_signed_global);
    RUN(xf_an_unreadable_date_gets_the_extraction_time);
    RUN(tf_lists_and_says_what_xf_would_skip);
    RUN(tf_is_paced_by_the_terminal);
    RUN(xf_safety_rules);
    RUN(xf_takes_deep_names_a_directory_at_a_time);
    RUN(xf_at_most_32_directories_deep);
    RUN(xf_stopped_at_any_piece_leaves_a_whole_file);
    RUN(xf_a_card_change_at_any_piece_leaves_a_whole_file);
    RUN(xf_a_file_that_appears_meanwhile);
    RUN(xf_a_failure_at_any_piece_leaves_a_whole_file);
#ifdef SOS_EXT4_TWIN_TEST
    RUN(xf_a_power_cut_at_any_write_leaves_a_whole_file);
#endif
    RUN(xf_pax_and_long_names);
    RUN(xf_fails_when_an_entry_is_missing_afterwards);
    RUN(cf_fails_when_an_entry_is_missing_from_the_archive);
    RUN(existing_files_are_replaced_unless_k);
    RUN(x_over_what_is_there_as_gnu_tar);
    RUN(stops_leave_no_part);
    RUN(no_size_limit_on_the_card);
    RUN(usage_dirs_memory_one_at_a_time);
    RUN(cf_round_trip);
    RUN(cf_stops_when_the_card_changes_and_deletes_nothing);
    RUN(x_a_later_wider_entry_of_a_directory_made_on_the_way);
    RUN(czf_round_trip);
    RUN(archives_and_their_files_are_written_in_whole_pieces);
    RUN(cf_names_as_given);
    RUN(cf_skips);
    RUN(cf_depth_and_name_limits);
    RUN(cf_names_xf_can_restore);
    RUN(a_254_byte_names_temporary_is_cut);
    RUN(cf_refuses_an_archive_with_no_room_for_its_temporary);
    RUN(xf_dates_a_file_synced_just_before_its_close);
    RUN(xf_stops_at_a_decode_error_inside_a_file);
    RUN(x_from_a_pipe_does_not_wait_past_a_files_end);
    RUN(czf_whose_last_write_fails_makes_no_archive);
    RUN(x_plain_from_a_pipe_does_not_wait_past_a_files_end);
    RUN(cf_whose_last_write_fails_makes_no_archive);
    RUN(xf_checks_the_gzip_trailer_after_the_end_marker);
    RUN(xf_looks_names_up_few_times);
    RUN(tar_keeps_modes_and_gives_files_to_the_extractor);
    RUN(xf_decides_at_the_rename_in_a_new_directory);
    RUN(xf_ignores_an_mtime_past_the_cards_range);
    RUN(cf_stops);
    RUN(x_and_c_change_a_protected_path_as_the_console);
    RUN(a_colon_or_a_control_character_is_a_names_byte);
    RUN(xf_draws_a_progress_line_on_a_terminal);
    RUN(no_progress_line_without_a_terminal_with_v_into_a_pipe_or_listing);
    RUN(cf_draws_a_progress_line_and_says_its_rate);
    RUN(one_log_line_at_the_end);
    RUN(xf_dates_directories_after_the_last_entry);
    RUN(xf_dates_twenty_directories_after_the_last_entry);
    RUN(xf_dates_a_directory_as_it_is_made_when_the_pool_is_full);
    RUN(xf_fits_a_directory_into_the_pool_to_the_byte);
#ifndef SOS_EXT4_TWIN_TEST
    RUN(xf_dates_87_directories_with_paths_of_30_bytes);
#endif
    RUN(xf_dates_directories_when_stopped);
    RUN(xf_dates_a_directory_whose_entry_comes_after_its_files);
    RUN(xf_dates_a_directory_listed_twice_by_its_later_entry);
    RUN(xf_tells_a_made_path_from_another);
    RUN(xf_remembers_paths_across_blocks);
    RUN(xf_remembers_at_most_the_boards_default);
    RUN(xf_finds_a_directory_it_no_longer_remembers);
    RUN(xf_remembers_what_the_heap_allows);
#ifdef SOS_TAR_PROGRAM
    RUN(program_stopped_at_each_call_leaves_whole_files);
    RUN(program_stopped_at_each_call_leaves_the_old_archive_or_the_new);
    RUN(program_pkg_puts_in_place_stays_closed);
    RUN(program_changes_nothing_on_another_card);
    RUN(program_leaves_what_somebody_puts_there_meanwhile);
    RUN(program_writes_nothing_on_another_card);
    RUN(program_stopped_leaves_no_directory_wider_than_its_entry);
    RUN(program_without_an_archive_or_a_pipe_says_so);
    RUN(program_says_that_its_output_is_cut);
    RUN(program_says_names_before_it_waits);
    RUN(program_says_names_while_it_works);
    RUN(program_does_not_clear_a_way_for_ever);
    RUN(program_replaces_nothing_put_there_meanwhile_with_k);
    RUN(program_knows_the_old_archive_by_another_name);
    RUN(program_packs_no_file_taken_meanwhile_as_an_empty_one);
    RUN(program_opens_no_directory_that_it_did_not_make);
#endif
    fs_mem_reset();
    free(out);
)
