// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The card-job frame (docs/design/card-jobs.md §5): a long job on the unmounted card (`sd scan`
// first), run as a task on core 1 (core/core1.h) and as a shell job on core 0 that shows what it
// says. One job at a time, root's (the console or an SSH login as root), `&` allowed.
//
// On core 0, from the job's command:
//
//   card_job_t *job = card_job_begin(sh, &ops, sizeof(my_work));   // refusals said; NULL then
//   ... fill job->work, job->total ... (or card_job_abandon(job) on a bad argument)
//   card_job_run(sh, job);                     // core 1 runs ops.run(job); the shell shows it
//
// On core 1, in ops.run: card_job_say() for report lines, card_job_beat() once a block, and
// card_job_stop_asked() before each block. The driver's own log lines come through sd_log()'s
// sink (files/sdcard.h) into the job's log ring. Before returning, run sets job->failed,
// job->summary and maybe job->verdict. The frame prints and logs them, frees the memory, and
// ends the hold, leaving the card unmounted by hand; ops->last is the last line, or ops->after
// does core 0's part (the format's mount).
//
// A cancel (Ctrl-C, `kill`, the session's end) asks the task to stop. If it hasn't within
// CARD_JOB_STOP_WAIT_MS (one driver call on a card that stopped answering can take ~18 s),
// the shell says "stopping (waiting for the card)" and card_job_poll() finishes the job later,
// logging its summary.

#ifndef SOS_FILES_CARD_JOB_H
#define SOS_FILES_CARD_JOB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1.h"
#include "files/sdcard.h"
#include "shell/shell.h"

#define CARD_JOB_RING 2048              // each of the two rings: report lines, log lines
#define CARD_JOB_LINE 160               // a line, with its terminating zero
#define CARD_JOB_STOP_WAIT_MS 100

typedef struct card_job card_job_t;

// The task kind of a card job (core/core1.h), named after its command: "core 1 is running sd
// scan", and the `core1` health check's "sd scan running 6 s, 117 blocks/s".
void card_job_task(void *job);
bool card_job_row(unsigned i, core1_row_t *r);     // its line in `ps`
// Its part of `ps` and `kill`: everyone sees that it runs; its progress, and the stop,
// are root's, who started it. A job that can't stop part way (`no_stop` below) goes on.
const char *card_job_kill(uint32_t id);
#define CARD_JOB_KIND(command) \
    {.name = (command), .entry = card_job_task, .stack = CORE1_STACK, .resettable = false, \
     .beat = "blocks", .kill = card_job_kill, .row = card_job_row}

typedef struct {
    core1_kind_t kind;                  // CARD_JOB_KIND(name)
    const char *name;                   // the command, "sd scan": messages name the job so
    sdcard_hold_mode_t mode;            // the hold it takes (files/sdcard.h)
    const char *unit;                   // done/total's unit, "sectors"
    uint32_t unit_bytes;                // bytes in a unit for the progress line; 0: no sizes
    const char *const *pass_names;      // "writing", "reading": the progress line's, per pass
    const char *last;                   // the last line; NULL: "the card stays unmounted: ..."
    void (*run)(card_job_t *job);       // on core 1
    // A job that can't stop part way (`sd format`): a cancel says this line instead of asking
    // the task to stop, and the job goes on with no shell watching; card_job_poll() finishes it.
    // NULL: a cancel stops the job.
    const char *no_stop;
    // Core 0, after the hold has ended, in place of `last`: what the job leaves to core 0 (the
    // format's mount). `sh` is NULL when no shell watches the end.
    void (*after)(shell_t *sh, bool failed);
} card_job_ops_t;

typedef struct {
    char buf[CARD_JOB_RING];
    volatile uint32_t head;             // written by core 1
    volatile uint32_t tail;             // written by core 0
} card_job_ring_t;

struct card_job {
    const card_job_ops_t *ops;
    void *work;                         // the job's memory, SRAM (a DMA target), zeroed
    size_t work_len;
    uint64_t sectors;                   // the hold's view (files/sdcard.h)
    // Progress, written by core 1 and read by core 0 at any time.
    volatile uint32_t pass, passes;     // passes 0 or 1: no pass shown
    volatile uint64_t done, total;      // in ops->unit
    // Set by core 1 before run returns.
    bool failed;                        // the job's verdict: the command fails
    char summary[CARD_JOB_LINE];
    char verdict[CARD_JOB_LINE];        // a line after the summary, said and logged; "": none
    // The frame's own.
    card_job_ring_t report, log;
    volatile uint32_t log_dropped;
};

// Core 0, from the command. Refuses (saying why, and failing the command) on a shell other
// than the console, a card that is mounted or held, a task on core 1, an armed `sd fault` (test
// builds), or no memory; else takes the hold and the memory. NULL when refused.
card_job_t *card_job_begin(shell_t *sh, const card_job_ops_t *ops, size_t work_len);
// Give back what card_job_begin() took, before card_job_run(): a refused argument.
void card_job_abandon(card_job_t *job);
// Ask for `yes` before running `j`, which `prepare(sh, how)` made: card_job_begin() and the command's own
// checks, NULL when it said why not. The hold is given back while the question waits, so an unanswered
// one keeps no other command from the card. On `yes`, `prepare` runs again and the card must be the one
// asked about, with no mount of it and no card job (a reading one counts too) since. `how` (copied, `len`
// bytes) is the command's arguments; the texts are static.
typedef struct {
    card_job_t *(*prepare)(shell_t *sh, const void *how);
    const char *question;               // "Trim the card? Type 'yes': "
    const char *going, *not;            // said on `yes` ("trimming the free blocks") and otherwise
} card_job_ask_t;
void card_job_ask(shell_t *sh, card_job_t *j, const card_job_ask_t *ask, const void *how, size_t len);
// Start the task and the shell job that shows it.
void card_job_run(shell_t *sh, card_job_t *job);
// Between the two, for a job whose core 0 part changes the card before card_job_run(): NULL, and
// then card_job_run() in the same pass isn't refused; or why it would be.
const char *card_job_ready(const card_job_t *job);

// Core 1, from ops->run.
void card_job_say(card_job_t *job, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// A report line longer than CARD_JOB_LINE, in pieces: card_job_say_more() for each piece but the
// last (each at most CARD_JOB_LINE - 2 characters), then card_job_say() for the last, which ends
// the line. Core 0 shows them joined, in one line and with no newline between them.
void card_job_say_more(card_job_t *job, const char *piece);
// A line for the log only, at notice priority (not shown), by the driver's lines' ring but waiting
// for room as card_job_say() does (a stop drops it, counted). At most CARD_JOB_LINE - 4
// characters. `sd bench` logs its result line this way, in lines of about 140.
void card_job_log(card_job_t *job, const char *text);
void card_job_beat(card_job_t *job);
bool card_job_stop_asked(void);

// Core 0, the main loop: finishes a job whose shell has let it go (a cancel it didn't end at,
// the session's end), and passes its log lines on.
void card_job_poll(void);

// The running job's name ("sd scan"), or NULL.
const char *card_job_name(void);
// "sd scan, 6553600/15794176 sectors (41%)" (", pass 1/2" when passes > 1) for `sd` and
// `sd info` while a job runs; false (and "") when none.
bool card_job_progress(char *buf, size_t len);

#endif
