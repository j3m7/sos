// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An archive's entries made into files and directories on the card (docs/design/archives.md §6.3
// to §6.5), for `tar x` and `unzip`. See extract.h.
//
// The archive comes from elsewhere, so every name passes §6.3's rules before anything is created:
// tar_name_clean() (leading '/' removed and said once; "..", names the card refuses and lengths
// refused), the joined path checked to stay under the target, the file layer's test on every
// create, never the archive itself. The paths this run created are kept as hashes. The same name
// twice: the later one wins, as Unix tar; a name differing only in case is another file (a name
// is its bytes on the card). `tar x` replaces an existing file, unless -k; `unzip` only with -o.
// A file is replaced by a whole one (FS_RENAME_REPLACE: in one step, so that the name always has
// the old file or the new one).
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
// Dates: the card keeps UTC (time/README.md), as the header does, so the date is stored as it is.
// A file gets it as its .part closes (fs_close_as(), fs_close_at(): no lookup). A directory is
// dated after the last entry (fs_set_times()), as GNU tar does: every entry made in a directory
// stamps it (ext4.md §4.4), so a date set as it is made would not last. A directory this run
// made gets the date of its directory entry,
// also one that comes after the directory was made (by make_parents() for an
// earlier name, find -depth's order), and the later one of an entry listed twice, as GNU tar does;
// one that was there before the run keeps its own, as does one made on the way that has no entry
// of its own. The run keeps them in the job, in a pool (EXTRACT_DATES_POOL: the date, the mode and
// the path below the target of each, so dozens of them); one that doesn't fit in what is left of
// it is dated as its entry comes and the log says so once, so such a one keeps the extraction's
// date. A stopped run sets the dates it kept for the first EXTRACT_STOP_DIRS of them, and leaves
// the others as they were made, with the extraction's (stop_dirs(), #1748); none when the card
// changed (its paths are another card's).
//
// The same directory: the run keeps the identity (fs_id_t) of each directory it is to finish,
// taken in the pass that made it, and a directory gets its date and mode only while the name
// still leads to that one (dir_still()): the look and the two sets are in one pass, and nothing
// else calls the layer between two calls of one pass (fs.c: core 0 alone calls it, a job step at
// a time). Anything else under the name by then, a directory or not, is left as it is, and the
// log says so once. A directory the run made that has no record in the pool (one made on the
// way to an entry, or by its own entry with no room left) is remembered by its path together
// with its identity, taken in the pass that made it too (seen_made()): an entry that comes for
// it later is this directory's only if what the name leads to then has that identity
// (dir_made()); otherwise the entry takes what is there as a directory from before the run.
//
// Paths (#1427): an entry's path on the card may be 511 bytes, the layer's longest; the archive
// and the target directory are typed, 255 at most. No path is on the stack: the job has the
// entry's (dest), its temporary's (part) and a scratch one (work).
//
// The temporary: beside the file, "<name>.part", wherever partname.h's rule lets it be (its whole
// path within 253 bytes, so that a leftover can be removed with one typed `rm` line; a path that
// needs quotes may take os.remove() instead, as docs/files.md says of every `.part`). A file with
// no such temporary (part_name() says so: its directory's path leaves no room for one character
// of its name before ".part", which is at about 247 bytes) is written in the target directory
// instead, as "<target>/<cmd>-<8 hex digits>.part", the digits drawn for each file, and renamed
// from there into its place: the same card, so the same rename. That path is within the 253
// bytes too. A target whose own path leaves no room for it (over 235 bytes for `tar`) refuses
// the entry up front. Two things differ for it (the far_ functions):
// - It stays private (0600) for as long as it is in the target directory. The file gets the
//   archive's mode under its own name, in the pass that renames it; a stop or a failure between
//   the two leaves a private file in place.
// - Its identity (fs_id_t) is taken when it is made, and it is renamed, or deleted, only while
//   the file under that name still has it: asked in the same pass as the rename, and nothing
//   else calls the layer between two calls of one pass (fs.c: core 0 alone calls it, a job step
//   at a time). A name that has another file by then is left as it is, and the entry skipped.
//
// Modes (permissions.md §3, §10): the archive's bits under the mask, never set-uid or set-gid,
// sticky on a directory only. A file is written private and gets its bits as its temporary
// closes, in the close's own write (fs_close_as(): the open file's mode, so no lookup); one
// written in the target directory gets them under its own name, as said above. A directory this
// run makes is private until the end and gets its entry's mode with its date
// (dir_finish()), so a 0500 one doesn't shut out its own entries once
// modes are checked; one made on the way to an entry in it is made as any directory
// (FS_MODE_DIR), and gets its own entry's mode the same way if one comes; one that was there
// before, and is the extractor's, is narrowed to its entry's bits as the entry comes
// (narrow_existing()).
//
// The card through the file layer (src/fs/fs.h), as the shell (files_cred()): every name comes
// from the archive or the command line, so root's paths are root's alone, by the
// file layer's test of owner and mode. Results are worded by fs_strerror().

#include "files/extract.h"
#include "files/rm.h"

#include <stdio.h>
#include <string.h>

#include "pico/rand.h"
#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/memlimit.h"
#include "core/siphash.h"
#include "core/wdog.h"
#include "files/partname.h"
#include "files/path.h"
#include "files/tar_parse.h"
#include "files/walk.h"

// Logged once when a name no longer leads to the directory this run made (dir_still()).
#define DIR_OTHER "%s: a directory is no longer the one this run made: its date and mode are " \
                  "left as they are"
// Logged once when a stop leaves directories as they were made (stop_dirs()).
#define DIR_STOP_PAST "%s: stopped: %u directories keep the time of extraction; they stay as " \
                      "they were made, or have the archive's mode where it is narrower"
// Logged once when a run makes a directory that its pool of dates has no room for.
#define DIR_DATES_PAST "%s: more directories than it keeps dates for: the rest may not keep the " \
                       "archive's dates or modes"

// A file's temporary in the target directory: "<target>/<cmd>-<FAR_HEX digits>.part".
#define FAR_HEX 8

_Static_assert(sizeof(((extract_t *)0)->part) > PARTNAME_PATH_BYTES,
               "a temporary's path is at most PARTNAME_PATH_BYTES, beside its file or elsewhere");
_Static_assert(EXTRACT_PATH_LEN - 1 <= UINT16_MAX, "a path's length fits 16 bits");
_Static_assert(EXTRACT_DATES_POOL <= UINT16_MAX, "a place in the pool fits 16 bits");
// What is extracted, `rm -r` can remove, from `/` too: the walk enters its start and WALK_LEVELS - 1
// directories below it, and an entry's path has at most EXTRACT_DEPTH_MAX directories below `/`.
_Static_assert(EXTRACT_DEPTH_MAX < WALK_LEVELS, "a tree walk reaches every entry extracted");
_Static_assert(EXTRACT_PATH_LEN <= WALK_PATH_LEN, "and takes its path");

// --- output ------------------------------------------------------------------------------------

// Append `s` to x->line at *len, control characters shown as '?' (names come from the archive).
void extract_add(extract_t *x, size_t *len, const char *s, bool name) {
    for (; *s && *len < sizeof(x->line) - 2; s++) {
        unsigned char c = (unsigned char)*s;
        x->line[(*len)++] = name && (c < 0x20 || c == 0x7f) ? '?' : (char)c;
    }
    x->line[*len] = '\0';
}

// "<cmd>: <name>: [<other> ]<why>\n", the names in full (shell_printf() cuts at 255 bytes;
// EXTRACT_LINE_MAX holds two). `other`, a second name (a .part's), may be NULL.
static void say_with(shell_t *sh, extract_t *x, const char *name, const char *other,
                     const char *why) {
    size_t len = 0;
    extract_add(x, &len, x->cmd, false);
    extract_add(x, &len, ": ", false);
    extract_add(x, &len, name, true);
    extract_add(x, &len, ": ", false);
    if (other) {
        extract_add(x, &len, other, true);
        extract_add(x, &len, " ", false);
    }
    extract_add(x, &len, why, false);
    extract_add(x, &len, "\n", false);
    progline_clear(&x->prog, sh);
    shell_ewrite(sh, x->line, len);         // a message: never into a pipe or a > file
}

static void say(shell_t *sh, extract_t *x, const char *name, const char *why) {
    say_with(sh, x, name, NULL, why);
}

// The current file's temporary as a message names it: its name beside the file, its whole path
// when it is in the target directory, where nobody would look for it.
static const char *part_shown(const extract_t *x) {
    return x->far ? x->part : path_basename(x->part);
}

void extract_pass(shell_t *sh, extract_t *x, const char *name, const char *why) {
    // A name the reader refused for its length (a pax path or GNU long name over TAR_NAME_MAX)
    // never reaches us, so there is nothing to show; an archive can also give an empty one.
    const char *none = strcmp(why, "name too long") ? "(no name)" : "(a name too long to show)";
    say(sh, x, name[0] ? name : none, why);
    x->skipped++;
}

// An entry skipped that was to be extracted: the command fails at its end.
static void count_failed(extract_t *x) {
    x->skipped++;
    x->failed = true;
}

void extract_skip(shell_t *sh, extract_t *x, const char *name, const char *why) {
    extract_pass(sh, x, name, why);
    x->failed = true;
}

#define STR_(n) #n
#define STR(n) STR_(n)

const char *extract_too_deep(const char *path, bool dir) {
    unsigned n = dir && *path;
    for (; *path; path++)
        n += *path == '/';
    return n > EXTRACT_DEPTH_MAX ? "more than " STR(EXTRACT_DEPTH_MAX) " directories deep" : NULL;
}

// --- paths created in this run ---------------------------------------------------------------
// 64-bit hashes, keyed with a key drawn for each run (core/siphash.h): the paths come from the
// archive. Two different paths with the same hash would make an existing file look like one this
// run created, so it would be replaced without -f; with at most 4096 paths the chance is about
// 2^-41 (5e-13), accepted (with the Plus 2 W's 16,384 about 2^-37, with a test build's 65,536 about
// 2^-33).

// The hash of `n` bytes under the run's key. The one place the hash is compiled into: for a
// length known as it is compiled a second copy of it would be made (0.7 KB).
static __attribute__((noinline)) uint64_t key_hash(const extract_t *x, const void *p, size_t n) {
    return siphash24(x->seen_key, p, n);
}

static uint64_t path_hash(const extract_t *x, const char *s) {
    return key_hash(x, s, strlen(s));
}

// A directory this run made, by its path together with its identity: kept beside the path's own
// hash for a directory that has no record in the pool (seen_made()). The hash of a NUL, the
// path's hash and the identity: a path has no NUL, so this is the hash of no path.
static uint64_t made_hash(const extract_t *x, const char *path, const fs_id_t *id) {
    uint8_t m[1 + sizeof(uint64_t) + sizeof(*id)] = {0};
    uint64_t h = path_hash(x, path);
    memcpy(m + 1, &h, sizeof(h));
    memcpy(m + 1 + sizeof(h), id, sizeof(*id));
    return key_hash(x, m, sizeof(m));
}

// The hashes are kept in 4 KB blocks of EXTRACT_SEEN_BLOCK, allocated as the run creates paths. A
// block is never moved or grown, so the heap gets no holes from copies (a doubling realloc left
// the old array behind as a hole each time, and pushed the heap's top up, #687), and each block is
// asked for on its own: HEAP_BULK, so the PSRAM pool's when it has room, else SRAM's against
// HEAP_KEEP (which a HEAP_BULK fallback keeps): on a busy heap the run remembers
// what fits, 512 at a time. The first block refused ends it for the run, even if the heap frees up
// later (as said). Each block is sorted, so a lookup is a binary search per block (9 steps each).

// How many hashes block `b` holds.
static size_t seen_in(const extract_t *x, size_t b) {
    size_t before = b * EXTRACT_SEEN_BLOCK;
    if (x->seen_n <= before)
        return 0;
    return x->seen_n - before < EXTRACT_SEEN_BLOCK ? x->seen_n - before : EXTRACT_SEEN_BLOCK;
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

static bool seen_hash(const extract_t *x, uint64_t h) {
    for (size_t b = 0; b < EXTRACT_SEEN_BLOCKS && seen_in(x, b); b++) {
        size_t n = seen_in(x, b), i = seen_at(x->seen[b], n, h);
        if (i < n && x->seen[b][i] == h)
            return true;
    }
    return false;
}

static bool seen_has(const extract_t *x, const char *path) {
    return seen_hash(x, path_hash(x, path));
}

// The hash `h` kept. False: no room for it (said once a run).
static bool seen_put(shell_t *sh, extract_t *x, uint64_t h) {
    if (seen_hash(x, h))
        return true;
    size_t b = x->seen_n / EXTRACT_SEEN_BLOCK;
    if (x->seen_n % EXTRACT_SEEN_BLOCK == 0) {      // the last block is full: a new one
        if (x->said_seen)                   // once said, not again: "from here" stays true
            return false;
        uint64_t *p = NULL;
        if (b < x->seen_blocks)             // in SRAM only if it leaves heap_reserve()
            p = heap_alloc_in(HEAP_FILES, HEAP_BULK, EXTRACT_SEEN_BLOCK * sizeof(*p));
        if (!p) {
            if (!x->said_seen && !x->tar) {      // tar's choice doesn't turn on it
                progline_clear(&x->prog, sh);
                shell_eprintf(sh, "%s: too many names to remember (%u): from here an existing "
                                  "file is replaced only with %s\n",
                              x->cmd, (unsigned)x->seen_n, x->force_flag);
            }
            x->said_seen = true;
            return false;
        }
        x->seen[b] = p;
    }
    uint64_t *p = x->seen[b];
    size_t n = x->seen_n % EXTRACT_SEEN_BLOCK, i = seen_at(p, n, h);
    memmove(p + i + 1, p + i, (n - i) * sizeof(*p));
    p[i] = h;
    x->seen_n++;
    return true;
}

static bool seen_add(shell_t *sh, extract_t *x, const char *path) {
    return seen_put(sh, x, path_hash(x, path));
}

// --- lookups -----------------------------------------------------------------------------------
// Each in a frame of its own, so that the fs_stat_t (296 bytes) is on the stack only while the
// layer is asked, not under the calls made after (ext4.md §10).

// The kind of what is at `path`, asked as `who`: FS_OK and *kind, or why not.
__attribute__((noinline)) fs_err_t extract_kind_at(const fs_cred_t *who, const char *path,
                                                   uint8_t *kind) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    *kind = err == FS_OK ? st.kind : FS_KIND_OTHER;
    return err;
}

// What is at `path`, asked as `who`: FS_OK, its kind (in *kind if given) and, in *id if given,
// its identity; or why not.
static __attribute__((noinline)) fs_err_t id_at(const fs_cred_t *who, const char *path,
                                                uint8_t *kind, fs_id_t *id) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (kind)
        *kind = err == FS_OK ? st.kind : FS_KIND_OTHER;
    if (err == FS_OK && id)
        *id = st.id;
    return err;
}

// The directory at `path`, which this run made in this pass and which has no record in the
// pool, kept by its path together with its identity (made_hash()): one more hash, 8 bytes. The
// identity is `id`, or with none given asked for here, in the pass that made the directory, so
// it is that directory's. Not kept when the card doesn't give the identity, or with no room
// left for the hash: an entry that comes for the directory later then takes it as one that was
// there before the run (in_the_way()).
static __attribute__((noinline)) void seen_made(shell_t *sh, extract_t *x, const char *path,
                                                const fs_id_t *id) {
    fs_id_t asked;
    if (!id && id_at(files_cred(sh), path, NULL, &asked) != FS_OK)
        return;
    seen_put(sh, x, made_hash(x, path, id ? id : &asked));
}

// --- directories' dates ------------------------------------------------------------------------

// What an entry is made with (permissions.md §3, §10): the archive's bits under the mask, never
// set-uid or set-gid, sticky only on a directory. The owner is whoever extracts.
static uint16_t made_mode(const extract_entry_t *e) {
    unsigned keep = e->dir ? 01777u : 0777u;
    return (uint16_t)(e->mode & keep & ~FS_UMASK);
}

// --- the pool of directories to date (extract.h) -------------------------------------------------
// A record: the date (8 bytes), the mode with DIR_DATED (2), the path's length (2), the
// directory's identity (8), in the machine's byte order, then the path below the target. Records
// start at any byte, so they are copied in and out.

#define DIR_DATED 0x8000u           // in a record's mode: the date is the entry's
// In a record's mode: the directory was made on the way to an entry in it (make_parents()), as
// any directory is, FS_MODE_DIR; without it, by its own entry, private. It says what the card
// has, so a later entry for the directory leaves it as it is. A mode the directory was made
// with is not set again (kept_load()), and a stop compares with it (stop_dirs()).
#define DIR_OPEN  0x4000u
// In x->mode of a directory to finish (dir_finish()): its mode is to be set.
#define DIR_SET   0x2000u
#define DIR_BITS  07777u            // the mode's own bits

_Static_assert(!((DIR_DATED | DIR_OPEN | DIR_SET) & DIR_BITS), "the marks are not bits of a mode");

// The mode a directory has on the card as this run made it, from its record's mode.
static unsigned made_with(unsigned kept) {
    return kept & DIR_OPEN ? FS_MODE_DIR : FS_MODE_DIR_PRIVATE;
}

_Static_assert(EXTRACT_DATE_HEAD == sizeof(int64_t) + 2 * sizeof(uint16_t) + sizeof(fs_id_t),
               "a record's head");

static uint16_t kept_len(const uint8_t *rec) {
    uint16_t len;
    memcpy(&len, rec + 10, sizeof(len));
    return len;
}

// Its mode, with DIR_DATED and DIR_OPEN.
static uint16_t kept_mode(const uint8_t *rec) {
    uint16_t mode;
    memcpy(&mode, rec + 8, sizeof(mode));
    return mode;
}

// The entry `e`'s date and mode (with DIR_OPEN, if so) into the record at `rec`, of a path of
// `len` bytes; and the directory's identity, if given (else the record keeps the one it has).
static void kept_put(uint8_t *rec, const extract_entry_t *e, uint16_t mode, uint16_t len,
                     const fs_id_t *id) {
    if (e->dated)
        mode |= DIR_DATED;
    memcpy(rec, &e->mtime, sizeof(e->mtime));
    memcpy(rec + 8, &mode, sizeof(mode));
    memcpy(rec + 10, &len, sizeof(len));
    if (id)
        memcpy(rec + 12, id, sizeof(*id));
}

// Where x->dest's path below the target starts.
static size_t below(const extract_t *x) {
    size_t tlen = strlen(x->target);
    return tlen > 1 ? tlen + 1 : 1;         // "/out" + "/"; the root is its own '/'
}

// The record at `rec` made the directory to finish: its date and mode into x->mtime, x->dated
// and x->mode (with DIR_SET, unless it was made with that mode), its identity into x->id, its
// whole path into x->work (it fits: what was kept was x->dest less the target).
// In a frame of its own: not under dir_finish()'s calls to the card.
static __attribute__((noinline)) void kept_load(extract_t *x, const uint8_t *rec) {
    size_t at = below(x), len = kept_len(rec);
    uint16_t mode;
    memcpy(&x->mtime, rec, sizeof(x->mtime));
    memcpy(&mode, rec + 8, sizeof(mode));
    x->dated = (mode & DIR_DATED) != 0;
    x->mode = mode & DIR_BITS;
    if (x->mode != made_with(mode))
        x->mode |= DIR_SET;
    memcpy(&x->id, rec + 12, sizeof(x->id));
    memcpy(x->work, x->target, at - 1);
    x->work[at - 1] = '/';
    memcpy(x->work + at, rec + EXTRACT_DATE_HEAD, len);
    x->work[at + len] = '\0';
}

// The record of the directory whose path below the target is `rel`, of `len` bytes; NULL: none.
static __attribute__((noinline)) uint8_t *kept_find(extract_t *x, const char *rel,
                                                    uint16_t len) {
    uint8_t *rec = x->dates, *end = x->dates + x->dates_used;
    for (; rec < end; rec += EXTRACT_DATE_HEAD + kept_len(rec)) {
        if (kept_len(rec) == len && !memcmp(rec + EXTRACT_DATE_HEAD, rel, len))
            return rec;
    }
    return NULL;
}

// Whether the directory at x->dest, whose identity is x->id as the card has just given it, is
// one this run made, for an entry that finds it there. One with a record in the pool is: the
// record has the identity of the directory made, and the end looks again (dir_still()). One
// without is only if the run kept its path together with this identity (seen_made()).
static __attribute__((noinline)) bool dir_made(extract_t *x) {
    const char *rel = x->dest + below(x);
    return kept_find(x, rel, (uint16_t)strlen(rel)) ||
           seen_hash(x, made_hash(x, x->dest, &x->id));
}

// Whether `path` still leads to the directory this run made, whose identity is x->id: a
// directory, and that one. The caller changes it in the same pass, where nothing else calls the
// layer (the head comment). Anything else there, or nothing (the name is gone, or a directory
// on the way to it is, or is none): false, and the log says once a run that a directory was
// left as it is. A look the layer refuses (a directory above it that its own mode has closed to
// the extractor by now), or one the card fails: false too, with no line, as the sets themselves
// would have been refused or failed.
// In a frame of its own: the fs_stat_t (296 bytes) is on the stack only while the layer is
// asked, not under the sets that follow.
static __attribute__((noinline)) bool dir_still(const fs_cred_t *who, extract_t *x,
                                                const char *path) {
    fs_stat_t st;
    switch (fs_stat(who, path, &st)) {
    case FS_OK:
        if (st.kind == FS_KIND_DIR && st.id.ino == x->id.ino && st.id.gen == x->id.gen)
            return true;
        break;
    case FS_NOENT:
    case FS_NOPATH:
    case FS_NOTDIR:
        break;
    default:
        return false;
    }
    if (!x->said_other)
        log_msg(SOS_LOG_USER | SOS_LOG_INFO, DIR_OTHER, x->cmd);
    x->said_other = true;
    return false;
}

// The directory `path`'s date and mode (x->mtime, x->dated, x->mode), now: no room in the pool,
// or at the end. All in this pass: a look at what the name leads to (dir_still()), then the
// two, so three calls at most, and none when there is nothing to set. Its mode last: a
// directory made private is the extractor's to fill until then, and an archive's 0500 or 0000
// directory would otherwise shut its own entries out once modes are checked (permissions.md §15
// step 7). The mode only when it is to be set (DIR_SET): not one the directory was made with.
// A failure leaves it as it was: the results of the two are not looked at.
static void dir_finish(shell_t *sh, extract_t *x, const char *path) {
    const fs_cred_t *who = files_cred(sh);
    if (!(x->dated || (x->mode & DIR_SET)) || !dir_still(who, x, path))
        return;
    if (x->dated)
        fs_set_times(who, path, fs_time_s(x->mtime));
    if (x->mode & DIR_SET)
        fs_set_mode(who, path, x->mode & DIR_BITS);
}

// An entry that was undated: it has the time of extraction, as anything else written to the
// card has, not the 0 the parser gives, which over ext4 is 1970. Said once an archive (#1330).
static void say_undated(shell_t *sh, extract_t *x) {
    if (x->said_undated)
        return;
    progline_clear(&x->prog, sh);
    shell_eprintf(sh, "%s: an entry's date can't be read: such entries get the time of "
                      "extraction\n", x->cmd);
    x->said_undated = true;
}

// The directory x->dest, made by this run, has the entry `e`: its date and mode kept for the end
// (dir_finish()). `before`: it was there when the entry came, made on the way to an entry in it
// (make_parents(): as any new directory, FS_MODE_DIR, and only an entry for it sets its mode) or
// by an earlier entry of its own; else this entry made it, private. One already kept takes the
// later entry's, as GNU tar gives it; with no date in the entry the directory keeps the
// extraction's, the later entry deciding here too. Its record goes on saying how it was made,
// unless this entry has just made it (someone removed it meanwhile): then it is private, as the
// record of any directory its entry made says. One made before that is not kept yet was made
// on the way: its own entry would have kept it, or found no room, and then there is none now
// either (the pool only fills); the record says so (DIR_OPEN).
// The directory's identity is x->id: taken in the pass that made it when this entry did, else
// asked as this entry came and found to be that of the directory this run made (dir_made()).
// A new record keeps it; one already kept goes on with the identity it has, unless this entry
// has just made the directory.
// With no room left in the pool for it both are set next (EXTRACT_DIR), and the log says so
// once; one this entry made is then kept by its path with its identity (seen_made()), for an
// entry that comes for it again.
// A date the card can't hold is refused (FS_INVAL) and the directory keeps the extraction's.
static void dir_from(shell_t *sh, extract_t *x, const extract_entry_t *e, bool before) {
    const char *rel = x->dest + below(x);
    uint16_t mode = made_mode(e), len = (uint16_t)strlen(rel);
    if (!e->dated)
        say_undated(sh, x);
    uint8_t *rec = kept_find(x, rel, len), *end = x->dates + x->dates_used;
    if (rec) {
        kept_put(rec, e, mode | (before ? kept_mode(rec) & DIR_OPEN : 0), len,
                 before ? NULL : &x->id);
        return;
    }
    if (EXTRACT_DATE_HEAD + (size_t)len <= sizeof(x->dates) - x->dates_used) {
        kept_put(end, e, before ? mode | DIR_OPEN : mode, len, &x->id);
        memcpy(end + EXTRACT_DATE_HEAD, rel, len);
        x->dates_used = (uint16_t)(x->dates_used + EXTRACT_DATE_HEAD + len);
        return;
    }
    if (!x->said_dates)
        log_msg(SOS_LOG_USER | SOS_LOG_INFO, DIR_DATES_PAST, x->cmd);
    x->said_dates = true;
    if (!before)
        seen_made(sh, x, x->dest, &x->id);
    // Entries may still come into it, so the owner's rwx stays: a 0500 or 0000 directory would
    // shut them out. One this entry made is private and stays so unless the mode keeps the three
    // (the log line says so). One made before has FS_MODE_DIR, or what an earlier entry of its
    // own left: it gets the entry's bits with the owner's three, always (never more than the
    // entry's and the owner's). Kept where a file's are: of x->dest, until the entry's end.
    x->mtime = e->mtime;
    x->dated = e->dated;
    if (before)
        x->mode = mode | 0700u | DIR_SET;
    else
        x->mode = (mode & 0700u) != 0700u || mode == FS_MODE_DIR_PRIVATE ? 0 : mode | DIR_SET;
    x->stage = EXTRACT_DIR;
    x->placing = true;
}

bool extract_stop_leaves(const extract_t *x) {
    unsigned wait = 0;
    for (size_t at = x->dates_at; at < x->dates_used && wait <= EXTRACT_STOP_DIRS; wait++)
        at += EXTRACT_DATE_HEAD + (size_t)kept_len(x->dates + at);
    return wait > EXTRACT_STOP_DIRS;
}

bool extract_dates_lost(const extract_t *x) {
    return x->dates_at < x->dates_used && files_card_changed(x->hold);
}

// After the last entry, or a stop: the next of the kept directories given its date and its
// mode, if it is still the directory this run made. False when none is left. Not on another card.
static bool date_dir(shell_t *sh, extract_t *x) {
    if (files_card_changed(x->hold))
        x->dates_at = x->dates_used;
    if (x->dates_at < x->dates_used) {
        const uint8_t *rec = x->dates + x->dates_at;
        kept_load(x, rec);
        dir_finish(sh, x, x->work);
        x->dates_at = (uint16_t)(x->dates_at + EXTRACT_DATE_HEAD + kept_len(rec));
    }
    return x->dates_at < x->dates_used;
}

// The kept directories at a stop, all in this one pass (a stopped job is not stepped again), the
// watchdog fed after each directory. The pass asks the card for no more of them than the list
// held, 16 (#1748): the first EXTRACT_STOP_DIRS still waiting, in the archive's order (as the old
// list had them), get their date and mode, three calls each at most (the look, the date, the
// mode: dir_finish()). Every one
// past those keeps the time of extraction, and the mode it was made with wherever that has no
// bit the entry's mode lacks: private (0700) for one its entry made, FS_MODE_DIR for one made on
// the way to an entry (DIR_OPEN). Where the entry's mode lacks one (not the owner's rwx: 0500,
// 0000; for one made on the way also 0750, 0711, 0700), it gets the entry's mode, in two calls
// (the look, the mode), if it is still the directory this run made:
// nothing more comes into it now (dir_from() holds a mode back while entries may come).
// The log says once how many were past the first ones. Not on another card (date_dir()).
static __attribute__((noinline)) void stop_dirs(shell_t *sh, extract_t *x) {
    for (unsigned n = 0; n < EXTRACT_STOP_DIRS && x->dates_at < x->dates_used; n++) {
        date_dir(sh, x);
        wdog_feed();
    }
    unsigned left = 0;
    for (; x->dates_at < x->dates_used; left++) {
        const uint8_t *rec = x->dates + x->dates_at;
        unsigned mode = kept_mode(rec) & DIR_BITS, made = made_with(kept_mode(rec));
        bool narrower = (mode & made) != made;
        if (narrower) {
            kept_load(x, rec);
            if (dir_still(files_cred(sh), x, x->work))
                fs_set_mode(files_cred(sh), x->work, x->mode & DIR_BITS);
            wdog_feed();
        }
        x->dates_at = (uint16_t)(x->dates_at + EXTRACT_DATE_HEAD + kept_len(rec));
    }
    if (left)
        log_msg(SOS_LOG_USER | SOS_LOG_INFO, DIR_STOP_PAST, x->cmd, left);
}

// A directory that was there before the run, which an entry names: narrowed to the entry's mode
// under the mask (only bits both have), if it is the extractor's. Never widened, never another's.
// The look and the change are in this one pass, with nothing between them.
// Not inlined: the fs_stat_t (296 bytes) is on the stack only while it runs (as kind_at()).
static __attribute__((noinline)) void narrow_existing(extract_t *x, const fs_cred_t *who,
                                                      const extract_entry_t *e) {
    fs_stat_t st;
    if (fs_stat(who, x->dest, &st) != FS_OK || st.kind != FS_KIND_DIR ||
        st.uid != (fs_cred_is_root(who) ? 0 : who->uid))      // the uid it makes as
        return;
    unsigned was = st.mode & 07777u, want = was & made_mode(e);
    if (want != was)
        fs_set_mode(who, x->dest, want);
}

// --- extracting --------------------------------------------------------------------------------

typedef enum {
    PARENTS_THERE,
    PARENTS_MORE,                   // one was asked for or made: call again
    PARENTS_SKIPPED,                // said why
} parents_t;

// Whether the directory that `path` is in was made by this run. `path` is as it was afterwards.
static bool parent_made(const extract_t *x, char *path) {
    char *slash = strrchr(path, '/');
    if (!slash || slash == path)
        return false;
    *slash = '\0';
    bool made = seen_has(x, path);
    *slash = '/';
    return made;
}

// The directories above x->dest, created where missing: at most one of them asked of the card a
// call, from x->parent_at on. A name may have EXTRACT_DEPTH_MAX, and each question walks its path
// from the root, so all of them in one piece of work would hold the main loop for seconds. In a
// directory this run made nothing is expected, so there the next is made without asking first.
// The directory it is at is in x->work, put there anew at each call.
//
// The last directory found whole is remembered by its length and its hash under the run's key
// (known_len, known_hash), not its text. Another directory of that length with the same hash
// (2^-64 for a pair) would be taken as there without being asked for or made: then the entry's own
// step fails as it does for a directory someone removed meanwhile (the mkdir, the temporary's
// create or the rename into place says "no such directory"), the entry is skipped and
// said, and nothing is written anywhere else.
static __attribute__((noinline)) parents_t make_parents(shell_t *sh, extract_t *x,
                                                         const char *name) {
    const fs_cred_t *who = files_cred(sh);
    char *dir = x->work;
    strcpy(dir, x->dest);
    char *slash = strrchr(dir, '/');
    *slash = '\0';
    size_t len = (size_t)(slash - dir), tlen = strlen(x->target);
    if (len <= tlen || (len == x->known_len && path_hash(x, dir) == x->known_hash))
        return PARENTS_THERE;
    if (!x->parent_at)
        x->parent_at = strcmp(x->target, "/") ? tlen + 1 : 1;
    while (x->parent_at <= len) {
        char *p = dir + x->parent_at++;
        if (*p && *p != '/')
            continue;
        char save = *p;
        *p = '\0';
        if (seen_has(x, dir)) {             // made by this run: no need to ask the card
            *p = save;
            continue;
        }
        uint8_t kind = FS_KIND_OTHER;
        bool made = parent_made(x, dir);
        fs_err_t err = made ? FS_NOENT : extract_kind_at(who, dir, &kind);
        if (err != FS_OK) {
            files_note_change(sh, dir);
            err = fs_mkdir(who, dir);
            if (err == FS_OK) {
                if (seen_add(sh, x, dir))   // and, in this same pass, with its identity
                    seen_made(sh, x, dir, NULL);
                x->dirs++;
                return PARENTS_MORE;
            }
            // Someone else's since, or this run's from when it could remember no more names.
            if (!made || err != FS_EXIST || extract_kind_at(who, dir, &kind) != FS_OK) {
                extract_skip(sh, x, name, fs_strerror(err));
                return PARENTS_SKIPPED;
            }
        }
        if (kind != FS_KIND_DIR) {
            extract_skip(sh, x, name, "a file is in the way of its directory");
            return PARENTS_SKIPPED;
        }
        return PARENTS_MORE;
    }
    x->known_len = (uint16_t)len;
    x->known_hash = path_hash(x, dir);
    return PARENTS_THERE;
}

typedef enum {
    WAY_CLEAR,                      // nothing at x->dest
    WAY_SKIP,                       // skipped and said why, or a directory merged into
    WAY_OURS,                       // a directory entry for a directory this run made: merged
    WAY_REPLACE,                    // to be replaced (x->replace set for a file entry)
} way_t;

// What is at x->dest, and what to do about it. For a directory entry its identity goes into
// x->id (a file entry's x->id is its temporary's), and a directory there is this run's only if
// it is the one the run made (dir_made()): a path the run made that leads to another directory
// by now is taken as any directory that was there.
static way_t in_the_way(shell_t *sh, extract_t *x) {
    const char *name = x->entry.name;
    bool dir = x->entry.dir;
    uint8_t kind;
    fs_err_t err = id_at(files_cred(sh), x->dest, &kind, dir ? &x->id : NULL);
    if (err == FS_NOENT)
        return WAY_CLEAR;
    if (err != FS_OK) {
        extract_skip(sh, x, name, fs_strerror(err));
        return WAY_SKIP;
    }
    bool ours = seen_has(x, x->dest);       // made by this run (a name is its bytes)
    bool is_dir = kind == FS_KIND_DIR;
    bool swaps = x->tar && x->force, keeps = x->tar && !x->force;
    if (dir) {
        if (!is_dir && swaps)
            return WAY_REPLACE;             // place() removes it
        ours = ours && is_dir && dir_made(x);
        if (!is_dir && keeps)               // -k: kept, and no failure, as GNU tar
            extract_pass(sh, x, name, "exists, kept (-k)");
        else if (!is_dir)
            extract_skip(sh, x, name, "a file is in the way");
        else if (!ours && !keeps)           // not one this run made: merged, narrowed
            narrow_existing(x, files_cred(sh), &x->entry);
        return ours ? WAY_OURS : WAY_SKIP;  // an existing directory: merged
    }
    if (is_dir && !swaps) {
        extract_skip(sh, x, name, "is a directory");
        return WAY_SKIP;
    }
    if (keeps) {                            // -k: also what this run wrote, as GNU tar
        extract_skip(sh, x, name, "exists, kept (-k)");
        return WAY_SKIP;
    }
    if (!ours && !x->force) {
        char exists[32];
        snprintf(exists, sizeof(exists), "exists (%s replaces it)", x->force_flag);
        extract_pass(sh, x, name, exists);
        return WAY_SKIP;
    }
    x->replace = true;
    return WAY_REPLACE;
}

// --- a temporary in the target directory ---------------------------------------------------------

// Said for a file with no room for a temporary beside it, when the target directory's own path
// leaves none for the one written there either.
#define FAR_NO_ROOM "path too long: no room for its temporary (extract into a directory with a " \
                    "shorter path)"

// Where the current entry's temporary will be, decided before anything is made for it: beside
// the file (x->part), or with no room there in the target directory (x->far; x->part is empty
// until it is named, when it is made: far_open()). A directory needs none. NULL, or why the entry
// can't have one: the target's path is too long for "<target>/<cmd>-<digits>.part" to be one
// that `rm <path>` takes (partname.h's rule). In a frame of its own, as the other far_
// functions: not under the card's calls.
static __attribute__((noinline)) const char *temporary_for(extract_t *x, bool dir) {
    x->part[0] = '\0';
    x->far = !dir && !part_name(x->part, sizeof(x->part), x->dest);
    if (!x->far)
        return NULL;
    x->part[0] = '\0';                  // part_name() may leave a name there: none is the file's
    size_t len = below(x) + strlen(x->cmd) + 1 + FAR_HEX + sizeof(PARTNAME_SUFFIX) - 1;
    return len <= PARTNAME_PATH_BYTES ? NULL : FAR_NO_ROOM;
}

// The current file's temporary in the target directory, into x->part: digits drawn anew, so one
// left behind by a run that lost its power is not in a later file's way.
static void far_name(extract_t *x) {
    size_t at = below(x), clen = strlen(x->cmd);
    char *p = x->part;
    memcpy(p, x->target, at - 1);
    p += at - 1;
    *p++ = '/';
    memcpy(p, x->cmd, clen);
    p += clen;
    *p++ = '-';
    uint32_t r = (uint32_t)get_rand_64();
    for (unsigned k = 0; k < FAR_HEX; k++, r <<= 4)
        *p++ = "0123456789abcdef"[r >> 28];
    memcpy(p, PARTNAME_SUFFIX, sizeof(PARTNAME_SUFFIX));
}

// The current file's temporary in the target directory, named and made as any temporary is
// (place()), and its identity kept. The open's result; without an identity there is no
// temporary, and the empty file this call made is taken away again.
static __attribute__((noinline)) fs_err_t far_open(shell_t *sh, extract_t *x) {
    far_name(x);
    files_note_change(sh, x->part);
    fs_err_t err = fs_open(&x->out, files_cred(sh), x->part,
                           FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err != FS_OK)
        return err;
    err = fs_file_id(&x->out, &x->id);
    if (err != FS_OK) {                 // the handle went stale: the card is another by now
        fs_close(&x->out);
        fs_remove(files_cred(sh), x->part);
    }
    return err;
}

// Whether the file at x->part is still the temporary this run made:
// FS_OK; FS_NOENT when the name has another file by now, or none; else why the card didn't say.
// The fs_stat_t is this frame's alone (as extract_kind_at()).
static __attribute__((noinline)) fs_err_t part_ours(const fs_cred_t *who, const extract_t *x) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, x->part, &st);
    if (err != FS_OK)
        return err;
    bool same = st.kind == FS_KIND_FILE && st.id.ino == x->id.ino && st.id.gen == x->id.gen;
    return same ? FS_OK : FS_NOENT;
}

// "<cmd>: <name>: can't make its temporary <part>: <why>\n": the reason is the target
// directory's, where nobody would look for it, so the path is said whole.
static __attribute__((noinline)) void say_far_not_made(shell_t *sh, extract_t *x, const char *why) {
    size_t len = 0;
    extract_add(x, &len, x->cmd, false);
    extract_add(x, &len, ": ", false);
    extract_add(x, &len, x->entry.name, true);
    extract_add(x, &len, ": can't make its temporary ", false);
    extract_add(x, &len, x->part, true);
    extract_add(x, &len, ": ", false);
    extract_add(x, &len, why, false);
    extract_add(x, &len, "\n", false);
    progline_clear(&x->prog, sh);
    shell_ewrite(sh, x->line, len);
}

void extract_entry(shell_t *sh, extract_t *x) {
    const extract_entry_t *e = &x->entry;
    const char *name = e->name;
    bool stripped = false;
    const char *why = tar_name_clean(name, x->rel, sizeof(x->rel), &stripped);
    if (stripped && !x->said_strip) {
        progline_clear(&x->prog, sh);
        shell_eprintf(sh, "%s: removing leading / from names\n", x->cmd);
        x->said_strip = true;
    }
    if (why) {
        extract_skip(sh, x, name, why);
        return;
    }
    bool dir = e->dir;
    if (!x->rel[0]) {
        if (!dir)
            extract_skip(sh, x, name, "empty name");
        return;                             // "./": the target itself
    }
    // Joined to the target, the path must stay under it. With ".." refused and no link ever
    // followed (the layer lists links and never follows one), that holds by construction;
    // checked all the same.
    char *norm = x->work;           // kept in the job, off core 0's stack (#306)
    size_t tlen = strlen(x->target);
    if (!path_join(x->target, x->rel, x->dest, sizeof(x->dest))) {
        extract_skip(sh, x, name, "name too long");
        return;
    }
    if (!path_resolve("/", x->dest, norm, sizeof(x->work)) || strcmp(norm, x->dest) ||
        (tlen > 1 && (strncmp(norm, x->target, tlen) || norm[tlen] != '/'))) {
        extract_skip(sh, x, name, "unsafe path");
        return;
    }
    why = extract_too_deep(x->dest + 1, dir);
    if (why) {
        extract_skip(sh, x, name, why);
        return;
    }
    why = temporary_for(x, dir);
    if (why) {
        extract_skip(sh, x, name, why);
        return;
    }
    if (!strcmp(x->dest, x->arc) || (x->part[0] && !strcmp(x->part, x->arc))) {
        extract_pass(sh, x, name, "is the archive itself");
        return;
    }
    files_note_change(sh, x->dest);
    if (x->part[0])
        files_note_change(sh, x->part);
    x->placing = true;
    x->stage = EXTRACT_PLACE;
    x->parent_at = 0;
    extract_entry_more(sh, x);
}

static void next(extract_t *x, extract_stage_t stage) {
    x->stage = stage;
    x->placing = true;
}

// EXTRACT_PLACE: the entry's directories, then its own, or its .part opened.
static void place(shell_t *sh, extract_t *x) {
    const extract_entry_t *e = &x->entry;
    const char *name = e->name;
    parents_t parents = make_parents(sh, x, name);
    if (parents == PARENTS_MORE)
        x->placing = true;
    if (parents != PARENTS_THERE)
        return;

    // A file in a directory this run made can only be in the way if this run put it there:
    // then its name is among the paths created, and nothing needs looking up before writing.
    // Elsewhere the card is asked first, so that an existing file is skipped before its data is
    // written (#681). Either way the rename at the end refuses a name that exists (FS_EXIST)
    // and the decision is made then (EXTRACT_LOOK).
    const fs_cred_t *who = files_cred(sh);
    x->replace = false;
    if (e->dir) {
        // Private, and the archive's bits at the end (dir_from()): never wider for a moment
        // (permissions.md §3), and open to the extractor until its entries are in.
        fs_err_t err = fs_mkdir_flags(who, x->dest, FS_O_PRIVATE);
        way_t way = err == FS_EXIST ? in_the_way(sh, x) : WAY_CLEAR;
        if (way == WAY_REPLACE) {           // not a directory: gone now, ours made the next pass
            err = fs_remove(who, x->dest);
            if (err == FS_OK)
                next(x, EXTRACT_PLACE);
            else
                extract_skip(sh, x, name, fs_strerror(err));
            return;
        }
        if (way == WAY_OURS)                // made earlier in this run (make_parents(), or an
            dir_from(sh, x, e, true);       // earlier entry): this entry's, as GNU tar
        if (way != WAY_CLEAR)
            return;                         // merged, or skipped
        // Made: its identity, asked in this same pass, so of the directory just made. Without
        // one the entry is skipped: the directory stays as it is, private, and is not this
        // run's to finish.
        if (err == FS_OK)
            err = id_at(who, x->dest, NULL, &x->id);
        if (err != FS_OK) {
            extract_skip(sh, x, name, fs_strerror(err));
            return;
        }
        seen_add(sh, x, x->dest);
        dir_from(sh, x, e, false);          // the entry's date (UTC, as the card keeps it), mode
        x->dirs++;
        if (x->verbose)
            say(sh, x, x->rel, "directory");
        return;
    }
    if ((seen_has(x, x->dest) || !parent_made(x, x->dest)) && in_the_way(sh, x) == WAY_SKIP)
        return;
    // FS_O_EXCL: never someone's .part (#556). Private until its mode is set, at its end.
    fs_err_t err = x->far ? far_open(sh, x)     // extract_entry() saw that its name fits
                          : fs_open(&x->out, who, x->part,
                                    FS_O_WRITE | FS_O_CREATE | FS_O_EXCL | FS_O_PRIVATE);
    if (err == FS_OK && !x->far) {      // which file this run made (far_open() keeps its own)
        err = fs_file_id(&x->out, &x->id);
        if (err != FS_OK) {             // the handle went stale: the card is another by now
            fs_close(&x->out);
            fs_remove(who, x->part);
        }
    }
    if (err != FS_OK) {
        if (err == FS_EXIST) {          // named, whole (#886): a long name's is cut (partname.h)
            say_with(sh, x, name, part_shown(x), "exists (move or remove it)");
            count_failed(x);
        } else if (x->far) {            // the target directory's reason, not the file's own
            say_far_not_made(sh, x, fs_strerror(err));
            count_failed(x);
        } else {
            extract_skip(sh, x, name, fs_strerror(err));
        }
        return;
    }
    x->out_open = true;
    x->wrote = 0;
    x->mtime = e->mtime;
    x->dated = e->dated;
    x->mode = made_mode(e);
    x->synced_at = time_us_64();
}

// The current entry's .part, closed, is deleted. One that can't be is said: a later run would find
// it in its way.
static void drop_part(shell_t *sh, extract_t *x) {
    // Only while it is the file this run wrote (gone, or another file by now, is FS_NOENT: nothing
    // to delete; and one the card can't tell of is left, and said).
    fs_err_t err = part_ours(files_cred(sh), x);
    if (err == FS_OK)
        err = fs_remove(files_cred(sh), x->part);
    if (err != FS_OK && err != FS_NOENT)
        say_with(sh, x, x->entry.name, part_shown(x), "is left (remove it)");
}

// The current file isn't put in place, for `why`: its .part goes next.
static void not_placed(shell_t *sh, extract_t *x, const char *why) {
    extract_skip(sh, x, x->entry.name, why);
    next(x, EXTRACT_DROP);
}

// Before the rename of a temporary that replaces, or one in the target directory, in the same
// pass: whether it is still the file this run wrote. A name that has another file by now, or none, is left as it
// is and the entry skipped, saying so; when the card can't say, the entry is skipped as for any
// failure (the temporary goes next, if it can be told to be this run's then).
static __attribute__((noinline)) bool still_ours(shell_t *sh, extract_t *x) {
    fs_err_t err = part_ours(files_cred(sh), x);
    if (err == FS_NOENT) {
        say_with(sh, x, x->entry.name, x->part, "is no longer the file written for it: skipped");
        count_failed(x);
    } else if (err != FS_OK) {
        not_placed(sh, x, fs_strerror(err));
    }
    return err == FS_OK;
}

// The file that came from the target directory has its name. It was private there: its mode
// now, in the pass of its rename.
static __attribute__((noinline)) void far_mode(shell_t *sh, extract_t *x) {
    if (x->mode != FS_MODE_FILE_PRIVATE)
        fs_set_mode(files_cred(sh), x->dest, x->mode);
}

// The current file has its name.
static void file_placed(shell_t *sh, extract_t *x) {
    if (x->far)
        far_mode(sh, x);
    seen_add(sh, x, x->dest);
    x->files++;
    if (!x->dated)
        say_undated(sh, x);
    if (x->verbose) {
        size_t len = 0;
        extract_add(x, &len, x->rel, true);
        extract_add(x, &len, "\n", false);
        shell_write(sh, x->line, len);
    }
}

// The current file's data has all been written: close it, dated and with its mode. The rest is
// one stage a pass.
void extract_file_end(shell_t *sh, extract_t *x) {
    x->out_open = false;
    // Closed with the entry's date, in the close's own write of the file (#681): no lookup of the
    // name afterwards. A date the card can't hold closes plainly, and the file keeps the
    // extraction's; so does an entry with no date, closed plainly here. A temporary beside its
    // file gets the archive's mode in that same write (fs_close_as()): the mode is set on the
    // file this run wrote, with no lookup either. One in the target directory stays private
    // (file_placed() gives the mode), as does a file whose mode is the private one it was made
    // with. A close that fails, or a mode the layer refuses, skips the entry and says why.
    const fs_time_t date = fs_time_s(x->mtime);     // an archive's: whole seconds
    fs_err_t err;
    if (!x->far && x->mode != FS_MODE_FILE_PRIVATE)
        err = fs_close_as(&x->out, files_cred(sh), x->dated ? &date : NULL, x->mode);
    else
        err = x->dated ? fs_close_at(&x->out, date) : fs_close(&x->out);
    if (err != FS_OK)
        not_placed(sh, x, fs_strerror(err));
    else
        next(x, x->replace ? EXTRACT_REPLACE : EXTRACT_MOVE);
}

// The rename onto x->dest failed with `err`. For tar an empty directory there gives way, and the
// file takes its place the next pass; one with something in it stays, and so does one that rm
// would refuse as somebody's working directory. Only asked after a failure, so that a replacement
// costs no more lookups. In a frame of its own, as still_ours().
static __attribute__((noinline)) void give_way(shell_t *sh, extract_t *x, fs_err_t err) {
    const fs_cred_t *who = files_cred(sh);
    if (x->tar && err == FS_ISDIR) {
        const char *user;
        const char *in_use = rm_cwd_refusal(sh, x->dest, &user);
        if (in_use) {
            not_placed(sh, x, in_use);
            return;
        }
        err = fs_remove(who, x->dest);
        if (err == FS_OK) {
            next(x, EXTRACT_REPLACE);
            return;
        }
    }
    not_placed(sh, x, fs_strerror(err));
}

void extract_entry_more(shell_t *sh, extract_t *x) {
    const fs_cred_t *who = files_cred(sh);
    fs_err_t err;
    way_t way;
    x->placing = false;                     // unless there is more: next(), dir_from()
    switch (x->stage) {
    case EXTRACT_PLACE:
        place(sh, x);
        break;
    case EXTRACT_MOVE:
        // Nothing was in the way when the entry started (or it wasn't asked, see place()): the
        // rename alone, which refuses a name that exists. It goes by the temporary's name, with
        // no look at it first: while the temporary is open to write, the layer refuses to remove
        // it, rename it, replace onto it or open it to empty or write it, for every credential
        // (FS_BUSY, the open-file table), and when it is closed it has its mode
        // (extract_file_end()). (One in the target directory is looked at: still_ours().)
        if (x->far && !still_ours(sh, x))
            break;
        err = fs_rename(who, x->part, x->dest, 0);
        if (err == FS_OK)
            file_placed(sh, x);
        else if (err == FS_EXIST)
            next(x, EXTRACT_LOOK);
        else
            not_placed(sh, x, fs_strerror(err));
        break;
    case EXTRACT_LOOK:
        way = in_the_way(sh, x);
        if (way == WAY_REPLACE)
            next(x, EXTRACT_REPLACE);
        else if (way == WAY_SKIP)
            next(x, EXTRACT_DROP);          // it said why
        else                                // gone again: someone else is at work on the name
            not_placed(sh, x, fs_strerror(FS_EXIST));
        break;
    case EXTRACT_REPLACE: {
        // The temporary is put in place only while it is the file written.
        if (!still_ours(sh, x))
            break;
        err = fs_rename(who, x->part, x->dest, FS_RENAME_REPLACE);
        if (err == FS_OK)
            file_placed(sh, x);
        else
            give_way(sh, x, err);
        break;
    }
    case EXTRACT_DROP:
        drop_part(sh, x);
        break;
    case EXTRACT_DIR:
        dir_finish(sh, x, x->dest);
        break;
    }
}

// --- the run -----------------------------------------------------------------------------------

void extract_init(extract_t *x, const char *cmd, const char *force_flag) {
    x->cmd = cmd;
    x->force_flag = force_flag;
    x->seen_key[0] = get_rand_64();
    x->seen_key[1] = get_rand_64();
    x->seen_blocks = memlimit_get(MEMLIMIT_TAR_PATHS) / EXTRACT_SEEN_BLOCK;
}

const char *extract_write(extract_t *x, const void *data, size_t n) {
    size_t bw;
    fs_err_t err = fs_write(&x->out, data, n, &bw);
    x->bytes += bw;
    x->wrote += bw;
    if (err == FS_NOSPC)                    // a short write
        return "card full";
    if (err == FS_OK)
        err = files_sync_if_due(&x->out, &x->synced_at);
    return err == FS_OK ? NULL : fs_strerror(err);
}

void extract_file_drop(shell_t *sh, extract_t *x, const char *why) {
    fs_close(&x->out);
    drop_part(sh, x);
    x->out_open = false;
    x->bytes -= x->wrote;
    extract_skip(sh, x, x->entry.name, why);
}

bool extract_end(shell_t *sh, extract_t *x, bool now) {
    // Stopped with an entry under way: its .part goes, or its directory is finished. On another
    // card the name is someone else's (#446). Both are bounded: one temporary (a look at it when
    // it is in the target directory, and its delete), one directory (a look at it, its date and
    // its mode).
    bool part = x->out_open || (x->placing && x->stage >= EXTRACT_MOVE && x->stage <= EXTRACT_DROP);
    bool late = x->placing && x->stage == EXTRACT_DIR, same_card = !files_card_changed(x->hold);
    if (x->out_open)
        fs_close(&x->out);
    x->out_open = x->placing = false;
    if (part && same_card)
        drop_part(sh, x);
    if (late && same_card)
        dir_finish(sh, x, x->dest);
    if (part || late)
        wdog_feed();
    if (!now)
        return !date_dir(sh, x);            // one directory; the step has its time
    stop_dirs(sh, x);                       // the one pass there is: bounded there
    return true;
}

void extract_free(extract_t *x) {
    for (size_t b = 0; b < EXTRACT_SEEN_BLOCKS; b++)
        heap_release(HEAP_FILES, x->seen[b]);
}

// The summary (#679): the counts, then the size, the time and the rate, with the archive's size
// when it was gzipped; and for xf one log line, so that a long run can be checked afterwards.
const char *extract_from(char *buf, size_t n, uint64_t packed) {
    char arc[PROGLINE_FMT];
    buf[0] = '\0';
    if (packed)
        snprintf(buf, n, " from %s", progline_size(arc, packed));
    return buf;
}

void extract_summary(shell_t *sh, extract_t *x, uint64_t packed, const char *why) {
    progline_clear(&x->prog, sh);
    uint64_t us = time_us_64() - x->start_us;
    char size[PROGLINE_FMT], from[PROGLINE_FMT + 8], took[PROGLINE_FMT];
    progline_size(size, x->bytes);
    progline_time(took, us);
    extract_from(from, sizeof(from), packed);
    unsigned rate = progline_rate_kbs(x->bytes, us);
    char per_s[PROGLINE_FMT];
    progline_per_s(per_s, x->files, us);
    shell_eprintf(sh, "%u files, %u directories, %u skipped: %s%s in %s (%u KB/s, %s files/s)\n",
                  x->files, x->dirs, x->skipped, size, from, took, rate, per_s);
    // The counts first: LOG_LINE_MAX cuts the paths, which come last, not them.
    log_msg(SOS_LOG_USER | SOS_LOG_INFO, "%s: %u files, %u directories, %u skipped, %s in %s%s%s: "
            "%s into %s", x->cmd, x->files, x->dirs, x->skipped, size, took,
            why ? ", stopped: " : "", why ? why : "", x->arc[0] ? x->arc : "a pipe", x->target);
}

// xf's progress line (#679): "9120 files, 98.0 MB, 31% of the archive, 118 KB/s: <directory>",
// the directory of the entry being written; no percentage from a pipe (no size).
void extract_draw(shell_t *sh, extract_t *x, uint64_t read, uint64_t size) {
    if (!progline_due(&x->prog, sh))
        return;
    char head[96], done[PROGLINE_FMT], pct[32] = "";
    if (size)
        snprintf(pct, sizeof(pct), ", %u%% of the archive",
                 (unsigned)(read * 100 / size));
    char *slash = strrchr(x->rel, '/');     // the last entry's name, cleaned: its directory
    snprintf(head, sizeof(head), "%u files, %s%s, %u KB/s%s", x->files,
             progline_size(done, x->bytes), pct,
             progline_rate_kbs(x->bytes, time_us_64() - x->start_us), slash ? ": " : "");
    if (slash)
        *slash = '\0';                      // put back below: x->rel is the entry's name
    progline_draw(&x->prog, sh, head, slash ? x->rel : NULL);
    if (slash)
        *slash = '/';
}
