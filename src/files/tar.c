// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tar tf and tar xf (docs/design/archives.md §6): an archive on the card, plain or gzipped (known
// by its first two bytes, decoded in the same pass by files/gz.h), read by files/tar_parse.h as a
// shell job. The command's words are read here for tar cf and czf too, which tar_create.c runs.
//
// Each step does a bounded amount of work for STEP_US: a 4 KB read from the card, inflate into a
// 4 KB buffer, a header, or a piece of an entry's data written to its file. `tf` prints a line per
// entry through shell_write(), as fast as shell_write_space() lets it, so `| grep` and `| more`
// work. `xf` writes each file to <name>.part and renames it into place at its end; Ctrl-C, a
// read or write error, or a bad header stops the job and deletes the .part, and what was
// extracted stays.
//
// The archive comes from elsewhere, so every name passes §6.3's rules before anything is created:
// tar_name_clean() (leading '/' removed and said once; "..", names the card refuses and lengths
// refused), the joined path checked to stay under the target, files_write_allowed() on every
// create, never the archive itself. The paths this run created are kept as hashes. The same name
// twice: the later one wins, as Unix tar; a name differing only in case is another file (a name
// is its bytes on the card). An existing file not made by this run is not replaced without -f
// (files_install_part() moves the old one aside).
//
// Lookups (#681): each costs a read of the directory (under FatFs, which had no directory index,
// from its start, so a large directory's extraction grew with the square of its size). A new file
// costs three: its .part's create, and the rename's two (the .part, then the free name). The rename
// refuses a name that exists (FS_EXIST), so a file in a directory this run made isn't looked up
// before it's written (anything in its way was made by this run, or turns up at the rename);
// elsewhere it is, so that an existing file is skipped before its data is written. Directories this
// run made aren't asked about again (make_parents()).
//
// Progress (#679): the summary has the size, time and rate, and xf writes one log line at its
// end. On a terminal, without v, xf redraws a progress line (shell/progline.h) at the end of a
// step when it's due: the counts, the archive's read position as a percentage (none from a
// pipe), the rate and the current entry's directory. Every message clears it first.
//
// Dates: the card keeps UTC (time/README.md), as the header does, so the date is stored as it
// is. A file gets it as its .part closes (fs_close_at(): no lookup). A directory is dated after
// the last entry (fs_set_times()), as GNU tar does: every entry made in a directory
// stamps it (ext4.md §4.4), so a date set as it is made would not last. A directory this run
// made gets the date of its directory entry, also one that comes after the directory was made
// (by make_parents() for an earlier name, find -depth's order), and the later one of an entry
// listed twice, as GNU tar does; one that was there before the run keeps its own, as does one
// made on the way that has no entry of its own. The run keeps the first DIR_DATES of them (path
// and date) in the job; past that one is dated as its entry comes and the log says so once, so
// the rest keep the extraction's date. A stopped run sets the dates it kept too, unless the card
// changed (its paths are another card's).
//
// Modes (permissions.md §3, §10): the archive's bits under the mask, never set-uid or set-gid,
// sticky on a directory only. A directory this run makes is private until the end and gets its
// entry's mode with its date (dir_finish()), so a 0500 one doesn't shut out its own entries once
// modes are checked; one that was there before, and is the extractor's, is narrowed to its
// entry's bits as the entry comes (narrow_existing()).
//
// The card through the file layer (src/fs/fs.h), as the shell (files_cred()): every name comes
// from the archive or the command line, so a protected path is the console's alone, as
// files_write_allowed() says first. Results are worded by fs_strerror().
//
// Memory: the job (two file handles, the parser with its name and pax buffers, two 4 KB buffers,
// paths, the DIR_DATES directories' paths and dates: ~24 KB; in the PSRAM pool on a board with
// one, FS_HEAP_FILES in fs/fs.h) and, for a gzipped archive, zlib's ~40 KB, refused at the start
// when what lands in SRAM would leave less than HEAP_KEEP free; one at a time
// across the shells (files/bigjob.h). Then the hashes of the paths created: 8 bytes each, in
// 4 KB blocks as needed, up to the board's default (memlimit.h: 4096, 32 KB, on the Pico 2 W;
// 16,384, 128 KB, on the Plus 2 W; a test build's `mem limit tar` sets another count), in the
// PSRAM pool on a board with one. A block that would leave less than HEAP_KEEP free in SRAM isn't
// taken, and the run says it can't remember more paths: on a busy heap that can come before the
// default (#687).

#include "files/tar.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/memlimit.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/gz.h"
#include "files/partname.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/tar_parse.h"
#include "fs/fs.h"
#include "shell/progline.h"
#include "time/tzshow.h"

#define PATH_LEN    256             // a path of up to 255 bytes, and its NUL
#define STEP_US     20000           // work per job step before letting the main loop run
#define BUF         4096            // the read buffer, and gzip's output buffer
// Heap left free while a job runs: heap_reserve(), 64 KB and 64 KB more for each TLS connection
// still opening, whose handshake tls_admit() promised that room (#914, the user's decision D5).
#define HEAP_KEEP   ((unsigned)heap_reserve())
#define SEEN_BLOCK  MEMLIMIT_TAR_PATHS_STEP  // hashes of created paths per block (4 KB), each
                                    // block allocated when needed and never moved (#687)
// The most blocks: the board's default (memlimit.h; on the Pico 2 W 8 blocks, 4096 hashes, 32 KB,
// so the heap is kept for TLS and mail during a long run, #687; on the Plus 2 W 32 blocks, 16,384
// hashes, 128 KB of PSRAM, #1171). A run takes its count from `mem limit tar` when it starts; a
// test build sizes the array for the limit's ceiling (core/memlimit.h): 128 pointers, 512 bytes of
// the job.
#ifdef SOS_TEST_COMMANDS
#define SEEN_BLOCKS (MEMLIMIT_TAR_PATHS_MAX / SEEN_BLOCK)
#else
#define SEEN_BLOCKS (MEMLIMIT_TAR_PATHS_DEFAULT / SEEN_BLOCK)
#endif
#define LINE_MAX    (2 * TAR_NAME_MAX + 96)
// Directories dated after the last entry: 16 paths and dates, 264 bytes each (4.2 KB of the job,
// in SRAM with the rest of it). Past them, a directory is dated as it is made.
#define DIR_DATES   16
// Logged once when a run makes more directories than it can date at its end.
#define DIR_DATES_PAST "tar: over %u directories: the rest may not keep the archive's dates or modes"
#define PART        ".part"

typedef struct {
    int64_t mtime;
    bool dated;                     // mtime is the entry's (else the extraction's stays)
    uint16_t mode;                  // the entry's mode under the mask (made_mode()), set at the end
    char path[PATH_LEN];
} dir_date_t;

typedef struct {
    bool list, force, verbose;
    bool from_pipe;                 // the archive is what is piped in (shell_read_in())
    bool sniffed;                   // from a pipe: whether it is gzipped is known (first bytes)
    bool waiting;                   // from a pipe: nothing came this time, end the step
    bool gz;                        // the archive is gzipped
    bool eof;                       // the archive has been read to its end
    bool draining;                  // gzipped: past the tar end marker, decoding to the gzip
                                    // trailer, whose CRC and size must check (#557)
    bool out_open;                  // the current entry's .part is open
    bool replace;                   // and it may replace an existing file at its end
    bool said_strip, said_seen;     // "removing leading /" and the hashes' limit said once
    bool said_dates;                // DIR_DATES passed, logged once
    bool said_undated;              // an entry with no readable date extracted, said once
    fs_file_t in, out;              // the archive (not from a pipe), the current .part
    char arc[PATH_LEN];             // the archive, absolute
    char target[PATH_LEN];          // -C, or the working directory
    char dest[PATH_LEN];            // the current entry's path
    char part[PATH_LEN + sizeof(PART)];
    char known_dir[PATH_LEN];       // a directory known to exist (a file's parent, last time)
    char rel[TAR_NAME_MAX];         // the current entry's name, cleaned (tar_name_clean())
    char work[PATH_LEN];            // start_entry(): j->dest resolved
    int64_t mtime;                  // the current entry's date
    bool dated;                     // and whether the header gave one (tar_entry_t.dated)
    uint16_t mode;                  // and its mode, under the mask (made_mode())
    unsigned files, dirs, skipped;
    uint64_t start_us;              // when the job started, for the summary's time and rate
    uint64_t bytes;                 // xf: file data written; tf: the sizes listed
    uint64_t arc_read, arc_size;    // archive bytes read, and its size (0 from a pipe)
    progline_t prog;                // xf on a terminal, without v (#679)
    uint64_t *seen[SEEN_BLOCKS];    // hashes of the paths created: blocks, each one sorted
    size_t seen_blocks;             // the most this run takes (`mem limit tar`, at its start)
    size_t seen_n;                  // hashes kept, the last block's filling first
    uint64_t synced_at;
    dir_date_t dates[DIR_DATES];    // directories made from an entry, dated after the last one
    size_t dates_n;
    const uint8_t *cur;             // tar bytes not yet given to the parser
    size_t cur_len;
    size_t in_pos, in_len;          // gzipped: in_buf[in_pos..in_len) read, not yet decoded
    size_t line_len;                // tf: a line in `line` waiting for room
    gz_t gzs;
    tar_t tar;
    char line[LINE_MAX];
    uint8_t in_buf[BUF];
    uint8_t gz_buf[BUF];
    files_hold_t hold;              // the files hold (files.h), given back at the end
    const void *big;                // its bigjob owner (shell_job_owner() at its start)
} tarjob_t;

// --- output ------------------------------------------------------------------------------------

// Append `s` to j->line at *len, control characters shown as '?' (names come from the archive).
static void add(tarjob_t *j, size_t *len, const char *s, bool name) {
    for (; *s && *len < sizeof(j->line) - 2; s++) {
        unsigned char c = (unsigned char)*s;
        j->line[(*len)++] = name && (c < 0x20 || c == 0x7f) ? '?' : (char)c;
    }
    j->line[*len] = '\0';
}

// "tar: <name>: [<other> ]<why>\n", the names in full (shell_printf() cuts at 255 bytes; LINE_MAX
// holds two). `other`, a second name (a .part's), may be NULL.
static void say_with(shell_t *sh, tarjob_t *j, const char *name, const char *other,
                     const char *why) {
    size_t len = 0;
    add(j, &len, "tar: ", false);
    add(j, &len, name, true);
    add(j, &len, ": ", false);
    if (other) {
        add(j, &len, other, true);
        add(j, &len, " ", false);
    }
    add(j, &len, why, false);
    add(j, &len, "\n", false);
    progline_clear(&j->prog, sh);
    shell_ewrite(sh, j->line, len);         // a message: never into a pipe or a > file
}

static void say(shell_t *sh, tarjob_t *j, const char *name, const char *why) {
    say_with(sh, j, name, NULL, why);
}

static void skip(shell_t *sh, tarjob_t *j, const char *name, const char *why) {
    // A name the reader refused for its length (a pax path or GNU long name over TAR_NAME_MAX)
    // never reaches us, so there is nothing to show.
    say(sh, j, name[0] ? name : "(a name too long to show)", why);
    j->skipped++;
}

// --- paths created in this run ---------------------------------------------------------------
// 64-bit FNV-1a hashes. Two different paths with the same hash would make an existing file look
// like one this run created, so it would be replaced without -f; with at most 4096 paths the
// chance is about 2^-41 (5e-13), accepted (with the Plus 2 W's 16,384 about 2^-37, with a test
// build's 65,536 about 2^-33).

static uint64_t path_hash(const char *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (; *s; s++)
        h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h;
}

// The hashes are kept in 4 KB blocks of SEEN_BLOCK, allocated as the run creates paths. A block
// is never moved or grown, so the heap gets no holes from copies (a doubling realloc left the old
// array behind as a hole each time, and pushed the heap's top up, #687), and each block is asked
// for on its own: HEAP_BULK, so the PSRAM pool's when it has room, else SRAM's against HEAP_KEEP
// (heap_reserve(), which a HEAP_BULK fallback keeps): on a busy heap the run remembers what fits,
// 512 at a time.
// The first block refused ends it for the run, even if the heap frees up later (as said).
// Each block is sorted, so a lookup is a binary search per block (9 steps each).

// How many hashes block `b` holds.
static size_t seen_in(const tarjob_t *j, size_t b) {
    size_t before = b * SEEN_BLOCK;
    if (j->seen_n <= before)
        return 0;
    return j->seen_n - before < SEEN_BLOCK ? j->seen_n - before : SEEN_BLOCK;
}

// Where `h` is in the sorted block `p` of `n` hashes, or would go.
static size_t seen_at(const uint64_t *p, size_t n, uint64_t h) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (p[mid] < h)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static bool seen_hash(const tarjob_t *j, uint64_t h) {
    for (size_t b = 0; b < SEEN_BLOCKS && seen_in(j, b); b++) {
        size_t n = seen_in(j, b), i = seen_at(j->seen[b], n, h);
        if (i < n && j->seen[b][i] == h)
            return true;
    }
    return false;
}

static bool seen_has(const tarjob_t *j, const char *path) {
    return seen_hash(j, path_hash(path));
}

static void seen_add(shell_t *sh, tarjob_t *j, const char *path) {
    uint64_t h = path_hash(path);
    if (seen_hash(j, h))
        return;
    size_t b = j->seen_n / SEEN_BLOCK;
    if (j->seen_n % SEEN_BLOCK == 0) {      // the last block is full: a new one
        if (j->said_seen)                   // once said, not again: "from here" stays true
            return;
        uint64_t *p = NULL;
        if (b < j->seen_blocks)             // in SRAM only if it leaves the reserve (HEAP_KEEP)
            p = heap_alloc_in(HEAP_FILES, HEAP_BULK, SEEN_BLOCK * sizeof(*p));
        if (!p) {
            if (!j->said_seen) {
                progline_clear(&j->prog, sh);
                shell_eprintf(sh, "tar: too many names to remember (%u): from here an existing "
                                  "file is replaced only with -f\n",
                              (unsigned)j->seen_n);
            }
            j->said_seen = true;
            return;
        }
        j->seen[b] = p;
    }
    uint64_t *p = j->seen[b];
    size_t n = j->seen_n % SEEN_BLOCK, i = seen_at(p, n, h);
    memmove(p + i + 1, p + i, (n - i) * sizeof(*p));
    p[i] = h;
    j->seen_n++;
}

// --- lookups -----------------------------------------------------------------------------------
// Each in a frame of its own, so that the fs_stat_t (288 bytes) is on the stack only while the
// layer is asked, not under the calls made after (ext4.md §10).

// The kind of what is at `path`, asked as `who`: FS_OK and *kind, or why not.
static __attribute__((noinline)) fs_err_t kind_at(const fs_cred_t *who, const char *path,
                                                  uint8_t *kind) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *kind = err == FS_OK ? st.kind : FS_KIND_OTHER;
    return err;
}

// --- directories' dates ------------------------------------------------------------------------

// What an entry is made with (permissions.md §3, §10): the archive's bits under the mask, never
// set-uid or set-gid, sticky only on a directory. The owner is whoever extracts.
static uint16_t made_mode(const tar_entry_t *e) {
    unsigned keep = e->kind == TAR_DIR ? 01777u : 0777u;
    return (uint16_t)(e->mode & keep & ~FS_UMASK);
}

// A directory's date and mode, now (past DIR_DATES, or at the end). Its mode last: a directory
// made private is the extractor's to fill until then, and an archive's 0500 or 0000 directory
// would otherwise shut its own entries out once modes are checked (permissions.md §15 step 7).
// A failure leaves it as it was: the result is not looked at.
static void dir_finish(const fs_cred_t *who, const dir_date_t *d) {
    if (d->dated)
        fs_set_times(who, d->path, d->mtime);
    if (d->mode != FS_MODE_DIR_PRIVATE)
        fs_set_mode(who, d->path, d->mode);
}

// An entry that was undated: it has the time of extraction, as anything else written to the
// card has, not the 0 the parser gives, which over ext4 is 1970. Said once an archive (#1330).
static void say_undated(shell_t *sh, tarjob_t *j) {
    if (j->said_undated)
        return;
    progline_clear(&j->prog, sh);
    shell_eprintf(sh, "tar: an entry's date can't be read: such entries get the time of "
                      "extraction\n");
    j->said_undated = true;
}

// The directory j->dest, made by this run (private, by its entry; or by make_parents(), as any new
// directory, 0755: only an entry for it sets its mode), has the entry `e`: its date and mode kept
// for the end (dir_finish()). One already kept takes the later entry's, as GNU tar gives it; with
// no date in the entry the directory keeps the extraction's, the later entry deciding here too.
// Past DIR_DATES both are set now (the mode only if it keeps the owner's rwx; else the directory
// stays private), and the log says so once. A date the card can't hold is refused (FS_INVAL) and
// the directory keeps the extraction's.
static void dir_from(shell_t *sh, tarjob_t *j, const fs_cred_t *who, const tar_entry_t *e) {
    dir_date_t now = { .mtime = e->mtime, .dated = e->dated, .mode = made_mode(e) };
    if (!e->dated)
        say_undated(sh, j);
    for (size_t i = 0; i < j->dates_n; i++) {
        if (!strcmp(j->dates[i].path, j->dest)) {
            j->dates[i].mtime = now.mtime;
            j->dates[i].dated = now.dated;
            j->dates[i].mode = now.mode;
            return;
        }
    }
    if (j->dates_n < DIR_DATES) {
        dir_date_t *d = &j->dates[j->dates_n++];
        *d = now;
        strcpy(d->path, j->dest);
        return;
    }
    if (!j->said_dates)
        log_msg(SOS_LOG_USER | SOS_LOG_INFO, DIR_DATES_PAST, (unsigned)DIR_DATES);
    j->said_dates = true;
    strcpy(now.path, j->dest);
    // Its mode now only if it keeps the owner's rwx: a 0500 or 0000 directory would shut out its
    // own entries still to come. Otherwise it stays private (0700), and the log line says so.
    if ((now.mode & 0700u) != 0700u)
        now.mode = FS_MODE_DIR_PRIVATE;
    dir_finish(who, &now);
}

// After the last entry, or a stop: the kept directories dated and given their modes. Not on
// another card.
static void date_dirs(shell_t *sh, tarjob_t *j) {
    if (!files_card_changed(j->hold))
        for (size_t i = 0; i < j->dates_n; i++)
            dir_finish(files_cred(sh), &j->dates[i]);
    j->dates_n = 0;
}

// A directory that was there before the run, which an entry names: narrowed to the entry's mode
// under the mask (only bits both have), if it is the extractor's. Never widened, never another's.
// Not inlined: the fs_stat_t (288 bytes) is on the stack only while it runs (as kind_at()).
static __attribute__((noinline)) void narrow_existing(tarjob_t *j, const fs_cred_t *who,
                                                      const tar_entry_t *e) {
    fs_stat_t st;
    if (fs_stat(who, j->dest, &st) != FS_OK || st.kind != FS_KIND_DIR ||
        st.uid != (fs_cred_is_root(who) ? 0 : who->uid))      // the uid it makes as
        return;
    unsigned was = st.mode & 07777u, want = was & made_mode(e);
    if (want != was)
        fs_set_mode(who, j->dest, want);
}

// --- extracting --------------------------------------------------------------------------------

// The directories above j->dest, created where missing. False after saying why (skipped).
static bool make_parents(shell_t *sh, tarjob_t *j, const char *name) {
    const fs_cred_t *who = files_cred(sh);
    char dir[PATH_LEN];
    strcpy(dir, j->dest);
    char *slash = strrchr(dir, '/');
    *slash = '\0';
    if (!strcmp(dir, j->known_dir) || strlen(dir) <= strlen(j->target))
        return true;
    size_t base = strcmp(j->target, "/") ? strlen(j->target) : 0;
    for (char *p = dir + base + 1;; p++) {
        if (*p && *p != '/')
            continue;
        char save = *p;
        *p = '\0';
        if (seen_has(j, dir)) {             // made by this run: no need to ask the card
            *p = save;
            if (!save)
                break;
            continue;
        }
        uint8_t kind;
        fs_err_t err = kind_at(who, dir, &kind);
        if (err == FS_OK && kind != FS_KIND_DIR) {
            skip(sh, j, name, "a file is in the way of its directory");
            return false;
        }
        if (err != FS_OK) {
            if (!files_change_allowed(sh, dir)) {
                skip(sh, j, name, "not allowed to change this path (needs root)");
                return false;
            }
            err = fs_mkdir(who, dir);
            if (err != FS_OK) {
                skip(sh, j, name, fs_strerror(err));
                return false;
            }
            seen_add(sh, j, dir);
            j->dirs++;
        }
        *p = save;
        if (!save)
            break;
    }
    strcpy(j->known_dir, dir);
    return true;
}

typedef enum {
    WAY_CLEAR,                      // nothing at j->dest
    WAY_SKIP,                       // skipped and said why, or a directory merged into
    WAY_OURS,                       // a directory entry for a directory this run made: merged
    WAY_REPLACE,                    // a file this run made, or -f: replace it (j->replace set)
} way_t;

// What is at j->dest, and what to do about it.
static way_t in_the_way(shell_t *sh, tarjob_t *j) {
    const char *name = j->tar.entry.name;
    bool dir = j->tar.entry.kind == TAR_DIR;
    uint8_t kind;
    fs_err_t err = kind_at(files_cred(sh), j->dest, &kind);
    if (err == FS_NOENT)
        return WAY_CLEAR;
    if (err != FS_OK) {
        skip(sh, j, name, fs_strerror(err));
        return WAY_SKIP;
    }
    bool ours = seen_has(j, j->dest);       // made by this run (a name is its bytes)
    bool is_dir = kind == FS_KIND_DIR;
    if (dir) {
        if (!is_dir)
            skip(sh, j, name, "a file is in the way");
        else if (!ours)                     // there before the run: merged, narrowed
            narrow_existing(j, files_cred(sh), &j->tar.entry);
        return is_dir && ours ? WAY_OURS : WAY_SKIP;   // an existing directory: merged
    }
    if (is_dir) {
        skip(sh, j, name, "is a directory");
        return WAY_SKIP;
    }
    if (!ours && !j->force) {
        skip(sh, j, name, "exists (-f replaces it)");
        return WAY_SKIP;
    }
    j->replace = true;
    return WAY_REPLACE;
}

// Whether j->dest's directory was made by this run.
static bool parent_made(tarjob_t *j) {
    char *slash = strrchr(j->dest, '/');
    if (!slash || slash == j->dest)
        return false;
    *slash = '\0';
    bool made = seen_has(j, j->dest);
    *slash = '/';
    return made;
}

// The archive told of a file or directory: decide, and for a file open its .part.
static void start_entry(shell_t *sh, tarjob_t *j) {
    const tar_entry_t *e = &j->tar.entry;
    const char *name = e->name;
    char kind_buf[24];
    const char *why = e->refused;
    if (!why)
        why = tar_kind_skipped(e->kind, e->type, kind_buf, sizeof(kind_buf));
    bool stripped = false;
    if (!why)
        why = tar_name_clean(name, j->rel, sizeof(j->rel), &stripped);
    if (stripped && !j->said_strip) {
        progline_clear(&j->prog, sh);
        shell_eprintf(sh, "tar: removing leading / from names\n");
        j->said_strip = true;
    }
    if (why) {
        skip(sh, j, name, why);
        return;
    }
    bool dir = e->kind == TAR_DIR;
    if (!j->rel[0]) {
        if (!dir)
            skip(sh, j, name, "empty name");
        return;                             // "./": the target itself
    }
    // Joined to the target, the path must stay under it. With ".." refused and no link ever
    // followed (the layer lists links and never follows one), that holds by construction;
    // checked all the same.
    char *norm = j->work;           // kept in the job, off core 0's stack (#306)
    size_t tlen = strlen(j->target);
    if (!path_join(j->target, j->rel, j->dest, sizeof(j->dest)) ||
        !part_name(j->part, sizeof(j->part), j->dest)) {
        skip(sh, j, name, "name too long");
        return;
    }
    if (!path_resolve("/", j->dest, norm, sizeof(j->work)) || strcmp(norm, j->dest) ||
        (tlen > 1 && (strncmp(norm, j->target, tlen) || norm[tlen] != '/'))) {
        skip(sh, j, name, "unsafe path");
        return;
    }
    if (!strcmp(j->dest, j->arc) || !strcmp(j->part, j->arc)) {
        skip(sh, j, name, "is the archive itself");
        return;
    }
    if (!files_change_allowed(sh, j->dest) || (!dir && !files_change_allowed(sh, j->part))) {
        skip(sh, j, name, "not allowed to change this path (needs root)");
        return;
    }
    if (!make_parents(sh, j, name))
        return;

    // A file in a directory this run made can only be in the way if this run put it there:
    // then its name is among the paths created, and nothing needs looking up before writing.
    // Elsewhere the card is asked first, so that an existing file is skipped before its data is
    // written (#681). Either way the rename at the end refuses a name that exists (FS_EXIST)
    // and the decision is made then (end_file()).
    const fs_cred_t *who = files_cred(sh);
    j->replace = false;
    if (dir) {
        // Private, and the archive's bits at the end (dir_from()): never wider for a moment
        // (permissions.md §3), and open to the extractor until its entries are in.
        fs_err_t err = fs_mkdir_flags(who, j->dest, FS_O_PRIVATE);
        way_t way = err == FS_EXIST ? in_the_way(sh, j) : WAY_CLEAR;
        if (way == WAY_OURS)                // made earlier in this run (make_parents(), or an
            dir_from(sh, j, who, e);        // earlier entry): this entry's, as GNU tar
        if (way != WAY_CLEAR)
            return;                         // merged, or skipped
        if (err != FS_OK) {
            skip(sh, j, name, fs_strerror(err));
            return;
        }
        seen_add(sh, j, j->dest);
        dir_from(sh, j, who, e);            // the entry's date (UTC, as the card keeps it), mode
        j->dirs++;
        if (j->verbose)
            say(sh, j, j->rel, "directory");
        return;
    }
    if ((seen_has(j, j->dest) || !parent_made(j)) && in_the_way(sh, j) == WAY_SKIP)
        return;
    // FS_O_EXCL: never someone's .part (#556). Private until its mode is set, at its end.
    fs_err_t err = fs_open(&j->out, who, j->part,
                           FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err != FS_OK) {
        if (err == FS_EXIST) {              // named, whole (#886): a long name's is cut (partname.h)
            say_with(sh, j, name[0] ? name : "(a name too long to show)", path_basename(j->part),
                     "exists (move or remove it)");
            j->skipped++;
        } else {
            skip(sh, j, name, fs_strerror(err));
        }
        return;
    }
    j->out_open = true;
    j->mtime = e->mtime;
    j->dated = e->dated;
    j->mode = made_mode(e);
    j->synced_at = time_us_64();
}

// The current file's data has all been written: close it, dated, and put it in place.
static void end_file(shell_t *sh, tarjob_t *j) {
    const char *entry = j->tar.entry.name;
    const fs_cred_t *who = files_cred(sh);
    j->out_open = false;
    // Closed with the entry's date, in the close's own write of the directory entry (#681): no
    // lookup of the name afterwards. A date the card can't hold closes plainly, and the file keeps
    // the extraction's; so does an entry with no date, closed plainly here.
    fs_err_t err = j->dated ? fs_close_at(&j->out, j->mtime) : fs_close(&j->out);
    if (err != FS_OK) {
        fs_remove(who, j->part);
        skip(sh, j, entry, fs_strerror(err));
        return;
    }
    const char *why = NULL;
    files_install_t r = FILES_INSTALLED;
    if (j->mode != FS_MODE_FILE_PRIVATE)    // the archive's bits, whatever was there before
        fs_set_mode(who, j->part, j->mode);
    if (!j->replace) {
        // Nothing was in the way when the entry started (or it wasn't asked, see start_entry()):
        // the rename alone, which refuses a name that exists.
        err = fs_rename(who, j->part, j->dest, 0);
        way_t way = err == FS_EXIST ? in_the_way(sh, j) : WAY_CLEAR;
        if (way == WAY_SKIP) {
            fs_remove(who, j->part);
            return;                         // skipped, and said why
        }
        if (err != FS_OK && way != WAY_REPLACE) {
            r = FILES_NOT_INSTALLED;
            why = fs_strerror(err);
        }
    }
    if (j->replace)
        r = files_install_part(sh, "tar", "file", j->part, j->dest, true, &why);
    if (r != FILES_INSTALLED) {
        if (r == FILES_NOT_INSTALLED)
            fs_remove(who, j->part);
        skip(sh, j, entry, why);
        return;
    }
    seen_add(sh, j, j->dest);
    j->files++;
    if (!j->dated)
        say_undated(sh, j);
    if (j->verbose) {
        size_t len = 0;
        add(j, &len, j->rel, true);
        add(j, &len, "\n", false);
        shell_write(sh, j->line, len);
    }
}

// --- listing -----------------------------------------------------------------------------------

// tf: the entry's line into j->line: type, size, date (in the saved zone, as `ls`), name, a
// link's target, and why `xf` would skip it.
static void list_entry(tarjob_t *j) {
    const tar_entry_t *e = &j->tar.entry;
    static const char kinds[] = {'-', 'd', 'h', 'l', 'c', 'b', 'p', '?'};
    char date[TZSHOW_LEN];
    if (e->dated)
        tzshow(e->mtime, TZSHOW_DATE_TIME | TZSHOW_PAD, date, sizeof(date));
    else                                    // xf gives it the time of extraction
        snprintf(date, sizeof(date), "%-*s", TZSHOW_DATE_TIME_WIDTH, "(date unreadable)");
    size_t len = (size_t)snprintf(j->line, sizeof(j->line), "%c %12llu  %s  ", kinds[e->kind],
                                  (unsigned long long)e->size, date);
    if (len >= sizeof(j->line))
        len = sizeof(j->line) - 1;
    add(j, &len, e->name, true);
    if (e->link[0]) {
        add(j, &len, " -> ", false);
        add(j, &len, e->link, true);
    }
    char kind_buf[24];
    bool stripped;
    const char *why = e->refused;
    if (!why)
        why = tar_kind_skipped(e->kind, e->type, kind_buf, sizeof(kind_buf));
    if (!why)
        why = tar_name_clean(e->name, j->rel, sizeof(j->rel), &stripped);
    if (!why && !j->rel[0] && e->kind != TAR_DIR)
        why = "empty name";
    if (why) {
        add(j, &len, "  (", false);
        add(j, &len, why, false);
        add(j, &len, ")", false);
    }
    add(j, &len, "\n", false);
    j->line_len = len;
    if (e->kind == TAR_FILE)
        j->files++;
    else if (e->kind == TAR_DIR)
        j->dirs++;
    j->bytes += e->size;
}

// Print the waiting line when the channel has room for it. False while it waits.
static bool flush_line(shell_t *sh, tarjob_t *j) {
    size_t need = j->line_len + 1 < 1024 ? j->line_len + 1 : 1024;   // "\n" becomes "\r\n"
    if (!shell_job_room(sh, (int)need))
        return false;
    shell_write(sh, j->line, j->line_len);
    j->line_len = 0;
    return true;
}

// --- the job -----------------------------------------------------------------------------------

static bool job_end(shell_t *sh, tarjob_t *j) {
    if (j->gz)
        gz_end(&j->gzs);
    if (!j->from_pipe)
        fs_close(&j->in);
    bigjob_end(j->big);             // the owner from its start, not now's
    (void)sh;
    files_release(j->hold);
    for (size_t b = 0; b < SEEN_BLOCKS; b++)
        heap_release(HEAP_FILES, j->seen[b]);
    heap_release(HEAP_FILES, j);
    return false;
}

// The summary (#679): the counts, then the size, the time and the rate, with the archive's size
// when it was gzipped; and for xf one log line, so that a long run can be checked afterwards.
static void summary(shell_t *sh, tarjob_t *j, const char *why) {
    progline_clear(&j->prog, sh);
    uint64_t us = time_us_64() - j->start_us;
    char size[PROGLINE_FMT], from[PROGLINE_FMT + 8] = "", took[PROGLINE_FMT];
    progline_size(size, j->bytes);
    progline_time(took, us);
    if (j->gz) {
        char arc[PROGLINE_FMT];
        snprintf(from, sizeof(from), " from %s", progline_size(arc, j->arc_read));
    }
    unsigned rate = progline_rate_kbs(j->bytes, us);
    if (j->list) {
        shell_eprintf(sh, "%u files, %u directories: %s%s in %s (%u KB/s)\n", j->files, j->dirs,
                      size, from, took, rate);
        return;
    }
    char per_s[PROGLINE_FMT];
    progline_per_s(per_s, j->files, us);
    shell_eprintf(sh, "%u files, %u directories, %u skipped: %s%s in %s (%u KB/s, %s files/s)\n",
                  j->files, j->dirs, j->skipped, size, from, took, rate, per_s);
    // The counts first: LOG_LINE_MAX cuts the paths, which come last, not them.
    log_msg(SOS_LOG_USER | SOS_LOG_INFO, "tar: %u files, %u directories, %u skipped, %s in %s%s%s: "
            "%s into %s", j->files, j->dirs, j->skipped, size, took, why ? ", stopped: " : "",
            why ? why : "", j->from_pipe ? "a pipe" : j->arc, j->target);
}

// The end, cleanly or not (`why`): the .part deleted, the summary.
static bool finish(shell_t *sh, tarjob_t *j, const char *why) {
    if (j->out_open) {
        fs_close(&j->out);
        if (!files_card_changed(j->hold))   // else the name is on another card now (#446)
            fs_remove(files_cred(sh), j->part);
        j->out_open = false;
    }
    date_dirs(sh, j);
    summary(sh, j, why);
    if (why) {
        shell_eprintf(sh, "stopped: %s\n", why);
        shell_job_failed(sh);               // a listing or extraction cut short
    }
    return job_end(sh, j);
}

static bool bad_header(shell_t *sh, tarjob_t *j) {
    char why[64];
    if (!strcmp(j->tar.error, "bad header") || !strcmp(j->tar.error, "bad pax header"))
        snprintf(why, sizeof(why), "%s at %llu", j->tar.error,
                 (unsigned long long)j->tar.error_at);
    else
        snprintf(why, sizeof(why), "%s", j->tar.error);
    return finish(sh, j, why);
}

// From a pipe: read until the first two bytes are in (or the input ends) to know whether the
// archive is gzipped, which a file's start tells before the job (run_tar()). The heap for the
// decoder was checked at the start against the worst case, but not kept: if it has gone since,
// that is a failure here, before anything was created (binary-pipes.md §2).
static bool sniff(shell_t *sh, tarjob_t *j) {
    while (j->in_len < 2) {
        int n = shell_read_in(sh, j->in_buf + j->in_len, sizeof(j->in_buf) - j->in_len);
        if (n == 0) {
            j->waiting = true;
            return true;
        }
        if (n == SHELL_IN_END)
            break;
        if (n < 0)
            return finish(sh, j, "input failed");
        j->in_len += (size_t)n;
        j->arc_read += (size_t)n;
    }
    j->sniffed = true;
    j->gz = j->in_len >= 2 && j->in_buf[0] == 0x1f && j->in_buf[1] == 0x8b;
    j->eof = j->in_len < 2;                 // a 0- or 1-byte input: the parser says what's wrong
    if (j->gz) {
        if (!heap_admits(gz_heap_sram() + HEAP_KEEP) || !gz_init(&j->gzs)) {
            j->gz = false;
            gz_end(&j->gzs);
            return finish(sh, j, "not enough memory for gzip");
        }
        j->in_pos = 0;                      // in_len stays: the bytes read wait for the decoder
    } else {
        j->cur = j->in_buf;
        j->cur_len = j->in_len;
        j->in_len = 0;
    }
    return true;
}

// More tar bytes into j->cur: a read, or (gzipped) a decode. Returns false when the job is over
// (and ended), else true.
static bool refill(shell_t *sh, tarjob_t *j) {
    if (j->gz && (j->in_pos < j->in_len || gz_pending(&j->gzs))) {
        const uint8_t *in = j->in_buf + j->in_pos;
        size_t left = j->in_len - j->in_pos;
        bool ok = gz_feed(&j->gzs, &in, &left, j->gz_buf, sizeof(j->gz_buf), &j->cur_len);
        j->in_pos = j->in_len - left;
        j->cur = j->gz_buf;
        if (!ok && !j->cur_len)
            return finish(sh, j, j->gzs.error);
        return true;
    }
    if (j->eof) {
        if (j->gz && !gz_finish(&j->gzs))
            return finish(sh, j, j->gzs.error);
        if (!j->draining && !tar_finish(&j->tar))
            return bad_header(sh, j);
        return finish(sh, j, NULL);         // one zero block and the end (GNU accepts it)
    }
    size_t br;
    if (j->from_pipe) {
        if (!j->sniffed)
            return sniff(sh, j);
        int n = shell_read_in(sh, j->in_buf, sizeof(j->in_buf));
        if (n == 0) {
            j->waiting = true;              // nothing piped in yet: come back next pass
            return true;
        }
        if (n < 0 && n != SHELL_IN_END)     // SHELL_IN_FAILED
            return finish(sh, j, "input failed");
        br = n > 0 ? (size_t)n : 0;
        j->arc_read += br;
    } else {
        fs_err_t err = fs_read(&j->in, j->in_buf, sizeof(j->in_buf), &br);
        if (err != FS_OK)
            return finish(sh, j, fs_strerror(err));
        j->arc_read += br;
    }
    j->eof = br == 0;
    if (j->gz) {
        j->in_pos = 0;
        j->in_len = br;
    } else {
        j->cur = j->in_buf;
        j->cur_len = br;
    }
    return true;
}

// One piece of work. Returns false when the job is over (and ended).
static bool advance(shell_t *sh, tarjob_t *j) {
    if (j->draining)
        j->cur_len = 0;                     // what follows the end marker isn't read as tar
    if (!j->cur_len) {
        if (j->gz && j->gzs.state == GZ_FAILED)
            return finish(sh, j, j->gzs.error);
        return refill(sh, j);
    }
    switch (tar_feed(&j->tar, &j->cur, &j->cur_len)) {
    case TAR_MORE:
        return true;
    case TAR_HEADER:
        if (j->list)
            list_entry(j);
        else
            start_entry(sh, j);
        if (j->out_open && tar_entry_done(&j->tar))
            end_file(sh, j);                // an empty file
        return true;
    case TAR_DATA:
        if (j->out_open) {
            size_t bw;
            fs_err_t err = fs_write(&j->out, j->tar.data, j->tar.data_len, &bw);
            j->bytes += bw;
            if (err == FS_NOSPC)            // a short write
                return finish(sh, j, "card full");
            if (err == FS_OK)
                err = files_sync_if_due(&j->out, &j->synced_at);
            if (err != FS_OK)
                return finish(sh, j, fs_strerror(err));
            if (tar_entry_done(&j->tar))
                end_file(sh, j);
        }
        return true;
    case TAR_END:
        // What follows the end is ignored, but a gzipped archive is decoded to its trailer
        // first: corruption inflate can't see shows only in the CRC (#557, F061).
        if (!j->gz)
            return finish(sh, j, NULL);
        j->draining = true;
        j->cur_len = 0;
        return true;
    case TAR_ERROR:
        break;
    }
    return bad_header(sh, j);
}

// xf's progress line (#679): "9120 files, 98.0 MB, 31% of the archive, 118 KB/s: <directory>",
// the directory of the entry being written; no percentage from a pipe (no size).
static void draw(shell_t *sh, tarjob_t *j) {
    if (!progline_due(&j->prog, sh))
        return;
    char head[96], size[PROGLINE_FMT], pct[32] = "";
    if (j->arc_size)
        snprintf(pct, sizeof(pct), ", %u%% of the archive",
                 (unsigned)(j->arc_read * 100 / j->arc_size));
    char *slash = strrchr(j->rel, '/');     // the last entry's name, cleaned: its directory
    snprintf(head, sizeof(head), "%u files, %s%s, %u KB/s%s", j->files,
             progline_size(size, j->bytes), pct,
             progline_rate_kbs(j->bytes, time_us_64() - j->start_us), slash ? ": " : "");
    if (slash)
        *slash = '\0';                      // put back below: j->rel is the entry's name
    progline_draw(&j->prog, sh, head, slash ? j->rel : NULL);
    if (slash)
        *slash = '/';
}

static bool tar_step(shell_t *sh, void *arg, bool cancel) {
    tarjob_t *j = arg;
    if (cancel)
        return finish(sh, j, shell_stop_reason(sh));
    // A card pulled and put back since the start: its paths are another card's (#446). A listing
    // of a pipe never touches the card.
    if (!(j->list && j->from_pipe) && files_card_changed(j->hold))
        return finish(sh, j, FILES_CARD_CHANGED);
    uint64_t t0 = time_us_64();
    do {                                    // at least one piece of work a step
        if (j->line_len && !flush_line(sh, j))
            return true;                    // tf: wait for the terminal
        if (!advance(sh, j))
            return false;
        if (j->waiting) {                   // a pipe with nothing in it yet
            j->waiting = false;
            draw(sh, j);
            return true;
        }
    } while (loop_step_more(t0, time_us_64(), STEP_US, 1));
    draw(sh, j);
    shell_job_ready(sh);                    // the step's time is up, work isn't: no sleep (#1079)
    return true;
}

// --- the command -------------------------------------------------------------------------------

static void usage(shell_t *sh) {
    shell_job_failed(sh);                   // nothing comes: a pipe after it isn't fed
    // One line a call: shell_eprintf() formats at most 255 bytes (#650).
    shell_eprintf(sh, "usage: tar tf <archive>\n");
    shell_eprintf(sh, "       tar xf <archive> [-C <dir>] [-f]\n");
    shell_eprintf(sh, "       tar cf <archive> [-C <dir>] [-f] <path>...\n");
    shell_eprintf(sh, "       tar czf <archive> [-C <dir>] [-f] <path>...\n");
    shell_eprintf(sh, "       <command> | tar t|x [-C <dir>] [-f]\n");
    shell_eprintf(sh, "       tar c|cz [-C <dir>] <path>... | <command>\n");
}

// The mode word: one of t, x and c; f, z and v; in any order, with or without a leading '-'.
// `mode` is set to 't', 'x' or 'c'; *f to whether an archive name follows. Without f, t and x
// read a pipe and c writes to the output (binary-pipes.md, phases 3 and 4).
static bool parse_mode(const char *w, char *mode, bool *f, bool *gz, bool *verbose) {
    *f = false;
    int modes = 0;
    if (*w == '-')
        w++;
    if (!*w)
        return false;
    for (; *w; w++) {
        if (*w == 't' || *w == 'x' || *w == 'c') {
            *mode = *w;
            modes++;
        } else if (*w == 'f') {
            *f = true;
        } else if (*w == 'v') {
            *verbose = true;
        } else if (*w == 'z') {
            *gz = true;
        } else {
            return false;
        }
    }
    return modes == 1;
}

static void start(shell_t *sh, tarjob_t *j) {
    j->start_us = time_us_64();
    progline_start(&j->prog, sh, !j->list && !j->verbose);
    shell_run_job(sh, tar_step, j);
}

static void run_tar(shell_t *sh, int argc, char **argv) {
    bool gz = false, verbose = false, force = false, f = false;
    char mode = 0;
    const char *dir = NULL;
    if (argc < 2 || !parse_mode(argv[1], &mode, &f, &gz, &verbose) ||
        (f && (argc < 3 || !argv[2][0]))) {
        usage(sh);
        return;
    }
    int first = f ? 3 : 2;                  // the words after the archive
    // No f, or f -: t and x read the archive from the pipe, c writes it to the output.
    bool dash = !f || !strcmp(argv[2], "-");
    bool from_pipe = mode != 'c' && dash;
    if (from_pipe && !shell_input_piped(sh)) {
        shell_eprintf(sh, "tar: no archive: give f <archive>, or pipe one in\n");
        usage(sh);
        return;
    }
    bool list = mode == 't';
    int n = 0;                              // c: the paths, moved to argv + first
    for (int i = first; i < argc; i++) {
        if (!list && !strcmp(argv[i], "-C") && i + 1 < argc && argv[i + 1][0] && !dir) {
            dir = argv[++i];
        } else if (!list && !strcmp(argv[i], "-f")) {
            force = true;
        } else if (mode == 'c' && argv[i][0] && strcmp(argv[i], "-C")) {
            argv[first + n++] = argv[i];
        } else {
            usage(sh);
            return;
        }
    }
    if (mode == 'c') {
        if (!n)
            usage(sh);
        else
            tar_create(sh, dash ? NULL : argv[2], dir, gz, force, verbose, n, argv + first);
        return;
    }
    char arc[PATH_LEN] = "", target[PATH_LEN];
    if ((!from_pipe && !path_resolve(sh->cwd, argv[2], arc, sizeof(arc))) ||
        !path_resolve(sh->cwd, dir ? dir : ".", target, sizeof(target))) {
        shell_eprintf(sh, "tar: path too long\n");
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;
    const fs_cred_t *who = files_cred(sh);
    uint8_t kind;
    if (!list && strcmp(target, "/") && (kind_at(who, target, &kind) != FS_OK ||
                                         kind != FS_KIND_DIR)) {
        shell_eprintf(sh, "tar: %s: no such directory\n", dir ? dir : target);
        shell_job_failed(sh);
        return;
    }
    // From a pipe, gzipped or not is known only once bytes arrive: check the worst case now, so
    // that a line that can't fit fails before anything runs (binary-pipes.md §2).
    // The job's SRAM part only: none of it when the pool will hold it (FS_HEAP_FILES, as zlib's
    // window: heap_bulk_sram()).
    size_t need = heap_bulk_sram(sizeof(tarjob_t)) + (from_pipe ? gz_heap_sram() : 0);
    bool room = heap_admits(need + HEAP_KEEP);
    size_t free_now = heap_free();
    if (!room) {
        shell_eprintf(sh, "tar: not enough memory: needs %u KB and keeps %u KB free; %u KB free\n",
                     (unsigned)(need / 1024), HEAP_KEEP / 1024, (unsigned)(free_now / 1024));
        shell_job_failed(sh);
        return;
    }
    const char *other = bigjob_try_begin("tar", shell_job_owner(sh));
    if (other) {
        shell_bigjob_busy(sh, "", other);
        shell_job_failed(sh);
        return;
    }
    // Holds file handles and their buffers: FS_HEAP_FILES (fs/fs.h; psram.md §7 phase 4)
    tarjob_t *j = heap_zalloc_in(HEAP_FILES, FS_HEAP_FILES, sizeof(*j));
    if (!j) {
        bigjob_end(shell_job_owner(sh));
        shell_eprintf(sh, "tar: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    j->big = shell_job_owner(sh);
    j->seen_blocks = memlimit_get(MEMLIMIT_TAR_PATHS) / SEEN_BLOCK;
    if (from_pipe) {
        j->from_pipe = true;
        j->list = list;
        j->force = force;
        j->verbose = verbose;
        strcpy(j->target, target);
        tar_init(&j->tar);
        j->hold = files_hold();
        start(sh, j);
        return;
    }
    fs_err_t err = fs_open(&j->in, who, arc, FS_O_READ);
    size_t br = 0;
    if (err == FS_OK && (err = fs_read(&j->in, j->in_buf, sizeof(j->in_buf), &br)) != FS_OK)
        fs_close(&j->in);
    if (err != FS_OK) {
        shell_eprintf(sh, "tar: %s: %s\n", argv[2], fs_strerror(err));
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        bigjob_end(shell_job_owner(sh));
        return;
    }
    j->gz = br >= 2 && j->in_buf[0] == 0x1f && j->in_buf[1] == 0x8b;
    size_t gz_need = gz_heap_sram();
    room = !j->gz || heap_admits(gz_need + HEAP_KEEP);
    free_now = heap_free();
    if (j->gz && (!room || !gz_init(&j->gzs))) {
        shell_eprintf(sh, "tar: not enough memory: gzip needs %u KB more and keeps %u KB free; "
                         "%u KB free\n", (unsigned)(gz_need / 1024), HEAP_KEEP / 1024,
                     (unsigned)(free_now / 1024));
        shell_job_failed(sh);
        gz_end(&j->gzs);
        fs_close(&j->in);
        heap_release(HEAP_FILES, j);
        bigjob_end(shell_job_owner(sh));
        return;
    }
    if (j->gz) {
        j->in_len = br;
    } else {
        j->cur = j->in_buf;
        j->cur_len = br;
    }
    j->eof = br == 0;
    j->list = list;
    j->force = force;
    j->verbose = verbose;
    j->arc_read = br;
    j->arc_size = fs_size(&j->in);
    strcpy(j->arc, arc);
    strcpy(j->target, target);
    tar_init(&j->tar);
    j->hold = files_hold();
    start(sh, j);
}

const shell_cmd_t tar_commands[] = {
    {"tar", NULL, run_tar, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {0},
};

void tar_help(shell_t *sh) {
    shell_printf(sh, "tar tf <archive>  list a tar archive (.tar, .tar.gz, .tgz)\n");
    shell_printf(sh, "tar xf <archive> [-C <dir>] [-f]  extract it (-f replaces existing files)\n");
    shell_printf(sh, "... | tar t|x [-C <dir>] [-f]  list or extract an archive piped in\n");
    shell_printf(sh, "tar cf|czf <archive> [-C <dir>] <path>...  make one (czf: gzipped)\n");
    shell_printf(sh, "tar c|cz [-C <dir>] <path>... | ...  make one to a pipe or a > file\n");
}
