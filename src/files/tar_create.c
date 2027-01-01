// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tar cf and tar czf (docs/design/archives.md §6.7): files and directories on the card into a tar
// archive, plain or gzipped (files/gzw.h), with headers from files/tar_write.h, as a shell job.
//
// Each step does a bounded amount of work for STEP_US: a directory entry read and its header
// written, or a 4 KB read from a file and its write (through deflate for `cz`). Directories are
// walked in directory order. The walk's stack is in the job, on the heap, not on the C stack: per
// level a directory handle (fs_dir_t), how many entries have been read from it, and the length of
// its path and of its stored name (prefixes of the current ones), at most LEVELS deep. Each open
// directory takes one of the layer's handle records (FS_HANDLES, 32 for everyone: the log writer,
// SFTP, other shells; the rule dates from FatFs's lock table of 16), so at most DIRS_OPEN levels
// are open at a time: going deeper closes the outermost open one, and coming back to a closed level
// opens it again and reads past the entries already taken. A directory changed meanwhile may then
// have an entry missed or taken twice; GNU tar has the same race.
//
// Skipped with a note, the archive still made and the command failed (not for an archive to the
// output, and not for the archive itself and its .part, which only get the note): a file being
// written (busy because it is open for writing: the layer refuses a second open), anything that
// can't be opened or read, entries whose own path on the card is past the layer's 511 bytes
// (ABS_LEN; a directory moved deeper leaves such; so a stored name has at most 510, and "/<name>"
// is a path the card takes when `tar x` restores it), directories deeper than LEVELS, paths given
// that don't exist. A link or a special file is left out with a note and no failure. A name over
// 100 bytes that has no ustar prefix split goes in a pax record (tar_write.c), which `tar x`, GNU
// tar and bsdtar read. A file that shrinks while it is read is padded with zeros to the size its
// header gave. The archive is written to <archive>.part and put in place with files_install_part()
// at the end, replacing an existing one only with -f. Ctrl-C, a write error or a full card deletes
// the .part; so does an archive with nothing in it.
//
// Progress (#679): as tar.c's: the summary's size (file data read), time and rate, a progress
// line on a terminal without v, and one log line at the end, also when stopped.
//
// Dates: the card keeps UTC seconds (SOS keeps zones display-only), so a file's date goes into its
// header as the layer gives it.
//
// The card through the file layer (src/fs/fs.h), as the shell (files_cred()), its results worded
// by fs_strerror().
//
// Memory: the job (two file handles, the walk, paths, two 4 KB buffers: ~12 KB), in the PSRAM pool
// on a board with one (FS_HEAP_FILES, fs/fs.h), and, for `cz`, zlib's ~54 KB in SRAM (gzw_heap(),
// at the default settings). Refused when what lands in SRAM would leave less than HEAP_KEEP free;
// and one at a time across the shells (files/bigjob.h).

#include "files/tar.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "files/bigjob.h"
#include "files/extract.h"
#include "files/files.h"
#include "files/gzw.h"
#include "files/partname.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/tar_parse.h"
#include "files/tar_write.h"
#include "fs/fs.h"
#include "shell/progline.h"

#define PATH_LEN    256             // a typed path of up to 255 bytes, and its NUL
#define ABS_LEN     512             // an entry's path on the card: the layer's 511 bytes, its NUL

// A stored name is the entry's path less what is above the names given (the -C directory, or
// the root's '/'), so it is at least a byte shorter: at most ABS_LEN - 2 bytes. That is what
// `tar x` can restore, "/" + the name within its 511 bytes, extracting into the root (#557, F067,
// #1427; deeper -C directories leave less), and within what tar_parse.c reads back, with a
// directory's '/'.
_Static_assert(ABS_LEN == EXTRACT_PATH_LEN, "what `tar c` stores, `tar x` restores");
_Static_assert(ABS_LEN - 2 <= TAR_NAME_MAX - 2, "and reads back");
#define STEP_US     20000           // work per job step before letting the main loop run
#define BUF         4096            // a file's data read, and deflate's output
// Heap left free while a job runs: heap_reserve(), 64 KB and 64 KB more for each TLS connection
// still opening, whose handshake tls_admit() promised that room (#914, the user's decision D5).
#define HEAP_KEEP   ((unsigned)heap_reserve())
#define LEVELS      16              // directories deep the walk goes
#ifdef SOS_PROGRAM
#define DIRS_OPEN   2               // a program's most (files/openfiles.h)
#else
#define DIRS_OPEN   4               // and how many of them it keeps open at a time
#endif
#define SAID_MAX    (TAR_NAME_MAX + 96)
#define PART        ".part"
#define QUEUE       (4 * BUF)       // to the output: what one piece of work may make (the
                                    // archive's end is 10 KB of zeros), waiting for room

typedef struct {
    fs_dir_t dir;
    bool open;                      // `dir` is open (else it is opened again when needed)
    uint32_t read;                  // entries taken from it so far
    uint32_t skip;                  // opened again: entries still to read past
    size_t abs_len, rel_len;        // the directory's path and stored name: their lengths
} level_t;

typedef struct {
    bool gz, force, verbose;
    bool to_out;                    // the archive is the command's output, not a file
    bool end_made;                  // to the output: the archive's end has been made
    uint8_t *q;                     // to the output: bytes waiting for room (QUEUE, HEAP_FILES)
    size_t q_len;
    bool said_strip;                // "removing leading /" said once
    bool in_open;                   // a file's data is being copied
    bool shrank;                    // and it ended early: zeros make up the rest
    char **names;                   // the archive and the paths as typed (copies, one block)
    char **paths;                   // names + 1
    int n, next;
    int depth;                      // levels in the walk
    int open;                       // and how many of them are open
    const char *stop;               // why the job stops (static text), or NULL
    fs_file_t in, out;              // the file being read, the archive's .part
    fs_id_t part_id;                // the .part made: only this one is installed or deleted
    fs_id_t old;                    // the archive that is to be replaced, if `force` found one: it isn't packed
    bool has_old;
    const char *arg;                // the archive as typed (a copy, in `paths`' block)
    char arc[PATH_LEN];
    char part[PATH_LEN + sizeof(PART)];
    char target[PATH_LEN];          // -C, or the working directory
    char abs[ABS_LEN];              // the entry's path on the card
    char rel[TAR_NAME_MAX];         // and its name in the archive
    uint64_t size, left;            // in_open: the header's size, and how much is still to write
    uint64_t written;               // archive bytes made (before gzip)
    uint64_t out_bytes;             // bytes written to the .part
    uint64_t read;                  // file data read (#679: the summary's size and rate)
    uint64_t start_us;              // when the job started
    uint64_t synced_at;
    unsigned files, dirs, skipped;
    progline_t prog;                // on a terminal, without v (#679)
    level_t level[LEVELS];
    gzw_t gzw;
    char line[SAID_MAX];
    uint8_t buf[BUF];
    uint8_t zbuf[BUF];
    size_t zlen;                    // to a file: zbuf[0..zlen) of the archive, not yet written.
                                    // It is gathered until zbuf is full, so that every write
                                    // but the last is a whole 4 KB at a block's edge
    files_hold_t hold;              // the files hold (files.h), given back at the end
    const void *big;                // its bigjob owner (shell_job_owner() at its start)
} tarc_t;

static const uint8_t zero_block[TAR_BLOCK];

// --- output ------------------------------------------------------------------------------------

// "tar: <name>: <why>\n", or with `why` NULL just "<name>\n" (v): the name in full
// (shell_printf() cuts at 255 bytes), control characters shown as '?'.
static void say(shell_t *sh, tarc_t *j, const char *name, const char *why) {
    size_t len = why ? (size_t)snprintf(j->line, sizeof(j->line), "tar: ") : 0;
    for (; *name && len < sizeof(j->line) - 64; name++) {
        unsigned char c = (unsigned char)*name;
        j->line[len++] = c < 0x20 || c == 0x7f ? '?' : (char)c;
    }
    int w = snprintf(j->line + len, sizeof(j->line) - len, "%s%s\n", why ? ": " : "",
                     why ? why : "");
    if (w > 0)
        len += (size_t)w < sizeof(j->line) - len ? (size_t)w : sizeof(j->line) - len - 1;
    progline_clear(&j->prog, sh);
    if (why || j->to_out)                   // a message, or -v's names when the output is the
        shell_ewrite(sh, j->line, len);     // archive (as GNU tar): never into the stream
    else
        shell_write(sh, j->line, len);
}

static void pass(shell_t *sh, tarc_t *j, const char *name, const char *why) {
    say(sh, j, name, why);
    j->skipped++;
}

// An entry that was to go in and doesn't: the command fails, and the archive is still made, whole but
// for this entry. So the next command of a pipe reads it to its normal end, and a `>` file isn't said
// to be cut. One that stops later (stopped()) is.
static void skip(shell_t *sh, tarc_t *j, const char *name, const char *why) {
    pass(sh, j, name, why);
    shell_job_failed_whole(sh);
}

// Bytes for the .part, or (to the output) for the queue. False (j->stop set) on a write error
// or a full card.
static bool put(tarc_t *j, const uint8_t *p, size_t n) {
    if (j->to_out) {
        if (j->q_len + n > QUEUE) {         // can't happen: the step waits for an empty queue
            j->stop = "output queue full";
            return false;
        }
        memcpy(j->q + j->q_len, p, n);
        j->q_len += n;
        j->out_bytes += n;
        return true;
    }
    size_t bw;
    fs_err_t err = fs_write(&j->out, p, n, &bw);
    if (err == FS_NOSPC) {                  // a short write
        j->stop = "card full";
        return false;
    }
    if (err == FS_OK)
        err = files_sync_if_due(&j->out, &j->synced_at);
    if (err != FS_OK) {
        j->stop = fs_strerror(err);
        return false;
    }
    j->out_bytes += n;
    return true;
}

// Archive bytes: to the .part, or through deflate (`last`: the archive's end). False (j->stop
// set) on an error.
static bool emit(tarc_t *j, const uint8_t *p, size_t n, bool last) {
    j->written += n;
    if (!j->gz && j->to_out)
        return put(j, p, n);
    if (!j->gz) {                           // to a file: through zbuf, in whole pieces
        while (n) {
            size_t take = sizeof(j->zbuf) - j->zlen;
            if (take > n)
                take = n;
            memcpy(j->zbuf + j->zlen, p, take);
            j->zlen += take;
            p += take;
            n -= take;
            if (j->zlen == sizeof(j->zbuf)) {
                j->zlen = 0;
                if (!put(j, j->zbuf, sizeof(j->zbuf)))
                    return false;
            }
        }
        if (last && j->zlen) {
            size_t all = j->zlen;
            j->zlen = 0;
            return put(j, j->zbuf, all);
        }
        return true;
    }
    for (;;) {
        size_t room = sizeof(j->zbuf) - j->zlen, made;
        if (!gzw_feed(&j->gzw, &p, &n, last, j->zbuf + j->zlen, room, &made)) {
            j->stop = j->gzw.error;
            return false;
        }
        j->zlen += made;
        bool end = !n && made < room && (!last || gzw_done(&j->gzw));
        // To the output as it comes; to a file when zbuf is full, and what is left at the end.
        if (j->zlen && (j->to_out || j->zlen == sizeof(j->zbuf) || (end && last))) {
            size_t all = j->zlen;
            j->zlen = 0;
            if (!put(j, j->zbuf, all))
                return false;
        }
        if (end)
            return true;
    }
}

static bool emit_zeros(tarc_t *j, size_t n) {
    for (; n > TAR_BLOCK; n -= TAR_BLOCK)
        if (!emit(j, zero_block, TAR_BLOCK, false))
            return false;
    return !n || emit(j, zero_block, n, false);
}

// --- entries -----------------------------------------------------------------------------------

// What the walk and the paths given need of an entry, from the layer's fs_stat_t: the date (UTC
// seconds; 0 is one, 1970-01-01), the kind, and the mode and owner the archive records
// (docs/design/permissions.md §10).
typedef struct {
    int64_t mtime;
    bool dir, other;                // other: a link or a special file, which has nothing to read
    uint16_t mode, uid, gid;
    fs_id_t id;
} entry_t;

// The header for j->rel, with e's date, mode and owner. False (j->stop set) on an error.
static bool header(tarc_t *j, const entry_t *e, uint64_t size) {
    size_t len = tarw_header_owned(j->buf, j->rel, e->dir, size, e->mtime, e->mode, e->uid,
                                   e->gid);
    return emit(j, j->buf, len, false);     // len > 0: j->rel was checked
}

// The directory j->abs: its header (unless it is -C's directory itself: j->rel empty), then into
// the walk. False if the job must stop.
static bool add_dir(shell_t *sh, tarc_t *j, const entry_t *e) {
    if (j->depth == LEVELS) {
        char why[48];
        snprintf(why, sizeof(why), "more than %d directories deep, skipped", LEVELS);
        skip(sh, j, j->rel, why);
        return true;
    }
    if (j->open == DIRS_OPEN) {             // the outermost open level makes room
        level_t *o = j->level;
        while (!o->open)
            o++;
        fs_closedir(&o->dir);
        o->open = false;
        j->open--;
    }
    level_t *l = &j->level[j->depth];
    fs_err_t err = fs_opendir(&l->dir, files_cred(sh), j->abs);
    if (err != FS_OK) {
        skip(sh, j, j->rel[0] ? j->rel : j->abs, fs_strerror(err));
        return true;
    }
    l->open = true;
    l->read = l->skip = 0;
    j->open++;
    if (j->rel[0]) {
        if (!header(j, e, 0)) {
            fs_closedir(&l->dir);
            l->open = false;
            j->open--;
            return false;
        }
        j->dirs++;
        if (j->verbose) {
            size_t len = strlen(j->rel);
            j->rel[len] = '/';
            j->rel[len + 1] = '\0';
            say(sh, j, j->rel, NULL);
            j->rel[len] = '\0';
        }
    }
    l->abs_len = strlen(j->abs);
    l->rel_len = strlen(j->rel);
    j->depth++;
    return true;
}

// The file j->abs: checked, opened, its header; its data follows in later pieces. False if the
// job must stop.
// The open file's size and which one it is, or why that can't be said: a file that somebody took away since the open must not go in
// as an empty one. In a frame of its own, as read_entry().
static __attribute__((noinline)) fs_err_t open_size(const tarc_t *j, uint64_t *size, fs_id_t *id) {
    fs_stat_t st;
    fs_err_t err = fs_fstat(&j->in, &st);
    *size = st.size;
    *id = st.id;
    return err;
}

static bool add_file(shell_t *sh, tarc_t *j, const entry_t *e) {
    if (!strcmp(j->abs, j->arc) || !strcmp(j->abs, j->part)) {
        pass(sh, j, j->rel, "the archive itself, skipped");
        return true;
    }
    if (e->other) {
        pass(sh, j, j->rel, "link or special file skipped");
        return true;
    }
    // Being written: open for writing, which the layer refuses to open a second time (FS_BUSY).
    fs_err_t err = fs_open(&j->in, files_cred(sh), j->abs, FS_O_READ);
    if (err != FS_OK) {
        skip(sh, j, j->rel, err == FS_BUSY ? "being written, skipped" : fs_strerror(err));
        return true;
    }
    uint64_t size;
    fs_id_t is;
    err = open_size(j, &size, &is);
    if (err != FS_OK) {
        fs_close(&j->in);
        skip(sh, j, j->rel, fs_strerror(err));
        return true;
    }
    // The archive that is replaced, if it came here by another name since (the .part is open to write: FS_BUSY).
    if (j->has_old && is.ino == j->old.ino && is.gen == j->old.gen) {
        fs_close(&j->in);
        pass(sh, j, j->rel, "the archive itself, skipped");
        return true;
    }
    if (!header(j, e, size)) {
        fs_close(&j->in);
        return false;
    }
    j->files++;
    if (j->verbose)
        say(sh, j, j->rel, NULL);
    j->in_open = true;
    j->shrank = false;
    j->size = j->left = size;
    return true;
}

// A piece of the open file's data, or its end: the padding to the next block.
static bool copy_data(shell_t *sh, tarc_t *j) {
    if (!j->left) {
        j->in_open = false;
        fs_close(&j->in);
        return emit_zeros(j, tarw_pad(j->size));
    }
    size_t n = j->left < BUF ? (size_t)j->left : BUF;
    size_t br = 0;
    if (!j->shrank) {
        fs_err_t err = fs_read(&j->in, j->buf, n, &br);
        if (err != FS_OK || br == 0) {
            say(sh, j, j->rel,
                err != FS_OK ? fs_strerror(err) : "shrank while read");
            say(sh, j, j->rel, "padded with zeros to its size");
            j->shrank = true;
            shell_job_failed(sh);       // the archive is made, but isn't a good copy of this file
        }
    }
    if (j->shrank) {
        memset(j->buf, 0, n);
        br = n;
    } else {
        j->read += br;
    }
    j->left -= br;
    return emit(j, j->buf, br, false);
}

// What is at `path`, asked as `who`, into *e. In a frame of its own, as read_entry().
static __attribute__((noinline)) fs_err_t stat_entry(const fs_cred_t *who, const char *path,
                                                     entry_t *e) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err == FS_OK) {
        e->mtime = st.mtime.sec;
        e->dir = st.kind == FS_KIND_DIR;
        e->other = !e->dir && st.kind != FS_KIND_FILE;
        e->mode = st.mode;
        e->uid = st.uid;
        e->gid = st.gid;
        e->id = st.id;
    }
    return err;
}

// The next path given: its directory or file. False if the job must stop.
static bool start_path(shell_t *sh, tarc_t *j) {
    const char *arg = j->paths[j->next++];
    bool stripped = false;
    const char *why = tar_name_clean(arg, j->rel, TAR_NAME_MAX - 1, &stripped);
    if (stripped && !j->said_strip) {
        progline_clear(&j->prog, sh);
        shell_eprintf(sh, "tar: removing leading / from names\n");
        j->said_strip = true;
    }
    if (why) {
        skip(sh, j, arg, why);
        return true;
    }
    if (!path_resolve(j->target, arg, j->abs, PATH_LEN)) {
        skip(sh, j, arg, "path too long");
        return true;
    }
    entry_t e = {.mtime = 0, .dir = true, .mode = 0755};    // the root has no entry to stat
    if (strcmp(j->abs, "/")) {
        fs_err_t err = stat_entry(files_cred(sh), j->abs, &e);
        if (err != FS_OK) {
            skip(sh, j, arg, err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR
                                 ? "no such file or directory" : fs_strerror(err));
            return true;
        }
    }
    if (e.dir)
        return add_dir(sh, j, &e);
    return add_file(sh, j, &e);
}

// The innermost level done (or failed): closed, off the walk.
static void pop(tarc_t *j) {
    level_t *l = &j->level[--j->depth];
    if (l->open) {
        fs_closedir(&l->dir);
        l->open = false;
        j->open--;
    }
}

// The next entry of level `l` (the innermost, open) into j->abs and j->rel, and into *e. False
// when there is nothing to add this time: the directory's end or a read error (the level popped,
// the error said, `name` the level's), an entry passed over again (opened again), a name too
// long (said). In a frame of its own, so that the fs_stat_t (296 bytes) is not on the stack
// under add_file()'s open and add_dir()'s.
static __attribute__((noinline)) bool read_entry(shell_t *sh, tarc_t *j, level_t *l,
                                                 const char *name, entry_t *e) {
    fs_stat_t st;
    fs_err_t err = fs_readdir(&l->dir, &st);
    if (err != FS_OK || !st.name[0]) {
        if (err != FS_OK)
            skip(sh, j, name, fs_strerror(err));
        pop(j);
        return false;
    }
    if (l->skip) {
        l->skip--;
        return false;
    }
    l->read++;
    size_t name_len = strlen(st.name);
    size_t abs_sep = l->abs_len > 1 ? 1 : 0, rel_sep = l->rel_len ? 1 : 0;
    // Never cut: an entry whose path the card's own calls wouldn't take is said and left out.
    // Its stored name, shorter than the path, then fits what `tar x` restores (ABS_LEN, above).
    if (l->abs_len + abs_sep + name_len >= ABS_LEN) {
        char *rel = j->rel + l->rel_len;
        snprintf(rel, TAR_NAME_MAX - l->rel_len, "%s%s", rel_sep ? "/" : "", st.name);
        skip(sh, j, j->rel, "name too long, skipped");
        return false;
    }
    if (abs_sep)
        j->abs[l->abs_len] = '/';
    memcpy(j->abs + l->abs_len + abs_sep, st.name, name_len + 1);
    if (rel_sep)
        j->rel[l->rel_len] = '/';
    memcpy(j->rel + l->rel_len + rel_sep, st.name, name_len + 1);
    e->mtime = st.mtime.sec;
    e->dir = st.kind == FS_KIND_DIR;
    e->other = !e->dir && st.kind != FS_KIND_FILE;
    e->mode = st.mode;
    e->uid = st.uid;
    e->gid = st.gid;
    return true;
}

// The next entry of the innermost directory, or its end. A level closed to make room is opened
// again and read past what was taken, an entry a piece.
static bool walk(shell_t *sh, tarc_t *j) {
    level_t *l = &j->level[j->depth - 1];
    j->abs[l->abs_len] = '\0';
    j->rel[l->rel_len] = '\0';
    const char *name = l->rel_len ? j->rel : j->abs;
    if (!l->open) {                         // the deeper levels are gone: there is room
        fs_err_t err = fs_opendir(&l->dir, files_cred(sh), j->abs);
        if (err != FS_OK) {
            skip(sh, j, name, fs_strerror(err));
            j->depth--;
            return true;
        }
        l->open = true;
        l->skip = l->read;
        j->open++;
    }
    entry_t e;
    if (!read_entry(sh, j, l, name, &e))
        return true;
    if (e.dir)
        return add_dir(sh, j, &e);
    return add_file(sh, j, &e);
}

// --- the job -----------------------------------------------------------------------------------

static bool job_end(shell_t *sh, tarc_t *j) {
    heap_release(HEAP_FILES, j->q);
    while (j->depth > 0)
        pop(j);
    if (j->in_open)
        fs_close(&j->in);
    if (j->gz)
        gzw_end(&j->gzw);
    bigjob_end(j->big);             // the owner from its start, not now's
    (void)sh;
    files_release(j->hold);
    heap_release(HEAP_FILES, (void *)j->names);
    heap_release(HEAP_FILES, j);
    return false;
}

// The counts so far, the size read, the time and the rate (#679); and one log line. `made`: the
// archive's size once it is complete, else 0.
static void summary(shell_t *sh, tarc_t *j, uint64_t made, const char *why) {
    progline_clear(&j->prog, sh);
    uint64_t us = time_us_64() - j->start_us;
    char size[PROGLINE_FMT], took[PROGLINE_FMT];
    progline_size(size, j->read);
    progline_time(took, us);
    char per_s[PROGLINE_FMT];
    progline_per_s(per_s, j->files, us);
    const char *arc = j->to_out ? "-" : j->arg;
    if (made)
        shell_eprintf(sh, "%s: %u files, %u directories, %u skipped: %s read in %s (%u KB/s, "
                      "%s files/s), %llu bytes made\n", arc, j->files, j->dirs, j->skipped, size,
                      took, progline_rate_kbs(j->read, us), per_s, (unsigned long long)made);
    else
        shell_eprintf(sh, "%s: %u files, %u directories, %u skipped: %s read in %s (%u KB/s, "
                      "%s files/s)\n", arc, j->files, j->dirs, j->skipped, size, took,
                      progline_rate_kbs(j->read, us), per_s);
    // The counts first: LOG_LINE_MAX cuts the paths, which come last, not them.
    log_msg(SOS_LOG_USER | SOS_LOG_INFO, "tar: %u files, %u directories, %u skipped, %s in %s%s%s: "
            "%s from %s", j->files, j->dirs, j->skipped, size, took, why ? ", stopped: " : "",
            why ? why : "", j->to_out ? "an archive to the output" : j->arc, j->target);
}

// Stopped (`why`): the .part deleted (to the output: the archive left incomplete), what was done
// said.
static bool stopped(shell_t *sh, tarc_t *j, const char *why) {
    summary(sh, j, 0, why);
    if (j->to_out) {
        shell_eprintf(sh, "stopped: %s; the archive is incomplete\n", why);
    } else {
        fs_close(&j->out);
        if (!files_card_changed(j->hold))   // else the name is on another card now (#446)
            files_remove_made(sh, "tar", files_cred(sh), j->part, &j->part_id);
        shell_eprintf(sh, "stopped: %s; %s not made\n", why, j->arg);
    }
    shell_job_failed(sh);
    return job_end(sh, j);
}

// All the paths are in: the archive's end, then the .part into place (to the output: once the
// queue has gone out). True while the queue still waits.
static bool finish(shell_t *sh, tarc_t *j) {
    if (!j->files && !j->dirs) {
        if (!j->to_out) {
            fs_close(&j->out);
            files_remove_made(sh, "tar", files_cred(sh), j->part, &j->part_id);
        }
        shell_eprintf(sh, "tar: nothing to archive; %s not made\n", j->arg);
        shell_job_failed(sh);
        return job_end(sh, j);
    }
    if (!j->end_made) {
        j->end_made = true;
        uint64_t end = tarw_end(j->written);
        for (; end > TAR_BLOCK; end -= TAR_BLOCK)
            if (!emit(j, zero_block, TAR_BLOCK, false))
                return stopped(sh, j, j->stop);
        if (!emit(j, zero_block, (size_t)end, true))
            return stopped(sh, j, j->stop);
    }
    if (j->to_out) {
        if (j->q_len)
            return true;                    // create_step() sends it, then comes back here
        summary(sh, j, j->out_bytes, NULL);
        return job_end(sh, j);
    }
    fs_err_t err = fs_close(&j->out);
    if (err != FS_OK) {
        files_remove_made(sh, "tar", files_cred(sh), j->part, &j->part_id);
        summary(sh, j, 0, fs_strerror(err));
        shell_eprintf(sh, "tar: %s: %s\n", j->arg, fs_strerror(err));
        shell_job_failed(sh);
        return job_end(sh, j);
    }
    const char *why;
    files_install_t r = files_install_part(sh, "tar", "archive", j->part, &j->part_id, j->arc,
                                           j->force, FS_MODE_FILE, &why);
    if (r != FILES_INSTALLED) {
        if (r == FILES_NOT_INSTALLED)
            files_remove_made(sh, "tar", files_cred(sh), j->part, &j->part_id);
        summary(sh, j, 0, why);
        shell_eprintf(sh, "tar: %s: %s\n", j->arg, why);
        shell_job_failed(sh);
        return job_end(sh, j);
    }
    summary(sh, j, j->out_bytes, NULL);
    return job_end(sh, j);
}

// To the output: send what the queue holds, as far as the next command (or a file) takes it.
// True when it is empty.
static bool send_queue(shell_t *sh, tarc_t *j) {
    while (j->q_len) {
        int space = shell_write_space(sh);
        if (space <= 0) {
            shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
            return false;
        }
        size_t n = (size_t)space < j->q_len ? (size_t)space : j->q_len;
        shell_write(sh, (const char *)j->q, n);
        memmove(j->q, j->q + n, j->q_len - n);
        j->q_len -= n;
    }
    return true;
}

// One piece of work. False when the job is over (and ended).
static bool advance(shell_t *sh, tarc_t *j) {
    bool ok;
    if (j->in_open)
        ok = copy_data(sh, j);
    else if (j->depth)
        ok = walk(sh, j);
    else if (j->next < j->n)
        ok = start_path(sh, j);
    else
        return finish(sh, j);
    return ok || stopped(sh, j, j->stop);
}

// The progress line (#679): "1200 files, 98.0 MB, 118 KB/s: <directory>", the directory of the
// entry being read. No percentage: the walk doesn't know the total.
static void draw(shell_t *sh, tarc_t *j) {
    if (!progline_due(&j->prog, sh))
        return;
    char head[80], size[PROGLINE_FMT];
    char *slash = strrchr(j->rel, '/');
    snprintf(head, sizeof(head), "%u files, %s, %u KB/s%s", j->files, progline_size(size, j->read),
             progline_rate_kbs(j->read, time_us_64() - j->start_us), slash ? ": " : "");
    if (slash)
        *slash = '\0';                      // put back below: j->rel is the entry's name
    progline_draw(&j->prog, sh, head, slash ? j->rel : NULL);
    if (slash)
        *slash = '/';
}

static bool create_step(shell_t *sh, void *arg, bool cancel) {
    tarc_t *j = arg;
    if (cancel)
        return stopped(sh, j, shell_stop_reason(sh));
    // A card pulled and put back since the start: the directories it would open again by path,
    // and the .part, are another card's (#446).
    if (files_card_changed(j->hold))
        return stopped(sh, j, FILES_CARD_CHANGED);
    uint64_t t0 = time_us_64();
    do {                                    // at least one piece of work a step
        if (j->to_out && !send_queue(sh, j))
            return true;                    // wait for the next command to read
        if (!advance(sh, j))
            return false;
    } while (loop_step_more(t0, time_us_64(), STEP_US, 1));
    draw(sh, j);
    shell_job_ready(sh);                    // the step's time is up, work isn't: no sleep (#1079)
    return true;
}

// --- the command -------------------------------------------------------------------------------

// The archive's name and the paths, copied into one block (argv lives only as long as the
// command's line): names[0] the archive, names[1..n] the paths, names[n + 1] NULL.
static char **copy_names(const char *archive, int n, char **paths) {
    size_t bytes = (size_t)(n + 2) * sizeof(char *) + strlen(archive) + 1;
    for (int i = 0; i < n; i++)
        bytes += strlen(paths[i]) + 1;
    char **names = (char **)heap_alloc(HEAP_FILES, bytes);
    if (!names)
        return NULL;
    char *p = (char *)(names + n + 2);
    for (int i = 0; i <= n; i++) {
        const char *s = i ? paths[i - 1] : archive;
        size_t len = strlen(s) + 1;
        memcpy(p, s, len);
        names[i] = p;
        p += len;
    }
    names[n + 1] = NULL;
    return names;
}

void tar_create(shell_t *sh, const char *archive, const char *dir, bool gz, bool force,
                bool verbose, int n, char **paths) {
    bool to_out = archive == NULL;          // binary-pipes.md, phase 4
    if (to_out && !shell_output_piped(sh)) {    // §4, decision 5
        shell_eprintf(sh, "tar: an archive is not written to the terminal; use > <file>, "
                          "| <command> or f <archive>\n");
        shell_job_failed(sh);
        return;
    }
    if (to_out)
        archive = "-";
    char arc[PATH_LEN] = "", target[PATH_LEN];
    if ((!to_out && !path_resolve(sh->cwd, archive, arc, sizeof(arc))) ||
        !path_resolve(sh->cwd, dir ? dir : ".", target, sizeof(target))) {
        shell_eprintf(sh, "tar: path too long\n");
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;
    const fs_cred_t *who = files_cred(sh);
    entry_t e = { 0 };
    if (strcmp(target, "/") && (stat_entry(who, target, &e) != FS_OK || !e.dir)) {
        shell_eprintf(sh, "tar: %s: no such directory\n", dir ? dir : target);
        shell_job_failed(sh);
        return;
    }
    char part[PATH_LEN + sizeof(PART)] = "";
    if (!to_out && !part_name(part, sizeof(part), arc)) {    // no addressable temporary (#882)
        shell_eprintf(sh, "tar: path too long\n");
        shell_job_failed(sh);
        return;
    }
    if (to_out) {
        // no archive on the card: nothing to check, replace or protect
    } else if (!strcmp(arc, "/")) {
        shell_eprintf(sh, "tar: %s: is a directory\n", archive);
        shell_job_failed(sh);
        return;
    } else {
        files_note_change(sh, arc);
        files_note_change(sh, part);
    }
    bool has_old = !to_out && stat_entry(who, arc, &e) == FS_OK;     // checked again at the end (install)
    if (has_old) {
        if (e.dir) {
            shell_eprintf(sh, "tar: %s: is a directory\n", archive);
            shell_job_failed(sh);
            return;
        }
        if (!force) {
            shell_eprintf(sh, "tar: %s: already exists (-f replaces it)\n", archive);
            shell_job_failed(sh);
            return;
        }
    }
    // The job's SRAM part only: none of it when the pool will hold it (FS_HEAP_FILES,
    // heap_bulk_sram()). Deflate's tables stay in SRAM (gzw.c).
    size_t need = heap_bulk_sram(sizeof(tarc_t)) + (gz ? gzw_heap() : 0) + (to_out ? QUEUE : 0);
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
    tarc_t *j = heap_zalloc_in(HEAP_FILES, FS_HEAP_FILES, sizeof(*j));
    char **names = j ? copy_names(archive, n, paths) : NULL;
    if (!names || (gz && !gzw_init(&j->gzw, GZW_LEVEL))) {
        if (j && gz)
            gzw_end(&j->gzw);
        heap_release(HEAP_FILES, (void *)names);
        heap_release(HEAP_FILES, j);
        bigjob_end(shell_job_owner(sh));
        shell_eprintf(sh, "tar: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    j->big = shell_job_owner(sh);
    fs_err_t err = FS_OK;
    if (to_out && !(j->q = heap_alloc(HEAP_FILES, QUEUE)))
        err = FS_NOMEM;
    else if (!to_out)
        err = files_open_new(&j->out, who, part, &j->part_id);  // never someone's .part (#556)
    if (err != FS_OK) {
        if (err == FS_EXIST)
            files_part_exists(sh, "tar", path_basename(part));
        else
            shell_eprintf(sh, "tar: %s: %s\n", path_basename(part), fs_strerror(err));
        shell_job_failed(sh);
        if (gz)
            gzw_end(&j->gzw);
        heap_release(HEAP_FILES, j->q);
        heap_release(HEAP_FILES, (void *)names);
        heap_release(HEAP_FILES, j);
        bigjob_end(shell_job_owner(sh));
        return;
    }
    j->to_out = to_out;
    j->has_old = has_old;
    j->old = e.id;
    j->gz = gz;
    j->force = force;
    j->verbose = verbose;
    j->names = names;
    j->arg = names[0];
    j->paths = names + 1;
    j->n = n;
    strcpy(j->arc, arc);
    strcpy(j->part, part);
    strcpy(j->target, target);
    j->synced_at = j->start_us = time_us_64();
    j->hold = files_hold();
    progline_start(&j->prog, sh, !verbose);
    shell_run_job(sh, create_step, j);
}
