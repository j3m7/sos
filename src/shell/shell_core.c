// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Shell line editing and output. Depends only on shell.h, core/version.h, login_gate() and the C
// library, so it builds on the host for unit tests (which define sos_version and sos_describe,
// link version_text.c, and define login_gate() unless they link login.c); the commands live in
// shell.c (shell_execute).

#include "shell/sudo.h"
#include "shell/shell.h"
#include "shell/script.h"
#include "core/settings.h"
#include "core/version.h"
#include "shell/charwidth.h"
#include "shell/complete.h"
#include "shell/fileform.h"
#include "shell/login.h"
#include "shell/termtext.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/meter.h"
#include "files/bigjob.h"
#if SOS_HAVE_FILES
#include "files/glob_fs.h"
#endif
#include "shell/globexp.h"

// --- pipelines: `<command> | grep x | more` (pipe.h) --------------------------------------------

#define PIPE_STEP 2048                  // the capture grows by this much

static void term_out(shell_t *sh, const char *buf, size_t len);
static bool routed(const shell_t *sh);
static void line_over(shell_t *sh);
static void route_out(shell_t *sh, const char *buf, size_t len, bool msg);
static void sub_enter(shell_t *sh, shell_sub_t *s);
static void sub_leave(shell_t *sh, shell_sub_t *s);
static unsigned cmd_flags(shell_t *sh, const char *name);
static unsigned flags_in(const shell_cmd_t *const *t, const char *name);
#if SOS_HAVE_FILES
static const shell_cmd_t *cmd_find(const char *name);
#endif
static void glob_release(void **block);

// --- globbing: `cat *.log` (docs/design/globbing.md) -------------------------------------------

#if SOS_HAVE_FILES
static unsigned glob_what(void *ctx, const char *name, bool after_pipe) {
    if (after_pipe && pipe_is_stage(name))
        return GLOBEXP_STAGE;
    (void)ctx;
    const shell_cmd_t *c = cmd_find(name);      // in all tables: a locked console's jobs run on
    return c ? c->flags | GLOBEXP_KNOWN : 0;
}
#endif

// --- the home: `cat ~/notes.txt` (#1771) ----------------------------------------------------------

__attribute__((weak)) const char *shell_home(shell_t *sh, uint16_t uid, const char *user, bool mount,
                                             char *out, size_t cap) {
    (void)sh, (void)uid, (void)user, (void)mount, (void)out, (void)cap;
    return "~: you have no home directory";
}

// Does the command w->v[i], or the word of its table that follows it, take paths? `tee` is a stage.
static bool takes_paths(const words_t *w, int i) {
#if SOS_HAVE_FILES
    if (flags_in(shell_all_tables(), w->v[i]) & (SHELL_PATH | SHELL_GLOB) || !strcmp(w->v[i], "tee"))
        return true;
    const shell_cmd_t *c = w->v[i + 1] ? cmd_find(w->v[i]) : NULL;
    for (const shell_word_t *x = c ? c->words : NULL; x && x->name; x++)
        if (!strcmp(x->name, w->v[i + 1]))
            return x->flags & SHELL_PATH;
#else
    (void)w, (void)i;
#endif
    return false;
}

// Whose home a ~ is: on a line someone typed, theirs, `sudo` in front or not (sudo.md §3), also where it runs as
// one job (`a && b &`, `watch 'a; b'`); on a script's, cron's or make's line, that of the user it runs as.
static const char *line_home(shell_t *sh, bool mount, char *out, size_t cap) {
    return sh->job.route && !sh->job.route->typed ? shell_home(sh, shell_uid(sh), shell_user(sh), mount, out, cap)
                         : shell_home(sh, shell_login_uid(sh), shell_login_user(sh), mount, out, cap);
}

// The words whose ~ is replaced, a bit each: all that are marked, but for those of a command that
// keeps its line for later (SHELL_KEEPS). *mount: one of them is where a path is expected.
static uint32_t home_words(const words_t *w, bool *mount) {
    _Static_assert(SHELL_WORDS_MAX <= 32, "a bit for each word");
    uint32_t bits = 0;
    int first = 0;                              // of the command, stage or redirect i is in
    for (int i = 0; i < w->n; i++) {
        if (!w->v[i]) {
            first = i + 1;
            continue;
        }
        if (!(w->kind[i] & WORD_HOME))
            continue;
        const word_kind_t before = first ? word_kind(w, first - 1) : WORD_PLAIN;
        const bool redirect = word_before_path(before);
        if (!redirect && flags_in(shell_all_tables(), w->v[first]) & SHELL_KEEPS)
            continue;
        bits |= 1u << i;
        *mount = *mount || redirect || takes_paths(w, first);
    }
    return bits;
}

// A block of a line's words. As every block of them, it starts with the one under it, if any.
typedef struct {
    void *under;
    char text[];
} line_block_t;

// The words marked WORD_HOME with the home in place of their ~, before the patterns, so that
// a pattern may follow it. All the line's words move to a new block, *block, in line order, so
// words_join() works on them as on typed ones. The line may not get longer than one that can be
// typed: whatever a command expects of a line still holds. NULL, or why the line can't run.
static __attribute__((noinline)) const char *home_expand(shell_t *sh, words_t *w, void **block) {
    bool mount = false;
    const uint32_t bits = home_words(w, &mount);
    if (!bits)
        return NULL;
    char home[SHELL_PATH_MAX];
    const char *why = line_home(sh, mount, home, sizeof(home));
    if (why)
        return why;
    const size_t hlen = strlen(home);
    size_t need = 0;
    for (int i = 0; i < w->n; i++)
        if (w->v[i])
            need += strlen(w->v[i]) + 1 + (bits >> i & 1 ? hlen - 1 : 0);
    if (need > SHELL_LINE_MAX + 1)
        return "the line is too long with the home in place of ~";
    line_block_t *b = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_BULK, sizeof(*b) + need);
    if (!b)
        return "not enough free memory to put the home in place of ~";
    b->under = NULL;
    char *out = b->text;
    for (int i = 0; i < w->n; i++) {
        const char *from = w->v[i];
        if (!from)
            continue;
        w->v[i] = out;
        if (bits >> i & 1) {
            memcpy(out, home, hlen);
            out += hlen;
            from++;                             // past its ~
            w->kind[i] &= (unsigned char)~WORD_HOME;
        }
        const size_t n = strlen(from) + 1;
        memcpy(out, from, n);
        out += n;
    }
    *block = b;
    return NULL;
}

#if SOS_HAVE_FILES
// The patterns of the words that role[] lets expand, on top of *block. NULL, or why the line can't run.
static const char *expand_words(shell_t *sh, words_t *w, const unsigned char *role, void **block) {
    const unsigned need = globexp_need(w, role);
    if (need == GLOB_ROLE_NONE)
        return NULL;
    const char *why;
    glob_fs_t *fs = glob_fs_begin(sh, need >= GLOB_ROLE_MANY  ? GLOB_CARD_NEEDED
                                      : need == GLOB_ROLE_ARG ? GLOB_CARD_QUIET : GLOB_CARD_MOUNTED, &why);
    if (!fs)
        return why;
    void *names;
    why = globexp_run(w, role, fs, &names);
    glob_fs_end(fs);
    if (names) {                        // on top of what is there: both hold words of the line
        *(void **)names = *block;
        *block = names;
    }
    return need >= GLOB_ROLE_MANY ? why : NULL;     // no memory for it: as typed
}

// The words [*i, the result) of the next command of the line that gets them as one text (`run`), or 0: none.
static int text_command(const words_t *w, int *i) {
    for (int e; *i < w->n; *i = e + 1) {
        e = *i;
        while (e < w->n && w->v[e])
            e++;
        const word_kind_t before = *i ? word_kind(w, *i - 1) : WORD_PLAIN;
        if (e == *i || word_before_path(before) ||
            (before == WORD_PIPE && pipe_is_stage(w->v[*i])))
            continue;
        const shell_cmd_t *c = cmd_find(w->v[*i]);
        if (c && c->run)
            return e;
    }
    return 0;
}

// Names lie anywhere in their block, and words_join() wants a command's words one after the other: those of the
// commands that get one text, moved to a block of their own. Such a text is no longer than a typed line, as
// those commands expect. NULL, or why the line can't run.
static const char *lay_texts(words_t *w, void **block) {
    size_t need = 0;
    for (int i = 0, e; (e = text_command(w, &i)) != 0; i = e + 1) {
        size_t len = 0;
        for (int j = i; j < e; j++)
            len += strlen(w->v[j]) + 1;
        if (len > SHELL_LINE_MAX + 1)
            return "too long for this command with the names in place of the patterns (256 bytes at most)";
        need += len;
    }
    if (!need)
        return NULL;
    line_block_t *b = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_BULK, sizeof(*b) + need);
    if (!b)
        return "not enough free memory to expand the line's patterns";
    char *out = b->text;
    for (int i = 0, e; (e = text_command(w, &i)) != 0; i = e + 1)
        for (int j = i; j < e; j++) {
            const size_t n = strlen(w->v[j]) + 1;
            w->v[j] = memcpy(out, w->v[j], n);
            out += n;
        }
    b->under = *block;
    *block = b;
    return NULL;
}

// The commands' own names first (*named: one was a pattern and matched), so that what the other words
// are is told by the command that will run.
static __attribute__((noinline)) const char *glob_line(shell_t *sh, words_t *w, void **block, bool *named) {
    unsigned char role[GLOB_WORDS_MAX];     // globexp_run() leaves no more words
    void *const home = *block;
    const char *why = globexp_names(w, glob_what, sh, role) ? expand_words(sh, w, role, block) : NULL;
    *named = *block != home;
    if (!why) {
        globexp_roles(w, glob_what, sh, role);
        why = expand_words(sh, w, role, block);
    }
    return why || *block == home ? why : lay_texts(w, block);
}
#endif

// The split line's ~ and patterns expanded (globbing.md §4.3), before the file-form rewrite:
// `grep x *.log` must reach it as `grep x a.log b.log`. NULL, or why the line can't run ("" when that was said
// already); *argc is recounted. *block gets the expansion, for glob_release() once the line's
// words are done with; it stays NULL for a line with no ~ and no pattern, which reads nothing and
// allocates nothing. *named: a command's name came from a pattern, so what was checked of it before says nothing.
static const char *line_expand(shell_t *sh, words_t *w, int *argc, void **block, bool *named) {
    *block = NULL;
    *named = false;
    const char *why = home_expand(sh, w, block);
#if !SOS_HAVE_FILES
    (void)argc;                         // no card: no names to match, a pattern stays as typed
    return why;
#else
    if (!why)
        why = glob_line(sh, w, block, named);
    if (why)
        glob_release(block);
    for (*argc = 0; !why && *argc < w->n && w->v[*argc];)
        ++*argc;
    return why;
#endif
}

// argv[i]'s kind as typed: found by its pointer among the starting line's words (expanded words
// are there too, plain), or, not found or outside a start, WORD_GLOB_QUOTED: taken as literal.
static unsigned char arg_kind(const shell_t *sh, char **argv, int i) {
    const words_t *w = sh->words;
    for (int j = 0; w && j < w->n; j++)
        if (w->v[j] && w->v[j] == argv[i])
            return w->kind[j];
    return WORD_PLAIN | WORD_GLOB_QUOTED;
}

bool shell_args_line(shell_t *sh, int argc, char **argv, char *out, size_t size) {
    size_t n = 0;
    for (int i = 0; i < argc; i++)
        if (!words_unsplit(out, size, &n, argv[i], arg_kind(sh, argv, i)))
            return false;
    if (!n && size)
        *out = '\0';
    return n < size;
}

static void glob_release(void **block) {
    while (*block) {
        void *under = *(void **)*block;         // each starts with the one under it
        heap_release(HEAP_EDIT, *block);
        *block = under;
    }
}

#define WIDTH_FALLBACK  80      // columns assumed when the terminal's width isn't known
#define WIDTH_ASK_AT    72      // the console asks for its width when a line reaches this
#define WIDTH_WAIT_US   320000  // how long the console waits for an answer (time, not passes:
                                // a pass is shorter when a job hurries the loop, #1079)

enum { WQ_NONE, WQ_ASKED, WQ_DONE };

// The line on screen (below, "the line on screen").
static size_t text_columns(const char *text, size_t len);
static size_t text_end(size_t cols, const char *text, size_t len, unsigned width);
static unsigned edit_width(shell_t *sh);
static void shown_forget(shell_t *sh);
static bool no_terminal(shell_t *sh);
static void edit_flush(shell_t *sh);
static void edit_to_end(shell_t *sh);
static void edit_draw(shell_t *sh, lineedit_emit_fn emit);
static void edit_erase(shell_t *sh, lineedit_emit_fn emit);
static void raw_emit(void *ctx, lineedit_kind_t kind, const char *s, size_t n);
static void pend_drop(shell_t *sh);
static void wipe(void *p, size_t n);
static void write_out(shell_t *sh, const char *buf, size_t len);

// Background jobs (docs/design/jobs.md): held output, defined further down.
static bool bg_holds(const shell_t *sh);
static bool bg_any(const shell_t *sh, bool running_only);
static void bg_put(shell_t *sh, const char *buf, size_t len);

#define RING_STEP 1024                  // a ring grows by this much (§3.2)
static size_t bg_room(const shell_t *sh, const shell_bg_t *e);

// A line of more than one command (docs/design/binary-pipes.md §2): `fetch <url> - | tar x`.
// The line is the shell's one job (chain_step()), which steps each command's own job in turn;
// command k's output goes through the filters typed after it (seg[k]) into ring[k], which command
// k + 1 reads with shell_read_in(). The last command's output goes through sh->job.pipe as any
// line's does.
typedef struct {
    shell_job_fn step;          // its job, once it started one
    void *arg;
    bool running;               // its job runs
    bool failed;                // it called shell_job_failed()
    bool broken;                // ... before its output's end: what it wrote is cut
    bool output;                // it has written some output (messages aren't)
    bool raw;                   // it asked for raw mode (refused in a line)
    // This step: shell_read_in() found its ring empty, not ended; it wrote or said something; it
    // was offered little room for its output. A command that did the first and neither of the
    // others waits on the one before it (chain_step()).
    bool read_empty, wrote, short_room;
    char name[16];              // for messages
} chain_cmd_t;

typedef struct chain {
    int n;                      // commands
    int cur;                    // the one running now (its start, its step), or -1: the shell
    bool starting;              // shell_run_job() attaches to cmd[cur]
    bool muted;                 // a command stopped silently: what it says goes nowhere
    bool failed, broken;        // a command failed; and its output was cut
    // The last command has the whole screen: its host is the shell's job, and steps the others (shell_line_feed()).
    bool screen;
    bool aside;                 // one of those, or a file stage, works now: what it says is held until the screen has gone
    char *held;                 // ... here, HELD_MAX bytes; NULL: no memory for it
    size_t held_len;
    bool held_lost;             // ... and there was more
    chain_cmd_t cmd[PIPE_CMDS_MAX];
    pipeline_t seg[PIPE_CMDS_MAX - 1];
    pipe_ring_t ring[PIPE_CMDS_MAX - 1];
    bool ring_short[PIPE_CMDS_MAX - 1]; // this step, ring[k]'s writer was offered under half of it
} chain_t;

// How many commands (n, kept in range for the analyzer's sake: run_chain() checks it).
static int chain_n(const chain_t *c) {
    return c->n < PIPE_CMDS_MAX ? c->n : PIPE_CMDS_MAX;
}

// The command of a chain that runs now, or NULL (no chain, or the shell itself is writing).
static chain_cmd_t *chain_cur(shell_t *sh) {
    chain_t *c = sh->job.chain;
    return c && c->cur >= 0 ? &c->cmd[c->cur] : NULL;
}

// Does what the shell prints now go into a ring (it comes from a command before the last)?
static bool to_ring(const shell_t *sh) {
    const chain_t *c = sh->job.chain;
    return c && c->cur >= 0 && c->cur < c->n - 1 && !sh->job.pipe.aside;
}

// Is a line's output going through a pipeline now?
static bool piped(const shell_t *sh) {
    return sh->job.pipe.first || sh->job.pipe.sink == PIPE_SINK_PAGER;
}

// The sink `more`: keep the output instead of sending it, up to SHELL_PIPE_MAX bytes. Once full
// the producer has done its work: it is ended as head ends it.
static void pipe_append(shell_t *sh, const char *buf, size_t len) {
    pipeline_t *p = &sh->job.pipe;
    if (p->cut)
        return;
    // A full capture ends the producer, unless a file stage comes before the pager: then the
    // stream goes on into the file and only the capture stops (binary-pipes.md §6).
    bool file = pipe_writes_file(p) || p->file_before;
    if (p->len + len > SHELL_PIPE_MAX) {
        len = SHELL_PIPE_MAX - p->len;
        p->cut = true;
        p->done = !file;
    }
    if (p->len + len > p->cap) {
        size_t cap = p->cap;
        while (cap < p->len + len)
            cap += PIPE_STEP;
        // In the pool (line_pipe_open()) it grows within the pool, never into SRAM (psram.md
        // §4.2); in SRAM it leaves HEAP_RESERVE (#541). Refused either way, the same note.
        char *b = heap_realloc_or_reclaim(HEAP_EDIT, p->buf, cap);
        if (!b) {                       // the rest is lost: say so in the text
            p->cut = p->oom = true;
            p->done = !file;
            return;
        }
        p->buf = b;
        p->cap = cap;
    }
    memcpy(p->buf + p->len, buf, len);
    p->len += len;
}

// Back to idle, the filters already closed; the capture's block is the caller's.
static void pipe_reset(pipeline_t *p) {
    p->buf = NULL;
    p->len = p->cap = 0;
    p->cut = p->oom = p->pending = p->done = p->aside = p->failed = p->broken = p->stopped = false;
    p->file_before = p->discard = p->drain = p->file_skip = p->file_form = false;
    p->paging = p->capturing = p->released = p->page_later = p->call = false;
    p->prod = NULL;
    p->prod_arg = NULL;
    p->sink = PIPE_SINK_TERMINAL;
    p->to_file = false;
    p->err = PIPE_ERR_TERMINAL;
    p->err_file = NULL;
    p->err_aside = p->output = false;
}

// The line is cancelled (Ctrl-C, the session ended): the filters' held text and the capture go.
static void pipe_drop(shell_t *sh) {
    pipe_close(&sh->job.pipe);
    heap_release(HEAP_EDIT, sh->job.pipe.buf);
    pipe_reset(&sh->job.pipe);
}

// The same without the place of its messages, which stays until the line ends (line_over()). The capture is
// returned, a HEAP_EDIT block or NULL.
static char *filters_drop(shell_t *sh, size_t *len) {
    pipeline_t *p = &sh->job.pipe;
    const pipe_err_t err = p->err;
    pipe_stage_t *err_file = p->err_file;
    p->err_file = NULL;
    pipe_close(p);
    char *text = p->buf;
    *len = p->len;
    pipe_reset(p);
    p->err = err;
    p->err_file = err_file;
    p->pending = err != PIPE_ERR_TERMINAL || err_file;
    return text;
}

// The command turned out not to be one to pipe (it asks a question, or draws its own screen):
// the filters are closed, what was captured so far goes to the screen, and the rest will too. Its messages go
// on to where `2>` sends them, until the line ends (line_over()).
static void pipe_release(shell_t *sh) {
    size_t len;
    char *text = filters_drop(sh, &len);
    if (len)
        term_out(sh, text, len);
    heap_release(HEAP_EDIT, text);
}

// Does the line have filters, or a place for its messages: something to close at its end?
static bool staged(const shell_t *sh) {
    return piped(sh) || sh->job.pipe.err != PIPE_ERR_TERMINAL || sh->job.pipe.err_file;    // (one that failed)
}

// The command is done: the filters flush what they hold, and the line is idle again. With `more`
// the capture is returned, a HEAP_EDIT block that is the caller's (with the note of a cut
// appended, unless it is empty); with the terminal sink, NULL.
static char *pipe_complete(shell_t *sh, size_t *len) {
    pipeline_t *p = &sh->job.pipe;
    pipe_end(p);
    char *text = p->buf;
    bool pager = p->sink == PIPE_SINK_PAGER;
    bool cut = p->cut, oom = p->oom;
    *len = p->len;
    pipe_reset(p);
    if (!pager)
        return NULL;
    if (cut && *len) {
        const char *note = oom ? "\n[out of memory: the output is cut here]\n"
                               : "\n[output cut here: the pager takes 32 KB at most]\n";
        size_t nl = strlen(note);
        // A few bytes, without the reserve as before; a block in the pool grows there (psram.md
        // §4.2). Refused, the text goes without its note, in either pool.
        char *b = heap_realloc(HEAP_EDIT, text, *len + nl);
        if (b) {
            text = b;
            memcpy(text + *len, note, nl);
            *len += nl;
        }
    }
    return text;
}

// The command is done: with `more` the capture goes to the pager (which owns the block from here
// on).
static void pipe_finish(shell_t *sh) {
    bool pager = sh->job.pipe.sink == PIPE_SINK_PAGER;
    size_t len;
    char *text = pipe_complete(sh, &len);
    if (!pager)
        return;
    if (len == 0) {
        heap_release(HEAP_EDIT, text);
        shell_eprintf(sh, "%s: no output\n", sh->job.pipe.name);
        return;
    }
    shell_page(sh, sh->job.pipe.name, text, len);
}

// A stage closed the stream (head) or the capture is full: end the producing job now, silently
// (no ^C), as if it had finished.
static bool ending_quietly;                 // what the job says of itself while it is ended isn't its result

static void end_job_quietly(shell_t *sh) {
    pipe_lost(&sh->job.pipe);
    shell_job_fn step = sh->job.fn;
    void *arg = sh->job.arg;
    sh->job.fn = NULL;
    sh->job.arg = NULL;
    sh->job.key = NULL;
    const bool was = ending_quietly;
    ending_quietly = true;
    step(sh, arg, true);
    ending_quietly = was;
}

// --- output --------------------------------------------------------------------

// The terminal: the channel, with its newline translation. What reaches it is text: every byte
// passes through termtext_filter() first (docs/design/terminal-sink.md), so a file's escape
// sequences, C1 and bidi controls show as '.' and can't drive the terminal. The filter runs
// before "\n" becomes "\r\n", so the CRs added here aren't dropped by it. Deliberate control
// bytes go through shell_term_ctl() instead.
#define TERM_CHUNK 84               // input bytes filtered at a time (<= 87 out)

static void term_send(shell_t *sh, const char *buf, size_t len) {
    if (!sh->io->crlf) {
        sh->io->write(sh->ctx, buf, (int)len);
        return;
    }
    // Translate "\n" to "\r\n" through a buffer, so the channel gets a few large writes (on
    // SSH, each write can become an encrypted packet) rather than one per line and per "\r\n".
    char out[256];
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        if (n + 2 > sizeof(out)) {
            sh->io->write(sh->ctx, out, (int)n);
            n = 0;
        }
        if (buf[i] == '\n')
            out[n++] = '\r';
        out[n++] = buf[i];
    }
    if (n)
        sh->io->write(sh->ctx, out, (int)n);
}

// The terminal part of term_out(), kept out of line: its two buffers then sit on the stack only
// for output that reaches the channel, not once per level of a nested script's line, whose output
// passes through term_out() and route_out() at each level on its way up.
static __attribute__((noinline)) void term_write(shell_t *sh, const char *buf,
                                                size_t len) {
    if (sh->io->plain) {
        if (len) {
            sh->term.at_line_start = buf[len - 1] == '\n';
            sh->io->write(sh->ctx, buf, (int)len);
        }
        return;
    }
    char text[TERM_CHUNK + 3];
    char out[256];
    size_t n = 0;
    while (len) {
        size_t take = len < TERM_CHUNK ? len : TERM_CHUNK;
        size_t got = termtext_filter(&sh->term.tt, (const uint8_t *)buf, take, text);
        buf += take;
        len -= take;
        if (got)
            sh->term.at_line_start = text[got - 1] == '\n';
        // Batched for both kinds of channel, and sent only when full: on SSH each write can
        // become an encrypted packet, so smaller writes cost throughput.
        for (size_t i = 0; i < got; i++) {
            if (n + 2 > sizeof(out)) {
                sh->io->write(sh->ctx, out, (int)n);
                n = 0;
            }
            if (text[i] == '\n' && sh->io->crlf)
                out[n++] = '\r';
            out[n++] = text[i];
        }
    }
    if (n)
        sh->io->write(sh->ctx, out, (int)n);
}

// What is said of a program's line beside its output: the first line of it is kept, safe to show.
static void program_says(shell_t *sh, const char *buf, size_t len) {
    if (!sh->program_says || !sh->program_room)
        return;
    size_t n = strlen(sh->program_says);
    for (size_t i = 0; i < len && n + 1 < sh->program_room; i++) {
        if (buf[i] == '\n') {
            sh->program_room = 0;           // the rest isn't the first line
            return;
        }
        sh->program_says[n++] = (unsigned char)buf[i] < ' ' || buf[i] == 0x7f ? '?' : buf[i];
        sh->program_says[n] = '\0';
    }
}

static void term_out(shell_t *sh, const char *buf, size_t len) {
    if (routed(sh))                 // a script's line: where the script's output goes
        route_out(sh, buf, len, false);
    else if (bg_holds(sh))          // a background job: kept until shown (jobs.md §3.3)
        bg_put(sh, buf, len);
    else if (sh->program_screen)    // it is a program's, whose line this is
        program_says(sh, buf, len);
    else
        term_write(sh, buf, len);
}

void shell_term_flush(shell_t *sh) {
    if (bg_holds(sh))               // the filter's state is the terminal's, not the job's
        return;
    char text[3];
    size_t got = termtext_flush(&sh->term.tt, text);
    if (got) {
        sh->term.at_line_start = false;
        term_send(sh, text, got);
    }
}

// Does what the shell prints now go into the line's pipeline? Not output from outside the line
// (aside), and not the pager's own while it shows a producer that still runs (paging): only the
// producer's steps (capturing) go to the capture then.
static bool to_pipe(const shell_t *sh) {
    const pipeline_t *p = &sh->job.pipe;
    return (piped(sh) || p->sink == PIPE_SINK_CAPTURE) && !p->aside &&
           (!p->paging || p->capturing);
}

// The pipeline behind the command that runs now.
static pipeline_t *own_pipe(shell_t *sh) {
    chain_t *c = sh->job.chain;
    return c && c->cur >= 0 && c->cur < chain_n(c) - 1 ? &c->seg[c->cur] : &sh->job.pipe;
}

// The pipeline whose `2>` takes what is said now, or NULL. Not what the shell says itself: between a line's
// commands, from outside the line, of its files, or in the pager's and watch's frames.
static pipeline_t *err_pipe(shell_t *sh) {
    pipeline_t *p = &sh->job.pipe;
    if (p->aside || p->err_aside || sh->jobs.msg_aside ||
        ((p->paging || p->sink == PIPE_SINK_CAPTURE) && !p->capturing))
        return NULL;
    if (sh->job.chain && sh->job.chain->cur < 0)
        return NULL;
    p = own_pipe(sh);
    return p->err == PIPE_ERR_TERMINAL ? NULL : p;
}

// Everything the shell and its commands print: through the line's pipeline when there is one
// (nothing on screen with `| more`), else to the terminal.
static void write_out(shell_t *sh, const char *buf, size_t len) {
    if (sh->jobs.cur && len)
        sh->jobs.cur->wrote = true;              // not waiting for room (bg_step())
    chain_t *c = sh->job.chain;
    chain_cmd_t *cur = len ? chain_cur(sh) : NULL;
    if (cur)
        cur->wrote = cur->output = true;
    if (c && c->muted && chain_cur(sh))
        return;
    own_pipe(sh)->output |= len > 0;
    if (c && to_ring(sh))       // `c &&`: to_ring() checks it, but the analyzer loses track of it
        pipe_write(&c->seg[c->cur], buf, len);
    else if (to_pipe(sh))
        pipe_write(&sh->job.pipe, buf, len);
    else
        term_out(sh, buf, len);
}

// As shell_eprintf(), for what the shell says itself while a line's command is in place: past its `2>`.
static void __attribute__((format(printf, 2, 3))) own_word(shell_t *sh, const char *fmt, ...);

// What the commands before one that has the screen say: the first of it, in whole lines.
#define HELD_MAX 1024u
static bool holds_words(const shell_t *sh) {
    const chain_t *c = sh->job.chain;
    return c && c->screen && c->aside;
}

static void hold_words(chain_t *c, const char *buf, size_t len) {
    if (!c->held || c->held_lost || len > HELD_MAX - c->held_len) {
        size_t fits = c->held && !c->held_lost ? HELD_MAX - c->held_len : 0;
        while (fits && buf[fits - 1] != '\n')
            fits--;
        len = fits;
        c->held_lost = true;
    }
    if (!len)
        return;
    memcpy(c->held + c->held_len, buf, len);
    c->held_len += len;
}

// The sink of a chain's inner segment: ring[cur]. A ring that can't take it (past
// SHELL_PIPE_MAX) ends the command as failed (binary-pipes.md §2), and the reader sees
// PIPE_IN_FAILED.
static void ring_out(shell_t *sh, const char *buf, size_t len) {
    chain_t *c = sh->job.chain;
    if (!c || c->cur < 0 || c->cur >= c->n - 1)
        return;
    pipe_ring_t *r = &c->ring[c->cur];
    if (pipe_ring_put(r, buf, len))
        return;
    chain_cmd_t *m = &c->cmd[c->cur];
    if (!m->failed)                         // (past the line's `2>&1`, which would bring it back here)
        own_word(sh, "%s: output over %u KB for a pipe\n", m->name,
                 (unsigned)(SHELL_PIPE_MAX / 1024));
    m->failed = m->broken = true;
    c->seg[c->cur].done = true;             // nothing more from it: chain_step() stops it
}

void shell_write(shell_t *sh, const char *buf, size_t len) {
    write_out(sh, buf, len);
}

void shell_term_ctl(shell_t *sh, const char *seq) {
    if (to_ring(sh) || to_pipe(sh) || (sh->job.chain && sh->job.chain->muted && chain_cur(sh)) ||
        bg_holds(sh) || sh->job.route || sh->io->plain)     // a background job, a script's line: no terminal
        return;
    shell_term_flush(sh);
    term_send(sh, seq, strlen(seq));
}

// shell_printf() and shell_eprintf() format into SHELL_PRINTF_MAX bytes: callers print one line
// (or a few short ones) per call, and tools/lint-printf.py keeps format literals well under it.
// Output that doesn't fit is cut so that it still ends in a newline (a prompt never runs on at
// the end of a cut line), and the first cut from each format is logged at debug level, so the
// caller is found in `dmesg` (#650).
#define SHELL_PRINTF_MAX 256

static size_t fit_output(char *buf, int n, const char *fmt) {
    if ((size_t)n < SHELL_PRINTF_MAX)
        return (size_t)n;
    size_t end = SHELL_PRINTF_MAX - 2;      // the last byte kept becomes the newline,
    while (end > 0 && ((unsigned char)buf[end] & 0xC0) == 0x80)
        end--;                              // or the lead byte of a character cut in two
    buf[end] = '\n';
    static const char *logged;              // the last format logged: once per format
    if (fmt != logged) {
        logged = fmt;
        log_msg(SOS_LOG_KERN | SOS_LOG_DEBUG, "shell: output over %d bytes cut: \"%.40s\"",
                SHELL_PRINTF_MAX - 1, fmt);
    }
    return end + 1;
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    char buf[SHELL_PRINTF_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    write_out(sh, buf, fit_output(buf, n, fmt));
}

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    if (sh->jobs.cur && len)
        sh->jobs.cur->wrote = true;
    chain_cmd_t *cur = len ? chain_cur(sh) : NULL;
    if (cur)
        cur->wrote = true;
    if (sh->job.chain && sh->job.chain->muted && chain_cur(sh))
        return;
    pipeline_t *to = err_pipe(sh);
    if (to) {
        const bool output = to->output;
        if (to->err == PIPE_ERR_OUT && to->file_form) {
            if (cur)
                cur->output = true;         // as write_out(): the next command has something to read
            pipe_form_write(to, buf, len);
        } else if (to->err == PIPE_ERR_OUT)
            write_out(sh, buf, len);
        else if (to->err == PIPE_ERR_UNDER)
            to->out(sh, buf, len);          // the terminal, or watch's frame
        else
            pipe_err_write(to, buf, len);
        to->output = output;                // it is none
        return;
    }
    if (routed(sh)) {                       // a script's line: a message of the script's
        route_out(sh, buf, len, true);
        return;
    }
    pipeline_t *p = &sh->job.pipe;
    if (p->sink == PIPE_SINK_PAGER && p->buf && (!p->paging || p->capturing))
        pipe_append(sh, buf, len);          // under `| more`: part of what the pager shows
    else if (p->sink == PIPE_SINK_CAPTURE && p->buf && p->capturing)
        p->out(sh, buf, len);               // watch's line: part of its frame (capture_append())
    else if (holds_words(sh))
        hold_words(sh->job.chain, buf, len);
    else if (sh->program_screen && !bg_holds(sh))
        program_says(sh, buf, len);
    else if (sh->io->write_err && !bg_holds(sh))
        sh->io->write_err(sh->ctx, buf, (int)len);
    else
        term_out(sh, buf, len);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    char buf[SHELL_PRINTF_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    shell_ewrite(sh, buf, fit_output(buf, n, fmt));
}

static void own_word(shell_t *sh, const char *fmt, ...) {
    char buf[SHELL_PRINTF_MAX];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    const bool aside = sh->job.pipe.err_aside;
    sh->job.pipe.err_aside = true;
    shell_ewrite(sh, buf, fit_output(buf, n, fmt));
    sh->job.pipe.err_aside = aside;
}

// The search prompt (docs/design/line-editing-2.md §4.3): "(reverse-i-search)'<query>': ".
#define SEARCH_PROMPT_MAX (sizeof("(failed reverse-i-search)'") - 1 + SHELL_SEARCH_MAX + \
                           sizeof("': "))

static void time_done(shell_t *sh);

// Columns a question's prompt takes on screen: of what the terminal filter makes of it. A script
// chooses the text of sos.input's prompt (#1138), and the filter draws one '.' for invalid UTF-8
// and for a hidden character (termtext.h), whatever width text_columns() would read from the
// bytes. The line editor's wrapping follows this count, so what a wrap at `width` leaves empty is in it.
static size_t prompt_columns(const char *p, unsigned width) {
    termtext_t t = TERMTEXT_INIT;
    char shown[32 + 3];
    size_t cols = 0, len = strlen(p);
    for (size_t i = 0; i < len; i += 32) {
        size_t n = len - i < 32 ? len - i : 32;
        cols = text_end(cols, shown, termtext_filter(&t, (const uint8_t *)p + i, n, shown), width);
    }
    return cols;
}

_Static_assert(SHELL_PROMPT_MAX == SHELL_USER_MAX + 1 + CONFIG_HOSTNAME_MAX + 2 + 1,
               "a prompt holds the whole of a user's name and the hostname");

const char *shell_prompt(const shell_t *sh, char buf[SHELL_PROMPT_MAX]) {
    // Who logged in, the mark too: a message can draw it while a background job is in place.
    const bool login_root = sh->io && shell_user_is_root(shell_login_uid(sh));
    snprintf(buf, SHELL_PROMPT_MAX, "%s%s%s%s", shell_login_user(sh), shell_login_user(sh)[0] ? "@" : "",
             settings()->hostname, login_root ? "# " : "> ");
    return buf;
}

// Nothing of the foreground's line is left: what comes next is the login's. While a background job is
// stepped, sh->job is that job's, which keeps its flag.
static void not_elevated(shell_t *sh) {
    (sh->jobs.fg ? sh->jobs.fg : &sh->job)->elevated = false;
}

static void prompt_draw(shell_t *sh) {
    shell_term_flush(sh);       // a command that ended on half a character
    time_done(sh);              // `time <line>`: the line has ended (#1001)
    if (sh->io->plain || (sh->one_line && !sh->ask.fn))
        return;
    const unsigned width = edit_width(sh);
    char own[SHELL_PROMPT_MAX];
    const char *p = sh->ask.fn ? sh->ask.prompt : shell_prompt(sh, own);
    if (sh->hist.search.on) {   // written straight out: no copy of the query in a printf buffer
        char sp[SEARCH_PROMPT_MAX];
        int n = snprintf(sp, sizeof(sp), "(%sreverse-i-search)'%.*s': ",
                         sh->hist.search.failed ? "failed " : "", (int)sh->hist.search.q_len,
                         sh->hist.search.q);
        size_t len = n < 0 ? 0 : (size_t)n < sizeof(sp) ? (size_t)n : sizeof(sp) - 1;
        write_out(sh, sp, len);
        sh->shown.prompt_cols = (unsigned)text_end(0, sp, len, width);
        wipe(sp, sizeof(sp));   // the query is typed text
    } else {
        if (sh->ask.fn && sh->ask.here)
            sh->ask.here = false;           // the command printed it: from now on it is ours to draw
        else
            shell_printf(sh, "%s", p);
        sh->shown.prompt_cols = (unsigned)prompt_columns(p, width);
    }
    sh->hist.search.dirty = false;   // the prompt on screen is the current one
    shown_forget(sh);           // after the prompt: nothing of the line shown yet
    sh->shown.width = width;
    // A prompt wider than the terminal leaves the cursor below its first row, where erasing it
    // starts (a prompt that ends at the margin: still on that row).
    if (!no_terminal(sh) && sh->shown.width && sh->shown.prompt_cols)
        sh->shown.row = (sh->shown.prompt_cols - 1) / sh->shown.width;
}

static shell_job_fn fg_job(const shell_t *sh);
static void stash(shell_t *sh, const char *buf, size_t n);
static int input_read(shell_t *sh, bool ahead, char *buf, int len);

// --- a line of several parts, `a && b || c; d` (docs/design/shell-operators.md) ----------------------

// What of the line hasn't run. The part that runs is in shell_t.line, as a line of its own.
struct shell_list {
    words_op_t op;              // the operator before the rest
    size_t at;                  // where the rest starts
    bool later;                 // the part that runs isn't the first
    bool asked;                 // it has asked something
    bool ctrl_c;                // the last key a part got that reads its own keys was Ctrl-C; or one of a pass's, if
                                // that ends the program (shell_raw_ctrl_c_first())
    bool dropped;               // shell_drop_rest(): whatever keys come after it
    bool pass;                  // no key of this pass has come yet
    char text[SHELL_LINE_MAX + 1];
};

// The rest of the line doesn't run.
static void list_end(shell_t *sh) {
    if (sh->list)
        wipe(sh->list->text, sizeof(sh->list->text));
    heap_release(HEAP_SHELL, sh->list);
    sh->list = NULL;
}

static void list_key(shell_t *sh, int key) {
    if (sh->list) {
        sh->list->ctrl_c = key == 0x03 || (sh->job.ctrl_c_first && sh->list->ctrl_c && !sh->list->pass);
        sh->list->pass = false;
    }
}

// Between two parts: the next one runs with the next pass.
static bool list_waiting(const shell_t *sh) {
    return sh->list && !fg_job(sh) && !sh->ask.fn && !sh->root_line;
}

static bool fg_running(const shell_t *sh) {
    return fg_job(sh) != NULL || list_waiting(sh);
}

// As words_part(), for a line typed at the prompt: with an `&` at its end, what follows the last `;` is one
// part. It goes to the background as a whole.
static words_op_t typed_part(const char *line, size_t from, size_t *end, size_t *next) {
    const words_op_t op = words_part(line, from, end, next);
    if ((op != WORDS_AND && op != WORDS_OR) || !shell_line_amp(line))
        return op;
    size_t e = *end, at = *next;
    words_op_t o = op;
    while (o == WORDS_AND || o == WORDS_OR)
        o = words_part(line, at, &e, &at);
    if (o == WORDS_SEMI)
        return op;
    *end = *next = strlen(line);
    return WORDS_LAST;
}

// The part that runs next after one that `failed`: past those whose operator says no. False: none.
static bool list_find(const struct shell_list *l, bool failed, words_op_t *op, size_t *at) {
    *op = l->op;
    *at = l->at;
    while (*op != WORDS_LAST && l->text[*at + strspn(l->text + *at, " ")]) {
        if (*op == WORDS_SEMI || (*op == WORDS_OR) == failed)
            return true;
        size_t end;
        *op = typed_part(l->text, *at, &end, at);
    }
    return false;
}

// Does another part run once this one, which has ended, is done with?
static bool list_next(const shell_t *sh) {
    words_op_t op;
    size_t at;
    return sh->list && !sh->ask.fn && !sh->job.misused && list_find(sh->list, sh->job.status != SHELL_OK, &op, &at);
}

// What of the line is left, for a message. "": nothing.
static const char *list_rest(const shell_t *sh) {
    const char *rest = sh->list && sh->list->op != WORDS_LAST ? sh->list->text + sh->list->at : "";
    return rest + strspn(rest, " ");
}

// A part has ended, or asks. True: another one follows, and no prompt comes between them.
static bool list_goes_on(shell_t *sh) {
    struct shell_list *l = sh->list;
    if (l->ctrl_c || l->dropped) {      // it ended `watch`, a password's check, ...
        list_end(sh);
        return false;
    }
    if (sh->ask.fn) {
        if (l->later && !l->asked) {    // typed while the parts before it ran: no answer to this
            shell_input_fresh(sh);
            sh->in.cut = true;
            loop_due_now();
        }
        l->asked = true;
        return false;
    }
    if (sh->root_line)
        return true;
    words_op_t op;
    size_t at;
    if (sh->job.misused) {              // a word SOS doesn't have: what follows was written for another shell
        if (list_find(l, true, &op, &at))
            shell_eprintf(sh, "not run: %s\n", l->text + at + strspn(l->text + at, " "));
        list_end(sh);
        return false;
    }
    if (!list_find(l, sh->job.status != SHELL_OK, &op, &at)) {
        list_end(sh);
        return false;
    }
    l->op = op;
    l->at = at;
    shell_term_flush(sh);
    time_done(sh);
    not_elevated(sh);
    loop_due_now();
    return true;
}

// What was typed behind the line waits for its last part.
static bool list_keeps(shell_t *sh, const char *buf, size_t n) {
    if (!list_waiting(sh))
        return false;
    stash(sh, buf, n);
    return true;
}

// The line has ended, or left only a question (which has its own flag): the prompt. A message that
// draws it again while a command starts isn't the line's end: shell_show_input() only draws.
// The line has ended: a command that asked something left the place of its messages open (pipe_release()).
static void line_ignored(shell_t *sh, char *answer, void *arg);

static void line_over(shell_t *sh) {
    const bool asks = sh->ask.fn && sh->ask.fn != line_ignored;     // ("Enter goes on" is no command's)
    if (sh->job.pipe.pending && !sh->job.fn && !asks && !sh->jobs.cur)
        pipe_finish(sh);
}

static void prompt(shell_t *sh) {
    line_over(sh);
    if (sh->list && list_goes_on(sh))
        return;
    not_elevated(sh);
    prompt_draw(sh);
}

// The question the calls after shell_ask() refine: a background job's, kept in its entry for
// `fg`, or the foreground's.
static shell_question_t *asked(shell_t *sh) {
    return sh->jobs.cur ? &sh->jobs.cur->ask : &sh->ask;
}

void shell_ask(shell_t *sh, const char *ask_prompt, bool secret, shell_answer_fn answer, void *arg) {
    // A background job asks: kept in its entry for `fg`, never the foreground's (jobs.md §3.4).
    bool bg = sh->jobs.cur && !sh->jobs.msg_aside;
    shell_question_t *q = bg ? &sh->jobs.cur->ask : &sh->ask;
    // Whose line asks: the one in place, or the foreground's, set aside.
    const shell_job_t *by = !bg && sh->jobs.fg ? sh->jobs.fg : &sh->job;
    *q = (shell_question_t){.fn = answer, .arg = arg, .prompt = ask_prompt, .secret = secret,
                              .elevated = by->elevated,
                              .started_us = sh->answering_us ? sh->answering_us : shell_now_us()};
    sh->last_input_us = shell_now_us();     // a question just posed has not been idle yet
}

// The three ways a question's answer is completed (shell.h); never for a secret question.
static void ask_complete(shell_t *sh, shell_ask_complete_fn complete, bool words,
                         const char *chars) {
    shell_question_t *q = asked(sh);
    if (q->fn && !q->secret) {
        q->complete = complete;
        q->words = words;
        q->chars = chars;
    }
}

void shell_ask_complete(shell_t *sh, shell_ask_complete_fn complete) {
    ask_complete(sh, complete, false, NULL);
}

void shell_ask_complete_words(shell_t *sh, shell_ask_complete_fn complete) {
    ask_complete(sh, complete, true, NULL);
}

void shell_ask_complete_chars(shell_t *sh, shell_ask_complete_fn complete, const char *chars) {
    ask_complete(sh, complete, true, chars);
}

void shell_ask_history(shell_t *sh, char *buf, size_t size) {
    shell_question_t *q = asked(sh);
    if (q->fn && !q->secret && buf && size) {
        q->hist = buf;
        q->hist_size = size;
    }
}

char shell_eof[] = "";

void shell_ask_eof(shell_t *sh, const char *ask_prompt, shell_answer_fn answer, void *arg) {
    shell_ask(sh, ask_prompt, false, answer, arg);
    asked(sh)->eof = true;
}

// At a line's start the text of a question isn't there any more: `fg`'s line or a message came after it.
static void ask_here_check(shell_t *sh) {
    if (sh->term.at_line_start && sh->ask.prompt && sh->ask.prompt[0])
        sh->ask.here = false;
}

void shell_ask_here(shell_t *sh) {
    if (asked(sh)->fn)
        asked(sh)->here = true;
    if (!sh->jobs.cur)                  // a background job's: when `fg` poses it, its output shown
        ask_here_check(sh);
}

static void wipe(void *p, size_t n) {
    volatile char *v = p;
    for (size_t i = 0; i < n; i++)
        v[i] = 0;
}

void shell_clear_history(shell_t *sh) {
    // The last line's copy for the pager's row and the messages: kept while its command runs.
    if (!sh->job.fn && !sh->ask.fn && !sh->job.chain)
        wipe(sh->job.pipe.name, sizeof(sh->job.pipe.name));
    lineedit_wipe_kill(&sh->le);        // the kill buffer goes with the history
    wipe(&sh->hist, sizeof(sh->hist));  // the commands, the draft, a search: query, last, the lot
    sh->hist.pos = sh->hist.search.entry = -1;
}

void shell_discard_input(shell_t *sh) {
    lineedit_wipe(&sh->le);
    wipe(sh->line, sizeof(sh->line));
    wipe(sh->ahead.buf, sizeof(sh->ahead.buf));
    pend_drop(sh);
    shown_forget(sh);
    shell_clear_history(sh);
    sh->job.status = sh->job.before = SHELL_OK;     // $?: not for who logs in next
    sh->ahead.len = 0;
    sh->ahead.lost = false;
    wipe(sh->in.typed, sizeof(sh->in.typed));
    sh->in.typed_n = 0;
    sh->in.rest_n = 0;                  // not said to who logs in next; what still comes is dropped all the same
    sh->in.last_was_cr = false;
    sh->in.keys = (keys_t)KEYS_INIT;
    sh->in.tab_pressed = false;
    sh->term.redraw = sh->term.redraw_held = false;
}

static void history_edited(shell_t *sh);
static void search_end(shell_t *sh, bool redraw);
static void draft_wipe(shell_t *sh);

// The question of a part of `a && b &` waits as its job's own (list_answer()): the part's, or `q` itself. And
// one that goes with nobody's answer takes the job with it.
static const shell_question_t *part_question(const shell_question_t *q);
static void question_clear(shell_question_t *q);

void shell_cancel_question(shell_t *sh) {
    if (sh->ask.hist) {                 // nothing may point into its history after
        if (sh->hist.search.on)
            search_end(sh, false);
        history_edited(sh);
    }
    if (sh->ask.secret) {                   // a half-typed secret must not become a command
        lineedit_clear(&sh->le);
        pend_drop(sh);
    }
    question_clear(&sh->ask);
}

// Hand question `q`, taken from where it waited, its answer. The callback acts as whoever asked, not as
// the line in place now (a stopped job's question is cancelled while the foreground's line runs): the
// line's flag comes back after it, unless the callback started a job, which is the question's.
static void answer_give(shell_t *sh, const shell_question_t *q, char *answer) {
    const shell_job_fn job = sh->job.fn;
    void *const job_arg = sh->job.arg;
    const uint8_t was = sh->job.elevated;
    sh->job.elevated = q->elevated;
    sh->answering_us = q->started_us;
    q->fn(sh, answer, q->arg);
    sh->answering_us = 0;
    if (!sh->job.fn || (sh->job.fn == job && sh->job.arg == job_arg))
        sh->job.elevated = was;
}

// Take the pending question, if any, and hand it the answer (NULL = cancelled).
static bool answer_question(shell_t *sh, char *answer) {
    const shell_question_t q = sh->ask;
    if (!q.fn)
        return false;
    sh->ask = (shell_question_t){0};    // cleared first: the callback may ask the next question
    meter_id_t was = meter_enter(sh->job.meter, shell_now_us());
    answer_give(sh, &q, answer);
    meter_leave(was, shell_now_us());
    return true;
}

// While a script's line runs: the context of the job typed at the prompt (the outermost script,
// or the pager stepping it), parked under the lines; NULL when no script's line runs.
static const shell_job_t *outermost(const shell_t *sh) {
    const shell_sub_t *s = sh->job.route;
    if (!s)
        return NULL;
    while (s->outer.route)
        s = s->outer.route;
    return &s->outer;
}

// The foreground job while a background one is stepped (its context set aside), or while a
// script's line runs (the script's), else the job.
static shell_job_fn fg_job(const shell_t *sh) {
    const shell_job_t *o = outermost(sh);
    return sh->jobs.fg ? sh->jobs.fg->fn : o ? o->fn : sh->job.fn;
}

void shell_hide_input(shell_t *sh) {
    if (!sh->io || shell_screen_held(sh))       // full-screen program, or `| more`: nothing shown
        return;
    if (sh->jobs.cur) {                              // during a background step: a message from
        sh->jobs.msg_aside = true;                   // outside goes to the terminal, not the job's
        sh->job.pipe.aside = true;                  // ring, and past its filters
    } else {                                    // what follows isn't the command's: no
        sh->job.pipe.aside = staged(sh) || sh->job.route;    // filters, nor the script's output
    }
    if (fg_running(sh)) {                       // job output on screen: don't erase it
        if (!sh->term.at_line_start)
            write_out(sh, "\n", 1);
        return;
    }
    if (sh->term.redraw_held)                        // Ctrl-L's wait: nothing of it drawn yet
        return;
    shell_term_flush(sh);
    edit_erase(sh, raw_emit);                   // to the prompt's first row, erased
}

void shell_show_input(shell_t *sh) {
    if (!sh->io)
        return;
    // No prompt while a job runs, or Ctrl-L waits (drawn below the message when it ends). During
    // a background step the prompt and line are drawn before the job's own routing comes back.
    if (!fg_running(sh) && !sh->term.redraw_held) {
        prompt_draw(sh);
        shell_term_flush(sh);
        edit_draw(sh, raw_emit);                // the line, the cursor where it was
    }
    sh->job.pipe.aside = false;                     // the command's output is filtered again
    sh->jobs.msg_aside = false;
}

static unsigned bg_count(const shell_t *sh);

bool shell_jobs_warn(shell_t *sh, const char *who, const char *rest) {
    unsigned n = bg_count(sh);
    if (!n || (sh->jobs.warned_by && !strcmp(sh->jobs.warned_by, who) &&
               sh->lines == sh->jobs.warned + 1))
        return false;
    sh->jobs.warned = sh->lines;
    sh->jobs.warned_by = who;
    shell_eprintf(sh, "%s: %u background job%s ('jobs'): %s again to end %s%s\n", who, n,
                  n == 1 ? "" : "s", who, n == 1 ? "it" : "them", rest);
    shell_job_failed(sh);
    return true;
}

// With background jobs (§3.4, the Reviewer's decision of 2026-12-02, as Linux shells do): the
// first logout says so and doesn't end the session; a second one in a row ends the jobs and the
// session. A dropped connection detaches instead (ssh-detach.md). The console's logout locks it
// and ends nothing: its jobs go on behind the lock (§3.7).
void shell_logout(shell_t *sh) {
    if (sh->job.chain || to_pipe(sh)) {    // the screen is the line's: refused before anything ends
        shell_eprintf(sh, "logout: not in a pipeline\n");
        shell_job_failed(sh);
        return;
    }
    bool jobs = sh->io->logout && !sh->io->console && bg_count(sh);
    if (jobs && shell_jobs_warn(sh, "logout", ", or drop the connection to detach"))
        return;
    if (jobs)
        shell_end_background(sh, "the session ended");
    if (sh->io->logout) {
        shell_sudo_forget(sh);              // first of all: the console's lines go on
        list_end(sh);
        sh->io->logout(sh->ctx);
        if (!sh->io->console)           // the session is over: nothing typed or pasted behind it
            shell_input_fresh(sh);      // runs. The console's goes on, to the lock's question
    } else {
        shell_eprintf(sh, "logout: the %s session can't be ended\n", sh->io->name);
        shell_job_failed(sh);
    }
}

// --- history (Up/Down): the command history, or a question's own (shell_ask_history) ---------

// A history's storage: entries oldest first, each non-empty and ending in '\0'; `len` bytes used.
typedef struct {
    char *buf;
    size_t size;
    size_t len;
} hist_t;

static hist_t hist_commands(shell_t *sh) {
    hist_t h = {sh->hist.buf, sizeof(sh->hist.buf), sh->hist.len};
    return h;
}

// The history Up/Down and Ctrl-R work on now: at a question, its own (none if it has none). A
// question's buffer keeps no length: entries are never empty, so the used part ends at the
// first '\0' an entry would start with (the rest is zero, or wiped when dropped).
static hist_t hist_now(shell_t *sh) {
    if (!sh->ask.fn)
        return hist_commands(sh);
    hist_t h = {sh->ask.hist, sh->ask.hist ? sh->ask.hist_size : 0, 0};
    while (h.len < h.size && h.buf[h.len])
        h.len += strnlen(h.buf + h.len, h.size - h.len) + 1;
    if (h.len > h.size)
        h.len = h.size;                 // a last entry without its '\0': not counted below
    return h;
}

// Remember a line, unless it repeats the newest one. The oldest entries make room.
static void hist_add(hist_t *h, const char *line) {
    size_t n = strlen(line) + 1;
    if (n == 1 || n > h->size)
        return;                         // empty, or longer than the whole history
    if (h->len) {                       // the newest entry starts after the '\0' before its own
        size_t start = h->len - 1;
        while (start > 0 && h->buf[start - 1] != '\0')
            start--;
        if (!strcmp(h->buf + start, line))
            return;
    }
    size_t drop = 0;
    while (h->len - drop + n > h->size)
        drop += strlen(h->buf + drop) + 1;
    if (drop) {
        memmove(h->buf, h->buf + drop, h->len - drop);
        h->len -= drop;
        wipe(h->buf + h->len, drop);
    }
    memcpy(h->buf + h->len, line, n);
    h->len += n;
}

static void history_add(shell_t *sh, const char *cmd) {
    hist_t h = hist_commands(sh);
    hist_add(&h, cmd);
    sh->hist.len = h.len;
}

static int hist_count(const char *buf, size_t len) {
    int count = 0;
    for (size_t i = 0; i < len; i++)
        count += buf[i] == '\0';
    return count;
}

// The entry `back` places before the newest (0 = the newest).
static const char *hist_entry(const char *buf, size_t len, int back) {
    if (!buf)                               // no history yet
        return "";
    int index = hist_count(buf, len) - 1 - back;
    const char *p = buf;
    while (index-- > 0)
        p += strlen(p) + 1;
    return p;
}

// The same in the history Up/Down and Ctrl-R work on now (hist_now()).
static int history_count(shell_t *sh) {
    hist_t h = hist_now(sh);
    return hist_count(h.buf, h.len);
}

static const char *history_entry(shell_t *sh, int back) {
    hist_t h = hist_now(sh);
    return hist_entry(h.buf, h.len, back);
}

// The line is being changed by hand (or entered): a recalled line becomes ordinary input, and
// the next Up starts again from the newest command.
static void history_edited(shell_t *sh) {
    if (sh->hist.pos < 0)
        return;
    sh->hist.pos = -1;
    wipe(sh->hist.draft, sh->hist.draft_len);
    sh->hist.draft_len = 0;
}

// Put text in place of the line being typed, and redraw it.
static void line_replace(shell_t *sh, const char *text, size_t len) {
    shell_hide_input(sh);
    lineedit_set(&sh->le, text, len);       // the cursor at the end
    shell_show_input(sh);
}

// Up: the previous command (the line being typed is kept for Down). Down: the next one, and
// after the newest, the line that was being typed.
static void history_key(shell_t *sh, int key) {
    if (sh->ask.fn && !sh->ask.hist)    // a question without its own: answers aren't commands
        return;
    if (key == KEY_UP) {
        if (sh->hist.pos + 1 >= history_count(sh))
            return;
        if (sh->hist.pos < 0) {
            memcpy(sh->hist.draft, sh->le.text, sh->le.len);
            sh->hist.draft_len = sh->le.len;
        }
        sh->hist.pos++;
        const char *e = history_entry(sh, sh->hist.pos);
        line_replace(sh, e, strlen(e));
    } else if (key == KEY_DOWN) {
        if (sh->hist.pos < 0)
            return;
        sh->hist.pos--;
        if (sh->hist.pos < 0) {
            line_replace(sh, sh->hist.draft, sh->hist.draft_len);
            wipe(sh->hist.draft, sh->hist.draft_len);
            sh->hist.draft_len = 0;
        } else {
            const char *e = history_entry(sh, sh->hist.pos);
            line_replace(sh, e, strlen(e));
        }
    }
}

// --- `| more` while the producer runs ---------------------------------------------------------

// Should the pager take over a `| more` line now? Its producer is a job (not a full-screen
// program, nothing asked) that still runs, and it has given the first output.
static bool page_now(const shell_t *sh) {
    const pipeline_t *p = &sh->job.pipe;
    return p->pending && p->sink == PIPE_SINK_PAGER && !p->paging && !p->page_later &&
           !p->done && p->len > 0 && sh->job.fn && !sh->job.key && !sh->ask.fn;
}

// Hand the screen to the pager, which steps the producer itself from now on (shell_pipe_feed):
// the producer's job is kept in the pipeline and the pager's becomes the shell's. Input typed
// meanwhile was meant for the shell, not keys for the pager: it goes. If the pager can't start,
// the line is paged when the producer ends, as before.
static void page_early(shell_t *sh) {
    pipeline_t *p = &sh->job.pipe;
    p->prod = sh->job.fn;
    p->prod_arg = sh->job.arg;
    sh->job.fn = NULL;
    sh->job.arg = NULL;
    p->paging = true;                       // from here the pager's output reaches the screen
    wipe(sh->ahead.buf, sh->ahead.len);
    sh->ahead.len = 0;
    sh->ahead.lost = false;
    if (shell_page_growing(sh, p->name, p->buf, p->len))
        return;
    p->paging = false;                      // it said why; the producer runs on, captured
    sh->job.fn = p->prod;
    sh->job.arg = p->prod_arg;
    p->prod = NULL;
    p->prod_arg = NULL;
    p->page_later = true;
}

// Invariant for job authors: a producer's step must not end the session (shell_end) or start a
// job of its own (shell_run_job, shell_run_raw) while it is paged; it may ask a question. The
// session's end re-enters the step through the pager's cancel, and a new job would replace the
// pager's with the terminal left in the alternate screen. No producer does either today.
shell_fed_t shell_pipe_feed(shell_t *sh, shell_feed_t how, char **text, size_t *len) {
    pipeline_t *p = &sh->job.pipe;
    *text = NULL;
    *len = 0;
    if (!p->paging || !p->prod)             // can't happen: no producer under a pager
        return SHELL_FED_GONE;
    shell_job_fn step = p->prod;
    void *arg = p->prod_arg;
    bool more = false;
    if (how == SHELL_FEED_QUIT && pipe_drain(p)) {
        // q over a file stage: the pager leaves, its capture goes, and the producer runs on into
        // the file as the shell's job (poll_raw() starts it once the pager is gone).
        heap_release(HEAP_EDIT, p->buf);
        p->buf = NULL;
        p->len = p->cap = 0;
        p->sink = PIPE_SINK_TERMINAL;
        p->out = term_out;
        p->drain = true;            // `paging` stays set until the pager has gone: what it writes
        return SHELL_FED_GONE;      // on its way out is the screen's, not the line's
    }
    if (how == SHELL_FEED_QUIT)
        how = SHELL_FEED_CANCEL;
    p->capturing = true;
    shell_wait_t keep = sh->job.wait;       // the producer's wait isn't the pager's: it is fed
    if (how == SHELL_FEED_STEP) {           // every step of the pager, as before
        more = step(sh, arg, false);
        if (more && p->done && !sh->ask.fn) {   // head has its lines, or the capture is full:
            pipe_lost(p);
            step(sh, arg, true);                // ended silently
            more = false;
        }
    } else {
        step(sh, arg, true);
    }
    sh->job.wait = keep;
    p->capturing = false;
    if (how == SHELL_FEED_STOP) {           // Ctrl-C: the rest of the line doesn't run, and a tee's file is cut
        list_end(sh);
        p->broken = true;
    }
    if (how == SHELL_FEED_CANCEL) {
        pipe_drop(sh);
        return SHELL_FED_GONE;
    }
    if (sh->ask.fn) {                       // it asks: not a thing to page; the shell shows the
        p->prod = more ? step : NULL;       // text and the question once the pager has left,
        p->prod_arg = more ? arg : NULL;    // and resumes the producer if it still runs
        p->released = true;
        return SHELL_FED_GONE;
    }
    if (more) {
        *text = p->buf;
        *len = p->len;
        return SHELL_FED_MORE;
    }
    p->capturing = true;                    // what a tee's end says of its file is read in the pager
    *text = pipe_complete(sh, len);
    return SHELL_FED_DONE;
}

// The pager has left because its producer asked a question: the text so far goes to the
// screen, and a producer that still runs is the shell's job again (the question is asked when it
// ends, as for any job that asks).
static void pipe_resume(shell_t *sh) {
    shell_job_fn prod = sh->job.pipe.prod;
    void *arg = sh->job.pipe.prod_arg;
    pipe_release(sh);
    if (prod)
        shell_run_job(sh, prod, arg);
}

// --- running a script by its name (byname.h, docs/design/run-by-name.md) ---------------------

// What the lookup said of `argv[0]`, with a refusal said and the line marked failed. Its own
// frame, the path and the refusal's words, gone before the line runs.
static __attribute__((noinline)) byname_kind_t byname_look(shell_t *sh, int argc, char **argv,
                                                           char *path, size_t size,
                                                           script_opts_t *opts) {
    char msg[BYNAME_MSG_MAX];
    byname_kind_t kind = shell_byname(sh, argv[0], argc - 1, path, size, opts, msg,
                                      sizeof(msg));
    if (kind == BYNAME_REFUSED) {
        shell_eprintf(sh, "%s\n", msg);
        shell_job_failed(sh);
    }
    return kind;
}

// shell_execute() found no command named argv[0]: run it as a script found by that name, if there
// is one. False when there is none (the caller says "unknown command"); true when it ran, or when
// it was refused after saying why. The line becomes `native <path> <words>` or `sh <path>`, and goes
// through shell_execute() again, so every rule of those commands holds. Its own frame, entered
// only for a word no table knows: the rewritten words are not on the stack of every command's
// start (#918).
static __attribute__((noinline)) bool byname_run(shell_t *sh, int argc, char **argv) {
    if (argc < 1 || !argv[0])
        return false;
    char path[BYNAME_PATH_MAX];
    byname_kind_t kind = byname_look(sh, argc, argv, path, sizeof(path), NULL);
    if (kind == BYNAME_NOT)
        return false;
    if (kind == BYNAME_REFUSED)
        return true;
    if (kind == BYNAME_LUA) {
        shell_eprintf(sh, "%.32s: a Lua script, and " NO_LUA "\n", argv[0]);
        shell_job_failed(sh);
        return true;
    }
    char runner[8];
    snprintf(runner, sizeof(runner), "%s", byname_runner(kind));
    // The handlers keep none of the words: gone after the start.
    char **v = (char **)heap_alloc(HEAP_SHELL, ((size_t)argc + 2) * sizeof(*v));
    if (!v) {
        shell_eprintf(sh, "%.32s: out of memory\n", argv[0]);
        shell_job_failed(sh);
        return true;
    }
    int n = 0;
    v[n++] = runner;
    v[n++] = path;
    if (byname_is_app(kind)) {                  // a shell script has been told it takes no words
        for (int i = 1; i < argc; i++)
            v[n++] = argv[i];
    }
    v[n] = NULL;
    sh->by_name = kind == BYNAME_NATIVE;        // for native_command() in this one call: files/maystart.h
    bool known = shell_execute(sh, n, v);
    sh->by_name = false;                        // refused before it got there: not the next line's
    if (!known) {                               // a build without native programs
        shell_eprintf(sh, "%.32s: %s isn't a command in this build\n", argv[0], runner);
        shell_job_failed(sh);
    }
    heap_release(HEAP_SHELL, (void *)v);
    return true;
}

// shell_execute(), and for a word no table knows, a script by that name. Built-in commands always
// win: the lookup happens only where "unknown command" would be said. False when neither knows the
// word: the caller says so on the terminal.
static bool execute(shell_t *sh, int argc, char **argv) {
    return shell_execute(sh, argc, argv) || byname_run(sh, argc, argv);
}

__attribute__((weak)) bool shell_byname_which(shell_t *sh, const char *word, char *out, size_t size) {
    (void)sh, (void)word;
    if (out && size)
        snprintf(out, size, "not found");
    return false;
}

__attribute__((weak)) bool shell_byname_app(shell_t *sh, const char *word, bool root, shell_tab_fn use, void *arg) {
    (void)sh, (void)word, (void)root, (void)use, (void)arg;
    return false;
}

__attribute__((weak)) size_t shell_byname_names(shell_t *sh, const char *prefix, size_t limit,
                                                byname_name_fn fn, void *arg, bool *more) {
    (void)sh, (void)prefix, (void)limit, (void)fn, (void)arg;
    if (more)
        *more = false;
    return 0;
}

bool shell_is_builtin(const char *name) {
    for (const shell_cmd_t *const *t = shell_all_tables(); t && *t; t++)
        for (const shell_cmd_t *c = *t; c->name; c++)
            if (!strcmp(c->name, name))
                return true;
    return false;
}

__attribute__((weak)) byname_kind_t shell_byname(shell_t *sh, const char *word, int nwords,
                                                 char *path, size_t psize, script_opts_t *opts,
                                                 char *msg, size_t msize) {
    (void)sh, (void)word, (void)nwords, (void)path, (void)psize, (void)opts, (void)msg, (void)msize;
    return BYNAME_NOT;
}

// --- `watch`'s inner line (#718) ------------------------------------------------------------

// The capture sink: a fixed block; once full the command has given a screen's worth and is ended
// as head ends it (unless a file stage before it takes the stream on).
static void capture_append(shell_t *sh, const char *buf, size_t len) {
    pipeline_t *p = &sh->job.pipe;
    if (p->cut)
        return;
    if (len > p->cap - p->len) {
        len = p->cap - p->len;
        p->cut = true;
        p->done = !pipe_writes_file(p);
    }
    memcpy(p->buf + p->len, buf, len);
    p->len += len;
}

bool shell_line_amp(const char *text) {
    size_t len = strlen(text);
    while (len && text[len - 1] == ' ')
        len--;
    return len && text[len - 1] == '&' && (len == 1 || text[len - 2] == ' ');
}

// Does this command run only at the prompt? By its flag, and `kill %<n>`, which is about this shell's jobs: the rest of
// `kill` isn't. `cmd`: its name and the words after it, up to a NULL.
static bool prompt_only(unsigned flags, char *const *cmd) {
    bool job = false;
    if (!strcmp(cmd[0], "kill"))
        for (int i = 1; cmd[i] && !job; i++)    // `kill -9 %1` too
            job = cmd[i][0] == '%';
    return (flags & SHELL_SCREEN) || job;
}

const char *shell_capture_refused(shell_t *sh, const words_t *w) {
    (void)sh;
    static char why[64];
    for (int i = 0; i < w->n; i++) {
        if (i && w->kind[i - 1] != WORD_PIPE)
            continue;
        const char *name = w->v[i];
        // All the tables, whatever the console's lock: watch goes on behind it (#701).
        if (!name || !prompt_only(flags_in(shell_all_tables(), name), w->v + i))
            continue;
        if (!strcmp(name, "more"))          // captured, it prints the text
            continue;
        if (!strcmp(name, "jobs") && !w->v[i + 1])  // the plain list only reads the table
            continue;
        bool jobs = !strcmp(name, "jobs") || !strcmp(name, "kill");    // with an argument: `jobs -o %1`, `kill %1`
        snprintf(why, sizeof(why), "%s%s%.12s can't be watched: it runs only at the prompt", name,
                 jobs ? " " : "", jobs ? w->v[i + 1] : "");
        return why;
    }
    return NULL;
}

// The line's own question is dropped: it hears NULL, as Ctrl-C gives it, so its owner frees what
// it holds (as for a script's line, sub_settle(); #731). The shell's job is set aside meanwhile:
// a job the callback starts is ended, never put in its place.
static void unask_aside(shell_t *sh) {
    shell_job_fn job = sh->job.fn;
    void *arg = sh->job.arg;
    shell_key_fn key = sh->job.key;
    const uint8_t elevated = sh->job.elevated;
    sh->job.fn = NULL;
    sh->job.arg = NULL;
    sh->job.key = NULL;
    for (int i = 0; i < 4 && sh->ask.fn; i++)
        answer_question(sh, NULL);
    shell_cancel_question(sh);
    if (sh->job.fn) {
        shell_job_fn step = sh->job.fn;
        sh->job.fn = NULL;
        sh->job.key = NULL;
        step(sh, sh->job.arg, true);
    }
    sh->job.fn = job;
    sh->job.arg = arg;
    sh->job.key = key;
    sh->job.elevated = elevated;
}

// The captured line asked a question: unask_aside(), with what the callback says going to the
// capture, dropped after.
static void capture_unask(shell_t *sh) {
    bool capturing = sh->job.pipe.capturing;
    sh->job.pipe.capturing = true;
    unask_aside(sh);
    sh->job.pipe.capturing = capturing;
}

// The caller's job, put aside while a capture's entry or step runs (and put back after), so that
// a job the entry or step starts is told apart from it: shell_run_job() and shell_run_raw()
// overwrite sh->job, and the host's own job must not be lost to them. Its `failed` goes too: a
// captured job's failure (shell_job_failed()) is the capture's (pipe.failed), and must not make
// the host's own line end "(failed)". Its wait is the host's, not the command's.
typedef struct {
    shell_job_fn fn;
    void *arg;
    shell_key_fn key;
    bool failed, misused;
    unsigned char status;
    uint8_t elevated;                   // the capture's command is the same line's
    shell_wait_t wait;
} host_job_t;

static host_job_t host_aside(shell_t *sh) {
    host_job_t h = {sh->job.fn, sh->job.arg, sh->job.key, sh->job.failed, sh->job.misused, sh->job.status, sh->job.elevated,
                    sh->job.wait};
    sh->job.fn = NULL;
    sh->job.arg = NULL;
    sh->job.key = NULL;
    sh->job.failed = sh->job.misused = false;
    sh->job.status = SHELL_OK;
    return h;
}

static void host_back(shell_t *sh, host_job_t h) {
    sh->job.fn = h.fn;
    sh->job.arg = h.arg;
    sh->job.key = h.key;
    sh->job.failed = h.failed;
    sh->job.misused = h.misused;
    sh->job.status = h.status;
    sh->job.elevated = h.elevated;
    sh->job.wait = h.wait;
}

// End a job of the capture that will not be stepped again (or never was): its own cancel path
// runs once, its output going to the capture (to be dropped). A job that cancel path starts is
// ended the same, never kept, up to four in a row: a cancel path that goes on starting jobs (a
// bug, none does) leaves the fifth unended rather than loop for ever. The host's job must be
// aside (host_aside()).
static void capture_end(shell_t *sh, shell_job_fn fn, void *arg) {
    for (int i = 0; fn && i < 4; i++) {
        fn(sh, arg, true);
        fn = sh->job.fn;
        arg = sh->job.arg;
        sh->job.fn = NULL;
        sh->job.arg = NULL;
        sh->job.key = NULL;
    }
}

// The same when the capture is full: that isn't the job's failure.
static void capture_full(shell_t *sh, shell_job_fn fn, void *arg) {
    const bool was = ending_quietly;
    ending_quietly = true;
    capture_end(sh, fn, arg);
    ending_quietly = was;
}

const char shell_capture_no_memory[] = "not enough free memory for its output";

// First half of a capture: the block of `cap` bytes (never grows), and the line's pipeline made
// the capture's. NULL, or why not; nothing is changed then, but the filters shell_capture_start()
// opened, which its caller closes.
static const char *capture_open(shell_t *sh, size_t cap) {
    pipeline_t *p = &sh->job.pipe;
    // Bulk (docs/design/psram.md §5): a command's output, copied in (capture_append()) and drawn
    // by watch, never a file's buffer (§3.2), on core 0's main loop only. It never grows. A
    // fallback leaves HEAP_RESERVE (#541), as before.
    p->buf = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_BULK, cap ? cap : 1);
    if (!p->buf)
        return shell_capture_no_memory;
    p->cap = cap;
    p->len = 0;
    p->sink = PIPE_SINK_CAPTURE;
    p->out = capture_append;
    p->sh = sh;
    p->paging = p->capturing = true;        // the caller draws; only the command is captured
    return NULL;
}

// Second half: `entry` starts the work (a command, or the caller's function) with the caller's
// job aside; what it left running becomes the capture's. A full-screen job or a question is not
// a thing to capture: ended at once, nothing kept, and why is the answer. NULL when it runs (or
// has finished: shell_capture_feed() says so).
static const char *capture_launch(shell_t *sh, void (*entry)(shell_t *, void *), void *arg) {
    pipeline_t *p = &sh->job.pipe;
    host_job_t host = host_aside(sh);
    entry(sh, arg);
    shell_job_fn inner = sh->job.fn;
    void *inner_arg = sh->job.arg;
    bool raw = sh->job.key != NULL;
    host_back(sh, host);
    if (raw || sh->ask.fn) {                // not a thing to watch: ended, nothing kept
        host = host_aside(sh);
        capture_end(sh, inner, inner_arg);
        host_back(sh, host);
        if (sh->ask.fn)
            capture_unask(sh);
        pipe_drop(sh);
        glob_release(&sh->glob_capture);
        return raw ? "it takes the whole screen" : "it asks a question";
    }
    p->capturing = false;
    p->prod = inner;
    p->prod_arg = inner_arg;
    p->pending = inner != NULL;
    return NULL;
}

static void say_unknown(shell_t *sh, const char *name, void (*say)(shell_t *, const char *, ...) __attribute__((format(printf, 2, 3))));

typedef struct {
    const words_t *w;
    int argc;
} capture_line_t;

static void capture_execute(shell_t *sh, void *arg) {
    const capture_line_t *l = arg;
    const words_t *outer = sh->words;
    sh->words = l->w;
    if (!execute(sh, l->argc, l->w->v))
        say_unknown(sh, l->w->v[0], own_word);
    sh->words = outer;
}

typedef struct {
    shell_capture_fn fn;
    void *arg;
} capture_call_t;

static void capture_enter(shell_t *sh, void *arg) {
    const capture_call_t *c = arg;
    c->fn(sh, c->arg);
}

static void list_job_watched(shell_t *sh, void *line);
static bool is_list_job(shell_job_fn fn);

static const char NO_ROOM_STATUS[] = "line too long with the number for $?";

const char *shell_capture_start(shell_t *sh, char *line, size_t size, size_t cap) {
    pipeline_t *p = &sh->job.pipe;
    pipe_err_drop(p);                       // `man x 2> f`: the screen is its own
    if (p->first || p->sink != PIPE_SINK_TERMINAL || p->buf || sh->job.chain)
        return "the shell's line is busy";
    if (words_many(line)) {                 // `a; b`: one job, which looks at each part as it starts
        const char *no = shell_capture_call(sh, list_job_watched, line, cap);
        p->call = false;
        return no;
    }
    if (!words_put_status(line, SIZE_MAX, size, SHELL_OK))  // nothing ran before it
        return NO_ROOM_STATUS;
    bool amp = shell_line_amp(line);        // from the text: a quoted '&' is a word
    words_t w;
    const char *why = words_split(line, &w);
    if (why)
        return why;
    int argc = 0;
    while (argc < w.n && w.v[argc])
        argc++;
    if (!argc)
        return "nothing to run";
    if (amp && w.v[w.n - 1] && !strcmp(w.v[w.n - 1], "&"))  // run_line() isn't asked: no
        return "a line ending in '&' can't be watched: it runs in the foreground";  // background
    // Expanded at each run, as the files are then (globbing.md §5); kept until the capture ends.
    glob_release(&sh->glob_capture);
    bool named;                             // shell_capture_refused() looks at the words as they are then
    why = line_expand(sh, &w, &argc, &sh->glob_capture, &named);
    if (why)
        return *why ? why : "its ~ or patterns need the card";
    // `watch head 5 <file>`, as on the line (#715, #986); after the '&' check, as run_line()
    // takes the '&' off first: else `grep x a &` would read '&' as a second file.
    fileform_rewrite(&w, &argc);
    why = shell_capture_refused(sh, &w);
    if (why) {
        glob_release(&sh->glob_capture);
        return why;
    }
    if (argc < w.n) {                       // its stages; a message goes to the terminal
        if (!pipe_open(sh, p, &w, argc)) {
            glob_release(&sh->glob_capture);
            return "its stages don't parse";
        }
        if (p->sink == PIPE_SINK_PAGER) {
            pipe_close(p);
            pipe_reset(p);
            glob_release(&sh->glob_capture);
            return "'| more' can't be watched";
        }
    }
    why = capture_open(sh, cap);
    if (why) {
        pipe_close(p);
        pipe_reset(p);
        glob_release(&sh->glob_capture);
        return why;
    }
    capture_line_t l = {&w, argc};
    why = capture_launch(sh, capture_execute, &l);
    if (why)
        glob_release(&sh->glob_capture);
    return why;
}

const char *shell_capture_call(shell_t *sh, shell_capture_fn fn, void *arg, size_t cap) {
    if (!fn)
        return "nothing to run";
    pipeline_t *p = &sh->job.pipe;
    pipe_err_drop(p);                       // `man x 2> f`: the screen is its own
    if (p->first || p->sink != PIPE_SINK_TERMINAL || p->buf || sh->job.chain)
        return "the shell's line is busy";
    const char *why = capture_open(sh, cap);
    if (why)
        return why;
    p->call = true;                         // for shell_captured_for_view(); pipe_reset() clears it
    capture_call_t c = {fn, arg};
    return capture_launch(sh, capture_enter, &c);
}

bool shell_captured_for_view(const shell_t *sh) {
    return sh->job.pipe.sink == PIPE_SINK_CAPTURE && sh->job.pipe.call;
}

shell_capture_t shell_capture_feed(shell_t *sh, bool cancel, char **text, size_t *len,
                                   bool *failed, const char **why) {
    pipeline_t *p = &sh->job.pipe;
    *text = NULL;
    *len = 0;
    *failed = false;
    *why = NULL;
    if (p->sink != PIPE_SINK_CAPTURE)       // can't happen: nothing captured
        return SHELL_CAPTURE_GONE;
    shell_job_fn step = p->prod;
    void *arg = p->prod_arg;
    p->capturing = true;
    host_job_t host = host_aside(sh);       // a job the step starts is the capture's, not host's
    bool more = step && step(sh, arg, cancel);
    shell_job_fn next = sh->job.fn;         // what the step started, if anything
    void *next_arg = sh->job.arg;
    bool raw = next && sh->job.key;
    sh->job.fn = NULL;
    sh->job.arg = NULL;
    sh->job.key = NULL;
    if (next && cancel) {                   // an end that starts a job: it is ended unrun, not kept
        capture_end(sh, next, next_arg);
        next = NULL;
        raw = false;
    }
    if (next)                               // a step that replaced itself says "go on"
        more = false;                       // (shell.h): its job is the capture's now
    if (more && p->done && !sh->ask.fn && !cancel) {     // a screen's worth: ended quietly
        pipe_lost(p);
        capture_full(sh, step, arg);
        more = false;
    }
    if (next && !raw && !sh->ask.fn && p->done) {   // full: the job handed over to never runs
        capture_full(sh, next, next_arg);
        next = NULL;
    }
    host_back(sh, host);
    if (cancel) {
        p->capturing = false;
        pipe_drop(sh);
        glob_release(&sh->glob_capture);
        return SHELL_CAPTURE_GONE;
    }
    if (raw || sh->ask.fn) {                // not a thing to capture: all of it ends, and the
        host = host_aside(sh);              // question with it
        if (more)
            capture_end(sh, step, arg);
        capture_end(sh, next, next_arg);
        host_back(sh, host);
        if (sh->ask.fn)
            capture_unask(sh);
        p->capturing = false;
        pipe_drop(sh);
        glob_release(&sh->glob_capture);
        *why = raw ? "it takes the whole screen" : "it asks a question";
        return SHELL_CAPTURE_GONE;
    }
    if (next) {                             // handed over: stepped from the next pass
        p->prod = next;
        p->prod_arg = next_arg;
        more = true;
    }
    p->capturing = false;
    if (more)
        return SHELL_CAPTURE_MORE;
    glob_release(&sh->glob_capture);        // the command has ended: its words are done with
    p->capturing = true;                    // what the filters hold (tail, wc) is the command's
    pipe_end(p);
    p->capturing = false;
    *text = p->buf;
    *len = p->len;
    *failed = p->failed;
    pipe_reset(p);
    return SHELL_CAPTURE_DONE;
}

// Everything that a program's line does on its shell happens between these two.
typedef struct {
    bool line, screen, through;
    char *says;
    size_t room;
} program_line_t;

static program_line_t program_line_begins(shell_t *sh, char *says, size_t room) {
    const program_line_t was = {sh->program_line, sh->program_screen, sh->program_through, sh->program_says, sh->program_room};
    sh->program_line = sh->program_screen = true;
    sh->program_says = says;
    sh->program_room = room;
    return was;
}

static void program_line_ends(shell_t *sh, program_line_t was) {
    sh->program_line = was.line;
    sh->program_screen = was.screen;
    sh->program_through = was.through;
    sh->program_says = was.says;
    sh->program_room = was.room;
}

const char *shell_program_line_start(shell_t *sh, char *line, size_t size, size_t cap, char *says, size_t room) {
    if (room)
        says[0] = '\0';
    const program_line_t was = program_line_begins(sh, says, room);
    static char no[128];
    const char *why = words_list_check(line);
    // Of several parts each is looked at before the first runs, as a script's lines; one alone by shell_capture_start().
    if (!why && words_many(line))
        why = shell_line_amp(line) ? "a line ending in '&' can't be watched: it runs in the foreground"
                                   : shell_sub_check(sh, line, false, no, sizeof(no));
    if (!why)
        why = shell_capture_start(sh, line, size, cap);
    program_line_ends(sh, was);
    return why;
}

shell_capture_t shell_program_line_feed(shell_t *sh, bool cancel, char **text, size_t *len, bool *failed, const char **why) {
    const program_line_t was = program_line_begins(sh, NULL, 0);
    const shell_capture_t r = shell_capture_feed(sh, cancel, text, len, failed, why);
    program_line_ends(sh, was);
    return r;
}

// The line's stages from w->v[from] (the last command's filters and sink) as sh->job.pipe. False
// after saying why (nothing allocated).
static bool line_pipe_open(shell_t *sh, words_t *w, int from) {
    pipeline_t *p = &sh->job.pipe;
    if (!pipe_open(sh, p, w, from))
        return false;
    p->out = term_out;
    if (sh->io->plain && p->sink == PIPE_SINK_PAGER)    // as on Linux: without a terminal it passes all on
        p->sink = PIPE_SINK_TERMINAL;
    if (p->sink == PIPE_SINK_PAGER) {
        // Bulk (docs/design/psram.md §5): the output for `| more`, copied in (pipe_append())
        // and out (the pager's window, or the terminal), never a file's buffer (§3.2); used on
        // core 0's main loop only. In the pool it grows there; a fallback leaves HEAP_RESERVE
        // (#541), as before.
        p->buf = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_BULK, PIPE_STEP);
        if (p->buf) {
            p->cap = PIPE_STEP;
            p->out = pipe_append;
        } else {
            p->sink = PIPE_SINK_TERMINAL;
            own_word(sh, "%s: not enough free memory for the pager, running without it "
                         "(closing an SSH session may help)\n", p->name);
        }
    }
    return true;
}

static bool sub_asked(const shell_t *sh);

// Of a root line whose connection has gone (shell_left()).
static bool left(uint8_t elevated) { return elevated == SHELL_ELEVATED_LEFT; }

// The line's command (or chain) has started: with stages, the line ends when its job does.
static void line_started(shell_t *sh) {
    pipeline_t *p = &sh->job.pipe;
    if (!staged(sh))                        // nothing to pipe through (the pager was out of
        return;                             // memory), or the command ended the session
    if (sub_asked(sh))                      // it asks a question: not a thing to pipe (its
        pipe_release(sh);                   // own: in a background step, sh->ask.fn is the
                                            // foreground's, never this line's)
    else if (sh->job.fn && sh->job.key) {   // a full-screen program: its own screen; what it
        pipe_release(sh);                   // printed before (a warning) shows under it
        pipe_err_drop(&sh->job.pipe);
        pipe_reset(&sh->job.pipe);
    } else if (sh->job.fn && !p->done) {         // a job: the line ends when it does, and with
        p->pending = true;                  // `more` the pager starts on its first output
        if (page_now(sh))
            page_early(sh);
    } else {
        if (sh->job.fn)                        // it has given all that is wanted (head)
            end_job_quietly(sh);
        pipe_finish(sh);
    }
}

// --- a line of several commands (binary-pipes.md §2, §6) ------------------------------------

static void chain_free(shell_t *sh) {
    chain_t *c = sh->job.chain;
    if (!c)
        return;
    for (int k = 0; k < chain_n(c) - 1; k++) {
        pipe_close(&c->seg[k]);             // already ended, or closed here
        pipe_ring_free(&c->ring[k]);
    }
    heap_release(HEAP_EDIT, c->held);
    heap_release(HEAP_EDIT, c);
    sh->job.chain = NULL;
}

// Command k's output has ended (it finished, failed or was stopped): its filters end (or close,
// when it didn't finish), and the next command reads the end of its ring.
static void output_ended(chain_t *c, int k, bool finished) {
    if (k >= c->n - 1 || k >= PIPE_CMDS_MAX - 1)
        return;
    pipeline_t *s = &c->seg[k];
    int was = c->cur;
    c->cur = k;                             // what the filters flush still goes to ring[k]
    s->broken = c->cmd[k].broken;
    if (finished)
        pipe_end(s);
    else
        pipe_close(s);
    c->failed |= s->failed;                 // its file couldn't be closed: the stream is whole
    c->cur = was;
    c->ring[k].end = true;
    c->ring[k].failed = !finished || c->cmd[k].broken || c->ring[k].over;
}

// The file of a tee after command k couldn't be written: the stream stopped there, so for what
// follows it is as if the command had failed before its output's end: if there was more to come
// (`runs`), or some was dropped.
static void file_failed(chain_t *c, int k, bool runs) {
    if (k >= c->n - 1 || k >= PIPE_CMDS_MAX - 1 || !c->seg[k].failed)
        return;
    if (runs)
        pipe_lost(&c->seg[k]);
    c->cmd[k].failed = true;
    c->cmd[k].broken |= c->seg[k].broken;
}

// Stop command k without a word (a later command has ended or failed: the Unix SIGPIPE). `clean`:
// its output is complete as it stands (head in its own filters had what it wanted).
static void stop_quietly(shell_t *sh, chain_t *c, int k, bool clean) {
    chain_cmd_t *m = &c->cmd[k];
    if (!m->running)
        return;
    m->running = false;
    c->cur = k;
    c->muted = true;
    m->step(sh, m->arg, true);
    c->muted = false;
    c->cur = -1;
    output_ended(c, k, clean);
}

// Command k has ended by itself. A failure before its output's end stops the commands before it; a clean end before
// theirs (tar at its archive's end) stops them too, except up to a file stage, which gets the
// whole stream (binary-pipes.md §6).
static void cmd_ended(shell_t *sh, chain_t *c, int k) {
    chain_cmd_t *m = &c->cmd[k];
    file_failed(c, k, false);
    output_ended(c, k, !m->broken);
    c->failed |= m->failed;
    c->broken |= m->broken;
    if (k == 0)
        return;
    int keep = -1;                          // the commands up to here run on: a file stage
    if (!m->broken)                         // follows the last of them
        for (int j = k - 1; j >= 0 && keep < 0; j--)
            if (pipe_writes_file(&c->seg[j]))
                keep = j;
    for (int j = k - 1; j > keep; j--)
        stop_quietly(sh, c, j, false);
    if (keep >= 0)
        c->ring[keep].discard = true;       // what passes the file goes nowhere
    else
        c->ring[k - 1].discard = true;
}

// --- waits (docs/design/wake-on-event.md §3.4) ----------------------------------------------

// A waiting job whose line has a stage that ticks (tee, `>`: a stalled stream's sync) is stepped
// at least this often, so its file is still synced within about SYNC_US's second and a half: the
// tick runs in the job's step outside the foreground (bg_step(), shell_sub_step()).
#define TICK_WAIT_US 500000u

// A job whose step called none of the four (shell.h) is stepped again within this: the loop's old
// fixed sleep, so a job not converted keeps its pace while the loop sleeps longer.
#define SHELL_STEP_AGAIN_US 5000u

// room_wake()'s answer for output that waits for no one: a ring, a capture, a file.
#define ROOM_NO_WAIT UINT32_MAX
static uint32_t room_wake(shell_t *sh);

static void wait_for(shell_t *sh, uint64_t at, uint32_t on) {
    shell_wait_t *w = &sh->job.wait;
    if (!at)
        at = 1;                         // due already: the earliest wins
    if (!w->at || at < w->at)
        w->at = at;
    w->on |= on;
    w->pass = loop_pass_now();
}

void shell_job_ready(shell_t *sh) {
    sh->job.wait.ready = true;
    loop_due_now();
}

void shell_job_wait_until(shell_t *sh, uint64_t at_us) {
    wait_for(sh, at_us, 0);
}

void shell_job_wait_room(shell_t *sh, uint64_t until_us) {
    uint32_t on = room_wake(sh);
    if (on == ROOM_NO_WAIT)
        return;
    if (!on) {                          // no wake for this channel's room: a short time
        uint64_t at = shell_now_us() + SHELL_ROOM_WAIT_US;
        if (at < until_us)
            until_us = at;
    }
    wait_for(sh, until_us, on);
}

bool shell_has_room(shell_t *sh, int need) {
    int most = sh->io->space_max ? sh->io->space_max : SHELL_ROOM_MAX;
    return shell_write_space(sh) >= (need < most ? need : most);
}

bool shell_job_room(shell_t *sh, int need) {
    if (shell_has_room(sh, need))
        return true;
    shell_job_wait_room(sh, shell_now_us() + SHELL_WAIT_MAX_US);
    return false;
}

void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until_us) {
    wait_for(sh, until_us, classes);
}

// Combine `from` into `to`, as the calls that made it would.
static void wait_merge(shell_wait_t *to, const shell_wait_t *from) {
    if (from->ready)
        to->ready = true;
    if (!from->at)
        return;
    if (!to->at || from->at < to->at)
        to->at = from->at;
    if (!to->on)                        // else the earlier pass: no wake in between is missed
        to->pass = from->pass;
    to->on |= from->on;
}

static bool ticks(const shell_job_t *j) {
    if (pipe_ticks(&j->pipe))
        return true;
    for (int k = 0; j->chain && k < chain_n(j->chain) - 1; k++)
        if (pipe_ticks(&j->chain->seg[k]))
            return true;
    return false;
}

static void chain_tick(shell_t *sh) {
    chain_t *c = sh->job.chain;
    if (!c)
        return;
    c->aside = true;
    for (int k = 0; k + 1 < chain_n(c); k++)
        pipe_tick(&c->seg[k]);
    c->aside = false;
}

// After a step that goes on, outside the foreground's own ticks: a line with a ticking stage
// waits TICK_WAIT_US at most.
static void wait_tick_cap(shell_t *sh) {
    shell_wait_t *w = &sh->job.wait;
    if (!w->at || w->ready || !ticks(&sh->job))
        return;
    uint64_t cap = shell_now_us() + TICK_WAIT_US;
    if (w->at > cap)
        w->at = cap;
}

// Is the job held by its wait now? Not once its time has come or a wake it waits for came after
// the step that set it.
static bool job_held(const shell_job_t *j) {
    const shell_wait_t *w = &j->wait;
    if (!w->at || w->ready || shell_now_us() >= w->at)
        return false;
    return !(w->on && loop_woken_since(w->on, w->pass));
}

// When the running job's next step is due, for the loop's sleep: at once when it is ready or its
// wait is over, at its time while held, and within SHELL_STEP_AGAIN_US when its step said
// nothing (as the loop's old 5 ms sleep paced it).
static void job_due(const shell_job_t *j) {
    const shell_wait_t *w = &j->wait;
    if (w->ready)
        loop_due_now();
    else if (!w->at)
        loop_due(shell_now_us() + SHELL_STEP_AGAIN_US);
    else if (job_held(j))
        loop_due(w->at);
    else
        loop_due_now();
}

void shell_job_due(shell_t *sh) {
    job_due(&sh->job);
}

// One step of each command that still runs, in order, but for the last `but` ones. What they wait for goes into *line; false:
// not all of them wait.
static bool chain_pass(shell_t *sh, chain_t *c, int but, shell_wait_t *line) {
    memset(c->ring_short, 0, sizeof(c->ring_short));
    // The line waits only while every running command waits (§3.4): with its own wait, or on the
    // command before it, which waits, when it asked its ring for input, found none and wrote
    // nothing. One that does other work (Lua, serving core 1) isn't held by its writer's wait.
    bool all_wait = true;
    bool waited[PIPE_CMDS_MAX] = {false};
    for (int k = 0; k + but < chain_n(c); k++) {
        chain_cmd_t *m = &c->cmd[k];
        if (!m->running)
            continue;
        size_t was = k > 0 ? c->ring[k - 1].len : 0;   // what it found to read (§3.1's hurry)
        c->cur = k;
        sh->job.wait = (shell_wait_t){0};
        m->read_empty = m->wrote = m->short_room = false;
        bool more = m->step(sh, m->arg, false);
        c->cur = -1;
        // It took bytes from a ring whose writer, earlier in this step, was offered under half
        // of it: that writer has room again, so the next pass comes at once, not after the
        // loop's sleep (wake-on-event.md §3.1). Only when at least an eighth of the ring moved,
        // so a reader that takes a few bytes a step can't keep the loop awake.
        if (k > 0 && c->ring_short[k - 1] && was >= c->ring[k - 1].len + PIPE_RING / 8 &&
            c->cmd[k - 1].running)
            shell_job_ready(sh);
        shell_wait_t w = sh->job.wait;
        if (w.ready) {
            line->ready = true;
            all_wait = false;
        } else if (w.at && more) {
            waited[k] = true;
            wait_merge(line, &w);
        } else if (more && k > 0 && m->read_empty && !m->wrote && !m->short_room &&
                   c->ring[k - 1].len == 0 && waited[k - 1] && c->cmd[k - 1].running) {
            waited[k] = true;               // nothing came, nor will before its writer's wait
        } else {
            all_wait = false;               // stepped every pass, as before; or it ended
        }
        if (!more) {
            m->running = false;
            cmd_ended(sh, c, k);
        } else if (k < c->n - 1 && k < PIPE_CMDS_MAX - 1 && c->seg[k].done) {
            // head in its filters, a file that can't be written, or its ring is over
            file_failed(c, k, true);
            stop_quietly(sh, c, k, !m->broken);
            cmd_ended(sh, c, k);
            all_wait = false;
        }
    }
    return all_wait;
}

// The line's job.
static bool chain_step(shell_t *sh, void *arg, bool cancel) {
    chain_t *c = arg;
    if (cancel) {
        bool quiet = sh->job.pipe.done;         // head or a full capture ends it: no word from them
        for (int k = 0; k < chain_n(c); k++) {
            if (quiet) {
                stop_quietly(sh, c, k, !sh->job.pipe.broken);   // broken: the last file failed
                continue;
            }
            chain_cmd_t *m = &c->cmd[k];
            if (!m->running)
                continue;
            m->running = false;
            c->cur = k;                     // Ctrl-C or the session's end: each says what it
            m->step(sh, m->arg, true);      // removed
            c->cur = -1;
            output_ended(c, k, false);
        }
        chain_free(sh);
        return false;
    }
    bool any = false;
    shell_wait_t line = {0};
    bool all_wait = chain_pass(sh, c, 0, &line);
    if (c->screen)
        return true;                        // the last one's host is the shell's job from here on
    sh->job.wait = all_wait ? line : (shell_wait_t){.ready = line.ready};
    for (int k = 0; k < chain_n(c); k++)
        any |= c->cmd[k].running;
    if (any)
        return true;
    sh->job.pipe.failed |= c->failed;
    sh->job.cut |= c->broken;
    sh->job.pipe.broken |= c->broken;           // the last stage's file says it is incomplete
    chain_free(sh);
    return false;
}

// --- the last command of a line with the whole screen (shell.h) -----------------------------

void shell_line_screen(shell_t *sh, bool on) {
    chain_t *c = sh->job.chain;
    if (!c)
        return;
    c->screen = on;
    if (on && !c->held)
        c->held = heap_alloc_in(HEAP_EDIT, HEAP_BULK, HELD_MAX);
}

bool shell_line_has_screen(const shell_t *sh) {
    return sh->job.chain && sh->job.chain->screen;
}

uint64_t shell_line_feed(shell_t *sh, uint32_t *wake_on) {
    chain_t *c = sh->job.chain;
    if (!c || !c->screen)
        return UINT64_MAX;
    const shell_wait_t keep = sh->job.wait;
    shell_wait_t line = {0};
    c->aside = true;
    bool all_wait = chain_pass(sh, c, 1, &line);
    c->aside = false;
    sh->job.wait = keep;                    // theirs isn't the screen's
    bool any = false;
    for (int k = 0; k + 1 < chain_n(c); k++)
        any |= c->cmd[k].running;
    if (!any)
        return UINT64_MAX;
    if (line.ready)
        return 0;
    *wake_on |= all_wait ? line.on : UINT32_MAX;
    return all_wait ? line.at : shell_now_us() + SHELL_STEP_AGAIN_US;
}

bool shell_line_goes_on(shell_t *sh, bool cancel) {
    chain_t *c = sh->job.chain;
    if (!c)
        return false;
    c->screen = false;
    if (c->held_len)
        shell_ewrite(sh, c->held, c->held_len);
    if (c->held_lost && c->held_len && c->held[c->held_len - 1] != '\n')
        shell_ewrite(sh, "\n", 1);        // a message said in parts
    if (c->held_lost)
        shell_eprintf(sh, "(there were more messages than are kept while a screen is open)\n");
    c->held_len = 0;
    c->held_lost = false;
    if (cancel)
        return chain_step(sh, c, true);
    shell_run_job(sh, chain_step, c);
    return true;
}

// Start a line of `n` commands: the first is w->v[0 .. argc), the others start after the '|'s at
// at[]. Each command's filters are opened first, then the commands start from the last to the
// first (so the readers' checks run before anything is produced); if one refuses, those started
// are stopped without a word and the line has done nothing. False then: a failed line, for
// scripts, cron and `&` as for a single command that doesn't run (#879).
static void bg_unask(shell_t *sh, shell_bg_t *e);

static void say_unknown(shell_t *sh, const char *name, void (*say)(shell_t *, const char *, ...) __attribute__((format(printf, 2, 3)))) {
    say(sh, "%s: unknown command (try 'help')\n", name);
}

static void no_command(shell_t *sh, const char *name) {
    say_unknown(sh, name, shell_eprintf);
    sh->job.failed = sh->job.misused = true;
    sh->job.status = SHELL_NO_COMMAND;
}

static bool run_chain(shell_t *sh, words_t *w, int argc, const int *at, int n) {
    if (n < 2 || n > PIPE_CMDS_MAX)         // pipe_find_commands() keeps it in range
        return false;
    chain_t *c = heap_zalloc(HEAP_EDIT, sizeof(*c));
    if (!c) {
        shell_eprintf(sh, "out of memory\n");
        return false;
    }
    c->n = n;
    c->cur = -1;
    int start[PIPE_CMDS_MAX], words[PIPE_CMDS_MAX];
    for (int k = 0; k < n; k++) {
        start[k] = k ? at[k - 1] + 1 : 0;
        words[k] = k ? 0 : argc;
        while (k && start[k] + words[k] < w->n && w->v[start[k] + words[k]])
            words[k]++;
        snprintf(c->cmd[k].name, sizeof(c->cmd[k].name), "%s", w->v[start[k]]);
    }
    bool ok = true;
    for (int k = 0; k < n - 1 && ok; k++) {    // the filters between commands
        int from = start[k] + words[k], n_saved = w->n;
        pipeline_t *s = &c->seg[k];
        s->sh = sh;
        s->out = ring_out;
        if (from < at[k]) {
            w->n = at[k];
            ok = pipe_open(sh, s, w, from);
            w->n = n_saved;
            s->out = ring_out;
            if (ok && (s->sink == PIPE_SINK_PAGER || s->to_file)) {
                shell_eprintf(sh, "%s: only at the end of the line\n",
                              s->sink == PIPE_SINK_PAGER ? "more" : ">");
                ok = false;
            }
        }
        if (ok && !pipe_ring_init(&c->ring[k])) {          // a fallback leaves HEAP_RESERVE (#541)
            shell_eprintf(sh, "not enough free memory for the pipe (closing an SSH session "
                              "may help)\n");
            ok = false;
        }
    }
    int last = start[n - 1] + words[n - 1];
    if (ok && last < w->n)
        ok = line_pipe_open(sh, w, last);
    // head (or the pager's q, or its full capture) at the end drains into a file earlier in the
    // line: only when the line has stages of its own at the end, a filter or `more`.
    bool stages = sh->job.pipe.first || sh->job.pipe.sink == PIPE_SINK_PAGER;
    for (int k = 0; ok && stages && k < n - 1; k++)
        sh->job.pipe.file_before |= pipe_writes_file(&c->seg[k]);
    if (!ok) {
        sh->job.chain = c;
        chain_free(sh);
        return false;
    }
    sh->job.chain = c;
    for (int k = n - 1; k >= 0 && ok; k--) {
        c->cur = k;
        c->starting = true;
        bool found = execute(sh, words[k], &w->v[start[k]]);
        c->starting = false;
        c->cur = -1;
        chain_cmd_t *m = &c->cmd[k];
        if (!found) {
            no_command(sh, m->name);
            ok = false;
        } else if (sub_asked(sh) || m->raw) {
            // The command asked: a background chain checks its own entry's question, the
            // foreground its own fields.
            shell_eprintf(sh, "%s: not in a pipeline\n", m->name);
            // What the callback says goes to the terminal: the line's stages are open already,
            // and not into its `> file` (#878).
            bool aside = sh->job.pipe.aside;
            sh->job.pipe.aside = true;
            if (sh->jobs.cur)
                bg_unask(sh, sh->jobs.cur);
            else if (sh->ask.fn)
                unask_aside(sh);            // told, then all of it dropped: a secret question
                                            // turns echo off (#537)
            sh->job.pipe.aside = aside;
            ok = false;
        } else if (!m->running && (k > 0 || m->broken || (m->failed && !m->output))) {
            ok = false;                     // it refused (it said why): the readers are stopped
        }                                   // before they would report a failed input
    }
    if (!ok) {
        for (int k = 0; k < n; k++)
            stop_quietly(sh, c, k, false);
        pipe_drop(sh);
        chain_free(sh);
        return false;
    }
    if (!c->cmd[0].running)                 // a command that isn't a job: its output is in
        cmd_ended(sh, c, 0);                // the ring already
    shell_run_job(sh, chain_step, c);
    line_started(sh);
    return true;
}

// Trim spaces, split the line into words (words.h) and hand the command to the command module.
// A line with stages (`<command> | grep x | more`) or a redirect (`<command> > file`) runs the
// command with its output going through them: to the terminal, into the file, or captured and
// then paged with `more` last.
static void run_background(shell_t *sh, words_t *w, int argc, char *list, const char *line, bool timed);
static bool run_words(shell_t *sh, words_t *w, int argc);

// --- time <line> (#1001) ----------------------------------------------------------------------

// "time: 1.234 s", and how the line ended: on stderr, so not into a pipe or a `>` file.
static void time_line(shell_t *sh, uint64_t us, const char *how) {
    uint64_t ms = us / 1000;
    shell_eprintf(sh, "time: %llu.%03u s%s\n", (unsigned long long)(ms / 1000),
                  (unsigned)(ms % 1000), how);
}

// "cpu:  0.180 s, core 1 0.950 s" (#1014): the line's processor time, core 1's if it had a task
// there. That one is sampled every 10 ms, so a short task can have none counted. Then the card's
// and the network's traffic (#1015), if there was any, and the heap's peak (#1016). man/time.txt has the format: programs
// read it.
static void time_figures(shell_t *sh, meter_id_t id) {
    meter_figures_t f;
    if (!meter_read(id, shell_now_us(), &f))
        return;                         // no meter was free: the elapsed time only
    uint64_t ms = f.cpu_us / 1000;
    shell_eprintf(sh, "cpu:  %llu.%03u s", (unsigned long long)(ms / 1000),
                  (unsigned)(ms % 1000));
    if (f.core1 && f.core1_ms)
        shell_eprintf(sh, ", core 1 %lu.%03u s", (unsigned long)(f.core1_ms / 1000),
                      (unsigned)(f.core1_ms % 1000));
    else if (f.core1)
        shell_eprintf(sh, ", core 1 under 0.010 s");
    shell_eprintf(sh, "\n");
    // KB, rounded up, so that a line that moved anything never says 0 for all of it.
    if (f.card_read || f.card_written)
        shell_eprintf(sh, "card: %llu KB read, %llu KB written\n",
                      (unsigned long long)((f.card_read + 1) / 2),
                      (unsigned long long)((f.card_written + 1) / 2));
    if (f.net_in || f.net_out)
        shell_eprintf(sh, "net:  %llu KB in, %llu KB out\n",
                      (unsigned long long)((f.net_in + 1023) / 1024),
                      (unsigned long long)((f.net_out + 1023) / 1024));
    shell_eprintf(sh, "heap: %lu KB at most", (unsigned long)((f.heap_peak[0] + 1023) / 1024));
    if (f.heap_peak[1])
        shell_eprintf(sh, ", PSRAM %lu KB", (unsigned long)((f.heap_peak[1] + 1023) / 1024));
    shell_eprintf(sh, "\n");
    const meter_memory_t *m = &f.memory;
    if (!m->most)
        return;
    shell_eprintf(sh, "mem:  %s %lu of %lu KB at most", m->name, (unsigned long)((m->most + 1023) / 1024), (unsigned long)((m->given + 1023) / 1024));
    if (m->heap || m->stack) {
        shell_eprintf(sh, " (heap %lu", (unsigned long)((m->heap + 1023) / 1024));
        if (m->blocks)
            shell_eprintf(sh, ", %lu in use", (unsigned long)((m->blocks + 1023) / 1024));
        shell_eprintf(sh, ", stack %s%lu)", m->at_least ? "at least " : "", (unsigned long)((m->stack + 1023) / 1024));
    }
    if (m->refused == UINT32_MAX)
        shell_eprintf(sh, ", refused more than a program can have");
    else if (m->refused)
        shell_eprintf(sh, ", refused at %lu KB", (unsigned long)((m->refused + 1023) / 1024));
    shell_eprintf(sh, "\n");
}

// The line isn't timed, or no longer: its meter goes back.
static void time_off(shell_job_t *j) {
    j->timed = j->time_cancel = false;
    meter_drop(&j->meter);
}

// The foreground's timed line has ended when the prompt comes back with nothing of it left:
// no job, question or chain (a stopped or backgrounded line took `timed` along: ctx_take()).
static void time_done(shell_t *sh) {
    if (!sh->job.timed || sh->job.fn || sh->ask.fn || sh->job.chain || sh->jobs.cur)
        return;
    sh->job.timed = false;
    time_line(sh, shell_now_us() - sh->job.time_from_us,
              sh->job.time_cancel ? " (stopped by Ctrl-C)"
              : sh->job.failed || sh->job.pipe.failed ? " (failed)" : "");
    time_figures(sh, sh->job.meter);
    time_off(&sh->job);
}

// `time` typed as the line's first word, unquoted, and a SHELL_PREFIX command: dropped from the
// words, which run as the line. Only as typed: `typed` says the raw line starts with it, read
// before words_split() de-quotes the line in place (so not 'time', "time" or ti\me, nor a word
// that expands to it: this is before any expansion).
static bool time_prefix(shell_t *sh, bool typed, words_t *w) {
    if (!typed || w->n < 2 || !w->v[0] ||
        w->kind[0] != WORD_PLAIN || strcmp(w->v[0], "time") ||
        !(cmd_flags(sh, "time") & SHELL_PREFIX))
        return false;
    for (int i = 0; i < w->n; i++)    // v[n] (NULL) too
        w->v[i] = w->v[i + 1];
    memmove(w->kind, w->kind + 1, (size_t)(w->n - 1));
    w->n--;
    return true;
}

// The commands a sudo line came to, once a pattern named one of them.
static __attribute__((noinline)) void log_names(const shell_t *sh, const words_t *w) {
    char names[80] = "";
    for (int i = 0; i < w->n; i++)
        if (w->v[i] && (!i || word_kind(w, i - 1) == WORD_PIPE)) {
            size_t at = strlen(names);
            snprintf(names + at, sizeof(names) - at, "%s%s", i ? " | " : "", w->v[i]);
        }
    sudo_log_name(sh, names);
}

// Nothing of the line before is left: `cmd` is the next one's, without the spaces around it.
static char *line_begin(shell_t *sh, char *cmd) {
    not_elevated(sh);
    glob_release(&sh->glob_line);           // the last line's words: `line` is the new one's
    // Leading spaces, and zero-width characters (a mark typed after a space): the history keeps
    // the line editor's rule that a line never starts with one (#495).
    for (;;) {
        while (*cmd == ' ')
            cmd++;
        size_t skip = lineedit_lead_skip(cmd, strlen(cmd));
        if (!skip)
            break;
        cmd += skip;
    }
    words_trim(cmd);
    if (!*cmd)
        return cmd;
    sh->lines++;                            // for logout's "again, in a row"
    time_off(&sh->job);                     // `time` sets it below (#1001)
    // The line's own, from here: a job it starts and Ctrl-Z sends to the background takes them along; a
    // line without stages leaves pipe.failed set.
    sh->job.failed = sh->job.misused = sh->job.cut = false;
    sh->job.before = sh->job.status;
    sh->job.status = SHELL_OK;
    sh->job.pipe.failed = sh->job.pipe.broken = false;
    return cmd;
}

// Nothing ran: the line is wrong as it was typed (it was said), or something it needs isn't there.
static void line_wrong(shell_t *sh) {
    sh->job.failed = sh->job.misused = true;
    if (sh->job.status != SHELL_NO_COMMAND)
        sh->job.status = SHELL_MISUSED;
}

static void line_not_run(shell_t *sh) {
    sh->job.failed = true;
    sh->job.status = SHELL_FAILED;
}

// Does the part's command take the place of the line that runs (`fg`)?
static bool takes_the_line(const char *part, size_t len) {
    size_t n = strspn(part, " ");
    return len >= n + 2 && !strncmp(part + n, "fg", 2) && (len == n + 2 || part[n + 2] == ' ');
}

// The line as typed, before anything of it runs: its comment is cut off, and with a ;, && or || all but its
// first part is kept for later. False: nothing runs, and it was said why.
static const char *list_job_refused(shell_t *sh, const char *line, bool sudo, char *why, size_t size);
static bool list_begin(shell_t *sh, char *cmd) {
    size_t len = words_comment(cmd);
    if (cmd[len]) {                         // `a & # why`: the & is the last word
        cmd[len] = '\0';
        words_trim(cmd);
    }
    if (!cmd[strspn(cmd, " ")]) {
        sh->job.status = sh->job.before;    // a comment alone: $? stays
        return false;
    }
    const char *why = words_list_check(cmd);
    if (why) {
        shell_eprintf(sh, "%s\n", why);
        line_wrong(sh);
        return false;
    }
    size_t end, next, at = 0;
    words_op_t op, first = typed_part(cmd, 0, &end, &next);
    if (first == WORDS_LAST)
        return true;
    do {
        size_t to, from = at;
        op = typed_part(cmd, from, &to, &at);
        if (op != WORDS_LAST && takes_the_line(cmd + from, to - from) && cmd[at + strspn(cmd + at, " ")]) {
            shell_eprintf(sh, "fg: only at the end of the line\n");
            line_wrong(sh);
            return false;
        }
    } while (op != WORDS_LAST);
    if (cmd[next + strspn(cmd + next, " ")]) {
        struct shell_list *l = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*l));
        if (!l) {
            shell_eprintf(sh, "out of memory; not run\n");
            line_not_run(sh);
            return false;
        }
        *l = (struct shell_list){.op = first, .at = next};
        snprintf(l->text, sizeof(l->text), "%s", cmd);
        list_end(sh);
        sh->list = l;
    }
    cmd[end] = '\0';
    return true;
}

// `&` on a connection that carries one command (`ssh board a &`, `ssh -t` too): said, true.
static bool plain_refuses(shell_t *sh) {
    const bool one = sh->io->plain || sh->one_line;
    if (one)
        shell_eprintf(sh, "&: a background job would end with this connection: run it without &\n");
    return one;
}

static void run_part(shell_t *sh, char *cmd, bool elevated);

// A line as typed, or `sudo`'s own once the password was right.
static void run_line(shell_t *sh, char *cmd, bool elevated) {
    cmd = line_begin(sh, cmd);
    if (!*cmd)
        return;
    // The console takes no command while it's locked (shell/login.h). The gate sees the line
    // as typed, before it is split: a locked console gets its refusal (or runs a rescue
    // command, which login.c knows by its whole line), never a message about quotes.
    if (sh->io->console && login_gate(sh, cmd)) {
        wipe(cmd, strlen(cmd));             // kept nowhere: not in the history, nor below
        return;
    }
    if (!elevated) {                        // `sudo`'s own line is there already
        history_add(sh, cmd);
        if (!list_begin(sh, cmd))
            return;
        words_trim(cmd);                    // the first part: `a && b` leaves "a "
    }
    run_part(sh, cmd, elevated);
}

// One part of the line, or all of it.
static void run_part(shell_t *sh, char *cmd, bool elevated) {
    const bool list = shell_line_amp(cmd) && words_many(cmd);   // `a && b &`: one job
    if (!elevated) {                            // $?: before `sudo` keeps the line; a list's later parts have their own
        size_t end = strlen(cmd), next;
        if (list)
            words_part(cmd, 0, &end, &next);
        if (!words_put_status(cmd, end, sizeof(sh->line) - (size_t)(cmd - sh->line), sh->job.before)) {
            shell_eprintf(sh, "%s\n", NO_ROOM_STATUS);
            line_wrong(sh);
            return;
        }
    }
    const char *rest = elevated ? NULL : sudo_rest(cmd);
    char said[128];
    if (elevated)
        sh->job.elevated = SHELL_ELEVATED;
    if (list && plain_refuses(sh)) {            // before the password is asked
        line_wrong(sh);
        return;
    }
    const char *no = list ? list_job_refused(sh, rest ? rest : cmd, rest, said, sizeof(said))
                          : rest ? words_unsupported(rest) : NULL;  // said before the password is asked
    if (no) {
        shell_eprintf(sh, "%s\n", no);
        line_wrong(sh);
        return;
    }
    if (rest) {                             // the whole line is `sudo`'s, its `|` and `>` too: taken
        if (!sudo_typed(sh, rest))          // before it is split
            return;
        cmd += rest - cmd;
        elevated = true;
    }
    const char *named = elevated ? "sudo " : "";
    sh->job.elevated = elevated ? SHELL_ELEVATED : 0;   // from here: its patterns are expanded as root too
    pipeline_t *p = &sh->job.pipe;
    snprintf(p->name, sizeof(p->name), "%s%.*s", named, (int)sizeof(p->name) - 6, cmd);  // cut to fit
    // `<line> &` (jobs.md §3.4): `&` is the line's last word, unquoted. Its own word: the line
    // ends in " &" (or is "&"), and the split's last word is "&". It refuses a bare one elsewhere.
    size_t len = strlen(cmd);
    bool amp = shell_line_amp(cmd);
    char line[SHELL_JOB_LINE] = "";         // the line without it, for `jobs` and notices
    if (amp) {
        size_t n = len - 1;
        while (n && cmd[n - 1] == ' ')
            n--;
        snprintf(line, sizeof(line), "%s%.*s", named, (int)n, cmd);
    }
    if (list) {
        *strrchr(cmd, '&') = '\0';
        run_background(sh, NULL, 0, cmd, line, false);
        return;
    }
    bool time_typed = !strncmp(cmd, "time", 4) && (cmd[4] == ' ' || !cmd[4]);
    words_t w;
    const char *why = words_split(cmd, &w);
    bool background = false;
    if (!why && amp && w.n > 0 && word_kind(&w, w.n - 1) == WORD_PLAIN && w.v[w.n - 1] &&
        !strcmp(w.v[w.n - 1], "&")) {
        background = true;
        w.v[--w.n] = NULL;
    }
    bool timed = !why && time_prefix(sh, time_typed, &w);
    if (timed && (!w.v[0] || (word_kind(&w, 0) == WORD_PLAIN && !strcmp(w.v[0], "time")))) {
        shell_eprintf(sh, "usage: time <command line>\n");    // `time | x`, `time time x`
        line_wrong(sh);
        return;
    }
    int argc = 0;                           // the command: the words before the first operator
    bool by_pattern = false;
    while (!why && argc < w.n && w.v[argc])
        argc++;
    const bool wrong = why != NULL;         // (a pattern without the file it needs has only failed)
    if (!why)
        why = line_expand(sh, &w, &argc, &sh->glob_line, &by_pattern);
    if (why) {                              // nothing runs
        if (*why)
            shell_eprintf(sh, "%s\n", why);
        if (wrong)
            line_wrong(sh);
        else
            line_not_run(sh);
        return;
    }
    if (by_pattern && elevated && !shell_user_is_root(shell_login_uid(sh)))   // the log has the pattern
        log_names(sh, &w);
    fileform_rewrite(&w, &argc);            // `head 5 <file>`: `cat <file> | head 5` (#715)
    if (!argc) {
        shell_eprintf(sh, "usage: <command> | more, or <command> | grep|head|tail|wc|tee ..., "
                          "or <command> > <path>%s\n", background ? ", then & to run it in the "
                                                                     "background" : "");
        line_wrong(sh);
        return;
    }
    if (background && plain_refuses(sh)) {
        line_wrong(sh);
    } else if (background) {
        run_background(sh, &w, argc, NULL, line, timed);
    } else {
        sh->job.owner = 0;                      // a new line: a new owner (shell_job_owner())
        sh->job.timed = timed;
        sh->job.time_cancel = false;
        sh->job.time_from_us = shell_now_us();
        sh->job.meter = timed ? meter_take() : 0;
        meter_id_t was = meter_enter(sh->job.meter, sh->job.time_from_us);
        bool ran = run_words(sh, &w, argc);
        meter_leave(was, shell_now_us());
        if (!ran) {                         // nothing ran (an unknown command): nothing timed
            time_off(&sh->job);
            if (sh->job.failed && !sh->job.misused)     // what it needs isn't there, as it said
                line_not_run(sh);
            else
                line_wrong(sh);
        }
        if (!sh->job.fn && !sh->job.chain)         // nothing runs on: its words are done with
            glob_release(&sh->glob_line);
    }
}

// The split line's command (w->v[0 .. argc)) and what follows it: stages, a redirect, more
// commands. False when nothing ran (an unknown command, a stage that doesn't parse, a chain
// refused before it started), after saying why.
static bool run_words_in(shell_t *sh, words_t *w, int argc);

static void root_line_drop(shell_t *sh) {
    if (sh->root_line)
        wipe(sh->root_line, strlen(sh->root_line));
    heap_release(HEAP_SHELL, sh->root_line);
    sh->root_line = NULL;
}

void shell_run_elevated(shell_t *sh, char *line) {
    root_line_drop(sh);
    sh->root_line = line;
    loop_due_now();
}

// The kept line, at the start of a pass, before any input. Beside a question it is dropped: it was for
// the prompt.
static void waiting_cancel(shell_t *sh);

static bool root_line_run(shell_t *sh) {
    if (!sh->root_line)
        return false;
    bool idle = !sh->job.fn && !sh->ask.fn;
    if (idle)
        snprintf(sh->line, sizeof(sh->line), "%s", sh->root_line);
    root_line_drop(sh);
    if (!idle) {
        own_word(sh, "sudo: something else started first; the line didn't run\n");
        return false;
    }
    run_line(sh, sh->line, true);
    if (!sh->job.fn)
        prompt(sh);
    if (sh->ahead.len)
        loop_due_now();
    return true;
}

// The line's next part, at the start of a pass: one a pass, and what is typed meanwhile is kept, a Ctrl-C in
// it ends the line. It waits for the output before it, as a typed line does.
static bool list_run(shell_t *sh) {
    if (!list_waiting(sh))
        return false;
    sh->in.fresh = false;
    waiting_cancel(sh);
    if (!list_waiting(sh))
        return true;                        // Ctrl-C: the prompt is back
    if (sh->io->line_waits && sh->io->line_waits(sh->ctx))
        return true;                        // its room wakes the loop
    struct shell_list *l = sh->list;
    size_t end, next;
    const words_op_t op = typed_part(l->text, l->at, &end, &next);
    snprintf(sh->line, sizeof(sh->line), "%.*s", (int)(end - l->at), l->text + l->at);
    l->op = op;
    l->at = next;
    l->later = true;
    l->asked = false;
    char *cmd = line_begin(sh, sh->line);
    run_part(sh, cmd, false);
    if (!sh->job.fn)
        prompt(sh);
    if (sh->ahead.len)
        loop_due_now();
    return true;
}

void shell_input_fresh(shell_t *sh) {
    shell_ahead_drop(sh);
    sh->in.fresh = true;
    sh->in.dropped = false;
}

void shell_input_lost(shell_t *sh, uint32_t n) {
    sh->in.rest_n += n;
}

void shell_input_drop(shell_t *sh, uint32_t n) {
    n += (uint32_t)sh->ahead.len;
    shell_input_lost(sh, n);
    shell_ahead_drop(sh);
    sh->in.rest = true;
    sh->in.rest_some = n > 0;
    sh->in.keys = (keys_t)KEYS_INIT;    // the end of a sequence under way goes with it
    sh->in.last_was_cr = false;
    sh->in.rest_us = (uint32_t)shell_now_us();
}

// The words are known to shell_args_line() while the handlers start, and only then: put back
// as they were after (a handler may run a line of its own, as watch's capture does).
static bool run_words(shell_t *sh, words_t *w, int argc) {
    const words_t *outer = sh->words;
    sh->words = w;
    bool ran = run_words_in(sh, w, argc);
    sh->words = outer;
    return ran;
}

static bool run_words_in(shell_t *sh, words_t *w, int argc) {
    if (argc == w->n) {                     // no stages
        if (execute(sh, argc, w->v))
            return true;
        no_command(sh, w->v[0]);
        return false;
    }
    int at[PIPE_CMDS_MAX - 1];
    int more_cmds = pipe_find_commands(sh, w, argc, at);
    if (more_cmds < 0)                      // a command after '|' that doesn't read a pipe
        return false;
    if (more_cmds > 0)                      // false: refused before it started
        return run_chain(sh, w, argc, at, more_cmds + 1);
    if (!line_pipe_open(sh, w, argc))       // a stage doesn't parse: why, and nothing runs
        return false;
    if (!execute(sh, argc, w->v)) {         // no such command: no stage runs (a redirect's file
        pipe_drop(sh);                      // isn't made), and the message is the terminal's
        no_command(sh, w->v[0]);
        return false;
    }
    line_started(sh);
    return true;
}

// --- input ---------------------------------------------------------------------

// shell_nth(): the shells from shell_bind() to shell_forget().
static shell_t *shells[SHELL_MAX_SHELLS];

static void shells_add(shell_t *sh) {
    int free_at = -1;
    for (int i = 0; i < SHELL_MAX_SHELLS; i++) {
        if (shells[i] == sh)
            return;
        if (!shells[i] && free_at < 0)
            free_at = i;
    }
    // The table holds every shell that can exist: sshd.c's _Static_assert ties SHELL_MAX_SHELLS to
    // the console, its password shell, cron's runner and every SSH session, live or detached. If
    // another kind of shell is ever bound and the table is full, it is not listed, and what looks
    // across the shells (rm -r, the one question at a time) would not see it: said in the log.
    if (free_at >= 0)
        shells[free_at] = sh;
    else
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "shell: all %d places for shells are taken: one "
                "is not listed (SHELL_MAX_SHELLS)", SHELL_MAX_SHELLS);
}

void shell_forget(shell_t *sh) {
    glob_release(&sh->glob_line);
    glob_release(&sh->glob_capture);
    for (int i = 0; i < SHELL_MAX_SHELLS; i++)
        if (shells[i] == sh)
            shells[i] = NULL;
}

shell_t *shell_nth(unsigned i) {
    for (int k = 0; k < SHELL_MAX_SHELLS; k++)
        if (shells[k] && i-- == 0)
            return shells[k];
    return NULL;
}

void shell_bind(shell_t *sh, const shell_io_t *io, void *ctx) {
    shells_add(sh);
    sh->io = io;
    sh->ctx = ctx;
    sh->glob_line = sh->glob_capture = NULL;    // a new session (shell_forget() released any)
    sh->list = NULL;            // (shell_end() did)
    sh->words = NULL;
    sh->one_line = false;
    lineedit_wipe(&sh->le);
    pend_drop(sh);              // wiped, not just forgotten: half a secret's character
    shown_forget(sh);
    sh->in = (shell_decode_t){.keys = KEYS_INIT};
    // The filter's held character dropped: nothing of a last session's output.
    sh->term = (shell_term_t){.width_query = WQ_NONE, .tt = TERMTEXT_INIT};
    sh->ask = (shell_question_t){0};
    sh->job.fn = NULL;             // a job of an earlier session was cancelled by shell_end()
    sh->job.arg = NULL;
    sh->job.key = NULL;
    sh->job.elevated = false;
    sh->job.status = sh->job.before = SHELL_OK;     // $?
    pipe_drop(sh);
    sh->ahead.len = 0;
    sh->ahead.lost = false;
    strcpy(sh->cwd, "/");
    shell_clear_history(sh);    // a new session doesn't see the last one's commands
    // The console is root. Any other channel has no user until the one that binds it says whose
    // it is (an SSH session's login); cron's and Lua's shells never do.
    if (io->console)
        shell_set_user(sh, SHELL_UID_ROOT, "root");
    else
        shell_set_user(sh, SHELL_UID_NOBODY, "");
}

void shell_set_user(shell_t *sh, uint16_t uid, const char *name) {
    shell_sudo_forget(sh);
    sh->login_uid = uid;
    snprintf(sh->login_user, sizeof(sh->login_user), "%s", name);
}

void shell_rebind(shell_t *sh, const shell_io_t *io, void *ctx) {
    shell_sudo_forget(sh);      // whoever attaches has shown only the key
    sh->io = io;
    sh->ctx = ctx;
    // The old channel may have gone in the middle of an escape sequence or a CR LF pair: its
    // decoder state would garble the first keys of the new one.
    sh->in.last_was_cr = false;
    sh->in.keys = (keys_t)KEYS_INIT;
    // Half a character held for the old terminal: dropped, not shown as '.' on the new one.
    sh->term.tt = (termtext_t)TERMTEXT_INIT;
    sh->in.tab_pressed = false;
    // A logout's or attach's refusal was for the old channel's user: on the new one, the first
    // logout or attach asks again (shell_jobs_warn()), though `lines` didn't move in between.
    sh->jobs.warned = 0;
    sh->jobs.warned_by = NULL;
}

void shell_raw_key(shell_t *sh, int key) {
    if (sh->job.fn && sh->job.key) {
        sh->job.wait = (shell_wait_t){0};   // a key ends any wait (§3.4)
        meter_id_t was = meter_enter(sh->job.meter, shell_now_us());
        list_key(sh, key);
        sh->job.key(sh, key, sh->job.arg);
        meter_leave(was, shell_now_us());
    }
}

void shell_attached(shell_t *sh) {
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        shell_bg_t *e = sh->jobs.tab[i];
        if (e)
            e->replay = e->state == SHELL_BG_RUNNING && (e->held.len || e->held.dropped);
    }
}

bool shell_worth_keeping(const shell_t *sh) {
    // A finished background job whose output hasn't been shown yet counts too.
    return shell_busy(sh) || sh->ask.fn != NULL || bg_any(sh, false);
}

const char *shell_last_command(const shell_t *sh) {
    // The commands', even while a question with its own history waits.
    return sh->hist.len ? hist_entry(sh->hist.buf, sh->hist.len, 0) : "";
}

void shell_greet(shell_t *sh) {
    char name[VERSION_NAME_MAX];
    version_name(name, sizeof name, sos_describe, sos_version);
    shell_printf(sh, "\nSOS %s\nType 'help' for commands.\n", name);
}

// A plain channel has nobody to ask and no screen: what wants one ends, and the line with it.
static void plain_check(shell_t *sh) {
    const bool screen = sh->job.fn && sh->job.key;
    if (!sh->io->plain || (!screen && !sh->ask.fn))
        return;
    if (screen) {
        end_job_quietly(sh);
        pipe_drop(sh);
    }
    for (int i = 0; i < 4 && answer_question(sh, NULL); i++)    // its owner frees what it holds; it may ask again
        ;
    question_clear(&sh->ask);
    if (sh->job.fn)                         // started by the callback
        end_job_quietly(sh);
    root_line_drop(sh);
    list_end(sh);
    own_word(sh, "needs a terminal: use ssh -t\n");
    line_not_run(sh);
}

void shell_exec_refuse(shell_t *sh, const char *why) {
    shell_eprintf(sh, "%s\n", why);
    line_wrong(sh);
}

void shell_exec(shell_t *sh, const char *line) {
    size_t n = strlen(line);
    const char *why = n >= sizeof(sh->line) ? "too long" : NULL;
    for (size_t i = 0; i < n && !why; i++)
        if ((unsigned char)line[i] < 0x20 || line[i] == 0x7f)
            why = line[i] == '\n' ? "more than one line" : "a control character in it";
    if (why) {
        shell_eprintf(sh, "%s: put it in a file, and run 'sh <file>'\n", why);
        line_wrong(sh);
        return;
    }
    memcpy(sh->line, line, n + 1);
    run_line(sh, sh->line, false);
    plain_check(sh);
    if (!sh->job.fn)
        prompt(sh);                         // none is drawn: the line's next part, or its end
}

bool shell_exec_over(const shell_t *sh, unsigned *status) {
    *status = sh->job.status;
    return !fg_running(sh) && !sh->root_line && !sh->ask.fn;    // (keys typed ahead are nobody's)
}

void shell_init(shell_t *sh, const shell_io_t *io, void *ctx) {
    shell_bind(sh, io, ctx);
    shell_greet(sh);
    prompt(sh);
}

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    chain_t *c = sh->job.chain;
    if (c && c->starting && c->cur >= 0) {  // a command of a chain starts: its job is the line's
        chain_cmd_t *m = &c->cmd[c->cur];
        m->step = step;
        m->arg = arg;
        m->running = true;
        return;
    }
    sh->job.fn = step;
    sh->job.arg = arg;
    sh->job.key = NULL;
    sh->job.wait = (shell_wait_t){0};
    loop_due_now();                     // its first step: the next pass
}

void shell_run_raw(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    shell_run_job(sh, step, arg);
    sh->raw_full = false;                   // nothing of the job before holds its keys
    sh->job.ctrl_c_first = false;
    sh->job.end_key = 0;
    chain_t *c = sh->job.chain;
    if (c && c->starting && c->cur >= 0)
        c->cmd[c->cur].raw = true;          // refused once it has started (run_chain())
    else
        sh->job.key = key;
}

void shell_run_bytes(shell_t *sh, shell_job_fn step, shell_key_fn key, void *arg) {
    shell_run_raw(sh, step, key, arg);
    sh->job.bytes = sh->job.key;
}

int shell_read_bytes(shell_t *sh, void *buf, size_t len) {
    if (sh->ahead.len) {
        size_t n = sh->ahead.len < len ? sh->ahead.len : len;
        memcpy(buf, sh->ahead.buf, n);
        sh->ahead.len -= n;
        memmove(sh->ahead.buf, sh->ahead.buf + n, sh->ahead.len);
        wipe(sh->ahead.buf + sh->ahead.len, n);
        sh->ahead.lost = false;
        return (int)n;
    }
    int n = input_read(sh, false, buf, (int)len);
    if (n > 0)
        sh->last_input_us = shell_now_us();
    return n;
}

// Asked from outside a job (the log's hold, chat, the login): about the foreground, also while
// a background job is stepped and its context is shell_t's (jobs.md §3.1).
bool shell_job_running(const shell_t *sh) {
    return fg_running(sh);
}

bool shell_raw_mode(const shell_t *sh) {
    const shell_job_t *o = sh->jobs.fg ? sh->jobs.fg : outermost(sh);
    return o ? o->fn != NULL && o->key != NULL : sh->job.fn != NULL && sh->job.key != NULL;
}

bool shell_output_piped(const shell_t *sh) {
    return to_ring(sh) || to_pipe(sh) || sh->job.route || sh->io->plain;    // a script's line: no screen of its own
}

// The command that reads now: the one that is stepped, or the last one, with its screen open. 0: none has a pipe to read.
static int chain_reader(const chain_t *c) {
    if (!c)
        return 0;
    int k = c->cur < 0 && c->screen ? chain_n(c) - 1 : c->cur;
    return k > 0 ? k : 0;
}

int shell_read_in(shell_t *sh, void *buf, size_t len) {
    chain_t *c = sh->job.chain;
    int k = chain_reader(c);
    if (!k)
        return SHELL_IN_END;
    int n = pipe_ring_get(&c->ring[k - 1], buf, len);
    if (!n)
        c->cmd[k].read_empty = true;        // it asked, and nothing has come yet
    return n;
}

bool shell_input_ready(const shell_t *sh) {
    const chain_t *c = sh->job.chain;
    int k = chain_reader(c);
    return k && (c->ring[k - 1].len || c->ring[k - 1].end);
}

bool shell_errors_kept(shell_t *sh) {
    const pipeline_t *p = err_pipe(sh);
    return p && p->err >= PIPE_ERR_NULL;
}

bool shell_input_piped(const shell_t *sh) {
    const chain_t *c = sh->job.chain;
    return c && c->cur > 0;
}

void shell_job_failed_as(shell_t *sh, unsigned status) {
    if (sh->job.status == SHELL_FAILED && status > SHELL_FAILED)    // (else a command behind it has the say)
        sh->job.status = (unsigned char)status;
}

void shell_job_failed(shell_t *sh) {
    // Ended because what follows it has enough (`tar cf - d | head -c 100`): as it says while it ends, no
    // failure.
    if (ending_quietly || (sh->job.chain && sh->job.chain->muted))
        return;
    const pipeline_t *own = own_pipe(sh);
    // Of an output that was only to come, with messages in its place (2>&1), nothing is cut.
    bool cut = !sh->job.whole && (own->err != PIPE_ERR_OUT || own->output);     // shell_job_failed_whole()
    sh->job.failed = true;
    chain_t *c = sh->job.chain;
    chain_cmd_t *m = chain_cur(sh);
    if (m && c->cur > 0 && c->ring[c->cur - 1].failed)
        cut = true;                         // of an input that was cut
    if (m) {
        m->failed = c->failed = true;
        m->broken |= cut;
        c->broken |= cut;
    }
    if (!m || c->cur == c->n - 1) {
        sh->job.pipe.failed = true;
        sh->job.pipe.broken |= cut;
        sh->job.cut |= cut;
        if (!pipe_filters(&sh->job.pipe))   // (else the last filter's result is the line's)
            sh->job.status = sh->job.misused ? SHELL_MISUSED : SHELL_FAILED;
    }
}

bool shell_screen_held(const shell_t *sh) {
    const shell_job_t *o = sh->jobs.fg ? sh->jobs.fg : outermost(sh);
    const pipeline_t *p = o ? &o->pipe : &sh->job.pipe;
    return shell_raw_mode(sh) || p->sink == PIPE_SINK_PAGER;
}

// running_only: a job that runs and isn't paused (its last step waited for room for its output,
// which only showing its output gives: a detached shell holding nothing else is idle, and
// expires, ending it). A job that prints whatever the room runs on, overwriting its oldest held
// output: it is busy.
static bool bg_any(const shell_t *sh, bool running_only) {
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        const shell_bg_t *e = sh->jobs.tab[i];
        if (e && (!running_only || (e->state == SHELL_BG_RUNNING && !e->paused)))
            return true;
    }
    return false;
}

bool shell_busy(const shell_t *sh) {
    return shell_fg_busy(sh) || bg_any(sh, true);
}

bool shell_fg_busy(const shell_t *sh) {
    return fg_running(sh) || sh->ahead.len > 0 || sh->root_line;
}

static int route_space(shell_t *sh);

static int write_space(shell_t *sh);

// A command of a line offered little room counts as held for room, not as waiting on its writer
// (chain_step()): it waits only if it says so (shell_job_wait_room()).
#define SHORT_ROOM 256

// The room of a background job's ring; none pauses it.
static int bg_space(shell_t *sh) {
    size_t room = bg_room(sh, sh->jobs.cur);
    if (!room)
        sh->jobs.cur->paused = true;     // until it writes after all (bg_put())
    if (room < RING_STEP)
        sh->jobs.cur->low_room = true;   // and if it then writes nothing: paused (bg_step())
    return room < SHELL_JOB_RING ? (int)room : SHELL_JOB_RING;
}

static int terminal_space(shell_t *sh) {
    if (!sh->io->write_space)
        return SHELL_ROOM_MAX;
    int n = sh->io->write_space(sh->ctx);
    return n > 0 ? n : 0;
}

// By the ways shell_ewrite() goes.
static int ewrite_space(shell_t *sh) {
    if (sh->job.chain && sh->job.chain->muted && chain_cur(sh))
        return SHELL_ROOM_MAX;
    const pipeline_t *to = err_pipe(sh);
    if (to && to->err == PIPE_ERR_OUT)
        return write_space(sh);
    if (to && to->err != PIPE_ERR_UNDER)
        return SHELL_FILE_SPACE;
    if (routed(sh)) {
        shell_sub_t *s = sh->job.route;
        sub_leave(sh, s);
        int n = ewrite_space(sh);
        sub_enter(sh, s);
        return n;
    }
    const pipeline_t *p = &sh->job.pipe;
    if (p->buf && ((p->sink == PIPE_SINK_PAGER && (!p->paging || p->capturing)) ||
                   (p->sink == PIPE_SINK_CAPTURE && p->capturing)))
        return SHELL_ROOM_MAX;
    if (holds_words(sh))
        return SHELL_ROOM_MAX;
    if (bg_holds(sh))
        return bg_space(sh);
    return terminal_space(sh);
}

static int offered(shell_t *sh, int n) {
    chain_cmd_t *m = chain_cur(sh);
    if (m && n < SHORT_ROOM)
        m->short_room = true;
    return n;
}

int shell_ewrite_space(shell_t *sh) { return offered(sh, ewrite_space(sh)); }

int shell_write_space(shell_t *sh) { return offered(sh, write_space(sh)); }

int shell_message_space(shell_t *sh) {
    return sh->io ? terminal_space(sh) : 0;
}

static int write_space(shell_t *sh) {
    if (to_ring(sh)) {                      // into the next command: the ring's room
        chain_t *c = sh->job.chain;
        if (c->seg[c->cur].done)
            return PIPE_RING;
        size_t room = pipe_ring_room(&c->ring[c->cur]);
        if (room < PIPE_RING / 2)
            c->ring_short[c->cur] = true;   // chain_step(): if the reader drains it, hurry
        return (int)room;
    }
    // A capture waits for no channel; the pager over a running producer writes to the channel
    // between the producer's steps, and waits for it.
    pipe_sink_t sink = sh->job.pipe.sink;
    if ((sink == PIPE_SINK_PAGER || sink == PIPE_SINK_CAPTURE) && to_pipe(sh))
        return SHELL_ROOM_MAX;
    // A script's line, unless into a file of its own: the room where the script's output goes.
    if (sh->job.route && !(sh->job.pipe.to_file && to_pipe(sh)))
        return route_space(sh);
    // A background job's terminal output: its ring's room, with what the ring may still grow
    // (jobs.md §3.2); 0 pauses the job. A `> path` line is sized as in the foreground.
    if (bg_holds(sh) && !(sh->job.pipe.to_file && to_pipe(sh)))
        return bg_space(sh);
    if (!sh->io->write_space)
        return SHELL_ROOM_MAX;
    // `> path`: the output goes to the card, not the channel, so a slow client doesn't slow it.
    if (sh->job.pipe.to_file && to_pipe(sh))
        return SHELL_FILE_SPACE;
    return terminal_space(sh);
}

bool shell_output_held(shell_t *sh) {
    // shell_write_space()'s branches before its ring's, which go elsewhere.
    if (to_ring(sh) || sh->job.route)
        return false;
    pipe_sink_t sink = sh->job.pipe.sink;
    if ((sink == PIPE_SINK_PAGER || sink == PIPE_SINK_CAPTURE) && to_pipe(sh))
        return false;
    return bg_holds(sh) && !(sh->job.pipe.to_file && to_pipe(sh));
}

static void bg_end_all(shell_t *sh);

void shell_end(shell_t *sh) {
    shell_end_because(sh, NULL);
}

// The session ends (all: its background jobs too), or only the console's foreground does.
static void end_session(shell_t *sh, const char *why, bool all) {
    sh->ending = true;
    sh->end_why = why;
    // An open question hears NULL, as Ctrl-C gives it, so its owner frees what it holds (#731;
    // a stopped job's is cancelled the same way, bg_unask()). It may ask again (the Lua prompt
    // does): a few times at most, then it is dropped below. First, so that a job its callback
    // starts is cancelled with the rest.
    for (int i = 0; i < 4 && answer_question(sh, NULL); i++)
        ;
    if (sh->job.fn) {
        shell_job_fn step = sh->job.fn;
        sh->job.fn = NULL;
        sh->job.key = NULL;
        step(sh, sh->job.arg, true);
    }
    pipe_drop(sh);
    if (all)
        bg_end_all(sh);
    sh->ending = false;
    sh->end_why = NULL;
    time_off(&sh->job);         // a timed line the session ended: nothing to say
    not_elevated(sh);
    shell_sudo_forget(sh);
    root_line_drop(sh);
    list_end(sh);
    sh->in.fresh = false;
    question_clear(&sh->ask);
    shell_clear_history(sh);    // the session's commands don't wait in RAM for the next one
    // Nor what was typed: the line being edited, the last line entered (an answer, a password
    // the question refused) and input typed ahead (#537).
    lineedit_wipe(&sh->le);
    wipe(sh->line, sizeof(sh->line));
    shell_ahead_drop(sh);
    pend_drop(sh);
}

void shell_end_because(shell_t *sh, const char *why) {
    end_session(sh, why, true);
}

void shell_end_foreground_because(shell_t *sh, const char *why) {
    end_session(sh, why, false);
}

// --- background jobs (docs/design/jobs.md §3) --------------------------------------------------
// A background job's context is parked in its entry; around each of its steps it is swapped into
// shell_t and the foreground's set aside (bg_enter(), bg_leave()), so the job's calls work on its
// own pipeline and chain. What it prints for the terminal goes into its ring (bg_put()), shown
// later by a foreground job of the shell's own (show_step()): the done notice, or `jobs -o`.

#define SHOW_PASS 1024                  // held output shown in one step at most
enum { SHOW_NONE, SHOW_OUT, SHOW_NOTICE, SHOW_FG };  // shell_bg_t.showing

static size_t held_total;               // bytes of rings allocated, all shells (SHELL_HELD_MAX)

__attribute__((weak)) uint64_t shell_now_us(void) {
    return 0;
}

// Builds whose command module has no lock: the tables Tab offers are all of them.
__attribute__((weak)) const shell_cmd_t *const *shell_all_tables(void) {
    return shell_command_tables(NULL);
}

__attribute__((weak)) bool shell_locked(const shell_t *sh) {
    (void)sh;
    return false;
}

static bool bg_holds(const shell_t *sh) {
    return sh->jobs.cur && !sh->jobs.msg_aside;
}

// Bytes of ring this shell holds, all its entries.
static size_t shell_held(const shell_t *sh) {
    size_t n = 0;
    for (int i = 0; i < SHELL_BG_MAX; i++)
        n += sh->jobs.tab[i] ? sh->jobs.tab[i]->held.cap : 0;
    return n;
}

// The board's held output is full: no ring may grow by a step (but a shell's first, below).
static bool held_full(void) {
    return held_total + RING_STEP > SHELL_HELD_MAX;
}

// The room a ring has for the job's next output: what is free in it, and what it may still grow
// by in whole steps, within its own SHELL_JOB_RING and the board's SHELL_HELD_MAX. A shell that
// holds no ring may always take one step, the board full or not (§3.2): every shell can run a
// background job, whatever other shells hold; the board goes over by a step a shell at most.
static size_t bg_room(const shell_t *sh, const shell_bg_t *e) {
    size_t grow = SHELL_JOB_RING - e->held.cap;
    size_t left = held_total < SHELL_HELD_MAX ? SHELL_HELD_MAX - held_total : 0;
    left -= left % RING_STEP;
    if (left < RING_STEP && !shell_held(sh))
        left = RING_STEP;
    if (grow > left)
        grow = left;
    return e->held.cap - e->held.len + grow;
}

static void ring_free(shell_bg_t *e) {
    if (e->held.buf) {
        heap_release(HEAP_EDIT, e->held.buf);
        held_total -= e->held.cap;
        loop_wake(WAKE_LOOP);           // the board's held output has room for other rings
    }
    holdbuf_init(&e->held, NULL, 0);
}

// Keep a background job's terminal output: the ring grows as needed (through the reserve check,
// #541); what still doesn't fit pushes out the oldest, counted for the replay's note.
static void bg_put(shell_t *sh, const char *buf, size_t len) {
    holdbuf_t *h = &sh->jobs.cur->held;
    if (len)
        sh->jobs.cur->paused = false;        // it prints whatever the room: it isn't waiting
    while (h->len + len > h->cap && h->cap < SHELL_JOB_RING &&
           (!held_full() || !shell_held(sh))) {    // a shell's first step: always (bg_room())
        size_t cap = h->cap + RING_STEP;
        char *b = heap_alloc_or_reclaim(HEAP_EDIT, cap);
        if (!b)
            break;
        char *old = h->buf;
        size_t was = h->cap;
        holdbuf_move(h, b, cap);
        heap_release(HEAP_EDIT, old);
        held_total += cap - was;
    }
    if (!h->cap) {                      // no room at all: lost, and said so when shown
        h->dropped += len;
        if (len)
            h->dropped_last = buf[len - 1];
        return;
    }
    holdbuf_put(h, buf, len);
}

// Release an entry of this shell's, with what it held: nothing may use `e` after.
static void bg_free(shell_t *sh, shell_bg_t *e) {
    ring_free(e);
    meter_drop(&e->meter);              // a notice nobody saw; and a line that ended without one
    meter_drop(&e->job.meter);
    for (int i = 0; i < SHELL_BG_MAX; i++)
        if (sh->jobs.tab[i] == e)
            sh->jobs.tab[i] = NULL;
    wipe(e, sizeof(*e));                // what was typed doesn't stay in the heap (the line)
    heap_release(HEAP_SHELL, e);
}

// shell_t's running context into `c`, leaving shell_t's idle; and back. The pipeline's stages
// point back at the pipeline they are in: pipe_move() turns them.
static void ctx_take(shell_t *sh, shell_job_t *c) {
    *c = sh->job;
    pipe_move(&c->pipe, &sh->job.pipe);
    sh->job = (shell_job_t){0};
    pipe_reset(&sh->job.pipe);
}

static void ctx_give(shell_t *sh, const shell_job_t *c) {
    sh->job = *c;
    sh->job.time_cancel = false;        // the foreground's only, never carried
    pipe_move(&sh->job.pipe, &c->pipe);
}

static void bg_enter(shell_t *sh, shell_bg_t *e, shell_job_t *fg) {
    ctx_take(sh, fg);
    ctx_give(sh, &e->job);
    sh->jobs.fg = fg;
    sh->jobs.cur = e;
}

static void bg_leave(shell_t *sh, shell_bg_t *e) {
    ctx_take(sh, &e->job);
    ctx_give(sh, sh->jobs.fg);
    sh->jobs.fg = NULL;
    sh->jobs.cur = NULL;
    sh->jobs.msg_aside = false;
}

static uint32_t touch_count;             // shell_bg_t.touched

// After a background job's start or step, in its context: `more`, it runs on. A job that asked a
// question, or turned raw (a full-screen program), is STOPPED (§3.4): kept as it is, its question
// in the entry, until `fg` brings it forward (or `kill`). A job that has ended is DONE, for its
// notice.
// Owners for bigjob: a count, never 0 (none yet) and never a pointer bigjob could confuse with
// another's (no other caller passes one). 2^32 lines wrap only after decades of typing.
static uint32_t owner_count;

const void *shell_job_owner(shell_t *sh) {
    if (!sh->job.owner) {                       // the line's first command that asks: given now
        if (!++owner_count)
            ++owner_count;
        sh->job.owner = owner_count;
    }
    return (const void *)(uintptr_t)sh->job.owner;
}

unsigned shell_job_number(const shell_t *sh, const void *line) {
    for (int i = 0; line && i < SHELL_BG_MAX; i++) {
        const shell_bg_t *b = sh->jobs.tab[i];  // (the one being stepped is the one that asks)
        if (b && b != sh->jobs.cur && (const void *)(uintptr_t)b->job.owner == line)
            return b->id;
    }
    return 0;
}

void shell_bigjob_busy(shell_t *sh, const char *prefix, const char *other) {
    const void *holder = bigjob_holder();
    // Asked from a background job: the foreground's owner is set aside in sh->jobs.fg. (Asked from
    // the foreground, its own owner can't be the holder: it would have been let in.)
    if (holder && sh->jobs.cur && sh->jobs.fg && sh->jobs.fg->owner &&
        holder == (const void *)(uintptr_t)sh->jobs.fg->owner) {
        shell_eprintf(sh, "%sbusy: %s is running in the foreground\n", prefix, other);
        return;
    }
    for (int i = 0; holder && i < SHELL_BG_MAX; i++) {
        const shell_bg_t *b = sh->jobs.tab[i];
        // The entry being stepped has its context in shell_t: it is the one asking.
        if (b && b != sh->jobs.cur && b->job.owner &&
            holder == (const void *)(uintptr_t)b->job.owner) {
            shell_eprintf(sh, "%sbusy: %s is running in job %u\n", prefix, other, b->id);
            return;
        }
    }
    shell_eprintf(sh, "%s" BIGJOB_BUSY_FMT, prefix, other);
}

static void bg_settle(shell_t *sh, shell_bg_t *e, bool more, bool cancel) {
    if (!cancel && (e->ask.fn || (sh->job.key && more))) {
        if (!more) {                    // it asked as it ended: only the question is left
            sh->job.fn = NULL;
            sh->job.arg = NULL;
            sh->job.key = NULL;
        }
        e->state = SHELL_BG_STOPPED;
        e->why = sh->job.key ? "needs the screen" : "asks a question";
        e->told = false;
        e->touched = ++touch_count;
        return;
    }
    if (more)
        return;
    e->failed |= sh->job.pipe.failed || sh->job.failed;
    sh->job.fn = NULL;
    sh->job.arg = NULL;
    sh->job.key = NULL;
    if (sh->job.pipe.pending) {
        if (cancel)
            pipe_drop(sh);
        else
            pipe_finish(sh);            // the terminal sink: the filters' last lines, held
        e->failed |= sh->job.failed;    // a file that couldn't be closed
    }
    sh->job.pipe.first = NULL;              // closed above, or never opened
    pipe_reset(&sh->job.pipe);
    if (sh->job.timed) {                    // `time ... &` (#1001): its time goes with its notice
        e->timed = true;
        e->took_us = shell_now_us() - sh->job.time_from_us;
        e->meter = sh->job.meter;
        sh->job.meter = 0;
        sh->job.timed = false;
    }
    e->state = SHELL_BG_DONE;
}

// A background job's question is cancelled as Ctrl-C cancels one: its callback hears NULL and
// frees what it holds (it may ask again: a few times at most).
static void bg_unask(shell_t *sh, shell_bg_t *e) {
    for (int i = 0; i < 4 && e->ask.fn; i++) {
        shell_question_t q = e->ask;
        memset(&e->ask, 0, sizeof(e->ask));
        answer_give(sh, &q, NULL);
    }
    question_clear(&e->ask);
}

// Its question went, and there was nothing else left of it: its filters and its file are closed, and it has ended, for
// its notice. Also while another job of this shell steps.
static void bg_gone(shell_t *sh, shell_bg_t *e) {
    shell_job_t *const fg = sh->jobs.fg;
    shell_bg_t *const cur = sh->jobs.cur;
    const bool aside = sh->jobs.msg_aside;
    shell_job_t here;
    bg_enter(sh, e, &here);
    pipe_drop(sh);
    bg_leave(sh, e);
    sh->jobs.fg = fg;
    sh->jobs.cur = cur;
    sh->jobs.msg_aside = aside;
    e->state = SHELL_BG_DONE;
    e->failed = true;
    e->why = NULL;
}

// What was being typed when the question went: the rest of that line, which is no command.
static void line_ignored(shell_t *sh, char *answer, void *arg) {
    (void)sh;
    (void)arg;
    if (answer)
        wipe(answer, strlen(answer));
}

// Whether it is this question: `fn`'s, asked with *arg (NULL: with any).
static bool is_question(const shell_question_t *q, shell_answer_fn fn, const void *const *arg);
static void bg_step(shell_t *sh, shell_bg_t *e, bool cancel);

bool shell_question_cancel(shell_t *sh, shell_answer_fn fn, const char *note) {
    if (!fn)
        return false;
    if (is_question(&sh->ask, fn, NULL) && !sh->jobs.cur) {
        // As Ctrl-C leaves a question, but the note comes as any asynchronous note does: the
        // prompt and what was typed at it are erased, the note printed, and the prompt drawn
        // again below it.
        // Whoever is typing an answer, or was asked for a secret, may not have seen the note yet:
        // the line up to Enter is read unseen and dropped, never run as a command.
        const bool typing = sh->ask.secret || sh->le.len;
        history_edited(sh);
        if (sh->hist.search.on) {           // Ctrl-R: the search ends with the question, the line
            search_end(sh, false);          // typed before it with it (as the search's Ctrl-C)
            sh->hist.pos = -1;
            draft_wipe(sh);
        }
        shell_hide_input(sh);
        if (!sh->term.at_line_start)
            shell_printf(sh, "\n");
        shell_printf(sh, "%s\n", note);
        // A `time <line>` that asked: the wait for an answer is not the command's time, and
        // nobody here stopped it: no timing line follows (Ctrl-C's says "stopped by Ctrl-C").
        time_off(&sh->job);
        lineedit_wipe_kill(&sh->le);
        lineedit_clear(&sh->le);
        pend_drop(sh);
        shown_forget(sh);
        unask_aside(sh);
        if (typing && !sh->ask.fn) {
            shell_ask(sh, "Enter goes on: ", true, line_ignored, NULL);
            sh->ask.elevated = 0;           // whoever types, not the line that asked
        }
        list_end(sh);                       // nobody has answered: the rest doesn't run
        if (!sh->job.fn)
            prompt(sh);
        return true;
    }
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        shell_bg_t *e = sh->jobs.tab[i];
        if (!e || e->state != SHELL_BG_STOPPED || !is_question(&e->ask, fn, NULL))
            continue;
        shell_hide_input(sh);               // to the terminal, not into what a line runs into
        shell_printf(sh, "%s\n", note);
        if (part_question(&e->ask) != &e->ask) {    // of a line of several parts: all of it ends
            shell_show_input(sh);
            bg_step(sh, e, true);
            e->failed = true;
            e->why = NULL;
            return true;
        }
        // What its callback says of its line isn't the foreground's, which may be running.
        shell_job_t *j = &sh->job;
        chain_t *const chain = j->chain;
        const bool failed = j->failed, misused = j->misused, cut = j->cut, pfailed = j->pipe.failed, broken = j->pipe.broken;
        j->chain = NULL;
        bg_unask(sh, e);
        j->chain = chain;
        j->failed = failed;
        j->misused = misused;
        j->cut = cut;
        j->pipe.failed = pfailed;
        j->pipe.broken = broken;
        shell_show_input(sh);
        if (!e->job.fn)
            bg_gone(sh, e);
        return true;
    }
    return false;
}

static bool is_question(const shell_question_t *q, shell_answer_fn fn, const void *const *arg) {
    q = part_question(q);
    return q->fn == fn && (!arg || q->arg == *arg);
}

// The stopped background job that asks this question, or NULL.
static const shell_bg_t *bg_asking(const shell_t *sh, shell_answer_fn fn, const void *const *arg) {
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        const shell_bg_t *e = sh->jobs.tab[i];
        if (e && e->state == SHELL_BG_STOPPED && is_question(&e->ask, fn, arg))
            return e;
    }
    return NULL;
}

static bool pending(const shell_t *sh, shell_answer_fn fn, const void *const *arg) {
    if (!fn)
        return false;
    // The foreground's, also while a background job steps.
    return is_question(&sh->ask, fn, arg) || bg_asking(sh, fn, arg) != NULL;
}

bool shell_question_pending(const shell_t *sh, shell_answer_fn fn) {
    return pending(sh, fn, NULL);
}

bool shell_question_pending_by(const shell_t *sh, shell_answer_fn fn, const void *arg) {
    return pending(sh, fn, &arg);
}

bool shell_question_is_root(const shell_t *sh, shell_answer_fn fn) {
    const shell_bg_t *e = is_question(&sh->ask, fn, NULL) ? NULL : bg_asking(sh, fn, NULL);
    const shell_question_t *q = e ? &e->ask : &sh->ask;
    return fn && is_question(q, fn, NULL) && sh->io && (q->elevated || shell_user_is_root(shell_login_uid(sh)));
}

uint64_t shell_question_started_us(const shell_t *sh, shell_answer_fn fn) {
    if (is_question(&sh->ask, fn, NULL))
        return sh->ask.started_us;
    const shell_bg_t *e = bg_asking(sh, fn, NULL);
    return e ? e->ask.started_us : shell_now_us();
}

bool shell_question_shown(const shell_t *sh, shell_answer_fn fn) {
    return fn && is_question(&sh->ask, fn, NULL);
}

static void list_dropped(shell_t *sh, shell_question_t *q);

// The same for a background line's part: `|| b` runs there.
static void bg_list_dropped(shell_t *sh, shell_bg_t *e) {
    shell_job_t *const fg = sh->jobs.fg;
    shell_bg_t *const cur = sh->jobs.cur;
    const bool aside = sh->jobs.msg_aside;
    shell_job_t here;
    bg_enter(sh, e, &here);
    e->state = SHELL_BG_RUNNING;
    e->why = NULL;
    list_dropped(sh, &e->ask);
    bg_settle(sh, e, sh->job.fn != NULL, false);
    bg_leave(sh, e);
    sh->jobs.fg = fg;
    sh->jobs.cur = cur;
    sh->jobs.msg_aside = aside;
}

// The question goes with nobody's answer. In the foreground its part has failed: `|| b` runs, as after a program
// that was killed while it ran.
static void drop(shell_t *sh, shell_answer_fn fn, const void *const *arg) {
    if (!fn)
        return;
    if (is_question(&sh->ask, fn, arg) && !sh->jobs.cur) {
        lineedit_clear(&sh->le);        // a half-typed answer must not become a command line
        pend_drop(sh);
        if (part_question(&sh->ask) != &sh->ask) {
            shell_question_t q = sh->ask;
            sh->ask = (shell_question_t){0};
            list_dropped(sh, &q);
            if (sh->job.fn || sh->ask.fn)
                return;                 // the rest of its line runs on
        }
        shell_cancel_question(sh);
        shell_job_failed(sh);
        line_over(sh);
        if (sh->list && !sh->job.fn)
            list_goes_on(sh);           // no prompt() comes: the owner shows the input again
    }
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        shell_bg_t *e = sh->jobs.tab[i];
        if (!e || e->state != SHELL_BG_STOPPED || !is_question(&e->ask, fn, arg))
            continue;
        if (part_question(&e->ask) != &e->ask) {
            bg_list_dropped(sh, e);
            continue;
        }
        memset(&e->ask, 0, sizeof(e->ask));
        if (!e->job.fn)
            bg_gone(sh, e);
    }
}

void shell_question_drop(shell_t *sh, shell_answer_fn fn) {
    if (is_question(&sh->ask, fn, NULL) && !sh->jobs.cur)
        list_end(sh);                   // its connection has gone (chat_unregister()): the rest doesn't run
    drop(sh, fn, NULL);
}

void *shell_question_arg(const shell_t *sh, shell_answer_fn fn) {
    const shell_question_t *q = part_question(&sh->ask);
    return fn && q->fn == fn ? q->arg : NULL;
}

void shell_question_drop_by(shell_t *sh, shell_answer_fn fn, const void *arg) {
    drop(sh, fn, &arg);
}

static bool job_matches(const shell_job_t *j, shell_job_fn fn, const void *arg) {
    return j->fn == fn && j->arg == arg;
}

static bool list_part_is(const shell_t *sh, shell_job_fn fn, const void *arg);

bool shell_job_is(const shell_t *sh, shell_job_fn fn, const void *arg) {
    if (!fn)
        return false;
    if (job_matches(&sh->job, fn, arg) || (sh->jobs.fg && job_matches(sh->jobs.fg, fn, arg)))
        return true;
    for (int i = 0; i < SHELL_BG_MAX; i++)
        if (sh->jobs.tab[i] && job_matches(&sh->jobs.tab[i]->job, fn, arg))
            return true;
    return list_part_is(sh, fn, arg);
}

// One step of a background job (or its cancel: `kill`, the session's end).
static void bg_step_in(shell_t *sh, shell_bg_t *e, bool cancel) {
    shell_job_t fg;
    bg_enter(sh, e, &fg);
    e->paused = false;                  // set again if this step finds no room and waits
    e->low_room = e->wrote = false;
    if (!cancel) {                      // tee and `>` sync a stalled stream
        pipe_tick(&sh->job.pipe);
        chain_tick(sh);
    }
    bool more = false;
    sh->job.wait = (shell_wait_t){0};
    if (sh->job.fn) {
        more = sh->job.fn(sh, sh->job.arg, cancel);
        if (more && !cancel)
            wait_tick_cap(sh);
        // Offered less than a ring step and wrote nothing: a paced producer (cat, tar's
        // listing) wanting more room than is left, as good as paused (the 0 case above). A job
        // waiting on the network with a nearly full ring counts too: its next write would pause
        // it anyway, and its own timeouts are far shorter than a detached shell's 30 minutes.
        if (more && !cancel && e->low_room && !e->wrote)
            e->paused = true;
        if (more && !cancel && sh->job.pipe.pending && sh->job.pipe.done) {
            end_job_quietly(sh);        // head has its lines
            more = false;
        }
        if (!more || cancel) {          // it has ended: never stepped again (a question it asked
            sh->job.fn = NULL;             // on its way out stops it with only that question
            sh->job.arg = NULL;         // left, bg_settle())
            sh->job.key = NULL;
        }
    }
    if (cancel) {                       // as in the foreground: the job first, then its question
        bg_unask(sh, e);
        if (sh->job.fn) {                  // the callback started one: not this job's to run
            shell_job_fn step = sh->job.fn;
            void *arg = sh->job.arg;
            sh->job.fn = NULL;
            sh->job.arg = NULL;
            sh->job.key = NULL;
            step(sh, arg, true);
        }
    }
    bg_settle(sh, e, more && !cancel, cancel);
    bg_leave(sh, e);
}

static void bg_step(shell_t *sh, shell_bg_t *e, bool cancel) {
    meter_id_t was = meter_enter(e->job.meter, shell_now_us());
    bg_step_in(sh, e, cancel);
    meter_leave(was, shell_now_us());
}

// One step of one running background job a pass, in turn (§3.2). A job that waits takes no turn
// (wake-on-event.md §3.4).
static bool bg_steppable(const shell_bg_t *e) {
    // Not while `fg` shows what it held: it would add as fast as that drains.
    return e && e->state == SHELL_BG_RUNNING && e->showing != SHOW_FG;
}

static void bg_poll(shell_t *sh) {
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        int k = (sh->jobs.turn + i) % SHELL_BG_MAX;
        shell_bg_t *e = sh->jobs.tab[k];
        if (bg_steppable(e) && !job_held(&e->job)) {
            sh->jobs.turn = (unsigned char)((k + 1) % SHELL_BG_MAX);
            bg_step(sh, e, false);
            break;
        }
    }
    for (int k = 0; k < SHELL_BG_MAX; k++)  // when each one's next turn is due (job_due())
        if (bg_steppable(sh->jobs.tab[k]) && sh->jobs.tab[k]->job.fn)
            job_due(&sh->jobs.tab[k]->job);
}

// The session ends: every background job is cancelled and its entry freed, output and all.
static void bg_end_all(shell_t *sh) {
    unsigned n = bg_count(sh);
    if (n)                              // a detached shell's expiry ends them too: say so
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "shell: %u background job%s ended (%s)", n,
                n == 1 ? "" : "s", sh->end_why ? sh->end_why : "the session ended");
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        shell_bg_t *e = sh->jobs.tab[i];
        if (!e)
            continue;
        if (e->state != SHELL_BG_DONE)
            bg_step(sh, e, true);
        bg_free(sh, e);
    }
}

static unsigned bg_count(const shell_t *sh) {
    unsigned n = 0;
    for (int i = 0; i < SHELL_BG_MAX; i++)
        n += sh->jobs.tab[i] != NULL;
    return n;
}

void shell_end_background(shell_t *sh, const char *why) {
    if (!bg_count(sh) || sh->jobs.cur)
        return;
    sh->ending = true;
    sh->end_why = why;
    bg_end_all(sh);
    sh->ending = false;
    sh->end_why = NULL;
}

// Showing a ring: a foreground job of the shell's own, sized by the channel like any output, so
// a slow SSH client gets it a pass at a time. Ctrl-C ends it (the rest isn't shown).
static void show_end(shell_t *sh, shell_bg_t *e, bool cancelled) {
    unsigned char how = e->showing;
    e->showing = SHOW_NONE;
    // Ctrl-C while `fg` shows what a job held: the job was being brought to the foreground, so
    // Ctrl-C is for it, as on any foreground job (the Reviewer's decision, 2026-12-02). Its end
    // and what it says are shown as its notice.
    if (how == SHOW_FG && cancelled && !shell_ending(sh) && e->state != SHELL_BG_DONE) {
        bg_step(sh, e, true);
        e->failed = true;
        return;
    }
    // A notice cut by the session's end (the console locking) stays, to be shown again. One cut
    // by Ctrl-C (it starts by itself at the prompt, so the Ctrl-C may have been meant for the
    // line) keeps what is left too, for `jobs -o`, and isn't started again by itself.
    if (how == SHOW_NOTICE && cancelled && !shell_ending(sh) &&
        (e->held.len || e->held.dropped)) {
        e->kept = true;
        shell_printf(sh, "[%u] the rest is kept: 'jobs -o %%%u' shows it\n", e->id, e->id);
        return;
    }
    if (how == SHOW_NOTICE && !(cancelled && shell_ending(sh))) {
        bg_free(sh, e);
        return;
    }
    if (!e->held.len && !e->held.dropped)
        ring_free(e);                   // grown again from the next byte
}

static bool fg_install(shell_t *sh, shell_bg_t *e);

// `arg` is the entry's place in the table, not the entry: shell_end_background() may release it
// while it is shown (the client's input ended), and another job's may be there by the next step.
static bool show_step(shell_t *sh, void *arg, bool cancel) {
    shell_bg_t *e = *(shell_bg_t **)arg;
    if (!e || e->showing == SHOW_NONE)
        return false;
    holdbuf_t *h = &e->held;
    if (cancel) {
        show_end(sh, e, true);
        return false;
    }
    if (e->showing == SHOW_FG && !h->len && !h->dropped) {
        e->showing = SHOW_NONE;         // shown: the job itself comes forward, and replaces this
        return fg_install(sh, e);       // one as the shell's job (or its question is posed)
    }
    if (h->dropped) {                   // older output was lost: say so, from a whole line
        size_t skip = 0;
        if (h->dropped_last != '\n') {
            size_t i = 0;
            while (i < h->len && h->buf[(h->start + i) % h->cap] != '\n')
                i++;
            skip = i < h->len ? i + 1 : 0;  // no newline at all: shown as it is
        }
        for (size_t left = skip; left;) {
            char tmp[64];
            left -= holdbuf_get(h, tmp, left < sizeof(tmp) ? left : sizeof(tmp));
        }
        shell_printf(sh, "[... %u bytes not shown ...]\n", (unsigned)(h->dropped + skip));
        h->dropped = 0;
        h->dropped_last = '\n';
        return true;
    }
    if (!h->len) {
        show_end(sh, e, false);
        return false;
    }
    // Up to SHOW_PASS a step, in pieces of the buffer. "\n" goes out as "\r\n", and with a reader
    // that has stopped, what doesn't fit is lost: a piece is half of what's left, and counted.
    int space = shell_write_space(sh);
    size_t left = space > 0 ? (size_t)space : 0;
    if (left > SHOW_PASS)
        left = SHOW_PASS;
    bool took = false;
    while (left >= 2 && h->len) {
        char buf[256];
        size_t n = holdbuf_get(h, buf, left / 2 < sizeof(buf) ? left / 2 : sizeof(buf));
        shell_write(sh, buf, n);
        for (size_t i = 0; i < n; i++)
            left -= buf[i] == '\n' ? 2 : 1;
        took = true;
    }
    if (took)
        loop_wake(WAKE_LOOP);           // room in the ring for a job that waits for it; none
                                        // when the client took nothing, or no pass would sleep
    return true;
}

// Show what entry `e` holds, as `how` (SHOW_*): the shell's job from here.
static void show_start(shell_t *sh, shell_bg_t *e, unsigned char how) {
    for (int i = 0; i < SHELL_BG_MAX; i++)
        if (sh->jobs.tab[i] == e) {
            e->showing = how;
            shell_run_job(sh, show_step, (void *)&sh->jobs.tab[i]);
        }
}

// "[n] done: <line>" (failed, killed), then its held output, shown by a job; the entry is freed
// once all of it has been shown.
static void notice_start(shell_t *sh, shell_bg_t *e) {
    if (e->why && strcmp(e->why, "killed"))
        shell_printf(sh, "[%u] failed: %s (%s)\n", e->id, e->line, e->why);
    else
        shell_printf(sh, "[%u] %s: %s\n", e->id, e->why ? e->why : e->failed ? "failed" : "done",
                     e->line);
    if (e->timed) {
        e->timed = false;
        time_line(sh, e->took_us, e->why && !strcmp(e->why, "killed") ? " (killed)"
                                  : e->failed ? " (failed)" : "");
        time_figures(sh, e->meter);
        meter_drop(&e->meter);
    }
    if (!e->held.len && !e->held.dropped) {
        bg_free(sh, e);
        return;
    }
    show_start(sh, e, SHOW_NOTICE);
}

// At the prompt, nothing typed ahead or asked: the notice of the finished job with the lowest
// number (§3.3, 4). Not behind the console's lock, and not into a detached shell's ring, where it
// could be overwritten before anyone sees it: those wait for the login, or for `attach`.
static void bg_notice(shell_t *sh) {
    if (!sh->io || sh->io->detached || shell_locked(sh) || sh->job.fn || sh->ask.fn ||
        sh->ahead.len || sh->hist.search.on || sh->term.redraw || sh->term.redraw_held ||
        sh->root_line || sh->list)          // `sudo`'s line comes first: the next pass runs it
        return;
    shell_bg_t *e = NULL;
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        shell_bg_t *b = sh->jobs.tab[i];
        if (!b)
            continue;
        // After `attach` (shell_attached()): a running job's held output, once. A job that
        // has ended or stopped since says so in its own notice (its output with it, or kept
        // for `fg`), and one already shown (`jobs -o`) has nothing left: neither replays.
        if (b->replay && (b->state != SHELL_BG_RUNNING || b->showing ||
                          (!b->held.len && !b->held.dropped)))
            b->replay = false;
        bool due = (b->state == SHELL_BG_DONE && !b->showing && !b->kept) ||
                   (b->state == SHELL_BG_STOPPED && !b->told) || b->replay;
        if (due && (!e || b->id < e->id))
            e = b;
    }
    if (!e)
        return;
    shell_hide_input(sh);
    if (e->replay) {                        // "[n] running: <line>", then what it held
        e->replay = false;
        shell_printf(sh, "[%u] running: %s\n", e->id, e->line);
        show_start(sh, e, SHOW_OUT);
    } else if (e->state == SHELL_BG_STOPPED) {  // one line; its output stays held for `fg`
        e->told = true;
        shell_printf(sh, "[%u] stopped: %s (%s; 'fg %%%u')\n", e->id, e->line, e->why, e->id);
    } else {
        notice_start(sh, e);
    }
    if (!sh->job.fn)
        shell_show_input(sh);
}

// The flags of the command `name` in this shell's tables (0: none, or no such command).
static unsigned flags_in(const shell_cmd_t *const *t, const char *name) {
    for (; t && *t; t++)
        for (const shell_cmd_t *c = *t; c->name; c++)
            if (!strcmp(c->name, name))
                return c->flags;
    return 0;
}

static unsigned cmd_flags(shell_t *sh, const char *name) {
    return flags_in(shell_command_tables(sh), name);
}

// A new entry for `<line> &` or Ctrl-Z, within the caps (§3.2), with its id, RUNNING; NULL after
// saying why, no memory for it included. Every entry counts: running, stopped, or finished with its
// notice not yet shown.
static shell_bg_t *bg_admit(shell_t *sh, const char *who) {
    shell_bg_t **slot = NULL;
    unsigned ids = 0;
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        if (sh->jobs.tab[i])
            ids |= 1u << sh->jobs.tab[i]->id;
        else if (!slot)
            slot = &sh->jobs.tab[i];
    }
    if (!slot) {
        own_word(sh, "%s: this shell has %d background jobs already ('jobs')\n", who,
                      SHELL_BG_MAX);
        return NULL;
    }
    unsigned board = 0;
    shell_t *o;
    for (unsigned i = 0; (o = shell_nth(i)) != NULL; i++)
        board += bg_count(o);
    // The board's count, except for a shell's first entry: every shell can run one background
    // job, whatever the others hold (§3.2); the board goes over by one a shell at most.
    if (board >= SOS_JOBS_BG_MAX && ids) {
        own_word(sh, "%s: too many background jobs (%u on the board)\n", who, board);
        return NULL;
    }
    unsigned id = 1;
    while (ids & (1u << id))
        id++;
    // In SRAM as the shell is (psram.md §3.3): it holds a line as typed.
    shell_bg_t *e = heap_zalloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*e));
    if (!e) {
        own_word(sh, "%s: out of memory for a background job\n", who);
        return NULL;
    }
    holdbuf_init(&e->held, NULL, 0);
    e->state = SHELL_BG_RUNNING;
    e->id = (unsigned char)id;
    return *slot = e;
}

// `[%]n`: this shell's background job with that id, or NULL after saying so.
static shell_bg_t *job_named(shell_t *sh, const char *cmd, const char *arg) {
    const char *p = arg[0] == '%' ? arg + 1 : arg;
    unsigned id = 0;
    while (*p >= '0' && *p <= '9' && id < 100)
        id = id * 10 + (unsigned)(*p++ - '0');
    if (!*p && id)
        for (int i = 0; i < SHELL_BG_MAX; i++)
            if (sh->jobs.tab[i] && sh->jobs.tab[i]->id == id)
                return sh->jobs.tab[i];
    shell_eprintf(sh, "%s: no job %s in this shell ('jobs')\n", cmd, arg);
    shell_job_failed(sh);
    return NULL;
}

static bool in_foreground(shell_t *sh, const char *cmd) {
    if (sh->job.route) {                // a script's line, whatever shell it borrows
        shell_eprintf(sh, "%s: a shell's jobs are its own: not in a script\n", cmd);
        shell_job_failed(sh);
        return false;
    }
    if (sh->job.pipe.sink == PIPE_SINK_CAPTURE) {   // watch's line: the shell's context is watch's
        shell_eprintf(sh, "%s: not under watch\n", cmd);
        shell_job_failed(sh);
        return false;
    }
    if (!sh->jobs.cur)
        return true;
    shell_eprintf(sh, "%s: not in the background\n", cmd);
    shell_job_failed(sh);
    return false;
}

static void age_text(char *buf, size_t size, uint64_t us) {
    unsigned long s = (unsigned long)(us / 1000000);
    if (s < 120)
        snprintf(buf, size, "%lu s", s);
    else if (s < 7200)
        snprintf(buf, size, "%lu min", s / 60);
    else
        snprintf(buf, size, "%lu h", s / 3600);
}

// shell/ps_cmd.c's, where there is a core 1.
__attribute__((weak)) uint32_t shell_job_runid(const shell_t *sh, unsigned job) {
    (void)sh, (void)job;
    return 0;
}

void shell_jobs_command(shell_t *sh, int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "-o")) {
        if (!in_foreground(sh, argv[0]))
            return;
        shell_bg_t *e = job_named(sh, argv[0], argv[2]);
        if (!e)
            return;
        if (e->state == SHELL_BG_DONE) {    // finished: its notice, now
            notice_start(sh, e);
            return;
        }
        if (!e->held.len && !e->held.dropped) {
            shell_printf(sh, "[%u] no output held%s\n", e->id,
                         e->paused && held_full()
                         ? " (paused: the board's held output is full: other shells hold it)" : "");
            return;
        }
        show_start(sh, e, SHOW_OUT);
        return;
    }
    if (argc != 1) {
        shell_eprintf(sh, "usage: jobs [-o %%<n>]\n");
        shell_job_misused(sh);
        return;
    }
    uint64_t now = shell_now_us();
    bool any = false;
    for (unsigned id = 1; id <= SHELL_BG_MAX + 1; id++) {
        for (int i = 0; i < SHELL_BG_MAX; i++) {
            const shell_bg_t *e = sh->jobs.tab[i];
            if (!e || e->id != id)
                continue;
            any = true;
            char age[16];
            age_text(age, sizeof(age), now > e->started_us ? now - e->started_us : 0);
            const char *state = e->state == SHELL_BG_RUNNING ? "running"
                                : e->state == SHELL_BG_STOPPED ? "stopped" : "done";
            const char *note = "";
            if (e->state == SHELL_BG_RUNNING && e->paused)
                note = !e->held.len && held_full()
                       ? "  (paused: the board's held output is full)"
                       : "  (paused: 'jobs -o' shows its output)";
            else if (e->state == SHELL_BG_STOPPED && e->why)
                note = !strcmp(e->why, "asks a question") ? "  (asks a question)"
                                                           : "  (needs the screen)";
            else if (e->state == SHELL_BG_DONE && e->failed)
                note = "  (failed)";
            char number[20] = "";
            uint32_t run = e->state == SHELL_BG_DONE ? 0 : shell_job_runid(sh, e->id);
            if (run)
                snprintf(number, sizeof(number), "  (ID %lu)", (unsigned long)run);
            shell_printf(sh, "[%u] %-7s %7s  %s%s%s\n", e->id, state, age, e->line, number, note);
            if (e->held.len || e->held.dropped)
                shell_printf(sh, "      %u bytes of output held\n", (unsigned)e->held.len);
        }
    }
    if (!any)
        shell_printf(sh, "no background jobs\n");
}

void shell_kill_command(shell_t *sh, int argc, char **argv) {
    if (argc != 2) {
        shell_eprintf(sh, "usage: kill %%<n>\n");
        shell_job_misused(sh);
        return;
    }
    if (!in_foreground(sh, argv[0]))
        return;
    shell_bg_t *e = job_named(sh, argv[0], argv[1]);
    if (!e)
        return;
    if (e->state == SHELL_BG_DONE) {
        shell_eprintf(sh, "kill: [%u] has ended already\n", e->id);
        shell_job_failed(sh);
        return;
    }
    sh->stop_why = "killed";            // shell_stop_reason(): "stopped: killed"
    bg_step(sh, e, true);
    sh->stop_why = NULL;
    e->why = "killed";
    e->failed = true;
    notice_start(sh, e);
}

// Bring job `e` into the foreground (`fg`, §3.4). shell_t's context is idle here: the `fg` command
// or the job that showed e's held output has nothing of its own. Its context becomes the shell's,
// its question is posed, a full-screen program draws itself again. True when a job runs now.
static bool fg_install(shell_t *sh, shell_bg_t *e) {
    if (e->state == SHELL_BG_DONE) {        // it ended meanwhile: its notice
        notice_start(sh, e);
        return sh->job.fn != NULL;
    }
    shell_question_t q = e->ask;
    time_off(&sh->job);                     // `time fg`: the job's own figures, if any, not fg's
    ctx_give(sh, &e->job);
    memset(&e->job, 0, sizeof(e->job));     // the shell's now
    bg_free(sh, e);
    // It asked as it ended: no job is left to end its line, which mustn't stay open (a `>` file,
    // filters, `| grep` swallowing the terminal's output). As poll_job() does when a job ends
    // with a question: the filters close, and what they hold is shown.
    if (!sh->job.fn && sh->job.pipe.pending)
        pipe_release(sh);
    if (q.fn) {                             // asked afresh: from an empty line
        lineedit_clear(&sh->le);
        pend_drop(sh);
        sh->ask = q;
        ask_here_check(sh);
    }
    if (sh->job.fn && sh->job.key)
        shell_raw_key(sh, KEY_ATTACHED);    // it drew nothing while in the background
    return sh->job.fn != NULL;
}

// Ctrl-Z (§3.4): the foreground job is stopped into a background entry, with its question if it
// has one, and the prompt comes back. Not a full-screen program (Ctrl-Z is its key: poll_raw()),
// nor the showing of held output. False if it can't be (the caps: said why), and it runs on.
static bool fg_stop(shell_t *sh) {
    if (sh->job.key || sh->job.fn == show_step)
        return false;
    // A command that runs only in the foreground (SHELL_SCREEN: chat's room, the job commands)
    // isn't stopped either: its name is the line's first word.
    char name[24];
    const char *first = sh->job.pipe.name;
    if (sh->job.elevated && !strncmp(first, "sudo ", 5))
        first += strspn(first + 5, " ") + 5;
    if (sh->job.timed && !strncmp(first, "time ", 5))   // `time chat`: the command is chat (#1001)
        first += strspn(first + 5, " ") + 5;
    size_t n = strcspn(first, " ");
    snprintf(name, sizeof(name), "%.*s", (int)(n < sizeof(name) - 1 ? n : sizeof(name) - 1),
             first);
    if (sh->one_line || (cmd_flags(sh, name) & SHELL_SCREEN && !is_list_job(sh->job.fn))) {     // (it would end with the connection)
        own_word(sh, "%s^Z: %s can't be stopped\n", sh->term.at_line_start ? "" : "\n", name);
        return false;
    }
    shell_bg_t *e = bg_admit(sh, "Ctrl-Z");
    if (!e)
        return false;
    e->state = SHELL_BG_STOPPED;
    e->why = sh->ask.fn ? "asks a question" : NULL;  // `bg` refuses it then: `fg` answers it
    e->told = true;                         // said below
    e->started_us = shell_now_us();
    e->touched = ++touch_count;
    snprintf(e->line, sizeof(e->line), "%.*s", (int)sizeof(e->line) - 1, sh->job.pipe.name);
    if (sh->ask.fn) {
        e->ask = sh->ask;
        // What was typed meanwhile was its answer (typed ahead while the job ran, or in the
        // line): not commands now, and never kept for `fg` (a password half typed). Wiped.
        if (sh->ask.secret)
            lineedit_wipe_kill(&sh->le);
        lineedit_clear(&sh->le);
        pend_drop(sh);
        shown_forget(sh);
        shell_ahead_drop(sh);
        sh->ask = (shell_question_t){0};
    }
    ctx_take(sh, &e->job);
    const char *rest = list_rest(sh);
    shell_printf(sh, "%s[%u] stopped: %s%s%s\n", sh->term.at_line_start ? "^Z\n" : "\n^Z\n", e->id,
                 e->line, *rest ? "; not run: " : "", rest);
    list_end(sh);
    return true;
}

// The latest started or stopped job (stopped ones only, for `bg`), or NULL.
static shell_bg_t *job_latest(shell_t *sh, bool stopped_only) {
    shell_bg_t *e = NULL;
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        shell_bg_t *b = sh->jobs.tab[i];
        if (!b)
            continue;
        bool ok = b->state == SHELL_BG_STOPPED || (!stopped_only && b->state == SHELL_BG_RUNNING);
        if (ok && (!e || b->touched > e->touched))
            e = b;
    }
    return e;
}

void shell_fg_command(shell_t *sh, int argc, char **argv) {
    if (argc > 2) {
        shell_eprintf(sh, "usage: fg [%%<n>]\n");
        shell_job_misused(sh);
        return;
    }
    if (!in_foreground(sh, argv[0]))
        return;
    if (staged(sh) || sh->job.chain) {          // its stages would be the job's
        shell_eprintf(sh, "fg: alone on its line\n");
        shell_job_failed(sh);
        return;
    }
    shell_bg_t *e = argc == 2 ? job_named(sh, argv[0], argv[1]) : job_latest(sh, false);
    if (!e) {
        if (argc == 1) {
            shell_eprintf(sh, "fg: no background job ('jobs')\n");
            shell_job_failed(sh);
        }
        return;
    }
    if (e->state == SHELL_BG_DONE) {
        notice_start(sh, e);
        return;
    }
    shell_printf(sh, "%s\n", e->line);
    if (e->held.len || e->held.dropped) {   // what it held first, then the job itself
        show_start(sh, e, SHOW_FG);
        return;
    }
    fg_install(sh, e);
}

void shell_bg_command(shell_t *sh, int argc, char **argv) {
    if (argc > 2) {
        shell_eprintf(sh, "usage: bg [%%<n>]\n");
        shell_job_misused(sh);
        return;
    }
    if (!in_foreground(sh, argv[0]))
        return;
    shell_bg_t *e = argc == 2 ? job_named(sh, argv[0], argv[1]) : job_latest(sh, true);
    if (!e) {
        if (argc == 1) {
            shell_eprintf(sh, "bg: no stopped job ('jobs')\n");
            shell_job_failed(sh);
        }
        return;
    }
    if (e->state != SHELL_BG_STOPPED) {
        shell_eprintf(sh, "bg: [%u] %s\n", e->id,
                      e->state == SHELL_BG_RUNNING ? "runs in the background already"
                                                    : "has ended already");
        return;
    }
    if (e->job.pipe.sink == PIPE_SINK_PAGER) {  // `| more` would start the pager behind
        shell_eprintf(sh, "bg: [%u] ends in | more: 'fg %%%u'\n", e->id, e->id);
        shell_job_failed(sh);
        return;
    }
    if (e->why) {                           // it waits for an answer, or for the screen
        shell_eprintf(sh, "bg: [%u] %s: 'fg %%%u' %s\n", e->id, e->why, e->id,
                      e->ask.fn ? "answers it" : "gives it the screen");
        shell_job_failed(sh);
        return;
    }
    e->state = SHELL_BG_RUNNING;
    e->touched = ++touch_count;
    shell_printf(sh, "[%u] %s &\n", e->id, e->line);
}

// --- a line run inside a job (shell scripts: shell.h, src/shell/script.h) ----------------------
// The inner line's context is shell_t's while it starts and steps (sub_enter()), the outer job's
// parked in s->outer. Its terminal output is routed to the outer job's (route_out()), which may be
// another script's line: the routing follows s->outer.route up to the job typed at the prompt.

static bool routed(const shell_t *sh) {
    return sh->job.route && !sh->job.pipe.aside && !sh->jobs.msg_aside;
}

// The outer context in shell_t around one call, the inner one set aside: in the sub's own `inner`,
// which is free while the line runs (sub_enter() has given it to shell_t), so that each script
// level's output, routed up through the levels around it, adds no context to the stack. A sub is
// routed through at most once at a time: inside, sh->job.route is the outer line's.
static void route_out(shell_t *sh, const char *buf, size_t len, bool msg) {
    shell_sub_t *s = sh->job.route;
    sub_leave(sh, s);
    if (msg)
        shell_ewrite(sh, buf, len);
    else
        write_out(sh, buf, len);
    s->wrote |= !msg && len;
    sub_enter(sh, s);
}

static int route_space(shell_t *sh) {
    shell_sub_t *s = sh->job.route;
    sub_leave(sh, s);
    int n = shell_write_space(sh);
    sub_enter(sh, s);
    return n;
}

// What brings room where shell_write_space() sizes the output, in its order: the wake classes,
// 0 when nothing wakes for it (cron's log: a short time instead), ROOM_NO_WAIT for none needed.
static uint32_t room_wake(shell_t *sh) {
    if (to_ring(sh))                    // the next command, stepped in the same job, empties it
        return ROOM_NO_WAIT;
    pipe_sink_t sink = sh->job.pipe.sink;
    if ((sink == PIPE_SINK_PAGER || sink == PIPE_SINK_CAPTURE) && to_pipe(sh))
        return ROOM_NO_WAIT;
    bool to_file = sh->job.pipe.to_file && to_pipe(sh);
    if (sh->job.route && !to_file) {    // a script's line: where the script's output goes
        shell_sub_t *s = sh->job.route;
        sub_leave(sh, s);
        uint32_t on = room_wake(sh);
        sub_enter(sh, s);
        return on;
    }
    if (bg_holds(sh) && !to_file)       // a background job's ring: shown or freed (WAKE_LOOP)
        return WAKE_LOOP;
    if (to_file || !sh->io->write_space)
        return ROOM_NO_WAIT;
    return sh->io->room_wake ? sh->io->room_wake(sh->ctx) : 0;
}

static void sub_enter(shell_t *sh, shell_sub_t *s) {
    ctx_take(sh, &s->outer);
    ctx_give(sh, &s->inner);
}

static void sub_leave(shell_t *sh, shell_sub_t *s) {
    ctx_take(sh, &s->inner);
    ctx_give(sh, &s->outer);
}

// A question the line asked: in the foreground's fields, or a background job's entry.
static bool sub_asked(const shell_t *sh) {
    return sh->jobs.cur ? sh->jobs.cur->ask.fn != NULL : sh->ask.fn != NULL;
}

// The dispatch with its gate (users.md §8, one layer under the bodies' own): the command in
// `tables` named argv[0], refused unless the shell's rights hold the SHELL_ROOT / SHELL_CONSOLE
// flag of the command, or of the subcommand words typed after it (the same walk of the words the
// script and cron check makes, sub_check_cmd()). Refused with the helpers' words, naming the
// words up to the one that is flagged; the command's own check still runs when it is allowed.
// One flagged SHELL_SAVES is refused too while the settings can't be saved.
// False if there is no such command (run_line() says so).
// The shell refuses the command: its files stay as they are, and why is said on the terminal.
static void redirect_never(shell_t *sh) {
    pipe_redirect_never(&sh->job.pipe);
    pipe_err_drop(own_pipe(sh));
}

bool shell_redirect_open(shell_t *sh) {
    const chain_t *c = sh->job.chain;
    if (c && c->starting && c->cur > 0)
        return true;
    bool ok = pipe_redirect_open(&sh->job.pipe);
    for (int k = 0; ok && c && k < chain_n(c) - 1; k++)
        ok = pipe_redirect_open(&sh->job.chain->seg[k]);
    if (!ok)
        shell_job_failed_whole(sh);
    return ok;
}

bool shell_dispatch(shell_t *sh, const shell_cmd_t *const *tables, int argc, char **argv) {
    const char *cmd = argv[0];
    for (const shell_cmd_t *const *t = tables; t && *t; t++)
        for (const shell_cmd_t *c = *t; c->name; c++) {
            if (strcmp(cmd, c->name))
                continue;
            if (sh->job.elevated && !sh->job.route) {   // a script's line has its own directory
                if (sudo_session_word(argc, argv)) {
                    redirect_never(sh);
                    shell_eprintf(sh, "sudo: '%s' is the session's own: type it without sudo\n", cmd);
                    shell_job_failed(sh);
                    return true;
                }
            }
            unsigned granted = shell_rights(sh);
            unsigned need = c->flags & (SHELL_ROOT | SHELL_CONSOLE);
            int upto = 0, saves = c->flags & SHELL_SAVES ? 0 : -1;  // the word flagged SHELL_SAVES
            if (!(need & ~granted)) {
                need = 0;
                const shell_word_t *list = c->words;
                for (int j = 1; j < argc && argv[j] && list && !(list->flags & SHELL_VALUES); j++) {
                    const shell_word_t *found = NULL;
                    for (const shell_word_t *x = list; x->name && !found; x++)
                        if (!strcmp(x->name, argv[j]))
                            found = x;
                    if (!found)
                        break;
                    if (found->flags & (SHELL_ROOT | SHELL_CONSOLE) & ~granted) {
                        need = found->flags & (SHELL_ROOT | SHELL_CONSOLE);
                        upto = j;
                        break;
                    }
                    if (found->flags & SHELL_SAVES)
                        saves = j;
                    list = found->words;
                }
            }
            const char *no = need & ~granted || saves < 0 ? NULL : settings_may_save();
            if (no)
                upto = saves;
            if (need & ~granted || no) {
                redirect_never(sh);
                char what[96];
                size_t n = 0;
                for (int k = 0; k <= upto && n < sizeof(what); k++)
                    n += (size_t)snprintf(what + n, sizeof(what) - n, k ? " %.24s" : "%.24s", argv[k]);
                if (no) {
                    shell_eprintf(sh, "%s: %s\n", what, no);
                    shell_job_failed(sh);
                } else if (need & SHELL_CONSOLE & ~granted)
                    shell_refuse_console(sh, what);
                else
                    shell_refuse_root(sh, what);
                return true;
            }
            if (!shell_redirect_open(sh))
                return true;
            if (c->runv)
                c->runv(sh, argc, argv);
            else
                c->run(sh, words_join(argc, argv));
            return true;
        }
    return false;
}

#if SOS_HAVE_FILES
// What only the card's commands call: the file marks (files.c), and a script's or cron's line
// (script.c, cron.c), checked and run here. With no card, nothing calls them (#1097).

// The pipeline write_out() writes into now, or NULL for the terminal (or nowhere).
static pipeline_t *out_pipe(shell_t *sh) {
    if (sh->job.chain && sh->job.chain->muted && chain_cur(sh))
        return NULL;
    if (to_ring(sh))
        return &sh->job.chain->seg[sh->job.chain->cur];
    return to_pipe(sh) ? &sh->job.pipe : NULL;
}

void shell_file_mark(shell_t *sh, const char *name, bool many) {
    pipeline_t *p = out_pipe(sh);
    if (p)
        pipe_file(p, name, many);
}

bool shell_file_skip(shell_t *sh) {
    const pipeline_t *p = out_pipe(sh);
    return p && p->file_skip;
}

// The command `name` in all the tables, the console's lock or not, or NULL.
static const shell_cmd_t *cmd_find(const char *name) {
    const shell_cmd_t *const *t = shell_all_tables();
    for (; t && *t; t++)
        for (const shell_cmd_t *c = *t; c->name; c++)
            if (!strcmp(c->name, name))
                return c;
    return NULL;
}

static const char UNKNOWN[] = ": unknown command";

// The word at w->v[i] is in no table. As the shell `sh` runs the script, it may name a script (§5
// of run-by-name.md): an app (Lua's, a native program) passes, with words and after a `|`; a shell script passes as a
// line's first word and takes no words (the lookup says so), and may not follow a `|`. `sh` NULL
// is cron's check, which looks at nothing: the word is unknown, as it was. The path and the
// refusal's words are this frame's alone: the check runs under the script's step.
static __attribute__((noinline)) const char *sub_check_name(shell_t *sh, const words_t *w, int i,
                                                            bool first, bool cwd_unsure, char *why,
                                                            size_t size) {
    const char *name = w->v[i];
    // A relative path in a script after a `cd`: where it leads isn't known until the line starts
    // (script.c), which looks again. Passed here, so that the line's check there decides.
    if (cwd_unsure && strchr(name, '/') && name[0] != '/' && !(w->kind[i] & WORD_HOME))
        return NULL;
    // After a `|` a filter (grep, head, ...) comes first, as in pipe_find_commands()
    if (sh && (first || !pipe_is_stage(name))) {
        int nwords = 0;
        while (i + 1 + nwords < w->n && w->v[i + 1 + nwords])
            nwords++;
        char path[BYNAME_PATH_MAX], msg[BYNAME_MSG_MAX], full[SHELL_LINE_MAX + 1];
        const char *file = name;        // the message keeps the name as typed
        if (w->kind[i] & WORD_HOME) {   // ~/bin/plot: of the user the script runs as
            const char *no = shell_home(sh, shell_uid(sh), shell_user(sh), false, full, sizeof(full));
            if (no)
                return no;
            const size_t at = strlen(full);
            if ((size_t)snprintf(full + at, sizeof(full) - at, "%s", name + 1) >= sizeof(full) - at)
                return "the line is too long with the home in place of ~";
            file = full;
        }
        switch (shell_byname(sh, file, nwords, path, sizeof(path), NULL, msg, sizeof(msg))) {
        case BYNAME_LUA:
        case BYNAME_NATIVE:
            return NULL;
        case BYNAME_SH:
            if (first)
                return NULL;
            snprintf(why, size, "%.32s: doesn't read a pipe", name);
            return why;
        case BYNAME_REFUSED:
            snprintf(why, size, "%s", msg);
            return why;
        default:
            break;
        }
    }
    if (!first)                         // a filter (grep, head, ...): pipe_open() parses it
        return NULL;
    if (!sh && byname_is_system_path(name))         // cron's, which looks at the file itself
        return NULL;
    snprintf(why, size, "%.32s%s", name, UNKNOWN);
    return why;
}

// The command at w->v[i] and the words after it, against its table entry. `sh` is the shell the
// line will run in, or NULL for a check of rights alone (sub_check_name()).
static const char *sub_check_cmd(shell_t *sh, unsigned granted, const words_t *w, int i,
                                 bool first, bool cwd_unsure, char *why, size_t size) {
    const char *name = w->v[i];
    if (!strcmp(name, "more")) {
        snprintf(why, size, "more needs the screen: not in a script");
        return why;
    }
    const shell_cmd_t *c = cmd_find(name);
    if (!c)
        return sub_check_name(sh, w, i, first, cwd_unsure, why, size);
    if (prompt_only(c->flags, w->v + i)) {
        snprintf(why, size, "%.32s%s runs only at the prompt: not in a script", name, strcmp(name, "kill") ? "" : " %<n>");
        return why;
    }
    if (c->flags & (SHELL_ROOT | SHELL_CONSOLE) & ~granted) {
        snprintf(why, size, "%.32s: %s", name,
                 c->flags & SHELL_CONSOLE & ~granted ? "only on the serial console" : "needs root");
        return why;
    }
    const shell_word_t *list = c->words;
    for (int j = i + 1; j < w->n && w->v[j] && list && !(list->flags & SHELL_VALUES); j++) {
        const shell_word_t *found = NULL;
        for (const shell_word_t *x = list; x->name && !found; x++)
            if (!strcmp(x->name, w->v[j]))
                found = x;
        if (!found)
            break;
        if ((found->flags & (SHELL_ROOT | SHELL_CONSOLE) & ~granted) && why) {    // the words up to it, as typed
            size_t n = (size_t)snprintf(why, size, "%.32s", name);
            for (int k = i + 1; k <= j && n < size; k++)
                n += (size_t)snprintf(why + n, size - n, " %.32s", w->v[k]);
            if (n < size)
                snprintf(why + n, size - n, found->flags & SHELL_CONSOLE & ~granted
                                                ? ": only on the serial console" : ": needs root");
            return why;
        }
        list = found->words;
    }
    return NULL;
}

static const char *sub_check(shell_t *sh, unsigned granted, bool cwd_unsure, const char *line,
                             char *why, size_t size);

const char *shell_sub_check(shell_t *sh, const char *line, bool cwd_unsure, char *why,
                            size_t size) {
    return sub_check(sh, shell_rights(sh), cwd_unsure, line, why, size);
}

const char *shell_sub_check_as(unsigned granted, const char *line, char *why, size_t size) {
    return sub_check(NULL, granted, false, line, why, size);       // no shell: no lookup (cron, §5)
}

// Is the part a `cd`?
static bool part_cd(const char *part) {
    return !strncmp(part, "cd", 2) && (part[2] == ' ' || !part[2]);
}

// One part of the line, `text`, which it splits in place.
static const char *sub_check_part(shell_t *sh, unsigned granted, bool cwd_unsure, char *text,
                                  char *why, size_t size) {
    bool amp = shell_line_amp(text);        // from the text, as run_line(): `say '&'` is a word
    const bool timed = !strncmp(text, "time ", 5);
    words_t w;
    const char *bad = words_split(text, &w);
    if (bad)
        return bad;
    if (amp && w.n > 0 && word_kind(&w, w.n - 1) == WORD_PLAIN && w.v[w.n - 1] &&
        !strcmp(w.v[w.n - 1], "&")) {
        snprintf(why, size, "& runs a line in the background only at the prompt (run the "
                            "script with &)");
        return why;
    }
    // `time <line>` (#1001) is for a line typed at the prompt: a script's lines aren't timed,
    // and its check must see the command that would run, not the prefix.
    if (timed && w.n > 1 && w.v[0] && w.kind[0] == WORD_PLAIN && !strcmp(w.v[0], "time")) {
        snprintf(why, size, "time works only at the prompt, not in a script");
        return why;
    }
    int argc = 0;
    while (argc < w.n && w.v[argc])
        argc++;
    fileform_rewrite(&w, &argc);
    if (!argc) {
        snprintf(why, size, "no command before the first | or >");
        return why;
    }
    // Against all the tables, also behind the console's lock (where shell_command_tables() has
    // none, for Tab): a script checked there is checked as anywhere.
    for (int i = 0; i < w.n; i++) {
        if (!w.v[i] || (i && w.kind[i - 1] != WORD_PIPE))
            continue;
        if (w.kind[i] & WORD_GLOB && !cmd_find(w.v[i]))
            continue;                   // which command isn't known until the line starts: names_checked()
        const char *r = sub_check_cmd(sh, granted, &w, i, i == 0, cwd_unsure, why, size);
        if (r)
            return r;
    }
    return NULL;
}

// Both checks: `sh` the shell the line will run in, or NULL when there is none to look names up
// for. All of the line, before any of it runs.
static const char *sub_check(shell_t *sh, unsigned granted, bool cwd_unsure, const char *line,
                             char *why, size_t size) {
    char text[SHELL_LINE_MAX + 1];
    if (!why || size < 2)
        return "no room for the reason";
    if (strlen(line) > SHELL_LINE_MAX) {
        snprintf(why, size, "line over %d bytes", SHELL_LINE_MAX);
        return why;
    }
    snprintf(text, sizeof(text), "%.*s", (int)words_comment(line), line);
    const char *bad = *line ? words_list_check(text) : "no command";
    for (size_t at = 0; !bad && words_next_part(line, &at, text, sizeof(text));) {
        const bool cd = part_cd(text);
        bad = sub_check_part(sh, granted, cwd_unsure, text, why, size);
        cwd_unsure |= cd;               // the parts behind it are looked at as they start
    }
    return bad;
}

bool shell_line_cd(const char *line) {
    char part[SHELL_LINE_MAX + 1];
    for (size_t at = 0; words_next_part(line, &at, part, sizeof(part));)
        if (part_cd(part))
            return true;
    return false;
}

unsigned shell_line_unknown_words(const char *line, char *word, size_t size) {
    unsigned n = 0;
    char text[SHELL_LINE_MAX + 1];
    if (strlen(line) > SHELL_LINE_MAX)
        return 0;
    for (size_t at = 0; words_next_part(line, &at, text, sizeof(text));) {
        words_t w;
        if (words_split(text, &w))
            return 0;
        for (int i = 0; i < w.n; i++) {
            const char *name = w.v[i];
            if (!name || (i && w.kind[i - 1] != WORD_PIPE) || cmd_find(name) ||
                (i && pipe_is_stage(name)) || byname_is_system_path(name))
                continue;
            if (!n++)
                snprintf(word, size, "%s", name);
        }
    }
    return n;
}

// End what the line left running, its job (told to cancel) and its stages.
static void sub_cancel_job(shell_t *sh) {
    if (sh->job.fn) {
        shell_job_fn step = sh->job.fn;
        void *arg = sh->job.arg;
        sh->job.fn = NULL;
        sh->job.arg = NULL;
        sh->job.key = NULL;
        step(sh, arg, true);
    }
    pipe_drop(sh);
}

// After the line's start or step, in its context: what became of it.
static shell_sub_result_t sub_settle(shell_t *sh, bool more) {
    shell_sub_t *s = sh->job.route;
    if (s->asks && sub_asked(sh) && !(more && sh->job.fn)) {     // (one that asks and runs on ends the line, below)
        if (sh->job.pipe.pending)       // as poll_job(): what asks isn't piped
            pipe_release(sh);
        return SHELL_SUB_WAITS;
    }
    if (sub_asked(sh)) {                // dropped as Ctrl-C drops a question: the callback hears
        if (sh->jobs.cur) {                  // NULL (it may ask again: a few times)
            bg_unask(sh, sh->jobs.cur);
        } else {
            for (int i = 0; i < 4 && sh->ask.fn; i++)
                answer_question(sh, NULL);
            shell_cancel_question(sh);
        }
        sub_cancel_job(sh);
        s->cut = s->wrote;
        return SHELL_SUB_ASKED;
    }
    if (sh->job.fn && sh->job.key) {           // a full-screen program
        sub_cancel_job(sh);
        s->cut = s->wrote;
        return SHELL_SUB_SCREEN;
    }
    if (more && sh->job.fn)
        return SHELL_SUB_RUNS;
    if (sh->job.pipe.pending)
        pipe_finish(sh);                // the terminal sink (`more` is refused): the last lines
    s->cut |= s->wrote && sh->job.cut;      // of any part
    sh->job.pipe.first = NULL;
    pipe_reset(&sh->job.pipe);
    if (sh->job.chain)                      // can't be: the chain's job frees it as it ends
        chain_free(sh);
    return sh->job.failed ? SHELL_SUB_FAILED : SHELL_SUB_DONE;
}

// The line's commands as sub_check() checks them, for names that came from a pattern. NULL, or "" when it
// said why the line can't run.
static __attribute__((noinline)) const char *names_checked(shell_t *sh, const words_t *w) {
    char why[128];
    for (int i = 0; i < w->n; i++) {
        if (!w->v[i] || (i && w->kind[i - 1] != WORD_PIPE))
            continue;
        const char *bad = sub_check_cmd(sh, shell_rights(sh), w, i, i == 0, false, why, sizeof(why));
        if (bad) {
            shell_eprintf(sh, "%s\n", bad);
            if (strstr(bad, UNKNOWN)) {
                sh->job.misused = true;         // as no_command(): it ends the whole line
                sh->job.status = SHELL_NO_COMMAND;
            }
            return "";
        }
    }
    return NULL;
}

static void sub_part_name(shell_sub_t *s) {
    snprintf(s->part, sizeof(s->part), "%.*s", (int)strcspn(s->line, " |>"), s->line);
}

// The rest of the line is done with.
static void sub_list_end(shell_sub_t *s) {
    heap_release(HEAP_SHELL, s->list);
    s->list = NULL;
}

// A part has ended with `r`, in its context: RUNS when another follows it, else what became of the line. A
// failure before a ';' ends it (a script's `cd /nosuch; rm *`) unless the caller goes on (`- ` in front, make,
// cron). A part that no && or || follows has failed when any command of its pipe has; for these it is the
// last one's result that counts, as in sh.
static shell_sub_result_t sub_part_over(shell_t *sh, shell_sub_t *s, shell_sub_result_t r) {
    struct shell_list *l = s->list;
    if (r == SHELL_SUB_RUNS || r == SHELL_SUB_WAITS)
        return r;
    s->last = sh->job.status;
    if (!l)
        return r;
    const bool failed = s->last != SHELL_OK;
    words_op_t op;
    size_t at;
    if (r == SHELL_SUB_ASKED || r == SHELL_SUB_SCREEN) {
        sub_list_end(s);
        return r;
    }
    if (sh->job.misused) {              // as at the prompt (list_goes_on())
        if (list_find(l, true, &op, &at))
            shell_eprintf(sh, "not run: %s\n", l->text + at + strspn(l->text + at, " "));
        sub_list_end(s);
        return SHELL_SUB_FAILED;
    }
    if (l->op == WORDS_AND || l->op == WORDS_OR)
        r = failed ? SHELL_SUB_FAILED : SHELL_SUB_DONE;
    if (!list_find(l, failed, &op, &at) || (op == WORDS_SEMI && r == SHELL_SUB_FAILED && !s->goes_on)) {
        sub_list_end(s);
        return r;
    }
    l->op = op;
    l->at = at;
    l->later = true;
    return SHELL_SUB_RUNS;
}

// Starts the part in s->line.
static shell_sub_result_t sub_part_start(shell_t *sh, shell_sub_t *s) {
    sub_part_name(s);
    memset(&s->inner, 0, sizeof(s->inner));
    pipe_reset(&s->inner.pipe);
    s->inner.route = s;
    s->inner.elevated = sh->job.elevated;   // the script's, as every line of it
    // The script's lines hold what they take board-wide (bigjob) as the script's own line: one
    // owner, moved with it (`fg`, `bg`), so a refusal names the script's job. They run one at a
    // time, so one never waits on another.
    s->inner.owner = (uint32_t)(uintptr_t)shell_job_owner(sh);
    sub_enter(sh, s);
    snprintf(sh->job.pipe.name, sizeof(sh->job.pipe.name), "%.*s",
             (int)sizeof(sh->job.pipe.name) - 1, s->line);
    words_t w;
    const bool numbered = strstr(s->line, "$?");
    const char *why = words_put_status(s->line, SIZE_MAX, sizeof(s->line), s->last) ? words_split(s->line, &w) : NO_ROOM_STATUS;
    const bool wrong = why;
    int argc = 0;
    while (!why && argc < w.n && w.v[argc])
        argc++;
    bool ran = false;
    if (!why) {
        bool named;
        why = line_expand(sh, &w, &argc, &s->glob, &named);
        if (!why)
            fileform_rewrite(&w, &argc);
        if (!why && named && s->log_names && sh->job.elevated && !shell_user_is_root(shell_login_uid(sh)))
            log_names(sh, &w);
        // The check before the start saw the pattern only, or $?, and no path behind a `cd`.
        if (!why && (named || numbered || (s->list && s->list->later)))
            why = names_checked(sh, &w);
    }
    if (why) {                          // a pattern's limit, or what $?'s number made of the line
        if (*why)                       // "": the mount said why
            shell_eprintf(sh, "%s\n", why);
        if (wrong)
            line_wrong(sh);
    } else if (!argc)
        shell_eprintf(sh, "no command before the first | or >\n");
    else
        ran = run_words(sh, &w, argc);
    if (!ran) {
        sh->job.failed = true;
        if (sh->job.status == SHELL_OK)
            sh->job.status = SHELL_FAILED;
    }
    shell_sub_result_t r = sub_part_over(sh, s, sub_settle(sh, true));
    const bool over = !sh->job.fn && r != SHELL_SUB_WAITS;
    sub_leave(sh, s);
    if (over) {
        glob_release(&s->glob);
        if (r == SHELL_SUB_RUNS)
            shell_job_ready(sh);        // the next part
    }
    return r;
}

shell_sub_result_t shell_sub_start(shell_t *sh, shell_sub_t *s, const char *line) {
    s->wrote = s->cut = false;
    s->glob = NULL;                     // the last line's was released as it ended
    s->list = NULL;                     // ... and this too
    size_t end, next = 0;
    words_next_part(line, &next, s->line, sizeof(s->line));
    if (line[next]) {
        struct shell_list *l = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*l));
        if (!l) {
            sub_part_name(s);
            shell_eprintf(sh, "out of memory; not run\n");
            return SHELL_SUB_FAILED;
        }
        *l = (struct shell_list){0};
        l->op = words_part(line, 0, &end, &l->at);
        snprintf(l->text, sizeof(l->text), "%.*s", (int)words_comment(line), line);
        s->list = l;
    }
    return sub_part_start(sh, s);
}

shell_sub_result_t shell_sub_step(shell_t *sh, shell_sub_t *s, bool cancel) {
    if (s->list && !s->inner.fn && !cancel) {       // between two parts
        size_t at = s->list->at;
        words_next_part(s->list->text, &at, s->line, sizeof(s->line));
        s->list->op = words_part(s->list->text, s->list->at, &(size_t){0}, &s->list->at);
        return sub_part_start(sh, s);
    }
    sub_enter(sh, s);
    shell_sub_result_t r;
    if (cancel) {
        sub_list_end(s);
        sub_cancel_job(sh);
        r = SHELL_SUB_FAILED;
    } else {
        pipe_tick(&sh->job.pipe);           // tee and `>` sync a stalled stream
        chain_tick(sh);
        bool more = false;
        sh->job.wait = (shell_wait_t){0};
        if (sh->job.fn) {
            more = sh->job.fn(sh, sh->job.arg, false);
            if (more)
                wait_tick_cap(sh);      // its ticks run here, only when the outer job steps
            if (more && sh->job.pipe.pending && sh->job.pipe.done) {
                end_job_quietly(sh);    // head has its lines
                more = false;
            }
            if (!more) {
                sh->job.fn = NULL;
                sh->job.arg = NULL;
                sh->job.key = NULL;
            }
        }
        r = sub_part_over(sh, s, sub_settle(sh, more));
    }
    const bool over = !sh->job.fn && r != SHELL_SUB_WAITS;
    shell_wait_t w = over ? (shell_wait_t){.ready = r == SHELL_SUB_RUNS} : sh->job.wait;
    sub_leave(sh, s);
    wait_merge(&sh->job.wait, &w);      // the line's wait is the script's (or cron's: unread)
    if (over)
        glob_release(&s->glob);
    return r;
}

// A line of several parts as one job: `a && b &`, and `a; b` under watch. It has a working directory of its
// own, as a script has: a `cd` in it leaves the shell where it is.
typedef struct list_job {
    struct list_job *next;      // the jobs running now (list_cwd_nth())
    const shell_t *owner;
    shell_sub_t sub;
    bool begun;
    bool typed;                 // `sudo a && b &`: only a is root's. Not watch's line, which is `sudo`'s as a whole
    shell_answer_fn ask_fn;     // while a part waits for an answer: whose question it is
    void *ask_arg;
    char cwd[SHELL_PATH_MAX];
    char line[SHELL_LINE_MAX + 1];
} list_job_t;

static list_job_t *list_jobs;
static shell_through_t *throughs;

const char *list_cwd_nth(unsigned i, const shell_t **sh) {
    for (shell_through_t *t = throughs; t; t = t->next)
        if (!i--) {
            *sh = t->owner;
            return t->cwd;
        }
    for (list_job_t *j = list_jobs; j; j = j->next)
        if (!i--) {
            *sh = j->owner;
            return j->cwd;      // while a part steps, the shell's own (swapped): in use too
        }
    return NULL;
}

static void list_job_cwd(shell_t *sh, list_job_t *j) {
    char tmp[SHELL_PATH_MAX];
    memcpy(tmp, sh->cwd, sizeof(tmp));
    memcpy(sh->cwd, j->cwd, sizeof(tmp));
    memcpy(j->cwd, tmp, sizeof(tmp));
}

static void list_job_free(list_job_t *j) {
    for (list_job_t **p = &list_jobs; *p; p = &(*p)->next)
        if (*p == j) {
            *p = j->next;
            break;
        }
    wipe(j, sizeof(*j));
    heap_release(HEAP_SHELL, j);
}

static void list_answer(shell_t *sh, char *answer, void *arg);
static bool list_job_step(shell_t *sh, void *arg, bool cancel);

// What became of it, in the job's own context: true while it runs. One that waits for an answer leaves only the
// question, as any job that asks as it ends: `fg` poses it, and the answer comes to list_answer().
static bool list_job_goes_on(shell_t *sh, list_job_t *j, shell_sub_result_t r, bool cancel) {
    if (r == SHELL_SUB_RUNS)
        return true;
    if (r == SHELL_SUB_WAITS) {
        shell_question_t *q = asked(sh);
        j->ask_fn = q->fn;
        j->ask_arg = q->arg;
        q->fn = list_answer;
        q->arg = j;
        return false;
    }
    if (r == SHELL_SUB_ASKED || r == SHELL_SUB_SCREEN)
        shell_eprintf(sh, "%s %s; stopped\n", j->sub.part,
                      r == SHELL_SUB_ASKED ? "asks a question" : "needs the screen");
    if (r != SHELL_SUB_DONE) {
        if (j->sub.cut || cancel)
            shell_job_failed(sh);
        else
            shell_job_failed_whole(sh);
    }
    list_job_free(j);
    return false;
}

// The part that waited goes on with its answer, or without one (`gone`: its owner took the question back), and then
// the rest of the line.
static void list_part_goes_on(shell_t *sh, list_job_t *j, char *answer, bool gone) {
    shell_sub_t *s = &j->sub;
    const shell_answer_fn fn = j->ask_fn;
    void *const arg = j->ask_arg;
    j->ask_fn = NULL;
    list_job_cwd(sh, j);
    if (s->inner.elevated && !gone)
        s->inner.elevated = sh->job.elevated;       // the question's (answer_give())
    sub_enter(sh, s);
    if (gone) {
        shell_job_failed(sh);
    } else {
        if (!answer)                                // Ctrl-C, `kill`: the rest doesn't run
            sub_list_end(s);
        fn(sh, answer, arg);
    }
    shell_sub_result_t r = sub_part_over(sh, s, sub_settle(sh, true));
    const bool over = !sh->job.fn && r != SHELL_SUB_WAITS;
    sub_leave(sh, s);
    if (over)
        glob_release(&s->glob);
    list_job_cwd(sh, j);
    if (list_job_goes_on(sh, j, r, !gone && !answer)) {
        shell_run_job(sh, list_job_step, j);
        shell_job_ready(sh);
    }
}

static void list_answer(shell_t *sh, char *answer, void *arg) {
    list_part_goes_on(sh, arg, answer, false);
}

static void list_dropped(shell_t *sh, shell_question_t *q) {
    list_job_t *j = q->arg;
    memset(q, 0, sizeof(*q));
    list_part_goes_on(sh, j, NULL, true);
}

static const shell_question_t *part_question(const shell_question_t *q) {
    static shell_question_t part;
    if (q->fn != list_answer)
        return q;
    const list_job_t *j = q->arg;
    part = *q;
    part.fn = j->ask_fn;
    part.arg = j->ask_arg;
    return &part;
}

static void question_clear(shell_question_t *q) {
    if (q->fn == list_answer) {
        list_job_t *j = q->arg;
        sub_list_end(&j->sub);
        glob_release(&j->sub.glob);
        list_job_free(j);
    }
    memset(q, 0, sizeof(*q));
}

static bool list_job_step(shell_t *sh, void *arg, bool cancel) {
    list_job_t *j = arg;
    shell_sub_result_t r = SHELL_SUB_FAILED;
    if (left(sh->job.elevated) && j->sub.inner.elevated)    // its connection has gone (shell_left())
        j->sub.inner.elevated = sh->job.elevated;
    list_job_cwd(sh, j);
    if (!j->begun) {
        j->begun = true;
        if (!cancel)
            r = shell_sub_start(sh, &j->sub, j->line);
    } else {
        if (j->typed && j->sub.list && !j->sub.inner.fn)
            sh->job.elevated = 0;
        r = shell_sub_step(sh, &j->sub, cancel);
    }
    list_job_cwd(sh, j);
    return list_job_goes_on(sh, j, r, cancel);
}

static bool is_list_job(shell_job_fn fn) {
    return fn == list_job_step;
}

// Is it the part of such a line that runs now?
static bool list_part_is(const shell_t *sh, shell_job_fn fn, const void *arg) {
    for (const list_job_t *j = list_jobs; j; j = j->next)
        if (j->owner == sh && job_matches(&j->sub.inner, fn, arg))
            return true;
    return false;
}

static void list_job_begin(shell_t *sh, const char *line, bool typed) {
    list_job_t *j = heap_zalloc(HEAP_SHELL, sizeof(*j));
    if (!j) {
        shell_eprintf(sh, "out of memory; not run\n");
        shell_job_failed(sh);
        return;
    }
    snprintf(j->line, sizeof(j->line), "%s", line);
    j->typed = j->sub.log_names = j->sub.asks = typed;      // (`watch` has nobody to ask)
    j->sub.typed = true;
    j->owner = sh;
    j->next = list_jobs;
    list_jobs = j;
    memcpy(j->cwd, sh->cwd, sizeof(j->cwd));
    j->sub.depth = shell_sub_depth(sh) + 1;
    j->sub.goes_on = true;                      // as sh has it: only the last part's failure is the line's
    shell_run_job(sh, list_job_step, j);
}

static void list_job_watched(shell_t *sh, void *line) {
    list_job_begin(sh, line, false);
}

// --- a program's line whose output goes through (shell.h) ------------------------------------------

void shell_through_forget(shell_through_t *t) {
    for (shell_through_t **p = &throughs; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            return;
        }
}

// What is said goes where the program's errors go, or, when a program with a screen is around it, into what that one keeps.
static program_line_t through_enter(shell_t *sh, shell_through_t *t) {
    const program_line_t was = {sh->program_line, sh->program_screen, sh->program_through, sh->program_says, sh->program_room};
    sh->program_line = sh->program_through = true;
    char tmp[SHELL_PATH_MAX];
    memcpy(tmp, sh->cwd, sizeof(tmp));
    memcpy(sh->cwd, t->cwd, sizeof(tmp));
    memcpy(t->cwd, tmp, sizeof(tmp));
    return was;
}

static void through_leave(shell_t *sh, shell_through_t *t, program_line_t was, shell_sub_result_t r) {
    char tmp[SHELL_PATH_MAX];
    memcpy(tmp, sh->cwd, sizeof(tmp));
    memcpy(sh->cwd, t->cwd, sizeof(tmp));
    memcpy(t->cwd, tmp, sizeof(tmp));
    program_line_ends(sh, was);
    if (r != SHELL_SUB_RUNS)
        shell_through_forget(t);
}

bool shell_through_start(shell_t *sh, shell_through_t *t, const char *line, const char *cwd, shell_sub_result_t *r, const char **why) {
    static char no[128];
    const unsigned depth = shell_sub_depth(sh);
    *why = sh->program_through ? "a line that a program runs can't have a program run another"
         : depth >= SCRIPT_DEPTH_MAX ? "too many scripts running scripts"
         : strlen(cwd) >= sizeof(t->cwd) ? "path too long" : NULL;
    if (*why)
        return false;
    memset(t, 0, sizeof(*t));
    t->owner = sh;
    t->next = throughs;
    memcpy(t->cwd, cwd, strlen(cwd) + 1);
    t->sub.depth = depth + 1;
    t->sub.last = SHELL_OK;                     // $?: nothing ran before it
    t->sub.goes_on = true;                      // as sh -c has it: only the last part's failure is the line's
    throughs = t;
    const program_line_t was = through_enter(sh, t);
    *why = shell_sub_check(sh, line, false, no, sizeof(no));
    *r = *why ? SHELL_SUB_FAILED : shell_sub_start(sh, &t->sub, line);
    through_leave(sh, t, was, *r);
    return !*why;
}

shell_sub_result_t shell_through_step(shell_t *sh, shell_through_t *t, bool cancel) {
    const program_line_t was = through_enter(sh, t);
    const shell_sub_result_t r = shell_sub_step(sh, &t->sub, cancel);
    through_leave(sh, t, was, r);
    return r;
}

// Why `a && b &` can't run (`line`, with its `&`), or NULL. `sudo`: it stands before the line, and the password
// comes yet: its first part is looked at after that, with root's eyes, and the others with the user's own.
static __attribute__((noinline)) const char *list_job_refused(shell_t *sh, const char *line, bool sudo, char *why, size_t size) {
    char text[SHELL_LINE_MAX + 1];
    snprintf(text, sizeof(text), "%.*s", (int)(strrchr(line, '&') - line), line);
    const char *bad = words_list_check(text);
    bool unsure = false;                        // a `cd` came before
    int n = 0;
    char part[SHELL_LINE_MAX + 1];
    for (size_t at = 0; !bad && words_next_part(text, &at, part, sizeof(part)); n++) {
        const bool cd = part_cd(part);
        if (!strncmp(part, "time ", 5))
            bad = "time isn't for a line of several parts that ends in &";
        else if (n || !sudo)
            bad = sub_check_part(sh, shell_rights(sh), unsure, part, why, size);
        unsure |= cd;
    }
    return bad;
}
#else
static const shell_question_t *part_question(const shell_question_t *q) { return q; }
static void question_clear(shell_question_t *q) { memset(q, 0, sizeof(*q)); }
static void list_dropped(shell_t *sh, shell_question_t *q) { (void)sh, (void)q; }
static bool list_part_is(const shell_t *sh, shell_job_fn fn, const void *arg) {
    (void)sh, (void)fn, (void)arg;
    return false;
}
static bool is_list_job(shell_job_fn fn) {
    (void)fn;
    return false;
}
static void list_job_begin(shell_t *sh, const char *line, bool typed) {
    (void)line, (void)typed;
    shell_job_failed(sh);
}
static void list_job_watched(shell_t *sh, void *line) {
    list_job_begin(sh, line, false);
}
static const char *list_job_refused(shell_t *sh, const char *line, bool sudo, char *why, size_t size) {
    (void)sh, (void)line, (void)sudo, (void)why, (void)size;
    return "&& and || can't run in the background without a card";
}
// Lines run inside a job (scripts, make, watch's of several parts) come with the card's code.
const char *shell_sub_check(shell_t *sh, const char *line, bool cwd_unsure, char *why, size_t size) {
    (void)sh, (void)line, (void)cwd_unsure, (void)why, (void)size;
    return "a line of several parts can't be watched without a card";
}
#endif // SOS_HAVE_FILES

// `<line> &` (§3.1, §3.4): refused for a full-screen program anywhere in the line (a command
// flagged SHELL_SCREEN, or the sink `more`); else started in a new entry, its output held from
// the first byte.
// `w` NULL: `list` is a line of several parts, looked at already.
static void run_background(shell_t *sh, words_t *w, int argc, char *list, const char *line, bool timed) {
    for (int i = 0; w && i < w->n; i++) {
        if (i && w->kind[i - 1] != WORD_PIPE)
            continue;
        const char *name = w->v[i];
        if (name && (!strcmp(name, "more") || prompt_only(cmd_flags(sh, name), w->v + i))) {
            shell_eprintf(sh, "&: %s%s runs only in the foreground\n", name, strcmp(name, "kill") ? "" : " %<n>");
            sh->job.failed = true;
            return;
        }
    }
    shell_bg_t *e = bg_admit(sh, "&");
    if (!e) {
        sh->job.failed = true;
        return;
    }
    e->state = SHELL_BG_RUNNING;
    e->started_us = shell_now_us();
    e->touched = ++touch_count;
    snprintf(e->line, sizeof(e->line), "%s", line);
    shell_printf(sh, "[%u] %s\n", e->id, e->line);
    shell_job_t fg;
    bg_enter(sh, e, &fg);
    sh->job.elevated = fg.elevated;             // the line's: it goes with it, and leaves the
    fg.elevated = false;                        // foreground
    sh->job.owner = 0;                          // a new line: a new owner (shell_job_owner())
    memcpy(sh->job.pipe.name, e->line, sizeof(e->line));
    sh->job.timed = timed;                      // the job's context: it goes with the entry
    sh->job.time_from_us = shell_now_us();
    sh->job.meter = timed ? meter_take() : 0;
    meter_id_t was = meter_enter(sh->job.meter, sh->job.time_from_us);
    if (!w) {
        list_job_begin(sh, list, true);
    } else if (!run_words(sh, w, argc)) {
        e->failed = true;               // it didn't run: an unknown command, a bad stage
        time_off(&sh->job);                 // nothing timed
    }
    meter_leave(was, shell_now_us());
    bg_settle(sh, e, sh->job.fn != NULL, false);
    bg_leave(sh, e);
}

// Input arrived with no room left in `ahead` and was dropped (#1067): remember where, the first
// time. What comes after it can only join a line that lost its middle.
static void ahead_lost(shell_t *sh) {
    if (sh->ahead.lost)
        return;
    sh->ahead.lost = true;
    sh->ahead.lost_at = sh->ahead.len;
}

// The job has ended and the typed-ahead input is being replayed, up to where input was dropped:
// say so (whole lines may have gone with it), and refuse the line open there, whatever completes
// it (#1067).
static void input_lost(shell_t *sh) {
    shell_hide_input(sh);
    own_word(sh, "input over %d bytes while a job ran; some lost\n", SHELL_LINE_MAX);
    shell_show_input(sh);
    sh->le.lost = true;
}

// While a job runs: only Ctrl-C counts; then one step.
// Keep input that arrives while a job runs, to process once it's done. Beyond the buffer it is
// dropped (poll_job(): Ctrl-C must still be seen).
#define BEHEADED_US 1000000
// From the channel, `ahead` though it holds input back for its output. Nothing while the rest of a paste is dropped.
static int input_read(shell_t *sh, bool ahead, char *buf, int len) {
    if (sh->in.rest)
        return 0;
    int n;
    if (sh->in.typed_n) {               // what ended it (rest_drop())
        n = sh->in.typed_n < len ? sh->in.typed_n : len;
        memcpy(buf, sh->in.typed, (size_t)n);
        sh->in.typed_n = (unsigned char)(sh->in.typed_n - n);
        memmove(sh->in.typed, sh->in.typed + n, sh->in.typed_n);
        wipe(sh->in.typed + sh->in.typed_n, (size_t)n);
    } else {
        n = (ahead && sh->io->read_ahead ? sh->io->read_ahead : sh->io->read)(sh->ctx, buf, len);
    }
    if (n > 0 && sh->in.rest_some) {    // the first since: soon behind what was dropped, it may be the rest of a line
        sh->in.rest_some = false;
        sh->in.beheaded = !sh->job.key && (uint32_t)shell_now_us() - sh->in.rest_us < BEHEADED_US;
        if (sh->in.beheaded && !sh->job.fn)
            sh->le.lost = true;         // while a job runs: when it is typed (poll_fg())
    }
    return n;
}

static void stash(shell_t *sh, const char *buf, size_t n) {
    size_t room = sizeof(sh->ahead.buf) - sh->ahead.len;
    bool cut = n > room;
    if (cut)
        n = room;               // only when a single read brought more than the buffer holds
    memcpy(sh->ahead.buf + sh->ahead.len, buf, n);
    sh->ahead.len += n;
    if (cut)
        ahead_lost(sh);
}

// --- UTF-8 in the line ----------------------------------------------------------------------------
// The line holds UTF-8 (a Wi-Fi network named "Mjölnir", say). A character's bytes arrive one by
// one; a byte that can't continue or start a character is dropped, as are control bytes.

// How many bytes a character with this lead byte has: 1 for ASCII, 2 to 4, 0 if it can't lead.
static unsigned utf8_len(unsigned char c) {
    if (c < 0x80)
        return 1;
    if (c >= 0xc2 && c <= 0xdf)
        return 2;
    if (c >= 0xe0 && c <= 0xef)
        return 3;
    if (c >= 0xf0 && c <= 0xf4)
        return 4;
    return 0;                           // a continuation byte, or never in UTF-8
}

// Zero a UTF-8 character still arriving (it may be part of a password).
static void pend_drop(shell_t *sh) {
    wipe(sh->in.pend, sizeof(sh->in.pend));
    sh->in.pend_len = 0;
}

// Take a byte of a printable character. A character goes into the line once its last byte is in
// (the screen follows at the next edit_flush()), and only if the terminal shows it as itself:
// invalid UTF-8, C1 controls and what termtext_hidden() names (bidi controls, zero-width
// characters) are dropped, so the screen and the line never differ
// (docs/design/terminal-sink.md §4.3). A byte that can never be in UTF-8 is ignored; a new
// character before the last one ended drops that one.
// The byte into sh->in.pend; the character's length once it is complete and shown as itself, else 0
// (still arriving, or dropped). The caller takes sh->in.pend's bytes, then pend_drop().
static size_t pend_feed(shell_t *sh, unsigned char c) {
    unsigned need = utf8_len(c);
    if ((c & 0xc0) == 0x80) {           // continuation: only of a character under way
        if (!sh->in.pend_len)
            return 0;
    } else if (need == 0) {             // 0xc0, 0xc1, 0xf5-0xff: never in UTF-8, ignored
        return 0;
    } else {
        pend_drop(sh);                  // a new character before the last one ended: drop that
    }
    sh->in.pend[sh->in.pend_len++] = c;
    if (sh->in.pend_len < utf8_len(sh->in.pend[0]))
        return 0;
    size_t n = sh->in.pend_len;
    termtext_t t = TERMTEXT_INIT;
    char shown[4 + 3];
    if (termtext_filter(&t, sh->in.pend, n, shown) == n && memcmp(shown, sh->in.pend, n) == 0)
        return n;
    pend_drop(sh);
    return 0;
}

static void line_add(shell_t *sh, unsigned char c) {
    size_t n = pend_feed(sh, c);
    // A paste may start with marks the line can't begin with: those alone are left out.
    bool lost = sh->le.lost;
    if (n && lineedit_insert(&sh->le, (const char *)sh->in.pend, n))
        history_edited(sh);
    else if (!lost && sh->le.lost && !no_terminal(sh)) {
        edit_flush(sh);                     // after what did fit is on the screen
        shell_term_ctl(sh, "\a");          // once a line: the rest of it isn't there (#1067)
    }
    if (n)
        pend_drop(sh);
}

// Backspace: the character before the cursor (a character still arriving, if any).
static void line_backspace(shell_t *sh) {
    if (sh->in.pend_len) {
        pend_drop(sh);
        return;
    }
    if (lineedit_backspace(&sh->le))
        history_edited(sh);
}

// --- the line on screen (docs/design/line-editing.md §2-§4) ------------------------------------

// The io's columns(): > 0 the width, 0 unknown, -1 not a terminal; the console (NULL): its
// learned width, or 0.
static int io_columns(shell_t *sh) {
    if (sh->io->columns)
        return sh->io->columns(sh->ctx);
    return (int)sh->term.cols;
}

static unsigned edit_width(shell_t *sh) {
    int c = io_columns(sh);
    return c > 0 ? (unsigned)c : WIDTH_FALLBACK;
}

unsigned shell_width(shell_t *sh) {
    return edit_width(sh);
}

bool shell_has_terminal(shell_t *sh) {
    if (sh->job.route)                      // a script's line
        return false;
    return !bg_holds(sh) && io_columns(sh) >= 0;   // a background job has none (jobs.md §3.3)
}

bool shell_session_terminal(shell_t *sh) {
    return io_columns(sh) >= 0;
}

// Cursor editing: a terminal, and not a secret prompt (the user's D2: append and Backspace only
// there, so nothing on screen shows the length or position).
static bool editing(shell_t *sh) {
    return !sh->ask.secret && io_columns(sh) >= 0;
}

static lineedit_view_t shown_view(const shell_t *sh) {
    lineedit_view_t v = {sh->shown.buf, sh->shown.len, sh->shown.cursor};
    return v;
}

static void shown_take(shell_t *sh, unsigned row) {
    memcpy(sh->shown.buf, sh->le.text, sh->le.len);
    if (sh->shown.len > sh->le.len)
        wipe(sh->shown.buf + sh->le.len, sh->shown.len - sh->le.len);
    sh->shown.len = sh->le.len;
    sh->shown.cursor = sh->le.cursor;
    sh->shown.row = row;
}

static void shown_forget(shell_t *sh) {
    wipe(sh->shown.buf, sizeof(sh->shown.buf));
    sh->shown.len = sh->shown.cursor = 0;
    sh->shown.row = 0;
}

// Input typed ahead is dropped, wiped: it may be half a password.
void shell_ahead_drop(shell_t *sh) {
    wipe(sh->ahead.buf, sizeof(sh->ahead.buf));
    sh->ahead.len = 0;
    sh->ahead.lost = false;
    sh->in.beheaded = false;
}

// The renderer's bytes, as the shell's output: text through the terminal filter, control
// through shell_term_ctl().
static void edit_emit(void *ctx, lineedit_kind_t kind, const char *s, size_t n) {
    shell_t *sh = ctx;
    if (kind == LINEEDIT_TEXT) {
        write_out(sh, s, n);
        return;
    }
    char seq[24];
    if (n >= sizeof(seq))
        return;
    memcpy(seq, s, n);
    seq[n] = '\0';
    shell_term_ctl(sh, seq);
}

// The same straight to the channel, for hiding and showing the line around other output.
static void raw_emit(void *ctx, lineedit_kind_t kind, const char *s, size_t n) {
    (void)kind;
    shell_t *sh = ctx;
    sh->io->write(sh->ctx, s, (int)n);
}

// The console asks for its width once, when a line nears the assumed 80 columns: save the cursor,
// ask from the far corner, restore. Only an answer within WIDTH_WAIT_US counts (shell_poll).
static void width_send(shell_t *sh) {
    shell_term_flush(sh);
    sh->io->write(sh->ctx, "\x1b" "7\x1b[999;999H\x1b[6n\x1b" "8", 18);
    sh->term.width_query = WQ_ASKED;
    sh->term.width_asked_us = shell_now_us();
}

static void width_ask(shell_t *sh) {
    if (sh->io->columns || sh->term.width_query != WQ_NONE)
        return;
    if (sh->shown.prompt_cols + lineedit_columns(&sh->le, 0, sh->le.len) < WIDTH_ASK_AT)
        return;
    width_send(sh);
}

static void width_answer(shell_t *sh) {
    if (sh->term.width_query != WQ_ASKED)
        return;                         // late, or never asked: just the bytes of a key
    unsigned cols = sh->in.keys.param[1];
    if (cols >= 10)
        sh->term.cols = cols;
    sh->term.width_query = WQ_DONE;
}

// Without a terminal (no pty: io_columns() -1) the shell echoes as it did before line editing:
// no layout, no control sequences but "\b \b", whatever the line's length (an `ssh -T` script
// pasting a 200-character authorized_keys line compares the echo). The cursor is always at the
// end there (editing() is false), so the line only grows or shrinks at its end, or Tab rewrites
// the letters of the word before it.
static bool no_terminal(shell_t *sh) {
    return io_columns(sh) < 0;
}

static void plain_echo(shell_t *sh) {
    size_t d = 0;
    while (d < sh->shown.len && d < sh->le.len && sh->shown.buf[d] == sh->le.text[d])
        d++;
    while (d > 0 && d < sh->le.len && (sh->le.text[d] & 0xc0) == 0x80)
        d--;                            // a character boundary in both (same bytes before it)
    size_t old_cols = text_columns(sh->shown.buf + d, sh->shown.len - d);
    size_t new_cols = text_columns(sh->le.text + d, sh->le.len - d);
    if (d == sh->le.len) {              // only removed at the end: Backspace
        for (size_t i = 0; i < old_cols; i++)
            shell_term_ctl(sh, "\b \b");
    } else {
        for (size_t i = 0; i < old_cols; i++)
            shell_term_ctl(sh, "\b");
        write_out(sh, sh->le.text + d, sh->le.len - d);
        for (size_t i = new_cols; i < old_cols; i++)
            shell_term_ctl(sh, " ");
        for (size_t i = new_cols; i < old_cols; i++)
            shell_term_ctl(sh, "\b");
    }
    shown_take(sh, 0);
}

// Draw the line after the prompt (the cursor right after it), as edit_flush() would leave it.
static void edit_draw(shell_t *sh, lineedit_emit_fn emit) {
    unsigned width = edit_width(sh);
    unsigned row = 0;
    if (!sh->ask.secret && sh->le.len && no_terminal(sh))
        emit(sh, LINEEDIT_TEXT, sh->le.text, sh->le.len);   // as it is, no layout
    else if (!sh->ask.secret && !no_terminal(sh))   // an empty line too: a prompt wider than the
        row = lineedit_draw(lineedit_view(&sh->le), sh->shown.prompt_cols, width, emit,
                            sh);                // terminal (a search's) puts the cursor below row 0
    sh->shown.width = width;
    if (sh->ask.secret)
        shown_forget(sh);               // nothing was drawn: keep no copy of a half-typed secret
    else
        shown_take(sh, row);
}

// Back to the prompt's first row, the line and the prompt erased. A line on one row gets the
// bytes the shell always sent ("\r ESC [ K").
static void edit_erase(shell_t *sh, lineedit_emit_fn emit) {
    unsigned last = sh->ask.secret || no_terminal(sh)
                        ? 0 : lineedit_pos(shown_view(sh), sh->shown.len, sh->shown.prompt_cols,
                                           sh->shown.width).row;
    if (last == 0 && (sh->shown.prompt_cols < sh->shown.width || sh->shown.width == 0))
        emit(sh, LINEEDIT_CTL, "\r\x1b[K", 4);
    else
        lineedit_erase(sh->shown.row, emit, sh);
    shown_forget(sh);
}

// Bring the screen up to the line: everything typed since the last flush in one render (a paste
// is one redraw, not one per character). A changed width redraws the whole line.
static void edit_flush(shell_t *sh) {
    if (!sh->io || sh->job.fn)
        return;
    // Ctrl-L (docs/design/line-editing-2.md §2), at a secret prompt too (D8: the prompt alone is
    // drawn). The console asks for its width again and draws once it knows (or gave up).
    if (sh->term.redraw) {
        sh->term.redraw = false;
        shell_term_ctl(sh, "\x1b[H\x1b[2J");
        shown_forget(sh);
        if (!sh->io->columns) {
            if (sh->term.width_query != WQ_ASKED)
                width_send(sh);                 // from the home position: ESC 8 comes back there
            sh->term.redraw_held = true;
            return;
        }
        prompt_draw(sh);
        edit_draw(sh, edit_emit);
        return;
    }
    if (sh->term.redraw_held) {
        if (sh->term.width_query == WQ_ASKED)
            return;                             // still waiting (shell_poll counts the passes)
        sh->term.redraw_held = false;
        prompt_draw(sh);
        edit_draw(sh, edit_emit);
        return;
    }
    if (sh->ask.secret)
        return;
    if (no_terminal(sh)) {
        if (sh->shown.len != sh->le.len || memcmp(sh->shown.buf, sh->le.text, sh->le.len) != 0)
            plain_echo(sh);
        return;
    }
    unsigned width = edit_width(sh);
    if (width != sh->shown.width && (sh->shown.len || sh->le.len)) {
        edit_erase(sh, edit_emit);
        prompt_draw(sh);
        edit_draw(sh, edit_emit);
        return;
    }
    if (sh->hist.search.dirty) {            // a new search prompt: drawn again, once a batch
        edit_erase(sh, edit_emit);
        prompt_draw(sh);
        edit_draw(sh, edit_emit);
        return;
    }
    sh->shown.width = width;
    if (sh->shown.len == sh->le.len && sh->shown.cursor == sh->le.cursor &&
        memcmp(sh->shown.buf, sh->le.text, sh->le.len) == 0)
        return;
    unsigned row = lineedit_render(shown_view(sh), lineedit_view(&sh->le), sh->shown.prompt_cols,
                                   width, edit_emit, sh);
    shown_take(sh, row);
    width_ask(sh);
}

// The cursor to the end of the line, on screen too: before anything is printed below it.
static void edit_to_end(shell_t *sh) {
    lineedit_end(&sh->le);
    edit_flush(sh);
}

// --- Tab completion ------------------------------------------------------------------------------
// Tab completes the word at the end of the line: a command, a word that may follow it, or a
// file name on the SD card (complete.h). One match: the rest of it, then a space, or '/' for a
// directory. Several: as far as they agree; when they agree no further, the terminal's bell,
// and a second Tab lists them. On a command line what's added is spelt for the shell's quoting
// (tab_spell()): escaped outside quotes, inside the quote the person opened otherwise.

#define TAB_LIST_COLUMNS 80     // the terminal's width isn't known: list for the narrowest

// The column after the `len` bytes at `text` (valid UTF-8: complete.h), drawn from column `cols` of a row that goes on
// over `width` columns each time (0: no margin). A wide character that doesn't fit leaves the last one empty.
static size_t text_end(size_t cols, const char *text, size_t len, unsigned width) {
    const unsigned char *p = (const unsigned char *)text, *end = p + len;
    while (p < end) {
        unsigned n = utf8_len(*p);
        if (n <= 1) {
            cols++;
            p++;
            continue;
        }
        if (p + n > end)                // cut short: the terminal shows nothing of it yet
            break;
        uint32_t cp = p[0] & (0x7f >> n);
        for (unsigned i = 1; i < n; i++)
            cp = cp << 6 | (p[i] & 0x3f);
        const size_t w = (size_t)charwidth(cp);
        if (w == 2 && width > 1 && cols % width == width - 1)
            cols++;
        cols += w;
        p += n;
    }
    return cols;
}

// Columns the `len` bytes at `text` take on the terminal.
static size_t text_columns(const char *text, size_t len) {
    return text_end(0, text, len, 0);
}

typedef struct {
    char first[SHELL_LINE_MAX + 1];     // the first match: a copy (a file name's buffer is reused)
    bool have;
    char first_end;             // what follows it: ' ', '/' or nothing ('\0')
    size_t common;              // bytes all matches have in common
    size_t widest;              // columns of the widest, with its '/'
    bool differ;                // they aren't all the same: two folders of a program's file may have one name
    bool notes;                 // some match has a note: list one a line, the note beside it
} tab_matches_t;

static void tab_collect(const char *word, char end, const char *note, void *arg) {
    tab_matches_t *m = arg;
    if (note && *note)
        m->notes = true;
    size_t n = strlen(word);
    if (!m->have) {
        memcpy(m->first, word, n + 1);  // fits: complete.h offers no longer word
        m->have = true;
        m->first_end = end;
        m->common = n;
    } else {
        size_t i = 0;
        while (i < m->common && word[i] == m->first[i])
            i++;
        m->differ = m->differ || word[i] || m->first[i] || end != m->first_end;
        m->common = i;
    }
    size_t cols = text_columns(word, n) + (end == '/');
    if (cols > m->widest)
        m->widest = cols;
}

typedef struct {
    shell_t *sh;
    size_t width, per_row, in_row, last;   // `last`: columns of the match printed before
} tab_list_t;

// A note from outside (a key comment, an SSID), as termtext shows outside text: nothing in it
// reaches the terminal as a control or an invisible character. Line breaks and tabs become
// spaces, so it stays on its line.
static void tab_note(shell_t *sh, const char *note) {
    termtext_t t = TERMTEXT_INIT;
    char out[32 + 3];
    size_t len = strlen(note);
    for (size_t i = 0; i < len; i += 32) {
        size_t n = len - i < 32 ? len - i : 32;
        size_t got = termtext_filter(&t, (const uint8_t *)note + i, n, out);
        for (size_t j = 0; j < got; j++)
            if (out[j] == '\n' || out[j] == '\t')
                out[j] = ' ';
        write_out(sh, out, got);
    }
    write_out(sh, out, termtext_flush(&t, out));
}

// One match of the list, in columns `width` wide; no spaces at the end of a row. With notes
// (per_row 1), the note after the column.
static void tab_print(const char *word, char end, const char *note, void *arg) {
    tab_list_t *l = arg;
    if (l->in_row == l->per_row) {
        write_out(l->sh, "\n", 1);
        l->in_row = 0;
    } else if (l->in_row) {
        shell_printf(l->sh, "%*s", (int)(l->width - l->last), "");
    }
    l->in_row++;
    write_out(l->sh, word, strlen(word));
    if (end == '/')
        write_out(l->sh, "/", 1);
    l->last = text_columns(word, strlen(word)) + (end == '/');
    if (note && *note) {
        shell_printf(l->sh, "%*s", (int)(l->width - l->last), "");
        tab_note(l->sh, note);
    }
}

#if SOS_HAVE_FILES
// The home a ~ on the line being typed means; false for none. Never mounts a card, as Tab doesn't.
static bool tab_home(shell_t *sh, char *out, size_t cap) {
    return !shell_home(sh, shell_login_uid(sh), shell_login_user(sh), false, out, cap);
}
#endif

// The matches for what's typed: the answer to a question that has a completer (never a secret
// one), or a command line. False if Tab has nothing to complete from here. An answer is taken
// as typed (no quoting: at->quote and at->escape stay clear).
static bool tab_source(shell_t *sh, complete_at_t *at, size_t *n, complete_fn fn, void *arg,
                       bool *partial) {
    if (sh->ask.fn) {
        if (!sh->ask.complete || sh->ask.secret)
            return false;
        *n = complete_answer(sh, sh->ask.complete, sh->le.text, sh->le.cursor, sh->ask.words,
                             sh->ask.chars, &at->start, fn, arg, partial);
        at->typed = sh->le.cursor - at->start;
        at->quote = '\0';
        at->escape = false;
        return true;
    }
    const shell_cmd_t *const *tables = shell_command_tables(sh);
    if (!tables)
        return false;
#if SOS_HAVE_FILES
    complete_src_t src = {tables, shell_rights(sh), shell_list_dir, sh, shell_byname_names,
                          shell_byname_app, tab_home};
#else
    complete_src_t src = {tables, shell_rights(sh), NULL, sh, NULL, NULL, NULL};     // no card: no paths to offer
#endif
    *n = complete_words(&src, sh->le.text, sh->le.cursor, at, fn, arg, partial);
    return true;
}

// Spell text[0..n) for the command line after what `at` says is typed, at out[0..room). Outside
// quotes a space, quote, backslash, bracket, wildcard or operator character gets a backslash (not the first
// byte when the line already ends in one), and so does a ~ or a # that starts the word (`first`: nothing of it
// is typed yet), as it is a name's and neither the home nor a comment. Inside '...' each byte goes in as it is but a "'",
// which closes the quote, is escaped and opens it again ('\''); inside "..." each but '"' and '\', and the ?
// of a $? (the last status), which "" keeps apart from its $. `last`: the byte the line has before it, '\\' only for
// one that is a character itself: inside "..." it is doubled before one it would escape.
// The quote stays open. Returns the bytes, or SIZE_MAX when they don't fit.
static size_t tab_spell(const complete_at_t *at, bool first, char last, const char *text, size_t n, char *out,
                        size_t room) {
    size_t len = 0;
    for (size_t i = 0; i < n; i++) {
        char c = text[i];
        const char *pre = "";
        if (at->quote == '\'') {
            if (c == '\'')
                pre = "'\\'";
        } else if (at->quote == '"') {
            if (c == '"' || c == '\\')
                pre = i == 0 && last == '\\' ? "\\\\" : "\\";
            else if (c == '?' && (i ? text[i - 1] : last) == '$')
                pre = "\"\"";
        } else if (!(at->escape && i == 0) &&
                   (strchr(" '\"\\|>&;<()*?", c) || ((c == '~' || c == '#') && first && i == 0))) {
            pre = "\\";
        }
        size_t p = strlen(pre);
        if (len + p + 1 > room)
            return SIZE_MAX;
        memcpy(out + len, pre, p);
        len += p;
        out[len++] = c;
    }
    return len;
}

// The byte before the cursor; not a backslash that belongs to one before it (`\\`).
static char tab_last(const shell_t *sh) {
    size_t n = 0;
    while (n < sh->le.cursor && sh->le.text[sh->le.cursor - 1 - n] == '\\')
        n++;
    return n ? (n % 2 ? '\\' : '\0') : sh->le.cursor ? sh->le.text[sh->le.cursor - 1] : '\0';
}

static void line_tab(shell_t *sh, bool again) {
    size_t n;
    complete_at_t at;
    bool partial;
    tab_matches_t m = {0};
    if (!tab_source(sh, &at, &n, tab_collect, &m, &partial))
        return;
    size_t typed = at.typed;
    if (n == 0) {
        shell_term_ctl(sh, "\a");
        return;
    }
    // Two names can share the first bytes of different characters: stop before those.
    while (m.common > typed && ((unsigned char)m.first[m.common] & 0xc0) == 0x80)
        m.common--;
    // A directory cut short may hold more matches, which needn't share what these do (dev-1:
    // "f29" in 300 files read 256 of them and would have become "f29.txt", with f290.txt to
    // f299.txt unread): then don't add to the line at all, only list.
    bool whole = !m.differ && !partial;
    if ((m.common > typed && !partial) || whole) {
        // A single match ends with ' ' or '/'; not with ' ' inside an open quote (it would be
        // part of the name: the person closes the quote) nor right after a backslash.
        char end = whole ? m.first_end : '\0';
        if (end == ' ' && (at.quote || (at.escape && m.common == typed)))
            end = '\0';
        char out[LINEEDIT_MAX];             // inserted at the cursor (docs/design/line-editing.md §5)
        size_t room = LINEEDIT_MAX - sh->le.len;
        size_t add = sh->ask.fn ? m.common - typed
                                : tab_spell(&at, at.start == sh->le.cursor, tab_last(sh), m.first + typed,
                                            m.common - typed, out, room);
        if (add == SIZE_MAX || add + (end != '\0') > room) {
            shell_term_ctl(sh, "\a");
            return;
        }
        if (sh->ask.fn)
            memcpy(out, m.first + typed, add);
        if (end)
            out[add++] = end;
        history_edited(sh);
        lineedit_insert(&sh->le, out, add);
        return;
    }
    if (!again) {
        sh->in.tab_pressed = true;
        shell_term_ctl(sh, "\a");
        return;
    }
    size_t cursor = sh->le.cursor;      // the list goes below the whole line; the cursor
    edit_to_end(sh);                    // comes back where it was
    tab_list_t l = {.sh = sh, .width = m.widest + 2};
    l.per_row = m.notes ? 1 : TAB_LIST_COLUMNS / l.width;
    if (!l.per_row)
        l.per_row = 1;
    write_out(sh, "\n", 1);
    tab_source(sh, &at, &n, tab_print, &l, &partial);
    if (partial)
        shell_printf(sh, sh->ask.fn ? "\n(more may come: Tab again in a moment)"
                                    : "\n(more: too many names to list here)");
    write_out(sh, "\n", 1);
    prompt(sh);
    lineedit_set_cursor(&sh->le, cursor);
    edit_draw(sh, edit_emit);
}


// --- Ctrl-R: reverse incremental search (docs/design/line-editing-2.md §4) -----------------------

static void draft_wipe(shell_t *sh) {
    wipe(sh->hist.draft, sizeof(sh->hist.draft));
    sh->hist.draft_len = 0;
}

// The newest entry from `from` back (counted from the newest) that holds the query: shown in the
// line with the cursor at its last occurrence in it (the first a backwards scan meets). One stop
// per entry (D7). False if none.
static bool search_find(shell_t *sh, int from) {
    size_t q = sh->hist.search.q_len;
    if (q == 0 || from < 0)
        return false;
    int count = history_count(sh);
    for (int back = from; back < count; back++) {
        const char *e = history_entry(sh, back);
        size_t n = strlen(e);
        for (size_t i = n >= q ? n - q + 1 : 0; i-- > 0;) {
            if (memcmp(e + i, sh->hist.search.q, q) == 0) {
                // The line leaves out zero-width characters at the entry's start (an entry
                // from before #495 may have them): the match is that much earlier in it.
                size_t skip = lineedit_set(&sh->le, e, n);
                lineedit_set_cursor(&sh->le, i > skip ? i - skip : 0);
                sh->hist.search.entry = back;
                return true;
            }
        }
    }
    return false;
}

static void search_start(shell_t *sh) {
    sh->hist.search.before_pos = sh->hist.pos;
    sh->hist.search.before_cursor = sh->le.cursor;
    if (sh->hist.pos < 0) {          // the line being typed waits in the draft, as for Up
        memcpy(sh->hist.draft, sh->le.text, sh->le.len);
        sh->hist.draft_len = sh->le.len;
    }
    sh->hist.search.on = true;
    sh->hist.search.failed = false;
    sh->hist.search.entry = -1;
    sh->hist.search.q_len = 0;
    sh->hist.search.dirty = true;
}

// Leave the search. The query is kept for Ctrl-R Ctrl-R and wiped from `q`. `redraw`: the normal
// prompt is drawn again at the next flush (not for Ctrl-C, whose ^C follows the search line).
static void search_end(shell_t *sh, bool redraw) {
    if (sh->hist.search.q_len) {
        wipe(sh->hist.search.last, sizeof(sh->hist.search.last));
        memcpy(sh->hist.search.last, sh->hist.search.q, sh->hist.search.q_len);
        sh->hist.search.last_len = sh->hist.search.q_len;
    }
    wipe(sh->hist.search.q, sizeof(sh->hist.search.q));
    sh->hist.search.q_len = 0;
    sh->hist.search.on = false;
    sh->hist.search.failed = false;
    sh->hist.search.dirty = redraw;
    pend_drop(sh);                      // half a character of the query
}

// Accept: the match stays in the line, and Up/Down go on from its entry; the line typed before
// stays in the draft for Down to give back.
static void search_accept(shell_t *sh, bool redraw) {
    sh->hist.pos = sh->hist.search.entry >= 0 ? sh->hist.search.entry : sh->hist.search.before_pos;
    if (sh->hist.pos < 0)
        draft_wipe(sh);                 // nothing matched: the line is the one typed, no copy kept
    search_end(sh, redraw);
}

// Ctrl-G: the line from before the search, with its cursor.
static void search_cancel(shell_t *sh) {
    int pos = sh->hist.search.before_pos;
    if (pos >= 0) {
        const char *e = history_entry(sh, pos);
        lineedit_set(&sh->le, e, strlen(e));
    } else {
        lineedit_set(&sh->le, sh->hist.draft, sh->hist.draft_len);
        draft_wipe(sh);
    }
    lineedit_set_cursor(&sh->le, sh->hist.search.before_cursor);
    sh->hist.pos = pos;
    search_end(sh, true);
}

// A character of the query: the search goes on from the current match (a longer query may stay
// on it). A query never starts with a zero-width character (the cursor would land between a
// character and its marks).
static void search_add(shell_t *sh, unsigned char c) {
    size_t n = pend_feed(sh, c);
    if (!n)
        return;
    uint32_t cp = sh->in.pend[0] < 0x80 ? sh->in.pend[0] : (uint32_t)(sh->in.pend[0] & (0x7f >> n));
    for (size_t i = 1; i < n; i++)
        cp = cp << 6 | (sh->in.pend[i] & 0x3f);
    bool fits = sh->hist.search.q_len + n <= sizeof(sh->hist.search.q);
    if (fits && (sh->hist.search.q_len || charwidth(cp) > 0)) {
        memcpy(sh->hist.search.q + sh->hist.search.q_len, sh->in.pend, n);
        sh->hist.search.q_len = (unsigned char)(sh->hist.search.q_len + n);
        int from = sh->hist.search.entry < 0 ? 0 : sh->hist.search.entry;
        sh->hist.search.failed = !search_find(sh, from);
        sh->hist.search.dirty = true;
    }
    pend_drop(sh);
}

// Ctrl-R during a search: the next older match; with an empty query, the last search's (bash).
static void search_older(shell_t *sh) {
    int from = sh->hist.search.entry + 1;
    if (sh->hist.search.q_len == 0) {
        if (!sh->hist.search.last_len)
            return;
        memcpy(sh->hist.search.q, sh->hist.search.last, sh->hist.search.last_len);
        sh->hist.search.q_len = sh->hist.search.last_len;
        from = sh->hist.search.entry < 0 ? 0 : sh->hist.search.entry;
    }
    sh->hist.search.failed = !search_find(sh, from);
    sh->hist.search.dirty = true;
}

// Backspace: the query's last character; then the search starts again from the newest (D6).
static void search_backspace(shell_t *sh) {
    if (sh->in.pend_len) {
        pend_drop(sh);
        return;
    }
    size_t n = sh->hist.search.q_len;
    if (!n)
        return;
    do
        n--;
    while (n > 0 && (sh->hist.search.q[n] & 0xc0) == 0x80);
    wipe(sh->hist.search.q + n, sh->hist.search.q_len - n);
    sh->hist.search.q_len = (unsigned char)n;
    sh->hist.search.failed = n && !search_find(sh, 0);
    sh->hist.search.dirty = true;
}

// A key during a search: true if the search took it. Any other key ends the search with the match
// in the line, and is then handled as usual (bash): false.
static bool search_key(shell_t *sh, int k) {
    switch (k) {
    case KEYS_NONE:                     // part of a sequence
        return true;
    case 0x12:                          // Ctrl-R
        search_older(sh);
        return true;
    case 0x7f: case '\b':
        search_backspace(sh);
        return true;
    case 0x07:                          // Ctrl-G
        search_cancel(sh);
        return true;
    case 0x03:                          // Ctrl-C: ^C after the search line, the line discarded,
        search_end(sh, false);          // and the one typed before the search with it
        sh->hist.pos = -1;
        draft_wipe(sh);
        return false;
    default:
        break;
    }
    if (k >= 0x20 && k <= 0xff && k != 0x7f) {
        search_add(sh, (unsigned char)k);
        return true;
    }
    search_accept(sh, true);
    return false;
}

// Before something is printed below the line (Enter, Tab, Ctrl-C, Up/Down, logout): a Ctrl-L
// still to clear, or still waiting for the console's width, is drawn now at the width known.
static void redraw_now(shell_t *sh) {
    if (sh->term.redraw)
        edit_flush(sh);
    if (sh->term.redraw_held) {
        sh->term.redraw_held = false;
        prompt_draw(sh);
        edit_draw(sh, edit_emit);
    }
}

// An editing key (docs/design/line-editing.md, the #355 table): true if it was one. Only with
// cursor editing (a terminal, not a secret prompt); elsewhere these keys do nothing, as before.
static bool edit_key(shell_t *sh, int k) {
    lineedit_t *le = &sh->le;
    bool changed = false;
    switch (k) {
    case KEY_LEFT:  case 0x02: lineedit_left(le); return true;          // Ctrl-B
    case KEY_RIGHT: case 0x06: lineedit_right(le); return true;         // Ctrl-F
    case KEY_HOME:  case 0x01: lineedit_home(le); return true;          // Ctrl-A
    case KEY_END:   case 0x05: lineedit_end(le); return true;           // Ctrl-E
    case KEY_WORD_LEFT:  lineedit_word_left(le); return true;           // Alt-B, Ctrl-Left
    case KEY_WORD_RIGHT: lineedit_word_right(le); return true;          // Alt-F, Ctrl-Right
    case KEY_DELETE:         changed = lineedit_delete(le); break;
    case 0x17:               changed = lineedit_kill_word_back_ws(le); break;   // Ctrl-W
    case KEY_WORD_BACKSPACE: changed = lineedit_kill_word_back(le); break;      // Alt-Backspace
    case KEY_WORD_DELETE:    changed = lineedit_kill_word_forward(le); break;   // Alt-D
    case 0x15:               changed = lineedit_kill_to_start(le); break;       // Ctrl-U
    case 0x0b:               changed = lineedit_kill_to_end(le); break;         // Ctrl-K
    case 0x19:               changed = lineedit_yank(le); break;                // Ctrl-Y
    case 0x14:               changed = lineedit_transpose(le); break;           // Ctrl-T
    default:
        return false;
    }
    if (changed)
        history_edited(sh);
    return true;
}

// Line editing for `n` input bytes. Edits change the line; the screen follows in one render when
// the bytes are done (edit_flush(), from shell_poll) or before anything is printed. Stops early
// (stashing the rest) if a command starts a job.
// What one shell_poll() pass takes of the input (#536): a few command lines, and no further byte once
// it has run INPUT_PASS_US (a line's patterns and a Tab read directories). The rest is kept as
// typeahead for the next pass, in its order, so the main loop (and the other sessions) keep going. It
// bounds what starts: a line or a key under way is finished.
#define LINES_PER_PASS 4
#define INPUT_PASS_US 100000
static unsigned lines_this_pass;
static uint64_t pass_from_us;
static bool pass_waits_room;            // a line waits for the output before it (line_waits())

// Never inside a sequence: a terminal's answer that began goes to its end (KEYS_STRING_MAX), as one that
// waits there too long is taken for typed (keys_time()).
static bool pass_over(const shell_t *sh) {
    return !keys_midway(&sh->in.keys) &&
           (lines_this_pass >= LINES_PER_PASS || shell_now_us() - pass_from_us >= INPUT_PASS_US);
}

// Enter while the channel still has much to send: the line starts once that has gone out, as a job's
// next step does, so that lines typed ahead don't print more than a slow client takes in time.
static bool line_waits(shell_t *sh, char c) {
    if ((c != '\r' && (c != '\n' || sh->in.last_was_cr)) || keys_midway(&sh->in.keys) ||
        !sh->io->line_waits || !sh->io->line_waits(sh->ctx))
        return false;
    pass_waits_room = true;
    return true;
}

// Enter on a line that lost some of its bytes (lineedit_t.lost): none of it runs, as a script
// refuses a line over SHELL_LINE_MAX. An answer is not used: the question is cancelled as Ctrl-C
// would, not asked again, since the next line of piped input would be taken for it. Nothing of
// either is shown (an answer may be a secret) or kept in the history.
static void line_lost(shell_t *sh) {
    bool answer = sh->ask.fn != NULL;
    if (answer)
        lineedit_wipe_kill(&sh->le);
    lineedit_clear(&sh->le);
    shown_forget(sh);
    if (sh->in.beheaded)
        own_word(sh, answer ? "answer without its beginning; not used\n" : "line without its beginning; not run\n");
    else
        own_word(sh, answer ? "answer over %d bytes; not used\n" : "line over %d bytes; not run\n",
                      SHELL_LINE_MAX);
    sh->in.beheaded = false;
    shell_job_failed(sh);
    answer_question(sh, NULL);
}

// The time goes with every byte: what an earlier one of the same read started may have taken long.
static int key_in(shell_t *sh, char c) {
    keys_time(&sh->in.keys, (uint32_t)(shell_now_us() / 1000));
    return keys_feed(&sh->in.keys, (unsigned char)c);
}

// `n` bytes weren't taken (shell_input_fresh()).
static void input_dropped(shell_t *sh, size_t n) {
    if (!n)
        return;
    sh->in.dropped = sh->in.cut = true;     // the next pass's too, at once
    sh->in.dropped_us = (uint32_t)shell_now_us();
    loop_due_now();
}

// A shell for one line, which has ended or waits for its next part: nothing that is typed now is a line.
static bool takes_no_line(const shell_t *sh) {
    return sh->one_line && !sh->job.fn && !sh->ask.fn;
}

// Ctrl-C, or a question without an answer: its command may not have said that it failed.
static void line_stopped(shell_t *sh) {
    if (!sh->job.fn && !sh->ask.fn && sh->job.status == SHELL_OK)
        line_not_run(sh);
}

static void process_input(shell_t *sh, const char *buf, size_t n) {
    if (sh->in.fresh) {                     // dropped to the end of the pass (shell_input_fresh())
        input_dropped(sh, n);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        char c = buf[i];
        if (takes_no_line(sh) && !(c == 0x03 && list_waiting(sh)))     // (Ctrl-C between two parts ends the rest)
            return;
        if ((i && pass_over(sh)) || line_waits(sh, c)) {
            stash(sh, buf + i, n - i);
            return;
        }
        if (c == '\n' && sh->in.last_was_cr) {      // swallow LF of a CRLF pair
            sh->in.last_was_cr = false;
            continue;
        }
        sh->in.last_was_cr = (c == '\r');

        // Shift+key is the key here: only the editor selects with it (keys.h, #748).
        int k = keys_unshift(key_in(sh, c));
        bool tab_again = sh->in.tab_pressed;       // any other key in between starts over
        sh->in.tab_pressed = false;
        if (k == KEY_CURSOR_POS) {              // the console's width, if it was asked
            width_answer(sh);
            continue;
        }
        if (k == 0x0c) {                        // Ctrl-L: clear and draw again (a terminal only)
            if (!no_terminal(sh))
                sh->term.redraw = true;
            continue;
        }
        if (sh->hist.search.on && search_key(sh, k))
            continue;
        if (k == 0x12) {                        // Ctrl-R: the command prompt, or a question
            if (editing(sh) && (!sh->ask.fn || sh->ask.hist))   // with its own history
                search_start(sh);
            continue;
        }
        if ((sh->term.redraw || sh->term.redraw_held) &&
            (k == '\t' || k == KEY_UP || k == KEY_DOWN || k == '\r' || k == '\n' || k == 0x03 ||
             (k == 0x04 && !sh->le.len)))
            redraw_now(sh);
        if (k == '\t') {
            if (!sh->ask.fn || (sh->ask.complete && !sh->ask.secret)) {   // never at a password
                edit_flush(sh);
                line_tab(sh, tab_again);
            }
            continue;
        }
        if (k == KEY_UP || k == KEY_DOWN) {     // history: with a terminal only, as Ctrl-R
            if (editing(sh)) {
                edit_flush(sh);
                history_key(sh, k);
            }
            continue;
        }
        if (k == 0x04 && sh->le.len && editing(sh)) {   // Ctrl-D in a line: delete
            if (lineedit_delete(&sh->le))
                history_edited(sh);
            continue;
        }
        if (editing(sh) && edit_key(sh, k))
            continue;
        if (k == KEYS_NONE || k > 0xff)         // other special keys
            continue;
        if (c == '\r' || c == '\n') {
            history_edited(sh);
            edit_to_end(sh);                    // the cursor below the whole line
            shell_printf(sh, "\n");
            pend_drop(sh);                      // a character cut short: not part of the line
            if (sh->le.lost) {
                line_lost(sh);
                if (sh->job.fn) {          // the cancelled question's caller started a job
                    stash(sh, buf + i + 1, n - (i + 1));
                    return;
                }
                prompt(sh);
                if (list_keeps(sh, buf + i + 1, n - (i + 1)))
                    return;
                continue;
            }
            sh->in.beheaded = false;            // that one was erased: this is another
            memcpy(sh->line, sh->le.text, sh->le.len);
            sh->line[sh->le.len] = '\0';
            lineedit_clear(&sh->le);
            shown_forget(sh);
            if (sh->ask.fn && sh->ask.hist) {   // a question's own history: the answer as typed
                hist_t h = hist_now(sh);
                hist_add(&h, sh->line);
            }
            if (!answer_question(sh, sh->line))
                run_line(sh, sh->line, false);
            if (sh->job.fn) {  // the command started a job: keep the rest for afterwards, unless
                if (!sh->job.pipe.paging)       // the pager has the screen (not keys for it)
                    stash(sh, buf + i + 1, n - (i + 1));
                return;
            }
            prompt(sh);
            if (list_keeps(sh, buf + i + 1, n - (i + 1)))
                return;
            if (sh->in.fresh) {             // not an answer to what this line asks
                input_dropped(sh, n - (i + 1));
                return;
            }
            lines_this_pass++;
        } else if (c == 0x7f || c == '\b') {
            line_backspace(sh);
        } else if (c == 0x03) {                  // Ctrl-C: discard line, cancel a question
            history_edited(sh);
            edit_to_end(sh);
            shell_printf(sh, "^C\n");
            if (sh->ask.fn)                     // an answer may hold a secret: so may the kill
                lineedit_wipe_kill(&sh->le);    // buffer (design §5)
            lineedit_clear(&sh->le);
            pend_drop(sh);
            shown_forget(sh);
            sh->job.time_cancel = sh->job.timed && sh->ask.fn;
            list_end(sh);
            answer_question(sh, NULL);
            if (sh->job.fn) {                      // the answer started a job (the console's
                stash(sh, buf + i + 1, n - (i + 1));    // login holding its question back,
                return;                         // #667): the rest is the job's, no prompt
            }
            line_stopped(sh);
            prompt(sh);
            if (list_keeps(sh, buf + i + 1, n - (i + 1)))
                return;
        } else if (c == 0x04) {                  // Ctrl-D on an empty line: logout
            if (sh->le.len == 0) {
                shell_printf(sh, "\n");
                pend_drop(sh);
                if (sh->ask.fn && (sh->ask.eof || sh->one_line)) {  // ...or end of input for the question
                    if (sh->ask.eof) {
                        answer_question(sh, SHELL_EOF);
                    } else {                        // as Ctrl-C
                        list_end(sh);
                        answer_question(sh, NULL);
                        line_stopped(sh);
                    }
                    if (sh->job.fn) {
                        stash(sh, buf + i + 1, n - (i + 1));
                        return;
                    }
                } else {
                    sh->lines++;                // a line of its own, for logout's "in a row"
                    shell_logout(sh);
                    if (sh->job.fn) {              // the console locked and holds its question
                        stash(sh, buf + i + 1, n - (i + 1));    // back (#667): no prompt
                        return;
                    }
                }
                prompt(sh);
                if (list_keeps(sh, buf + i + 1, n - (i + 1)))
                    return;
                if (sh->in.fresh) {
                    input_dropped(sh, n - (i + 1));
                    return;
                }
            }
        } else if ((unsigned char)c >= 0x20 && c != 0x7f) {
            line_add(sh, (unsigned char)c);
        }
    }
}

bool shell_input_ended(shell_t *sh) {
    if (!sh->ask.fn || shell_fg_busy(sh))
        return false;
    if (sh->hist.search.on)
        search_end(sh, false);
    lineedit_clear(&sh->le);            // no Enter came: half an answer is not one
    pend_drop(sh);
    shown_forget(sh);
    sh->in.keys = (keys_t)KEYS_INIT;          // nor half an escape sequence, which would take the key
    char key = sh->ask.eof ? 0x04 : 0x03;
    sh->in.fresh = false;               // nothing more comes that is to be dropped, and this key counts
    sh->input_over = true;
    process_input(sh, &key, 1);
    sh->input_over = false;
    return true;
}

// Raw input mode: decode the bytes into keys for the job. Enter is '\r' whichever of CR, LF or
// CRLF the terminal sends.
// Returns the bytes used: all of them, or fewer when the job said its pass is full.
// A pass of them ends too when it has run INPUT_PASS_US (`*took`: a key has been taken, so every
// pass takes one), but never inside a sequence.
static size_t raw_keys(shell_t *sh, const char *buf, size_t n, bool *took) {
    for (size_t i = 0; i < n && sh->job.key; i++) {
        if (*took && !keys_midway(&sh->in.keys) && shell_now_us() - pass_from_us >= INPUT_PASS_US)
            sh->raw_full = true;
        if (sh->raw_full)
            return i;
        *took = true;
        char c = buf[i];
        if (c == '\n' && sh->in.last_was_cr) {
            sh->in.last_was_cr = false;
            continue;
        }
        sh->in.last_was_cr = (c == '\r');
        int k = key_in(sh, c);
        if (k == KEYS_NONE)
            continue;
        list_key(sh, k);
        sh->job.key(sh, k == '\n' ? '\r' : k, sh->job.arg);
    }
    return n;
}

void shell_raw_pass_full(shell_t *sh) {
    sh->raw_full = true;
}

void shell_raw_ctrl_c_first(shell_t *sh, bool on) {
    sh->job.ctrl_c_first = on;
}

void shell_raw_end_key(shell_t *sh, char c) {
    sh->job.end_key = c;
}

void shell_drop_rest(shell_t *sh) {
    if (sh->list && !sh->jobs.cur)      // a background job's end is no word on the line in front
        sh->list->dropped = true;
}

// What waits in the channel goes into the type-ahead, as far as that has room, though the channel holds
// input back for its output; then how much of the type-ahead the last `c` in it ends (0: it has none).
static size_t ahead_last(shell_t *sh, char c) {
    char buf[32];
    int n;
    for (size_t room; (room = sizeof(sh->ahead.buf) - sh->ahead.len) > 0; stash(sh, buf, (size_t)n)) {
        n = input_read(sh, true, buf, (int)(room < sizeof(buf) ? room : sizeof(buf)));
        if (n <= 0)
            break;
        sh->last_input_us = shell_now_us();
    }
    wipe(buf, sizeof(buf));                 // it may have held a password's bytes
    size_t gone = 0;
    for (size_t i = 0; i < sh->ahead.len && i < sizeof(sh->ahead.buf); i++)
        if (sh->ahead.buf[i] == c)
            gone = i + 1;
    return gone;
}

// Drop the first `gone` bytes of the type-ahead.
static void ahead_cut(shell_t *sh, size_t gone) {
    const size_t left = sh->ahead.len - gone;
    memmove(sh->ahead.buf, sh->ahead.buf + gone, left);
    wipe(sh->ahead.buf + left, gone);
    sh->ahead.len = left;
    sh->ahead.lost = sh->ahead.lost && sh->ahead.lost_at >= gone;
    sh->ahead.lost_at = sh->ahead.lost ? sh->ahead.lost_at - gone : 0;
}

// For a program that `c` ends, Ctrl-C (shell_raw_ctrl_c_first()) or another (shell_raw_end_key()), with keys
// waiting: one typed behind them is its next key and they are dropped, as Linux does with what was typed before
// one. Looked for in the type-ahead and, where it is full, further in the channel (io->drop_to).
static bool raw_overtakes(shell_t *sh, char c) {
    if (!c)
        return false;
    size_t gone = ahead_last(sh, c);
    if (sh->io->drop_to && sh->io->drop_to(sh->ctx, c)) {
        shell_ahead_drop(sh);
        stash(sh, &c, 1);
    } else if (gone) {
        ahead_cut(sh, gone - 1);
    } else {
        return false;
    }
    sh->in.keys = (keys_t)KEYS_INIT;        // nothing of what was dropped goes on
    sh->in.last_was_cr = false;
    return true;
}

// While a raw-mode job runs: up to RAW_PASS_MAX input bytes go to the job as keys, then one step.
#define RAW_PASS_MAX 256

static void poll_raw(shell_t *sh) {
    bool bytes = sh->job.bytes == sh->job.key;     // it reads for itself
    if (!bytes && (sh->raw_full || sh->ahead.len) && raw_overtakes(sh, sh->job.ctrl_c_first ? 0x03 : sh->job.end_key))
        sh->raw_full = false;           // it doesn't wait for the work the other keys waited for
    if (sh->list)
        sh->list->pass = true;
    bool keyed = sh->ahead.len > 0;
    bool took = false;
    // Typed after the command that started the job, in the same read, or left by a full pass.
    if (sh->ahead.len && !bytes) {
        size_t len = sh->ahead.len;
        sh->ahead.len = 0;
        sh->ahead.lost = false;
        size_t used = raw_keys(sh, sh->ahead.buf, len, &took);
        memmove(sh->ahead.buf, sh->ahead.buf + used, len - used);
        sh->ahead.len = len - used;
        wipe(sh->ahead.buf + sh->ahead.len, used);  // it may have held a password's bytes (#667)
    }
    char buf[32];
    int n;
    size_t total = 0;
    // Nothing more is read while keys wait: they go first.
    while (!bytes && !sh->raw_full && !sh->ahead.len && total < RAW_PASS_MAX &&
           (n = input_read(sh, false, buf, sizeof(buf))) > 0) {
        sh->last_input_us = shell_now_us();
        size_t used = raw_keys(sh, buf, (size_t)n, &took);
        memcpy(sh->ahead.buf, buf + used, (size_t)n - used);
        sh->ahead.len = (size_t)n - used;
        total += (size_t)n;
    }
    wipe(buf, sizeof(buf));     // as above
    if (total >= RAW_PASS_MAX || sh->raw_full || (sh->ahead.len && !bytes))
        loop_due_now();         // more may wait, here or in the channel: the next pass takes it
    sh->raw_full = false;       // the step may set it again, for the next pass
    if (!sh->job.fn)               // key() must not end the job, but don't call NULL if it did
        return;
    if (!bytes && !keyed && !total && job_held(&sh->job)) {
        job_due(&sh->job);
        return;                 // every key ends a raw job's wait
    }
    sh->job.wait = (shell_wait_t){0};
    if (sh->job.fn(sh, sh->job.arg, false)) {
        if (sh->job.fn)
            job_due(&sh->job);
    } else {
        sh->job.fn = NULL;
        sh->job.arg = NULL;
        sh->job.key = NULL;
        if (sh->job.pipe.released) {            // the pager left: its producer asked a question
            pipe_resume(sh);
            if (sh->job.fn)
                return;
        }
        if (sh->job.pipe.drain && sh->job.pipe.prod) {  // q over a file stage: finish into the file
            pipeline_t *p = &sh->job.pipe;
            shell_job_fn prod = p->prod;
            void *arg = p->prod_arg;
            p->prod = NULL;
            p->prod_arg = NULL;
            p->drain = false;
            p->paging = false;                  // the pager is gone: the job's output is the line's
            own_word(sh, "writing the rest into the file; Ctrl-C stops\n");
            shell_run_job(sh, prod, arg);
            return;
        }
        if (sh->root_line)                      // the password was right: its line comes next
            return;
        if (!sh->term.at_line_start && !sh->io->plain && !list_next(sh))
            write_out(sh, "\n", 1);
        prompt(sh);
    }
}

// While a job runs: Ctrl-C cancels it (and drops input typed meanwhile); other input is kept.
// Input read while a job runs, at most this much a pass: kept as typeahead while it fits, the rest
// dropped, but read all the same so that a Ctrl-C after a long paste still stops the job (#536).
#define JOB_PASS_MAX 256

// `stuck`: its output is still going out, so it isn't stepped. Its keys are looked at all the same, for a
// Ctrl-C or Ctrl-Z, as far as the type-ahead has room (the rest stays in the channel, nothing is lost).
static void poll_job(shell_t *sh, bool stuck) {
    char buf[32];
    int n;
    bool cancel = false, stop = false;
    size_t total = 0, max = stuck ? sizeof(sh->ahead.buf) - sh->ahead.len : JOB_PASS_MAX;
    while (!cancel && total < max &&
           (n = input_read(sh, stuck, buf, (int)(max - total < sizeof(buf) ? max - total : sizeof(buf)))) > 0) {
        sh->last_input_us = shell_now_us();
        total += (size_t)n;
        for (int i = 0; i < n && !cancel; i++) {
            if (buf[i] == 0x03) {
                cancel = true;              // what was typed before it goes, what follows it stays
                sh->in.beheaded = false;
                sh->ahead.len = 0;
                sh->ahead.lost = false;
                stash(sh, buf + i + 1, (size_t)(n - i - 1));
            } else if (buf[i] == 0x1a)        // Ctrl-Z: stop it (jobs.md §3.4)
                stop = true;
            else if (sh->ahead.len < sizeof(sh->ahead.buf))
                stash(sh, &buf[i], 1);
            else
                ahead_lost(sh);             // dropped: the line it was part of is refused
        }
    }
    wipe(buf, sizeof(buf));                 // it may have held a password's bytes
    if (!stuck && total >= JOB_PASS_MAX)
        loop_due_now();                     // more may wait in the channel: the next pass reads it
    if (stop && !cancel) {
        if (fg_stop(sh)) {                  // the prompt is back; typed-ahead input waits
            sh->job.status = SHELL_FAILED;  // for $?: it hasn't done its work
            prompt(sh);
            return;
        }
        // Not stopped (said why): what was typed around the ^Z is dropped, so its two sides
        // never join into one line or one answer.
        shell_ahead_drop(sh);
    }
    if (cancel) {
        list_end(sh);
        sh->job.time_cancel = sh->job.timed;
        const char *mark = sh->term.at_line_start ? "^C\n" : "\n^C\n";
        if (sh->job.pipe.pending) {             // a pipeline: ^C first, straight to the terminal,
            term_out(sh, mark, strlen(mark));   // then held and captured output goes (and a
            size_t len;                     // tee or `>` file says it is incomplete)
            heap_release(HEAP_EDIT, filters_drop(sh, &len));
        } else {
            shell_printf(sh, "%s", mark);
        }
    }
    if (stuck && !cancel) {
        if (job_held(&sh->job))             // its time still goes to loop_due(); the output's
            loop_due(sh->job.wait.at);      // room wakes the loop as it goes out
        return;                             // step it once that has
    }
    if (!cancel && !stop && job_held(&sh->job)) {
        job_due(&sh->job);
        return;                             // Ctrl-C and Ctrl-Z end a wait; typeahead doesn't
    }
    sh->job.wait = (shell_wait_t){0};
    bool more = sh->job.fn(sh, sh->job.arg, cancel);
    if (more && !cancel && sh->job.pipe.pending && sh->job.pipe.done) {
        end_job_quietly(sh);                // head has its lines, or the capture is full
        more = false;
    }
    if (more && !cancel && page_now(sh)) {  // `| more` has its first output: page it now
        page_early(sh);
        return;
    }
    if (more && !cancel)
        job_due(&sh->job);                  // when its next step is due
    if (!more || cancel) {
        sh->job.fn = NULL;
        sh->job.arg = NULL;
        if (sh->job.pipe.pending) {             // the line ends: with `more` the pager takes over
            if (sh->ask.fn) {               // unless the job left a question: not piped
                pipe_release(sh);
            } else {
                if (sh->job.pipe.sink == PIPE_SINK_PAGER) {
                    sh->ahead.len = 0;      // typed meanwhile: not keys for the pager
                    sh->ahead.lost = false;
                }
                pipe_finish(sh);
                if (sh->job.fn)
                    return;
            }
        }
        if (!sh->term.at_line_start && !sh->io->plain && !(sh->ask.fn && sh->ask.here) && !list_next(sh))
            write_out(sh, "\n", 1);
        if (cancel)
            line_stopped(sh);
        prompt(sh);
    }
}

// A line waits for the output before it: what is typed meanwhile is type-ahead, as far as that has room
// (the rest stays in the channel, so a paste loses nothing), and a Ctrl-C in it drops the line and all
// typed before the Ctrl-C, as during a job.
static void waiting_cancel(shell_t *sh) {
    size_t gone = ahead_last(sh, 0x03);
    if (!gone)
        return;
    ahead_cut(sh, gone);
    pass_waits_room = false;
    process_input(sh, "\x03", 1);
}

// A long paste comes in over several passes, with the network's pauses: what is dropped of it ends when
// nothing has come for this long. Nobody reads a question and types within it.
#define DROP_QUIET_US 100000

// The rest of a paste for a program that has ended (shell_input_drop()) is read and dropped, whatever runs by now, until
// nothing has come for REST_QUIET_US (a sender that waited for room answers only after the network's time there and
// back). A key by itself is no paste: it ends that, and is read as any other, if it comes after REST_KEY_US without
// one; Ctrl-C and Ctrl-Z at once. Then how much it was is said, once no full-screen program is there.
#define REST_PASS_MAX 4096
#define REST_QUIET_US 300000
#define REST_KEY_US 100000
static void rest_drop(shell_t *sh) {
    if (sh->in.rest) {
        int (*read)(void *, char *, int) = sh->io->read_ahead ? sh->io->read_ahead : sh->io->read;
        uint32_t now = (uint32_t)shell_now_us(), quiet = now - sh->in.rest_us, total = 0;
        char buf[64] = {0};
        for (int n = 1; total < REST_PASS_MAX && n > 0; total += n > 0 ? (uint32_t)n : 0) {
            size_t at = total < sizeof(buf) ? total : 0;        // the first ones stay, if they are few
            n = read(sh->ctx, buf + at, (int)(sizeof(buf) - at));
        }
        unsigned char c = (unsigned char)buf[0];
        bool stop = total == 1 && (c == 0x03 || c == 0x1a);
        bool key = total == 1 || (total && total <= sizeof(sh->in.typed) && (c == 0x1b || c >= 0xc0));
        if (stop || (key && quiet >= REST_KEY_US)) {
            memcpy(sh->in.typed, buf, total);
            sh->in.typed_n = (unsigned char)total;
            sh->in.rest = false;
            sh->in.rest_some = sh->in.rest_some && !stop;
            sh->in.keys = (keys_t)KEYS_INIT;
            loop_due_now();
        } else if (total) {
            sh->last_input_us = shell_now_us();
            sh->in.rest_us = now;
            sh->in.rest_n += total;
            sh->in.rest_some = true;
            quiet = 0;
        }
        wipe(buf, sizeof(buf));
        sh->in.rest = sh->in.rest && quiet < REST_QUIET_US;
        if (sh->in.rest)
            loop_due(shell_now_us() + (total < REST_PASS_MAX ? REST_QUIET_US - quiet : 0));
    }
    if (sh->in.rest || !sh->in.rest_n || (sh->job.fn && sh->job.key))
        return;
    shell_hide_input(sh);
    own_word(sh, "input that the program didn't take was dropped (%lu bytes)\n", (unsigned long)sh->in.rest_n);
    shell_show_input(sh);
    sh->in.rest_n = 0;
}

// The foreground: input, the line editor, the job that owns the terminal.
static void poll_fg(shell_t *sh) {
    char buf[32];
    int n;
    lines_this_pass = 0;
    pass_from_us = shell_now_us();
    pass_waits_room = false;
    sh->in.fresh = sh->in.fresh && (sh->in.cut || (sh->in.dropped &&
                                    (uint32_t)shell_now_us() - sh->in.dropped_us < DROP_QUIET_US));
    sh->in.cut = false;
    if (sh->in.beheaded && !sh->le.lost && !sh->ahead.len && !sh->job.fn)
        sh->in.beheaded = false;        // that line has gone, by Ctrl-C say
    rest_drop(sh);
    if (root_line_run(sh) || list_run(sh))
        return;
    if (takes_no_line(sh))
        return;
    pipe_tick(&sh->job.pipe);       // a line runs: tee and `>` sync a stalled stream
    chain_tick(sh);
    if (sh->job.fn) {
        bool stuck = sh->io->out_backlog && sh->io->out_backlog(sh->ctx);
        if (stuck && sh->job.key) {     // the keys are the program's: it reads them once it is stepped
            if (job_held(&sh->job))
                loop_due(sh->job.wait.at);
            return;
        }
        // The whole of it is the line's (#1014): a `>` file is closed, and the filters write
        // their last lines, after the last step.
        meter_id_t was = meter_enter(sh->job.meter, shell_now_us());
        if (sh->job.key)
            poll_raw(sh);
        else
            poll_job(sh, stuck);
        meter_leave(was, shell_now_us());
        if (!sh->job.fn && sh->ahead.len)
            loop_due_now();     // the job ended with input typed during it: the next pass
        return;
    }
    if (sh->ahead.len) {        // input typed during the last job
        char ahead[sizeof(sh->ahead.buf)];
        size_t len = sh->ahead.len;
        bool lost = sh->ahead.lost;
        size_t at = lost && sh->ahead.lost_at < len ? sh->ahead.lost_at : len;
        memcpy(ahead, sh->ahead.buf, len);
        sh->ahead.len = 0;
        sh->ahead.lost = false;
        sh->le.lost = sh->le.lost || sh->in.beheaded;
        // Typed-ahead input can be a password (typed while a check was running): don't leave
        // copies of it behind.
        memset(sh->ahead.buf, 0, len);
        process_input(sh, ahead, at);
        if (lost && (sh->job.fn || sh->ahead.len || list_waiting(sh))) {
            // A line before the loss started a job, or the pass ran its lines: the rest waits
            // again, the loss still where it was (it came from `ahead`, so it fits).
            sh->ahead.lost = true;
            sh->ahead.lost_at = sh->ahead.len;
            stash(sh, ahead + at, len - at);
        } else if (lost && !sh->in.fresh) {  // not into the answer to a question that dropped the rest
            input_lost(sh);
            process_input(sh, ahead + at, len - at);
        }
        volatile char *v = ahead;
        for (size_t i = 0; i < len; i++)
            v[i] = 0;
        if (sh->job.fn)
            return;
    }
    // Until a line starts a job or the pass has run its lines (the rest of what was read then
    // waits as typeahead: process_input()). What is to be dropped is read to its end (shell_input_fresh()).
    while (!sh->job.fn && !sh->ahead.len && !list_waiting(sh) && !takes_no_line(sh) && (sh->in.fresh || !pass_over(sh)) &&
           (n = input_read(sh, false, buf, sizeof(buf))) > 0) {
        sh->last_input_us = shell_now_us();
        process_input(sh, buf, (size_t)n);
    }
    if (pass_waits_room && !sh->job.fn)
        waiting_cancel(sh);
    // A channel whose output is used up for this pass, or waits for its client, gives no input either
    // (session_read(), ssh_session_read()): there may be more of what is to be dropped. Its room wakes
    // the loop (io->room_wake).
    if (sh->in.fresh)
        sh->in.cut = sh->in.cut || (sh->io->write_space && sh->io->write_space(sh->ctx) <= 0) ||
                     (sh->io->out_backlog && sh->io->out_backlog(sh->ctx));
    wipe(buf, sizeof(buf));             // it may have held a password's bytes
    if (sh->term.width_query == WQ_ASKED &&
        shell_now_us() - sh->term.width_asked_us >= WIDTH_WAIT_US)
        sh->term.width_query = WQ_DONE;      // no answer: 80 columns for this session
    else if (sh->term.width_query == WQ_ASKED)
        loop_due(sh->term.width_asked_us + WIDTH_WAIT_US);
    // Input left for the next pass: typed ahead during a job that ended, or past this pass's
    // share. Nothing else wakes the loop for it (it's been read, or the wake was taken); a line that
    // waits for the output is woken by its room.
    if (!sh->job.fn && !pass_waits_room && (sh->ahead.len || pass_over(sh)))
        loop_due_now();
    edit_flush(sh);                     // this pass's input in one render (and a new width)
}

// --- a root line whose connection has gone (docs/design/sudo.md §5.3) ------------------------------

#define LEFT_WHY "sudo: ended: a root command may not ask, or have the screen, once its connection has gone"

// The full-screen program or check in the foreground ends, as at the session's end.
static void raw_end(shell_t *sh, const char *note) {
    end_job_quietly(sh);
    pipe_drop(sh);
    shell_ahead_drop(sh);                       // keys still waiting were for that program
    question_clear(&sh->ask);                   // nor what it asked on its way out
    shell_printf(sh, "%s\n", note);
    list_end(sh);
    prompt(sh);
}

// What a left line may not do, ended: at each pass, before any input is read.
static void left_end(shell_t *sh) {
    for (int i = 0; i < 4 && sh->ask.fn && left(sh->ask.elevated); i++)     // it may ask again
        shell_question_cancel(sh, part_question(&sh->ask)->fn, LEFT_WHY);
    if (sh->ask.fn && left(sh->ask.elevated)) {
        shell_cancel_question(sh);
        list_end(sh);
        if (!sh->job.fn)
            prompt(sh);
    }
    if (sh->job.fn && sh->job.key && left(sh->job.elevated))
        raw_end(sh, LEFT_WHY);
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        shell_bg_t *e = sh->jobs.tab[i];
        if (!e || e->state != SHELL_BG_STOPPED || !(e->ask.fn || e->job.key) ||
            !(left(e->ask.elevated) || left(e->job.elevated)))
            continue;
        bg_step(sh, e, true);
        e->state = SHELL_BG_DONE;
        e->told = false;
        e->failed = true;
        e->why = "its connection had gone";
    }
    if (sh->ask.fn == line_ignored && sh->io && sh->io->detached)   // "Enter goes on": nobody types
        shell_cancel_question(sh);
}

void shell_left(shell_t *sh) {
    shell_sudo_forget(sh);
    if (shell_user_is_root(shell_login_uid(sh)))    // root's own `sudo`: the key alone is root anyway
        return;
    if (sh->root_line)                              // the password was right, and it hasn't started
        list_end(sh);
    root_line_drop(sh);
    if (sudo_asking(sh)) {
        if (sh->ask.fn)
            shell_question_cancel(sh, sh->ask.fn, "sudo: cancelled: the connection has gone");
        else
            raw_end(sh, "sudo: cancelled: the connection has gone");
    }
    if (sh->job.elevated)
        sh->job.elevated = SHELL_ELEVATED_LEFT;
    if (sh->ask.elevated)
        sh->ask.elevated = SHELL_ELEVATED_LEFT;
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        shell_bg_t *e = sh->jobs.tab[i];
        if (e && e->job.elevated)
            e->job.elevated = SHELL_ELEVATED_LEFT;
        if (e && e->ask.elevated)
            e->ask.elevated = SHELL_ELEVATED_LEFT;
    }
    left_end(sh);
    if (sh->ask.fn == line_ignored)             // "Enter goes on": nobody was typing any more
        shell_cancel_question(sh);
}

bool shell_any_elevated(const shell_t *sh) {
    bool any = sh->root_line || sh->job.elevated || (sh->ask.fn && sh->ask.elevated);
    for (int i = 0; i < SHELL_BG_MAX && !any; i++) {
        const shell_bg_t *e = sh->jobs.tab[i];
        any = e && e->state != SHELL_BG_DONE && (e->job.elevated || (e->ask.fn && e->ask.elevated));
    }
    return any;
}

void shell_poll(shell_t *sh) {
    left_end(sh);
    if (sh->job.fn && ticks(&sh->job))  // the foreground's tee and `>` sync a stalled stream
        loop_due(shell_now_us() + TICK_WAIT_US);
    poll_fg(sh);
    plain_check(sh);
    bg_poll(sh);                        // one background step (jobs.md §3.2)
    bg_notice(sh);                      // at the prompt: a finished job's notice and output
}
