// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sha1sum, sha256sum, sha512sum (docs/design/archives.md §4):
//   <cmd> <file>...                        print "<hex>  <name>" for each file
//   <cmd> -c [--ignore-missing] <list>     check the files a list names
//   ... | <cmd> [-]                        print "<hex>  -" for what is piped in
//                                          (docs/design/binary-pipes.md, phase 1)
//   ... | <cmd> -c [--ignore-missing] [-]  check the files the list piped in names (#385)
//
// A shell job, like cat: 4 KB read and hashed at a time, for STEP_US per main-loop pass, one
// file at a time; Ctrl-C stops it. Hashing is wolfCrypt's, on core 0 (the main loop), except
// that sha256sum hashes a file on the RP2350's SHA-256 block when it's free (sha256hw.h): the
// block is taken when a file is opened and released when it's closed, which every end path
// goes through (close_file()). The text (names shown, the list's lines, which names a list may
// give) is sums_parse.c's. Files are read through the file layer as the shell (files_cred()),
// their handles in the job where the FILs were; results are worded by fs_strerror().

#include "files/sums.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/heaptag.h"
#include "core/loopwake.h"
#include "files/files.h"
#include "files/asdir.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "files/sha256hw.h"
#include "files/sums_parse.h"
#include "fs/fs.h"

#define PATH_LEN    256         // a path of up to 255 bytes, and its NUL
#define STEP_US     20000       // work per job step before letting the main loop run
#define CHUNK       4096        // read and hashed at a time
#define OUT_ROOM    1024        // output space a line waits for (or its length, if shorter)

typedef struct {
    const char *cmd;
    const char *tag;            // the BSD form's name
    enum wc_HashType type;
    size_t size;                // digest bytes
} alg_t;

static const alg_t algs[] = {
    {"sha1sum", "SHA1", WC_HASH_TYPE_SHA, 20},
    {"sha256sum", "SHA256", WC_HASH_TYPE_SHA256, 32},
    {"sha512sum", "SHA512", WC_HASH_TYPE_SHA512, 64},
};

// What only -c needs, after the job in its block: the list's buffer is 4 KB.
typedef struct {
    fs_file_t f;                // the list (unused with list_pipe)
    sums_lines_t lines;
    sums_line_t entry;
} sums_list_t;

typedef struct {
    const alg_t *alg;
    bool check;                 // -c
    bool ignore_missing;
    // The file being hashed.
    bool from_pipe;             // what is piped in, not a file (shell_read_in())
    bool open;
    fs_file_t f;
    bool hw;                    // hashed on the SHA-256 block, not with `hash`
    wc_HashAlg hash;
    const char *name;           // as given (an argument) or as listed (in list->lines.buf)
    // Printing: the arguments left, copied into names[] one after another.
    int left;
    const char *next;
    // Checking.
    sums_list_t *list;          // NULL unless -c
    bool list_eof;
    bool list_pipe;             // the list is what is piped in (shell_read_in()), not a file
    bool list_failed;           // ... and the command before failed: the list is incomplete
    const char *list_name;      // as given ("-" for a pipe)
    char dir[PATH_LEN];         // names are relative to it: the list's directory, else the
                                // working directory when the command started
    unsigned ok, failed, missing, unreadable, unsafe, bad;
    unsigned ignored;           // missing, with --ignore-missing
    files_hold_t hold;          // the files hold (files.h), given back at the end
    _Alignas(4) uint8_t buf[CHUNK];     // the block takes aligned data a word at a time
} sums_job_t;

_Static_assert(_Alignof(sums_list_t) <= _Alignof(sums_job_t), "the list sits right after the job");

// Output, or a message (shell_ewrite(): never down a pipe).
static void put(shell_t *sh, bool msg, const char *s, size_t len) {
    if (msg)
        shell_ewrite(sh, s, len);
    else
        shell_write(sh, s, len);
}

// Write a name as sums_name_char() shows it; for a hash line (`listed`), a control character with
// no escape as it is, not as '?'.
static void put_name(shell_t *sh, bool msg, bool listed, const char *name) {
    const char *run = name;
    for (const char *p = name;; p++) {
        const char *s = *p ? sums_name_char(*p) : "";
        if (!s || (listed && *s == '?'))
            continue;
        put(sh, msg, run, (size_t)(p - run));
        if (!*p)
            return;
        put(sh, msg, s, strlen(s));
        run = p + 1;
    }
}

// "[<cmd>: ]<name>: <text>\n", the name shown safely (escaped and marked with '\', as GNU does).
// With `cmd` it is a message (an error, said with shell_ewrite()), and the command fails, as
// coreutils exits 1 (say(), say_cut()); without, -c's result for a file, which is output (check_summary() fails the
// command for those).
static void say_line(shell_t *sh, const char *cmd, const char *name, const char *text) {
    bool msg = cmd != NULL;
    if (msg) {
        put(sh, msg, cmd, strlen(cmd));
        put(sh, msg, ": ", 2);
    }
    if (sums_name_escaped(name))
        put(sh, msg, "\\", 1);
    put_name(sh, msg, false, name);
    put(sh, msg, ": ", 2);
    put(sh, msg, text, strlen(text));
    put(sh, msg, "\n", 1);
}

static void say(shell_t *sh, const char *cmd, const char *name, const char *text) {
    if (cmd)
        shell_job_failed_whole(sh);         // the files after it are hashed all the same
    say_line(sh, cmd, name, text);
}

// ... and the command ends before the end of its output.
static void say_cut(shell_t *sh, const char *cmd, const char *name, const char *text) {
    shell_job_failed(sh);
    say_line(sh, cmd, name, text);
}

// Room for a line of about `len` bytes (its "\n" becomes "\r\n").
static bool room_for(shell_t *sh, size_t len) {
    size_t want = len + 2 < OUT_ROOM ? len + 2 : OUT_ROOM;
    return shell_has_room(sh, (int)want);
}

static void close_file(sums_job_t *j) {
    if (!j->open)
        return;
    if (!j->from_pipe)
        fs_close(&j->f);
    if (j->hw)
        sha256hw_abort();               // released (a no-op after sha256hw_finish())
    else
        wc_HashFree(&j->hash, j->alg->type);
    j->hw = false;
    j->open = false;
}

// Start the hash of the open file (or of the pipe). NULL, or why not.
static const char *start_hash(sums_job_t *j) {
    j->hw = j->alg->type == WC_HASH_TYPE_SHA256 && sha256hw_begin();
    if (!j->hw && wc_HashInit(&j->hash, j->alg->type) != 0)
        return "the hash couldn't start";
    j->open = true;
    return NULL;
}

// Open `path` for hashing, as `who`. NULL on success, else why not (a directory, FS_ISDIR, is
// said as such); *missing for no such file or directory, a file on the way included
// (FS_NOTDIR).
static const char *open_file(const fs_cred_t *who, sums_job_t *j, const char *typed,
                             const char *path, bool *missing) {
    *missing = false;
    fs_err_t err = asdir_check(who, j->dir, typed, path);
    if (err == FS_OK)
        err = fs_open(&j->f, who, path, FS_O_READ);
    if (err == FS_ISDIR)
        return "is a directory";
    if (err != FS_OK) {
        *missing = err == FS_NOENT || err == FS_NOPATH || err == FS_NOTDIR;
        return fs_strerror(err);
    }
    const char *why = start_hash(j);
    if (why)
        fs_close(&j->f);
    return why;
}

typedef enum { HASH_MORE, HASH_DONE, HASH_ERROR } hash_step_t;

typedef enum { READ_OK, READ_WAIT, READ_ERROR } read_t;

// Read the next piece of the open file, or of the pipe, into j->buf: READ_OK with *got bytes (0
// at the end), READ_WAIT when the pipe has nothing yet, or READ_ERROR with *why set (the file is
// closed then).
static read_t read_some(shell_t *sh, sums_job_t *j, size_t *got, const char **why) {
    *got = 0;
    if (j->from_pipe) {
        int n = shell_read_in(sh, j->buf, sizeof(j->buf));
        if (n == SHELL_IN_END)
            return READ_OK;
        if (n < 0) {                        // SHELL_IN_FAILED
            *why = "input failed";
            close_file(j);
            return READ_ERROR;
        }
        if (n == 0)
            return READ_WAIT;
        *got = (size_t)n;
        return READ_OK;
    }
    size_t br;
    fs_err_t err = fs_read(&j->f, j->buf, sizeof(j->buf), &br);
    if (err != FS_OK) {
        *why = fs_strerror(err);
        close_file(j);
        return READ_ERROR;
    }
    *got = br;
    return READ_OK;
}

// Hash the open file (or the pipe) until it ends, the pipe has nothing more yet, or STEP_US has
// passed since t0. On HASH_ERROR, *why says why and the file is closed.
static hash_step_t hash_some(shell_t *sh, sums_job_t *j, uint64_t t0, const char **why) {
    // The step may have spent its budget before this (t0 is the step's): then nothing now, as
    // before. Otherwise at least one read, so typing never stops the hash (wake-on-event.md §3.5).
    if (time_us_64() - t0 >= STEP_US)
        return HASH_MORE;
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        size_t br;
        read_t r = read_some(sh, j, &br, why);
        if (r == READ_ERROR)
            return HASH_ERROR;
        if (r == READ_WAIT)
            return HASH_MORE;               // come back next pass
        if (br == 0)
            return HASH_DONE;
        if (j->hw)
            sha256hw_update(j->buf, br);
        else if (wc_HashUpdate(&j->hash, j->alg->type, j->buf, (word32)br) != 0) {
            *why = "the hash failed";
            close_file(j);
            return HASH_ERROR;
        }
    }
    return HASH_MORE;
}

// The open file's digest into out; the file is closed. False if the hash failed.
static bool finish_file(sums_job_t *j, uint8_t *out) {
    bool ok = true;
    if (j->hw)
        sha256hw_finish(out);
    else
        ok = wc_HashFinal(&j->hash, j->alg->type, out) == 0;
    close_file(j);
    return ok;
}

static bool job_end(sums_job_t *j) {
    close_file(j);
    if (j->check)
        if (!j->list_pipe)
            fs_close(&j->list->f);
    files_release(j->hold);
    heap_release(HEAP_FILES, j);
    return false;
}

// --- printing ------------------------------------------------------------------------------------

// Start on the next argument; false when there is none left.
static bool print_next(shell_t *sh, sums_job_t *j) {
    while (j->left > 0) {
        const char *name = j->next;
        j->next += strlen(name) + 1;
        j->left--;
        j->name = name;
        char path[PATH_LEN];
        bool missing;
        const char *why;
        if (!path_resolve(j->dir, name, path, sizeof(path)))   // not a later `cd`'s
            why = "path too long";
        else
            why = open_file(files_cred(sh), j, name, path, &missing);
        if (!why)
            return true;
        say(sh, j->alg->cmd, name, why);
    }
    return false;
}

static bool print_step(shell_t *sh, sums_job_t *j) {
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        if (!j->open && !room_for(sh, OUT_ROOM))
            return true;                // for what the next name may say
        if (!j->open && (j->from_pipe || !print_next(sh, j)))
            return false;                   // the pipe is hashed once
        if (!room_for(sh, OUT_ROOM))
            return true;                // a read error closes the file and says a line at once
        const char *why = NULL;
        hash_step_t r = hash_some(sh, j, t0, &why);
        if (r == HASH_MORE)
            return true;
        if (r == HASH_ERROR) {
            (j->from_pipe ? say_cut : say)(sh, j->alg->cmd, j->name, why);     // no hash of a cut stream (binary-pipes.md §6)
            continue;
        }
        if (!room_for(sh, 2 * j->alg->size + 3 + sums_name_len(j->name)))
            return true;                // wait for the client to read; the file stays open
        uint8_t digest[SUMS_DIGEST_MAX];
        if (!finish_file(j, digest)) {
            say(sh, j->alg->cmd, j->name, "the hash failed");
            continue;
        }
        char hex[2 * SUMS_DIGEST_MAX + 1];
        for (size_t i = 0; i < j->alg->size; i++)
            snprintf(hex + 2 * i, 3, "%02x", digest[i]);
        shell_printf(sh, "%s%s  ", sums_name_escaped(j->name) ? "\\" : "", hex);
        put_name(sh, false, true, j->name);
        shell_write(sh, "\n", 1);
    }
    return true;
}

// --- checking ------------------------------------------------------------------------------------

typedef enum {
    NEXT_OPENED,                // a listed file is open, to hash
    NEXT_SAID,                  // a line was said and counted: call again (after room_for())
    NEXT_AGAIN,                 // a piece of the list is behind, nothing said: call again
    NEXT_END,                   // the list ended, or couldn't be read (said)
    NEXT_WAIT,                  // a piped list has nothing more yet: come back next pass
} next_t;

// One piece of the list: a read of it, or its next line, whose file is opened. A line that isn't
// checked is said and counted here. A list may be all lines that say nothing, so the caller's step
// looks at the time after each (check_step()).
static next_t check_next(shell_t *sh, sums_job_t *j) {
    sums_list_t *list = j->list;
    char *line;
    size_t len;
    sums_next_t n = sums_lines_next(&list->lines, j->list_eof, &line, &len);
    if (n == SUMS_NEXT_END)
        return NEXT_END;
    if (n == SUMS_NEXT_MORE) {
        size_t room;
        char *to = sums_lines_room(&list->lines, &room);
        if (j->list_pipe) {             // room >= 1: after SUMS_NEXT_MORE the buffer is
            int got = shell_read_in(sh, to, room);  // never full (a long line is skipped)
            if (got == 0)
                return NEXT_WAIT;
            if (got < 0) {                  // the end, or SHELL_IN_FAILED: what came so far
                j->list_failed = got != SHELL_IN_END;   // is all there will be
                j->list_eof = true;
            } else {
                list->lines.len += (size_t)got;
            }
            return NEXT_AGAIN;
        }
        size_t br;
        fs_err_t err = fs_read(&list->f, to, room, &br);
        if (err != FS_OK) {
            say_cut(sh, j->alg->cmd, j->list_name, fs_strerror(err));
            return NEXT_END;
        }
        list->lines.len += br;
        j->list_eof = br == 0;
        return NEXT_AGAIN;
    }
    if (n == SUMS_NEXT_LONG) {
        shell_eprintf(sh, "line %u: too long\n", list->lines.line);
        j->bad++;
        return NEXT_SAID;
    }
    sums_line_kind_t k = sums_parse_line(line, len, j->alg->tag, j->alg->size, &list->entry);
    if (k == SUMS_LINE_SKIP)
        return NEXT_AGAIN;
    if (k == SUMS_LINE_BAD) {
        j->bad++;
        return NEXT_AGAIN;
    }
    const char *name = list->entry.name;
    j->name = name;
    char path[PATH_LEN];
    if (!sums_name_safe(name)) {
        say(sh, NULL, name, "unsafe path");
        j->unsafe++;
        return NEXT_SAID;
    }
    if (!path_resolve(j->dir, name, path, sizeof(path))) {
        say(sh, NULL, name, "path too long");
        j->unreadable++;
        return NEXT_SAID;
    }
    bool missing;
    const char *why = open_file(files_cred(sh), j, name, path, &missing);
    if (!why)
        return NEXT_OPENED;
    if (missing && j->ignore_missing) {
        j->ignored++;               // not counted in the summary
        return NEXT_AGAIN;
    }
    say(sh, NULL, name, missing ? "missing" : why);
    if (missing)
        j->missing++;
    else
        j->unreadable++;
    return NEXT_SAID;
}

static void check_summary(shell_t *sh, sums_job_t *j) {
    bool none = !j->ok && !j->failed && !j->missing && !j->unreadable && !j->unsafe;
    // As coreutils: a listed file that didn't verify fails the command (and no file verified at
    // all); lines that aren't checksum lines, among others that are, don't.
    if (j->failed || j->missing || j->unreadable || j->unsafe)
        shell_job_failed_whole(sh);
    if (j->list_failed) {               // a cut list never reads as all verified
        say_cut(sh, j->alg->cmd, j->list_name, "input failed: the list is incomplete");
        if (none)
            return;
    }
    if (none) {
        say(sh, j->alg->cmd, j->list_name, j->ignored ? "no file was verified (all missing)"
                                                      : "no checksums found");
        return;
    }
    char line[160];
    int n = snprintf(line, sizeof(line), "%u OK", j->ok);
    const struct { unsigned count; const char *what; } parts[] = {
        {j->failed, "FAILED"}, {j->missing, "missing"}, {j->unreadable, "unreadable"},
        {j->unsafe, "unsafe"}, {j->bad, "improperly formatted"},
    };
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
        if (parts[i].count && n > 0 && (size_t)n < sizeof(line))
            n += snprintf(line + n, sizeof(line) - (size_t)n, ", %u %s", parts[i].count,
                          parts[i].what);
    shell_eprintf(sh, "%s\n", line);       // the counts: a message, as GNU's warnings
}

static bool check_step(shell_t *sh, sums_job_t *j) {
    uint64_t t0 = time_us_64();
    for (unsigned round = 0; loop_step_more(t0, time_us_64(), STEP_US, round); round++) {
        if (!j->open) {
            if (!room_for(sh, OUT_ROOM))    // for what the next line may say
                return true;
            next_t n = check_next(sh, j);
            if (n == NEXT_END) {
                check_summary(sh, j);
                return false;
            }
            if (n == NEXT_WAIT)
                return true;
            if (n == NEXT_SAID || n == NEXT_AGAIN)
                continue;
        }
        if (!room_for(sh, OUT_ROOM))
            return true;                // a read error closes the file and says a line at once
        const char *why = NULL;
        hash_step_t r = hash_some(sh, j, t0, &why);
        if (r == HASH_MORE)
            return true;
        if (r == HASH_ERROR) {
            say(sh, NULL, j->name, why);
            j->unreadable++;
            continue;
        }
        if (!room_for(sh, sums_name_len(j->name) + 16))
            return true;
        uint8_t digest[SUMS_DIGEST_MAX];
        if (!finish_file(j, digest)) {
            say(sh, NULL, j->name, "the hash failed");
            j->unreadable++;
        } else if (memcmp(digest, j->list->entry.digest, j->alg->size)) {
            say(sh, NULL, j->name, "FAILED");
            j->failed++;
        } else {
            say(sh, NULL, j->name, "OK");
            j->ok++;
        }
    }
    return true;
}

static bool sums_step(shell_t *sh, void *arg, bool cancel) {
    sums_job_t *j = arg;
    if (cancel) {
        if (j->check)
            shell_eprintf(sh, "%s: stopped\n", j->alg->cmd);
        return job_end(j);
    }
    // A card pulled and put back since the start (#446): the files still to hash (named on the
    // command line or in a -c list) would be the new card's. Read-only, but the results would
    // mix two cards. A hash of a pipe never touches the card.
    if (!(j->from_pipe && !j->check) && files_card_changed(j->hold)) {
        shell_eprintf(sh, "%s: stopped: " FILES_CARD_CHANGED "\n", j->alg->cmd);
        shell_job_failed(sh);
        return job_end(j);
    }
    bool more = j->check ? check_step(sh, j) : print_step(sh, j);
    // Files to read and room for their lines: no sleep (#1079). Not while waiting for what is
    // piped in or for the terminal.
    if (more && !j->from_pipe && !j->list_pipe && room_for(sh, OUT_ROOM))
        shell_job_ready(sh);
    return more ? true : job_end(j);
}

// --- the command ---------------------------------------------------------------------------------

static void usage(shell_t *sh, const alg_t *alg) {
    shell_job_misused(sh);
    shell_eprintf(sh, "usage: %s <file>...\n       %s -c [--ignore-missing] <list>\n"
                      "       <command> | %s [-c [--ignore-missing]]\n", alg->cmd, alg->cmd,
                  alg->cmd);
}

static void sums_command(shell_t *sh, int argc, char **argv) {
    const alg_t *alg = &algs[0];
    for (size_t i = 0; i < sizeof(algs) / sizeof(algs[0]); i++)
        if (!strcmp(argv[0], algs[i].cmd))
            alg = &algs[i];
    bool check = false, ignore_missing = false;
    int first = 1;
    for (; first < argc && argv[first][0] == '-' && argv[first][1]; first++) {
        if (!strcmp(argv[first], "--")) {
            first++;
            break;
        }
        if (!strcmp(argv[first], "-c")) {
            check = true;
        } else if (!strcmp(argv[first], "--ignore-missing")) {
            ignore_missing = true;
        } else {
            shell_eprintf(sh, "%s: unknown option %s\n", alg->cmd, argv[first]);
            usage(sh, alg);
            shell_job_failed(sh);
            return;
        }
    }
    int count = argc - first;
    // What is piped in: no file, or `-`, and a pipe coming in (never the keyboard).
    bool from_pipe = !check && !ignore_missing && shell_input_piped(sh) &&
                     (count == 0 || (count == 1 && !strcmp(argv[first], "-")));
    if (from_pipe) {
        // SRAM: the hash context is touched for every byte; in the pool the job was 10-22 %
        // slower on the Plus 2 W (psram.md §5, §8.1)
        sums_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j));
        const char *why = "out of memory";
        if (j) {
            j->alg = alg;
            why = start_hash(j);
        }
        if (why) {
            shell_eprintf(sh, "%s: %s\n", alg->cmd, why);
            heap_release(HEAP_FILES, j);
            shell_job_failed(sh);
            return;
        }
        j->from_pipe = true;
        j->name = "-";
        j->hold = files_hold();
        shell_run_job(sh, sums_step, j);
        return;
    }
    // -c with the list piped in: no name, or `-`, and a pipe coming in.
    bool list_pipe = check && shell_input_piped(sh) &&
                     (count == 0 || (count == 1 && !strcmp(argv[first], "-")));
    bool ok = (count >= 1 || list_pipe) && (!check || count <= 1) && (check || !ignore_missing);
    size_t bytes = 0;
    for (int i = first; ok && i < argc; i++) {
        ok = argv[i][0] != '\0';
        bytes += strlen(argv[i]) + 1;
    }
    if (!ok) {
        if (ignore_missing && !check)
            shell_eprintf(sh, "%s: --ignore-missing is for -c\n", alg->cmd);
        usage(sh, alg);
        shell_job_failed(sh);               // #554: every refusal fails the command
        return;
    }
    if (!sdcard_mount(sh))
        return;                             // said why and failed it
    // SRAM: the hash context is touched for every byte (as above, psram.md §5, §8.1)
    size_t list_size = check ? sizeof(sums_list_t) : 0;
    sums_job_t *j = heap_zalloc(HEAP_FILES, sizeof(*j) + list_size + bytes);
    if (!j) {
        shell_eprintf(sh, "%s: out of memory\n", alg->cmd);
        shell_job_failed(sh);
        return;
    }
    j->alg = alg;
    j->check = check;
    j->ignore_missing = ignore_missing;
    j->list = check ? (sums_list_t *)(void *)(j + 1) : NULL;
    char *names = (char *)(j + 1) + list_size;
    char *w = names;                    // the words outlive the line they came in
    for (int i = first; i < argc; i++) {
        size_t n = strlen(argv[i]) + 1;
        memcpy(w, argv[i], n);
        w += n;
    }
    j->next = names;
    j->left = count;
    snprintf(j->dir, sizeof(j->dir), "%s", sh->cwd);
    if (list_pipe) {                    // names relative to the working directory
        j->list_pipe = true;
        j->list_name = "-";
    } else if (check) {
        char path[PATH_LEN];
        j->list_name = names;
        if (!path_resolve(sh->cwd, j->list_name, path, sizeof(path))) {
            shell_eprintf(sh, "path too long\n");
            shell_job_failed(sh);
            heap_release(HEAP_FILES, j);
            return;
        }
        const fs_cred_t *who = files_cred(sh);
        fs_err_t err = asdir_check(who, sh->cwd, j->list_name, path);
        if (err == FS_OK)
            err = fs_open(&j->list->f, who, path, FS_O_READ);
        if (err != FS_OK) {
            say(sh, alg->cmd, j->list_name, fs_strerror(err));
            heap_release(HEAP_FILES, j);
            return;
        }
        // The list's directory: the path without its last component.
        strcpy(j->dir, path);
        char *slash = strrchr(j->dir, '/');
        if (slash == j->dir)
            slash++;                    // in the root: keep "/"
        *slash = '\0';
    }
    j->hold = files_hold();
    shell_run_job(sh, sums_step, j);
}

const shell_cmd_t sums_commands[] = {
    {"sha1sum", NULL, sums_command, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {"sha256sum", NULL, sums_command, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {"sha512sum", NULL, sums_command, NULL, SHELL_PATH | SHELL_GLOB | SHELL_STDIN},
    {0},
};
