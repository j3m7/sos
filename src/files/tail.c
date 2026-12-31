// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See tail.h. The card is read through the file layer as the shell (files_cred()); results are
// worded by fs_strerror().

#include "files/asdir.h"
#include "files/tail.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/heaptag.h"
#include "core/utf8cut.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "shell/fileform.h"
#include "shell/options.h"

#define PATH_LEN     256
#define LINES_MAX    999999ul       // as `| tail <n>`
#define TAIL_MSG_ROOM (2 * PATH_LEN)  // "tail: <name>: <why>" or a header, with "\r\n"s

typedef struct {
    char path[PATH_LEN];        // the file being read, resolved
    const char *name;           // ... as typed, for messages: names[next]
    char **names;               // the files as typed, copied (files_copy_names())
    int next, n;                // names[next] is being read, of n
    options_part_t part;        // what is shown of each
    unsigned long skip;         // +n: lines (or bytes) still to leave out
    uint64_t end;               // -c and +n: the file is read from pos to here, a piece a step
    bool failed;                // a file couldn't be read: the job ends as failed
    bool cut;                   // ... though it is there and may be read: its lines are missing
    bool shown;                 // a file has been shown: a blank line before the next header
    bool follow;
    files_card_t card;          // the card mounted at the start: another one ends -f
    uint64_t pos;               // what has been read of the file
    uint64_t next_us;           // -f: the next poll
    size_t len, off;            // buf[off, len): read, not yet written
    char buf[TAIL_CHUNK];
} tail_job_t;

// The start of the last `want` lines of buf[0, len): a last line without "\n" counts.
static size_t last_lines(const char *buf, size_t len, unsigned long want) {
    size_t i = len;
    if (!want)
        return len;
    if (i && buf[i - 1] == '\n')
        i--;
    unsigned long lines = 0;
    while (i > 0) {
        if (buf[i - 1] == '\n' && ++lines == want)
            break;
        i--;
    }
    return i;
}

// What `path` is: FS_OK with whether it is a directory and its size, or why not. Not inlined:
// the fs_stat_t (296 bytes) is this frame's alone, not under the read that follows.
static __attribute__((noinline)) fs_err_t stat_at(const fs_cred_t *who, const char *path,
                                                  bool *dir, uint64_t *size) {
    fs_stat_t st;
    fs_err_t err = fs_stat(who, path, &st);
    if (err != FS_OK)
        return err;
    // A directory named by itself, which after path_resolve() is the root alone: FS_INVAL
    // ("invalid name", not "is a directory"), as FatFs's f_stat() said, which read no entry for
    // it; the layer gives an unnamed directory.
    if (st.kind == FS_KIND_DIR && !st.name[0])
        return FS_INVAL;
    *dir = st.kind == FS_KIND_DIR;
    *size = st.size;
    return FS_OK;
}

// Read buf from the file at `pos`, up to `max` bytes, as `who`; the file is closed again before
// returning. The handle is on this frame: it is never held between steps.
static fs_err_t read_at(const fs_cred_t *who, tail_job_t *j, uint64_t pos, size_t max,
                        size_t *got) {
    fs_file_t f;
    *got = 0;
    fs_err_t err = fs_open(&f, who, j->path, FS_O_READ);
    if (err != FS_OK)
        return err;
    err = fs_seek(&f, pos);
    if (err == FS_OK)
        err = fs_read(&f, j->buf, max, got);
    fs_err_t cr = fs_close(&f);
    return err != FS_OK ? err : cr;
}

static bool tail_end(tail_job_t *j, bool ok, shell_t *sh) {
    if (!ok || j->cut)
        shell_job_failed(sh);
    else if (j->failed)                     // a file that isn't there: the others are shown
        shell_job_failed_whole(sh);
    heap_release(HEAP_FILES, (void *)j->names);
    heap_release(HEAP_FILES, j);
    return false;
}

// Read names[next]'s last `want` lines into buf (after a `==> <file> <==` header when there
// are several files, GNU tail's), or say why not; either way go past it. One name a call, so a
// run of names that can't be read takes a step each, with room checked for each message.
typedef enum { LOAD_NONE, LOAD_SKIPPED, LOAD_READ } load_t;
static load_t load_next(shell_t *sh, tail_job_t *j) {
    if (j->next >= j->n)
        return LOAD_NONE;
    j->name = j->names[j->next++];
    if (!path_resolve(sh->cwd, j->name, j->path, PATH_LEN)) {
        files_say(sh, true, "tail: ", j->name, ": path too long", NULL);
        j->failed = true;
        return LOAD_SKIPPED;
    }
    const fs_cred_t *who = files_cred(sh);
    bool dir = false;
    uint64_t size = 0;
    fs_err_t err = asdir_dots(who, sh->cwd, j->name);
    if (err == FS_OK)
        err = stat_at(who, j->path, &dir, &size);
    if (err == FS_OK && dir)
        err = FS_ISDIR;
    else if (err == FS_OK && path_names_dir(j->name))
        err = FS_NOTDIR;
    size_t got = 0;
    uint64_t from = 0;
    const bool streamed = j->part.bytes || j->part.from;
    if (err == FS_OK && streamed) {
        const unsigned long n = j->part.n;
        j->skip = j->part.from && n && !j->part.bytes ? n - 1 : 0;
        from = !j->part.bytes ? 0 : !j->part.from ? (size > n ? size - n : 0) : n ? n - 1 : 0;
        if (from > size) {                          // not there yet: -f may bring it
            j->skip = (unsigned long)(from - size);
            from = size;
        }
        err = read_at(who, j, 0, 0, &got);          // whether it can be read at all
    } else if (err == FS_OK) {
        from = size > TAIL_FILE_READ ? size - TAIL_FILE_READ : 0;
        err = read_at(who, j, from, TAIL_FILE_READ, &got);
    }
    if (err != FS_OK) {
        files_say(sh, true, "tail: ", j->name, ": ", fs_strerror(err), NULL);
        j->failed = true;
        j->cut |= err != FS_NOENT && err != FS_NOPATH && err != FS_ISDIR && err != FS_NOTDIR && err != FS_ACCES;
        return LOAD_SKIPPED;
    }
    if (j->n > 1)
        files_say(sh, false, j->shown ? "\n" : "", "==> ", j->name, " <==", NULL);
    j->shown = true;
    if (streamed) {
        j->off = j->len = 0;
        j->pos = from;
        j->end = size;
        return LOAD_READ;
    }
    // From the middle of the file: the first line read is part of one, not a line of its own.
    size_t start = 0;
    if (from > 0) {
        const char *nl = memchr(j->buf, '\n', got);
        if (nl && (size_t)(nl - j->buf) + 1 < got)
            start = (size_t)(nl - j->buf) + 1;
        else {                              // a line longer than the read: from a character's
            while (start < got && utf8_continuation(j->buf[start]))    // start (#886)
                start++;
        }
    }
    j->off = start + last_lines(j->buf + start, got - start, j->part.n);
    j->len = got;
    j->pos = from + got;
    return LOAD_READ;
}

// Write what is waiting, as much as the terminal takes. True when all of it went.
static bool drain(shell_t *sh, tail_job_t *j) {
    while (j->off < j->len) {
        int space = shell_write_space(sh) / 2;      // room for "\n" -> "\r\n"
        if (space < 64) {
            shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
            return false;
        }
        size_t n = j->len - j->off < (size_t)space ? j->len - j->off : (size_t)space;
        shell_write(sh, j->buf + j->off, n);
        j->off += n;
    }
    j->off = j->len = 0;
    return true;
}

// -c and +n: the next piece up to `end`. False when it can't be read (said).
static bool stream(shell_t *sh, tail_job_t *j) {
    uint64_t more = j->end - j->pos;
    size_t got = 0;
    fs_err_t err = files_card_changed(j->card) ? FS_STALE
                   : read_at(files_cred(sh), j, j->pos, more < TAIL_CHUNK ? (size_t)more : TAIL_CHUNK, &got);
    if (err != FS_OK) {
        files_say(sh, true, "tail: ", j->name, ": ", err == FS_STALE ? FILES_CARD_CHANGED : fs_strerror(err), NULL);
        return false;
    }
    if (!got)
        j->end = j->pos;                    // it got shorter
    j->pos += got;
    j->off = options_part_skip(j->buf, got, j->part.bytes, &j->skip);
    j->len = got;
    shell_job_ready(sh);                    // more to read: no sleep (#1079)
    return true;
}

// -f: look at the file; read what was added. False when following ends (said why).
static bool poll_file(shell_t *sh, tail_job_t *j) {
    if (files_card_changed(j->card)) {
        files_say(sh, true, "tail: ", j->name, ": gone (" FILES_CARD_CHANGED ")", NULL);
        return false;
    }
    const fs_cred_t *who = files_cred(sh);
    bool dir = false;
    uint64_t size = 0;
    fs_err_t err = stat_at(who, j->path, &dir, &size);
    if (err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR) {
        files_say(sh, true, "tail: ", j->name, ": gone", NULL);
        return false;
    }
    if (err != FS_OK) {
        files_say(sh, true, "tail: ", j->name, ": ", fs_strerror(err), NULL);
        return false;
    }
    if (size < j->pos) {
        files_say(sh, true, "tail: ", j->name, ": truncated", NULL);
        j->pos = j->end = 0;                // all of it is new, whatever +n still had to skip
        j->skip = 0;
    }
    if (size == j->pos)
        return true;
    uint64_t more = size - j->pos;
    size_t got;
    err = read_at(who, j, j->pos, more < TAIL_CHUNK ? (size_t)more : TAIL_CHUNK, &got);
    if (err == FS_BUSY)                     // another writer holds it: the next poll
        return true;
    if (err != FS_OK) {
        files_say(sh, true, "tail: ", j->name, ": ", fs_strerror(err), NULL);
        return false;
    }
    j->pos += got;
    j->len = got;
    j->off = options_part_skip(j->buf, got, j->part.bytes, &j->skip);
    if (j->pos < size)
        j->next_us = 0;                     // more there already: read it at the next step
    return true;
}

static bool tail_step(shell_t *sh, void *arg, bool cancel) {
    tail_job_t *j = arg;
    if (cancel)
        return tail_end(j, true, sh);
    if (!drain(sh, j))
        return true;                        // the terminal is full: wait
    if (j->pos < j->end) {
        if (stream(sh, j))
            return true;
        j->end = 0;
        j->failed = j->cut = true;
        if (j->follow)
            return tail_end(j, false, sh);
    }
    if (!j->follow) {
        if (!shell_job_room(sh, TAIL_MSG_ROOM))
            return true;                    // room for a header or a message: wait
        return load_next(sh, j) != LOAD_NONE ? true : tail_end(j, true, sh);
    }
    uint64_t now = time_us_64();
    if (now < j->next_us) {                 // nothing to do until the next poll: not stepped
        shell_job_wait_until(sh, j->next_us);   // before it, so it takes no turn (#1222)
        return true;
    }
    j->next_us = now + TAIL_POLL_US;
    if (!poll_file(sh, j))
        return tail_end(j, false, sh);
    if (drain(sh, j) && j->next_us)         // all out, and nothing more there yet
        shell_job_wait_until(sh, j->next_us);
    return true;
}

static bool all_digits(const char *s) {
    if (!*s)
        return false;
    for (; *s; s++)
        if (*s < '0' || *s > '9')
            return false;
    return true;
}

static bool parse_count(const char *s, unsigned long *n) {
    if (!*s || strlen(s) > 6)
        return false;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            return false;
    *n = strtoul(s, NULL, 10);
    return *n >= 1 && *n <= LINES_MAX;
}

static void run_tail(shell_t *sh, int argc, char **argv) {
    bool follow = false;
    options_part_t part = {.n = 10};
    bool counted = false;
    static const char usage[] = "tail [-f] [-n <lines> | -c <bytes>] <file>..., or <command> | tail ...  "
                                "(0 to 999999, default 10 lines; +<n>: from the n-th on)";
    options_t o;
    options_begin(&o, argc, argv, HEAD_OPTIONS "f");
    for (int c; (c = options_next(&o)) != OPTIONS_END;) {
        if (c == 'f') {
            follow = true;
        } else if (!options_part(&o, c, true, &part)) {
            files_bad_option(sh, "tail", o.why, usage);
            return;
        } else {
            counted = true;
        }
    }
    int i = o.at;
    counted |= i > 1 && !strcmp(argv[i - 1], "--");
    // A first word of digits followed by more is the count (as head's file form): `tail 0 a`
    // is a bad count, not the files 0 and a. Alone it's a count without a file: `tail 5`. After -n
    // or `--` it is a file.
    bool ok = argc - i >= 1 && (counted || !all_digits(argv[i]));
    if (!counted && argc - i >= 2 && all_digits(argv[i])) {
        ok = parse_count(argv[i], &part.n);
        i++;
    }
    for (int k = i; ok && k < argc; k++)
        ok = *argv[k] != '\0';
    if (!ok) {
        shell_eprintf(sh, "usage: %s\n", usage);
        shell_job_misused(sh);
        return;
    }
    if (follow && argc - i > 1) {
        shell_eprintf(sh, "tail: -f follows one file\n");
        shell_job_misused(sh);
        return;
    }
    if (!sdcard_mount(sh))                  // says why
        return;
    // Holds file handles and their buffers: FS_HEAP_FILES, no reserve as before (fs/fs.h)
    tail_job_t *j = fs_files_alloc(HEAP_FILES, sizeof(*j));
    char **names = j ? files_copy_names(argc - i, (const char *const *)argv + i) : NULL;
    if (!names) {
        shell_eprintf(sh, "tail: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    memset(j, 0, offsetof(tail_job_t, buf));
    j->follow = follow;
    j->part = part;
    j->names = names;
    j->n = argc - i;
    j->card = files_card();
    // The first file couldn't be read: with no other, or -f's one, the command fails now.
    if (load_next(sh, j) != LOAD_READ && (follow || j->next >= j->n)) {
        tail_end(j, false, sh);
        return;
    }
    j->next_us = time_us_64() + TAIL_POLL_US;
    shell_run_job(sh, tail_step, j);
}

const shell_cmd_t tail_commands[] = {
    {"tail", NULL, run_tail, NULL, SHELL_PATH | SHELL_GLOB},
    {0},
};
