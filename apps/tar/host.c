// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tar, unzip and gzip (apps/gzip) as programs: what the firmware's sources (src/files/tar.c, unzip.c, gzip.c and those they use) ask of the shell, its jobs,
// its memory and its clock, for a program. card.c is the card. The job's steps run one after another here until it is over; what
// waits in the firmware (for the pipe, for room in the output) is a call that waits.
//
// A stop is SOS's: the program ends where it is, and no step of it runs any more. What may then be left is in docs/design/archives.md.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/rand.h"

#include "apps/tar/host.h"
#include "core/core1_user.h"
#include "core/heap.h"
#include "core/heaptag.h"
#include "core/loopwake.h"
#include "core/siphash.h"
#include "core/wdog.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "files/unz_apart.h"
#include "native/abi.h"
#include "net/progconn_abi.h"
#include "shell/progline.h"
#include "time/tzshow.h"
#ifdef UNZIP
#include "files/unzip.h"
#define COMMAND unzip_commands
#elif defined GZIP
#include "files/gzip.h"
#include "files/unz.h"
#define COMMAND gzip_commands
#elif defined PKG                       // apps/base/pkg/host.c has what pkg needs besides
#include "pkg/pkgcmd.h"
#include "pkg/pkghost.h"
#define COMMAND pkg_commands
#else
#include "files/tar.h"
#define COMMAND tar_commands
#endif

static shell_t shell;
static shell_job_fn step;
static void *job;

// --- time ---

// Each look at the clock is a call. The sources look at it with every piece of work, for a progress line four times a second.
#define LOOKS 16

static void flush(void);
static size_t out_len;
static uint64_t flushed_us;             // names don't wait longer than this for more of them
#define HELD_US 250000u

static uint64_t clock_us;
static unsigned looks;

static void look_at_clock(void) {
    int64_t now = 0;
    sos(SOS_CALL_CLOCK, (uintptr_t)&now, 0, 0, 0);
    clock_us = (uint64_t)now;
    looks = LOOKS;
}

uint64_t time_us_64(void) {
    if (!looks--)
        look_at_clock();
    return clock_us;
}

// The next look is a fresh one: for a time that is shown.
void clock_fresh(void) { looks = 0; }

uint64_t shell_now_us(void) { return time_us_64(); }

// A step ends when the progress line may be due.
bool loop_step_more(uint64_t t0, uint64_t now, uint64_t budget, unsigned rounds) {
    (void)rounds;
    if (out_len && now - flushed_us >= HELD_US)
        flush();
    return now - t0 < budget && !files_card_changed(0);      // that is asked at each step's beginning
}

static const char *zone(void) { return getenv("TZ"); }

// For names nobody uses yet and for hashes that an archive's author can't foresee.
uint64_t get_rand_64(void) {
    static uint64_t key[2];
    static bool seeded;
    if (!seeded)
        sos(SOS_CALL_RANDOM, (uintptr_t)key, sizeof key, 0, 0);     // without it the clocks are left
    seeded = true;
    look_at_clock();
    key[0] ^= clock_us;
    int64_t now[2] = { 0, 0 };
    sos(SOS_CALL_TIME, (uintptr_t)&now[0], 0, 0, 0);
    now[1] = (int64_t)key[1]++;
    return key[1] += siphash24(key, now, sizeof now);
}

// --- memory: the program's own ---

void *heap_alloc(heap_tag_t tag, size_t n) { (void)tag; return malloc(n); }
void *heap_alloc_in(heap_tag_t tag, heap_class_t where, size_t n) { (void)tag, (void)where; return malloc(n); }
void *heap_zalloc_in(heap_tag_t tag, heap_class_t where, size_t n) { (void)tag, (void)where; return calloc(1, n); }
#if defined GZIP || defined PKG
void *heap_zalloc(heap_tag_t tag, size_t n) { (void)tag; return calloc(1, n); }
#endif
void heap_release(heap_tag_t tag, void *p) { (void)tag; free(p); }
size_t heap_bulk_sram(size_t n) { return n; }
size_t heap_reserve(void) { return 0; }
size_t heap_free(void) { return 0; }
bool heap_admits(size_t n) { (void)n; return true; }        // an allocation that fails says so

// --- what one program has no part in ---

const char *bigjob_try_begin(const char *name, const void *owner) { (void)name, (void)owner; return NULL; }
void bigjob_end(const void *owner) { (void)owner; }
void shell_bigjob_busy(shell_t *sh, const char *prefix, const char *other) { (void)sh, (void)prefix, (void)other; }
const void *shell_job_owner(shell_t *sh) { return sh; }
bool sdcard_mount(shell_t *sh) { (void)sh; return true; }   // the program itself came from it
#ifndef PKG
const fs_cred_t *files_cred(const shell_t *sh) { (void)sh; static const fs_cred_t ME; return &ME; }   // SOS knows whose it is
#endif
void files_note_change(shell_t *sh, const char *path) { (void)sh, (void)path; }         // and records what it changes
void wdog_feed(void) {}
void log_msg(int priority, const char *fmt, ...) { (void)priority, (void)fmt; }
void shell_job_ready(shell_t *sh) { (void)sh; }
#ifndef PKG
void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until) { (void)sh, (void)classes, (void)until; }
#endif
void shell_job_wait_room(shell_t *sh, uint64_t until) { (void)sh, (void)until; }
bool shell_job_room(shell_t *sh, int need) { (void)sh, (void)need; return true; }
int shell_write_space(shell_t *sh) { (void)sh; return SOS_IO_MAX; }

// unz.c's other decoder, on the firmware's core 1: a program never has one (unz_t.apart is NULL).
unz_result_t unz_apart_feed(unz_t *u, const uint8_t **in, size_t *in_len, uint8_t *to, size_t room, size_t *made) {
    (void)u, (void)in, (void)in_len, (void)to, (void)room, (void)made;
    return UNZ_FAILED;
}
bool unz_apart_pending(const unz_t *u) { (void)u; return false; }
bool unz_apart_finish(unz_t *u) { (void)u; return false; }
void unz_apart_end(unz_t *u) { (void)u; }
#if defined GZIP && defined CORE1_USER       // else unz.c has them
bool unz_init_apart(unz_t *u, const struct shell *sh, const char *cmd) { (void)sh, (void)cmd; return unz_init(u); }
size_t unz_heap_apart(void) { return 0; }
#endif

// --- input and output ---

static char out[SOS_IO_MAX];            // what goes to the output, in whole pieces

static void put(int file, const char *buf, size_t len) {
    while (len) {
        int n = sos(SOS_CALL_WRITE, (uintptr_t)file, (uintptr_t)buf, len, 0);
        if (n <= 0)
            sos(SOS_CALL_EXIT, 1, 0, 0, 0);     // nobody reads any more
        buf += n;
        len -= (size_t)n;
    }
    looks = 0;                          // it may have waited for the reader
}

#ifdef PKG
void host_flush(void) { flush(); }
#endif
static void flush(void) {
    size_t n = out_len;
    out_len = 0;
    flushed_us = clock_us;
    put(1, out, n);
}

void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    while (len) {
        size_t n = sizeof out - out_len < len ? sizeof out - out_len : len;
        memcpy(out + out_len, buf, n);
        out_len += n;
        buf += n;
        len -= n;
        if (out_len == sizeof out)
            flush();
    }
}

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    flush();
    put(2, buf, len);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0)
        shell_ewrite(sh, buf, n < (int)sizeof buf ? (size_t)n : sizeof buf - 1);
}

void shell_printf(shell_t *sh, const char *fmt, ...) { (void)sh, (void)fmt; }   // the firmware's help, which no program prints

void say_all(shell_t *sh, ...) {
    char buf[1400];
    size_t n = 0;
    va_list ap;
    va_start(ap, sh);
    for (const char *s; (s = va_arg(ap, const char *)); )
        for (; *s && n < sizeof buf - 1; s++)
            buf[n++] = *s;
    va_end(ap);
    buf[n++] = '\n';
    shell_ewrite(sh, buf, n);
}

// Not a terminal is not yet a pipe: a script's line and one with its output in a file have neither.
bool shell_input_piped(const shell_t *sh) {
    (void)sh;
    sos_poll_t in = { SOS_POLL_INPUT, SOS_POLL_READ, 0 };
    return sos(SOS_CALL_POLL, (uintptr_t)&in, 1, 0, 0) >= 0;
}

// For `tar c` alone, which doesn't write an archive to a person's terminal.
bool shell_output_piped(const shell_t *sh) { (void)sh; return !sos(SOS_CALL_ISATTY, 1, 0, 0, 0); }

int shell_read_in(shell_t *sh, void *buf, size_t len) {
    (void)sh;
    flush();                            // it may wait for long
    int n = sos(SOS_CALL_READ, 0, (uintptr_t)buf, len, 0);
    looks = 0;
    return n > 0 ? n : n ? SHELL_IN_FAILED : SHELL_IN_END;
}

// --- the progress line: SOS draws it, and clears it before anything else that is printed ---

void progline_start(progline_t *p, shell_t *sh, bool want) {
    (void)sh;
    p->on = want;
    p->drawn = false;
    look_at_clock();                    // the job's start
    p->drawn_us = clock_us;
}

bool progline_due(progline_t *p, shell_t *sh) {
    (void)sh;
    return p->on && clock_us - p->drawn_us >= PROGLINE_EVERY_US;
}

void progline_draw(progline_t *p, shell_t *sh, const char *head, const char *tail) {
    (void)sh;
    char text[SOS_PROGRESS_MAX];
    size_t n = strlen(head), m = tail ? strlen(tail) : 0;
    n = n < sizeof text ? n : sizeof text;
    if (m > sizeof text - n) {          // its end says more than its start
        tail += m - (sizeof text - n);
        m = sizeof text - n;
        while (m && ((unsigned char)*tail & 0xc0) == 0x80)
            tail++, m--;
    }
    memcpy(text, head, n);
    memcpy(text + n, tail ? tail : "", m);
    p->drawn_us = clock_us;
    if (sos(SOS_CALL_PROGRESS, (uintptr_t)text, n + m, n, 0) == -SOS_ENOTTY)
        p->on = false;
}

void progline_clear(progline_t *p, shell_t *sh) {
    (void)p, (void)sh;
    looks = 0;                          // the summary comes after this, with the time it took
}

// --- the job ---

void shell_run_job(shell_t *sh, shell_job_fn fn, void *arg) {
    (void)sh;
    step = fn;
    job = arg;
}

// As in the firmware: what comes after it is told, unless everything was written (shell_job_failed_whole()).
void shell_job_failed(shell_t *sh) {
    sh->job.failed = true;
    sh->job.cut |= !sh->job.whole;
}

#ifdef GZIP
// gunzip, zcat and gzip are one program: the name that it was started by says which.
static const shell_cmd_t *command(const char *name) {
    const char *slash = strrchr(name, '/');
    const shell_cmd_t *c = COMMAND;
    while (c->name && strcmp(c->name, slash ? slash + 1 : name))
        c++;
    if (!c->name)
        shell_eprintf(&shell, "usage: this program is gzip, gunzip or zcat by its name, which is %s\n", name);
    else if (!card_serves())
        shell_eprintf(&shell, "%s: this SOS is too old for it\n", c->name);
    else
        return c;
    return NULL;
}
#endif

#ifndef __arm__
__attribute__((visibility("default"))) int program_main(int argc, char **argv);
#define main program_main              // the host tests' (tests/tar_program.c)
#endif
int main(int argc, char **argv) {
    if (sos(SOS_CALL_GETCWD, (uintptr_t)shell.cwd, sizeof shell.cwd, 0, 0) < 0) {
        shell_eprintf(&shell, "%s: no working directory\n", argv[0]);
        return 1;
    }
    tzshow_source(zone);
    card_begin();
#ifdef PKG
    pkg_begin(&shell);
#endif
#ifdef GZIP
    const shell_cmd_t *c = command(argv[0]);
    if (!c)
        return 2;
    c->runv(&shell, argc, argv);
#else
    COMMAND[0].runv(&shell, argc, argv);
#endif
    while (step && step(&shell, job, false)) {}
    if (!shell.job.failed && files_card_changed(0)) {       // seen with the last directory's date, when no step came after
        say_all(&shell, "stopped: ", FILES_CARD_CHANGED, NULL);
        shell_job_failed(&shell);
    }
    flush();
    if (shell.job.cut)
        sos(SOS_CALL_OUTPUT_CUT, 0, 0, 0, 0);       // an older SOS doesn't know it, and nobody is told
    return shell.job.misused ? 2 : shell.job.failed;
}
