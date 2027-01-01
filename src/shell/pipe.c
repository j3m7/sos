// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Pipelines: the stage parser and the filters grep, head, tail, wc and tee (see pipe.h and
// docs/design/shell-pipes.md). shell_core.c supplies the sink and routes the producer's output
// here.

#include "shell/pipe.h"
#include "core/heaptag.h"
#include "shell/complete.h"
#include "shell/fileform.h"
#include "shell/options.h"
#include "shell/shell.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// --- the chain -------------------------------------------------------------------------------

void pipe_emit(pipe_stage_t *st, const char *buf, size_t len) {
    if (!len)
        return;
    if (st->next)
        st->next->f->write(st->next, buf, len);
    else
        st->pipe->out(st->pipe->sh, buf, len);
}

#if SOS_HAVE_FILES
static const pipe_filter_t tee_filter;
static void tee_cut(pipe_stage_t *st);
#define IS_TEE(s) ((s)->f == &tee_filter)
#define FILTER_NAMES "grep, head, tail, wc, tee, more"
#else // no card: no tee and no `> path` (refused in check_stages)
#define IS_TEE(s) false
#define tee_cut(st) ((void)(st))
#define FILTER_NAMES "grep, head, tail, wc, more"
#endif

void pipe_shut(pipe_stage_t *st) {
    pipe_stage_t *tee = NULL;               // the last tee before `st`
    for (pipe_stage_t *s = st->pipe->first; s && s != st; s = s->next)
        if (IS_TEE(s))
            tee = s;
    if (tee)
        tee_cut(tee);                       // the file gets the rest; nothing more reaches `st`
    else if (st->pipe->file_before)
        st->pipe->discard = true;           // the same, for a file earlier in the line
    else
        st->pipe->done = true;
}

bool pipe_drain(pipeline_t *p) {
    pipe_stage_t *tee = NULL;
    for (pipe_stage_t *s = p->first; s; s = s->next)
        if (IS_TEE(s))
            tee = s;
    if (tee) {
        tee_cut(tee);
        return true;
    }
    if (p->file_before) {
        p->discard = true;
        return true;
    }
    return false;
}

bool pipe_writes_file(const pipeline_t *p) {
    for (const pipe_stage_t *s = p->first; s; s = s->next)
        if (IS_TEE(s))
            return true;
    return false;
}

void pipe_lost(pipeline_t *p) {
    if (!p->stopped)
        return;
    p->broken = true;
    if (p->sink != PIPE_SINK_CAPTURE)
        p->sh->job.cut = true;
}

void pipe_write(pipeline_t *p, const char *buf, size_t len) {
    if (p->done && len)
        pipe_lost(p);
    if (p->done || p->discard || !len)
        return;
    if (p->first)
        p->first->f->write(p->first, buf, len);
    else
        p->out(p->sh, buf, len);
}

void pipe_form_write(pipeline_t *p, const char *buf, size_t len) {
    if (p->first && !p->done && !p->discard)
        pipe_emit(p->first, buf, len);
}

void pipe_file(pipeline_t *p, const char *name, bool many) {
    p->file_skip = false;
    if (!p->done && !p->discard && p->first && p->first->f->file)
        p->first->f->file(p->first, name, many);
}

void pipe_err_drop(pipeline_t *p) {
    pipe_stage_t *st = p->err_file;
    p->err_file = NULL;
    p->err = PIPE_ERR_TERMINAL;
    if (st)
        st->f->close(st);
}

static void close_all(pipeline_t *p) {
    pipe_stage_t *st = p->first;
    p->first = NULL;
    p->done = p->discard = false;
    while (st) {
        pipe_stage_t *next = st->next;
        st->f->close(st);
        st = next;
    }
    pipe_err_drop(p);
}

void pipe_move(pipeline_t *dst, const pipeline_t *src) {
    if (dst == src)
        return;
    *dst = *src;
    for (pipe_stage_t *st = dst->first; st; st = st->next)
        st->pipe = dst;
    if (dst->err_file)
        dst->err_file->pipe = dst;
}

void pipe_tick(pipeline_t *p) {
    for (pipe_stage_t *st = p->first; st && !p->done; st = st->next)
        if (st->f->tick)
            st->f->tick(st);
    if (p->err_file)
        p->err_file->f->tick(p->err_file);
}

bool pipe_ticks(const pipeline_t *p) {
    for (const pipe_stage_t *st = p->first; st; st = st->next)
        if (st->f->tick)
            return true;
    return p->err_file != NULL;
}

void pipe_end(pipeline_t *p) {
    // In order: what a stage flushes goes through the stages after it, which haven't ended yet.
    for (pipe_stage_t *st = p->first; st; st = st->next)
        st->f->end(st);
    if (p->err_file)
        p->err_file->f->end(p->err_file);
    close_all(p);
}

void pipe_close(pipeline_t *p) {
    close_all(p);
}

// A filter's state, zeroed; NULL after saying so when memory is short.
static void *stage_new(shell_t *sh, const pipe_filter_t *f, size_t size) {
    pipe_stage_t *st = heap_zalloc(HEAP_EDIT, size);
    if (!st) {
        shell_eprintf(sh, "%s: out of memory\n", f->name);
        return NULL;
    }
    st->f = f;
    return st;
}

static void stage_free(pipe_stage_t *st) {
    heap_release(HEAP_EDIT, st);
}

static void end_nothing(pipe_stage_t *st) {
    (void)st;
}

// What head and tail show: 10 lines without a word, `-n <n>` or `-<n>` lines, `-c <n>` bytes (0 to 999999), or
// one word alone (1 to 999999). False after saying why not.
static bool bare_count(const char *args, unsigned long *n);
static bool parse_part(shell_t *sh, int argc, char **argv, options_part_t *part) {
    const bool tail = argv[0][0] == 't';
    options_t o;
    *part = (options_part_t){.n = 10};
    options_begin(&o, argc, argv, HEAD_OPTIONS);
    for (int c; (c = options_next(&o)) != OPTIONS_END;)
        if (!options_part(&o, c, tail, part)) {
            shell_eprintf(sh, "%s: %s\n", argv[0], o.why);
            return false;
        }
    if (o.at == argc || (argc == 2 && bare_count(argv[1], &part->n)))
        return true;
    shell_eprintf(sh, "usage: <command> | %s [-n <lines> | -c <bytes>]\n", argv[0]);
    return false;
}

static bool bare_count(const char *args, unsigned long *n) {
    unsigned long v = 0;
    size_t i = 0;
    for (; args[i] >= '0' && args[i] <= '9'; i++) {
        if (i == 6)
            return false;
        v = v * 10 + (unsigned long)(args[i] - '0');
    }
    if (i == 0 || args[i] || v == 0)
        return false;
    *n = v;
    return true;
}

// --- grep [-vinq] <text> -----------------------------------------------------------------------

typedef struct {
    pipe_stage_t st;
    bool invert, nocase, number;
    bool quiet;                 // -q: shows nothing, and has enough with the first line
    bool found;                 // a line went through
    bool cont;                  // the piece being read continues a line cut at PIPE_LINE_MAX
    uint64_t line;              // the number of the line being read (for -n; 64 bits, #899)
    size_t plen, len;
    char pattern[PIPE_PATTERN_MAX];
    char buf[PIPE_LINE_MAX];
    // A file form's file, before each line, when it names several ("" otherwise). A copy: the
    // job that names the files can end, and free the names, before the line's end() flushes a
    // held last line (`grep -v x /a /b | head 1` cancels it with the line still going).
    char label[PIPE_LABEL_MAX];
} grep_t;
// The stage is the first member, and stages come from malloc (8-byte aligned), so the uint64_t
// count's alignment holds: the cast through void * says so to -Wcast-align.
static grep_t *grep_of(pipe_stage_t *st) { return (grep_t *)(void *)st; }

static const pipe_filter_t grep_filter;

static char fold(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c;
}

static bool contains(const grep_t *g) {
    for (size_t i = 0; i + g->plen <= g->len; i++) {
        size_t j = 0;
        if (g->nocase)
            while (j < g->plen && fold(g->buf[i + j]) == g->pattern[j])
                j++;
        else
            while (j < g->plen && g->buf[i + j] == g->pattern[j])
                j++;
        if (j == g->plen)
            return true;
    }
    return false;
}

// The line (or piece of one) in buf is complete: pass it on, with a newline, if it matches.
static void grep_line(grep_t *g) {
    if (!g->cont)
        g->line++;
    if (contains(g) != g->invert) {
        g->found = true;
        if (g->quiet) {
            pipe_shut(&g->st);
            g->len = 0;
            return;
        }
        if (g->label[0]) {
            pipe_emit(&g->st, g->label, strlen(g->label));
            pipe_emit(&g->st, ":", 1);
        }
        if (g->number) {
            char num[24];
            int n = snprintf(num, sizeof(num), "%llu:", (unsigned long long)g->line);
            pipe_emit(&g->st, num, (size_t)n);
        }
        pipe_emit(&g->st, g->buf, g->len);
        pipe_emit(&g->st, "\n", 1);
    }
    g->len = 0;
}

static void grep_write(pipe_stage_t *st, const char *buf, size_t len) {
    grep_t *g = grep_of(st);
    for (size_t i = 0; i < len && !(g->quiet && g->found); i++) {
        if (buf[i] == '\n') {
            if (!g->cont || g->len)         // not the empty rest of a line cut at a piece's end
                grep_line(g);
            g->cont = false;
            continue;
        }
        if (g->len == sizeof(g->buf)) {     // a long line: this piece is matched on its own
            grep_line(g);
            g->cont = true;
        }
        g->buf[g->len++] = buf[i];
    }
}

// The last line without a newline.
static void grep_flush(grep_t *g) {
    if (g->len)
        grep_line(g);
}

// Is this stage what the line ends with? Then its result is the line's. Not with another filter or `more`
// behind it, in the filters before a command, or under `watch`, whose line has no result.
static bool redirect(const pipe_stage_t *st);      // the shell's `> path`
static bool ends_the_line(const pipe_stage_t *st) {
    const pipeline_t *p = st->pipe;
    return p == &p->sh->job.pipe && p->sink == PIPE_SINK_TERMINAL &&
           (!st->next || redirect(st->next));
}

static void grep_end(pipe_stage_t *st) {
    grep_t *g = grep_of(st);
    grep_flush(g);
    if (!ends_the_line(st))
        return;
    shell_job_t *job = &st->pipe->sh->job;
    if (!g->found) {                        // no line: failed, as in sh
        job->failed = true;
        job->status = SHELL_FAILED;
    } else if (g->quiet && st->pipe->file_form) {   // GNU's: a match counts, whatever file wasn't there
        job->failed = st->pipe->failed = false;
        job->status = SHELL_OK;
    }
}

// A file form's files: each one's lines counted from 1, its last line ended with it, and
// `<file>:` before each line when there are several (GNU grep's prefix).
static void grep_file(pipe_stage_t *st, const char *name, bool many) {
    grep_t *g = grep_of(st);
    if (name) {
        snprintf(g->label, sizeof(g->label), "%s", many ? name : "");
        g->line = 0;
    } else {
        grep_flush(g);
        g->label[0] = '\0';
    }
    g->cont = false;
    g->len = 0;
}

static pipe_stage_t *grep_open(shell_t *sh, int argc, char **argv) {
    bool invert = false, nocase = false, number = false, quiet = false;
    options_t o;
    options_begin(&o, argc, argv, GREP_OPTIONS);
    for (int c; (c = options_next(&o)) != OPTIONS_END;) {
        if (c == OPTIONS_BAD) {
            shell_eprintf(sh, "grep: %s (a text that starts with '-' goes behind '--')\n", o.why);
            return NULL;
        }
        invert |= c == 'v';
        nocase |= c == 'i';
        number |= c == 'n';
        quiet |= c == 'q';
    }
    // One word, the text, as in sh: 'grep "no route"'.
    if (o.at != argc - 1 || !*argv[o.at]) {
        shell_eprintf(sh, "usage: <command> | grep [-vinq] <text>\n");
        return NULL;
    }
    const char *text = argv[o.at];
    size_t plen = strlen(text);
    if (plen > PIPE_PATTERN_MAX) {
        shell_eprintf(sh, "grep: the text is longer than %d bytes\n", PIPE_PATTERN_MAX);
        return NULL;
    }
    grep_t *g = stage_new(sh, &grep_filter, sizeof(grep_t));
    if (!g)
        return NULL;
    g->invert = invert;
    g->nocase = nocase;
    g->number = number;
    g->quiet = quiet;
    g->plen = plen;
    for (size_t j = 0; j < plen; j++)
        g->pattern[j] = nocase ? fold(text[j]) : text[j];
    return &g->st;
}

static const pipe_filter_t grep_filter = {"grep", grep_open, grep_write, grep_end, stage_free,
                                         NULL, grep_file};

// --- head [-n <n> | -c <n>] ------------------------------------------------------------------------------

typedef struct {
    pipe_stage_t st;
    unsigned long left;         // lines (or bytes) still to pass
    unsigned long n;            // ... per file (a file form's)
    bool bytes;
    bool files;                 // a file form's first stage: at n lines, on to the next file
    bool started;               // a file has been shown: a blank line before the next header
} head_t;

static const pipe_filter_t head_filter;

static void head_write(pipe_stage_t *st, const char *buf, size_t len) {
    head_t *h = (head_t *)st;
    if (!h->left && h->n)
        return;
    size_t n = 0;                           // (`head -n 0`: shut at the first write)
    if (h->bytes) {
        n = h->left < len ? (size_t)h->left : len;
        h->left -= n;
    }
    while (n < len && h->left)
        if (buf[n++] == '\n')
            h->left--;
    pipe_emit(st, buf, n);
    if (h->left)
        return;
    if (h->files)
        st->pipe->file_skip = true;         // the rest of this file isn't wanted, the next is
    else
        pipe_shut(st);
}

// A file form's files: each one's first n lines, after a `==> <file> <==` header when there
// are several (GNU head's).
static void head_file(pipe_stage_t *st, const char *name, bool many) {
    head_t *h = (head_t *)st;
    h->files = true;
    if (!name)
        return;
    h->left = h->n;
    if (many) {
        if (h->started)
            pipe_emit(st, "\n", 1);
        pipe_emit(st, "==> ", 4);
        pipe_emit(st, name, strlen(name));
        pipe_emit(st, " <==\n", 5);
    }
    h->started = true;
}

static pipe_stage_t *head_open(shell_t *sh, int argc, char **argv) {
    options_part_t part;
    if (!parse_part(sh, argc, argv, &part))
        return NULL;
    head_t *h = stage_new(sh, &head_filter, sizeof(head_t));
    if (h) {
        h->left = h->n = part.n;
        h->bytes = part.bytes;
    }
    return h ? &h->st : NULL;
}

static const pipe_filter_t head_filter = {"head", head_open, head_write, end_nothing, stage_free,
                                         NULL, head_file};

// --- tail [-n [+]<n> | -c [+]<n>] ------------------------------------------------------------------------------

typedef struct {
    pipe_stage_t st;
    unsigned long want;         // lines (or bytes) to keep; with `from`, still to skip
    bool bytes, from;
    unsigned long newlines;     // '\n's in the ring
    size_t start, len;          // the ring's bytes: ring[start], ... (wrapping), len of them
    char ring[TAIL_MAX];
} tail_t;

static const pipe_filter_t tail_filter;

// Drop the ring's first line, its newline included (all of it when there is no newline).
static void tail_drop_line(tail_t *t) {
    size_t n = 0;
    while (n < t->len && t->ring[(t->start + n) % TAIL_MAX] != '\n')
        n++;
    if (n < t->len) {
        n++;
        t->newlines--;
    }
    t->start = (t->start + n) % TAIL_MAX;
    t->len -= n;
}

static void tail_write(pipe_stage_t *st, const char *buf, size_t len) {
    tail_t *t = (tail_t *)st;
    if (t->from) {
        size_t skip = options_part_skip(buf, len, t->bytes, &t->want);
        pipe_emit(st, buf + skip, len - skip);
        return;
    }
    for (size_t i = 0; i < len; i++) {
        if (t->bytes) {                     // no line is counted
            if (!t->want)
                return;
            if (t->len == t->want) {
                t->start = (t->start + 1) % TAIL_MAX;
                t->len--;
            }
            t->ring[(t->start + t->len++) % TAIL_MAX] = buf[i];
            continue;
        }
        if (t->len == TAIL_MAX) {           // full: make room by whole lines
            if (t->newlines) {
                tail_drop_line(t);
            } else {                        // one line longer than the ring: keep its end
                t->start = (t->start + 1) % TAIL_MAX;
                t->len--;
            }
        }
        char c = buf[i];
        t->ring[(t->start + t->len) % TAIL_MAX] = c;
        t->len++;
        if (c == '\n')
            t->newlines++;
        // The lines held: each newline ends one, and a last line without one counts too.
        unsigned long lines = t->newlines + (c != '\n');
        for (; lines > t->want; lines--)
            tail_drop_line(t);
    }
}

static void tail_end(pipe_stage_t *st) {
    tail_t *t = (tail_t *)st;
    size_t first = TAIL_MAX - t->start < t->len ? TAIL_MAX - t->start : t->len;
    pipe_emit(st, t->ring + t->start, first);
    pipe_emit(st, t->ring, t->len - first);
    t->len = 0;
}

static pipe_stage_t *tail_open(shell_t *sh, int argc, char **argv) {
    options_part_t part;
    if (!parse_part(sh, argc, argv, &part))
        return NULL;
    if (part.bytes && !part.from && part.n > TAIL_MAX) {
        shell_eprintf(sh, "tail: -c %lu: %d at most after a '|' (a file has no such limit)\n", part.n, TAIL_MAX);
        return NULL;
    }
    tail_t *t = stage_new(sh, &tail_filter, sizeof(tail_t));
    if (t) {
        t->bytes = part.bytes;
        t->from = part.from;
        t->want = part.n - (part.from && part.n);   // from the n-th on: n - 1 skipped (+0 is +1)
    }
    return t ? &t->st : NULL;
}

static const pipe_filter_t tail_filter = {"tail", tail_open, tail_write, tail_end, stage_free,
                                         NULL, NULL};

// --- wc --------------------------------------------------------------------------------------

typedef struct {
    pipe_stage_t st;
    uint64_t lines, words, bytes;   // 64 bits: a 4 GiB stream would wrap 32 (#899)
    bool in_word;
    bool only, show[3];         // -l, -w, -c: which counts show; none given: all
    bool files;                 // a file form
    bool many;                  // ... of several files: a line each, then the total
    // ... the one being read: used only at its end mark, which comes while the job that named
    // it still holds the names (wc_end() never reads it).
    const char *name;
    uint64_t total[3];          // lines, words, bytes of the files counted so far
} wc_t;
// As grep_of(): malloc's block is 8-byte aligned for the uint64_t counts.
static wc_t *wc_of(pipe_stage_t *st) { return (wc_t *)(void *)st; }

static const pipe_filter_t wc_filter;

static void wc_write(pipe_stage_t *st, const char *buf, size_t len) {
    wc_t *w = wc_of(st);
    for (size_t i = 0; i < len; i++) {
        char c = buf[i];
        bool space = c == ' ' || (c >= '\t' && c <= '\r');     // as isspace() in the C locale
        if (c == '\n')
            w->lines++;
        if (!space && !w->in_word)
            w->words++;
        w->in_word = !space;
    }
    w->bytes += len;
}

// "<lines> <words> <bytes>", those asked for, then " <label>" when there is one, and a newline.
static void wc_line(pipe_stage_t *st, uint64_t lines, uint64_t words, uint64_t bytes,
                    const char *label) {
    const wc_t *w = wc_of(st);
    const uint64_t count[3] = {lines, words, bytes};
    char out[24];
    bool first = true;
    for (int i = 0; i < 3; i++) {
        if (w->only && !w->show[i])
            continue;
        int n = snprintf(out, sizeof(out), "%s%llu", first ? "" : " ", (unsigned long long)count[i]);
        pipe_emit(st, out, (size_t)n);
        first = false;
    }
    if (label) {
        pipe_emit(st, " ", 1);
        pipe_emit(st, label, strlen(label));
    }
    pipe_emit(st, "\n", 1);
}

static void wc_end(pipe_stage_t *st) {
    wc_t *w = wc_of(st);
    if (w->many)
        wc_line(st, w->total[0], w->total[1], w->total[2], "total");
    else if (!w->files)
        wc_line(st, w->lines, w->words, w->bytes, NULL);
}

// A file form's files: each one's counts on a line with its name, then the total of several (GNU
// wc's).
static void wc_file(pipe_stage_t *st, const char *name, bool many) {
    wc_t *w = wc_of(st);
    w->files = true;
    if (name) {
        w->many = many;
        w->name = name;
        w->lines = w->words = w->bytes = 0;
        w->in_word = false;
    } else {
        if (w->name) {
            wc_line(st, w->lines, w->words, w->bytes, w->name);
            w->total[0] += w->lines;
            w->total[1] += w->words;
            w->total[2] += w->bytes;
        }
        // The job's last mark, after its files, comes with no file open: with several named
        // and none readable, the total still shows (`0 0 0 total`, as GNU wc).
        w->many = w->many || many;
        w->name = NULL;
    }
}

static pipe_stage_t *wc_open(shell_t *sh, int argc, char **argv) {
    options_t o;
    bool show[3] = {false};
    options_begin(&o, argc, argv, WC_OPTIONS);
    for (int c; (c = options_next(&o)) != OPTIONS_END;) {
        if (c == OPTIONS_BAD) {
            shell_eprintf(sh, "wc: %s\n", o.why);
            return NULL;
        }
        show[c == 'l' ? 0 : c == 'w' ? 1 : 2] = true;
    }
    if (o.at < argc) {
        shell_eprintf(sh, "usage: <command> | wc [-lwc]\n");
        return NULL;
    }
    wc_t *w = stage_new(sh, &wc_filter, sizeof(wc_t));
    if (!w)
        return NULL;
    memcpy(w->show, show, sizeof(show));
    w->only = show[0] || show[1] || show[2];
    return &w->st;
}

static const pipe_filter_t wc_filter = {"wc", wc_open, wc_write, wc_end, stage_free, NULL,
                                       wc_file};

#if SOS_HAVE_FILES
// --- tee [-a] <path> ------------------------------------------------------------------------

// The card side, unless files.c (or a test) supplies it: no card, nothing opens.
__attribute__((weak)) bool pipe_file_check(shell_t *sh, const char *name, char *path, size_t size,
                                           uint32_t *card) {
    (void)path;
    (void)size;
    (void)card;
    shell_eprintf(sh, "tee: %s: no SD card\n", name);
    return false;
}

__attribute__((weak)) pipe_file_t *pipe_file_open(shell_t *sh, const char *path, bool append,
                                                  uint32_t card, const char **why) {
    (void)sh;
    (void)path;
    (void)append;
    (void)card;
    *why = "no SD card";
    return NULL;
}

__attribute__((weak)) const char *pipe_file_write(pipe_file_t *f, const char *buf, size_t len) {
    (void)f;
    (void)buf;
    (void)len;
    return "no SD card";
}

__attribute__((weak)) const char *pipe_file_tick(pipe_file_t *f) {
    (void)f;
    return NULL;
}

__attribute__((weak)) const char *pipe_file_close(pipe_file_t *f) {
    (void)f;
    return NULL;
}

typedef struct {
    pipe_stage_t st;
    pipe_file_t *file;          // the file, from the first output on; NULL before, and once closed
    bool append;
    bool quiet;                 // passes nothing on: the shell's `> path` (the line's last stage)
    bool messages;              // of `2> path`: each is whole, whenever the line is stopped
    bool done;                  // closed (the output ended, or a write failed): don't open again
    bool cut;                   // a later stage wants no more (head): pass nothing on, keep writing
    bool ended;                 // end() ran: the stream reached its end
    bool said;                  // an error was said: no note of an incomplete file on top
    size_t written;             // bytes written to the file (saturates; 8-byte types would raise
                                // the struct's alignment above pipe_stage_t's)
    char path[SHELL_PATH_MAX + 1];  // as typed, for the messages
    char abs[PIPE_FILE_PATH];   // resolved and checked when the line was parsed
    uint32_t card;              // the card mounted then: the file opens only on it (#446)
} tee_t;

static void tee_tick(pipe_stage_t *st);

static bool quiet_tee(const pipe_stage_t *st) {
    return IS_TEE(st) && ((const tee_t *)st)->quiet;
}

// What the shell says of a file goes past the line's own `2>`, which may be that file.
static bool said_aside(shell_t *sh, bool aside) {
    const bool was = sh->job.pipe.err_aside;
    sh->job.pipe.err_aside = aside;
    return was;
}

// Say why as a message (shell_eprintf(): the terminal, or the pager's text under `| more`): not
// down the line, where a later filter could drop it or a command take it for data, and not into
// the file, which is closed by now. The line has failed: its file isn't what it was to be. The line
// stops there, so what a later command or file gets is cut as well, if there was more (pipe_lost()).
static void tee_say(tee_t *t, const char *what) {
    t->said = true;
    pipeline_t *p = t->st.pipe;
    const bool err = p->err_file == &t->st;
    p->failed = true;
    if (err)
        p->err = PIPE_ERR_TERMINAL;         // the command goes on, and its output is whole
    else
        p->stopped = true;
    if (p->sink != PIPE_SINK_CAPTURE) {     // a capture's result is its pipeline's (`watch`)
        p->sh->job.failed = true;
        p->sh->job.status = SHELL_FAILED;
    }
    const bool aside = said_aside(p->sh, true);
    shell_eprintf(p->sh, "tee: %s: %s\n", t->path, what);
    said_aside(p->sh, aside);
}

// The line was stopped (an error, Ctrl-C, the session's end) after the file got some of the
// stream: say so, since a cut file can look finished (binary-pipes.md §6).
static void tee_incomplete(tee_t *t) {
    pipeline_t *p = t->st.pipe;
    if (!t->written || t->said || t->messages)
        return;
    const bool aside = said_aside(p->sh, true);
    shell_eprintf(p->sh, "%s: incomplete, %zu bytes written (the line was stopped)\n", t->path, t->written);
    said_aside(p->sh, aside);
}

// Close the file (once); a failure to write it out is reported unless one was already.
static void tee_finish(tee_t *t, bool report) {
    t->done = true;
    if (!t->file)
        return;
    const char *err = pipe_file_close(t->file);
    t->file = NULL;
    if (err && report)
        tee_say(t, err);
}

// tee's file is opened on the first output (or at the end, for an empty output), the shell's `> path`
// by then (pipe_redirect_open()): a line that doesn't parse leaves it as it was.
static const char *tee_put(tee_t *t, const char *buf, size_t len) {
    if (t->done)
        return NULL;
    if (!t->file) {
        const char *why;
        t->file = pipe_file_open(t->st.pipe->sh, t->abs, t->append, t->card, &why);
        if (!t->file)
            return why;
    }
    if (!len)
        return NULL;
    const char *err = pipe_file_write(t->file, buf, len);
    if (!err)
        t->written = t->written + len < t->written ? SIZE_MAX : t->written + len;
    return err;
}

static void tee_write(pipe_stage_t *st, const char *buf, size_t len) {
    tee_t *t = (tee_t *)st;
    const char *err = tee_put(t, buf, len);
    if (!t->quiet && !t->cut)
        pipe_emit(st, buf, len);            // what the sink was owed from this write
    if (err) {                              // once: the file is closed, the line ends
        tee_finish(t, false);
        tee_say(t, err);
        st->pipe->done = true;
    }
}

static void tee_end(pipe_stage_t *st) {
    tee_t *t = (tee_t *)st;
    const char *err = NULL;
    if (!t->done && !t->file)               // no output at all: the file still gets made, empty
        err = tee_put(t, "", 0);
    t->ended = true;
    tee_finish(t, true);
    if (err)
        tee_say(t, err);
    else if (st->pipe->broken)              // the output of a command of the line was cut
        tee_incomplete(t);
}

// A stalled stream: what was written is synced within a second, as a flowing one is. A failure
// ends the line as a failed write does.
static void tee_tick(pipe_stage_t *st) {
    tee_t *t = (tee_t *)st;
    if (!t->file)
        return;
    const char *err = pipe_file_tick(t->file);
    if (err) {
        tee_finish(t, false);
        tee_say(t, err);
        if (!t->messages)
            st->pipe->done = true;
    }
}

static void tee_close(pipe_stage_t *st) {
    tee_t *t = (tee_t *)st;
    tee_finish(t, false);                   // cancelled: a partial file stays, as in Unix, and
    if (!t->ended)                          // is said to be one
        tee_incomplete(t);
    stage_free(st);
}

static bool open_now(pipeline_t *p, pipe_stage_t *s) {
    tee_t *t = (tee_t *)s;
    if (!quiet_tee(s) || t->file || t->done)
        return true;
    const char *err = tee_put(t, "", 0);
    if (!err)
        return true;
    tee_finish(t, false);
    tee_say(t, err);
    p->done = true;
    return false;
}

bool pipe_redirect_open(pipeline_t *p) {
    for (pipe_stage_t *s = p->first; s; s = s->next)
        if (!open_now(p, s))
            return false;
    return !p->err_file || open_now(p, p->err_file);
}

void pipe_err_write(pipeline_t *p, const char *buf, size_t len) {
    if (p->err != PIPE_ERR_FILE || !p->err_file)
        return;
    tee_t *t = (tee_t *)p->err_file;
    const char *err = tee_put(t, buf, len);
    if (!err)
        return;
    tee_finish(t, false);
    tee_say(t, err);
    shell_ewrite(p->sh, buf, len);          // `err` is the terminal now
}

void pipe_redirect_never(pipeline_t *p) {
    for (pipe_stage_t *s = p->first; s; s = s->next)
        if (quiet_tee(s) && !((tee_t *)s)->file)
            ((tee_t *)s)->done = true;
}

static void tee_cut(pipe_stage_t *st) {
    ((tee_t *)st)->cut = true;
}

// A tee stage for `path`, checked now (a refusal is said before the command runs); NULL after
// printing why.
static pipe_stage_t *tee_new(shell_t *sh, const char *path, bool append, bool quiet) {
    size_t len = strlen(path);
    if (len > SHELL_PATH_MAX) {             // `tee` and `> path` alike: what t->path holds
        shell_eprintf(sh, "path too long\n");
        return NULL;
    }
    tee_t *t = stage_new(sh, &tee_filter, sizeof(tee_t));
    if (!t)
        return NULL;
    if (!pipe_file_check(sh, path, t->abs, sizeof(t->abs), &t->card)) {     // why was printed
        stage_free(&t->st);
        return NULL;
    }
    t->append = append;
    t->quiet = quiet;
    memcpy(t->path, path, len + 1);         // fits: checked above
    return &t->st;
}

static pipe_stage_t *tee_open(shell_t *sh, int argc, char **argv) {
    bool append = argc > 1 && !strcmp(argv[1], "-a");
    int i = append ? 2 : 1;
    if (argc != i + 1 || !*argv[i] || strlen(argv[i]) > SHELL_PATH_MAX) {
        shell_eprintf(sh, "usage: <command> | tee [-a] <path>\n");
        return NULL;
    }
    return tee_new(sh, argv[i], append, false);
}

static const pipe_filter_t tee_filter = {"tee", tee_open, tee_write, tee_end, tee_close,
                                        tee_tick, NULL};
#else
static bool quiet_tee(const pipe_stage_t *st) {
    (void)st;
    return false;
}

bool pipe_redirect_open(pipeline_t *p) {
    (void)p;
    return true;
}
void pipe_redirect_never(pipeline_t *p) {
    (void)p;
}
void pipe_err_write(pipeline_t *p, const char *buf, size_t len) {
    (void)p, (void)buf, (void)len;          // /dev/null
}
#endif // SOS_HAVE_FILES

// `> /dev/null`, the last stage.
static void null_write(pipe_stage_t *st, const char *buf, size_t len) { (void)st, (void)buf, (void)len; }
static void null_end(pipe_stage_t *st) { (void)st; }
static const pipe_filter_t null_filter = {">", NULL, null_write, null_end, stage_free, NULL, NULL};

static bool is_null(const char *path) { return !strcmp(path, "/dev/null"); }

static bool redirect(const pipe_stage_t *st) { return quiet_tee(st) || st->f == &null_filter; }

bool pipe_filters(const pipeline_t *p) {
    if (p->sink == PIPE_SINK_PAGER)
        return true;
    const pipe_stage_t *s = p->first;
    for (s = s && p->file_form ? s->next : s; s; s = s->next)
        if (!redirect(s))
            return true;
    return false;
}

// --- parsing ---------------------------------------------------------------------------------

static const pipe_filter_t *const filters[] = {&grep_filter, &head_filter, &tail_filter,
                                               &wc_filter,
#if SOS_HAVE_FILES
                                               &tee_filter,
#endif
                                               NULL};

// The sink `more` is a stage name too, though not a filter.
static const char *const sink_more = "more";

static const pipe_filter_t *find_filter(const char *name) {
    for (const pipe_filter_t *const *f = filters; *f; f++)
        if (!strcmp(name, (*f)->name))
            return *f;
    return NULL;
}

// The plain words from w->v[i] on, up to the next operator or the end.
static int count_plain(const words_t *w, int i) {
    int n = 0;
    while (i + n < w->n && w->v[i + n])
        n++;
    return n;
}

static const char *redirect_name(const words_t *w, int i) {
    static const char *const names[] = {
        [WORD_REDIRECT] = ">", [WORD_APPEND] = ">>", [WORD_ERR] = "2>", [WORD_ERR_APPEND] = "2>>",
        [WORD_ERR_OUT] = "2>&1"};
    return names[w->kind[i]];
}

static bool is_err(const words_t *w, int i) { return w->kind[i] >= WORD_ERR && w->kind[i] <= WORD_ERR_OUT; }

// What follows the command, against the grammar (docs/design/shell-quoting.md §3), before any
// stage opens: false after saying why.
static bool check_stages(shell_t *sh, const words_t *w, int i) {
    const char *out = NULL;                     // the `>` or `more` that has come
    bool err = false;                           // one for messages has, since the last '|'
    while (i < w->n) {
        if (w->kind[i] == WORD_PIPE) {
            if (out) {
                shell_eprintf(sh, "%s: only at the end of the line\n", out);
                return false;
            }
            err = false;
            const char *name = w->v[i + 1];     // w->v[w->n] is NULL
            if (!name) {
                shell_eprintf(sh, "|: a filter must follow (" FILTER_NAMES ")\n");
                return false;
            }
            bool more = !strcmp(name, sink_more);
            if (!more && !find_filter(name)) {
                const char *left_out = byname_left_out(name), *package = byname_package(name);
                if (package)
                    shell_eprintf(sh, BYNAME_NOW_PROGRAM "\n", name, package);
                else if (left_out)
                    shell_eprintf(sh, "%s: unknown command (%s)\n", name, left_out);
                else
                    shell_eprintf(sh, "%s: not a filter (" FILTER_NAMES ")\n", name);
                return false;
            }
            i += 1 + count_plain(w, i + 1);
            if (more)
                out = sink_more;
            continue;
        }
        const char *op = redirect_name(w, i);   // a path after it, or (2>&1) nothing
        const int paths = count_plain(w, i + 1);
        const char *why = NULL;
        if (is_err(w, i) && err)
            why = "one for the messages of a command at most";
        else if (!is_err(w, i) && out == sink_more) {
            op = sink_more;
            why = "only at the end of the line";
        } else if (!is_err(w, i) && out)
            why = "one in a line at most";
        else if (w->kind[i] == WORD_ERR_OUT)
            why = paths ? "the command's words go before it" : NULL;
        else if (paths > 1)
            why = "one path (quote a name that has spaces)";
        if (!why && w->kind[i] != WORD_ERR_OUT) {
            if (!paths) {
                shell_eprintf(sh, "usage: <command> %s <path>\n", op);
                return false;
            }
#if !SOS_HAVE_FILES
            why = is_null(w->v[i + 1]) ? NULL : "no card on this board";
#endif
        }
        if (why) {
            shell_eprintf(sh, "%s: %s\n", op, why);
            return false;
        }
        if (is_err(w, i))
            err = true;
        else
            out = op;
        i += 1 + paths;
    }
    return true;
}

// What comes at a `>`, `>>`, `2>` or `2>>`: a stage for the path after it, NULL after printing why.
static pipe_stage_t *redirect_new(shell_t *sh, const words_t *w, int i) {
    if (is_null(w->v[i + 1]))
        return stage_new(sh, &null_filter, sizeof(pipe_stage_t));
#if SOS_HAVE_FILES
    pipe_stage_t *st = tee_new(sh, w->v[i + 1], w->kind[i] == WORD_APPEND || w->kind[i] == WORD_ERR_APPEND, true);
    if (st)
        ((tee_t *)st)->messages = is_err(w, i);
    return st;
#else
    return NULL;                            // check_stages() refused it
#endif
}

// `2>`, `2>>` or `2>&1` at w->v[i], the line's command's: *err is what it says. False after printing why.
static bool err_open(shell_t *sh, pipeline_t *p, const words_t *w, int i, pipe_err_t *err) {
    if (w->kind[i] == WORD_ERR_OUT) {
        // In front of a `>`, which ends the line: the output as it was before that.
        const bool before = !p->to_file && i + 1 < w->n &&
                            (w->kind[i + 1] == WORD_REDIRECT || w->kind[i + 1] == WORD_APPEND);
        *err = before ? PIPE_ERR_UNDER : PIPE_ERR_OUT;
        return true;
    }
    if (is_null(w->v[i + 1])) {
        *err = PIPE_ERR_NULL;
        return true;
    }
    p->err_file = redirect_new(sh, w, i);
    if (!p->err_file)
        return false;
    p->err_file->pipe = p;
    *err = PIPE_ERR_FILE;
    return true;
}

#if SOS_HAVE_FILES
// `> f 2> f`: two files over each other.
static bool same_file(const pipeline_t *p, const pipe_stage_t *first) {
    for (; first && p->err_file; first = first->next)
        if (IS_TEE(first) && !strcmp(((const tee_t *)first)->abs, ((const tee_t *)p->err_file)->abs))
            return true;
    return false;
}
#else
static bool same_file(const pipeline_t *p, const pipe_stage_t *first) {
    (void)p, (void)first;
    return false;
}
#endif

bool pipe_open(shell_t *sh, pipeline_t *p, words_t *w, int start) {
    p->first = NULL;
    p->err = PIPE_ERR_TERMINAL;
    p->err_file = NULL;
    p->err_aside = p->output = false;
    p->done = p->discard = p->file_before = p->drain = false;
    p->failed = p->broken = p->stopped = false;     // a failure of an earlier line without stages must not linger
    p->sink = PIPE_SINK_TERMINAL;
    p->to_file = false;
    p->sh = sh;
    if (!check_stages(sh, w, start))
        return false;
    // The chain is built apart and attached at the end: until then nothing is piped, so a later
    // stage's usage message goes to the terminal and not through the stages before it.
    pipe_stage_t *first = NULL;
    pipe_stage_t **link = &first;
    int count = 0;
    // `grep x <file>` is the one command cat-files and its filter (fileform.h): what is said after both is the
    // command's. `filter`: the filter that a `2>` here would be for.
    const char *filter = NULL;
    pipe_err_t err = PIPE_ERR_TERMINAL;     // set at the end, as the chain is: what is said here is the shell's
    bool form = p->file_form = !strcmp(w->v[0] ? w->v[0] : "", FILEFORM_CAT) && count_plain(w, 0) == start;
    for (int i = start; i < w->n;) {
        pipe_stage_t *st;
        if (is_err(w, i)) {
            const bool file = w->kind[i] != WORD_ERR_OUT && !is_null(w->v[i + 1]);
            if (filter && file) {
                shell_eprintf(sh, "%s: %s has no messages to keep; put it behind the command that has\n",
                              redirect_name(w, i), filter);
                goto fail;
            }
            if (!filter && !err_open(sh, p, w, i, &err))
                goto fail;
            i += w->kind[i] == WORD_ERR_OUT ? 1 : 2;
            continue;
        }
        if (w->kind[i] != WORD_PIPE) {      // `> path`: a quiet tee, the last stage
            st = redirect_new(sh, w, i);
            if (!st)
                goto fail;
            st->pipe = p;
            *link = st;
            p->to_file = true;
            i += 2;
            continue;
        }
        char **argv = &w->v[i + 1];         // argv[argc] is NULL: an operator, or the end
        int argc = count_plain(w, i + 1);
        i += 1 + argc;
        if (!strcmp(argv[0], sink_more)) {
            if (argc > 1) {
                shell_eprintf(sh, "usage: <command> | more\n");
                goto fail;
            }
            p->sink = PIPE_SINK_PAGER;
            filter = sink_more;
            continue;
        }
        if (++count > PIPE_STAGES_MAX) {
            shell_eprintf(sh, "%s: %d filters in a line at most\n", argv[0], PIPE_STAGES_MAX);
            goto fail;
        }
        const pipe_filter_t *flt = find_filter(argv[0]);
        if (!flt)                           // can't happen: check_stages() found it
            goto fail;
        st = flt->open(sh, argc, argv);
        if (!st)                            // why was printed
            goto fail;
        st->pipe = p;
        *link = st;
        link = &st->next;
        filter = form ? NULL : argv[0];
        form = false;
    }
    if (same_file(p, first)) {
        shell_eprintf(sh, "2>: the same file as the output's: use 2>&1 for both\n");
        goto fail;
    }
    p->first = first;
    p->err = err;
    return true;
fail:
    p->first = first;
    pipe_close(p);
    p->sink = PIPE_SINK_TERMINAL;
    p->to_file = false;
    return false;
}

// --- commands that read a pipe ---------------------------------------------------------------

// A command's entry, or NULL (the tables are shell.c's, or a test's). All the tables, whatever
// the console's lock: a line that got this far may run (the gate in run_line() decided), and a
// script or job going on behind the lock runs its lines as anywhere. shell_command_tables() is
// what Tab offers, which is nothing on a locked console.
static const shell_cmd_t *find_command(const char *name) {
    const shell_cmd_t *const *tables = shell_all_tables();
    for (; tables && *tables; tables++)
        for (const shell_cmd_t *c = *tables; c->name; c++)
            if (!strcmp(c->name, name))
                return c;
    return NULL;
}

bool pipe_is_stage(const char *name) {
    return find_filter(name) || !strcmp(name, sink_more);
}

// The stage at w->v[at] is no filter and no built-in: is it a script by that name (byname.h)? 1 for
// an app (Lua's, a native program), which reads the pipe as `lua` and `native` do; 0 when there is none (check_stages() says it
// isn't a filter); -1, after saying why, for a shell script, which doesn't read one (as `sh`
// doesn't), and for any other refusal of the lookup. Its own frame, for the path and the refusal's
// words: pipe_find_commands() is on the stack of every line with a `|`.
static __attribute__((noinline)) int stage_script(shell_t *sh, const words_t *w, int at) {
    const char *name = w->v[at];
    int nwords = 0;
    while (at + 1 + nwords < w->n && w->v[at + 1 + nwords])
        nwords++;
    char path[BYNAME_PATH_MAX], msg[BYNAME_MSG_MAX];
    switch (shell_byname(sh, name, nwords, path, sizeof(path), NULL, msg, sizeof(msg))) {
    case BYNAME_LUA:
    case BYNAME_NATIVE:
        return 1;
    case BYNAME_SH:
        shell_eprintf(sh, "%s: doesn't read a pipe\n", name);
        return -1;
    case BYNAME_REFUSED:
        shell_eprintf(sh, "%s\n", msg);
        return -1;
    default:
        return 0;
    }
}

int pipe_find_commands(shell_t *sh, const words_t *w, int start, int *at) {
    int n = 0;
    for (int i = start; i < w->n; i++) {
        if (w->kind[i] != WORD_PIPE || !w->v[i + 1])
            continue;
        const char *name = w->v[i + 1];
        if (find_filter(name) || !strcmp(name, sink_more))
            continue;
        const shell_cmd_t *c = find_command(name);
        if (!c) {
            int s = stage_script(sh, w, i + 1);
            if (s < 0)
                return -1;
            if (!s)
                continue;                   // check_stages() says it isn't a filter
        } else if (!(c->flags & SHELL_STDIN)) {
            shell_eprintf(sh, "%s: doesn't read a pipe\n", name);
            return -1;
        }
        if (n == PIPE_CMDS_MAX - 1) {
            shell_eprintf(sh, "%s: %d commands in a line at most\n", name, PIPE_CMDS_MAX);
            return -1;
        }
        at[n++] = i;
    }
    return n;
}

bool pipe_ring_init(pipe_ring_t *r) {
    *r = (pipe_ring_t){0};
    // Bulk (docs/design/psram.md §5): bytes go in and out by memcpy (pipe_ring_put(), and
    // pipe_ring_get() into the reader's own buffer), so no pointer into it reaches a file's read
    // or write (§3.2); it is used only on core 0's main loop (the chain's steps). In the pool it
    // grows there (pipe_ring_put()), or doesn't; a fallback keeps HEAP_RESERVE (#541), as before.
    r->buf = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_BULK, PIPE_RING);
    if (!r->buf)
        return false;
    r->cap = PIPE_RING;
    return true;
}

void pipe_ring_free(pipe_ring_t *r) {
    heap_release(HEAP_EDIT, r->buf);
    *r = (pipe_ring_t){0};
}

size_t pipe_ring_room(const pipe_ring_t *r) {
    if (r->discard || r->end)
        return PIPE_RING;                   // written to nowhere: don't hold the writer back
    return r->len < PIPE_RING ? PIPE_RING - r->len : 0;
}

bool pipe_ring_put(pipe_ring_t *r, const char *buf, size_t len) {
    if (r->discard || r->end || !len)
        return true;
    if (r->over)
        return false;
    if (!r->cap) {                          // no ring (its init was refused): nothing grows from 0
        r->over = true;
        return false;
    }
    if (r->off + r->len + len > r->cap && r->off) {     // move what waits to the front
        memmove(r->buf, r->buf + r->off, r->len);
        r->off = 0;
    }
    if (r->len + len > r->cap) {
        size_t cap = r->cap;
        while (cap < r->len + len && cap < SHELL_PIPE_MAX)
            cap *= 2;
        // In the pool it grows within the pool, never into SRAM (psram.md §4.2); in SRAM it
        // keeps HEAP_RESERVE (#541). Refused either way, the writer fails the same.
        char *b = cap >= r->len + len ? heap_realloc_or_reclaim(HEAP_EDIT, r->buf, cap) : NULL;
        if (!b) {
            r->over = true;                 // past SHELL_PIPE_MAX, or memory ran out
            return false;
        }
        r->buf = b;
        r->cap = cap;
    }
    memcpy(r->buf + r->off + r->len, buf, len);
    r->len += len;
    return true;
}

int pipe_ring_get(pipe_ring_t *r, char *buf, size_t len) {
    if (!r->len)
        return !r->end ? 0 : r->failed ? PIPE_IN_FAILED : PIPE_IN_END;
    size_t n = len < r->len ? len : r->len;
    if (n > INT32_MAX)
        n = INT32_MAX;
    memcpy(buf, r->buf + r->off, n);
    r->off += n;
    r->len -= n;
    if (!r->len)
        r->off = 0;
    return (int)n;
}

// --- Tab -------------------------------------------------------------------------------------

static const shell_word_t grep_options[5];
static const shell_word_t grep_options[5] = {
    {"-i", grep_options, 0}, {"-n", grep_options, 0}, {"-q", grep_options, 0},
    {"-v", grep_options, 0}, {0}};
#if SOS_HAVE_FILES
static const shell_word_t tee_options[2] = {{"-a", NULL, SHELL_PATH}, {0}};
#endif
const shell_cmd_t pipe_stage_table[] = {
    {"grep", NULL, NULL, grep_options, 0},
    {"head", NULL, NULL, NULL, 0},
#if !SOS_HAVE_PROGRAMS_ONLY
    {"less", NULL, NULL, NULL, 0},          // `| less` is `| more` (#989): for Tab
#endif
    {"more", NULL, NULL, NULL, 0},
    {"tail", NULL, NULL, NULL, 0},
#if SOS_HAVE_FILES
    {"tee", NULL, NULL, tee_options, SHELL_PATH},
#endif
    {"wc", NULL, NULL, NULL, 0},
    {0}};
