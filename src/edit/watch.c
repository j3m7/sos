// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `watch [-n <seconds>] <line>` (#718, docs/design/jobs.md §5): a view of the full-screen host
// (fshost.c), like the pager, that runs <line> every interval with its output captured
// (shell_capture_start()), and shows the last run's output under a header. The line's command,
// if it becomes a job, is stepped once a pass from here (shell_capture_feed()), as the pager
// steps its producer. The frame is watch_frame.c.

#include "edit/watch.h"

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"

#include "core/decimal.h"
#include "core/heaptag.h"
#include "edit/fshost.h"
#include "edit/watch_frame.h"
#include "shell/pipe.h"
#include "shell/words.h"

#define WATCH_CAPTURE_MAX (16 * 1024)   // a screen's worth at most: rows x (cols + 1)

typedef struct {
    watch_frame_t f;
    screen_t scr;
    char line[SHELL_LINE_MAX + 1];      // as it will be run (and shown)
    char run[SHELL_LINE_MAX + 1];       // a copy, split in place by each run
    char *text;                         // the last run's output (ours, HEAP_EDIT)
    bool running;                       // a run's command is a job, stepped here
    bool now;
    uint64_t started;                   // when the run under way began
    uint64_t next;                      // when the next one starts
    const char *why;                    // a run refused: said once the screen is given back
} watch_t;

static void begin(void *ctx) {
    (void)ctx;
}

static size_t render(void *ctx, int r, char *out) {
    watch_t *w = ctx;
    return watch_frame_row(&w->f, r, w->scr.cols, out);
}

static void cursor(void *ctx, int *row, int *col, bool *shown) {
    (void)ctx;
    *row = 1;
    *col = 1;
    *shown = false;
}

static void watch_key(fshost_t *h, void *self, int key) {
    watch_t *w = self;
    switch (key) {
    case 'q':
    case 0x03:                          // Ctrl-C
        fshost_close(h, 0);
        break;
    case ' ':
        w->now = true;
        break;
    case 0x0c:                          // Ctrl-L
        screen_invalidate(&w->scr);
        fshost_ask_size(h);
        break;
    default: {
        unsigned iv = watch_interval_key(w->f.interval, key);
        if (iv != w->f.interval) {
            w->f.interval = iv;
            w->next = w->started + (uint64_t)iv * 100000;
            screen_changed(&w->scr);
        }
        break;
    }
    }
}

// The run's output is in: it's the frame now.
static void take(watch_t *w, char *text, size_t len, bool failed) {
    heap_release(HEAP_EDIT, w->text);
    w->text = text;
    w->f.text = text;
    w->f.len = len;
    w->f.failed = failed;
    w->f.slow = 0;
    w->f.note = NULL;
    watch_frame_index(&w->f);
    w->running = false;
    screen_changed(&w->scr);
}

// A step of the run under way. False when watch must end (w->why says why).
static bool feed(shell_t *sh, watch_t *w) {
    char *text;
    size_t len;
    bool failed;
    const char *why;
    switch (shell_capture_feed(sh, false, &text, &len, &failed, &why)) {
    case SHELL_CAPTURE_MORE:
        return true;
    case SHELL_CAPTURE_DONE:
        take(w, text, len, failed);
        return true;
    case SHELL_CAPTURE_GONE:
        break;
    }
    w->running = false;
    w->why = why ? why : "it stopped";
    return false;
}

// Start a run. False when watch must end.
static bool start(shell_t *sh, watch_t *w, uint64_t now) {
    size_t cap = (size_t)w->scr.rows * (size_t)(w->scr.cols + 1);
    if (cap > WATCH_CAPTURE_MAX)
        cap = WATCH_CAPTURE_MAX;
    memcpy(w->run, w->line, sizeof(w->run));
    w->started = now;
    w->next = now + (uint64_t)w->f.interval * 100000;
    const char *why = shell_capture_start(sh, w->run, sizeof(w->run), cap);
    if (why && !strcmp(why, "not enough free memory for its output")) {
        w->f.note = "not enough memory";    // the last frame stays; tried again next time
        screen_changed(&w->scr);
        return true;
    }
    if (why) {
        w->why = why;
        return false;
    }
    w->running = true;
    return feed(sh, w);                     // done at once, unless the command is a job
}

// Once a pass: the run under way, the next run when it's time, the header. Between runs, nothing
// to do before the next run or the header's next second (or a key).
static uint64_t watch_step(fshost_t *h, void *self) {
    watch_t *w = self;
    shell_t *sh = fshost_shell(h);
    uint64_t now = time_us_64();
    bool go_on = true;
    if (w->running)
        go_on = feed(sh, w);
    if (go_on && !w->running && (w->now || now >= w->next)) {
        w->now = false;
        go_on = start(sh, w, now);
    }
    if (!go_on) {
        fshost_close(h, 0);             // w->why says why, once the screen is given back
        return FSHOST_NOW;
    }
    // The header: the uptime each second, and how late a slow run is.
    uint32_t up = (uint32_t)(now / 1000000);
    unsigned slow = w->running && now > w->next ? (unsigned)((now - w->started) / 100000) : 0;
    if (up != w->f.up || slow / 10 != w->f.slow / 10) {
        w->f.up = up;
        w->f.slow = slow;
        screen_changed(&w->scr);
    }
    if (w->running || w->now)
        return FSHOST_NOW;
    uint64_t tick = ((uint64_t)up + 1) * 1000000;
    return w->next < tick ? w->next : tick;
}

// Closing: the run under way is ended, its output dropped; a refused run is said once the screen
// is the shell's again.
static void watch_stop(fshost_t *h, void *self, bool cancel) {
    watch_t *w = self;
    if (w->running) {
        char *text;
        size_t len;
        bool failed;
        const char *why;
        shell_capture_feed(fshost_shell(h), true, &text, &len, &failed, &why);
        w->running = false;
    }
    if (w->why && !cancel)
        fshost_say(h, true, "watch: %s: %s", w->line, w->why);
}

static void watch_resize(void *self, int rows, int cols) {
    screen_resize(&((watch_t *)self)->scr, rows, cols);
}

static void watch_free(void *self) {
    watch_t *w = self;
    heap_release(HEAP_EDIT, w->text);
    heap_release(HEAP_EDIT, w);
}

// No held log count: watch's header has no room for it.
static const fsview_ops_t watch_ops = {
    .ctrl_c_first = true,
    .key = watch_key,
    .step = watch_step,
    .resize = watch_resize,
    .stop = watch_stop,
    .free = watch_free,
};

// The line to watch from the words after the options: one word is the line itself (quoted, it
// may hold '|' and '>': watch 'dmesg | tail 5'); several are joined, each quoted again where it
// was typed quoted, so the inner line splits into the same words and a bare `*.log` is a
// pattern again, expanded at each run (shell_args_line(), #970).
static bool join_line(shell_t *sh, int argc, char **argv, char *out, size_t size) {
    if (argc == 1)
        return snprintf(out, size, "%s", argv[0]) < (int)size;
    return shell_args_line(sh, argc, argv, out, size);
}

// Check the line before the screen is taken: its words, that it isn't watch again, and that its
// stages parse (a message about them goes to the terminal now, not under the frame).
static const char *check_line(shell_t *sh, const char *line) {
    char copy[SHELL_LINE_MAX + 1];
    snprintf(copy, sizeof(copy), "%s", line);
    if (words_many(copy)) {                     // `a; b`: every part, as a script's line
        static char no[128];
        if (shell_line_amp(copy))
            return "a line ending in '&' can't be watched: it runs in the foreground";
        return shell_sub_check(sh, copy, false, no, sizeof(no));
    }
    words_t w;
    const char *why = words_split(copy, &w);
    if (why)
        return why;
    shell_words_alias(&w);
    int argc = 0;
    while (argc < w.n && w.v[argc])
        argc++;
    if (!argc)
        return "nothing to run";
    if (!strcmp(w.v[0], "watch"))
        return "watch can't watch itself";
    if (shell_line_amp(line) && w.v[w.n - 1] && !strcmp(w.v[w.n - 1], "&"))
        return "a line ending in '&' can't be watched: it runs in the foreground";
    why = shell_capture_refused(sh, &w);
    if (why)
        return why;
    if (argc == w.n)
        return NULL;
    pipeline_t p = {0};
    if (!pipe_open(sh, &p, &w, argc))
        return "";                          // pipe_open() said why
    bool more = p.sink == PIPE_SINK_PAGER;
    pipe_close(&p);
    return more ? "'| more' can't be watched" : NULL;
}

void watch_command(shell_t *sh, int argc, char **argv) {
    unsigned interval = WATCH_INTERVAL_DEF;
    int i = 1;
    if (i < argc && !strcmp(argv[i], "-n")) {
        uint32_t ms;
        if (i + 1 >= argc || !decimal_milli(argv[i + 1], 60000, &ms) || ms < 500 || ms % 100) {
            shell_eprintf(sh, "watch: -n takes 0.5 to 60 seconds, in tenths (-n 1.5)\n");
            shell_job_failed(sh);
            return;
        }
        interval = (unsigned)(ms / 100);
        i += 2;
    }
    if (i >= argc) {
        shell_eprintf(sh, "usage: watch [-n <seconds>] <command line>  "
                          "(quote a line with | or >)\n");
        shell_job_misused(sh);
        return;
    }
    if (shell_output_piped(sh)) {
        shell_eprintf(sh, "watch: it draws the whole screen: its output can't be piped (quote the "
                          "line to watch: watch 'dmesg | tail 5')\n");
        shell_job_failed(sh);
        return;
    }
    watch_t *w = heap_zalloc(HEAP_EDIT, sizeof(*w));
    if (!w) {
        shell_eprintf(sh, "watch: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    if (!join_line(sh, argc - i, argv + i, w->line, sizeof(w->line))) {
        shell_eprintf(sh, "watch: the line is too long\n");
        shell_job_failed(sh);
        heap_release(HEAP_EDIT, w);
        return;
    }
    const char *why = check_line(sh, w->line);
    if (why) {
        if (*why)
            shell_eprintf(sh, "watch: %s\n", why);
        shell_job_failed(sh);
        heap_release(HEAP_EDIT, w);
        return;
    }
    w->f.line = w->line;
    w->f.interval = interval;
    w->now = true;                          // the first run at the first step
    fshost_t *h = fshost_new();
    if (!h) {
        shell_eprintf(sh, "watch: out of memory\n");
        shell_job_failed(sh);
        heap_release(HEAP_EDIT, w);
        return;
    }
    screen_init(&w->scr, begin, render, cursor, w);
    fshost_run(h, sh, &watch_ops, w, &w->scr, NULL);     // no message line: watch's header
}
