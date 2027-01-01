// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// watch [-n <seconds>] <command line>: the line's output on the whole screen, anew every few seconds. SOS runs the line (SOS_CALL_RUN,
// docs/design/program-lines.md), which it does only for a program that is linked with -runs-lines.

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "libscreen.h"
#include "native/abi.h"
#include "net/progconn_abi.h"

#define LEAST 5u                        // the interval, in tenths of a second: 0.5 s
#define MOST  600u
#define STEP  5u                        // what + and - change it by
#define TENTH 100000                    // in microseconds
#define ROWS  512
#define LINE  256u                      // bytes that a line has at most (sos_run_t)

static sos_run_t job = { .bytes = sizeof job };         // the line, as it is run and shown
static unsigned interval = 20;
static char text[SOS_RUN_KEEP_MAX];     // what the last run said
static struct { size_t at, len; } row_of[ROWS];
static int rows;
static bool failed;                     // ... and whether it failed
static bool running;
static int64_t began, next;             // the run under way, or the last one; the next one
static unsigned slow;                   // how long the run under way takes, once that is over the interval
static const char *note;                // instead of a new text
static long up;                         // seconds since the board's start
static char why[sizeof((sos_run_info_t *)0)->why];      // the line can't be watched

static int call(int number, uintptr_t a, uintptr_t b, unsigned c) {
    register int r0 __asm__("r0") = (int)a;
    register int r1 __asm__("r1") = (int)b;
    register int r2 __asm__("r2") = (int)c;
    register int r12 __asm__("r12") = number;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r12) : "memory");
    return r0;
}

static int64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

// --- the screen --------------------------------------------------------------------------------------

static void find_rows(size_t len) {
    rows = 0;
    for (size_t at = 0; at < len && rows < ROWS;) {
        const char *nl = memchr(text + at, '\n', len - at);
        size_t end = nl ? (size_t)(nl - text) : len;
        row_of[rows].at = at;
        row_of[rows++].len = end - at - (end > at && text[end - 1] == '\r');
        at = end + 1;
    }
}

static size_t header(char *out, size_t n, size_t cols) {
    char left[sizeof job.line + 96], right[32];
    int l = snprintf(left, sizeof left, "Every %u.%u s: %s%s", interval / 10, interval % 10, job.line, failed ? "  (failed)" : "");
    if (slow)
        l += snprintf(left + l, sizeof left - (size_t)l, "  (slow: %u.%u s)", slow / 10, slow % 10);
    if (note)
        snprintf(left + l, sizeof left - (size_t)l, "  (%s)", note);
    size_t used, time = (size_t)snprintf(right, sizeof right, "up %ld:%02ld:%02ld", up / 3600, up / 60 % 60, up % 60);
    if (cols < time + 2)                // no room for the time
        return ui_put_text(out, n, left, cols, NULL);
    n = ui_put_text(out, n, left, cols - time - 1, &used);
    for (; used < cols - time; used++)
        n = ui_put(out, n, " ", 1);
    return ui_put(out, n, right, time);
}

static size_t draws(void *ctx, int r, char *out, size_t n, size_t cols) {
    (void)ctx;
    if (!r)
        return header(out, n, cols);
    return r > rows ? n : ui_put_line(out, n, text + row_of[r - 1].at, row_of[r - 1].len, 0, cols);
}

// --- the runs ----------------------------------------------------------------------------------------

// The line can't be watched: `why` is said once the screen is given back.
static bool never(const char *words) {
    snprintf(why, sizeof why, "%s", *words ? words : "it can't be run");
    return false;
}

static bool no_memory(void) {           // the last text stays, and the next run tries again
    note = "not enough memory";
    return true;
}

// The run under way, or over by now. False: the line can't be watched.
static bool looks(ui_screen *s) {
    sos_run_info_t is = { 0 };
    int r = call(SOS_CALL_RUN_INFO, SOS_RUN_HANDLE, (uintptr_t)&is, sizeof is);
    if (r < 0)
        return never(strerror(-r));
    if (is.state == SOS_RUN_GOES_ON)
        return true;
    running = false;
    slow = 0;
    note = NULL;
    ui_screen_changed(s);
    size_t len = 0;
    if (is.state == SOS_RUN_OVER) {
        while (len < sizeof text && (r = call(SOS_CALL_READ, SOS_RUN_HANDLE, (uintptr_t)text + len, (unsigned)(sizeof text - len))) > 0)
            len += (size_t)r;
        find_rows(len);
        failed = is.flags & SOS_RUN_FAILED;
    }
    call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, 0);
    return is.state == SOS_RUN_OVER ? true : is.state == SOS_RUN_NO_MEMORY ? no_memory() : never(is.why);
}

static bool starts(ui_screen *s) {
    size_t most = (size_t)ui_screen_rows(s) * ((size_t)ui_screen_cols(s) + 1);      // no more than can be shown
    job.keep = most < SOS_RUN_KEEP_MAX ? (uint32_t)most : SOS_RUN_KEEP_MAX;
    began = now();
    next = began + (int64_t)interval * TENTH;
    int r = call(SOS_CALL_RUN, (uintptr_t)&job, sizeof job, 0);
    if (r == -SOS_ENOMEM) {
        ui_screen_changed(s);
        return no_memory();
    }
    if (r < 0)
        return never(r == -SOS_EBUSY ? "not in a pipe: quote the line to watch: watch 'dmesg | tail 5'" : strerror(-r));
    running = true;
    return looks(s);                    // it may be over already
}

// Waits for a key, the run's end, the next run or the header's next second.
static int waits(int64_t at) {
    sos_poll_t on[2] = { { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ }, { .handle = SOS_POLL_LINE, .want = SOS_POLL_READ } };
    int64_t until = ((int64_t)up + 1) * 1000000;
    if (!running && next < until)
        until = next;
    return call(SOS_CALL_POLL, (uintptr_t)on, running ? 2 : 1, until > at ? (unsigned)((until - at + 999) / 1000) : 0);
}

// Until the user leaves: 0. -1 with errno: the screen failed.
static int watches(ui_screen *s) {
    if (ui_key(s, 0) == UI_FAILED)      // the first answer is the screen's size: the first run is to fill it
        return -1;
    for (bool at_once = true;;) {
        if (running && !looks(s))
            return 0;
        int64_t t = now();
        if (!running && (at_once || t >= next)) {
            at_once = false;
            if (!starts(s))
                return 0;
            t = now();
        }
        unsigned late = running && t > next ? (unsigned)((t - began) / TENTH) : 0;
        if (t / 1000000 != up || late / 10 != slow / 10) {
            up = (long)(t / 1000000);
            slow = late;
            ui_screen_changed(s);
        }
        int key = ui_key(s, 0);
        if (key == UI_FAILED)
            return -1;
        if (key == 'q' || key == 0x03)
            return 0;
        unsigned was = interval;
        if (key == ' ')
            at_once = true;
        else if (key == '+' && interval + STEP <= MOST)
            interval += STEP;
        else if (key == '-' && interval >= LEAST + STEP)
            interval -= STEP;
        if (interval != was) {
            next = began + (int64_t)interval * TENTH;
            ui_screen_changed(s);
        }
        int r = key == UI_IDLE && (running || !at_once) ? waits(t) : 0;
        if (r < 0)
            return errno = -r, -1;
    }
}

// --- the command line --------------------------------------------------------------------------------

static int fails(const char *what, const char *reason) {
    fprintf(stderr, "watch: %s%s%s\n", what, *what ? ": " : "", reason);
    return 1;
}

// "1.5" in tenths of a second, 0 if it isn't one.
static unsigned tenths(const char *s) {
    char *end;
    if (*s < '0' || *s > '9')
        return 0;
    unsigned long n = strtoul(s, &end, 10);
    if (n > MOST / 10)
        return 0;
    n *= 10;
    if (*end == '.' && end[1] >= '0' && end[1] <= '9') {
        n += (unsigned long)(end[1] - '0');
        for (end += 2; *end == '0'; end++) {}
    }
    return *end || n < LEAST || n > MOST ? 0 : (unsigned)n;
}

// Adds a word so that the shell reads it as this one again.
static bool adds(const char *word) {
    static const char plain[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-+=.,:/@%^";
    size_t n = strlen(job.line), room = sizeof job.line - n;
    bool as_it_is = *word;
    for (const char *p = word; *p; p++)
        as_it_is = as_it_is && ((unsigned char)*p >= 0x80 || strchr(plain, *p));
    const char *space = n ? " " : "";
    if (as_it_is)
        return (size_t)snprintf(job.line + n, room, "%s%s", space, word) < room;
    if (!strchr(word, '\''))
        return (size_t)snprintf(job.line + n, room, "%s'%s'", space, word) < room;
    size_t len = strlen(space) + strlen(word) + 2;
    for (const char *p = word; *p; p++)
        len += *p == '\'' ? 3 : 0;      // it's: 'it'\''s'
    if (len >= room)
        return false;
    char *to = stpcpy(stpcpy(job.line + n, space), "'");
    for (; *word; word++)
        if (*word == '\'')
            to = stpcpy(to, "'\\''");
        else
            *to++ = *word;
    stpcpy(to, "'");
    return true;
}

int main(int argc, char **argv) {
    int i = 1;
    if (argc > 1 && !strcmp(argv[1], "-n")) {
        if (argc < 3 || !(interval = tenths(argv[2])))
            return fails("", "-n takes 0.5 to 60 seconds, in tenths (-n 1.5)");
        i = 3;
    }
    if (i >= argc)
        return fputs("usage: watch [-n <seconds>] <command line>  (quote a line with | or >)\n", stderr), 2;
    bool fits = true;
    if (argc - i == 1)                  // the line itself
        fits = (size_t)snprintf(job.line, sizeof job.line, "%s", argv[i]) < sizeof job.line;
    else
        for (; fits && i < argc; i++)
            fits = adds(argv[i]);
    if (!fits || strlen(job.line) > LINE)
        return fails("", "the line is too long");
    if (!job.line[strspn(job.line, " \t")])
        return fails("", "nothing to run");
    for (const char *p = job.line; *p; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7f)
            return fails("", "a line with a tab or another control character can't be watched");
    const ui_drawing d = { .size = sizeof d, .row = draws };
    ui_screen *s = ui_screen_new(&d);
    if (!s)
        return fails("", "not enough memory");
    if (ui_open() < 0)
        return errno == ENOTTY ? fails("", "it draws the whole screen: its output can't be piped (quote the line to watch: watch 'dmesg | tail 5')")
                               : fails("screen", strerror(errno));
    int r = watches(s), e = errno;
    call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, 0);         // a run under way; else there is no such handle
    ui_close();
    return r < 0 ? fails("screen", strerror(e)) : *why ? fails(job.line, why) : 0;
}
