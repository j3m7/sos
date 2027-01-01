// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// gunzip, zcat and gzip (docs/design/archives.md §5): gzip files on the card, decoded by
// files/unz.h (zlib's inflate; on the Plus 2 W a service on core 1) and made by files/gzw.h (zlib's deflate) as shell jobs.
//
// Each step does a bounded amount of work for STEP_US: a 4 KB read from the card, inflate or
// deflate into a 4 KB buffer, or that buffer's write (gunzip: to <name>.part; gzip: to
// <name>.gz.part; zcat: to the terminal, as fast as shell_write_space() lets it, like cat). A
// small input that inflates to a lot (a "zip bomb") only makes many steps; the card's free space
// is the limit, and a full card stops gunzip (or gzip) with "card full". The output is renamed
// from <name>.part to <name> only when the input ended cleanly; any error, Ctrl-C or the session
// ending deletes the .part. The input is deleted after success unless -k. An existing <name> is
// not replaced without -f, and with -f the output takes its place in one step
// (files_install_part_as()). The output file gets the input's mode under the mask, and for root
// its owner and group. gzip works the same way the other way round: <name> to
// <name>.gz.part, renamed to <name>.gz at the end of the input.
//
// The card through the file layer (src/fs/fs.h), as the shell (files_cred()), its results worded
// by fs_strerror().
//
// Memory: the job (two file handles, three paths, the two buffers: ~9 KB) and zlib's: ~40 KB to
// decode (GZ_HEAP), ~54 KB to encode (GZW_HEAP). The job stays in SRAM even on a board with PSRAM:
// it holds the coder's state, touched for every byte (psram.md §5, §8.1). The decoder's 32 KB
// window goes to the pool on such a board (gz.h), so the check counts only what lands in SRAM
// (unz_heap_apart()); the encoder stays in SRAM (gzw.c).
// Refused when that would leave less than HEAP_KEEP free, so time sync, a TLS handshake and an
// `http` request still fit; and one at a time across the shells (files/bigjob.h).

#include "files/asdir.h"
#include "files/gzip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/gzw.h"
#include "files/partname.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/unz.h"
#include "fs/fs.h"

#define PATH_LEN    256             // a path of up to 255 bytes, and its NUL
#define STEP_US     20000           // work per job step before letting the main loop run
#define GZ_BUF      4096            // input and output buffers
// Heap left free while a job runs: heap_reserve(), 64 KB and 64 KB more for each TLS connection
// still opening, whose handshake tls_admit() promised that room (#914, the user's decision D5).
#define HEAP_KEEP   ((unsigned)heap_reserve())

typedef struct {
    const char *cmd;                // "gunzip", "zcat" or "gzip": messages, and the bigjob slot
    bool to_out;                    // the output is the command's (zcat, -c, a pipe): no file
    bool gzip, keep, force;
    int level;                      // gzip: 1 to 9
    char **names;                   // the file arguments as typed (copies), names[n] NULL
    char dir[SHELL_PATH_MAX];       // the working directory at the start: names are relative to it
    int n, next;                    // how many; the next to start

    bool coder_ready;               // the coder is set up and no file has used it yet
    // The file being decoded (open).
    bool open;
    bool from_pipe;                 // the input is the pipe (shell_read_in()), not a file
    const char *arg;                // as typed, for messages
    files_seen_t in_seen;           // the input file as it was read: only this one is deleted at the end
    fs_id_t part_id;                // the .part made: only this one is installed or deleted
    bool part_left;                 // close_file(): not removed, which is said
    fs_file_t in, out;              // the input (not from a pipe), the output's .part
    char out_path[PATH_LEN], part_path[PATH_LEN], in_path[PATH_LEN];
    union {
        unz_t unz;                  // gunzip, zcat: one for all the files
        gzw_t gzw;                  // gzip
    };
    const char *failed;             // zcat: the decoder's error, said once its output is printed
    bool eof;                       // the input file has been read to its end
    bool ended;                     // gunzip: the input ended cleanly (unz_finish() said so)
    size_t in_pos, in_len;          // in_buf[in_pos..in_len): read, not yet decoded
    // out_buf[out_pos..out_len): decoded or encoded, not yet written. To a file it is gathered
    // until out_buf is full, so that every write but the last is a whole 4 KB and begins at a
    // block's edge (docs/design/ext4.md §19.5); zcat, -c and a pipe get it as it comes.
    size_t out_pos, out_len;
    uint64_t t0, synced_at;
    uint8_t in_buf[GZ_BUF];
    uint8_t out_buf[GZ_BUF];
    files_hold_t hold;              // the files hold (files.h), given back at the end
    const void *big;                // its bigjob owner (shell_job_owner() at its start)
} gzjob_t;

// --- one file ------------------------------------------------------------------------------------

// The input's mode and owner as they are now, from the open file. A frame of its own for the
// fs_stat_t (what_at()).
static __attribute__((noinline)) fs_err_t input_perm(const gzjob_t *j, files_perm_t *perm) {
    fs_stat_t st;
    fs_err_t err = fs_fstat(&j->in, &st);
    if (err == FS_OK)
        *perm = (files_perm_t){ st.mode, st.uid, st.gid, &j->in };
    return err;
}

// The input as it is before its first byte is read, from the open file: what is written later, as to a log, may be missing in the output.
// For a program it is also the look that the file is on the card it began with.
static __attribute__((noinline)) fs_err_t input_seen(gzjob_t *j) {
    fs_stat_t st;
    fs_err_t err = fs_fstat(&j->in, &st);
    if (err == FS_OK)
        j->in_seen = (files_seen_t){ st.id, st.size, st.mtime };
    return err;
}

// Close the output, and be done with the coder. Without `keep_output`, delete the .part (as the shell `sh`).
static fs_err_t close_output(shell_t *sh, gzjob_t *j, bool keep_output) {
    fs_err_t err = FS_OK;
    if (!j->to_out) {
        err = fs_close(&j->out);
        j->part_left = false;
        if ((!keep_output || err != FS_OK) && !files_card_changed(j->hold))  // (else the name
            j->part_left = !files_remove_made(sh, j->cmd, files_cred(sh),    // is on another
                                              j->part_path, &j->part_id);    // card now, #446)
    }
    if (j->gzip)                    // (gunzip's decoder is kept for the next file)
        gzw_end(&j->gzw);
    j->open = false;
    return err;
}

static void close_input(gzjob_t *j) {
    if (!j->from_pipe)
        fs_close(&j->in);
}

static fs_err_t close_file(shell_t *sh, gzjob_t *j, bool keep_output) {
    close_input(j);
    return close_output(sh, j, keep_output);
}

static void file_failed(shell_t *sh, gzjob_t *j, const char *why) {
    close_file(sh, j, false);
    // On the terminal, after output that may not end its line.
    bool nl = j->to_out && !shell_output_piped(sh);
    shell_eprintf(sh, "%s%s: %s: %s\n", nl ? "\n" : "", j->cmd, j->arg, why);
    shell_job_failed(sh);                   // a bad file, in file mode too (#554)
}

// Delete the input, if its name is still the file that was read.
static const char *remove_input(const fs_cred_t *who, const gzjob_t *j) {
    fs_err_t err = files_remove_same(who, j->in_path, &j->in_seen);
    return err == FS_OK ? NULL : err == FS_REVOKED ? "it is another file now, or was written to" : fs_strerror(err);
}

// The input ended cleanly: gunzip and gzip rename the .part into place and delete the input.
static void file_done(shell_t *sh, gzjob_t *j) {
    bool zeros = !j->gzip && j->unz.trailing_zeros;
    uint64_t in_bytes = j->gzip ? j->gzw.in_total : j->unz.in_total;
    uint64_t out_bytes = j->gzip ? j->gzw.out_total : j->unz.out_total;
    files_perm_t perm;
    fs_err_t err = j->to_out ? FS_OK : input_perm(j, &perm);
    if (err != FS_OK) {
        file_failed(sh, j, fs_strerror(err));
        return;
    }
    err = close_output(sh, j, true);
    if (j->to_out || err != FS_OK)
        close_input(j);
    if (j->to_out)
        return;
    if (err != FS_OK) {
        shell_eprintf(sh, "%s: %s: %s\n", j->cmd, j->arg, fs_strerror(err));
        shell_job_failed(sh);
        return;
    }
    const char *why;
    files_install_t r = files_install_part_as(sh, j->cmd, "output", j->part_path, &j->part_id,
                                              j->out_path, j->force, &perm, &why);
    close_input(j);                         // open until its mode and owner were given
    if (r != FILES_INSTALLED) {
        if (r == FILES_NOT_INSTALLED)
            files_remove_made(sh, j->cmd, files_cred(sh), j->part_path, &j->part_id);
        shell_eprintf(sh, "%s: %s: %s\n", j->cmd, j->out_path, why);
        shell_job_failed(sh);
        return;                             // the input is kept
    }
    if (zeros)
        shell_eprintf(sh, "gunzip: %s: ignoring trailing zeros\n", j->arg);
    if (!j->keep && (why = remove_input(files_cred(sh), j)) != NULL)
        shell_eprintf(sh, "%s: %s: not deleted: %s\n", j->cmd, j->arg, why);
    uint64_t us = time_us_64() - j->t0;
    unsigned long long ms = (unsigned long long)(us / 1000);
    if (j->gzip) {                          // speed: of the input, as for gunzip's output
        shell_eprintf(sh, "%s: %llu bytes from %llu (%llu%%) in %llu ms (%llu KB/s)\n",
                     path_basename(j->out_path), (unsigned long long)out_bytes,
                     (unsigned long long)in_bytes,
                     (unsigned long long)(in_bytes ? out_bytes * 100 / in_bytes : 100), ms,
                     (unsigned long long)(us ? in_bytes * 1000000 / 1024 / us : 0));
        return;
    }
    shell_eprintf(sh, "%s: %llu bytes in %llu ms (%llu KB/s)\n", path_basename(j->out_path),
                 (unsigned long long)out_bytes, ms,
                 (unsigned long long)(us ? out_bytes * 1000000 / 1024 / us : 0));
}

// What is at `path`, asked as the shell: FS_OK and *dir, or why not. The root, which FatFs's
// f_stat() refused (it read no entry for it), is not asked about: FS_INVAL, as FatFs's
// FR_INVALID_NAME was, where the layer would say a directory. In a frame of its own, so that the
// fs_stat_t (296 bytes) is on the stack only while the layer is asked.
static __attribute__((noinline)) fs_err_t stat_at(shell_t *sh, const char *path, bool *dir) {
    if (!strcmp(path, "/"))
        return FS_INVAL;
    fs_stat_t st;
    fs_err_t err = fs_stat(files_cred(sh), path, &st);
    *dir = err == FS_OK && st.kind == FS_KIND_DIR;
    return err;
}


// The output's name for gunzip (<x>.gz to <x>) or gzip (<x> to <x>.gz), and its .part. False
// after saying why.
static bool output_names(shell_t *sh, gzjob_t *j) {
    if (j->gzip) {
        bool dir;
        if (stat_at(sh, j->in_path, &dir) == FS_OK && dir) {
            shell_eprintf(sh, "gzip: %s: is a directory\n", j->arg);
            return false;
        }
        if (gzw_has_gz_suffix(j->in_path)) {
            shell_eprintf(sh, "gzip: %s: already has a .gz suffix\n", j->arg);
            return false;
        }
        if (!gzw_output_name(j->in_path, j->out_path, sizeof(j->out_path))) {
            shell_eprintf(sh, "gzip: %s: path too long\n", j->arg);
            return false;
        }
    } else if (!gz_output_name(j->in_path, j->out_path, sizeof(j->out_path))) {
        shell_eprintf(sh, "gunzip: %s: unknown suffix (.gz or .tgz)\n", j->arg);
        return false;
    }
    if (!part_name(j->part_path, sizeof(j->part_path), j->out_path)) {
        shell_eprintf(sh, "%s: %s: path too long\n", j->cmd, j->arg);
        return false;
    }
    return true;
}

// Set up the decoder or encoder: all of zlib's heap, taken at once.
static bool init_coder(shell_t *sh, gzjob_t *j) {
    j->coder_ready = j->gzip ? gzw_init(&j->gzw, j->level) : unz_init_apart(&j->unz, sh, j->cmd);
    return j->coder_ready;
}

// Ready the decoder or encoder for the file just opened (or the pipe): the one start() set up
// for the first file; for a later one gunzip's decoder on core 0 starts again, and gzip's encoder (freed at
// each file's end) or a decoder on core 1 (each is for one file, unz.h) is made new, after the heap check start() made, made
// again (#761).
static bool start_coder(shell_t *sh, gzjob_t *j) {
    if (!j->coder_ready && (j->gzip || !unz_reset(&j->unz))) {
        if (!j->gzip)
            unz_end(&j->unz);
        size_t need = j->gzip ? gzw_heap() : unz_heap_apart();
        bool room = heap_admits(need + HEAP_KEEP);
        size_t free_now = heap_free();
        char why[96];
        snprintf(why, sizeof(why), "not enough memory: needs %u KB and keeps %u KB free; %u KB "
                 "free", (unsigned)(need / 1024), HEAP_KEEP / 1024, (unsigned)(free_now / 1024));
        bool ok = room && init_coder(sh, j);
        if (!ok) {
            j->open = true;
            file_failed(sh, j, !room ? why
                               : j->gzip ? j->gzw.error : j->unz.error);
            return false;
        }
    }
    j->coder_ready = false;
    j->open = true;
    j->failed = NULL;
    j->eof = j->ended = false;
    j->in_pos = j->in_len = j->out_pos = j->out_len = 0;
    j->t0 = j->synced_at = time_us_64();
    return true;
}

// Open the next file and its output. False after saying why (the job goes on to the next).
static bool start_file(shell_t *sh, gzjob_t *j) {
    j->arg = j->names[j->next++];
    if (j->from_pipe)                       // "-": what is piped in, to the output
        return start_coder(sh, j);
    // Against the directory the command started in, not the shell's now: a background job's
    // later files would follow a `cd` typed meanwhile (jobs.md: a line keeps its directory).
    if (!path_resolve(j->dir, j->arg, j->in_path, sizeof(j->in_path))) {
        shell_eprintf(sh, "%s: %s: path too long\n", j->cmd, j->arg);
        return false;
    }
    if (!sdcard_mount(sh))
        return false;
    // (The output's name is made from this one, so this look covers it too.)
    fs_err_t walk = asdir_dots(files_cred(sh), j->dir, j->arg);
    if (walk != FS_OK) {
        shell_eprintf(sh, "%s: %s: %s\n", j->cmd, j->arg, fs_strerror(walk));
        return false;
    }
    if (!j->to_out) {
        if (!output_names(sh, j))
            return false;
        files_note_change(sh, j->out_path);
        files_note_change(sh, j->part_path);
        if (!j->keep)
            files_note_change(sh, j->in_path);
        bool dir;                           // checked again at the end (files_install_part())
        bool exists = stat_at(sh, j->out_path, &dir) == FS_OK;
        if (exists && dir) {
            shell_eprintf(sh, "%s: %s: is a directory\n", j->cmd, path_basename(j->out_path));
            return false;
        }
        if (exists && !j->force) {
            shell_eprintf(sh, "%s: %s: already exists (-f replaces it)\n", j->cmd,
                         path_basename(j->out_path));
            return false;
        }
    }
    const fs_cred_t *who = files_cred(sh);
    fs_err_t err = fs_open(&j->in, who, j->in_path, FS_O_READ);
    if (err == FS_OK && (err = input_seen(j)) != FS_OK)
        fs_close(&j->in);
    if (err != FS_OK) {
        shell_eprintf(sh, "%s: %s: %s\n", j->cmd, j->arg, fs_strerror(err));
        return false;
    }
    // A new .part only: one already there is someone's file (#556).
    if (!j->to_out &&
        (err = files_open_new(&j->out, who, j->part_path, &j->part_id)) != FS_OK) {
        if (err == FS_EXIST)
            files_part_exists(sh, j->cmd, path_basename(j->part_path));
        else
            shell_eprintf(sh, "%s: %s: %s\n", j->cmd, path_basename(j->part_path),
                          fs_strerror(err));
        fs_close(&j->in);
        return false;
    }
    return start_coder(sh, j);
}

// Write what is decoded or encoded. gunzip, gzip: all of it to the .part. zcat, -c and a pipe:
// what the output takes now (the next command's room, or half the terminal's: "\n" becomes
// "\r\n"). False after an error (the file is closed then).
static bool put_out(shell_t *sh, gzjob_t *j) {
    size_t n = j->out_len - j->out_pos;
    if (j->to_out) {
        int space = shell_write_space(sh);
        if (!shell_output_piped(sh))
            space /= 2;
        if (space < 64) {                   // wait for the client to read
            shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
            return true;
        }
        if (n > (size_t)space)
            n = (size_t)space;
        shell_write(sh, (const char *)j->out_buf + j->out_pos, n);
        j->out_pos += n;
        return true;
    }
    size_t bw;
    fs_err_t err = fs_write(&j->out, j->out_buf + j->out_pos, n, &bw);
    if (err == FS_NOSPC) {                  // a short write
        file_failed(sh, j, "card full");
        return false;
    }
    if (err == FS_OK)
        err = files_sync_if_due(&j->out, &j->synced_at);
    if (err != FS_OK) {
        file_failed(sh, j, fs_strerror(err));
        return false;
    }
    j->out_pos += n;
    return true;
}

// Where the coder's next bytes go, and how many fit: behind what out_buf holds for a file, at
// its start once everything in it is written.
static uint8_t *out_room(gzjob_t *j, size_t *room) {
    if (j->out_pos == j->out_len)
        j->out_pos = j->out_len = 0;
    *room = sizeof(j->out_buf) - j->out_len;
    return j->out_buf + j->out_len;
}

// What out_buf holds at a file's end, less than a whole buffer: written before the file is
// done. True when there was something (a piece of work: the file isn't done yet, or has failed).
static bool put_rest(shell_t *sh, gzjob_t *j) {
    if (j->out_pos == j->out_len)
        return false;
    put_out(sh, j);
    return true;
}

// gzip's piece of work once input is read: deflate it (a 4 KB buffer's worth at most), or, at
// the end of the input, the member's end; when that has been written, install the output.
static void encode(shell_t *sh, gzjob_t *j) {
    if (gzw_done(&j->gzw)) {
        if (!put_rest(sh, j))
            file_done(sh, j);
        return;
    }
    const uint8_t *in = j->in_buf + j->in_pos;
    size_t left = j->in_len - j->in_pos, room, made;
    uint8_t *out = out_room(j, &room);
    bool ok = gzw_feed(&j->gzw, &in, &left, j->eof, out, room, &made);
    j->in_pos = j->in_len - left;
    j->out_len += made;
    if (!ok)
        file_failed(sh, j, j->gzw.error);
}

// gunzip's: decode what is read into out_buf. False when the decoder isn't that far yet.
static bool decode(shell_t *sh, gzjob_t *j) {
    const uint8_t *in = j->in_buf + j->in_pos;
    size_t left = j->in_len - j->in_pos, room, made;
    uint8_t *out = out_room(j, &room);
    unz_result_t r = unz_feed(&j->unz, &in, &left, out, room, &made);
    if (r == UNZ_WAIT) {
        shell_job_wait_event(sh, WAKE_CORE1, shell_now_us() + SHELL_WAIT_MAX_US);
        return false;
    }
    j->in_pos = j->in_len - left;
    j->out_len += made;
    if (r == UNZ_FAILED && j->to_out)
        j->failed = j->unz.error;           // after what came before the error
    else if (r == UNZ_FAILED)
        file_failed(sh, j, j->unz.error);
    return true;
}

// One bounded piece of work on the open file: write, read, decode or encode. Returns false when
// it must wait: for the terminal, the pipe or the decoder.
static bool advance(shell_t *sh, gzjob_t *j) {
    if (j->out_pos < j->out_len && (j->to_out || j->out_len == sizeof(j->out_buf))) {
        size_t before = j->out_pos;
        if (!put_out(sh, j))
            return true;                    // failed: the file is closed
        return j->out_pos != before;
    }
    if (j->failed) {
        file_failed(sh, j, j->failed);
        return true;
    }
    // From a pipe, what the decoder still has comes first: the next piece may be long in coming.
    if (j->in_pos == j->in_len && !j->eof && j->from_pipe && !j->gzip && unz_pending(&j->unz))
        return decode(sh, j);
    if (j->in_pos == j->in_len && !j->eof && j->from_pipe) {
        int n = shell_read_in(sh, j->in_buf, sizeof(j->in_buf));
        if (n == 0)
            return false;                   // nothing piped in yet: come back next pass
        if (n < 0 && n != SHELL_IN_END) {   // SHELL_IN_FAILED
            file_failed(sh, j, "input failed");
            return true;
        }
        j->in_pos = 0;
        j->in_len = n > 0 ? (size_t)n : 0;
        j->eof = n == SHELL_IN_END;
        return true;
    }
    if (j->in_pos == j->in_len && !j->eof) {
        size_t br;
        fs_err_t err = fs_read(&j->in, j->in_buf, sizeof(j->in_buf), &br);
        if (err != FS_OK) {
            file_failed(sh, j, fs_strerror(err));
            return true;
        }
        j->in_pos = 0;
        j->in_len = br;
        j->eof = br == 0;
        return true;
    }
    if (j->gzip) {
        encode(sh, j);
        return true;
    }
    if (j->in_pos < j->in_len || unz_pending(&j->unz))
        return decode(sh, j);
    // The input's end is judged before the rest is written: an input cut short says so, and
    // writes nothing more.
    if (!j->ended && !unz_finish(&j->unz)) {
        file_failed(sh, j, j->unz.error);
        return true;
    }
    j->ended = true;
    if (!put_rest(sh, j))
        file_done(sh, j);
    return true;
}

// --- the job -------------------------------------------------------------------------------------

static bool job_end(shell_t *sh, gzjob_t *j) {
    if (j->gzip)                    // a coder no file used (or done twice: harmless)
        gzw_end(&j->gzw);
    else
        unz_end(&j->unz);
    bigjob_end(j->big);             // the owner from its start, not now's
    (void)sh;
    files_release(j->hold);
    heap_release(HEAP_FILES, (void *)j->names);
    heap_release(HEAP_FILES, j);
    return false;
}

static bool gz_step(shell_t *sh, void *arg, bool cancel) {
    gzjob_t *j = arg;
    if (cancel) {
        if (j->open) {
            bool gone = files_card_changed(j->hold);   // then close_file() deletes nothing
            close_file(sh, j, false);
            if (!j->to_out && j->part_left)
                shell_eprintf(sh, "%s: stopped\n", j->cmd);
            else if (!j->to_out)
                shell_eprintf(sh, gone ? "%s: stopped; %s left (" FILES_CARD_CHANGED ")\n"
                                       : "%s: stopped; %s removed\n", j->cmd,
                              path_basename(j->part_path));
        }
        return job_end(sh, j);
    }
    // A card pulled and put back since the start: the .part, the output and the input to delete
    // are names on another card (#446). A pipe in and out never touches the card.
    if (!(j->from_pipe && j->to_out) && files_card_changed(j->hold)) {
        if (j->open)
            close_file(sh, j, false);       // nothing deleted: see close_file()
        shell_eprintf(sh, "%s: stopped: " FILES_CARD_CHANGED "\n", j->cmd);
        shell_job_failed(sh);
        return job_end(sh, j);
    }
    uint64_t t0 = time_us_64();
    do {                                    // at least one piece of work a step
        if (!j->open) {
            if (j->next == j->n)
                return job_end(sh, j);
            // A file that can't start (missing, a .gz with no output name, one not replaced
            // without -f) fails the command, in file mode too (#554); the others go on.
            if (!start_file(sh, j))
                shell_job_failed(sh);
        } else if (!advance(sh, j)) {
            return true;                    // it waits, and has said for what
        }
    } while (loop_step_more(t0, time_us_64(), STEP_US, 1));
    shell_job_ready(sh);                    // the step's time is up, work isn't: no sleep (#1079)
    return true;
}

// Copy the file arguments (argv lives only as long as the command's line).
static char **copy_names(int n, char **argv) {
    size_t bytes = (size_t)(n + 1) * sizeof(char *);
    for (int i = 0; i < n; i++)
        bytes += strlen(argv[i]) + 1;
    char **names = (char **)heap_alloc(HEAP_FILES, bytes);
    if (!names)
        return NULL;
    char *p = (char *)(names + n + 1);
    for (int i = 0; i < n; i++) {
        size_t len = strlen(argv[i]) + 1;
        memcpy(p, argv[i], len);
        names[i] = p;
        p += len;
    }
    names[n] = NULL;
    return names;
}

// Start the job over `n` files (`files`), or over what is piped in (`n` 0). `to_out`: the
// output is the command's (zcat, -c, a pipe), not a file.
static void start(shell_t *sh, const char *cmd, bool keep, bool force, int level, bool to_out,
                  int n, char **files) {
    bool gzip = !strcmp(cmd, "gzip");
    bool from_pipe = n == 0;
    if (gzip && (to_out || from_pipe) && !shell_output_piped(sh)) {   // binary-pipes.md §4
        shell_eprintf(sh, "gzip: compressed data not written to the terminal; use > <file> or "
                          "| <command>\n");
        shell_job_failed(sh);
        return;
    }
    size_t need = sizeof(gzjob_t) + (gzip ? gzw_heap() : unz_heap_apart());
    bool room = heap_admits(need + HEAP_KEEP);
    size_t free_now = heap_free();
    if (!room) {
        shell_eprintf(sh, "%s: not enough memory: needs %u KB and keeps %u KB free; %u KB free\n",
                      cmd, (unsigned)(need / 1024), HEAP_KEEP / 1024, (unsigned)(free_now / 1024));
        shell_job_failed(sh);
        return;
    }
    const char *other = bigjob_try_begin(cmd, shell_job_owner(sh));
    if (other) {
        shell_bigjob_busy(sh, "", other);
        shell_job_failed(sh);
        return;
    }
    static char dash[] = "-";
    char *pipe_name[1] = {dash};
    // SRAM, not FS_HEAP_FILES: the coder's state is touched for every byte; in the pool zcat was
    // 22 % slower on the Plus 2 W (psram.md §5, §8.1)
    gzjob_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
    char **names = j ? copy_names(from_pipe ? 1 : n, from_pipe ? pipe_name : files) : NULL;
    if (j) {
        j->cmd = cmd;
        j->gzip = gzip;
        j->level = level;
    }
    // zlib's heap is taken now, after the check above, not at the first step: a command started
    // after this one in the same line (run_chain() starts them all first) sees it gone (#761).
    if (!names || !init_coder(sh, j)) {
        const char *why = !names ? "out of memory" : gzip ? j->gzw.error : j->unz.error;
        if (names)
            heap_release(HEAP_FILES, (void *)names);
        heap_release(HEAP_FILES, j);
        bigjob_end(shell_job_owner(sh));
        shell_eprintf(sh, "%s: %s\n", cmd, why);
        shell_job_failed(sh);
        return;
    }
    j->big = shell_job_owner(sh);
    j->to_out = to_out || from_pipe;
    j->from_pipe = from_pipe;
    j->keep = keep || j->to_out;            // -c never deletes its input
    j->force = force;
    j->names = names;
    snprintf(j->dir, sizeof(j->dir), "%s", sh->cwd);
    j->n = from_pipe ? 1 : n;
    j->hold = files_hold();
    shell_run_job(sh, gz_step, j);
}

// gunzip [-c] [-k] [-f] <file>... and gzip [-c] [-k] [-f] [-1..-9] <file>...: options first,
// single or together (-kf9); `--` ends them. The last level given counts. After a '|', with no
// file or with '-': what is piped in, to the output (binary-pipes.md, phase 2).
static void run_options(shell_t *sh, const char *cmd, int argc, char **argv) {
    bool gzip = !strcmp(cmd, "gzip");
    bool keep = false, force = false, to_out = false, ok = true;
    int level = GZW_LEVEL;
    int i = 1;
    for (; ok && i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) {
            i++;
            break;
        }
        for (const char *o = argv[i] + 1; ok && *o; o++) {
            if (*o == 'k')
                keep = true;
            else if (*o == 'f')
                force = true;
            else if (*o == 'c')
                to_out = true;
            else if (gzip && *o >= '1' && *o <= '9')
                level = *o - '0';
            else
                ok = false;
        }
    }
    for (int k = i; ok && k < argc; k++)
        ok = argv[k][0] != '\0';
    bool from_pipe = shell_input_piped(sh) && (i == argc || (i == argc - 1 && !strcmp(argv[i], "-")));
    if (!ok || (i == argc && !from_pipe)) {
        shell_eprintf(sh, "usage: %s\n       <command> | %s\n",
                      gzip ? "gzip [-c] [-k] [-f] [-1..-9] <file>..."
                           : "gunzip [-c] [-k] [-f] <file>...", cmd);
        shell_job_misused(sh);
        return;
    }
    start(sh, cmd, keep, force, level, to_out, from_pipe ? 0 : argc - i, argv + i);
}

static void run_gunzip(shell_t *sh, int argc, char **argv) {
    run_options(sh, "gunzip", argc, argv);
}

static void run_gzip(shell_t *sh, int argc, char **argv) {
    run_options(sh, "gzip", argc, argv);
}

static void run_zcat(shell_t *sh, int argc, char **argv) {
    bool from_pipe = shell_input_piped(sh) && (argc == 1 || (argc == 2 && !strcmp(argv[1], "-")));
    if (!from_pipe && (argc != 2 || !argv[1][0])) {
        shell_eprintf(sh, "usage: zcat <file>\n       <command> | zcat\n");
        shell_job_misused(sh);
        return;
    }
    start(sh, "zcat", false, false, 0, true, from_pipe ? 0 : 1, argv + 1);
}

const shell_cmd_t gzip_commands[] = {
    {"gunzip", NULL, run_gunzip, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {"zcat", NULL, run_zcat, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {"gzip", NULL, run_gzip, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {0},
};

void gzip_help(shell_t *sh) {
    shell_printf(sh, "gunzip [-c] [-k] [-f] <file>...  decompress x.gz to x (-k keeps x.gz)\n");
    shell_printf(sh, "zcat <file>       print a gzip file decompressed (Ctrl-C stops); ... | zcat\n");
    shell_printf(sh, "gzip [-c] [-k] [-f] [-1..-9] <file>...  compress x to x.gz (-k keeps x)\n");
}
