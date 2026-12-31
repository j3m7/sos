// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card-job frame (docs/design/card-jobs.md §5): see card_job.h.

#include "files/card_job.h"
#include "files/cardid.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hardware/sync.h"
#include "pico/stdlib.h"

#include "core/core1.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "files/card_logline.h"
#include "files/sdcrypt.h"
#include "shell/progline.h"
#ifdef SOS_TEST_COMMANDS
#include "files/sdfault.h"
#endif

_Static_assert((CARD_JOB_RING & (CARD_JOB_RING - 1)) == 0, "the rings' size is a power of two");

#define PROGRESS_EVERY_US 500000        // the shell job's look when nothing wakes it

static card_job_t *job;                 // from card_job_begin() to finish()
static shell_t *owner;                  // the shell that shows it, until it lets it go
static const void *line_id;             // shell_job_owner() of its line, for `ps`
static progline_t prog;
static uint32_t prog_pass;              // the pass the progress line's rate is timed from
static uint64_t pass_us;

// --- the rings: whole lines, each ended by '\n', written by core 1 and read by core 0 ----------

// Core 1: the entry `s` (n bytes, its '\n' included) if it all fits; false if not.
static bool ring_put(card_job_ring_t *r, const char *s, size_t n) {
    uint32_t h = r->head;
    if (CARD_JOB_RING - (h - r->tail) < n)
        return false;
    for (size_t i = 0; i < n; i++)
        r->buf[(h + i) & (CARD_JOB_RING - 1)] = s[i];
    __dmb();                            // the bytes before the head that shows them
    r->head = h + (uint32_t)n;
    return true;
}

static bool ring_empty(const card_job_ring_t *r) {
    return r->head == r->tail;
}

// Core 0: the next line into out (without its '\n', cut to cap - 1); false when there is none.
static bool ring_take(card_job_ring_t *r, char *out, size_t cap) {
    uint32_t t = r->tail, h = r->head;
    if (t == h)
        return false;
    __dmb();                            // the bytes after the head that showed them
    size_t n = 0;
    while (t != h) {
        char c = r->buf[t & (CARD_JOB_RING - 1)];
        t++;
        if (c == '\n')
            break;
        if (n + 1 < cap)
            out[n++] = c;
    }
    out[n] = '\0';
    __dmb();
    r->tail = t;
    __sev();                            // core 1 may wait for the room (card_job_say())
    return true;
}

// Core 1: wake core 0 when a ring was empty or passes half full, as sos_lua_write() does.
static void wake_for(const card_job_ring_t *r, uint32_t before) {
    uint32_t used = r->head - r->tail;
    if (before == 0 || (before < CARD_JOB_RING / 2 && used >= CARD_JOB_RING / 2))
        core1_wake();
}

// --- core 1 ------------------------------------------------------------------------------------

bool card_job_stop_asked(void) {
    return core1_stop_asked() || sdcard_hold_stopped();
}

void card_job_beat(card_job_t *j) {
    (void)j;
    core1_pulse.beats++;
}

void card_job_say(card_job_t *j, const char *fmt, ...) {
    char line[CARD_JOB_LINE + 1];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(line, CARD_JOB_LINE, fmt, args);
    va_end(args);
    if (n < 0)
        return;
    size_t len = (size_t)n < CARD_JOB_LINE ? (size_t)n : CARD_JOB_LINE - 1;
    line[len++] = '\n';
    // Report lines wait for room (the shell shows them); a stop drops what doesn't fit.
    for (;;) {
        uint32_t before = j->report.head - j->report.tail;
        if (ring_put(&j->report, line, len)) {
            wake_for(&j->report, before);
            break;
        }
        if (card_job_stop_asked())
            break;
        core1_pulse.waiting = CORE1_WAIT_OUTPUT;
        core1_wake();
        __wfe();
    }
    core1_pulse.waiting = CORE1_WAIT_NONE;
}

// A piece of a longer line: the entry begins with MORE, which core 0 reads as "show it with no
// newline after it". A control character the report lines don't hold.
#define MORE '\x01'

void card_job_say_more(card_job_t *j, const char *piece) {
    card_job_say(j, "%c%s", MORE, piece);
}

static void log_sink(int priority, const char *text);

// A log entry as log_sink() makes it, but waiting for room as card_job_say() does (a stop drops
// it, counted): the job's own lines, which no driver error may crowd out.
void card_job_log(card_job_t *j, const char *text) {
    char line[CARD_JOB_LINE + 3];
    int n = snprintf(line, CARD_JOB_LINE, "%02x%s", (unsigned)(SOS_LOG_DAEMON | SOS_LOG_NOTICE) & 0xffu, text);
    if (n < 0)
        return;
    size_t len = (size_t)n < CARD_JOB_LINE ? (size_t)n : CARD_JOB_LINE - 1;
    for (size_t i = 2; i < len; i++)
        if (line[i] == '\n')
            line[i] = ' ';
    line[len++] = '\n';
    for (;;) {
        uint32_t before = j->log.head - j->log.tail;
        if (ring_put(&j->log, line, len)) {
            wake_for(&j->log, before);
            break;
        }
        if (card_job_stop_asked()) {
            j->log_dropped++;
            break;
        }
        core1_pulse.waiting = CORE1_WAIT_OUTPUT;
        core1_wake();
        __wfe();
    }
    core1_pulse.waiting = CORE1_WAIT_NONE;
}

// sd_log()'s sink on core 1 (files/sdcard.h): the driver's lines, never waited on. Each entry is
// the priority in two hex digits, then the line.
static void log_sink(int priority, const char *text) {
    card_job_t *j = job;
    if (!j)
        return;
    char line[CARD_JOB_LINE + 3];
    int n = snprintf(line, CARD_JOB_LINE, "%02x%s", (unsigned)priority & 0xffu, text);
    if (n < 0)
        return;
    size_t len = (size_t)n < CARD_JOB_LINE ? (size_t)n : CARD_JOB_LINE - 1;
    for (size_t i = 2; i < len; i++)
        if (line[i] == '\n')
            line[i] = ' ';
    line[len++] = '\n';
    uint32_t before = j->log.head - j->log.tail;
    if (ring_put(&j->log, line, len))
        wake_for(&j->log, before);
    else
        j->log_dropped++;
}

// Every card job's kind runs this (CARD_JOB_KIND). Not resettable: it holds the card and the
// driver (core/core1.h §3.1).
void card_job_task(void *arg) {
    card_job_t *j = arg;
    j->ops->run(j);
}

// --- core 0 ------------------------------------------------------------------------------------

static void release(card_job_t *j) {
    unsigned len = (unsigned)(sizeof(*j) + j->work_len);
    sdcrypt_wipe(j, len);               // a Volume job's work may hold the decrypted volume
    heap_release(HEAP_FILES, j);
}

// An `sd fault` armed would fire on core 1 (test builds): the refusal, or NULL.
static const char *fault_armed(void) {
#ifdef SOS_TEST_COMMANDS
    uint32_t read_at, cut_at, stop_at, n;
    bool reset;
    sdfault_read_state(&read_at, &n);
    sdfault_cut_state(&cut_at, &n, &reset);
    sdfault_stop_state(&stop_at, &n);
    uint32_t every, spoiled;
    sdfault_spoil_state(&every, &n, &spoiled);
    if (sdfault_state()->armed != SDFAULT_OFF || read_at || cut_at || stop_at || every)
        return "an sd fault is armed, and it would fire on core 1: 'sd fault off' first";
#endif
    return NULL;
}

card_job_t *card_job_begin(shell_t *sh, const card_job_ops_t *ops, size_t work_len) {
    const char *refused = NULL;
    char why[96];
    if (job) {
        snprintf(why, sizeof(why), "the card is in use by %s", job->ops->name);
        refused = why;
    } else if (core1_running()) {
        snprintf(why, sizeof(why), "core 1 is running %s", core1_task_name());
        refused = why;
    } else {
        refused = fault_armed();
    }
    if (refused) {
        shell_eprintf(sh, "%s\n", refused);
        shell_job_failed(sh);
        return NULL;
    }
    uint64_t sectors;
    if (!sdcard_hold_begin(ops->mode, ops->name, &ops->kind, &sectors, why, sizeof(why))) {
        shell_eprintf(sh, "%s\n", why);
        shell_job_failed(sh);
        return NULL;
    }
    // DMA target: the card's sectors (the driver's DMA doesn't reach PSRAM).
    card_job_t *j = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*j) + work_len);
    if (!j) {
        sdcard_hold_end();
        shell_eprintf(sh, "not enough memory for %s (%u KB): free some and try again\n",
                      ops->name, (unsigned)((sizeof(card_job_t) + work_len + 1023) / 1024));
        shell_job_failed(sh);
        return NULL;
    }
    j->ops = ops;
    j->work = j + 1;
    j->work_len = work_len;
    j->sectors = sectors;
    job = j;
    return j;
}

void card_job_abandon(card_job_t *j) {
    if (j != job)
        return;
    job = NULL;
    release(j);
    sdcard_hold_end();
}

// --- the question before a job ------------------------------------------------------------------

typedef struct {
    const card_job_ask_t *ask;
    uint8_t cid[CARDID_LEN];            // the card shown with the question
    uint32_t mounts, jobs;              // sdcard_generation() and jobs_run then
    uint8_t how[] __attribute__((aligned(8)));
} asked_t;

static uint32_t jobs_run;               // card jobs started since boot

static void ask_failed(shell_t *sh, const char *name, const char *why) {
    shell_eprintf(sh, "%s: %s\n", name, why);
    shell_job_failed(sh);
}

static void answered(shell_t *sh, char *answer, void *arg) {
    asked_t *a = arg;
    const card_job_ask_t *ask = a->ask;
    if (!answer || strcmp(answer, "yes")) {
        heap_release(HEAP_FILES, a);
        shell_eprintf(sh, "%s\n", ask->not);
        shell_job_failed(sh);                       // what follows on the line may count on it
        return;
    }
    card_job_t *j = ask->prepare(sh, a->how);       // the hold reads the card's CID again
    sdcard_hold_card_t now;
    // The same card may hold something else by now: another shell formatted it, or mounted it and
    // copied files to it.
    bool same = j && sdcard_hold_card(&now) && cardid_same(a->cid, now.cid) &&
                a->mounts == sdcard_generation() && a->jobs == jobs_run;
    heap_release(HEAP_FILES, a);
    if (!j)
        return;                                     // said why
    if (!same) {
        const char *name = j->ops->name;
        card_job_abandon(j);
        ask_failed(sh, name, "not started: the card has changed since the question: ask again");
        return;
    }
    shell_printf(sh, "%s\n", ask->going);
    card_job_run(sh, j);
}

void card_job_ask(shell_t *sh, card_job_t *j, const card_job_ask_t *ask, const void *how, size_t len) {
    const char *name = j->ops->name;
    sdcard_hold_card_t c;
    bool up = sdcard_hold_card(&c);
    card_job_abandon(j);
    asked_t *a = up ? heap_alloc(HEAP_FILES, sizeof(*a) + len) : NULL;
    if (!a) {
        ask_failed(sh, name, up ? "not enough memory" : "the card can't be read");
        return;
    }
    a->ask = ask;
    memcpy(a->cid, c.cid, sizeof(a->cid));
    a->mounts = sdcard_generation();
    a->jobs = jobs_run;
    memcpy(a->how, how, len);
    shell_ask(sh, ask->question, false, answered, a);
}

// Pass the log ring's lines on to the log.
static void drain_log(card_job_t *j) {
    char line[CARD_JOB_LINE + 3];
    while (ring_take(&j->log, line, sizeof(line))) {
        int priority = card_logline_priority(line);
        if (priority >= 0)
            log_msg(priority, "%s", line + 2);
    }
}

// Show the report ring's lines on `sh` (dropped when NULL: no one is watching).
static void drain(shell_t *sh, card_job_t *j) {
    char line[CARD_JOB_LINE];
    while (ring_take(&j->report, line, sizeof(line))) {
        if (sh) {
            progline_clear(&prog, sh);
            if (line[0] == MORE)
                shell_write(sh, line + 1, strlen(line + 1));
            else
                shell_printf(sh, "%s\n", line);
        }
    }
    drain_log(j);
}

static bool ended(const card_job_t *j) {
    return core1_kind() == &j->ops->kind && core1_task.state == CORE1_DONE &&
           ring_empty(&j->report) && ring_empty(&j->log);
}

// The task has ended and its rings are empty: the summary, said and logged, then the memory
// and the hold given back (card-jobs.md §5.5).
static void finish(shell_t *sh) {
    card_job_t *j = job;
    sdcard_log_core1(NULL);
    core1_end();
    char summary[CARD_JOB_LINE];
    snprintf(summary, sizeof(summary), "%s", j->summary[0] ? j->summary : "ended");
    char verdict[CARD_JOB_LINE];
    snprintf(verdict, sizeof(verdict), "%s", j->verdict);
    bool failed = j->failed;
    const char *name = j->ops->name;
    const char *last = j->ops->last;
    void (*after)(shell_t *, bool) = j->ops->after;
    uint32_t dropped = j->log_dropped;
    job = NULL;
    owner = NULL;
    release(j);
    sdcard_hold_end();
    if (sh) {
        progline_clear(&prog, sh);
        if (failed) {
            shell_eprintf(sh, "%s\n", summary);
            if (verdict[0])
                shell_eprintf(sh, "%s\n", verdict);
            shell_job_failed(sh);
        } else {
            shell_printf(sh, "%s\n", summary);
            if (verdict[0])
                shell_printf(sh, "%s\n", verdict);
        }
        if (!after)
            shell_printf(sh, "%s\n",
                         last ? last : "the card stays unmounted: 'sd mount' mounts it again");
    }
    if (dropped)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: %s: %s (%lu of its log lines dropped)",
                name, summary, (unsigned long)dropped);
    else
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: %s: %s", name, summary);
    if (verdict[0])
        log_msg(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: %s: %s", name, verdict);
    if (after)
        after(sh, failed);
}

static void draw_progress(shell_t *sh, const card_job_t *j) {
    if (!progline_due(&prog, sh))
        return;
    // Read on core 0 while core 1 writes them: a torn pair is one frame off, never past 100%.
    uint64_t done = j->done, total = j->total;
    if (done > total)
        total = done;
    unsigned pct = total ? (unsigned)(done * 100 / total) : 0;
    char head[128], tail[48] = "", a[PROGLINE_FMT], b[PROGLINE_FMT], c[PROGLINE_FMT];
    char pass[40] = "";
    uint32_t i = j->pass, n = j->passes;
    if (n > 1 && i >= 1 && i <= n)
        snprintf(pass, sizeof(pass), "pass %lu/%lu%s%s, ", (unsigned long)i, (unsigned long)n,
                 j->ops->pass_names ? " " : "", j->ops->pass_names ? j->ops->pass_names[i - 1] : "");
    // The rate since this pass started (done counts this pass's units).
    if (i != prog_pass) {
        prog_pass = i;
        pass_us = time_us_64();
    }
    uint64_t us = time_us_64() - pass_us;
    if (j->ops->unit_bytes) {
        uint64_t bytes = done * j->ops->unit_bytes;
        snprintf(head, sizeof(head), "%s%u%% %s of %s, %s/s", pass, pct, progline_size(a, bytes),
                 progline_size(b, total * j->ops->unit_bytes),
                 progline_size(c, (uint64_t)progline_rate_kbs(bytes, us) * 1024));
    } else {
        snprintf(head, sizeof(head), "%s%u%% %llu of %llu %s", pass, pct, (unsigned long long)done,
                 (unsigned long long)total, j->ops->unit);
    }
    if (done && total > done) {
        // us * left / done, without the product's overflow on a big card's long scan.
        uint64_t left = total - done;
        uint64_t est = us / done * left + us % done * left / done;
        snprintf(tail, sizeof(tail), ", %s left", progline_time(a, est));
    }
    progline_draw(&prog, sh, head, tail[0] ? tail : NULL);
}

static bool step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    card_job_t *j = job;
    if (!j || owner != sh)
        return false;
    if (cancel && j->ops->no_stop) {
        // The job goes on without this shell (card_job_poll() finishes it), and says so once.
        if (!shell_ending(sh)) {
            progline_clear(&prog, sh);
            shell_eprintf(sh, "%s\n", j->ops->no_stop);
        }
        owner = NULL;
        return false;
    }
    if (cancel) {
        core1_stop();
        if (!shell_ending(sh)) {
            // One block is milliseconds on a card that answers: wait that long for the end, so
            // its last lines (where to go on from) come here.
            uint64_t until = time_us_64() + CARD_JOB_STOP_WAIT_MS * 1000u;
            while (!ended(j) && time_us_64() < until)
                drain(sh, j);
            if (ended(j)) {
                finish(sh);
                return false;
            }
            progline_clear(&prog, sh);
            shell_eprintf(sh, "stopping (waiting for the card)\n");
        }
        owner = NULL;                   // card_job_poll() finishes it
        return false;
    }
    drain(sh, j);
    if (ended(j)) {
        finish(sh);
        return false;
    }
    draw_progress(sh, j);
    shell_job_wait_event(sh, WAKE_CORE1, shell_now_us() + PROGRESS_EVERY_US);
    return true;
}

const char *card_job_ready(const card_job_t *j) {
    const char *no = fault_armed();
    return no ? no : core1_ready(&j->ops->kind);
}

void card_job_run(shell_t *sh, card_job_t *j) {
    // Again: a question between begin and run (sd probe's) leaves time to arm one.
    const char *no = fault_armed();
    if (no) {
        card_job_abandon(j);
        shell_eprintf(sh, "%s\n", no);
        shell_job_failed(sh);
        return;
    }
    sdcard_log_core1(log_sink);
    no = core1_start(&j->ops->kind, j);
    if (no) {
        sdcard_log_core1(NULL);
        card_job_abandon(j);
        shell_eprintf(sh, "%s\n", no);
        shell_job_failed(sh);
        return;
    }
    jobs_run++;
    owner = sh;
    line_id = shell_job_owner(sh);
    prog_pass = 0;
    pass_us = time_us_64();
    progline_start(&prog, sh, true);
    shell_run_job(sh, step, NULL);
}

void card_job_poll(void) {
    card_job_t *j = job;
    if (!j || owner)
        return;
    drain(NULL, j);
    if (ended(j))
        finish(NULL);
}

bool card_job_row(unsigned i, core1_row_t *r) {
    (void)i;                            // root's, as every card job: uid 0
    r->shell = owner;
    r->line = owner ? line_id : NULL;
    if (job) {
        card_job_progress(r->what, sizeof r->what);
        core1_row_name(r, 0, strlen(job->ops->name));
    }
    return true;
}

const char *card_job_kill(uint32_t id) {
    (void)id;                           // there is only the one
    if (job && job->ops->no_stop)
        return "it can't be stopped part way";
    core1_stop();                       // its shell's step(), or card_job_poll(), ends it
    return NULL;
}

const char *card_job_name(void) {
    return job ? job->ops->name : NULL;
}

bool card_job_progress(char *buf, size_t len) {
    card_job_t *j = job;
    if (!j) {
        if (len)
            buf[0] = '\0';
        return false;
    }
    uint64_t done = j->done, total = j->total;
    if (done > total)
        total = done;
    int n = snprintf(buf, len, "%s, %llu/%llu %s (%u%%)", j->ops->name, (unsigned long long)done,
                     (unsigned long long)total, j->ops->unit,
                     total ? (unsigned)(done * 100 / total) : 0u);
    if (j->passes > 1 && n > 0 && (size_t)n < len)
        snprintf(buf + n, len - (size_t)n, ", pass %lu/%lu", (unsigned long)j->pass,
                 (unsigned long)j->passes);
    return true;
}
