// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See tail.h.

#include "files/tail.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"

#include "ff.h"

#include "core/heaptag.h"
#include "core/utf8cut.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"

#define PATH_LEN     256
#define LINES_MAX    999999ul       // as `| tail <n>`
#define TAIL_MSG_ROOM (2 * PATH_LEN)  // "tail: <name>: <why>" or a header, with "\r\n"s

typedef struct {
    char path[PATH_LEN];        // the file being read, resolved
    const char *name;           // ... as typed, for messages: names[next]
    char **names;               // the files as typed, copied (files_copy_names())
    int next, n;                // names[next] is being read, of n
    unsigned long want;         // lines from each
    bool failed;                // a file couldn't be read: the job ends as failed
    bool shown;                 // a file has been shown: a blank line before the next header
    bool follow;
    files_card_t card;          // the card mounted at the start: another one ends -f
    FSIZE_t pos;                // what has been read of the file
    uint64_t next_us;           // -f: the next poll
    size_t len, off;            // buf[off, len): read, not yet written
    char buf[TAIL_CHUNK];
} tail_job_t;

// The start of the last `want` lines of buf[0, len): a last line without "\n" counts.
static size_t last_lines(const char *buf, size_t len, unsigned long want) {
    size_t i = len;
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

// Read buf from the file at `pos`, up to `max` bytes; the file is closed again before returning.
static FRESULT read_at(tail_job_t *j, FSIZE_t pos, size_t max, UINT *got) {
    FIL f;
    *got = 0;
    FRESULT fr = f_open(&f, j->path, FA_READ);
    if (fr != FR_OK)
        return fr;
    fr = f_lseek(&f, pos);
    if (fr == FR_OK)
        fr = f_read(&f, j->buf, (UINT)max, got);
    FRESULT cr = f_close(&f);
    return fr != FR_OK ? fr : cr;
}

static bool tail_end(tail_job_t *j, bool ok, shell_t *sh) {
    if (!ok || j->failed)
        shell_job_failed(sh);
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
    FILINFO fi;
    FRESULT fr = f_stat(j->path, &fi);
    if (fr == FR_OK && (fi.fattrib & AM_DIR))
        fr = FR_DENIED;
    UINT got = 0;
    FSIZE_t from = 0;
    if (fr == FR_OK) {
        from = fi.fsize > TAIL_FILE_READ ? fi.fsize - TAIL_FILE_READ : 0;
        fr = read_at(j, from, TAIL_FILE_READ, &got);
    }
    if (fr != FR_OK) {
        files_say(sh, true, "tail: ", j->name, ": ",
                  fr == FR_DENIED ? "is a directory" : files_error(fr), NULL);
        j->failed = true;
        return LOAD_SKIPPED;
    }
    if (j->n > 1)
        files_say(sh, false, j->shown ? "\n" : "", "==> ", j->name, " <==", NULL);
    j->shown = true;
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
    j->off = start + last_lines(j->buf + start, got - start, j->want);
    j->len = got;
    j->pos = from + got;
    return LOAD_READ;
}

// Write what is waiting, as much as the terminal takes. True when all of it went.
static bool drain(shell_t *sh, tail_job_t *j) {
    while (j->off < j->len) {
        int space = shell_write_space(sh) / 2;      // room for "\n" -> "\r\n"
        if (space < 64)
            return false;
        size_t n = j->len - j->off < (size_t)space ? j->len - j->off : (size_t)space;
        shell_write(sh, j->buf + j->off, n);
        j->off += n;
    }
    j->off = j->len = 0;
    return true;
}

// -f: look at the file; read what was added. False when following ends (said why).
static bool poll_file(shell_t *sh, tail_job_t *j) {
    if (files_card_changed(j->card)) {
        files_say(sh, true, "tail: ", j->name, ": gone (" FILES_CARD_CHANGED ")", NULL);
        return false;
    }
    FILINFO fi;
    FRESULT fr = f_stat(j->path, &fi);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
        files_say(sh, true, "tail: ", j->name, ": gone", NULL);
        return false;
    }
    if (fr != FR_OK) {
        files_say(sh, true, "tail: ", j->name, ": ", files_error(fr), NULL);
        return false;
    }
    if (fi.fsize < j->pos) {
        files_say(sh, true, "tail: ", j->name, ": truncated", NULL);
        j->pos = 0;
    }
    if (fi.fsize == j->pos)
        return true;
    FSIZE_t more = fi.fsize - j->pos;
    UINT got;
    fr = read_at(j, j->pos, more < TAIL_CHUNK ? (size_t)more : TAIL_CHUNK, &got);
    if (fr == FR_LOCKED)                    // another writer holds it: the next poll
        return true;
    if (fr != FR_OK) {
        files_say(sh, true, "tail: ", j->name, ": ", files_error(fr), NULL);
        return false;
    }
    j->pos += got;
    j->len = got;
    j->off = 0;
    if (j->pos < fi.fsize)
        j->next_us = 0;                     // more there already: read it at the next step
    return true;
}

static bool tail_step(shell_t *sh, void *arg, bool cancel) {
    tail_job_t *j = arg;
    if (cancel)
        return tail_end(j, true, sh);
    if (!drain(sh, j))
        return true;                        // the terminal is full: wait
    if (!j->follow) {
        if (shell_write_space(sh) < TAIL_MSG_ROOM)
            return true;                    // room for a header or a message: wait
        return load_next(sh, j) != LOAD_NONE ? true : tail_end(j, true, sh);
    }
    uint64_t now = time_us_64();
    if (now < j->next_us)
        return true;                        // nothing to do until the next poll
    j->next_us = now + TAIL_POLL_US;
    if (!poll_file(sh, j))
        return tail_end(j, false, sh);
    drain(sh, j);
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
    unsigned long want = 10;
    int i = 1;
    if (i < argc && !strcmp(argv[i], "-f")) {
        follow = true;
        i++;
    }
    // A first word of digits followed by more is the count (as head's file form): `tail 0 a`
    // is a bad count, not the files 0 and a. Alone it's a count without a file: `tail 5`.
    bool ok = argc - i >= 1 && !all_digits(argv[i]);
    if (argc - i >= 2 && all_digits(argv[i])) {
        ok = parse_count(argv[i], &want);
        i++;
    }
    for (int k = i; ok && k < argc; k++)
        ok = *argv[k] != '\0';
    if (!ok) {
        shell_eprintf(sh, "usage: tail [-f] [<lines>] <file>..., or <command> | tail [<lines>]  "
                          "(1 to 999999, default 10)\n");
        shell_job_failed(sh);
        return;
    }
    if (follow && argc - i > 1) {
        shell_eprintf(sh, "tail: -f follows one file\n");
        shell_job_failed(sh);
        return;
    }
    if (!sdcard_mount(sh))                  // says why
        return;
    // DMA target: f_read's buffer (psram.md §3.2)
    tail_job_t *j = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*j));
    char **names = j ? files_copy_names(argc - i, (const char *const *)argv + i) : NULL;
    if (!names) {
        shell_eprintf(sh, "tail: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, j);
        return;
    }
    memset(j, 0, offsetof(tail_job_t, buf));
    j->follow = follow;
    j->want = want;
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
