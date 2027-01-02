// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `more` (see more.h). A raw-mode job (shell_run_raw()) that prints with shell_write(), as `cat` does, so
// the text goes through the terminal filter. The one sequence it sends with the text about is its own, which
// erases "--More--"; on the console it also asks the terminal for its size, once, before the first line.
//
// It counts the rows the text takes, wrapped lines too, and stops one row short of the screen. What it counts
// is the filter's output: it runs the filter itself, and the one in shell_write() changes nothing more.

#include "shell/more.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "shell/charwidth.h"
#include "shell/keys.h"
#include "shell/termtext.h"
#if SOS_HAVE_FILES
#include "files/asdir.h"
#include "files/files.h"
#include "files/path.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#endif

#define ROWS_DEFAULT 24                 // a terminal that doesn't say
#define COLS_DEFAULT 80
#define COLS_MIN 2                      // a wide character fits
#define SIZE_WAIT_US 500000u            // the console's answer: this long
#define PASS_BYTES 4096u                // of the text in a step at most, printed or not
#define PROMPT_ROOM 32
#define AHEAD_PAGES 10                 // what typed keys ask for at most
#define PATH_LEN 256

typedef struct {
#if SOS_HAVE_FILES
    fs_file_t file;
    bool file_open;
    files_hold_t hold;
    uint64_t size;
    fs_err_t err;                       // it couldn't be read on
    char buf[512];
    size_t at, have;                    // in buf
#endif
    char *text;                         // or a text in RAM
    size_t len;
    bool live;                          // its command still runs: the text is the shell's
    uint64_t pos;                       // bytes taken
    bool ended;                         // all of it was taken, and the filter flushed
    termtext_t tt;
    char q[8];                          // characters out of the filter that aren't printed yet
    size_t qn;
    unsigned rows, cols;                // the console's answer; 0: none
    uint64_t size_until;                // waiting for it
    unsigned col;
    unsigned left;                      // rows still to print before the next "--More--"
    bool started;
    bool all;                           // no terminal: print it all
    bool prompted;
    bool quit, stop;                    // q; Ctrl-C
} more_t;

static unsigned page_rows(shell_t *sh, const more_t *m) {
    int rows = sh->io->rows ? sh->io->rows(sh->ctx) : (int)m->rows;
    return rows > 1 ? (unsigned)rows - 1 : rows == 1 ? 1 : ROWS_DEFAULT - 1;
}

static unsigned page_cols(shell_t *sh, const more_t *m) {
    unsigned cols = sh->io->columns ? shell_width(sh) : m->cols ? m->cols : COLS_DEFAULT;
    return cols < COLS_MIN ? COLS_MIN : cols;
}

// --- the text ----------------------------------------------------------------------------------

typedef enum { TAKE_BYTE, TAKE_LATER, TAKE_END } take_t;

static take_t take(more_t *m, uint8_t *c) {
#if SOS_HAVE_FILES
    if (m->file_open) {
        if (m->at == m->have) {
            size_t got = 0;
            m->err = fs_read(&m->file, m->buf, sizeof(m->buf), &got);
            m->at = 0;
            m->have = m->err == FS_OK ? got : 0;
            if (!m->have)
                return TAKE_END;
        }
        *c = (uint8_t)m->buf[m->at++];
        m->pos++;
        return TAKE_BYTE;
    }
#endif
    if (m->pos >= m->len)
        return m->live ? TAKE_LATER : TAKE_END;
    *c = (uint8_t)m->text[m->pos++];
    return TAKE_BYTE;
}

// Until there is a character to print in q, for `*budget` bytes of the text at most.
static take_t fill(more_t *m, size_t *budget) {
    while (!m->qn) {
        uint8_t c;
        if (m->ended)
            return TAKE_END;
        if (!*budget)
            return TAKE_LATER;
        take_t t = take(m, &c);
        if (t == TAKE_LATER)
            return t;
        if (t == TAKE_END) {
            m->ended = true;
            m->qn = termtext_flush(&m->tt, m->q);
            continue;
        }
        --*budget;
        m->qn = termtext_filter(&m->tt, &c, 1, m->q);
    }
    return TAKE_BYTE;
}

// The first character in q: its bytes, and its code point.
static size_t first(const more_t *m, uint32_t *cp) {
    const uint8_t *s = (const uint8_t *)m->q;
    size_t n = s[0] < 0x80 ? 1 : s[0] < 0xE0 ? 2 : s[0] < 0xF0 ? 3 : 4;
    *cp = n == 1 ? s[0] : s[0] & (0x7Fu >> n);
    for (size_t i = 1; i < n; i++)
        *cp = *cp << 6 | (s[i] & 0x3F);
    return n;
}

// Where the character leaves the cursor. False: it would begin a row, and the screen has none left. After a
// character in the last column the cursor waits there (col == cols), and the next one wraps.
static bool place(more_t *m, uint32_t cp, unsigned cols) {
    if (cp == '\n') {
        m->col = 0;
        m->left--;
        return true;
    }
    if (cp == '\t') {                   // never to the next row
        unsigned stop = (m->col / 8 + 1) * 8;
        m->col = stop < cols ? stop : cols - 1;
        return true;
    }
    unsigned w = (unsigned)charwidth(cp);
    if (m->col + w > cols) {
        if (m->left == 1)
            return false;
        m->left--;
        m->col = 0;
    }
    m->col += w;
    return true;
}

// --- the job -----------------------------------------------------------------------------------

static void erase(shell_t *sh, more_t *m) {
    if (!m->prompted)
        return;
    shell_term_ctl(sh, "\r\x1b[K");
    sh->term.at_line_start = true;      // for the shell's own next line
    m->prompted = false;
}

// On one row, whatever the screen's width: erase() takes back no more.
static void prompt(shell_t *sh, more_t *m) {
    const int fits = (int)page_cols(sh, m) - 1;
    char percent[8] = "";
#if SOS_HAVE_FILES
    if (m->file_open && m->size) {
        const uint64_t shown = m->pos - m->qn;      // without the character that waits
        snprintf(percent, sizeof(percent), "(%u%%)", shown >= m->size ? 100 : (unsigned)(shown * 100 / m->size));
    }
#endif
    if ((int)(sizeof("--More--") - 1 + strlen(percent)) > fits)
        percent[0] = '\0';
    shell_printf(sh, "%.*s%s", fits, "--More--", percent);
    m->prompted = true;
}

static void release(more_t *m) {
#if SOS_HAVE_FILES
    if (m->file_open) {
        fs_close(&m->file);
        files_release(m->hold);
    }
#endif
    if (!m->live)
        heap_release(HEAP_EDIT, m->text);
    heap_release(HEAP_EDIT, m);
}

static bool finish(shell_t *sh, more_t *m) {
    erase(sh, m);
#if SOS_HAVE_FILES
    if (m->err != FS_OK) {
        shell_eprintf(sh, "%smore: %s\n", sh->term.at_line_start ? "" : "\n", fs_strerror(m->err));
        shell_job_failed(sh);
    }
#endif
    release(m);
    return false;
}

// The command behind the text: a step of it, or its end. False when nothing is left for us: the text went, or
// the command asked a question, which the shell shows once this job has ended.
static bool feed(shell_t *sh, more_t *m, shell_feed_t how) {
    char *text;
    size_t len;
    shell_fed_t r = shell_pipe_feed(sh, how, &text, &len);
    if (r == SHELL_FED_GONE)
        return false;                   // `live` stays: the block isn't ours to free
    m->text = text;                     // it may have moved
    m->len = len;
    m->live = r == SHELL_FED_MORE;
    return true;
}

// The text up to the end of the page. True when the channel has no room for the rest of it.
static bool print(shell_t *sh, more_t *m, size_t *budget, take_t *t) {
    char out[128];
    size_t n = 0;
    int space = shell_write_space(sh) / 2;      // room for "\n" -> "\r\n"
    const unsigned cols = page_cols(sh, m);
    bool full = false;
    while ((m->all || m->left) && (*t = fill(m, budget)) == TAKE_BYTE) {
        uint32_t cp;
        size_t l = first(m, &cp);
        if (space < (int)l) {
            full = true;
            break;
        }
        if (n + l > sizeof(out)) {
            shell_write(sh, out, n);
            n = 0;
        }
        space -= (int)l;
        if (!m->all && !place(m, cp, cols)) {
            out[n++] = '\n';            // the row is full: "--More--" goes below it
            m->col = 0;
            m->left = 0;
            break;
        }
        memcpy(out + n, m->q, l);
        n += l;
        m->qn -= l;
        memmove(m->q, m->q + l, m->qn);
    }
    if (n)
        shell_write(sh, out, n);
    return full;
}

static bool more_step(shell_t *sh, void *arg, bool cancel) {
    more_t *m = arg;
    if (cancel || m->quit || m->stop) {
        // With a tee in the line, q lets the command run on into its file (SHELL_FEED_QUIT).
        if (m->live)
            feed(sh, m, cancel ? SHELL_FEED_CANCEL : m->stop ? SHELL_FEED_STOP : SHELL_FEED_QUIT);
        return finish(sh, m);
    }
    if (m->live && !feed(sh, m, SHELL_FEED_STEP))
        return finish(sh, m);
    if (m->size_until) {                // no line before the console has said its size, or didn't
        if (shell_now_us() < m->size_until) {
            if (!m->live)
                shell_job_wait_until(sh, m->size_until);
            return true;
        }
        m->size_until = 0;
    }
    if (!m->started)
        m->left += page_rows(sh, m);
    m->started = true;
    size_t budget = PASS_BYTES;
    take_t t = TAKE_LATER;
    if (m->left || m->all) {
        erase(sh, m);
        if (print(sh, m, &budget, &t)) {
            if (!m->live)
                shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
            return true;
        }
    }
    if (!m->all && !m->left) {          // the page is full: is there more?
        t = fill(m, &budget);
        if (t != TAKE_END && !m->prompted) {
            if (shell_write_space(sh) < PROMPT_ROOM) {
                if (!m->live)
                    shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
                return true;
            }
            prompt(sh, m);
        }
    }
    if (t == TAKE_END)
        return finish(sh, m);
    if (m->live)
        return true;                    // the command's next step: the next pass
    if (m->prompted)
        shell_job_wait_until(sh, shell_now_us() + SHELL_WAIT_MAX_US);   // a key ends it
    else
        shell_job_ready(sh);            // the pass's share is done, not the page
    return true;
}

// Typed before its page is out, a Space or Enter counts for the next one.
static void more_key(shell_t *sh, int key, void *arg) {
    more_t *m = arg;
    const unsigned page = page_rows(sh, m);
    switch (key) {
    case ' ':
    case '\r':
        if (m->left < AHEAD_PAGES * page)
            m->left += key == ' ' ? page : 1;
        break;
    case 'q':
        m->quit = true;
        break;
    case 0x03:
        m->stop = true;
        break;
    case KEY_CURSOR_POS:
        if (!sh->io->rows && sh->in.keys.param[0] > 0 && sh->in.keys.param[1] > 0) {
            m->rows = (unsigned)sh->in.keys.param[0];
            m->cols = (unsigned)sh->in.keys.param[1];
        }
        m->size_until = 0;
        break;
    case KEY_ATTACHED:                  // another terminal, or the console after its password
        erase(sh, m);                   // the next step says it again
        break;
    default:
        break;
    }
}

static more_t *more_new(shell_t *sh, const char *name) {
    // SRAM: small, and a protected file's text passes through it (docs/design/psram.md §3.3).
    more_t *m = heap_zalloc_in(HEAP_EDIT, HEAP_FAST, sizeof(*m));
    if (!m) {
        shell_eprintf(sh, "%s: out of memory\n", name);
        shell_job_failed(sh);
        return NULL;
    }
    m->tt = (termtext_t)TERMTEXT_INIT;
    return m;
}

static void start(shell_t *sh, more_t *m) {
    m->all = !shell_session_terminal(sh);
    if (!sh->io->rows && !m->all) {     // the console: saved cursor, far corner, where is it, back
        shell_term_ctl(sh, "\x1b" "7\x1b[999;999H\x1b[6n\x1b" "8");
        m->size_until = shell_now_us() + SIZE_WAIT_US;
    }
    shell_run_raw(sh, more_step, more_key, m);
}

void more_text(shell_t *sh, const char *name, char *text, size_t len) {
    more_t *m = more_new(sh, name);
    if (!m) {
        heap_release(HEAP_EDIT, text);
        return;
    }
    m->text = text;
    m->len = len;
    start(sh, m);
}

bool more_growing(shell_t *sh, const char *name, char *text, size_t len) {
    more_t *m = more_new(sh, name);
    if (!m)
        return false;
    m->text = text;
    m->len = len;
    m->live = true;
    start(sh, m);
    return true;
}

#if SOS_HAVE_FILES
// Opens `path` into m, or says why not. Its own frame, for the fs_stat_t.
static __attribute__((noinline)) bool open_file(shell_t *sh, more_t *m, const char *file, const char *path) {
    const fs_cred_t *who = files_cred(sh);
    const char *why = NULL;
    fs_stat_t st;
    fs_err_t err = asdir_check(who, sh->cwd, file, path);
    if (err == FS_OK && !strcmp(path, "/"))
        why = "is a directory";
    else if (err == FS_OK && (err = fs_stat(who, path, &st)) == FS_OK && st.kind == FS_KIND_DIR)
        why = "is a directory";
    else if (err == FS_OK)
        err = fs_open(&m->file, who, path, FS_O_READ);
    if (why || err != FS_OK) {
        shell_eprintf(sh, "more: %s: %s\n", file, why ? why : fs_strerror(err));
        shell_job_failed(sh);
        return false;
    }
    m->file_open = true;
    m->hold = files_hold();
    m->size = fs_size(&m->file);
    return true;
}

void more_command(shell_t *sh, int argc, char **argv) {
    if (argc != 2 || !*argv[1]) {       // the file is one word (quoted, it may hold spaces)
        shell_eprintf(sh, "usage: more <file>\n");
        shell_job_misused(sh);
        return;
    }
    char path[PATH_LEN];
    if (!path_resolve(sh->cwd, argv[1], path, sizeof(path))) {
        shell_eprintf(sh, "path too long\n");
        shell_job_failed(sh);
        return;
    }
    if (shell_output_piped(sh)) {       // `more <file> | tail 5`
        files_cat(sh, "more", argv[1]);
        return;
    }
    if (!sdcard_mount(sh))
        return;                         // said why and failed it
    more_t *m = more_new(sh, "more");
    if (!m)
        return;
    if (!open_file(sh, m, argv[1], path)) {
        heap_release(HEAP_EDIT, m);
        return;
    }
    start(sh, m);
}
#endif
