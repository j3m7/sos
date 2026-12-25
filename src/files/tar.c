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
// What an entry becomes on the card (names, what is in the way, dates, modes) is files/extract.h's.
//
// Memory: the job (two file handles, the parser with its name and pax buffers, two 4 KB buffers,
// paths, files/extract.h's directories to date: ~24 KB; in the PSRAM pool on a board with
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
#include "files/bigjob.h"
#include "files/extract.h"
#include "files/files.h"
#include "files/gz.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/tar_parse.h"
#include "fs/fs.h"
#include "shell/progline.h"
#include "time/tzshow.h"

#define STEP_US     20000           // work per job step before letting the main loop run
#define BUF         4096            // the read buffer, and gzip's output buffer
// Heap left free while a job runs: heap_reserve(), 64 KB and 64 KB more for each TLS connection
// still opening, whose handshake tls_admit() promised that room (#914, the user's decision D5).
#define HEAP_KEEP   ((unsigned)heap_reserve())
typedef struct {
    extract_t x;                    // xf: what the entries become (files/extract.h); tf: its counts
                                    // and its line
    bool list;
    bool from_pipe;                 // the archive is what is piped in (shell_read_in())
    bool sniffed;                   // from a pipe: whether it is gzipped is known (first bytes)
    bool waiting;                   // from a pipe: nothing came this time, end the step
    bool gz;                        // the archive is gzipped
    bool eof;                       // the archive has been read to its end
    bool draining;                  // gzipped: past the tar end marker, decoding to the gzip
                                    // trailer, whose CRC and size must check (#557)
    fs_file_t in;                   // the archive (not from a pipe)
    uint64_t arc_read, arc_size;    // archive bytes read, and its size (0 from a pipe)
    const uint8_t *cur;             // tar bytes not yet given to the parser
    size_t cur_len;
    // So that a file's data is written in whole 4 KB pieces from its start (a write that
    // doesn't begin at a block's edge costs the card more): the parser's bytes are in a
    // window (gz_buf gzipped, else in_buf); while a file is open the window is filled before
    // the parser gets it (`gather`), and what it holds of a file when its data begins is
    // moved to its start first (`align`). With no file open the parser gets the bytes as
    // they come (a listing, a slow pipe).
    bool gather;                    // cur is the window's start and more goes behind cur_len
    bool align;                     // an entry was just given to extract.h
    size_t in_pos, in_len;          // gzipped: in_buf[in_pos..in_len) read, not yet decoded
    size_t line_len;                // tf: a line in x.line waiting for room
    gz_t gzs;
    tar_t tar;
    uint8_t in_buf[BUF];
    uint8_t gz_buf[BUF];
    const void *big;                // its bigjob owner (shell_job_owner() at its start)
    bool ending;                    // finish() was called: the directories' dates, the summary
    const char *why;                // and what stopped it, or NULL
    char bad[64];                   // bad_header()'s
} tarjob_t;

// --- listing -----------------------------------------------------------------------------------

// tf: the entry's line into j->x.line: type, size, date (in the saved zone), name, a
// link's target, and why `xf` would skip it.
static void list_entry(tarjob_t *j) {
    const tar_entry_t *e = &j->tar.entry;
    static const char kinds[] = {'-', 'd', 'h', 'l', 'c', 'b', 'p', '?'};
    char date[TZSHOW_LEN];
    if (e->dated)
        tzshow(e->mtime, TZSHOW_DATE_TIME | TZSHOW_PAD, date, sizeof(date));
    else                                    // xf gives it the time of extraction
        snprintf(date, sizeof(date), "%-*s", TZSHOW_DATE_TIME_WIDTH, "(date unreadable)");
    size_t len = (size_t)snprintf(j->x.line, sizeof(j->x.line), "%c %12llu  %s  ", kinds[e->kind],
                                  (unsigned long long)e->size, date);
    if (len >= sizeof(j->x.line))
        len = sizeof(j->x.line) - 1;
    extract_add(&j->x, &len, e->name, true);
    if (e->link[0]) {
        extract_add(&j->x, &len, " -> ", false);
        extract_add(&j->x, &len, e->link, true);
    }
    char kind_buf[24];
    bool stripped;
    const char *why = e->refused;
    if (!why)
        why = tar_kind_skipped(e->kind, e->type, kind_buf, sizeof(kind_buf));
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
static bool flush_line(shell_t *sh, tarjob_t *j) {
    size_t need = j->line_len + 1 < 1024 ? j->line_len + 1 : 1024;   // "\n" becomes "\r\n"
    if (!shell_job_room(sh, (int)need))
        return false;
    shell_write(sh, j->x.line, j->line_len);
    j->line_len = 0;
    return true;
}

// --- extracting --------------------------------------------------------------------------------

// The archive told of an entry: a file or directory goes to files/extract.h, the rest is skipped.
static void start_entry(shell_t *sh, tarjob_t *j) {
    const tar_entry_t *e = &j->tar.entry;
    char kind_buf[24];
    const char *why = e->refused;
    if (!why)
        why = tar_kind_skipped(e->kind, e->type, kind_buf, sizeof(kind_buf));
    if (why) {
        extract_skip(sh, &j->x, e->name, why);
        return;
    }
    j->x.entry = (extract_entry_t){ .name = e->name, .dir = e->kind == TAR_DIR, .dated = e->dated,
                                    .mtime = e->mtime, .mode = e->mode };
    extract_entry(sh, &j->x);
}

// --- the job -----------------------------------------------------------------------------------

static bool job_end(shell_t *sh, tarjob_t *j) {
    if (j->gz)
        gz_end(&j->gzs);
    if (!j->from_pipe)
        fs_close(&j->in);
    bigjob_end(j->big);             // the owner from its start, not now's
    (void)sh;
    files_release(j->x.hold);
    extract_free(&j->x);
    heap_release(HEAP_FILES, j);
    return false;
}

// tf's summary (#679): the counts, then the size, the time and the rate, with the archive's size
// when it was gzipped.
static void list_summary(shell_t *sh, tarjob_t *j) {
    uint64_t us = time_us_64() - j->x.start_us;
    char size[PROGLINE_FMT], from[PROGLINE_FMT + 8], took[PROGLINE_FMT];
    progline_size(size, j->x.bytes);
    progline_time(took, us);
    shell_eprintf(sh, "%u files, %u directories: %s%s in %s (%u KB/s)\n", j->x.files, j->x.dirs,
                  size, extract_from(from, sizeof(from), j->gz ? j->arc_read : 0), took,
                  progline_rate_kbs(j->x.bytes, us));
}

// The end, cleanly or not (`why`): the .part deleted, the directories dated, the summary. True
// while directories are left, one a call (`now`: this call is the last, and finishes
// EXTRACT_STOP_DIRS of them at most).
static bool end_step(shell_t *sh, tarjob_t *j, const char *why, bool now) {
    // What ended it first stays the reason. With none, directories out of reach are the card's
    // change; and a stop while the directories are being dated is one when it leaves some as
    // they were made.
    if (!j->ending)
        j->why = why;
    if (!j->why && !j->list && extract_dates_lost(&j->x))
        j->why = FILES_CARD_CHANGED;
    if (now && !j->why && !j->list && extract_stop_leaves(&j->x))
        j->why = why;
    j->ending = true;
    why = j->why;
    if (j->list) {
        list_summary(sh, j);
    } else {
        if (!extract_end(sh, &j->x, now))
            return true;
        extract_summary(sh, &j->x, j->gz ? j->arc_read : 0, why);
    }
    if (why)
        shell_eprintf(sh, "stopped: %s\n", why);
    if (why || j->x.too_deep)               // a listing or extraction cut short, or not all there
        shell_job_failed(sh);
    return job_end(sh, j);
}

static bool finish(shell_t *sh, tarjob_t *j, const char *why) {
    return end_step(sh, j, why, false);
}

static bool bad_header(shell_t *sh, tarjob_t *j) {
    if (!strcmp(j->tar.error, "bad header") || !strcmp(j->tar.error, "bad pax header"))
        snprintf(j->bad, sizeof(j->bad), "%s at %llu", j->tar.error,
                 (unsigned long long)j->tar.error_at);
    else
        snprintf(j->bad, sizeof(j->bad), "%s", j->tar.error);
    return finish(sh, j, j->bad);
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

// The window: where the parser's bytes are.
static uint8_t *window(tarjob_t *j) {
    return j->gz ? j->gz_buf : j->in_buf;
}

// More tar bytes into the window, behind what it holds: a read, or (gzipped) a decode. Returns
// false when the job is over (and ended), else true.
static bool refill(shell_t *sh, tarjob_t *j) {
    if (!j->cur_len)
        j->cur = window(j);                 // (with bytes in it, it is there: `gather`)
    if (j->gz && (j->in_pos < j->in_len || gz_pending(&j->gzs))) {
        const uint8_t *in = j->in_buf + j->in_pos;
        size_t left = j->in_len - j->in_pos, made;
        bool ok = gz_feed(&j->gzs, &in, &left, j->gz_buf + j->cur_len,
                          sizeof(j->gz_buf) - j->cur_len, &made);
        j->in_pos = j->in_len - left;
        j->cur_len += made;
        // (Not past the file's last bytes: they are written when they are here.)
        j->gather = ok && j->x.out_open && j->cur_len < sizeof(j->gz_buf) &&
                    j->cur_len < j->tar.left;
        if (!ok && !j->cur_len)
            return finish(sh, j, j->gzs.error);
        return true;
    }
    if (j->gather && j->eof) {              // the archive's last bytes: no more will come
        j->gather = false;
        if (j->cur_len)
            return true;
    }
    if (j->eof) {
        if (j->gz && !gz_finish(&j->gzs))
            return finish(sh, j, j->gzs.error);
        if (!j->draining && !tar_finish(&j->tar))
            return bad_header(sh, j);
        return finish(sh, j, NULL);         // one zero block and the end (GNU accepts it)
    }
    // Gzipped: into in_buf, for the decoder. Plain: into the window, behind what it holds.
    uint8_t *to = j->gz ? j->in_buf : j->in_buf + j->cur_len;
    size_t room = j->gz ? sizeof(j->in_buf) : sizeof(j->in_buf) - j->cur_len;
    size_t br;
    if (j->from_pipe) {
        if (!j->sniffed)
            return sniff(sh, j);
        int n = shell_read_in(sh, to, room);
        if (n == 0) {
            j->waiting = true;              // nothing piped in yet: come back next pass
            return true;
        }
        if (n < 0 && n != SHELL_IN_END)     // SHELL_IN_FAILED
            return finish(sh, j, "input failed");
        br = n > 0 ? (size_t)n : 0;
        j->arc_read += br;
    } else {
        fs_err_t err = fs_read(&j->in, to, room, &br);
        if (err != FS_OK)
            return finish(sh, j, fs_strerror(err));
        j->arc_read += br;
    }
    j->eof = br == 0;
    if (j->gz) {
        j->in_pos = 0;
        j->in_len = br;
    } else {                                // a file gives all that was asked for, a pipe may not
        j->cur_len += br;
        j->gather = j->x.out_open && j->cur_len < sizeof(j->in_buf) &&
                    j->cur_len < j->tar.left;
    }
    return true;
}

// One piece of work. Returns false when the job is over (and ended).
static bool advance(shell_t *sh, tarjob_t *j) {
    if (j->ending)
        return finish(sh, j, NULL);
    if (j->x.placing) {
        extract_entry_more(sh, &j->x);
        return true;
    }
    if (j->x.out_open && tar_entry_done(&j->tar)) {     // all its data is written, or it has none
        extract_file_end(sh, &j->x);
        return true;
    }
    if (j->draining)
        j->cur_len = 0;                     // what follows the end marker isn't read as tar
    if (j->align) {
        j->align = false;
        // A file's data begins, and not all of it is here: to the window's start, and more
        // behind. (Not after a decode error: what is here goes to the parser, then the error
        // is said.)
        if (j->x.out_open && j->cur_len < j->tar.entry.size && j->cur != window(j) &&
            !(j->gz && j->gzs.state == GZ_FAILED)) {
            memmove(window(j), j->cur, j->cur_len);
            j->cur = window(j);
            j->gather = true;
        }
    }
    if (!j->cur_len || j->gather) {
        if (j->gz && j->gzs.state == GZ_FAILED && !j->cur_len)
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
        j->align = !j->list;
        return true;
    case TAR_DATA:
        if (j->x.out_open) {
            const char *why = extract_write(&j->x, j->tar.data, j->tar.data_len);
            if (why)
                return finish(sh, j, why);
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

static bool tar_step(shell_t *sh, void *arg, bool cancel) {
    tarjob_t *j = arg;
    if (cancel)
        return end_step(sh, j, shell_stop_reason(sh), true);
    // A card pulled and put back since the start: its paths are another card's (#446). A listing
    // of a pipe never touches the card.
    if (!(j->list && j->from_pipe) && files_card_changed(j->x.hold))
        return end_step(sh, j, FILES_CARD_CHANGED, true);
    uint64_t t0 = time_us_64();
    do {                                    // at least one piece of work a step
        if (j->line_len && !flush_line(sh, j))
            return true;                    // tf: wait for the terminal
        if (!advance(sh, j))
            return false;
        if (j->waiting) {                   // a pipe with nothing in it yet
            j->waiting = false;
            extract_draw(sh, &j->x, j->arc_read, j->arc_size);
            return true;
        }
    } while (loop_step_more(t0, time_us_64(), STEP_US, 1));
    extract_draw(sh, &j->x, j->arc_read, j->arc_size);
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
    j->x.start_us = time_us_64();
    progline_start(&j->x.prog, sh, !j->list && !j->x.verbose);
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
    char arc[EXTRACT_TYPED_LEN] = "", target[EXTRACT_TYPED_LEN];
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
    if (!list && strcmp(target, "/") && (extract_kind_at(who, target, &kind) != FS_OK ||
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
    extract_init(&j->x, "tar", "-f");
    if (from_pipe) {
        j->from_pipe = true;
        j->list = list;
        j->x.force = force;
        j->x.verbose = verbose;
        strcpy(j->x.target, target);
        tar_init(&j->tar);
        j->x.hold = files_hold();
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
    j->x.force = force;
    j->x.verbose = verbose;
    j->arc_read = br;
    j->arc_size = fs_size(&j->in);
    strcpy(j->x.arc, arc);
    strcpy(j->x.target, target);
    tar_init(&j->tar);
    j->x.hold = files_hold();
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
