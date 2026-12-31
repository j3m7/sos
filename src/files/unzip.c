// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// unzip -l and unzip (docs/design/archives.md §11): a .zip archive on the card, its records read
// by files/zip_parse.h, its data stored or deflated (files/unz.h without gzip's header), as a shell
// job. What an entry becomes on the card is files/extract.h's, as for `tar x`.
//
// The archive is read from its directory, which is at its end, so it must be a file. A run goes
// over the directory twice, 4 KB of it in memory at a time. The first pass only checks: every
// entry whole, inside the archive, none needing Zip64, and together no larger than the archive (a
// zip bomb points many entries at the same data). What it refuses is refused before anything is
// created. The second lists, or extracts entry by entry.
//
// An entry whose data is bad (its CRC-32, its size, what inflate says) is deleted, said and
// skipped, and the run goes on: the other entries don't depend on it. A read or write error, or
// Ctrl-C, stops the run.
//
// Memory: the job (as tar's, with the entry in place of tar's parser) and, to extract, zlib's
// ~40 KB (GZ_HEAP), both checked at the start against HEAP_KEEP; then the hashes of the paths
// created (extract.h). One archive job at a time across the shells (files/bigjob.h).

#include "files/unzip.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/bigjob.h"
#include "files/extract.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/unz.h"
#include "files/zip_parse.h"
#include "fs/fs.h"
#include "shell/progline.h"
#include "time/tzrule.h"
#include "time/tzshow.h"

#define BUF       4096u
#define STEP_US   20000             // work done per step
#define HEAP_KEEP ((unsigned)heap_reserve())

#define DAMAGED_SIZE "damaged: its data and its size disagree"

typedef enum {
    Z_FIND,                         // looking for the end record, from the end back
    Z_CHECK,                        // the first pass over the directory
    Z_ENTRY,                        // the second: the next entry to list or extract
    Z_PLACE,                        // in its directories (extract.h's `placing`)
    Z_FILE,                         // in an entry's data
    Z_FILE_END,                     // all written: the file put in place, or its .part deleted
    Z_END,                          // the directories' dates, then the summary
} zstate_t;

typedef struct {
    extract_t x;                    // what the entries become; -l: its counts and its line
    bool list;
    zstate_t state;
    bool deflated;                  // an entry checked is deflated: the summary says "from"
    fs_file_t in;
    uint64_t size;                  // the archive's
    uint64_t scan;                  // Z_FIND: where the next window ends
    uint64_t base;                  // bytes put before the archive: added to every offset
    uint64_t dir, dir_end;          // the directory, and where it ends, in the file
    uint32_t entries, done;         // entries in it, and read in this pass
    uint64_t at;                    // the next entry, in the file
    uint64_t dir_at;                // what dir_buf holds: dir_n bytes from here
    size_t dir_n;
    uint64_t packed_all, packed;    // all the entries' data in the archive, and what is behind
    uint64_t arc_read;              // of it, read
    uint32_t left;                  // Z_FILE: of the entry's data, not read yet
    uint32_t made, crc;             // and its bytes made so far
    size_t in_pos, in_len;          // and in_buf[in_pos..in_len) read, not yet decoded
    size_t out_len;                 // deflated: out_buf[0..out_len) decoded, not yet written. It
                                    // is gathered until out_buf is full, so that every write
                                    // but a file's last is a whole 4 KB at a block's edge
    size_t line_len;                // -l: a line in x.line waiting for room
    zip_entry_t e;
    unz_t unz;
    bool waiting;                   // the decoder isn't that far yet: end the step
    uint8_t dir_buf[ZIP_WINDOW];
    uint8_t in_buf[BUF];
    uint8_t out_buf[BUF];
    const void *big;                // its bigjob owner (shell_job_owner() at its start)
    const char *why;                // Z_END: what stopped it, or NULL
} zipjob_t;

// --- the end ------------------------------------------------------------------------------------

static bool job_end(zipjob_t *j) {
    unz_end(&j->unz);
    fs_close(&j->in);
    bigjob_end(j->big);
    files_release(j->x.hold);
    extract_free(&j->x);
    heap_release(HEAP_FILES, j);
    return false;
}

// The end, cleanly or not (`why`): the .part deleted, the directories dated, the summary. True
// while directories are left, one a call (`now`: this call is the last, and finishes
// EXTRACT_STOP_DIRS of them at most).
static bool end_step(shell_t *sh, zipjob_t *j, const char *why, bool now) {
    if (j->state == Z_FIND || j->state == Z_CHECK) {    // nothing listed or created yet
        if (why)
            shell_eprintf(sh, "unzip: %s\n", why);
    } else if (j->list) {
        char size[PROGLINE_FMT], from[PROGLINE_FMT + 8];
        shell_eprintf(sh, "%u files, %u directories: %s%s\n", j->x.files, j->x.dirs,
                      progline_size(size, j->x.bytes),
                      extract_from(from, sizeof(from), j->deflated ? j->size : 0));
        if (why)
            shell_eprintf(sh, "stopped: %s\n", why);
    } else {
        // What ended it first stays the reason. With none, directories out of reach are the
        // card's change; and a stop while the directories are being dated is one when it
        // leaves some as they were made.
        if (j->state != Z_END)
            j->why = why;
        if (!j->why && extract_dates_lost(&j->x))
            j->why = FILES_CARD_CHANGED;
        if (now && !j->why && extract_stop_leaves(&j->x))
            j->why = why;
        j->state = Z_END;
        why = j->why;
        if (!extract_end(sh, &j->x, now))
            return true;
        extract_summary(sh, &j->x, j->deflated ? j->arc_read : 0, why);
        if (why)
            shell_eprintf(sh, "stopped: %s\n", why);
    }
    if (why || j->x.failed)
        shell_job_failed(sh);
    return job_end(j);
}

static bool finish(shell_t *sh, zipjob_t *j, const char *why) {
    return end_step(sh, j, why, false);
}

// --- reading the archive ------------------------------------------------------------------------

// n bytes of the archive at `pos`. NULL, or why not.
static const char *read_at(zipjob_t *j, uint64_t pos, void *buf, size_t n) {
    size_t got = 0;
    fs_err_t err = fs_seek(&j->in, pos);
    if (err == FS_OK)
        err = fs_read(&j->in, buf, n, &got);
    if (err != FS_OK)
        return fs_strerror(err);
    return got == n ? NULL : "the archive ends early";
}

// A pass over the directory from its start.
static void rewind_dir(zipjob_t *j) {
    j->at = j->dir;
    j->done = 0;
}

// The end record is at `pos`: where the directory is, and the first pass set up. NULL, or why
// the archive can't be read.
static const char *open_dir(zipjob_t *j, uint64_t pos) {
    uint8_t rec[ZIP_LOCATOR_LEN + ZIP_END_LEN];
    size_t before = pos >= ZIP_LOCATOR_LEN ? ZIP_LOCATOR_LEN : 0;
    const char *why = read_at(j, pos - before, rec, before + ZIP_END_LEN);
    zip_end_t end;
    if (!why)
        why = zip_end(rec + before, before ? rec : NULL, pos, &end);
    if (why)
        return why;
    j->entries = end.entries;
    j->dir = end.dir_pos;
    // The directory right before the end record goes before the place the record names: with an
    // older archive in front, that place can hold the older one's directory. As other unzips.
    if (end.entries && end.dir_near != end.dir_pos) {
        uint8_t sig[4];
        why = read_at(j, end.dir_near, sig, sizeof(sig));
        if (why)
            return why;
        if (zip_is_central(sig)) {
            j->dir = end.dir_near;
            j->base = end.dir_near - end.dir_pos;
        }
    }
    j->dir_end = j->dir + end.dir_size;
    j->state = Z_CHECK;
    rewind_dir(j);
    return NULL;
}

// One window further back in the search for the end record.
static const char *find_end(zipjob_t *j) {
    uint64_t start = j->scan > BUF ? j->scan - BUF : 0;
    size_t n = (size_t)(j->scan - start);
    const char *why = read_at(j, start, j->in_buf, n);
    if (why)
        return why;
    size_t i = zip_find_end(j->in_buf, n, start, j->size);
    if (i != SIZE_MAX)
        return open_dir(j, start + i);
    if (!start || j->size - start >= ZIP_END_MOST)
        return "not a zip archive, or its end is missing";
    j->scan = start + ZIP_END_LEN - 1;
    return NULL;
}

// The next directory entry into j->e. NULL, or why not.
static const char *next_entry(zipjob_t *j) {
    uint64_t left = j->dir_end - j->at;
    zip_result_t r = ZIP_MORE;
    if (j->dir_n && j->at >= j->dir_at && j->at <= j->dir_at + j->dir_n) {
        size_t skip = (size_t)(j->at - j->dir_at);
        r = zip_entry(j->dir_buf + skip, j->dir_n - skip, left, &j->e);
    }
    if (r == ZIP_MORE) {
        j->dir_at = j->at;
        j->dir_n = left < sizeof(j->dir_buf) ? (size_t)left : sizeof(j->dir_buf);
        const char *why = read_at(j, j->at, j->dir_buf, j->dir_n);
        if (why) {
            j->dir_n = 0;
            return why;
        }
        r = zip_entry(j->dir_buf, j->dir_n, left, &j->e);
    }
    if (r != ZIP_OK)
        return "damaged: its directory can't be read";
    j->at += j->e.len;
    j->done++;
    return NULL;
}

// The first pass: one entry checked. NULL, or why the archive is refused.
static const char *check_entry(zipjob_t *j) {
    const zip_entry_t *e = &j->e;
    if (j->done == j->entries) {
        uint8_t sig[4];
        if (j->dir_end - j->at >= sizeof(sig)) {
            const char *why = read_at(j, j->at, sig, sizeof(sig));
            if (why)
                return why;
            if (zip_is_central(sig))
                return "damaged: its directory has more entries than it says";
        }
        rewind_dir(j);
        j->state = Z_ENTRY;
        return NULL;
    }
    const char *why = next_entry(j);
    if (why)
        return why;
    if (e->zip64)
        return ZIP_NO_ZIP64;
    uint64_t need = ZIP_LOCAL_LEN + (uint64_t)e->packed;
    if (j->base + e->offset + need > j->dir)
        return "damaged: an entry lies outside the archive";
    // `packed_all` with a header each: past the room before the directory, some share their data.
    j->packed_all += e->packed;
    if (j->packed_all + (uint64_t)j->done * ZIP_LOCAL_LEN > j->dir)
        return "damaged: its entries overlap";
    if (e->kind == TAR_FILE && e->method == ZIP_DEFLATED)
        j->deflated = true;
    return NULL;
}

// --- listing ------------------------------------------------------------------------------------

// The entry's date as UTC: a DOS date is read in the board's zone.
static int64_t entry_time(const zip_entry_t *e) {
    return e->local ? tzrule_from_local(tzshow_rule(), e->mtime) : e->mtime;
}

// Why the entry isn't one `unzip` extracts, or NULL.
static const char *entry_refused(const zip_entry_t *e) {
    if (e->refused)
        return e->refused;
    if (e->kind == TAR_OTHER)
        return "socket skipped";
    return tar_kind_skipped(e->kind, 0, NULL, 0);
}

// -l: the entry's line into x.line, as `tar tf`'s: type, size, date, name, and why it would be
// skipped.
static void list_entry(zipjob_t *j) {
    const zip_entry_t *e = &j->e;
    static const char kinds[] = {'-', 'd', 'h', 'l', 'c', 'b', 'p', '?'};
    char date[TZSHOW_LEN];
    if (e->dated)
        tzshow(entry_time(e), TZSHOW_DATE_TIME | TZSHOW_PAD, date, sizeof(date));
    else                                    // extracted, it gets the time of extraction
        snprintf(date, sizeof(date), "%-*s", TZSHOW_DATE_TIME_WIDTH, "(date unreadable)");
    int n = snprintf(j->x.line, sizeof(j->x.line), "%c %12lu  %s  ", kinds[e->kind],
                     (unsigned long)e->size, date);
    size_t len = n > 0 ? (size_t)n : 0;
    extract_add(&j->x, &len, e->name, true);
    bool stripped;
    const char *why = entry_refused(e);
    if (!why)
        why = tar_name_clean(e->name, j->x.rel, sizeof(j->x.rel), &stripped);
    if (!why && !j->x.rel[0] && e->kind != TAR_DIR)
        why = "empty name";
    if (!why)                               // under any target
        why = extract_too_deep(j->x.rel, e->kind == TAR_DIR);
    if (why) {
        extract_add(&j->x, &len, "  (", false);
        extract_add(&j->x, &len, why, false);
        extract_add(&j->x, &len, ")", false);
    }
    extract_add(&j->x, &len, "\n", false);
    j->line_len = len;
    if (e->kind == TAR_FILE)
        j->x.files++;
    else if (e->kind == TAR_DIR)
        j->x.dirs++;
    j->x.bytes += e->size;
}

// Print the waiting line when the channel has room for it. False while it waits.
static bool flush_line(shell_t *sh, zipjob_t *j) {
    size_t need = j->line_len + 1 < 1024 ? j->line_len + 1 : 1024;   // "\n" becomes "\r\n"
    if (!shell_job_room(sh, (int)need))
        return false;
    shell_write(sh, j->x.line, j->line_len);
    j->line_len = 0;
    return true;
}

// --- extracting ---------------------------------------------------------------------------------

// The current file's data is bad: its .part deleted, the run goes on.
static void drop(shell_t *sh, zipjob_t *j, const char *why) {
    extract_file_drop(sh, &j->x, why);
    j->packed += j->left;                   // what isn't read is behind, for the progress line
    j->left = 0;
    j->state = Z_ENTRY;
}

// The entry j->e as extract.h left it: still being placed, its file open and its data to be found
// (then Z_FILE), its directory made, or skipped. NULL, or why the run must stop.
static const char *placed(shell_t *sh, zipjob_t *j) {
    const zip_entry_t *e = &j->e;
    j->state = j->x.placing ? Z_PLACE : Z_ENTRY;
    if (j->x.placing)
        return NULL;
    if (!j->x.out_open) {
        j->packed += e->packed;
        return NULL;
    }
    j->state = Z_FILE;
    j->left = e->packed;
    j->made = 0;
    j->crc = (uint32_t)crc32(0, NULL, 0);
    j->in_pos = j->in_len = j->out_len = 0;
    uint8_t local[ZIP_LOCAL_LEN];
    uint64_t at = j->base + e->offset;
    const char *why = read_at(j, at, local, sizeof(local));
    if (why)
        return why;
    uint32_t skip = zip_local(local);
    if (!skip || at + skip + e->packed > j->dir) {
        drop(sh, j, "damaged: its data isn't where it should be");
        return NULL;
    }
    if (e->method == ZIP_STORED && e->packed != e->size) {
        drop(sh, j, DAMAGED_SIZE);
        return NULL;
    }
    if (e->method == ZIP_DEFLATED && !unz_reset(&j->unz)) {     // it is gone: a new one
        unz_end(&j->unz);
        if (!heap_admits(unz_heap_sram() + HEAP_KEEP) || !unz_init_raw(&j->unz)) {
            drop(sh, j, "not enough memory");
            return NULL;
        }
    }
    fs_err_t err = fs_seek(&j->in, at + skip);  // the data is read from here in one go
    return err == FS_OK ? NULL : fs_strerror(err);
}

// The entry j->e, given to extract.h. NULL, or why the run must stop.
static const char *start_entry(shell_t *sh, zipjob_t *j) {
    const zip_entry_t *e = &j->e;
    const char *why = entry_refused(e);
    if (why) {
        // A link, device, FIFO or socket is not a file this could have made (as `tar x`).
        if (e->refused)
            extract_skip(sh, &j->x, e->name, why);
        else
            extract_pass(sh, &j->x, e->name, why);
        j->packed += e->packed;
        return NULL;
    }
    j->x.entry = (extract_entry_t){ .name = e->name, .dir = e->kind == TAR_DIR, .dated = e->dated,
                                    .mtime = entry_time(e), .mode = e->mode };
    extract_entry(sh, &j->x);
    return placed(sh, j);
}

// All of the file's data is read or decoded: NULL if its size and CRC-32 are the directory's,
// or what is wrong with it.
static const char *file_wrong(const zipjob_t *j) {
    // (Deflated: the decoder may have taken bytes that lie behind the data's end.)
    if (j->made != j->e.size || j->left || j->in_pos < j->in_len ||
        (j->e.method == ZIP_DEFLATED && j->unz.used != j->e.packed))
        return DAMAGED_SIZE;
    return j->crc == j->e.crc ? NULL : "CRC error: the data is corrupt";
}

// All of the file's data is out: in place if its size and CRC-32 are the directory's.
static void end_file(shell_t *sh, zipjob_t *j) {
    const char *wrong = file_wrong(j);
    if (wrong) {
        drop(sh, j, wrong);
    } else {
        extract_file_end(sh, &j->x);
        j->state = Z_FILE_END;
    }
}

// A piece of the file's data: read, or decoded and written. NULL, or why the run must stop.
static const char *file_data(shell_t *sh, zipjob_t *j) {
    bool stored = j->e.method == ZIP_STORED;
    if (stored ? !j->left && j->in_pos == j->in_len : j->unz.ended) {
        if (j->out_len && !file_wrong(j)) {     // what is left of a good file, less than 4 KB
            size_t n = j->out_len;
            j->out_len = 0;
            return extract_write(&j->x, j->out_buf, n);
        }
        end_file(sh, j);
        return NULL;
    }
    if (j->in_pos == j->in_len && !(!stored && unz_pending(&j->unz))) {
        if (!j->left) {
            drop(sh, j, "damaged: its data ends early");
            return NULL;
        }
        size_t n = j->left < sizeof(j->in_buf) ? j->left : sizeof(j->in_buf), got;
        fs_err_t err = fs_read(&j->in, j->in_buf, n, &got);
        if (err != FS_OK)
            return fs_strerror(err);
        if (got != n)
            return "the archive ends early";
        j->left -= (uint32_t)n;
        j->packed += n;
        j->arc_read += n;
        j->in_pos = 0;
        j->in_len = n;
        return NULL;
    }
    const uint8_t *data = j->in_buf + j->in_pos;
    size_t n = j->in_len - j->in_pos;
    if (stored) {
        j->in_pos = j->in_len;
    } else {                                // behind what out_buf holds; it is never full here
        size_t in_left = n;
        unz_result_t r = unz_feed(&j->unz, &data, &in_left, j->out_buf + j->out_len,
                                  sizeof(j->out_buf) - j->out_len, &n);
        if (r == UNZ_WAIT) {
            j->waiting = true;
            return NULL;
        }
        j->in_pos = j->in_len - in_left;
        data = j->out_buf + j->out_len;
        if (r == UNZ_FAILED) {
            drop(sh, j, j->unz.error);
            return NULL;
        }
    }
    if (n > j->e.size - j->made) {          // never more than the directory says
        drop(sh, j, DAMAGED_SIZE);
        return NULL;
    }
    j->made += (uint32_t)n;
    j->crc = (uint32_t)crc32(j->crc, data, (uInt)n);
    if (stored)                             // read in whole pieces from the data's start
        return n ? extract_write(&j->x, data, n) : NULL;
    j->out_len += n;
    if (j->out_len < sizeof(j->out_buf))
        return NULL;
    j->out_len = 0;
    return extract_write(&j->x, j->out_buf, sizeof(j->out_buf));
}

// --- the job ------------------------------------------------------------------------------------

// One piece of work. False when the job is over (and ended).
static bool advance(shell_t *sh, zipjob_t *j) {
    const char *why = NULL;
    switch (j->state) {
    case Z_FIND:
        why = find_end(j);
        break;
    case Z_CHECK:
        why = check_entry(j);
        break;
    case Z_ENTRY:
        if (j->done == j->entries)
            return finish(sh, j, NULL);
        why = next_entry(j);
        if (!why && j->list)
            list_entry(j);
        else if (!why)
            why = start_entry(sh, j);
        break;
    case Z_PLACE:
        extract_entry_more(sh, &j->x);
        why = placed(sh, j);
        break;
    case Z_FILE:
        why = file_data(sh, j);
        break;
    case Z_FILE_END:
        extract_entry_more(sh, &j->x);
        if (!j->x.placing)
            j->state = Z_ENTRY;
        break;
    case Z_END:
        return finish(sh, j, NULL);
    }
    return why ? finish(sh, j, why) : true;
}

static bool unzip_step(shell_t *sh, void *arg, bool cancel) {
    zipjob_t *j = arg;
    if (cancel)
        return end_step(sh, j, shell_stop_reason(sh), true);
    if (files_card_changed(j->x.hold))      // its paths are another card's (#446)
        return end_step(sh, j, FILES_CARD_CHANGED, true);
    uint64_t t0 = time_us_64();
    do {                                    // at least one piece of work a step
        if (j->line_len && !flush_line(sh, j))
            return true;                    // -l: wait for the terminal
        if (!advance(sh, j))
            return false;
        if (j->waiting) {
            j->waiting = false;
            extract_draw(sh, &j->x, j->packed, j->packed_all);
            shell_job_wait_event(sh, WAKE_CORE1, shell_now_us() + SHELL_WAIT_MAX_US);
            return true;
        }
    } while (loop_step_more(t0, time_us_64(), STEP_US, 1));
    extract_draw(sh, &j->x, j->packed, j->packed_all);
    shell_job_ready(sh);                    // the step's time is up, work isn't: no sleep (#1079)
    return true;
}

// --- the command --------------------------------------------------------------------------------

static void usage(shell_t *sh) {
    shell_job_misused(sh);
    shell_eprintf(sh, "usage: unzip -l <archive>\n");
    shell_eprintf(sh, "       unzip [-o] <archive> [-d <dir>]\n");
}

static void failed(shell_t *sh, const char *name, const char *why) {
    shell_eprintf(sh, "unzip: %s: %s\n", name, why);
    shell_job_failed(sh);
}

static void run_unzip(shell_t *sh, int argc, char **argv) {
    bool list = false, force = false;
    const char *name = NULL, *dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-l")) {
            list = true;
        } else if (!strcmp(argv[i], "-o")) {
            force = true;
        } else if (!strcmp(argv[i], "-f")) {
            shell_eprintf(sh, "unzip: use -o to overwrite\n");     // "freshen" elsewhere
            shell_job_failed(sh);
            return;
        } else if (!strcmp(argv[i], "-d") && i + 1 < argc && argv[i + 1][0] && !dir) {
            dir = argv[++i];
        } else if (argv[i][0] && argv[i][0] != '-' && !name) {
            name = argv[i];
        } else {
            usage(sh);
            return;
        }
    }
    if (!name || (list && (force || dir))) {
        usage(sh);
        return;
    }
    char arc[EXTRACT_TYPED_LEN], target[EXTRACT_TYPED_LEN];
    if (!path_resolve(sh->cwd, name, arc, sizeof(arc)) ||
        !path_resolve(sh->cwd, dir ? dir : ".", target, sizeof(target))) {
        shell_eprintf(sh, "unzip: path too long\n");
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))
        return;
    const fs_cred_t *who = files_cred(sh);
    uint8_t kind;
    if (!list && strcmp(target, "/") &&
        (extract_kind_at(who, target, &kind) != FS_OK || kind != FS_KIND_DIR)) {
        failed(sh, dir ? dir : target, "no such directory");
        return;
    }
    // SRAM's part only, as tar (heap_bulk_sram()).
    size_t need = heap_bulk_sram(sizeof(zipjob_t)) + (list ? 0 : unz_heap_sram());
    bool room = heap_admits(need + HEAP_KEEP);
    size_t free_now = heap_free();
    if (!room) {
        shell_eprintf(sh, "unzip: not enough memory: needs %u KB and keeps %u KB free; "
                          "%u KB free\n",
                      (unsigned)(need / 1024), HEAP_KEEP / 1024, (unsigned)(free_now / 1024));
        shell_job_failed(sh);
        return;
    }
    const char *other = bigjob_try_begin("unzip", shell_job_owner(sh));
    if (other) {
        shell_bigjob_busy(sh, "", other);
        shell_job_failed(sh);
        return;
    }
    // Holds file handles and their buffers: FS_HEAP_FILES (fs/fs.h; psram.md §7 phase 4)
    zipjob_t *j = heap_zalloc_in(HEAP_FILES, FS_HEAP_FILES, sizeof(*j));
    if (!j || (!list && !unz_init_raw(&j->unz))) {
        if (j)
            unz_end(&j->unz);
        heap_release(HEAP_FILES, j);
        bigjob_end(shell_job_owner(sh));
        shell_eprintf(sh, "unzip: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    fs_err_t err = fs_open(&j->in, who, arc, FS_O_READ);
    if (err != FS_OK) {
        failed(sh, name, fs_strerror(err));
        unz_end(&j->unz);
        heap_release(HEAP_FILES, j);
        bigjob_end(shell_job_owner(sh));
        return;
    }
    j->big = shell_job_owner(sh);
    j->list = list;
    j->size = j->scan = fs_size(&j->in);
    j->x.force = force;
    strcpy(j->x.arc, arc);
    strcpy(j->x.target, target);
    j->x.hold = files_hold();
    j->x.start_us = time_us_64();
    extract_init(&j->x, "unzip", "-o");
    progline_start(&j->x.prog, sh, !list);
    shell_run_job(sh, unzip_step, j);
}

const shell_cmd_t unzip_commands[] = {
    {"unzip", NULL, run_unzip, NULL, SHELL_PATH | SHELL_GLOB},
    {0},
};

void unzip_help(shell_t *sh) {
    shell_printf(sh, "unzip -l <archive>  list a .zip archive\n");
    shell_printf(sh, "unzip [-o] <archive> [-d <dir>]  extract it (-o replaces existing files)\n");
}
