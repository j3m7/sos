// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/native/run_host.c: core 0's side of a native program, from the command to the end, over the file
// layer's card in memory and a core 1 that does what each test says. After every one nothing is held: no
// file, no memory, not core 1.

#define _GNU_SOURCE
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "core/core1.h"
#include "core/core1_box_chip.h"
#include "core/core1_places.h"
#include "core/flashop.h"
#include "core/heap.h"
#include "core/loopwake.h"
#include "core/settings.h"
#include "edit/fshost.h"
#include "edit/taskscreen.h"
#include "cron/cron.h"
#include "files/rm.h"
#include "files/files.h"
#include "files/stage.h"
#include "fs/fs_mem.h"
#include "fs/fs_vol.h"
#include "hardware/sync.h"
#include "core/parts.h"
#include "core/psheap.h"
#include "files/filehash.h"
#include "files/sha256hw.h"
#include "core/codeflash.h"
#include "native/codecopy.h"
#include "native/codeload.h"
#include "native/native.h"
#include "native/progrun.h"
#include "native/run.h"
#include "pico/time.h"
#include "shell/script_rights.h"
#include "shell/keys.h"
#include "time/timesync.h"

#include "core/health.h"
#include "core/random.h"
#include "core/runid.h"
#include "core/secrets.h"
#include "fake_tls.h"
#include "net/progconn_abi.h"
#include "holds_count.h"
#include "test.h"

#define BASE 0x11200000u
#define MOST (4u * 1024 * 1024)
#define POOL 0x13000000u                // the PSRAM that is no arena: code that lies apart
#define POOL_BYTES (1024u * 1024)

static uint8_t *const arena = (uint8_t *)(uintptr_t)BASE;
static shell_t sh, other;

// --- core 1 ------------------------------------------------------------------------------------------

// Two places. Most tests are about one program: the names below are those of the place a test looks at, which is the
// one that was started last or that look_at() named.
static core1_place_t places[CORE1_PLACES];
static core1_mem_t memories[CORE1_PLACES];
static core1_place_job_t jobs_of_places[CORE1_PLACES];
static native_task_t *tasks[CORE1_PLACES];      // what core 1 was given, while it has it
static unsigned cur;
#define place        places[cur]
#define memory       memories[cur]
#define job_of_place jobs_of_places[cur]
#define t            tasks[cur]
static unsigned no(const core1_place_t *p) {
    CHECK(p >= places && p < places + CORE1_PLACES);
    return (unsigned)(p - places);
}
static const core1_place_kind_t *kind;
static const core1_kind_t the_places = { .name = "programs", .places = true };
// The first free one; CORE1_PLACES: none is.
static unsigned free_place(void) {
    unsigned i = 0;
    while (i < CORE1_PLACES && memories[i].block)
        i++;
    return i;
}
static uint32_t last_id = 99;
static bool stack_taken, no_stack, no_memory, no_start;
static unsigned ends;                   // how often core 1 was given back
static size_t asked;

static const char *refusal;
const char *core1_places_refusal(bool script) {
    (void)script;
    return refusal ? refusal : free_place() == CORE1_PLACES ? "core 1 has no place for another program" : NULL;
}
static bool ending;
bool core1_places_ending(void) { return ending; }
core1_place_t *core1_place_take(const core1_mem_want_t *want) {
    asked = want->arena;
    if (no_stack || no_memory || want->arena > MOST)
        return NULL;
    stack_taken = true;
    unsigned i = free_place();
    CHECK(i < CORE1_PLACES);
    if (i == CORE1_PLACES)
        return NULL;
    cur = i;
    uint8_t *at = arena + cur * MOST;
    memory = (core1_mem_t){ .block = malloc(want->block), .block_len = want->block, .arena = at, .arena_len = want->arena,
                             .aside = calloc(1, want->aside), .aside_len = want->aside };     // zeros, as take_clear() leaves it
    CHECK(want->block < 1024 && want->aside == sizeof(native_aside_t));     // what is large lies in PSRAM
    memset(memory.block, 0xa5, want->block);
    memset(at, 0xa5, want->arena);      // what the last user left
    return &place;
}
static struct { void (*give)(void *of); void *of; } besides[CORE1_PLACES];
void core1_place_beside(core1_place_t *p, void (*give)(void *of), void *of) {
    CHECK(memories[no(p)].block);
    besides[no(p)].give = give;
    besides[no(p)].of = of;
}
const core1_mem_t *core1_place_memory(const core1_place_t *p) { return &memories[no(p)]; }
core1_span_t native_fix_at(void) { return (core1_span_t){ 0x10012340, 0x10012580 }; }
const char *core1_place_start(core1_place_t *p, const core1_place_job_t *j) {
    const core1_place_kind_t *k = j->kind;
    CHECK(p == &place && (!kind || kind == k) && j->id == last_id);
    if (no_start)
        return "core 1 didn't start";
    const core1_regions_t *r = &p->table;
    const uint32_t base = BASE + cur * MOST;
    CHECK(k->patience_s == 1 && k->entry == native_entry && k->program && k->stops_by_cut);
    CHECK_EQ(r->n, 1);                  // its data alone: core 1 makes the rest once the program is loaded
    const box_mem_t *m = &((const native_task_t *)p->arg)->at.mem;
    CHECK(((const native_task_t *)p->arg)->at.apart ? r->at[0].start == base : m->code.start == base && r->at[0].start == m->code.end);
    CHECK_EQ(r->at[0].end, base + memory.arena_len);
    CHECK_EQ(r->may[0], CORE1_MAY_USER | CORE1_MAY_WRITE);
    const load_t *l = &((const native_task_t *)p->arg)->at;
    CHECK(p->frames.start == r->at[0].start && p->frames.end == r->at[0].end);
    CHECK_EQ(((const native_task_t *)p->arg)->cleared, native_first_clear(l));
    kind = k;
    t = p->arg;
    job_of_place = *j;
    p->stop = false;
    p->state = CORE1_RUNNING;
    return NULL;
}
static bool line_said;                  // about refused memory, at the time a program's memory came back
static bool has_line(void);
void core1_place_give(core1_place_t *p) {
    line_said = has_line();
    unsigned n = no(p);
    CHECK(p->state != CORE1_RUNNING && p->state != CORE1_START);
    ends += p->state == CORE1_DONE;
    tasks[n] = NULL;
    p->state = CORE1_IDLE;
    free(memories[n].aside);            // the sanitizer sees who looks at it afterwards
    free(memories[n].block);
    memories[n] = (core1_mem_t){ 0 };
    if (besides[n].give)
        besides[n].give(besides[n].of);
    besides[n].give = NULL;
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (memories[i].block)
            return;
    kind = NULL;
    stack_taken = false;
}
const core1_kind_t *core1_kind(void) { return kind ? &the_places : NULL; }
bool core1_places_on(void) { return kind; }
bool core1_place_running(const core1_place_t *p) { return p->state == CORE1_RUNNING || p->state == CORE1_START; }
uint32_t core1_place_seconds(const core1_place_t *p) { return 5 + no(p); }
uint64_t core1_place_used(const core1_place_t *p) { return 7000 + no(p); }
uint32_t runid_next(void) { return ++last_id; }
static unsigned told;                   // how often core 0 asked for the words
void core1_place_fault_text(const core1_place_t *p, const fault_info_t *f, char *why, size_t cap) {
    CHECK(p->state == CORE1_DONE);      // over, and its memory still there
    told++;
    snprintf(why, cap, "/prog stopped: read of 0x%08x", (unsigned)f->addr);
}
void core1_place_cut_text(const core1_place_t *p, char *why, size_t cap) {
    CHECK(p->state == CORE1_DONE);
    told++;
    snprintf(why, cap, "/prog: stopped");
}
static unsigned news[CORE1_PLACES];     // how often core 0 has told each program's side
void core1_place_news(core1_place_t *p) { news[no(p)]++; }
void core1_place_stop(core1_place_t *p) {
    CHECK(kind);
    p->stop = true;
}

// What core/core1_places.c makes of a job for `ps` and `kill`.
static bool row(unsigned i, core1_row_t *r) {
    unsigned n = 0;
    while (n < CORE1_PLACES && (places[n].state == CORE1_IDLE || i--))
        n++;
    if (n == CORE1_PLACES)
        return false;
    const core1_place_t *p = &places[n];
    r->id = jobs_of_places[n].id;
    r->state = !core1_place_running(p) ? CORE1_ROW_ENDS : p->stop ? CORE1_ROW_STOPPING
               : p->waiting != CORE1_WAIT_NONE ? CORE1_ROW_WAITS : CORE1_ROW_RUNS;
    r->age_s = core1_place_seconds(p);
    r->cpu_us = core1_place_used(p);
    kind->row(jobs_of_places[n].of, r);
    return true;
}
static const char *kill_it(uint32_t id) {
    for (unsigned n = 0; n < CORE1_PLACES; n++)
        if (places[n].state != CORE1_IDLE && jobs_of_places[n].id == id) {
            kind->kill(jobs_of_places[n].of);
            core1_place_stop(&places[n]);
            return NULL;
        }
    return "it has just ended";
}

static void core1_clears(void) {
    memset((void *)(uintptr_t)t->at.mem.data.start, 0, t->at.mem.data.end - t->at.mem.data.start);
    t->stage = NATIVE_READY;
}
static void core1_ends(native_end_t end, int status) {
    t->end = end;
    t->status = status;
    place.state = CORE1_DONE;
}
static void core1_prints(const char *s) {
    for (; *s; s++)
        t->aside->out[t->head++ % NATIVE_OUT] = *s;
}

void native_entry(core1_place_t *p) { (void)p; }  // never called: the test is core 1


// A call of the program's: its answer once core 0 has it, within `passes`.
static openfiles_ans_t call_in(unsigned passes, uint32_t number, uint32_t a0, uint32_t a1, const char *data,
                            uint32_t len) {
    t->req = (openfiles_req_t){ .number = number, .arg = { a0, a1 }, .len = len };
    if (data)
        memcpy(t->aside->data, data, len);
    t->mail = NATIVE_ASKED;
    for (unsigned i = 0; i < passes && t->mail == NATIVE_ASKED; i++)
        native_poll();
    CHECK_EQ(t->mail, NATIVE_ANSWERED);
    t->mail = NATIVE_NO_MAIL;
    return t->ans;
}
static openfiles_ans_t call(uint32_t number, uint32_t a0, uint32_t a1, const char *data) {
    return call_in(1, number, a0, a1, data, data ? (uint32_t)strlen(data) : 0);
}

// --- the shell ---------------------------------------------------------------------------------------

static bool failed;
static bool failed_cut;                 // ... and not by shell_job_failed_whole()
void shell_job_failed(shell_t *s) { failed = true; failed_cut |= !s->job.whole; }

static char said[4096], out[8192];
static bool has_line(void) { return strstr(said, "was refused memory") != NULL; }
static void in_pipeline(void *c) { sh.job.chain = c; }   // before `job` is a macro
static void in_part(shell_sub_t *s) { sh.job.route = s; }
static void as_root(bool on) { sh.job.elevated = on; }
static shell_wait_t *job_wait(void) { return &sh.job.wait; }
static shell_job_fn jobs[CORE1_PLACES];
static void *job_args[CORE1_PLACES];
#define job     jobs[cur]
#define job_arg job_args[cur]
static shell_t *asked_shells[CORE1_PLACES];
static int space = 4096;

static void say(char *to, size_t cap, const char *fmt, va_list ap) {
    size_t n = strlen(to);
    vsnprintf(to + n, cap - n, fmt, ap);
}
void shell_printf(shell_t *s, const char *fmt, ...) {
    (void)s;
    va_list ap;
    va_start(ap, fmt);
    say(said, sizeof said, fmt, ap);
    va_end(ap);
}
static void err_say(const char *buf, size_t len);
void shell_eprintf(shell_t *s, const char *fmt, ...) {
    (void)s;
    char buf[256];                      // what the shell's own takes: SHELL_PRINTF_MAX
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    size_t n = strlen(said);
    snprintf(said + n, sizeof said - n, "%s", buf);
    err_say(buf, strlen(buf));
}
void shell_write(shell_t *s, const char *buf, size_t len) {
    (void)s;
    size_t n = strlen(out);
    if (len < sizeof out - n) {
        memcpy(out + n, buf, len);
        out[n + len] = '\0';
    }
}
int shell_write_space(shell_t *s) { (void)s; return space; }
static int err_space = 4096;        // the terminal's, for messages
static char err_out[4096];
int shell_ewrite_space(shell_t *s) { (void)s; return err_space; }
static void err_say(const char *buf, size_t len) {
    size_t n = strlen(err_out);
    if (len < sizeof err_out - n) {
        memcpy(err_out + n, buf, len);
        err_out[n + len] = '\0';
    }
}
void shell_ewrite(shell_t *s, const char *buf, size_t len) { (void)s; err_say(buf, len); }
static int dropped_rest;
void shell_drop_rest(shell_t *s) { (void)s; dropped_rest++; }
const void *shell_job_owner(shell_t *s) { return &s->cwd; }
void shell_run_job(shell_t *s, shell_job_fn step, void *arg) { (void)s; job = step; job_arg = arg; }

// The shell's question, and a pipe into the line.
static shell_answer_fn questions[CORE1_PLACES];
static void *question_args[CORE1_PLACES];
#define question     questions[cur]
#define question_arg question_args[cur]
static char prompt[128];
static bool prompt_here;                // shell_ask_here(): the program printed it
static const char *piped_in;            // what a pipe gives, a byte string at a time; NULL: nothing yet
static int pipe_over;                    // once that is taken: SHELL_IN_END, SHELL_IN_FAILED or 0
static bool in_pipe, out_pipe, errors_kept, terminal, session_terminal = true, clock_set;
char shell_eof[] = "";
void shell_ask_eof(shell_t *s, const char *p, shell_answer_fn answer, void *arg) {
    asked_shells[cur] = s;
    CHECK(!question);
    question = answer;
    question_arg = arg;
    snprintf(prompt, sizeof prompt, "%s", p);
    prompt_here = false;
}
void shell_ask_here(shell_t *s) { (void)s; prompt_here = true; }
static unsigned question_of(const shell_t *s, shell_answer_fn fn, const void *arg) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (questions[i] == fn && question_args[i] == arg && asked_shells[i] == s)
            return i;
    return CORE1_PLACES;
}
bool shell_question_pending_by(const shell_t *s, shell_answer_fn fn, const void *arg) {
    return question_of(s, fn, arg) < CORE1_PLACES;
}
void shell_question_drop_by(shell_t *s, shell_answer_fn fn, const void *arg) {
    unsigned i = question_of(s, fn, arg);
    CHECK(i < CORE1_PLACES);
    if (i < CORE1_PLACES)
        questions[i] = NULL;
}
void shell_hide_input(shell_t *s) { (void)s; }
void shell_show_input(shell_t *s) { (void)s; }
bool shell_has_terminal(shell_t *s) { (void)s; return terminal; }
bool shell_session_terminal(shell_t *s) { (void)s; return session_terminal; }
bool shell_input_piped(const shell_t *s) { (void)s; return in_pipe; }
bool shell_errors_kept(shell_t *s) { (void)s; return errors_kept; }
bool shell_output_piped(const shell_t *s) { (void)s; return out_pipe; }
unsigned shell_width(shell_t *s) { (void)s; return 40; }
void shell_term_ctl(shell_t *s, const char *seq) { shell_eprintf(s, "%s", seq); }
static const char *worked_in;           // somebody's working directory
const char *rm_cwd_used_by_others(const fs_cred_t *cred, const char *path, const char **who) {
    CHECK(cred);
    *who = "ana";
    return worked_in && !strcmp(worked_in, path) ? "another shell's working directory is in it" : NULL;
}
int shell_read_in(shell_t *s, void *buf, size_t len) {
    (void)s;
    size_t n = piped_in ? strlen(piped_in) : 0;
    if (!n)
        return pipe_over;
    n = n < len ? n : len;
    memcpy(buf, piped_in, n);
    piped_in += n;
    return (int)n;
}
bool shell_input_ready(const shell_t *s) { (void)s; return (piped_in && *piped_in) || pipe_over; }

// The line that the program is the last command of: what the shell does with the others is tests/test_shell_line.c's.
static bool line_screen;                // the others are stepped by the screen
static unsigned line_fed, line_on, line_ended;
static uint64_t line_due = UINT64_MAX;
void shell_line_screen(shell_t *s, bool on) { (void)s; line_screen = on; }
bool shell_line_has_screen(const shell_t *s) { (void)s; return line_screen; }
uint64_t shell_line_feed(shell_t *s, uint32_t *wake_on) { (void)s; CHECK(line_screen); line_fed++; *wake_on |= 2; return line_due; }
static shell_job_fn line_job;           // the program's own, which the line steps again
static void *line_arg;
bool shell_line_goes_on(shell_t *s, bool cancel) {
    line_screen = false;
    if (cancel) {
        line_ended++;
        line_job(s, line_arg, true);
        return false;
    }
    line_on++;
    job = line_job;
    job_arg = line_arg;
    return true;
}
bool timesync_clock_set(void) { return clock_set; }

// The full screen: a host with one view, as edit/fshost.c steps it.
static struct {
    fshost_t *h;
    const fsview_ops_t *ops;            // NULL: not running
    void *self;
    screen_t *scr;
    bool closing;
    fshost_then_fn then;
    void *then_arg;
} hosts[CORE1_PLACES];
#define fs hosts[cur]                   // that of the program a test looks at
static bool no_host;
static unsigned sizes_asked;

fshost_t *fshost_new(void) {
    if (no_host)
        return NULL;
    memset(&fs, 0, sizeof fs);
    return fs.h = calloc(1, sizeof(fshost_t));
}
void fshost_discard(fshost_t *h) { free(h); }
void fshost_then(fshost_t *h, fshost_then_fn then, void *arg) { (void)h; fs.then = then; fs.then_arg = arg; }
void fshost_run(fshost_t *h, shell_t *s, const fsview_ops_t *ops, void *self, screen_t *scr, prompt_t *line) {
    (void)h, (void)s, (void)line;
    fs.ops = ops;
    fs.self = self;
    fs.scr = scr;
    job = NULL;
}
void fshost_close(fshost_t *h, int result) { (void)h, (void)result; fs.closing = true; }
void fshost_ask_size(fshost_t *h) { (void)h; sizes_asked++; }
static bool pass_full;
static unsigned input_drops;
static uint32_t input_lost;
void fshost_pass_full(fshost_t *h) { (void)h; pass_full = true; }
void fshost_drop_input(fshost_t *h, uint32_t n, bool rest) { (void)h; input_drops += rest; input_lost = n; }
static uint32_t wake_on;
void fshost_wake_on(fshost_t *h, uint32_t classes) { (void)h; wake_on |= classes; }
void fshost_say(fshost_t *h, bool bad, const char *fmt, ...) {
    (void)h, (void)bad;
    size_t n = strlen(said);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
}

static void screen_ends(bool cancel) {
    const fsview_ops_t *ops = fs.ops;
    fshost_then_fn then = fs.then;
    void *arg = fs.then_arg;
    ops->stop(fs.h, fs.self, cancel);
    ops->free(fs.self);
    free(fs.h);
    memset(&fs, 0, sizeof fs);
    then(&sh, arg, cancel);
}
// A pass of the view; false once it has closed.
static bool view(void) {
    if (!fs.closing)
        fs.ops->step(fs.h, fs.self);
    if (fs.closing)
        screen_ends(false);
    return fs.ops;
}
static void key(int k) { fs.ops->key(fs.h, fs.self, k); }
static bool row_has(int r, const char *what) {
    static char row[SCREEN_ROW_BYTES];
    row[fs.scr->render(fs.scr->ctx, r, row)] = '\0';
    return strstr(row, what);
}

static bool job_steps;                  // the shell says whose line it is only then
static bool step(bool cancel) {
    if (!job)
        return false;
    job_steps = true;
    bool more = job(&sh, job_arg, cancel);
    job_steps = false;
    if (!more)
        job = NULL;
    return more;
}

// --- the rest ----------------------------------------------------------------------------------------

// A program's line: what the shell does with one is tests/test_shell_line.c's. Here it runs for `line_passes` steps and gives
// `line_gives`, and core 0's side may never step one of a shell that isn't in its screen's step, nor leave one.
const char shell_capture_no_memory[] = "not enough free memory for its output";
static shell_t *line_of;                // whose line runs
static unsigned line_passes, lines_begun, lines_cut;
static const char *line_gives, *line_no, *line_gone, *line_says;
static bool line_fails, line_kills, line_forgets;
static progrun_t *line_frees;           // freed inside the shell's step for it
static const char *line_is;             // the program's line as the shell got it: where it lies
static char line_was[SHELL_LINE_MAX + 1];
static size_t line_cap;
static uint32_t kills;
const char *shell_program_line_start(shell_t *s, char *line, size_t size, size_t cap, char *says, size_t room) {
    CHECK(!line_of && size == SHELL_LINE_MAX + 1);
    snprintf(says, room, "%s", line_says ? line_says : "");
    if (line_no)
        return line_no;
    lines_begun++;
    line_of = s;
    line_is = line;
    snprintf(line_was, sizeof line_was, "%s", line);
    line_cap = cap;
    return NULL;
}
shell_capture_t shell_program_line_feed(shell_t *s, bool cancel, char **text, size_t *len, bool *f, const char **why) {
    CHECK(line_of == s && !strcmp(line_is, line_was));      // SOS's own copy, still there
    *text = NULL;
    *len = 0;
    *why = NULL;
    *f = line_fails;
    if (line_frees) {
        progrun_free(line_frees);
        line_frees = NULL;
        CHECK(line_of == s && !strcmp(line_is, line_was));
    }
    if (cancel) {
        line_of = NULL;
        lines_cut++;
        return SHELL_CAPTURE_GONE;
    }
    if (line_kills)
        kill_it(kills);
    if (line_forgets) {                 // its program's record goes under this step
        line_forgets = false;
        native_forget(s);
        CHECK(line_of == s && !strcmp(line_is, line_was));
    }
    if (line_passes) {
        line_passes--;
        return SHELL_CAPTURE_MORE;
    }
    line_of = NULL;
    *why = line_gone;
    if (line_gone)
        return SHELL_CAPTURE_GONE;
    *len = strlen(line_gives) < line_cap ? strlen(line_gives) : line_cap;
    *text = heap_alloc(HEAP_EDIT, *len + 1);
    memcpy(*text, line_gives, *len);
    return SHELL_CAPTURE_DONE;
}

// One that goes through: touched only in the step of its program's job, and gone from the shell's list when it is over.
static shell_through_t *through;
static unsigned throughs, through_passes, through_cut, through_left;
static const char *through_no;
static shell_sub_result_t through_is = SHELL_SUB_DONE;
static char through_line[SHELL_LINE_MAX + 1], through_cwd[64];
static bool through_kills, through_exits;
bool shell_through_start(shell_t *s, shell_through_t *l, const char *line, const char *cwd, shell_sub_result_t *r, const char **why) {
    CHECK(job_steps && s == &sh && !through);
    snprintf(through_line, sizeof through_line, "%s", line);
    snprintf(through_cwd, sizeof through_cwd, "%s", cwd);
    *why = through_no;
    *r = through_no ? SHELL_SUB_FAILED : through_passes ? SHELL_SUB_RUNS : through_is;
    throughs += !through_no;
    through = *r == SHELL_SUB_RUNS ? l : NULL;
    return !through_no;
}
shell_sub_result_t shell_through_step(shell_t *s, shell_through_t *l, bool cancel) {
    CHECK(job_steps && s == &sh && through == l);
    if (through_kills)
        kill_it(last_id);
    if (through_exits && !cancel)           // core 1 doesn't wait for the line's step
        core1_ends(NATIVE_EXITED, 0);
    if (cancel) {
        through_cut++;
        through = NULL;
        return SHELL_SUB_FAILED;
    }
    if (through_passes && --through_passes)
        return SHELL_SUB_RUNS;
    through = NULL;
    return through_is;
}
void shell_through_forget(shell_through_t *l) {
    CHECK(through == l);
    through_left++;
    through = NULL;
}

static uint64_t now = 1000000;
static meter_id_t metered;              // the meter entered now
static unsigned entered;                // how often the line's was
meter_id_t meter_enter(meter_id_t id, uint64_t at) {
    (void)at;
    meter_id_t was = metered;
    if (id)                             // 0 changes nothing
        metered = id;
    entered += id == 7;
    return was;
}
void meter_leave(meter_id_t was, uint64_t at) { (void)at; metered = was; }
static meter_memory_t used_most;
static unsigned n_used;
void meter_memory(meter_id_t id, const meter_memory_t *m) { CHECK(id == metered || id == 0 || id == 7); used_most = *m; n_used++; }
static bool gate_shut, chip_open, no_cred;
static uint32_t tick;                   // what each look at the clock takes
uint64_t time_us_64(void) {
    static uint64_t last;               // a pass that waits for a clock that stands would never end: it fails instead
    static unsigned stands;
    now += tick;
    stands = now == last ? stands + 1 : 0;
    last = now;
    if (stands > 20000000) {
        fprintf(stderr, "test_native_host: a pass of core 0 doesn't end\n");
        abort();
    }
    return now;
}
void core0_turn(void) {}
static uint32_t woken;
void loop_wake(uint32_t classes) { woken |= classes; }
static bool (*following)(uint64_t at);  // what the programs do while core 0 looks for a next request; false: the loop is wanted
bool loop_wanted(uint32_t own, uint64_t at) {
    CHECK_EQ(own, WAKE_FILE_CALL);
    return !following || !following(at);
}
static bool from_outside;
bool loop_woken_by(uint32_t classes) { CHECK_EQ(classes, WAKE_OUTSIDE); return from_outside; }
void loop_take(uint32_t classes) { woken &= ~classes; }
static unsigned rests;
void loop_rest_follows(void) { rests++; }
static uint64_t due_at;
static bool in_loop;                    // main_loop(): what a pass asks for counts as on a board, the earliest
void loop_due(uint64_t at) { due_at = in_loop && due_at < at ? due_at : at; }
void loop_due_now(void) {
    if (in_loop)
        due_at = 0;
}
static char logged[256];
static char log_all[2048];               // each as the log keeps it: cut behind the time and "warning: "
void log_msg(int pri, const char *fmt, ...) {
    (void)pri;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof logged, fmt, ap);
    va_end(ap);
    size_t n = strlen(log_all);
    snprintf(log_all + n, sizeof log_all - n, "%.139s\n", logged);
}
static char recorded[4][256];           // the changes to protected paths
static unsigned records;
static int recorded_as = -1;
void shell_log_change_as(const shell_t *s, uint16_t uid, const char *fmt, ...) {
    recorded_as = uid;
    CHECK(s == &sh || !s);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(recorded[records < 4 ? records : 3], sizeof recorded[0], fmt, ap);
    records++;
    va_end(ap);
}
void shell_by_as(const shell_t *s, uint16_t uid, char *to, size_t len) {
    CHECK(s == &sh);
    snprintf(to, len, "%s%s on the console", s->login_user, uid ? "" : " as root");
}
bool box_chip_ok(shell_t *s) { (void)s; return !chip_open; }
bool script_may_control(const shell_t *s, uint16_t starter) { return !s->login_uid || s->login_uid == starter; }
uint16_t program_uid(const shell_t *s) { return s->login_uid; }
static fs_cred_t own;                   // the record of who started the last one
const fs_cred_t *files_cred_own(uint16_t uid) {
    own = uid ? FS_USER : FS_ROOT;
    own.uid = uid;
    return no_cred ? NULL : &own;
}
const fs_cred_t *files_cred_of(uint16_t uid) {
    static fs_cred_t of;
    of = FS_USER;
    of.uid = uid;
    return &of;
}
void files_home_dir(uint16_t uid, const char *name, char *to, size_t cap) {
    snprintf(to, cap, uid ? "/home/%s" : "/%s", name);
}
static bool scheduled;
bool cron_refuses(const shell_t *s, const char *path) { (void)s; return scheduled && !strcmp(path, "/prog"); }
bool files_warn_untrusted(shell_t *s, const char *cmd, const char *path) { (void)s, (void)cmd, (void)path; return false; }
static const stage_gate_t gate = { "native", "/sys/bin/native", 0700 };
const stage_gate_t *stage_gate_find(const char *name) { return strcmp(name, "native") ? NULL : &gate; }
bool stage_gate_allows(const fs_cred_t *who, const stage_gate_t *g, fs_err_t *why) {
    (void)g;
    CHECK_EQ(who->uid, sh.login_uid);         // asked for who typed it, not for whom it runs as
    *why = FS_OK;
    return !gate_shut;
}

// The person answers: a line, shell_eof, or NULL for Ctrl-C.
static void person(const char *line) {
    char text[SHELL_LINE_MAX];
    CHECK(question != NULL);
    if (!question)
        abort();
    shell_answer_fn fn = question;
    question = NULL;
    if (line && line != shell_eof)
        snprintf(text, sizeof text, "%s", line);
    fn(&sh, !line ? NULL : line == shell_eof ? shell_eof : text, question_arg);
}

// The program reads file 0, up to `most` bytes: core 0 has the request.
static void reads(uint32_t most) {
    t->req = (openfiles_req_t){ .number = SOS_CALL_READ, .arg = { 0, most } };
    t->mail = NATIVE_ASKED;
    native_poll();
}

static bool got(const char *want) {
    bool same = t->mail == NATIVE_ANSWERED && t->ans.value == (int32_t)strlen(want) &&
                t->ans.len == strlen(want) && !memcmp(t->aside->data, want, strlen(want));
    t->mail = NATIVE_NO_MAIL;
    return same;
}

// --- helpers -----------------------------------------------------------------------------------------

static uint8_t file[16384];
static size_t file_len;

// The chip's SHA-256 block, which one at a time has.
static bool chip_hash, chip_busy;
static wc_Sha256 chip_sha;
bool sha256hw_begin(void) {
    if (chip_hash || chip_busy)
        return false;
    chip_hash = true;
    CHECK_EQ(wc_InitSha256(&chip_sha), 0);
    return true;
}
void sha256hw_update(const uint8_t *data, size_t len) {
    CHECK(chip_hash && !wc_Sha256Update(&chip_sha, data, (word32)len));
}
void sha256hw_finish(uint8_t o[SHA256HW_DIGEST]) {
    CHECK(chip_hash && !wc_Sha256Final(&chip_sha, o));
    chip_hash = false;
}
void sha256hw_abort(void) { chip_hash = false; }
// The SRAM that is free, as core/heap.c would say, and what each step of a start was given to read into.
static size_t sram_free = SIZE_MAX;
size_t heap_free(void) { return sram_free; }
static uint32_t room_is;    // room_is: so much of it only, 0: all
static unsigned steps_large, steps_small, later_large;
codeload_step_t __real_codeload_step(codeload_t *c, const load_t *l, uint8_t *buf, uint32_t room, bool cleared, uint64_t at, uint64_t *due, const char **why);
codeload_step_t __wrap_codeload_step(codeload_t *c, const load_t *l, uint8_t *buf, uint32_t room, bool cleared, uint64_t at, uint64_t *due, const char **why);
codeload_step_t __wrap_codeload_step(codeload_t *c, const load_t *l, uint8_t *buf, uint32_t room, bool cleared, uint64_t at, uint64_t *due, const char **why) {
    CHECK(room == 4096 || room == 8192);
    CHECK_EQ(heap_tag_used_in(HEAP_NATIVE, HEAP_POOL_SRAM) >= 8192, room == 8192);      // it is there, and only then
    bool beside = false;                // the buffer and its size belong together: the one beside a program's memory has 4 KB
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        beside = beside || (tasks[i] && buf == tasks[i]->aside->data);
    CHECK_EQ(beside, room == 4096);
    memset(buf, 0xa5, room);            // nobody counts on what an earlier step left
    codeload_step_t is = __real_codeload_step(c, l, buf, room_is && room_is < room ? room_is : room, cleared, at, due, why);
    *(room == 8192 ? &steps_large : &steps_small) += 1;
    later_large += is == CODELOAD_LATER && room == 8192;
    return is;
}
static bool no_hash;
bool __real_filehash_begin(filehash_t *h);
bool __wrap_filehash_begin(filehash_t *h);
bool __wrap_filehash_begin(filehash_t *h) { return !no_hash && __real_filehash_begin(h); }
_Noreturn void parts_broken(void) {
    puts("parts_broken()");
    abort();
}

static void fresh(void) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    char path[512];
    snprintf(path, sizeof path, "%s/tables.elf", NATIVE_DATA);
    FILE *f = fopen(path, "rb");
    if (!f)
        abort();
    file_len = fread(file, 1, sizeof file, f);
    fclose(f);
    CHECK_EQ(fs_mem_put("/prog", file, file_len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/prog", 0755), FS_OK);
    memset(&sh, 0, sizeof sh);
    memset(&other, 0, sizeof other);
    static const shell_io_t person;
    sh.io = &person;
    sh.login_uid = 1000;
    strcpy(sh.login_user, "ann");
    strcpy(sh.cwd, "/");
    other.login_uid = 1001;
    no_stack = no_memory = no_start = gate_shut = chip_open = no_cred = failed = false;
    said[0] = out[0] = '\0';
    refusal = NULL;
    ending = false;
    cur = 0;
    ends = 0;
    space = 4096;
    question = NULL;
    piped_in = NULL;
    pipe_over = 0;
    in_pipe = out_pipe = errors_kept = false;
    terminal = clock_set = true;
    tick = 20000;                       // a pass loads one part, so the tests see each
}

#if CODECOPY
// --- the flash: the area where programs see it on a board -----------------------------------------------------------------

// The chip's side. What programs see is the same memory once more, at the window's address: nothing before the window is set, and
// with the translation lost other bytes.
static uint8_t *flash;
static int flash_fd;
static enum { UNSET, RIGHT, LOST } window;
static uint32_t losses;
static void show(int as) {
    void *at = (void *)(uintptr_t)CODEFLASH_WINDOW;
    if (mmap(at, CODEAREA_BYTES, as == UNSET ? PROT_NONE : PROT_READ, MAP_SHARED | MAP_FIXED, flash_fd, as == LOST ? 4096 : 0) != at)
        abort();
    window = as;
}
static unsigned erases;
static bool no_program, trial;          // a sector doesn't take; new firmware is on trial
bool flashop_holding(void) { return trial; }
static uint64_t erased_at;
static bool f_erase(void *c, uint32_t at) {
    (void)c;
    CHECK(!in_loop || now - erased_at >= 1000000);
    erased_at = now;
    erases++;
    memset(flash + at, 0xff, CODEAREA_SECTOR);
    return true;
}
static bool f_program(void *c, uint32_t at, const uint8_t *from, uint32_t n) {
    (void)c;
    while (n-- && !no_program)
        flash[at++] &= *from++;
    return true;
}
static void f_read(void *c, uint32_t at, uint8_t *to, uint32_t n) { (void)c; memcpy(to, flash + at, n); }
const codearea_flash_t codeflash_chip = { f_erase, f_program, f_read, NULL };
uint32_t codeflash_map(void) {
    losses += window == LOST;
    if (window != RIGHT)
        show(RIGHT);
    return losses;
}

static uint64_t flash_ms = 1000000;
static void flash_work(void) {
    static uint8_t buf[CODEAREA_SECTOR];
    codearea_rest(codecopy_area(), false);
    for (uint64_t due; codearea_step(codecopy_area(), flash_ms, buf, &due);)
        flash_ms = due;
}
static void of_part(void *of, uint32_t from, uint8_t *to, uint32_t n) {
    memcpy(to, (const uint8_t *)(uintptr_t)(((const part_t *)of)->at + from), n);
}
// A copy of each part that is ready and has none, as the writer will make them. How many.
static unsigned copy_all(void) {
    unsigned n = 0;
    part_t *p;
    for (unsigned i = 0; codecopy_area() && (p = parts_at(i)); i++) {
        codearea_new_t w = { .file_len = p->file_len, .at = p->at % CODEAREA_UNIT, .code = p->code, .name = "x", .source = of_part, .ctx = p };
        if (!p->ready || p->at < POOL)
            continue;
        memcpy(w.hash, p->hash, sizeof w.hash);
        n += codearea_write(codecopy_area(), &w);
        flash_work();
    }
    return n;
}
static unsigned copies_in(codearea_state_t state) {
    unsigned n = 0;
    const codearea_copy_t *c;
    for (unsigned i = 0; codecopy_area() && (c = codearea_list(codecopy_area(), i)); i++)
        n += c->state == state;
    return n;
}
// Nobody uses a copy, and the list in RAM is given back.
static void no_copy_used(void) {
    const codearea_copy_t *c;
    for (unsigned i = 0; codecopy_area() && (c = codearea_list(codecopy_area(), i)); i++)
        CHECK_EQ(c->users, 0);
    codecopy_forget();
}
static void flash_fresh(void) {
    codecopy_rest(true);                // the writer: most tests make their copies themselves
    no_program = trial = false;
    memset(flash, 0xff, CODEAREA_BYTES);
    show(UNSET);
}
#else
static void no_copy_used(void) { }
static void flash_fresh(void) { }
static unsigned copy_all(void) { return 0; }
#endif

static void nothing_held(void) {
    no_copy_used();
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        CHECK(!questions[i] && !memories[i].block);
    CHECK(!kind && !stack_taken);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK_EQ(holds_out, 0);
    CHECK_EQ(heap_tag_used_in(HEAP_NATIVE, HEAP_POOL_SRAM), 0);
    CHECK_EQ(heap_tag_used_in(HEAP_NATIVE, HEAP_POOL_PSRAM), 0);
    CHECK(!parts_at(0) && !chip_hash && psheap_check());
    CHECK(!native_stop_user(1000));
}

static sos_config_t conf;
const sos_config_t *settings(void) { return &conf; }
static const char *unread;             // why the settings can't be read
const char *settings_unread(unsigned id) { CHECK_EQ(id, SETREC_SYSTEM); return unread; }

static void native(const char *line) {
    static char words[8192];
    static char *argv[NATIVE_WORDS + 8];
    int argc = 0;
    snprintf(words, sizeof words, "%s", line);
    for (char *w = strtok(words, " "); w && argc < NATIVE_WORDS + 8; w = strtok(NULL, " "))
        argv[argc++] = w;
    said[0] = '\0';
    failed = false;
    native_command(&sh, argc, argv);
}

static void polls(unsigned n) {
    while (n--)
        native_poll();
}

static void loaded(void) {
    core1_clears();
    unsigned n = 0;
    for (; t->stage != NATIVE_LOADED && n < 1000; n++)
        native_poll();
    tick = 0;
    CHECK(t->stage == NATIVE_LOADED);
    CHECK_EQ(t->mail, NATIVE_NO_MAIL);  // nothing is answered that this one didn't ask
}

// --- tests -------------------------------------------------------------------------------------------

static void one_run(void) {
    fresh();
    native("native -m 256K prog one two");
    CHECK(t && job && !failed);
    CHECK_EQ(asked, 256 * 1024);
    CHECK_EQ(fs_mem_open_files(), 1);
    polls(5);                           // core 1 hasn't cleared it yet: nothing is put in
    CHECK_EQ(arena[0], 0xa5);
    loaded();
    CHECK_EQ(fs_mem_open_files(), 0);
    // Every byte is the file's, the arguments' or zero.
    static uint8_t want[256 * 1024];
    const load_t *l = &t->at;
    memset(want, 0, sizeof want);
    for (int i = 0; i < LOAD_PIECES; i++)
        memcpy(want + (l->piece[i].to - BASE), file + l->piece[i].from, l->piece[i].len);
    CHECK(!memcmp(want, arena, l->stack_top - BASE));
    // The arguments.
    CHECK_EQ(t->argc, 3);
    CHECK_EQ(t->argv, l->stack_top);
    const char *const words[] = { "prog", "one", "two", NULL, "USER=ann", "PWD=/", "HOME=/home/ann",
                                  conf.tz_name[0] ? "TZ=PST8PDT,M3.2.0,M11.1.0" : NULL, NULL };
    CHECK_EQ(t->envp, t->argv + 16);
    for (uint32_t i = 0; i < (conf.tz_name[0] ? 9 : 8); i++) {
        uint32_t at;
        memcpy(&at, arena + (t->argv - BASE) + 4 * i, 4);
        CHECK(words[i] ? at >= l->stack_top && at < l->mem.data.end && !strcmp((char *)arena + (at - BASE), words[i])
                       : !at);
    }
    core1_prints("hello\n");
    CHECK(step(false));
    CHECK(!strcmp(out, "hello\n"));
    core1_prints("bye\n");
    core1_ends(NATIVE_EXITED, 0);
    polls(3);                           // the shell's job collects it, not the loop
    CHECK_EQ(ends, 0);
    CHECK(!step(false));
    CHECK(!strcmp(out, "hello\nbye\n"));
    CHECK(!failed && !said[0]);
    CHECK_EQ(ends, 1);
    nothing_held();
}

// `kill`, for the first or last program there is.
static void kill_first(void) {
    core1_row_t r;
    CHECK(row(0, &r) && !kill_it(r.id));
}
static void kill_last(void) {
    core1_row_t r;
    unsigned n = 0;
    while (row(n, &r))
        n++;
    CHECK(n && row(n - 1, &r) && !kill_it(r.id));
}

TEST(a_run) {
    one_run();
    one_run();                          // and again: as clean as the first
    strcpy(conf.tz_rule, "PST8PDT,M3.2.0,M11.1.0");
    one_run();                          // a rule without a name isn't a zone
    strcpy(conf.tz_name, "America/Los_Angeles");
    one_run();
    memset(&conf, 0, sizeof conf);
}

static uint32_t note_at(void) {         // SOS's note in `file`
    for (uint32_t at = 0; at + 28 <= file_len; at += 4)
        if (!memcmp(file + at, "\4\0\0\0\14\0\0\0\1\0\0\0SOS", 16))
            return at;
    abort();
}

static void more_tables(uint32_t n) {   // variables that are 0 at the start: nothing of them is in the file
    for (uint32_t at = 52; at < 52 + 32u * file[44]; at += 32)
        if (file[at] == 1 && (file[at + 24] & 2)) {
            uint32_t takes;
            memcpy(&takes, file + at + 20, 4);
            takes += n;
            memcpy(file + at + 20, &takes, 4);
        }
}

static void wish(uint32_t heap) {       // the note's field: `cc -heap-size=N`
    memcpy(file + note_at() + 20, &heap, 4);
    CHECK_EQ(fs_mem_put("/prog", file, file_len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/prog", 0755), FS_OK);
}

// The arena of `file` with 1 MB of heap: what it gets if it doesn't say.
static uint32_t usual(void) { return load_wish(file, file + note_at(), file_len, 1u << 20, NATIVE_ARGS_MAX, 8u << 20); }

static uint32_t heap_room(const native_task_t *of) { return of->at.stack_low - of->at.heap; }

// One that doesn't say gets 1 MB of heap, as if it had said that; what its variables take comes on top.
TEST(memory_of_one_that_does_not_say) {
    static const struct { uint32_t heap, tables; } S[] = {
        { 0, 0 }, { 1u << 20, 0 }, { (1u << 20) - 4096, 0 }, { (1u << 20) + 4096, 0 }, { 0, 2u << 20 },
    };
    size_t got[sizeof S / sizeof *S];
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        fresh();
        more_tables(S[i].tables);
        wish(S[i].heap);
        native("native /prog");
        CHECK(t != NULL);
        got[i] = asked;
        uint32_t heap = S[i].heap ? S[i].heap : 1u << 20;
        CHECK(heap_room(t) >= heap && heap_room(t) < heap + 16384);
        loaded();
        core1_ends(NATIVE_EXITED, 0);
        CHECK(!step(false) && !failed);
        nothing_held();
    }
    CHECK_EQ(got[1], got[0]);
    CHECK_EQ(got[2], got[0] - 4096);
    CHECK_EQ(got[3], got[0] + 4096);
    CHECK_EQ(got[4], got[0] + (2u << 20));
    fresh();                            // tables that no board has room for
    more_tables(9u << 20);
    wish(0);
    native("native /prog");
    CHECK_EQ(asked, 8 * 1024 * 1024);
    CHECK(failed && strstr(said, "not enough memory"));
    nothing_held();
}

TEST(memory_a_program_asks_for) {
    static const struct { uint32_t heap; const char *line; uint32_t from, to; } S[] = {
        { 3u << 20, "native /prog", 3u << 20, (3u << 20) + 100000 }, { 1000, "native /prog", 32 * 1024, 100000 },
        { 0, "native /prog", 1u << 20, (1u << 20) + 100000 },  // it doesn't say
        { 3u << 20, "native -m 256K /prog", 256 * 1024, 256 * 1024 },   // `-m` has the last word
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        fresh();
        wish(S[i].heap);
        native(S[i].line);
        CHECK(t != NULL);
        CHECK_EQ(asked < S[i].from ? asked : S[i].from, S[i].from);
        CHECK_EQ(asked > S[i].to ? asked : S[i].to, S[i].to);
        loaded();
        core1_ends(NATIVE_EXITED, 0);
        CHECK(!step(false) && !failed);
        nothing_held();
    }
    fresh();                            // more than the board has
    wish(0xFFFFFFFE);
    native("native /prog");
    CHECK_EQ(asked, 8 * 1024 * 1024);
    CHECK(failed && strstr(said, "not enough memory"));
    nothing_held();
}

// Loading takes a pass's share of time, no more, and all of it is `time`'s of the program's line.
TEST(loads_in_shares) {
    unsigned passes[2];
    for (int slow = 0; slow < 2; slow++) {
        fresh();
        metered = 7;                    // `time native /prog`, or a line of a script under `time`
        native("native /prog");
        metered = 0;
        entered = 0;
        core1_clears();
        tick = slow ? 15000 : 0;
        for (passes[slow] = 0; t->stage != NATIVE_LOADED && passes[slow] < 1000; passes[slow]++)
            native_poll();
        CHECK(t->stage == NATIVE_LOADED);
        CHECK_EQ(entered, passes[slow]);
        CHECK_EQ(metered, 0);
        tick = 0;
        core1_ends(NATIVE_EXITED, 0);
        CHECK(!step(false));
        nothing_held();
    }
    CHECK(passes[0] == 1 && passes[1] > 1);
}

static uint64_t read_from;
static unsigned read_calls, read_ends, read_across, read_block = 4096;

static fs_err_t seek_seen(fs_file_store_t *f, uint64_t pos) {
    read_from = pos;
    return fs_mem_backend.seek(f, pos);
}
static fs_err_t read_seen(fs_file_store_t *f, void *buf, size_t n, size_t *got) {
    read_calls++;
    read_ends += (read_from + n) % read_block == 0;
    read_across += n && read_from / read_block != (read_from + n - 1) / read_block;
    return fs_mem_backend.read(f, buf, n, got);
}

// No read of the program goes across a multiple of what is read at once, which would be more card commands: its
// parts begin anywhere in the file.
static void block_by_block(unsigned block) {
    fresh();
    read_block = block;
    sram_free = block == 8192 ? SIZE_MAX : 0;
    native("native /prog");
    load_piece_t data = { 0 };
    unsigned n = 0;
    for (unsigned i = 0; i < LOAD_PIECES; i++)
        if (t->at.piece[i].len)
            data = t->at.piece[n = i];
    loaded();
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!step(false));
    uint32_t more = 10000;              // the same program with longer data
    size_t end = data.from + data.len;
    CHECK(end < file_len && file_len + more <= sizeof file);
    memmove(file + end + more, file + end, file_len - end);
    memset(file + end, 0, more);
    file_len += more;
    data.len += more;
    for (uint32_t at = 52; at < 52 + 32u * file[44]; at += 32) {
        uint32_t s[8];                  // type, place in the file, address, -, bytes in the file, in memory
        memcpy(s, file + at, sizeof s);
        if (s[0] == 1 && s[1] == data.from) {
            s[4] += more;
            s[5] += more;
            memcpy(file + at, s, sizeof s);
        }
    }
    CHECK_EQ(fs_mem_put("/prog", file, file_len), FS_OK);
    fs_backend_t seen = fs_mem_backend;
    seen.read = read_seen;
    seen.seek = seek_seen;
    fs_init(&seen);
    read_calls = read_ends = read_across = 0;
    native("native /prog");
    CHECK(t->at.piece[n].from % 4096 && t->at.piece[n].len == data.len);
    loaded();
    CHECK_EQ(read_across, 0);
    CHECK(read_ends > 0);
    CHECK(read_calls <= 2 + LOAD_PIECES + file_len / block);    // two for the header, one per part and block
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!step(false));
    nothing_held();
    sram_free = SIZE_MAX;
}
TEST(loads_block_by_block) {
    block_by_block(4096);
    block_by_block(8192);
}

static void elf(const char *name) {     // in place of the program fresh() put there
    char path[512];
    snprintf(path, sizeof path, "%s/%s", NATIVE_DATA, name);
    FILE *f = fopen(path, "rb");
    if (!f)
        abort();
    file_len = fread(file, 1, sizeof file, f);
    fclose(f);
    CHECK_EQ(fs_mem_put("/prog", file, file_len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/prog", 0755), FS_OK);
}

// An ELF file (docs/design/program-file.md): what isn't of the file is zero, also between its parts.
TEST(an_elf_file) {
    for (int far = 0; far < 2; far++) {
        fresh();
        elf("tables.elf");
        uint32_t data = 0;
        for (uint32_t at = 52; at < 52 + 32u * file[44]; at += 32)
            if (file[at] == 1)
                data = at;              // the last PT_LOAD
        CHECK(data);
        uint32_t gap = far == 1 ? 0x8000 : 0;  // its data, further away: a hole in the code region
        uint32_t v;
        memcpy(&v, file + data + 8, 4);
        v += gap;
        memcpy(file + data + 8, &v, 4);
        for (uint32_t at = 52; at < 52 + 32u * file[44]; at += 32)
            if (file[at] == 2)       // no relocations: it isn't run
                memset(file + at, 0, 32);
        CHECK_EQ(fs_mem_put("/prog", file, file_len), FS_OK);
        native("native -m 256K /prog one two");
        CHECK(t && !failed);
        const load_t *l = &t->at;
        uint8_t *mem = (uint8_t *)(uintptr_t)l->mem.code.start;
        uint32_t n = l->mem.data.end - l->mem.code.start;
        CHECK_EQ(n, 256 * 1024);
        memset(mem, 0xa5, n);
        loaded();
        uint8_t *want = calloc(1, n);
        if (!want)
            abort();
        for (int i = 0; i < LOAD_PIECES; i++)
            memcpy(want + (l->piece[i].to - l->mem.code.start), file + l->piece[i].from, l->piece[i].len);
        for (uint32_t i = 0; i < n; i++)
            if (i < l->stack_top - l->mem.code.start && mem[i] != want[i]) {
                CHECK_EQ(i, n);
                break;
            }
        free(want);
        core1_ends(NATIVE_EXITED, 0);
        CHECK(!step(false));
        nothing_held();
    }
    // Refused, with the reason; and each read that can fail.
    fresh();
    elf("tables.elf");
    file[note_at()] = 5;
    CHECK_EQ(fs_mem_put("/prog", file, file_len), FS_OK);
    native("native /prog");
    CHECK(failed && strstr(said, "isn't built for SOS"));
    nothing_held();
    for (unsigned i = 1; i <= 2; i++) {
        fresh();
        elf("hello.elf");
        fs_mem_fail(FS_MEM_READ, i, FS_IO);
        native("native /prog");
        CHECK(failed && strstr(said, "can't be read"));
        nothing_held();
    }
    static const char *const not_one[][2] = { { "", "not a program file" }, { "\177ELF", "not a program file" },
                                            { "YAFF\x06", "in an old format: build or install it again" } };
    for (unsigned i = 0; i < 3; i++) {
        fresh();
        CHECK_EQ(fs_mem_put("/prog", not_one[i][0], strlen(not_one[i][0])), FS_OK);
        native("native /prog");
        CHECK(failed && strstr(said, not_one[i][1]));
        nothing_held();
    }
}

TEST(how_it_ends) {
    static const struct { native_end_t end; int status; const char *says; } S[] = {
        { NATIVE_EXITED, 3, "" }, { NATIVE_STOPPED, 0, "native: /prog: stopped\n" },
        { NATIVE_DAMAGED, 0, "native: /prog: the program file is damaged\n" },
        { NATIVE_NOT_OUR_TWO, 0, "native: /prog: the program is in two parts (FDPIC), but SOS's compiler didn't make it\n" },
        { NATIVE_BAD_STACK, 0, "native: /prog: a call from a stack that isn't its own\n" },
        { NATIVE_BAD_CHIP, 0, "native: /prog: core 1's security settings aren't as SOS expects: not started\n" },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        fresh();
        native("native /prog");
        CHECK_EQ(asked, usual());
        loaded();
        core1_ends(S[i].end, S[i].status);
        CHECK(!step(false));
        CHECK(failed && !strcmp(said, S[i].says));
        nothing_held();
    }
    fresh();                            // stopped without having made a call: as any other stop
    native("native /prog");
    loaded();
    kind->cut(job_of_place.of, "/prog: stopped");
    place.state = CORE1_DONE;
    CHECK(!step(false));
    CHECK(failed && !strcmp(said, "native: /prog: stopped\n"));
    nothing_held();
    fresh();                            // cut off by a fault
    native("native /prog");
    loaded();
    kind->cut(job_of_place.of, "/prog stopped: read of 0x20000000");
    place.state = CORE1_DONE;
    CHECK(!step(false));
    CHECK(failed && !strcmp(said, "native: /prog stopped: read of 0x20000000\n"));
    nothing_held();
    // Its runner says so instead, and core 1 goes on. Once, whoever looks first; and also with nobody there to read it.
    for (int how = 0; how < 6; how++) {
        fresh();
        native("native /prog");
        loaded();
        t->fault = (fault_info_t){ .addr = 0x20000000, .program = true };
        core1_prints("before\n");
        told = 0;
        core1_ends(how % 2 ? NATIVE_CUT : NATIVE_FAULTED, 0);
        if (how / 2 == 1)
            native_poll();
        if (how / 2 == 2) {
            native_forget(&sh);
            native_poll();
            CHECK(!said[0]);
            job = NULL;                 // the shell's, gone with it
        } else {
            CHECK(!step(false));
            CHECK(failed && !strcmp(said, how % 2 ? "native: /prog: stopped\n" : "native: /prog stopped: read of 0x20000000\n"));
        }
        CHECK_EQ(told, 1);
        nothing_held();
    }
}

// Every refusal and failure before core 1 has it.
// Nothing of it is read before the answer, and who is refused gets one. By name, a program that root installed needs no gate.
TEST(who_may_start_it) {
    fresh();
    gate_shut = true;
    fs_set_card_owners(FS_OWNERS_OURS);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/bin"), FS_OK);
    CHECK_EQ(fs_mem_put("/var/bin/prog", file, file_len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/prog", 0755), FS_OK);
    static const struct { const char *line; bool by_name; unsigned mode; const char *why; } tries[] = {
        { "native /var/bin/prog", false, 0755, "not allowed (ls -l /sys/bin/native)" },
        { "native -m 64K /var/bin/prog", false, 0755, "not allowed (ls -l /sys/bin/native)" },
        { "native /prog", true, 0755, "not allowed (ls -l /sys/bin/native)" },
        { "native /var/bin/prog", true, 0700, "permission denied" },
        { "native /var/bin/prog", true, 0775, "not allowed (ls -l /sys/bin/native)" },
        { "native /none", true, 0755, "no such file" },
        { "native", true, 0755, "usage" },
    };
    for (size_t i = 0; i < sizeof tries / sizeof *tries; i++) {
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/prog", tries[i].mode), FS_OK);
        failed = false;
        said[0] = '\0';
        fs_mem_fail(FS_MEM_READ, 1, FS_IO);             // would be said instead, if it were read
        sh.by_name = tries[i].by_name;
        native(tries[i].line);
        fs_mem_fail(FS_MEM_READ, 0, FS_OK);
        if (!strstr(said, tries[i].why))
            printf("%u: %s", (unsigned)i, said);
        CHECK(failed && !job && strstr(said, tries[i].why));
        CHECK(!sh.by_name);                             // it was this command's only
        nothing_held();
    }
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/prog", 0755), FS_OK);
    failed = false;
    said[0] = '\0';
    sh.by_name = true;
    native("native /var/bin/prog");
    CHECK(!failed && job && !said[0] && !sh.by_name);
    loaded();
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!step(false));
    CHECK(!failed);
    nothing_held();
}

TEST(refusals) {
    static bool *const flags[] = { &gate_shut, &chip_open, &no_cred, &no_stack, &no_memory, &no_start };
    static const char *const why[] = {
        "not allowed (ls -l /sys/bin/native)",
        "the chip's settings would let Non-secure code reach flash or OTP",
        "no credential record for this user: the board needs a restart",
        "not enough memory", "not enough memory",
        "core 1 didn't start",
    };
    for (size_t i = 0; i < sizeof flags / sizeof *flags; i++) {
        fresh();
        *flags[i] = true;
        native("native /prog");
        CHECK(failed && !job && strstr(said, why[i]));
        nothing_held();
    }
    static const char *const lines[] = {
        "native", "native -m", "native -m 1 /prog", "native -x", "native /none", "native -m 16K /prog",
    };
    for (size_t i = 0; i < sizeof lines / sizeof *lines; i++) {
        fresh();
        native(lines[i]);
        CHECK(failed && !job && said[0]);
        nothing_held();
    }
    // Too many words, or too many bytes of them (a pattern's names: up to NATIVE_WORDS with the program's own).
    for (int bytes = 0; bytes < 2; bytes++)
        for (int over = 0; over < 2; over++) {
            char line[8192] = "native /prog";
            int n = bytes ? (over ? 100 : 50) : NATIVE_WORDS - 1 + over;
            for (int i = 0; i < n; i++)
                strcat(line, bytes ? " 1234567890123456789012345678901234567890" : " a");
            fresh();
            native(line);
            if (over) {
                CHECK(failed && !job && strstr(said, "too many arguments"));
                nothing_held();
            } else {
                CHECK(!failed && job);
                loaded();
                core1_ends(NATIVE_EXITED, 0);
                CHECK(!step(false));
                nothing_held();
            }
        }
    {                                   // someone else's, for them alone
        fresh();
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/prog", 1001, 1001), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/prog", 0700), FS_OK);
        native("native /prog");
        CHECK(failed && !job && strstr(said, fs_strerror(FS_ACCES)));
        nothing_held();
    }
    fresh();                            // no execute flag; not a program
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/prog", 0644), FS_OK);
    native("native /prog");
    CHECK(failed && !job);
    nothing_held();
    fresh();
    CHECK_EQ(fs_mem_put("/prog", "#!/sys/bin/lua\n", 15), FS_OK);
    native("native /prog");
    CHECK(failed && strstr(said, "not a program file"));
    nothing_held();
    fresh();
    fs_mem_fail(FS_MEM_READ, 1, FS_IO);
    native("native /prog");
    CHECK(failed && strstr(said, "can't be read"));
    nothing_held();
}

TEST(a_read_that_fails) {
    fresh();
    native("native /prog");
    core1_clears();
    fs_mem_fail_from(FS_MEM_READ, 1, FS_IO);
    polls(1000);
    CHECK(place.stop);
    CHECK_EQ(fs_mem_open_files(), 0);
    CHECK(t->stage != NATIVE_LOADED);
    core1_ends(NATIVE_STOPPED, 0);
    CHECK(!step(false));
    CHECK(failed && strstr(said, "/prog: the file can't be read, or was cut short"));
    CHECK_EQ(ends, 1);
    nothing_held();
    // The next one isn't blamed for it.
    fresh();
    native("native /prog");
    loaded();
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!step(false));
    CHECK(!failed && !said[0]);
}

TEST(ctrl_c) {
    for (int when = 0; when < 3; when++) {
        fresh();
        native("native /prog");
        if (when == 1) {                // in the middle of loading
            core1_clears();
            polls(2);
            CHECK(t->stage == NATIVE_READY);
        } else if (when == 2) {
            loaded();
        }
        CHECK(!step(true));
        CHECK(place.stop);
        polls(50);
        CHECK(when == 2 || t->stage != NATIVE_LOADED);  // nothing is loaded for a stopped one
        core1_prints("lost");
        polls(1);
        CHECK_EQ(t->tail, t->head);
        core1_ends(NATIVE_STOPPED, 0);
        polls(3);
        CHECK_EQ(ends, 1);
        nothing_held();
    }
    fresh();                            // the session ends
    native("native /prog");
    loaded();
    native_forget(&other);
    CHECK(!place.stop);
    native_forget(&sh);
    CHECK(place.stop);
    core1_ends(NATIVE_STOPPED, 0);
    polls(1);
    CHECK_EQ(ends, 1);
    nothing_held();
    job = NULL;
}

// `kill` while its shell takes no output: freed after a second, and the old job, when it goes on,
// doesn't take the next program for its own.
TEST(stopped_from_elsewhere) {
    fresh();
    native("native /prog");
    loaded();
    space = 0;
    core1_prints("stuck");
    CHECK(step(false));
    kill_first();
    CHECK(place.stop);
    core1_ends(NATIVE_STOPPED, 0);
    CHECK(step(false));                 // its output still waits
    polls(3);
    CHECK_EQ(ends, 0);
    now += 999999;
    polls(1);
    CHECK_EQ(ends, 0);
    now += 1;
    polls(1);
    CHECK_EQ(ends, 1);
    nothing_held();
    shell_job_fn old = job;
    void *old_arg = job_arg;
    native("native /prog");             // the next one
    CHECK(t != NULL);
    said[0] = '\0';
    CHECK(!old(&sh, old_arg, false));
    CHECK(strstr(said, "the program was stopped"));
    CHECK(t && ends == 1);
    CHECK(!old(&sh, old_arg, true));
    CHECK(t && !place.stop);
    core1_prints("late");               // ended by itself: it waits for its shell as long as it takes
    core1_ends(NATIVE_EXITED, 0);
    CHECK(step(false));
    polls(3);
    now += 10000000;
    polls(3);
    CHECK_EQ(ends, 1);
    space = 4096;
    CHECK(!step(false));
    CHECK_EQ(ends, 2);
    nothing_held();
    native("native /prog");             // a stop again: its own second
    space = 0;
    core1_prints("stuck");
    kill_first();
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    CHECK_EQ(ends, 2);
    now += 1000000;
    polls(1);
    CHECK_EQ(ends, 3);
    job = NULL;
    nothing_held();
}

TEST(user_del_and_a_second_start) {
    fresh();
    native("native /prog");
    shell_job_fn first = job;
    refusal = "core 1 is running lua";
    native("native /prog");
    CHECK(failed && strstr(said, "core 1 is running lua"));
    CHECK(t && job == first && fs_mem_open_files() == 1);
    CHECK(!native_stop_user(1001) && !place.stop);
    CHECK(native_stop_user(1000) && place.stop);
    core1_ends(NATIVE_STOPPED, 0);
    CHECK(!step(false));
    nothing_held();
    fresh();                            // root's isn't any user's
    sh.login_uid = 0;
    strcpy(sh.login_user, "root");
    native("native /prog");
    CHECK(t && !native_stop_user(0) && !place.stop);
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(1);
    nothing_held();
    fresh();                            // nor is one that nobody started
    sh.login_uid = SHELL_UID_NOBODY;
    native("native /prog");
    CHECK(t && !native_stop_user(SHELL_UID_NOBODY) && !place.stop);
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(1);
    nothing_held();
}

static void by_root(void) {
    fresh();
    sh.login_uid = 0;
    strcpy(sh.login_user, "root");
    records = 0;
}

static const char *env_at(uint32_t i) {     // NULL behind the last
    uint32_t at;
    memcpy(&at, arena + (t->envp - BASE) + 4 * i, 4);
    return at ? (char *)arena + (at - BASE) : NULL;
}

static bool has_env(const char *want) {
    for (uint32_t i = 0; env_at(i); i++)
        if (!strcmp(env_at(i), want))
            return true;
    return false;
}

// $USER and $HOME (NULL: none) of a program that a shell with this uid and this name starts.
static void env_is(uint16_t uid, const char *name, const char *user, const char *home) {
    fresh();
    sh.login_uid = uid;
    snprintf(sh.login_user, sizeof sh.login_user, "%s", name);
    native("native /prog");
    CHECK(!failed && job);
    loaded();
    unsigned users = 0, homes = 0;
    for (uint32_t i = 0; env_at(i); i++) {
        users += !strncmp(env_at(i), "USER=", 5);
        homes += !strncmp(env_at(i), "HOME=", 5);
    }
    CHECK(users == 1 && has_env(user));
    CHECK_EQ(homes, home ? 1 : 0);
    CHECK(!home || has_env(home));
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(20);
    nothing_held();
}

// By the rights it has: shell_set_user() is given no such pair of root's uid and another name, or none, so they are put in here.
TEST(user_and_home_go_by_the_rights) {
    env_is(SHELL_UID_ROOT, "root", "USER=root", "HOME=/root");
    env_is(SHELL_UID_ROOT, "ann", "USER=root", "HOME=/root");
    env_is(SHELL_UID_ROOT, "", "USER=root", "HOME=/root");
    env_is(1000, "ann", "USER=ann", "HOME=/home/ann");
    env_is(1000, "", "USER=nobody", NULL);
    env_is(SHELL_UID_NOBODY, "", "USER=nobody", NULL);
    env_is(SHELL_UID_NOBODY, "ann", "USER=nobody", NULL);
}

TEST(roots_program_has_roots_rights) {
    by_root();
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/prog", 1001, 1001), FS_OK);     // someone else's, for them alone
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/prog", 0700), FS_OK);
    CHECK_EQ(fs_mem_put("/theirs", "x", 1), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/theirs", 1001, 1001), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/theirs", 0600), FS_OK);
    native("native /prog");
    CHECK(!failed && job);
    loaded();
    CHECK(has_env("USER=root") && has_env("HOME=/root") && !has_env("USER=nobody"));
    CHECK_EQ(call(SOS_CALL_OPEN, 0, 0, "/theirs").value, 3);
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0600, "/new").value, 4);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/new", &st), FS_OK);
    CHECK_EQ(st.uid, 0);
    CHECK_EQ(records, 0);
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(20);
    nothing_held();
    by_root();                          // others can change it: not from root's schedule
    scheduled = true;
    native("native /prog");
    CHECK(failed && !job && strstr(said, "native: /prog: refused"));
    scheduled = false;
    by_root();                          // no mark to run: not root's either
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/prog", 0600), FS_OK);
    native("native /prog");
    CHECK(failed && !job);
    nothing_held();
}

// The record is kept, no copy of it: a program whose user is deleted goes on as "nobody" (files_cred_removed()).
TEST(a_program_whose_user_is_deleted) {
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    CHECK_EQ(fs_mem_put("/mine", "x", 1), FS_OK);
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/mine", 1000, 1000), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/mine", 0600), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, 0, 0, "/mine").value, 3);
    CHECK_EQ(call(SOS_CALL_CLOSE, 3, 0, NULL).value, 0);
    own = FS_USER;
    CHECK_EQ(call(SOS_CALL_OPEN, 0, 0, "/mine").value, -SOS_EACCES);
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0600, "/new").value, 3);
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/new", &st), FS_OK);
    CHECK_EQ(st.uid, SHELL_UID_NOBODY);
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(20);
    nothing_held();
}

TEST(roots_changes_to_protected_paths_are_recorded) {
    by_root();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var/conf"), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, 0, 0, "/var/conf/motd").value, -SOS_ENOENT);       // a look isn't a change
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0644, "/ordinary").value, 3);
    CHECK_EQ(records, 0);
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0644, "var/conf/motd").value, 4);
    CHECK_EQ(call(SOS_CALL_CHMOD, 0600, 0, "/var/conf/motd").value, 0);
    CHECK(records == 1 && !strcmp(recorded[0], "native: /prog: asks to change /var/conf/motd") && recorded_as == 0);
    CHECK_EQ(call(SOS_CALL_MKDIR, 0700, 0, "/var/conf/a").value, 0);
    CHECK_EQ(call(SOS_CALL_RMDIR, 0, 0, "/var/conf/a").value, 0);
    CHECK_EQ(call(SOS_CALL_UNLINK, 0, 0, "/var/conf/none").value, -SOS_ENOENT);
    CHECK(records == 2 && !strcmp(recorded[1], "native: /prog: asks to change more protected paths: /var/conf/a"));
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(20);
    nothing_held();
    fresh();                            // an ordinary user's: refused, and nothing to record
    records = 0;
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/var"), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_MKDIR, 0700, 0, "/var/a").value, -SOS_EACCES);
    CHECK_EQ(records, 0);
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(20);
    nothing_held();
}

TEST(files) {
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    native("native /prog");
    t->mail = NATIVE_ASKED;             // before it is loaded nothing is served
    core1_clears();
    polls(2);
    CHECK_EQ(t->mail, NATIVE_ASKED);
    t->mail = NATIVE_NO_MAIL;
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0640, "new").value, 3);
    CHECK_EQ(call(SOS_CALL_WRITE, 3, 0, "hello").value, 5);
    CHECK_EQ(call(SOS_CALL_LSEEK, 3, SOS_SEEK_SET, NULL).value, 0);
    openfiles_ans_t r = call(SOS_CALL_READ, 3, 100, NULL);
    CHECK(r.value == 5 && r.len == 5 && !memcmp(t->aside->data, "hello", 5));
    CHECK_EQ(call(SOS_CALL_OPEN, 0, 0, "none").value, -SOS_ENOENT);
    CHECK_EQ(call(SOS_CALL_OPENDIR, 0, 0, "/").value, 0);
    CHECK_EQ(call(99, 0, 0, NULL).value, -SOS_ENOSYS);
    // The file is the starter's, in the directory it was started in.
    fs_stat_t st;
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/new", &st), FS_OK);
    CHECK(st.uid == 1000 && (st.mode & 07777) == 0640);
    // A write behind a gap takes several passes, and the words of a request are read once.
    t->req = (openfiles_req_t){ .number = SOS_CALL_LSEEK, .arg = { 3, SOS_SEEK_SET, 20000, 0 } };
    t->mail = NATIVE_ASKED;
    polls(1);
    CHECK_EQ(t->mail, NATIVE_ANSWERED);
    t->req = (openfiles_req_t){ .number = SOS_CALL_WRITE, .arg = { 3 }, .len = 1 };
    t->aside->data[0] = 'x';
    t->mail = NATIVE_ASKED;
    polls(1);
    CHECK_EQ(t->mail, NATIVE_ASKED);
    t->req.arg[0] = 77;
    polls(20);
    CHECK_EQ(t->mail, NATIVE_ANSWERED);
    CHECK_EQ(t->ans.value, 1);
    CHECK_EQ(fs_stat(&FS_SYSTEM, "/new", &st), FS_OK);
    CHECK_EQ(st.size, 20001);
    // It ends with a file and a directory open: closed one per pass, then its job ends.
    CHECK_EQ(fs_mem_open_files(), 1);
    core1_ends(NATIVE_EXITED, 0);
    unsigned steps = 1;
    while (step(false))
        steps++;
    CHECK_EQ(steps, 3);
    CHECK(!failed && !said[0] && ends == 1);
    nothing_held();
    // The next one has none of its files.
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_READ, 3, 10, NULL).value, -SOS_EBADF);
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    nothing_held();
}

TEST(files_of_a_stopped_one) {
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0644, "gap").value, 3);
    t->req = (openfiles_req_t){ .number = SOS_CALL_LSEEK, .arg = { 3, SOS_SEEK_SET, 40000, 0 } };
    t->mail = NATIVE_ASKED;
    polls(1);
    t->req = (openfiles_req_t){ .number = SOS_CALL_WRITE, .arg = { 3 }, .len = 1 };
    t->mail = NATIVE_ASKED;
    polls(2);
    CHECK_EQ(t->mail, NATIVE_ASKED);
    CHECK(!step(true));                 // Ctrl-C in the middle of that write
    polls(30);
    CHECK_EQ(t->mail, NATIVE_ASKED);    // not served any more
    CHECK_EQ(fs_mem_open_files(), 1);   // nor closed while core 1 runs
    CHECK_EQ(ends, 0);
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    CHECK_EQ(ends, 1);
    nothing_held();
    // The next one's first call isn't the last one's half a write.
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPENDIR, 0, 0, "/").value, 0);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    CHECK_EQ(ends, 2);
    nothing_held();
    // An error at the close of a file it left open is said, and the line has failed.
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0644, "f").value, 3);
    CHECK_EQ(call(SOS_CALL_WRITE, 3, 0, "hello").value, 5);
    fs_mem_fail_from(FS_MEM_CLOSE, 1, FS_IO);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    CHECK(failed && strstr(said, "native: /prog: a file it left open: "));
    CHECK_EQ(ends, 1);
    // With no one to tell, or a shell that takes no output after a stop from elsewhere, it is logged.
    for (int stuck = 0; stuck < 2; stuck++) {
        fresh();
        logged[0] = '\0';
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
        native("native /prog");
        loaded();
        CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0644, "f").value, 3);
        fs_mem_fail_from(FS_MEM_CLOSE, 1, FS_IO);
        if (stuck) {
            space = 0;
            core1_prints("stuck");
            kill_first();
        } else {
            CHECK(!step(true));
        }
        core1_ends(NATIVE_STOPPED, 0);
        polls(3);
        now += 1000000;
        polls(2);
        CHECK_EQ(ends, 1);
        CHECK(strstr(logged, "/prog: a file it left open: "));
        job = NULL;
    }
}

// An unfinished file goes however the program ends, and is named if it can't go.
TEST(unfinished_files) {
    static const uint32_t FLAGS = SOS_O_WRONLY | SOS_O_CREAT | SOS_O_EXCL | SOS_O_UNFINISHED;
    fs_stat_t st;
    for (int how = 0; how < 7; how++) {
        for (int closed = 0; closed < 2; closed++) {
            fresh();
            logged[0] = log_all[0] = err_out[0] = '\0';
            CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
            native("native /prog");
            loaded();
            CHECK_EQ(call(SOS_CALL_OPEN, FLAGS, 0644, "a.part").value, 3);
            CHECK_EQ(call(SOS_CALL_WRITE, 3, 0, "text").value, 4);
            if (closed)
                CHECK_EQ(call(SOS_CALL_CLOSE, 3, 0, NULL).value, 0);
            if (how == 5)
                fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_IO);
            switch (how) {
            case 0: case 5: core1_ends(NATIVE_EXITED, 0); break;
            case 1: core1_ends(closed ? NATIVE_FAULTED : NATIVE_CUT, 0); break;
            case 2: kill_first(); core1_ends(NATIVE_STOPPED, 0); break;
            case 3: CHECK(!step(true)); core1_ends(NATIVE_STOPPED, 0); break;       // Ctrl-C
            case 4: native_forget(&sh); core1_ends(NATIVE_STOPPED, 0); break;       // the session went
            case 6:
                CHECK_EQ(call(SOS_CALL_KEEP, 0, 0, "a.part").value, 0);
                core1_ends(NATIVE_EXITED, 0);
                break;
            }
            if (how == 3 || how == 4)
                polls(5);
            else
                while (step(false)) {}
            CHECK_EQ(ends, 1);
            CHECK_EQ(fs_stat(&FS_ROOT, "/a.part", &st) == FS_OK, how >= 5);
            if (how == 5)
                CHECK(failed && strstr(err_out, "native: /prog: /a.part is left (remove it)\n"));
            else
                CHECK(!strstr(err_out, "is left") && !strstr(log_all, "left, remove"));
            job = NULL;
        }
    }
    // Each that stays is named.
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, FLAGS, 0644, "a.part").value, 3);
    CHECK_EQ(call(SOS_CALL_OPEN, FLAGS, 0644, "b.part").value, 4);
    fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_IO);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    CHECK(strstr(err_out, "/a.part is left") && strstr(err_out, "/b.part is left"));
    // Nobody there to be told: the log.
    fresh();
    logged[0] = '\0';
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, FLAGS, 0644, "a.part").value, 3);
    fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_IO);
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(5);
    CHECK(strstr(logged, "left, remove it: /a.part"));
    job = NULL;
    // A path of 400 bytes is said whole, in the message and, in pieces, in the log.
    for (int seen = 0; seen < 2; seen++) {
        char path[402], *end = path, whole[420] = "";
        fresh();
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
        static const char NAME[] = "/a-program-with-a-long-name";       // longer than the log has of it
        CHECK_EQ(fs_rename(&FS_SYSTEM, "/prog", NAME, 0), FS_OK);
        native("native /a-program-with-a-long-name");
        loaded();
        for (int i = 0; i < 4; i++) {
            end += sprintf(end, "/%c%098d", 'a' + i, i);
            if (i < 3)
                CHECK_EQ(call(SOS_CALL_MKDIR, 0755, 0, path).value, 0);
        }
        CHECK_EQ(strlen(path), 400);
        CHECK_EQ(call(SOS_CALL_OPEN, FLAGS, 0644, path).value, 3);
        fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_IO);
        log_all[0] = err_out[0] = '\0';
        if (seen) {
            core1_ends(NATIVE_EXITED, 0);
            while (step(false)) {}
            const char *at = strstr(err_out, path);
            CHECK(at && !strncmp(at + 400, " is left (remove it)\n", 21));
            continue;
        }
        CHECK(!step(true));
        core1_ends(NATIVE_STOPPED, 0);
        polls(5);
        for (char *l = log_all; (l = strstr(l, "remove it: ")); ) {
            l += strlen("remove it: ");
            l += strncmp(l, "...", 3) ? 0 : 3;
            strncat(whole, l, strcspn(l, "\n"));
        }
        CHECK(!strcmp(whole, path));
        job = NULL;
    }
    // A program chooses its files' names: none of their control bytes reaches the terminal.
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, FLAGS, 0644, "a\x1b]0;b\a\x1b[2J\nc.part").value, 3);
    fs_mem_fail_from(FS_MEM_REMOVE, 1, FS_IO);
    err_out[0] = '\0';
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    CHECK(!strcmp(err_out, "native: /prog: /a.]0;b..[2J c.part is left (remove it)\n"));
    // Root's, ended by Ctrl-C: recorded once, as it was made (shell_log_change_as() above wants an owner).
    fresh();
    by_root();
    CHECK_EQ(fs_mkdir(&FS_SYSTEM, "/sys"), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_OPEN, FLAGS, 0644, "/sys/a.part").value, 3);
    log_all[0] = '\0';
    CHECK(!step(true));
    core1_ends(NATIVE_STOPPED, 0);
    polls(5);
    CHECK(fs_stat(&FS_ROOT, "/sys/a.part", &st) != FS_OK);
    CHECK(records == 1 && !strcmp(recorded[0], "native: /prog: asks to change /sys/a.part"));
    job = NULL;
}

TEST(a_directory_in_use) {
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_MKDIR, 0755, 0, "d").value, 0);
    worked_in = "/d";
    CHECK_EQ(call(SOS_CALL_RMDIR, 0, 0, "d").value, -SOS_EBUSY);
    CHECK_EQ(call(SOS_CALL_RENAME, 1, 0, "de").value, -SOS_EBUSY);
    worked_in = NULL;
    CHECK_EQ(call(SOS_CALL_RMDIR, 0, 0, "d").value, 0);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
}

// The line a program draws: when, where it is refused, and that it is gone before anything else.
static int32_t progress(const char *head, const char *tail) {
    char text[2 * SOS_PROGRESS_MAX];
    int n = snprintf(text, sizeof text, "%s%s", head, tail);
    t->req = (openfiles_req_t){ .number = SOS_CALL_PROGRESS, .arg = { (uint32_t)strlen(head) }, .len = (uint32_t)n };
    memcpy(t->aside->data, text, (size_t)n);
    t->mail = NATIVE_ASKED;
    native_poll();
    if (t->mail == NATIVE_ASKED)
        CHECK(step(false));
    CHECK_EQ(t->mail, NATIVE_ANSWERED);
    t->mail = NATIVE_NO_MAIL;
    return t->ans.value;
}
#define ERASE "\r\x1b[K"
TEST(a_progress_line) {
    fresh();
    terminal = true;
    native("native /prog");
    loaded();
    err_out[0] = '\0';
    CHECK_EQ(progress("1 MB: ", "a"), 500);             // a quick one draws nothing
    CHECK(!err_out[0]);
    now += 400000;
    CHECK_EQ(progress("1 MB: ", "a"), 100);
    CHECK(!err_out[0]);
    now += 100000;
    CHECK_EQ(progress("1 MB: ", "a\x1b[2J\nb"), 500);
    CHECK(!strncmp(err_out, ERASE "1 MB: a", strlen(ERASE "1 MB: a")));
    CHECK(!strchr(err_out, '\n') && !strstr(err_out, "\x1b[2J"));
    err_out[0] = '\0';
    for (int i = 0; i < 1000; i++)
        CHECK(progress("x", "y") > 0);
    CHECK(!err_out[0]);
    now += 500000;
    CHECK_EQ(progress("2 MB: ", "a/long/path/that/does/not/fit/in/here/end"), 500);
    CHECK(strstr(err_out, "2 MB: ...") && strstr(err_out, "here/end") && strlen(err_out) == strlen(ERASE) + 39);
    // What it prints comes after the line has gone, and a line begun isn't drawn over.
    err_out[0] = '\0';
    core1_prints("half");
    CHECK(step(false));
    CHECK(!strcmp(err_out, ERASE) && strstr(out, "half"));
    err_out[0] = '\0';
    now += 600000;
    CHECK(progress("3 MB", "") > 0);
    CHECK(!err_out[0]);
    core1_prints("\n");
    CHECK(step(false));
    CHECK(progress("3 MB", "") > 0);
    CHECK(!strcmp(err_out, ERASE "3 MB"));
    CHECK_EQ(progress("", ""), 0);
    CHECK(!strcmp(err_out, ERASE "3 MB" ERASE));
    CHECK_EQ(progress("", ""), 0);
    CHECK(!strcmp(err_out, ERASE "3 MB" ERASE));
    // The second part begins within the text.
    t->req = (openfiles_req_t){ .number = SOS_CALL_PROGRESS, .arg = { 2 }, .len = 1 };
    t->mail = NATIVE_ASKED;
    native_poll();
    CHECK_EQ(t->ans.value, -SOS_EINVAL);
    t->mail = NATIVE_NO_MAIL;
    // Its end takes the line away first.
    now += 600000;
    CHECK(progress("4 MB", "") > 0);
    said[0] = '\0';
    core1_ends(NATIVE_FAULTED, 0);
    while (step(false)) {}
    CHECK(!strncmp(said, ERASE "native: ", strlen(ERASE "native: ")));
    // Ctrl-C too.
    fresh();
    terminal = true;
    native("native /prog");
    loaded();
    CHECK(progress("1", "") > 0);
    now += 600000;
    CHECK(progress("1", "") > 0);
    said[0] = '\0';
    CHECK(!step(true));
    CHECK(!strncmp(said, ERASE, strlen(ERASE)));
    core1_ends(NATIVE_STOPPED, 0);
    polls(5);
    job = NULL;
    // Its turn to draw doesn't come for a while, or the terminal has no room for what it printed before.
    fresh();
    terminal = true;
    native("native /prog");
    loaded();
    t->req = (openfiles_req_t){ .number = SOS_CALL_PROGRESS, .arg = { 1 }, .len = 1 };
    t->mail = NATIVE_ASKED;
    polls(5);
    CHECK_EQ(t->mail, NATIVE_ASKED);
    CHECK(step(false));
    CHECK_EQ(t->ans.value, 500);
    t->mail = NATIVE_NO_MAIL;
    space = 0;
    core1_prints("a line\n");
    t->mail = NATIVE_ASKED;
    for (int i = 0; i < 5; i++) {
        polls(2);
        CHECK(step(false));
    }
    CHECK_EQ(t->mail, NATIVE_ASKED);
    space = 4096;
    CHECK(step(false));
    CHECK(t->mail == NATIVE_ANSWERED && t->ans.value == 500);
    t->mail = NATIVE_NO_MAIL;
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    // Nobody watches.
    for (int why = 0; why < 3; why++) {
        fresh();
        terminal = why != 0;
        out_pipe = why == 1;
        errors_kept = why == 2;
        native("native /prog");
        loaded();
        err_out[0] = '\0';
        CHECK_EQ(progress("1 MB", ""), -SOS_ENOTTY);
        CHECK(!err_out[0]);
        core1_ends(NATIVE_EXITED, 0);
        while (step(false)) {}
        out_pipe = errors_kept = false;
    }
    terminal = false;
}

// What a program writes to file 2 is a message, given out by the terminal's room and not the pipe's.
TEST(messages) {
    fresh();
    native("native /prog");
    loaded();
    err_out[0] = '\0';
    space = 0;                          // what reads the pipe is slow
    t->err = true;
    core1_prints("no such file\n");
    CHECK(step(false));
    CHECK(!strcmp(err_out, "no such file\n") && !strstr(out, "no such"));
    CHECK_EQ(t->tail, t->head);
    core1_prints("again\n");
    space = 4096;
    err_space = 0;
    CHECK(step(false));
    CHECK(!strstr(err_out, "again") && !strstr(out, "again"));
    err_space = 4096;
    CHECK(step(false));
    CHECK(strstr(err_out, "again\n") != NULL);
    t->err = false;
    core1_prints("result\n");
    CHECK(step(false));
    CHECK(strstr(out, "result\n") && !strstr(err_out, "result"));
    core1_ends(NATIVE_EXITED, 0);
    for (int i = 0; i < 5 && job; i++)
        step(false);
    CHECK_EQ(ends, 1);
}

TEST(much_output) {
    fresh();
    native("native /prog");
    loaded();
    space = 200;                        // 100 of ours at a time
    for (int i = 0; i < 20; i++) {
        core1_prints("0123456789012345678901234567890123456789012345678901234567890123456789");
        for (int k = 0; k < 20 && t->tail != t->head; k++)
            CHECK(step(false));
    }
    CHECK_EQ(strlen(out), 1400);
    CHECK_EQ(t->tail, t->head);
    t->head = t->tail + 100000;         // a head that can't be: no more than the ring is shown
    out[0] = '\0';
    space = 100000;
    CHECK(step(false));
    core1_ends(NATIVE_EXITED, 0);
    CHECK(strlen(out) <= NATIVE_OUT);
    t->tail = t->head;
    CHECK(!step(false));
    nothing_held();
}

static void map_arena(void) {
    if (mmap(arena, CORE1_PLACES * MOST, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) !=
        arena) {
        perror("the arena's address");
        exit(1);
    }
    uint8_t *pool = (uint8_t *)(uintptr_t)POOL;     // where addresses have 32 bits, as on a board
    if (mmap(pool, POOL_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != pool ||
        !psheap_init(pool, POOL_BYTES)) {
        perror("the pool's address");
        exit(1);
    }
#if CODECOPY
    flash_fd = memfd_create("flash", 0);
    flash = ftruncate(flash_fd, CODEAREA_BYTES + 4096) ? MAP_FAILED
                                                      : mmap(NULL, CODEAREA_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, flash_fd, 0);
    if (flash == MAP_FAILED || mmap((void *)(uintptr_t)CODEFLASH_WINDOW, CODEAREA_BYTES, PROT_NONE,
                                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)(uintptr_t)CODEFLASH_WINDOW) {
        perror("the flash's address");
        exit(1);
    }
#endif
}

TEST(its_messages_kept_in_a_file_have_no_terminal) {
    fresh();
    errors_kept = true;                         // `native /prog 2> f`: it may ask, and show it
    native("native /prog");
    loaded();
    CHECK(t->tty[0] && t->tty[1] && !t->tty[2]);
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
}

TEST(lines_from_a_person) {
    fresh();
    native("native /prog");
    loaded();
    CHECK(t->tty[0] && t->tty[1] && t->tty[2]);
    core1_prints("hello\nname? ");
    reads(100);
    CHECK(!question);                   // from the job's step alone, and after what was printed
    CHECK(!step(false));
    CHECK(!strcmp(out, "hello\nname? "));
    CHECK(!strcmp(prompt, "name? "));
    polls(5);
    CHECK_EQ(t->mail, NATIVE_ASKED);
    person("ann b");
    CHECK(got("ann b\n"));
    CHECK(job != NULL);
    // In parts, without another question; then the next one, behind an empty line.
    reads(100);
    CHECK(step(false) == false && question && !prompt[0]);
    person("abcdef");
    CHECK(got("abcdef\n"));
    reads(4);
    step(false);
    person("abcdef");
    CHECK(got("abcd"));
    reads(2);
    CHECK(!question && got("ef"));
    reads(9);
    CHECK(!question && got("\n"));
    reads(0);
    CHECK(!question && got(""));
    // An empty line is a newline; Ctrl-D is the end, and one may ask again after it.
    reads(9);
    step(false);
    person("");
    CHECK(got("\n"));
    for (int i = 0; i < 3; i++) {
        reads(9);
        step(false);
        person(shell_eof);
        CHECK(got(""));
    }
    // The longest line there is.
    static char longest[SHELL_LINE_MAX];
    memset(longest, 'x', sizeof longest - 1);
    reads(SOS_IO_MAX);
    step(false);
    person(longest);
    CHECK_EQ(t->ans.value, SHELL_LINE_MAX);
    CHECK(t->aside->data[SHELL_LINE_MAX - 1] == '\n' && t->aside->data[SHELL_LINE_MAX - 2] == 'x');
    t->mail = NATIVE_NO_MAIL;
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!step(false));
    CHECK(!failed && !said[0]);
    CHECK_EQ(ends, 1);
    nothing_held();
    // What one left of a line is not the next one's.
    native("native /prog");
    loaded();
    reads(2);
    step(false);
    person("rest");
    CHECK(got("re"));
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    native("native /prog");
    loaded();
    reads(9);
    CHECK_EQ(t->mail, NATIVE_ASKED);
    step(false);
    person("x");
    CHECK(got("x\n"));
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
}

TEST(a_question_waits_for_the_output) {
    fresh();
    native("native /prog");
    loaded();
    core1_prints("name? ");
    reads(9);
    space = 0;
    CHECK(step(false) && !question);
    CHECK(step(false) && !question);
    space = 4096;
    CHECK(!step(false));
    CHECK(question && !strcmp(prompt, "name? ") && !strcmp(out, "name? "));
    person("x");
    CHECK(got("x\n"));
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
}

TEST(what_is_in_front_of_the_line) {
    static const struct { const char *printed, *prompt; bool terminal; } S[] = {
        { "a\nb: ", "b: ", true }, { "a\n", "", true }, { "", "", true }, { "50%\r100% ", "50%100% ", true },
        { "\033[1mb: ", "", true }, { "b: ", "", false },
        // 80 characters, and one more.
        { "\n01234567890123456789012345678901234567890123456789012345678901234567890123456789",
          "01234567890123456789012345678901234567890123456789012345678901234567890123456789", true },
        { "\n012345678901234567890123456789012345678901234567890123456789012345678901234567890", "", true },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        fresh();
        terminal = S[i].terminal;
        native("native /prog");
        loaded();
        CHECK(t->tty[1] == terminal && t->tty[0] == terminal);
        core1_prints(S[i].printed);
        reads(9);
        step(false);
        CHECK(!strcmp(prompt, S[i].prompt));
        CHECK_EQ(prompt_here, S[i].prompt[0] || !terminal);
        person(NULL);
        core1_ends(NATIVE_STOPPED, 0);
        polls(2);
        nothing_held();
    }
}

TEST(asks_in_the_background) {
    static shell_bg_t entry;
    fresh();
    terminal = false;                   // what the shell says of a background job
    sh.jobs.cur = &entry;
    native("native /prog");
    loaded();
    CHECK(t->tty[0] && !t->tty[1] && !t->tty[2]);   // it may ask: `fg` lets the person answer
    core1_prints("name? ");
    reads(9);
    step(false);
    sh.jobs.cur = NULL;
    CHECK(!strcmp(prompt, "name? ") && prompt_here);
    person("x");
    CHECK(got("x\n"));
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
}

// A part of `a && b &`: in the background, and after `fg` brought the line back.
TEST(asks_as_a_part_of_a_background_list) {
    static shell_bg_t entry;
    static shell_sub_t part;
    for (int i = 0; i < 4; i++) {
        fresh();
        terminal = false;
        out_pipe = true;                // what the shell says of any inner line
        part.asks = i < 2;
        in_part(&part);
        sh.jobs.cur = i % 2 ? NULL : &entry;
        native("native /prog");
        loaded();
        CHECK(t->tty[0] == (i < 2) && !t->tty[1]);
        core1_prints("name? ");
        reads(9);
        step(false);
        CHECK((question != NULL) == (i < 2));
        if (i < 2) {
            CHECK(!strcmp(prompt, "name? ") && prompt_here);
            person("x");
            CHECK(got("x\n"));
        }
        sh.jobs.cur = NULL;
        core1_ends(NATIVE_EXITED, 0);
        step(false);
        in_part(NULL);
        nothing_held();
    }
}

TEST(nobody_to_ask_in_the_background) {
    static shell_bg_t entry;
    for (int i = 0; i < 3; i++) {       // its input from a pipe, its output into one, `ssh -T`
        fresh();
        terminal = false;
        in_pipe = i == 0;
        out_pipe = i == 1;
        session_terminal = i != 2;
        sh.jobs.cur = &entry;
        native("native /prog");
        loaded();
        CHECK(!t->tty[0] && !t->tty[1]);
        session_terminal = true;
        sh.jobs.cur = NULL;
        core1_ends(NATIVE_EXITED, 0);
        step(false);
        nothing_held();
    }
}

TEST(stops_at_a_question) {
    // Ctrl-C there.
    fresh();
    native("native /prog");
    loaded();
    reads(9);
    step(false);
    person(NULL);
    CHECK(place.stop && !job);
    core1_ends(NATIVE_STOPPED, 0);
    polls(2);
    CHECK_EQ(ends, 1);
    nothing_held();
    // `kill` from another shell, a reset of core 1, and an open file with it.
    for (int cut = 0; cut < 2; cut++) {
        fresh();
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
        native("native /prog");
        loaded();
        CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0644, "f").value, 3);
        reads(9);
        step(false);
        if (cut)
            kind->cut(job_of_place.of, "core 1 was reset");
        else
            kill_first();
        said[0] = '\0';
        core1_ends(NATIVE_STOPPED, 0);
        polls(3);
        CHECK(strstr(said, cut ? "native: /prog: core 1 was reset\n" : "native: /prog: stopped ('kill')\n"));
        CHECK_EQ(ends, 1);
        nothing_held();
    }
    // The question goes away with the shell's line, and with its session.
    for (int gone = 0; gone < 2; gone++) {
        fresh();
        native("native /prog");
        loaded();
        reads(9);
        step(false);
        question = NULL;
        if (gone)
            native_forget(&sh);
        polls(1);
        CHECK(place.stop);
        core1_ends(NATIVE_STOPPED, 0);
        polls(2);
        CHECK_EQ(ends, 1);
        nothing_held();
    }
    // A stop between the read and the question: none is asked.
    fresh();
    native("native /prog");
    loaded();
    reads(9);
    kill_first();
    CHECK(step(false) && !question);
    core1_ends(NATIVE_STOPPED, 0);
    CHECK(!step(false));
    nothing_held();
    // Stopped while it asks, and answered before the main loop has seen that: nothing is handed over.
    fresh();
    native("native /prog");
    loaded();
    reads(9);
    step(false);
    core1_place_stop(&place);
    person("late");
    CHECK_EQ(t->mail, NATIVE_ASKED);
    core1_ends(NATIVE_STOPPED, 0);
    step(false);
    polls(2);
    CHECK_EQ(ends, 1);
    nothing_held();
    // The shell's input is over: the end once, then a stop.
    fresh();
    native("native /prog");
    loaded();
    sh.input_over = true;
    reads(9);
    step(false);
    person(shell_eof);
    CHECK(got("") && !place.stop);
    reads(9);
    step(false);
    person(shell_eof);
    CHECK(place.stop && failed && strstr(said, "asked again"));
    core1_ends(NATIVE_STOPPED, 0);
    polls(2);
    nothing_held();
    native("native /prog");             // the next one is told once too
    loaded();
    reads(9);
    step(false);
    person(shell_eof);
    CHECK(got("") && !place.stop);
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
}

TEST(from_a_pipe) {
    fresh();
    in_pipe = true;
    native("native /prog");
    loaded();
    CHECK(!t->tty[0] && t->tty[1]);
    reads(4);
    CHECK(step(false));                 // nothing there yet
    CHECK_EQ(t->mail, NATIVE_ASKED);
    piped_in = "one two";
    CHECK(step(false));
    CHECK(got("one "));
    reads(100);
    step(false);
    CHECK(got("two"));
    pipe_over = SHELL_IN_END;
    for (int i = 0; i < 2; i++) {
        reads(100);
        step(false);
        CHECK(got(""));
    }
    pipe_over = SHELL_IN_FAILED;
    reads(100);
    step(false);
    CHECK_EQ(t->ans.value, -SOS_EIO);
    t->mail = NATIVE_NO_MAIL;
    CHECK(!question);
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
    // Its output goes into one, or it is cron's: nobody to ask.
    static const shell_io_t unattended = { .unattended = true };
    for (int cron = 0; cron < 2; cron++) {
        fresh();
        out_pipe = !cron;
        terminal = !cron;
        if (cron)
            sh.io = &unattended;
        native("native /prog");
        loaded();
        CHECK(!t->tty[0] && !t->tty[1] && !t->tty[2]);
        reads(9);
        CHECK(step(false));
        CHECK(got("") && !question);
        core1_ends(NATIVE_EXITED, 0);
        step(false);
        nothing_held();
    }
}

// What follows it is told that its output is cut: by its own word with a status other than 0, or when it didn't come to its end.
TEST(an_output_that_is_cut) {
    static const struct { native_end_t end; int status; bool says, fails, cut; } S[] = {
        { NATIVE_EXITED, 0, false, false, false }, { NATIVE_EXITED, 0, true, false, false },
        { NATIVE_EXITED, 1, false, true, false },  { NATIVE_EXITED, 1, true, true, true },
        { NATIVE_EXITED, 255, true, true, true },  { NATIVE_STOPPED, 0, false, true, true },
        { NATIVE_BAD_STACK, 0, false, true, true },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        fresh();
        out_pipe = true;
        failed_cut = false;
        native("native /prog");
        loaded();
        CHECK(!t->output_cut);          // not the last one's
        t->output_cut = S[i].says;
        core1_ends(S[i].end, S[i].status);
        step(false);
        CHECK_EQ(failed, S[i].fails);
        CHECK_EQ(failed_cut, S[i].cut);
        nothing_held();
    }
    out_pipe = false;
}

// Core 0 writes where the part lay at the start, whatever core 1's record says later.
TEST(aside_is_core_0s_own) {
    fresh();
    strcpy(sh.cwd, "/home/ann");
    native("native /prog");
    loaded();
    static native_aside_t stray;
    memset(&stray, 0x5a, sizeof stray);
    native_aside_t *real = t->aside;
    t->aside = &stray;
    openfiles_ans_t r = call(SOS_CALL_GETCWD, 100, 0, NULL);
    CHECK(r.value == 10 && r.len == 10 && !strcmp((char *)real->data, "/home/ann"));
    for (size_t i = 0; i < sizeof stray; i++)
        CHECK_EQ(((uint8_t *)&stray)[i], 0x5a);
    t->aside = real;
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
}

TEST(time_and_directory) {
    fresh();
    strcpy(sh.cwd, "/home/ann");
    native("native /prog");
    loaded();
    openfiles_ans_t r = call(SOS_CALL_GETCWD, 100, 0, NULL);
    CHECK(r.value == 10 && r.len == 10 && !strcmp((char *)t->aside->data, "/home/ann"));
    CHECK_EQ(call(SOS_CALL_GETCWD, 10, 0, NULL).value, 10);
    r = call(SOS_CALL_GETCWD, 9, 0, NULL);
    CHECK(r.value == -SOS_ERANGE && !r.len);
    r = call(SOS_CALL_TIME, 0, 0, NULL);
    int64_t us;
    memcpy(&us, t->aside->data, sizeof us);
    CHECK(r.value == 0 && r.len == 8 && us > 1700000000ll * 1000000);
    clock_set = false;
    r = call(SOS_CALL_TIME, 0, 0, NULL);
    CHECK(r.value == -SOS_EAGAIN && !r.len);
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
}

// --- its full screen (native.md §13) -----------------------------------------------------------------

// A call for it, left with core 0 for a pass of the loop.
static void screen_asks(uint32_t number, uint32_t a0, uint32_t a1, const void *data, uint32_t len) {
    t->req = (openfiles_req_t){ .number = number, .arg = { a0, a1 }, .len = len };
    if (data)
        memcpy(t->aside->data, data, len);
    t->mail = NATIVE_ASKED;
    native_poll();
}
static int32_t answer(void) {
    CHECK_EQ(t->mail, NATIVE_ANSWERED);
    t->mail = NATIVE_NO_MAIL;
    return t->ans.value;
}
static bool waits(void) { return t->mail == NATIVE_ASKED; }

static void screen_open(void) {
    native("native /prog");
    loaded();
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(waits());
    CHECK(step(false) && fs.ops && !job);
    fs.ops->resize(fs.self, 30, 100);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    CHECK(t->ans.len == 4 && !memcmp(t->aside->data, "\x1e\0\x64\0", 4));
}

static const uint8_t A_ROW[] = { SOS_SCREEN_DRAW_END, 0, 0, 0, 0, 1, 0, 4, 0, 'a', 27, 'b', 'c' };

TEST(a_screen) {
    fresh();
    screen_open();
    screen_asks(SOS_CALL_SCREEN_DRAW, 0, 0, A_ROW, sizeof A_ROW);
    CHECK(waits());
    CHECK(view());
    CHECK_EQ(answer(), 0);
    CHECK(row_has(1, "a?bc"));
    // Keys: none yet, then more than there is room for.
    screen_asks(SOS_CALL_SCREEN_KEY, 12, 500, NULL, 0);
    CHECK(view() && waits());
    key(KEY_UP), key('x'), key(KEY_SHIFT_WORD_LEFT);
    CHECK(view());
    CHECK_EQ(answer(), 2);
    uint32_t k[2];
    memcpy(k, t->aside->data + 4, 8);
    CHECK(t->ans.len == 12 && k[0] == SOS_KEY_UP && k[1] == 'x');
    screen_asks(SOS_CALL_SCREEN_KEY, 4096, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    memcpy(k, t->aside->data + 4, 4);
    CHECK_EQ(k[0], SOS_KEY_SHIFT_CTRL_LEFT);
    // The time is over; no limit; a new size.
    screen_asks(SOS_CALL_SCREEN_KEY, 8, 500, NULL, 0);
    CHECK(view() && waits());
    now += 499000;
    CHECK(view() && waits());
    now += 1000;
    CHECK(view());
    CHECK_EQ(answer(), 0);
    screen_asks(SOS_CALL_SCREEN_KEY, 8, SOS_SCREEN_FOREVER, NULL, 0);
    now += 3600ull * 1000000;
    CHECK(view() && waits());
    fs.ops->resize(fs.self, 24, 80);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    memcpy(k, t->aside->data + 4, 4);
    CHECK(k[0] == SOS_KEY_RESIZE && !memcmp(t->aside->data, "\x18\0\x50\0", 4));
    // Its other calls go on; what it prints is counted.
    CHECK_EQ(call(SOS_CALL_GETCWD, 100, 0, NULL).value, 2);
    core1_prints("under it");
    CHECK(view());
    screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
    CHECK(!view() && job);
    CHECK_EQ(answer(), 0);
    CHECK(strstr(said, "8 bytes printed") && !out[0]);
    // A second one, and the end with it open.
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && fs.ops);
    now += 600000;                      // the terminal never says its size
    CHECK(view());
    CHECK_EQ(answer(), 0);
    CHECK(!memcmp(t->aside->data, "\x18\0\x50\0", 4));
    core1_prints("fine\n");
    core1_ends(NATIVE_EXITED, 0);
    said[0] = '\0';
    CHECK(!view() && job);
    step(false);
    CHECK(!failed && !out[0] && strstr(said, "5 bytes printed"));
    nothing_held();
}

// --- the command line it runs (progrun.h) -------------------------------------------------------------

// /prog, marked as one that may run lines.
static void fresh_marked(bool marked) {
    fresh();
    line_of = NULL;
    line_no = line_gone = line_says = NULL;
    line_gives = "";
    line_passes = lines_begun = lines_cut = 0;
    line_fails = line_kills = line_forgets = false;
    log_all[0] = '\0';
    records = 0;
    if (!marked)
        return;
    const char *why = NULL;
    uint32_t n, at = load_more_at(file, (uint32_t)file_len, &n, &why), bits = SOS_NOTE_RUNS_LINES;
    CHECK(at);
    memcpy(file + at + 24, &bits, 4);
    CHECK_EQ(fs_mem_put("/prog", file, file_len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/prog", 0755), FS_OK);
}

static void asks_line(const char *line, uint32_t keep) {
    sos_run_t q = { .bytes = sizeof q, .keep = keep };
    snprintf(q.line, sizeof q.line, "%s", line);
    screen_asks(SOS_CALL_RUN, 0, 0, &q, sizeof q);
}

// It runs, and the program has the handle.
static void runs_line(const char *line) {
    asks_line(line, 1000);
    CHECK(waits());                     // not in the poll: in the step of its screen
    CHECK(view());
    CHECK_EQ(answer(), SOS_RUN_HANDLE);
}

static sos_run_info_t info(void) {
    sos_run_info_t i = { 0 };
    CHECK_EQ(call(SOS_CALL_RUN_INFO, SOS_RUN_HANDLE, 4096, NULL).value, (int32_t)sizeof i);
    memcpy(&i, t->aside->data, sizeof i);
    CHECK(i.bytes == sizeof i && memchr(i.why, 0, sizeof i.why));
    return i;
}

static void asks_poll(int32_t handle, uint16_t want, uint32_t ms) {
    const sos_poll_t l = { handle, want, 0 };
    screen_asks(SOS_CALL_POLL, ms, 0, &l, sizeof l);
}

static void program_ends(void) {
    core1_ends(NATIVE_EXITED, 0);
    for (int i = 0; i < 10 && fs.ops; i++)
        view();
    while (step(false)) {}
    polls(3);
    CHECK(!line_of);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    nothing_held();
}

TEST(a_line) {
    fresh_marked(true);
    screen_open();
    line_gives = "up 3 days\n";
    line_passes = 3;
    runs_line("uptime");
    CHECK(line_of == &sh && !strcmp(line_was, "uptime") && line_cap == 1000);
    CHECK((uintptr_t)line_is < BASE || (uintptr_t)line_is >= BASE + CORE1_PLACES * (uintptr_t)MOST);   // not the program's memory
    CHECK_EQ(info().state, SOS_RUN_GOES_ON);
    CHECK_EQ(call(SOS_CALL_READ, SOS_RUN_HANDLE, 100, NULL).value, -SOS_EAGAIN);
    asks_line("uptime", 1000);          // one at a time
    CHECK(view());
    CHECK_EQ(answer(), -SOS_EBUSY);
    asks_poll(SOS_POLL_LINE, SOS_POLL_READ, SOS_POLL_FOREVER);
    CHECK(waits());
    for (int i = 0; i < 5 && waits(); i++) {
        CHECK(view());
        native_poll();
    }
    CHECK_EQ(answer(), 1);
    sos_run_info_t i = info();
    CHECK(i.state == SOS_RUN_OVER && !i.flags && i.len == 10 && !i.why[0]);
    openfiles_ans_t r = call(SOS_CALL_READ, SOS_RUN_HANDLE, 4, NULL);
    CHECK(r.value == 4 && r.len == 4 && !memcmp(t->aside->data, "up 3", 4));
    r = call(SOS_CALL_READ, SOS_RUN_HANDLE, 4096, NULL);
    CHECK(r.value == 6 && !memcmp(t->aside->data, " days\n", 6));
    CHECK_EQ(call(SOS_CALL_READ, SOS_RUN_HANDLE, 4096, NULL).value, 0);
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, -SOS_EBADF);
    CHECK_EQ(call(SOS_CALL_READ, SOS_RUN_HANDLE, 10, NULL).value, -SOS_EBADF);
    CHECK_EQ(call(SOS_CALL_RUN_INFO, SOS_RUN_HANDLE, 4096, NULL).value, -SOS_EBADF);
    CHECK_EQ(call(SOS_CALL_RUN_INFO, 3, 4096, NULL).value, -SOS_EBADF);
    asks_poll(SOS_POLL_LINE, SOS_POLL_READ, 0);
    CHECK_EQ(answer(), -SOS_EBADF);
    // Over at once; it failed, and gave more than was to be kept.
    line_gives = "0123456789abcdef";
    line_fails = true;
    asks_line("x", 8);
    CHECK(view());
    CHECK_EQ(answer(), SOS_RUN_HANDLE);
    i = info();
    CHECK(i.state == SOS_RUN_OVER && i.flags == (SOS_RUN_FAILED | SOS_RUN_FULL) && i.len == 8);
    CHECK_EQ(call(SOS_CALL_RUN_INFO, SOS_RUN_HANDLE, sizeof(sos_run_info_t) - 1, NULL).value, -SOS_EINVAL);
    asks_poll(SOS_POLL_LINE, SOS_POLL_WRITE, 0);
    CHECK_EQ(answer(), -SOS_EINVAL);
    CHECK(!records);                    // ann's: not root's
    program_ends();                     // with the handle open
}

TEST(a_line_that_cant_run) {
    fresh_marked(true);
    screen_open();
    line_no = "its stages don't parse";
    line_says = "foo: not a filter";
    runs_line("mem | foo");
    CHECK(info().state == SOS_RUN_REFUSED && !strcmp(info().why, "foo: not a filter"));
    CHECK_EQ(call(SOS_CALL_READ, SOS_RUN_HANDLE, 10, NULL).value, 0);
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    line_says = NULL;
    runs_line("mem | foo");
    CHECK(!strcmp(info().why, "its stages don't parse"));
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    line_no = shell_capture_no_memory;
    runs_line("mem");
    CHECK_EQ(info().state, SOS_RUN_NO_MEMORY);
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    line_no = NULL;
    line_gone = "it asks a question";
    line_passes = 1;
    runs_line("passwd");
    CHECK(view());
    CHECK(info().state == SOS_RUN_REFUSED && !strcmp(info().why, "it asks a question"));
    program_ends();
}

TEST(who_may_run_a_line) {
    fresh_marked(false);                // not marked
    screen_open();
    asks_line("mem", 100);
    CHECK_EQ(answer(), -SOS_EACCES);
    program_ends();
    fresh_marked(true);                 // no screen: whatever the reason is that it has none
    native("native /prog");
    loaded();
    asks_line("mem", 100);
    CHECK_EQ(answer(), -SOS_ENOTTY);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    nothing_held();
    fresh_marked(true);                 // its screen has gone
    screen_open();
    screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
    CHECK(!view());
    CHECK_EQ(answer(), 0);
    asks_line("mem", 100);
    CHECK_EQ(answer(), -SOS_ENOTTY);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    // What the shell says at that moment counts, not what it said when the screen opened.
    static const shell_io_t nobody_there = { .unattended = true };
    static shell_bg_t entry;
    fresh_marked(true);
    screen_open();
    out_pipe = true;
    asks_line("mem", 100);
    CHECK(view());
    CHECK_EQ(answer(), -SOS_ENOTTY);
    out_pipe = false;
    sh.jobs.cur = &entry;
    asks_line("mem", 100);
    CHECK(view());
    CHECK_EQ(answer(), -SOS_ENOTTY);
    sh.jobs.cur = NULL;
    const shell_io_t *was = sh.io;
    sh.io = &nobody_there;
    asks_line("mem", 100);
    CHECK(view());
    CHECK_EQ(answer(), -SOS_ENOTTY);
    sh.io = was;
    sh.login_uid = 1001;                // another user's session by now
    asks_line("mem", 100);
    CHECK(view());
    CHECK_EQ(answer(), -SOS_EACCES);
    sh.login_uid = 1000;
    as_root(true);  // root's rights, which it wasn't started with
    asks_line("mem", 100);
    CHECK(view());
    CHECK_EQ(answer(), -SOS_EACCES);
    as_root(false);
    CHECK_EQ(lines_begun, 0);
    program_ends();
}

// A marked program inside a line: it gets no screen, at once or later, and so no line.
TEST(a_line_inside_a_line) {
    fresh_marked(true);
    out_pipe = true;                    // as in every captured line
    native("native /prog");
    loaded();
    for (int i = 0; i < 2; i++) {
        asks_line("mem", 100);
        CHECK_EQ(answer(), -SOS_ENOTTY);
        for (int k = 0; k < 3 * i; k++)
            step(false);
        screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
        CHECK(step(false) && !fs.ops);
        CHECK_EQ(answer(), -SOS_ENOTTY);
    }
    CHECK_EQ(lines_begun, 0);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    out_pipe = false;
    nothing_held();
}

// The mark is the started file's: not another program's that runs beside it, nor the last one's in that place.
TEST(the_mark_is_its_own_files) {
    fresh_marked(true);
    const uint32_t none = 0;
    const char *why = NULL;
    uint32_t n, at = load_more_at(file, (uint32_t)file_len, &n, &why);
    memcpy(file + at + 24, &none, 4);
    CHECK_EQ(fs_mem_put("/plain", file, file_len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/plain", 0755), FS_OK);
    for (int i = 0; i < 2; i++) {
        native("native /prog");
        loaded();
        asks_line("mem", 100);
        CHECK_EQ(answer(), -SOS_ENOTTY);        // marked: only the screen is missing
        if (i)
            core1_ends(NATIVE_EXITED, 0);
        while (i && step(false)) {}
        const unsigned marked = cur;
        native("native /plain");
        loaded();
        asks_line("mem", 100);
        CHECK_EQ(answer(), -SOS_EACCES);
        core1_ends(NATIVE_EXITED, 0);
        while (step(false)) {}
        cur = marked;
        if (!i)
            core1_ends(NATIVE_EXITED, 0);
        while (!i && step(false)) {}
    }
    nothing_held();
}

// One that reads a pipe may have its screen, but the shell's line is taken.
TEST(a_line_beside_a_pipe) {
    fresh_marked(true);
    in_pipe = true;
    screen_open();
    asks_line("mem", 100);
    CHECK_EQ(answer(), -SOS_EBUSY);
    CHECK_EQ(lines_begun, 0);
    line_job = job ? job : line_job;
    core1_ends(NATIVE_EXITED, 0);
    line_screen = false;
    for (int i = 0; i < 10 && fs.ops; i++)
        view();
    while (step(false)) {}
    polls(3);
    in_pipe = false;
    nothing_held();
}

TEST(a_line_that_isnt_one) {
    fresh_marked(true);
    screen_open();
    struct { sos_run_t q; uint32_t more; } r;
    for (int i = 0; i < 9; i++) {
        memset(&r, 0, sizeof r);
        r.q = (sos_run_t){ .bytes = sizeof r.q, .keep = 100, .line = "mem" };
        uint32_t n = sizeof r.q;
        switch (i) {
        case 0: n = sizeof r.q - 4; r.q.bytes = n; break;
        case 1: r.q.bytes = 4; break;
        case 2: r.q.flags = 2; break;
        case 3: r.q.keep = 0; break;
        case 4: r.q.keep = SOS_RUN_KEEP_MAX + 1; break;
        case 5: memset(r.q.line, 'x', sizeof r.q.line); break;
        case 6: memset(r.q.line, 'x', SHELL_LINE_MAX + 1); break;
        case 7: strcpy(r.q.line, "mem\nreboot"); break;
        default: n = r.q.bytes = sizeof r; r.more = 1; break;
        }
        screen_asks(SOS_CALL_RUN, 0, 0, &r, n);
        CHECK(view());
        CHECK_EQ(answer(), -SOS_EINVAL);
    }
    CHECK_EQ(lines_begun, 0);
    // More that is zero is a later version's; and the longest line.
    memset(&r, 0, sizeof r);
    r.q = (sos_run_t){ .bytes = sizeof r, .keep = SOS_RUN_KEEP_MAX };
    memset(r.q.line, 'x', SHELL_LINE_MAX);
    screen_asks(SOS_CALL_RUN, 0, 0, &r, sizeof r);
    CHECK(view());
    CHECK_EQ(answer(), SOS_RUN_HANDLE);
    CHECK_EQ(strlen(line_was), SHELL_LINE_MAX);
    program_ends();
}

// --- a line whose output goes through (SOS_RUN_THROUGH) ---

static void fresh_through(unsigned passes) {
    fresh_marked(true);
    through = NULL;
    through_no = NULL;
    through_is = SHELL_SUB_DONE;
    through_passes = passes;
    throughs = through_cut = through_left = 0;
    through_kills = false;
    native("native /prog");
    loaded();
}

static void asks_through(const char *line) {
    sos_run_t q = { .bytes = sizeof q, .flags = SOS_RUN_THROUGH };
    snprintf(q.line, sizeof q.line, "%s", line);
    screen_asks(SOS_CALL_RUN, 0, 0, &q, sizeof q);
}

static void runs_through(const char *line) {
    asks_through(line);
    CHECK(waits());                     // not in the poll: in the step of its job
    CHECK(step(false));
    CHECK_EQ(answer(), SOS_RUN_HANDLE);
}

static void closes(int32_t is) {
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, is);
}

static void through_ends(void) {
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    polls(3);
    CHECK(!through);
    nothing_held();
}

TEST(a_line_goes_through) {
    fresh_through(3);
    strcpy(sh.cwd, "/elsewhere");       // as after `make &` and a `cd`: the program's own counts
    runs_through("cc -c a.c");
    strcpy(sh.cwd, "/");
    CHECK(!strcmp(through_line, "cc -c a.c") && !strcmp(through_cwd, "/"));
    CHECK_EQ(info().state, SOS_RUN_GOES_ON);
    CHECK_EQ(call(SOS_CALL_READ, SOS_RUN_HANDLE, 100, NULL).value, -SOS_EAGAIN);
    closes(-SOS_EBUSY);                 // only its job's step could end it
    CHECK_EQ(call(SOS_CALL_READ, 0, 100, NULL).value, -SOS_EBUSY);      // no question and no screen between its words
    CHECK_EQ(call(SOS_CALL_SCREEN_OPEN, 4, 0, NULL).value, -SOS_EBUSY);
    through_passes = 9;
    job_wait()->at = now + 3600ull * 1000000;       // an hour's `sleep`: its job still looks every second
    CHECK(step(false));
    CHECK(job_wait()->at <= now + 1000000);
    *job_wait() = (shell_wait_t){ 0 };
    through_passes = 3;
    asks_through("second");
    CHECK(step(false));
    CHECK_EQ(answer(), -SOS_EBUSY);
    asks_poll(SOS_POLL_LINE, SOS_POLL_READ, SOS_POLL_FOREVER);
    for (int i = 0; i < 5 && waits(); i++) {
        CHECK(step(false));
        native_poll();
    }
    CHECK_EQ(answer(), 1);
    sos_run_info_t i = info();
    CHECK(i.state == SOS_RUN_OVER && !i.flags && !i.len && !i.why[0]);
    CHECK_EQ(call(SOS_CALL_READ, SOS_RUN_HANDLE, 100, NULL).value, 0);
    closes(0);
    // The ways it may end, at once or later.
    static const struct { shell_sub_result_t is; uint32_t state, flags; const char *why; } ways[] = {
        { SHELL_SUB_DONE, SOS_RUN_OVER, 0, "" }, { SHELL_SUB_FAILED, SOS_RUN_OVER, SOS_RUN_FAILED, "" },
        { SHELL_SUB_ASKED, SOS_RUN_REFUSED, 0, "asks a question" }, { SHELL_SUB_SCREEN, SOS_RUN_REFUSED, 0, "needs the screen" },
    };
    for (unsigned k = 0; k < 8; k++) {
        through_is = ways[k / 2].is;
        through_passes = k % 2;
        runs_through("x");
        if (k % 2)
            CHECK(step(false));
        i = info();
        CHECK(i.state == ways[k / 2].state && i.flags == ways[k / 2].flags && !strcmp(i.why, ways[k / 2].why));
        closes(0);
    }
    through_no = "x isn't a command";
    runs_through("x");
    CHECK(info().state == SOS_RUN_REFUSED && info().flags == SOS_RUN_UNBEGUN && !strcmp(info().why, through_no));
    through_ends();
}

TEST(who_may_run_a_line_through) {
    // Without a screen it may; also where no screen opens.
    static const shell_io_t nobody_there = { .unattended = true };
    static shell_bg_t entry;
    fresh_through(0);
    out_pipe = true;
    runs_through("x");
    closes(0);
    out_pipe = false;
    sh.jobs.cur = &entry;
    runs_through("x");
    closes(0);
    sh.jobs.cur = NULL;
    const shell_io_t *was = sh.io;
    sh.io = &nobody_there;
    runs_through("x");
    closes(0);
    sh.io = was;
    CHECK_EQ(throughs, 3);
    sh.login_uid = 1001;
    asks_through("x");
    CHECK(step(false));
    CHECK_EQ(answer(), -SOS_EACCES);
    sh.login_uid = 1000;
    as_root(true);
    asks_through("x");
    CHECK(step(false));
    CHECK_EQ(answer(), -SOS_EACCES);
    as_root(false);
    sh.program_through = true;          // it is in such a line itself
    asks_through("x");
    CHECK(step(false));
    CHECK_EQ(answer(), -SOS_EPERM);
    asks_through("");                   // the same for no line, which is how a program asks
    CHECK(step(false));
    CHECK_EQ(answer(), -SOS_EPERM);
    sh.program_through = false;
    asks_through("");
    CHECK(step(false));
    CHECK_EQ(answer(), -SOS_EINVAL);
    sos_run_t q = { .bytes = sizeof q, .flags = SOS_RUN_THROUGH, .keep = 1, .line = "x" };      // nothing is kept
    screen_asks(SOS_CALL_RUN, 0, 0, &q, sizeof q);
    CHECK(step(false));
    CHECK_EQ(answer(), -SOS_EINVAL);
    q.keep = 0;
    q.flags = SOS_RUN_THROUGH | 2;
    screen_asks(SOS_CALL_RUN, 0, 0, &q, sizeof q);
    CHECK(step(false));
    CHECK_EQ(answer(), -SOS_EINVAL);
    CHECK_EQ(throughs, 3);
    through_ends();
    fresh_marked(false);                // not marked
    native("native /prog");
    loaded();
    asks_through("x");
    CHECK_EQ(answer(), -SOS_EACCES);
    through_ends();
    fresh_marked(true);                 // with a screen its output would go over it
    screen_open();
    asks_through("x");
    CHECK_EQ(answer(), -SOS_EBUSY);
    program_ends();
    CHECK_EQ(throughs, 3);
}

// Ctrl-C ends the line, and the program may clean up: nobody's any more, with its files, and not for long.
TEST(a_stopped_program_cleans_up) {
    for (int how = 0; how < 4; how++) {
        fresh_through(1000);
        runs_through("cc -c a.c");
        if (how == 1) {                 // between two lines: the same
            through_passes = 1;
            CHECK(step(false));
            closes(0);
        }
        CHECK(!step(true));
        CHECK(!through && through_cut == (how != 1));
        CHECK(place.state == CORE1_RUNNING && !place.stop && native_stopping());
        if (how != 1) {
            CHECK_EQ(info().state, SOS_RUN_STOPPED);
            closes(0);
        }
        asks_through("more");           // no other line
        CHECK_EQ(answer(), -SOS_ENOTTY);
        CHECK(call(SOS_CALL_MKDIR, 0777, 0, "/made").value == 0);       // but its files are
        // Another one that runs lines has to wait for it: what it is about to remove would look finished.
        err_out[0] = '\0';
        if (how == 2) {
            native("native /prog");
            CHECK(strstr(err_out, "still cleaning up: try again in a second"));
        }
        if (how == 3) {                 // it takes too long
            now += 4900000;
            polls(1);
            CHECK(!place.stop);
            now += 200000;
            polls(1);
            CHECK(place.stop);
            core1_ends(NATIVE_STOPPED, 0);
        } else {
            core1_ends(NATIVE_EXITED, 2);
        }
        polls(5);
        CHECK(!native_stopping());
        nothing_held();
    }
    // Root's: the log still knows who it was. Another user needn't wait for it.
    fresh_marked(true);
    through = NULL;
    through_passes = 1000;
    sh.login_uid = 0;
    strcpy(sh.login_user, "root");
    native("native /prog");
    loaded();
    runs_through("slow");
    log_all[0] = '\0';
    CHECK(!step(true));
    CHECK_EQ(call(SOS_CALL_LOG, 0, 0, "removed a.o").value, 0);
    CHECK(strstr(log_all, "prog: removed a.o, by root as root on the console\n"));
    records = 0;                        // (what it ran is there)
    (void)call(SOS_CALL_UNLINK, 0, 0, "/sys/a.part");       // there or not
    CHECK(!records && strstr(log_all, "native: /prog: asks to change /sys/a.part, by root as root on the console\n"));
    sh.login_uid = 1000;
    err_out[0] = '\0';
    native("native /prog");
    CHECK(!strstr(err_out, "cleaning up") && cur == 1);
    loaded();
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    cur = 0;
    core1_ends(NATIVE_EXITED, 0);
    polls(5);
    nothing_held();
    // One that waits for its person, or shows how far it is, as they leave: it is told, and may clean up.
    for (int what = 0; what < 3; what++) {
        fresh_through(1);
        runs_through("true");
        CHECK(step(false));
        closes(0);
        if (what == 2) {
            t->req = (openfiles_req_t){ .number = SOS_CALL_PROGRESS, .arg = { 1 }, .len = 1 };
            t->aside->data[0] = 'x';
            t->mail = NATIVE_ASKED;
            native_poll();
        } else {
            screen_asks(SOS_CALL_READ, 0, 100, NULL, 0);
            if (what == 0)
                CHECK(waits());
        }
        if (what == 1)
            CHECK(!step(false));        // the question is there
        if (what == 1)
            person(NULL);
        else
            CHECK(!step(true));
        polls(1);
        CHECK(place.state == CORE1_RUNNING && !place.stop);
        CHECK_EQ(answer(), what == 2 ? -SOS_ENOTTY : 0);
        CHECK_EQ(call(SOS_CALL_READ, 0, 100, NULL).value, 0);
        core1_ends(NATIVE_EXITED, 2);
        polls(5);
        nothing_held();
    }
    // One that has run no line ends at once, as ever.
    fresh_through(0);
    CHECK(!step(true));
    CHECK(place.stop);
    core1_ends(NATIVE_STOPPED, 0);
    polls(5);
    nothing_held();
}

// However else the program goes, its line goes in the next step of its job.
TEST(a_line_that_goes_through_ends_with_its_program) {
    for (int how = 0; how < 7; how++) {
        fresh_through(1000);
        runs_through("slow");
        switch (how) {
        case 0: core1_ends(NATIVE_EXITED, 0); break;
        case 1: core1_ends(NATIVE_FAULTED, 0); break;
        case 2: CHECK(!kill_it(last_id)); break;
        case 6:
            through_exits = true;
            CHECK(!step(false));
            through_exits = false;
            CHECK(!through && through_cut == 1 && !through_left);
            nothing_held();
            continue;
        case 3: through_kills = true; CHECK(step(false)); through_kills = false; break;     // by the line itself
        default:                        // `kill`, and its job has no step (Ctrl-Z): the program's place is free, the line is the job's
            CHECK(!kill_it(last_id));
            core1_ends(NATIVE_STOPPED, 0);
            polls(3);
            now += 60u * 1000000;
            polls(3);
            CHECK(!native_stopping() && place.state != CORE1_RUNNING);
            break;
        }
        CHECK(through && !through_cut);
        if (how == 5)
            CHECK(!step(true));         // then it is cancelled, not gone on with
        else
            CHECK(step(false) || how < 2 || how == 4);
        CHECK(!through && through_cut == 1);
        if (place.state == CORE1_RUNNING)
            core1_ends(NATIVE_STOPPED, 0);
        while (step(false)) {}
        polls(3);
        CHECK(through_cut == 1 && !through_left);
        nothing_held();
    }
    fresh_through(1000);                // its shell goes without having ended the job first: no step of the line then
    runs_through("slow");
    native_forget(&sh);
    CHECK(!through && through_left == 1 && !through_cut);
    job = NULL;
    core1_ends(NATIVE_STOPPED, 0);
    polls(5);
    nothing_held();
}

// What a program says in the log: its name before it and who started it behind it.
TEST(a_program_writes_to_the_log) {
    fresh_marked(false);
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_LOG, 0, 0, "installed tar\033[2J\n 1.0").value, 0);
    CHECK(!records && strstr(log_all, "ann's prog: installed tar") && !strchr(log_all, '\033'));
    unsigned in = 1;
    while (in < 300 && !call(SOS_CALL_LOG, 0, 0, "again").value)
        in++;
    CHECK(in > 90 && in < 110);
    CHECK_EQ(call(SOS_CALL_LOG, 0, 0, "again").value, -SOS_EAGAIN);
    log_all[0] = '\0';
    now += LOG_SPARE_US;
    CHECK_EQ(call(SOS_CALL_LOG, 0, 0, "later").value, 0);
    CHECK(strstr(log_all, "programs: 2 entries were left out before this\n") && strstr(log_all, "ann's prog: later\n"));
    now += 10 * (uint64_t)LOG_SPARE_US;
    log_all[0] = '\0';                   // a long one goes on in the next line, and each says whose it is
    char longest[SOS_LOG_TEXT + 1] = "";
    while (strlen(longest) < SOS_LOG_TEXT)
        strcat(longest, strlen(longest) == 130 ? ", by root " : "0123456789");
    CHECK_EQ(call(SOS_CALL_LOG, 0, 0, longest).value, 0);
    unsigned rows = 0;
    for (const char *l = log_all; *l; l = strchr(l, '\n') + 1, rows++)
        CHECK(!strncmp(l, "ann's prog: ", 12) && strcspn(l, "\n") < 139);
    CHECK(rows == 3 && strstr(log_all, "...") && strstr(log_all, "456789\n"));
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    native("native /prog");             // another start has no entries of its own
    loaded();
    in = 0;
    while (in < 300 && !call(SOS_CALL_LOG, 0, 0, "again").value)
        in++;
    CHECK(in < 20);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    fresh_marked(false);                // root's are where root's changes are, whatever the others have said
    sh.login_uid = 0;
    strcpy(sh.login_user, "root");
    native("native /prog");
    loaded();
    CHECK_EQ(call(SOS_CALL_LOG, 0, 0, "removed tar").value, 0);
    CHECK(records == 1 && recorded_as == 0 && !strcmp(recorded[0], "prog: removed tar") && !log_all[0]);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    nothing_held();
}

// However the program goes, or only its screen: the line goes first, once.
TEST(the_line_ends_with_its_program) {
    for (int how = 0; how < 12; how++) {
        fresh_marked(true);
        screen_open();
        line_passes = 1000;
        runs_line("slow");
        CHECK(view() && line_of == &sh);
        switch (how) {
        case 0: core1_ends(NATIVE_EXITED, 0); break;
        case 1: core1_ends(NATIVE_FAULTED, 0); break;
        case 2: CHECK(!kill_it(last_id)); break;
        case 3: key(0x1c); break;                       // Ctrl-Backslash
        case 4: screen_ends(true); break;               // the session's end, `logout <n>`, a connection gone under sudo
        case 5:
            CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
            CHECK(!line_of);
            break;
        case 6: screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0); break;
        case 7:                                         // its shell forgets it
            native_forget(&sh);
            CHECK(!line_of);
            break;
        case 8:                                         // the line kills its own program, in its step
            line_kills = true;
            kills = last_id;
            CHECK(view());
            line_kills = false;
            break;
        case 9:                                         // `kill`, and its terminal takes nothing any more: freed under its screen
            CHECK(!kill_it(last_id));
            core1_ends(NATIVE_STOPPED, 0);
            polls(3);
            now += 60u * 1000000;
            polls(3);
            CHECK(!line_of && lines_cut == 1);
            break;
        case 10:                                        // its shell forgets it in the line's own step
            line_forgets = true;
            CHECK(view());
            CHECK(!line_of);
            break;
        default:                                        // Ctrl-C, which it never takes
            key(0x03);
            CHECK(view());
            now += 6 * 1000000;
            break;
        }
        for (int i = 0; i < 10 && fs.ops && how != 5; i++)
            view();
        CHECK(!line_of);
        CHECK_EQ(lines_cut, 1);
        if (t && t->mail == NATIVE_ANSWERED)
            t->mail = NATIVE_NO_MAIL;
        if (how == 6) {                                 // the program goes on: its handle says so
            CHECK(info().state == SOS_RUN_REFUSED && !strcmp(info().why, "it was ended"));
            CHECK_EQ(call(SOS_CALL_READ, SOS_RUN_HANDLE, 100, NULL).value, 0);
        }
        if (t && place.state == CORE1_RUNNING)
            core1_ends(how == 5 || how == 6 ? NATIVE_EXITED : NATIVE_STOPPED, 0);
        for (int i = 0; i < 10 && fs.ops; i++)
            view();
        while (step(false)) {}
        polls(3);
        CHECK_EQ(lines_cut, 1);
        CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
        nothing_held();
    }
}

// The keys are the program's while its line runs, which another program's place doesn't change.
TEST(keys_while_a_line_runs) {
    fresh_marked(true);
    screen_open();
    line_passes = 1000;
    runs_line("slow");
    const sos_poll_t l[2] = { { SOS_POLL_KEYS, SOS_POLL_READ, 0 }, { SOS_POLL_LINE, SOS_POLL_READ, 0 } };
    screen_asks(SOS_CALL_POLL, SOS_POLL_FOREVER, 0, l, sizeof l);
    CHECK(view() && waits());
    key('q');
    native_poll();
    CHECK_EQ(answer(), 1);
    sos_poll_t is[2];
    memcpy(is, t->aside->data, sizeof is);
    CHECK(is[0].got == SOS_POLL_READ && !is[1].got);
    program_ends();
    CHECK_EQ(lines_cut, 1);
}

// Root's program: each different line is in the log once, two words of each command.
TEST(roots_lines_are_logged) {
    fresh_marked(true);
    sh.login_uid = 0;
    strcpy(sh.login_user, "root");
    screen_open();
    for (int i = 0; i < 3; i++) {
        runs_line("user list");
        CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    }
    CHECK(records == 1 && recorded_as == 0 && !strcmp(recorded[0], "prog runs: user list"));
    runs_line("mem; secret add word hidden");
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    CHECK(records == 3 && !strcmp(recorded[1], "prog runs: mem") && !strcmp(recorded[2], "prog runs: secret add ..."));
    runs_line("user list");
    CHECK_EQ(records, 3);
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    // Many: some are left out, and that is said once.
    for (int i = 0; i < 300; i++) {
        char line[32];
        snprintf(line, sizeof line, "mem %d", i);
        runs_line(line);
        CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    }
    CHECK(records > 90 && records < 110);
    // Each part of a line counts, and later the number is said.
    char many[SHELL_LINE_MAX + 1];
    for (int i = 0; i < 20; i++) {
        int n = snprintf(many, sizeof many, "x%d", i);
        while (n + 3 < SHELL_LINE_MAX)
            n += snprintf(many + n, sizeof many - (size_t)n, ";a");
        runs_line(many);
        CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    }
    CHECK(records < 110);
    const unsigned before = records;
    now += LOG_SPARE_US;
    runs_line("mem again");
    CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
    CHECK_EQ(records, before + 2);
    // One that was left out isn't known: it is said as soon as there is room again, and then no more.
    for (int i = 0; i < 4; i++) {
        if (i == 2)
            now += LOG_SPARE_US;
        runs_line("user add mallory");
        CHECK_EQ(call(SOS_CALL_CLOSE, SOS_RUN_HANDLE, 0, NULL).value, 0);
        CHECK_EQ(records, before + (i < 2 ? 3 : 5));
    }
    program_ends();
}

// Its record is freed inside the shell's step: at its start, in a later step, in the step that ends it.
TEST(a_line_freed_in_its_own_step) {
    fresh_marked(true);
    sos_run_t q = { .bytes = sizeof q, .keep = 100, .line = "slow" };
    for (int how = 0; how < 4; how++) {
        progrun_t *r = heap_zalloc_in(HEAP_NATIVE, HEAP_BULK, sizeof *r);
        const size_t held = heap_tag_used(HEAP_NATIVE);
        line_passes = how == 1 ? 0 : 100;
        line_gives = "text";
        line_frees = how < 2 ? r : NULL;
        CHECK_EQ(progrun_start(r, &sh, "prog", "/", (const uint8_t *)&q, sizeof q), SOS_RUN_HANDLE);
        if (how >= 2) {
            CHECK(!progrun_step(r));
            line_frees = r;
            if (how == 2)
                CHECK(progrun_step(r));
            else
                progrun_end(r);
        }
        CHECK(!line_of && !line_frees);
        CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
        CHECK(heap_tag_used(HEAP_NATIVE) < held);
    }
    nothing_held();
}

// A program that asks for a second line again and again: the first one goes on meanwhile.
TEST(a_second_line_doesnt_hold_the_first) {
    fresh_marked(true);
    screen_open();
    line_passes = 5;
    runs_line("slow");
    for (int i = 0; i < 10 && line_of; i++) {
        asks_line("mem", 100);
        CHECK(view());
        CHECK_EQ(answer(), -SOS_EBUSY);
    }
    CHECK(!line_of && lines_begun == 1);
    program_ends();
}

// It opens where the program's progress line was, which goes first.
TEST(a_screen_over_a_progress_line) {
    fresh();
    terminal = true;
    native("native /prog");
    loaded();
    CHECK(progress("1", "") > 0);
    now += 600000;
    CHECK(progress("1", "") > 0);
    err_out[0] = '\0';
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && fs.ops);
    CHECK(!strcmp(err_out, ERASE));
    fs.ops->resize(fs.self, 30, 100);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!view() && job);
    while (step(false)) {}
}

TEST(screen_refusals) {
    fresh();
    native("native /prog");
    loaded();
    screen_asks(SOS_CALL_SCREEN_DRAW, 0, 0, A_ROW, sizeof A_ROW);
    CHECK_EQ(answer(), -SOS_EINVAL);
    screen_asks(SOS_CALL_SCREEN_KEY, 100, SOS_SCREEN_FOREVER, NULL, 0);
    CHECK_EQ(answer(), -SOS_EINVAL);
    screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
    CHECK_EQ(answer(), 0);
    screen_asks(SOS_CALL_SCREEN_OPEN, 3, 0, NULL, 0);
    CHECK_EQ(answer(), -SOS_EINVAL);
    // In the background: the shell says so only in the job's own step.
    static shell_bg_t entry;
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(waits());
    sh.jobs.cur = &entry;
    CHECK(step(false) && job && !fs.ops);
    sh.jobs.cur = NULL;
    CHECK_EQ(answer(), -SOS_ENOTTY);
    no_host = true;
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && job && !fs.ops);
    CHECK_EQ(answer(), -SOS_ENOMEM);
    no_host = false;
    // Only once what it printed is out.
    core1_prints("first");
    space = 0;
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && job && !fs.ops && waits());
    space = 4096;
    CHECK(step(false) && fs.ops && !strcmp(out, "first"));
    now += 600000;
    CHECK(view());
    CHECK_EQ(answer(), 0);
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), -SOS_EBUSY);
    reads(9);
    CHECK_EQ(answer(), -SOS_EBUSY);
    screen_asks(SOS_CALL_SCREEN_KEY, 7, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), -SOS_EINVAL);
    static const uint8_t BAD[][14] = {
        { SOS_SCREEN_DRAW_END, 0, 0, 0 },                                           // no whole header
        { 0x04 | SOS_SCREEN_DRAW_END, 0, 0, 0, 0, 3, 0, 1, 0, 'n' },                // an unknown flag
        { SOS_SCREEN_DRAW_END, 0, 0, 0, 0, 4, 0, 1, 0, 'y', 5, 0, 9, 0 },           // its second row cut short
    };
    static const uint32_t LEN[] = { 4, 10, 14 };
    for (int i = 0; i < 3; i++) {
        screen_asks(SOS_CALL_SCREEN_DRAW, 0, 0, BAD[i], LEN[i]);
        CHECK(view());
        CHECK_EQ(answer(), -SOS_EINVAL);
    }
    CHECK(!row_has(3, "n") && row_has(4, "y"));
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!view());
    step(false);
    nothing_held();
    // Cron's, and a command given to ssh.
    static const shell_io_t unattended = { .unattended = true };
    fresh();
    sh.io = &unattended;
    native("native /prog");
    loaded();
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && !fs.ops);
    CHECK_EQ(answer(), -SOS_ENOTTY);
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
    // Its output is a pipe.
    fresh();
    out_pipe = true;
    native("native /prog");
    loaded();
    out_pipe = false;                           // outside its step the shell speaks of another job's output
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(waits());
    out_pipe = true;
    CHECK(step(false) && !fs.ops);
    CHECK_EQ(answer(), -SOS_ENOTTY);
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
}

// What it printed last is shown if it failed with the screen open.
TEST(last_words) {
    static const struct { native_end_t end; int status; bool shown; } S[] = {
        { NATIVE_EXITED, 1, true }, { NATIVE_EXITED, 0, false }, { NATIVE_BAD_STACK, 0, true },
        { NATIVE_STOPPED, 0, false },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        fresh();
        screen_open();
        core1_prints("prog: no memory");
        core1_ends(S[i].end, S[i].status);
        CHECK(!view() && job);
        CHECK(!strcmp(out, S[i].shown ? "prog: no memory\n" : ""));
        CHECK(!strstr(said, "bytes printed") == S[i].shown);
        step(false);
        nothing_held();
    }
    // The last 256 bytes, from a whole character on, over several passes and the ring's end.
    fresh();
    screen_open();
    char all[3001] = "", want[NATIVE_LAST + 2];
    for (int i = 0; i < 1000; i++)
        strcat(all, i % 7 ? "\u00e9." : "abc");
    for (int at = 0; at < 3000; at += 600) {
        char part[601] = "";
        memcpy(part, all + at, 600);
        core1_prints(part);
        CHECK(view());
    }
    const char *from = all + 3000 - NATIVE_LAST;
    while ((*from & 0xc0) == 0x80)
        from++;
    snprintf(want, sizeof want, "%s\n", from);
    kind->cut(job_of_place.of, "core 1 was reset");
    core1_ends(NATIVE_RUNS, 0);
    CHECK(!view());
    CHECK(!strcmp(out, want));
    step(false);
    nothing_held();
    // Closed by the program first: said then, and not again.
    fresh();
    screen_open();
    core1_prints("early");
    CHECK(view());
    screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
    CHECK(!view());
    CHECK(strstr(said, "5 bytes printed"));
    CHECK_EQ(answer(), 0);
    core1_prints("late\n");
    core1_ends(NATIVE_EXITED, 1);
    step(false);
    CHECK(!strcmp(out, "late\n"));
    nothing_held();
}

TEST(last_words_and_the_line_before) {
    // They don't go behind a line begun before the screen.
    fresh();
    native("native /prog");
    loaded();
    core1_prints("Loading");
    step(false);
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && fs.ops);
    fs.ops->resize(fs.self, 24, 80);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    core1_prints("broken\n");
    core1_ends(NATIVE_EXITED, 1);
    CHECK(!view() && !strcmp(out, "Loading\nbroken\n"));
    step(false);
    nothing_held();
    // It closed the screen, and failed before the view was gone: only the number of bytes is said.
    fresh();
    screen_open();
    core1_prints("early");
    CHECK(view());
    screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
    fs.ops->step(fs.h, fs.self);
    CHECK_EQ(answer(), 0);
    const fsview_ops_t *ops = fs.ops;
    fshost_then_fn then = fs.then;
    void *arg = fs.then_arg;
    ops->stop(fs.h, fs.self, false);
    core1_ends(NATIVE_EXITED, 1);
    ops->free(fs.self);
    free(fs.h);
    memset(&fs, 0, sizeof fs);
    then(&sh, arg, false);
    CHECK(!out[0] && strstr(said, "5 bytes printed"));
    step(false);
    nothing_held();
}

// The first shell's forgotten view closes between a Ctrl-C on the next program's screen and that one's close.
TEST(a_forgotten_screen_and_the_next) {
    fresh();
    screen_open();
    kill_first();
    core1_ends(NATIVE_STOPPED, 0);
    native_poll();
    now += 1000000;
    native_poll();
    CHECK(!taskscreen_is_open(job_arg));
    typeof(fs) first = fs;
    memset(&fs, 0, sizeof fs);
    job = NULL;
    screen_open();
    key(0x1c);
    typeof(fs) second = fs;
    fs = first;
    screen_ends(false);                 // says that it was stopped, and leaves the Ctrl-C alone
    CHECK(!place.stop);
    fs = second;
    CHECK(!view() && place.stop && strstr(said, "^\\"));
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    nothing_held();
}

// Every other way out gives the terminal back.
TEST(screen_stops) {
    // Ctrl-\, with a key asked for: nothing is answered any more.
    fresh();
    screen_open();
    core1_prints("words");
    screen_asks(SOS_CALL_SCREEN_KEY, 100, SOS_SCREEN_FOREVER, NULL, 0);
    CHECK(view());
    key(0x1c);
    native_poll();
    CHECK(waits() && !view() && !job);
    CHECK(place.stop && waits() && strstr(said, "^\\") && !strstr(out, "words"));
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    nothing_held();
    // `kill` while it waits for a key; its shell goes on.
    fresh();
    screen_open();
    screen_asks(SOS_CALL_SCREEN_KEY, 100, SOS_SCREEN_FOREVER, NULL, 0);
    CHECK(view());
    kill_first();
    CHECK(view() && waits());
    core1_ends(NATIVE_STOPPED, 0);
    CHECK(!view() && job);
    step(false);
    CHECK(strstr(said, "stopped") && failed);
    nothing_held();
    // The same, but its shell doesn't go on: freed under the view, which then closes without touching it. Another
    // program may have a screen by then.
    fresh();
    screen_open();
    kill_first();
    core1_ends(NATIVE_STOPPED, 0);
    native_poll();
    now += 1000000;
    native_poll();
    CHECK(!taskscreen_is_open(job_arg) && ends == 1);
    CHECK(!view() && !job && strstr(said, "stopped"));
    nothing_held();
    // The session is gone.
    fresh();
    screen_open();
    screen_ends(true);
    CHECK(place.stop && !job);
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    nothing_held();
}

static unsigned keys_asked;
static const char *keys_not_ready;
const char *health_keys_ready(uint32_t gates) {
    CHECK_EQ(gates, HEALTH_GATE_KEYS);
    keys_asked++;
    return keys_not_ready;
}

static bool no_random;
bool random_bytes(void *ctx, uint8_t *to, size_t len) {
    (void)ctx;
    memset(to, 0x5a, len);
    return !no_random;
}

static secret_result_t secret_is;
static unsigned secret_uid;
secret_result_t secrets_open(uint16_t uid, const char *name, const char *host, uint16_t port,
                             char to[SECRET_LEN_MAX + 1]) {
    memset(to, 0, SECRET_LEN_MAX + 1);
    secret_uid = uid;
    CHECK(!strcmp(name, "mail") && !strcmp(host, "h") && port == 443);
    if (secret_is == SECRET_OK)
        strcpy(to, "pw");
    return secret_is;
}

static void connects(void) {
    fresh();
    fake_tls_reset();
    native("native /prog");
    loaded();
    sos_connect_t a = { .bytes = sizeof a, .port = 443, .flags = SOS_CONN_TLS, .timeout_ms = 1000, .host = "h" };
    CHECK_EQ(call_in(1, SOS_CALL_READ, SOS_CONN_FIRST, 10, NULL, 0).value, -SOS_EBADF);
    CHECK_EQ(call_in(1, SOS_CALL_CONNECT, 0, 0, (const char *)&a, sizeof a).value, SOS_CONN_FIRST);
    fake_tls[0].state = TLS_READY;
}

static void waits_for(uint32_t ms) {
    sos_poll_t l = { .handle = SOS_CONN_FIRST, .want = SOS_POLL_READ };
    t->req = (openfiles_req_t){ .number = SOS_CALL_POLL, .arg = { ms }, .len = sizeof l };
    memcpy(t->aside->data, &l, sizeof l);
    t->mail = NATIVE_ASKED;
    polls(5);
    CHECK_EQ(t->mail, NATIVE_ASKED);
}

// Whose a program's connection is: its starter's.
TEST(roots_connections) {
    for (int root = 0; root < 2; root++) {
        fresh();
        fake_tls_reset();
        if (root) {
            sh.login_uid = 0;
            strcpy(sh.login_user, "root");
        }
        native("native /prog");
        loaded();
        sos_connect_t a = { .bytes = sizeof a, .port = 80, .flags = SOS_CONN_TLS, .timeout_ms = 1000, .host = "h" };
        CHECK_EQ(call_in(1, SOS_CALL_CONNECT, 0, 0, (const char *)&a, sizeof a).value, SOS_CONN_FIRST);
        CHECK_EQ(fake_tls_use, root ? TLS_ROOT : TLS_USER);
        a.flags = SOS_CONN_PLAIN;
        CHECK_EQ(call_in(1, SOS_CALL_CONNECT, 0, 0, (const char *)&a, sizeof a).value, SOS_CONN_FIRST + 1);
        CHECK_EQ(fake_tls_use, root ? TLS_ROOT : TLS_USER);
        core1_ends(NATIVE_EXITED, 0);
        CHECK(!step(false));
        nothing_held();
    }
}

TEST(connections) {
    connects();
    CHECK_EQ(call(SOS_CALL_OPEN, 0, 0, "/prog").value, 3);      // files have their own numbers
    CHECK_EQ(call(SOS_CALL_WRITE, SOS_CONN_FIRST, 0, "GET").value, 3);
    CHECK(fake_tls[0].sent_len == 3 && !memcmp(fake_tls[0].sent, "GET", 3));
    CHECK_EQ(call(SOS_CALL_READ, SOS_CONN_FIRST, 10, NULL).value, -SOS_EAGAIN);
    waits_for(50);
    CHECK_EQ(due_at, now + 50000);
    fake_tls_gives(&fake_tls[0], "200");
    polls(1);
    CHECK_EQ(t->mail, NATIVE_ANSWERED);
    CHECK_EQ(t->ans.value, 1);
    t->mail = NATIVE_NO_MAIL;
    openfiles_ans_t r = call(SOS_CALL_READ, SOS_CONN_FIRST, 10, NULL);
    CHECK(r.value == 3 && r.len == 3 && !memcmp(t->aside->data, "200", 3));
    waits_for(50);
    now += 50000;
    polls(1);
    CHECK(t->mail == NATIVE_ANSWERED && !t->ans.value);
    t->mail = NATIVE_NO_MAIL;
    fake_tls[0].room = 0;               // what it wrote goes out while it calculates
    CHECK_EQ(call(SOS_CALL_WRITE, SOS_CONN_FIRST, 0, "later").value, 5);
    fake_tls[0].room = 100;
    polls(1);
    CHECK_EQ(fake_tls[0].sent_len, 8);
    r = call(SOS_CALL_RANDOM, 1000, 0, NULL);
    CHECK(r.value == 256 && r.len == 256 && t->aside->data[255] == 0x5a);
    no_random = true;
    r = call(SOS_CALL_RANDOM, 10, 0, NULL);
    CHECK(r.value == -SOS_EIO && !r.len);
    r = call(SOS_CALL_RANDOM_KEY, 10, 0, NULL);
    CHECK(r.value == -SOS_EIO && !r.len);
    no_random = false;
    CHECK_EQ(keys_asked, 1);            // RANDOM doesn't ask
    r = call(SOS_CALL_RANDOM_KEY, 1000, 0, NULL);
    CHECK(r.value == 256 && r.len == 256 && t->aside->data[255] == 0x5a);
    keys_not_ready = "trng";            // the check failed: nothing, though there would be numbers
    memset(t->aside->data, 0, 32);
    r = call(SOS_CALL_RANDOM_KEY, 32, 0, NULL);
    CHECK(r.value == -SOS_EIO && !r.len && !t->aside->data[0] && keys_asked == 3);
    CHECK_EQ(call(SOS_CALL_RANDOM, 32, 0, NULL).value, 32);
    keys_not_ready = NULL;
    core1_ends(NATIVE_EXITED, 0);       // left open
    while (step(false)) {}
    CHECK_EQ(fake_tls_opened, 1);
    CHECK_EQ(fake_tls_closed, 1);
    nothing_held();
    native("native /prog");             // the next one has none of them
    loaded();
    CHECK_EQ(call(SOS_CALL_READ, SOS_CONN_FIRST, 10, NULL).value, -SOS_EBADF);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    nothing_held();
}

// Its user's, whoever that is, and not left in what core 1 shares.
TEST(a_secret) {
    static const struct { secret_result_t is; int32_t want; } S[] = {
        { SECRET_NONE, -SOS_ENOENT }, { SECRET_OTHER_SERVER, -SOS_EACCES }, { SECRET_SHUT, -SOS_EIO },
        { SECRET_NO_MEMORY, -SOS_ENOMEM }, { SECRET_FAILED, -SOS_EIO }, { SECRET_OK, 0 },
    };
    connects();
    sos_secret_send_t a = { .bytes = sizeof a, .handle = SOS_CONN_FIRST, .form = SOS_SECRET_RAW, .name = "mail" };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++) {
        secret_is = S[i].is;
        CHECK_EQ(call_in(1, SOS_CALL_SECRET_SEND, 0, 0, (const char *)&a, sizeof a).value, S[i].want);
    }
    CHECK(fake_tls[0].sent_len == 2 && !memcmp(fake_tls[0].sent, "pw", 2));
    CHECK_EQ(memmem(t->aside->data, SOS_IO_MAX, "pw", 2), NULL);
    CHECK_EQ(secret_uid, 1000);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    nothing_held();
}

// However it ends: Ctrl-C, its session lost, `kill`. Idle, waiting, or in a close that waits.
TEST(connections_of_a_stopped_one) {
    for (int how = 0; how < 3; how++) {
        for (int at = 0; at < 3; at++) {
            connects();
            if (at == 1)
                waits_for(SOS_POLL_FOREVER);
            if (at == 2) {
                fake_tls[0].room = 0;
                CHECK_EQ(call(SOS_CALL_WRITE, SOS_CONN_FIRST, 0, "bye").value, 3);
                t->req = (openfiles_req_t){ .number = SOS_CALL_CLOSE, .arg = { SOS_CONN_FIRST } };
                t->mail = NATIVE_ASKED;
                due_at = 0;
                polls(2);
                CHECK_EQ(t->mail, NATIVE_ASKED);
                CHECK_EQ(due_at, now + 2000000);
            }
            if (how == 0)
                CHECK(!step(true));
            else if (how == 1)
                native_forget(&sh);
            else
                kill_first();
            polls(1);
            CHECK_EQ(fake_tls_closed, 0);       // not under a program that core 1 still runs
            core1_ends(NATIVE_STOPPED, 0);
            while (how == 2 && step(false)) {}
            polls(3);
            CHECK_EQ(fake_tls_closed, 1);
            nothing_held();
        }
    }
}

// While it calculates its connections open, and under its screen its waits are served.
TEST(connections_go_on) {
    connects();
    fake_tls[0].state = TLS_HANDSHAKE;
    fake_tls[0].opens_in = fake_tls[0].steps + 3;
    polls(3);
    CHECK_EQ(fake_tls[0].state, TLS_READY);
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && fs.ops);
    fs.ops->resize(fs.self, 30, 100);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    waits_for(SOS_POLL_FOREVER);
    fake_tls_gives(&fake_tls[0], "x");
    CHECK(view());
    CHECK_EQ(t->mail, NATIVE_ANSWERED);
    CHECK_EQ(t->ans.value, 1);
    t->mail = NATIVE_NO_MAIL;
    core1_ends(NATIVE_EXITED, 0);
    while (fs.ops && view()) {}
    while (step(false)) {}
    CHECK_EQ(fake_tls_closed, 1);
    nothing_held();
}

// One wait for a key, the server and a time, as a full-screen client needs it.
static void waits_for_both(int32_t first, uint32_t ms) {
    sos_poll_t l[2] = { { .handle = first, .want = SOS_POLL_READ }, { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ } };
    screen_asks(SOS_CALL_POLL, ms, 0, l, sizeof l);
    if (fs.ops)
        view();
}
static int both_got(void) {
    sos_poll_t l[2];
    CHECK_EQ(t->mail, NATIVE_ANSWERED);
    t->mail = NATIVE_NO_MAIL;
    memcpy(l, t->aside->data, sizeof l);
    CHECK_EQ(t->ans.value, (l[0].got != 0) + (l[1].got != 0));
    return l[0].got | l[1].got << 4;
}

// Ctrl-C is the program's key. One it doesn't take ends it, 5 s of its own time later.
TEST(ctrl_backslash_is_the_end_key) {
    fresh();
    screen_open();
    CHECK(fs.ops->end_key == 0x1c && !fs.ops->ctrl_c_first);
    key(0x1c);
    CHECK(!view());
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    nothing_held();
}

static bool ctrl_c_ends(void) {
    if (view())
        return false;
    CHECK(place.stop && !job && strstr(said, "^C") && dropped_rest == 1);
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    nothing_held();
    return true;
}

TEST(ctrl_c_is_a_key) {
    uint32_t k[SOS_SCREEN_KEYS_MAX];
    fresh();
    screen_open();
    // Asked for: it comes as any key, in its turn, and the program goes on for as long as it likes.
    screen_asks(SOS_CALL_SCREEN_KEY, 100, SOS_SCREEN_FOREVER, NULL, 0);
    key('a'), key(0x03), key('b');
    CHECK(view());
    CHECK_EQ(answer(), 3);
    memcpy(k, t->aside->data + 4, 12);
    CHECK(k[0] == 'a' && k[1] == 0x03 && k[2] == 'b');
    now += 60000000;
    CHECK(view());
    // Not asked for: it waits, and is taken in time.
    key(0x03);
    now += 4900000;
    CHECK(view());
    screen_asks(SOS_CALL_SCREEN_KEY, 100, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    now += 60000000;
    CHECK(view());
    // With no room among the keys that wait it takes the last one's.
    for (int i = 0; i < 300; i++)
        key('x');
    key(0x03);
    int got_c = 0;
    for (int n = 1; n > 0;) {
        screen_asks(SOS_CALL_SCREEN_KEY, 4 + 4 * SOS_SCREEN_KEYS_MAX, 0, NULL, 0);
        CHECK(view());
        n = answer();
        memcpy(k, t->aside->data + 4, 4 * (size_t)n);
        for (int i = 0; i < n; i++)
            got_c += k[i] == 0x03;
    }
    CHECK_EQ(got_c, 1);
    // Behind more keys than are asked for: it waits still, and has 5 s from then.
    for (int i = 0; i < 16; i++)
        key('x');
    key(0x03);
    now += 4000000;
    screen_asks(SOS_CALL_SCREEN_KEY, 4 + 4 * 16, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), 16);
    now += 4900000;
    CHECK(view());
    screen_asks(SOS_CALL_SCREEN_KEY, 4 + 4 * 16, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    now += 60000000;
    CHECK(view());
    // Never taken: not before 5 s, and more presses don't put it off.
    said[0] = '\0';
    dropped_rest = 0;
    key(0x03);
    for (int i = 0; i < 4; i++) {
        now += 1200000;
        key(0x03);
        CHECK(view());
    }
    CHECK(!strstr(said, "^C"));
    now += 200000;
    CHECK(ctrl_c_ends());
}

// A pass over `n` keys that the session has, each a number of its own: those the view lets in.
static int pass_of_keys(int next, int n) {
    pass_full = fs.ops->keys_wait(fs.self);
    while (n-- && !pass_full)
        key('0' + next++ % 64);
    CHECK(view());
    return next;
}

TEST(a_paste_waits_for_the_program) {
    uint32_t k[SOS_SCREEN_KEYS_MAX];
    input_drops = 0;
    fresh();
    screen_open();
    // 2,000 at once: the program gets all of them, in their order, though it thinks for 2 s in between.
    int sent = 0, got = 0;
    for (int pass = 0; got < 2000 && pass < 10000; pass++) {
        sent = pass_of_keys(sent, 2000 - sent);
        now += 100000;
        if (pass % 20)
            continue;
        screen_asks(SOS_CALL_SCREEN_KEY, 4 + 4 * SOS_SCREEN_KEYS_MAX, 0, NULL, 0);
        CHECK(view());
        int n = answer();
        memcpy(k, t->aside->data + 4, 4 * (size_t)n);
        for (int i = 0; i < n; i++)
            CHECK_EQ(k[i], '0' + got++ % 64);
    }
    CHECK_EQ(got, 2000);
    // It takes none: nothing is lost for 5 s, and a new size still has room.
    sent = pass_of_keys(0, 1000);
    CHECK(sent >= 240 && sent <= 256);
    now += 4900000;
    CHECK_EQ(pass_of_keys(sent, 1000), sent);
    fs.ops->resize(fs.self, 24, 80);
    // Then the rest comes in, and a Ctrl-C behind it is found and has its own 5 s.
    now += 200000;
    CHECK_EQ(pass_of_keys(sent, 1000), sent + 1000);
    key(0x03);
    now += 4900000;
    CHECK(view());
    bool size = false, c = false;
    for (int n = 1; n > 0;) {
        screen_asks(SOS_CALL_SCREEN_KEY, 4 + 4 * SOS_SCREEN_KEYS_MAX, 0, NULL, 0);
        CHECK(view());
        n = answer();
        memcpy(k, t->aside->data + 4, 4 * (size_t)n);
        for (int i = 0; i < n; i++) {
            size = size || k[i] == SOS_KEY_RESIZE;
            c = c || k[i] == 0x03;
        }
    }
    CHECK(size && c);
    CHECK_EQ(input_drops, 0);
    // That keys were lost is said, once it is over.
    said[0] = '\0';
    screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
    CHECK(!view());
    CHECK_EQ(answer(), 0);
    CHECK_EQ(input_drops, 0);                   // ... but it has taken all since: what is typed now is typed
    CHECK_EQ(input_lost, sent + 1000 + 1 + 1 - 256);       // (a size and a Ctrl-C too)
    // It ends in the middle of a paste: the rest isn't for the prompt.
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && fs.ops);
    fs.ops->resize(fs.self, 30, 100);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    pass_of_keys(0, 1000);
    said[0] = '\0';
    core1_prints("fine\n");
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!view());
    CHECK_EQ(input_drops, 1);
    CHECK(input_lost >= 240 && input_lost <= 256);
    CHECK(strstr(said, "5 bytes printed"));
    step(false);
    nothing_held();
}

// A program that takes its keys, but slowly: what is behind them reaches the view in bounded time all the same.
TEST(a_slow_program_does_not_hold_ctrl_backslash_back) {
    static const struct { int keys; uint64_t every; } T[] = { { 1000, 100000 }, { 1000, 4000000 }, { 3000, 4900000 }, { 1000, 6000000 } };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        fresh();
        screen_open();
        now += 10000000;
        uint64_t from = now;
        int sent = 0;
        while (sent < T[i].keys && now - from < 100000000) {
            sent = pass_of_keys(sent, T[i].keys - sent);
            now += T[i].every;
            screen_asks(SOS_CALL_SCREEN_KEY, 8, 0, NULL, 0);
            CHECK(view());
            CHECK_EQ(answer(), 1);
        }
        CHECK(now - from <= TASKSCREEN_HOLD_US + 2 * T[i].every);
        key(0x1c);
        CHECK(!view());
        core1_ends(NATIVE_STOPPED, 0);
        polls(3);
        nothing_held();
    }
}

// What is a paste at the program's end: `n` keys, `gap` apart, of which it takes `takes`.
static bool ends_amid(int n, uint64_t gap, int takes, int by) {
    input_drops = 0;
    input_lost = 99;
    fresh();
    screen_open();
    now += 10000000;
    for (int i = 0; i < n; i++) {
        now += gap;
        key('a');
        if (i < takes) {
            screen_asks(SOS_CALL_SCREEN_KEY, 8, 0, NULL, 0);
            CHECK(view());
            CHECK_EQ(answer(), 1);
        }
    }
    if (by)
        key(by);
    else
        core1_ends(NATIVE_EXITED, 0);
    CHECK(!view());
    if (by)
        core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    step(false);
    nothing_held();
    return input_drops;
}

TEST(an_end_in_the_middle_of_a_paste) {
    CHECK(!ends_amid(1, 1000, 1, 0));           // q
    CHECK(!ends_amid(10, 1000, 0, 0));          // a few typed ahead
    CHECK(ends_amid(20, 200000, 0, 0) && input_lost == 20);
    CHECK(ends_amid(40, 1000, 40, 0) && input_lost == 0);   // all taken as they came: more may follow
    CHECK(!ends_amid(40, 200000, 40, 0));       // typed
    CHECK(ends_amid(40, 1000, 0, 0x1c) && input_lost == 0); // who ends it knows
}

// The time that core 0 works on its calls isn't its own: a save on a slow card is no hang. What it waits for is.
TEST(ctrl_c_and_a_slow_call) {
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    screen_open();
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0644, "text").value, 3);
    key(0x03);
    now += 1000000;
    CHECK(view());
    // A write far behind the end: the gap is filled a piece per pass, and each pass takes 2 s here.
    CHECK_EQ(call(SOS_CALL_LSEEK, 3, SOS_SEEK_SET, NULL).value, 0);
    t->req = (openfiles_req_t){ .number = SOS_CALL_LSEEK, .arg = { 3, SOS_SEEK_SET, 200000, 0 } };
    t->mail = NATIVE_ASKED;
    native_poll();
    CHECK(answer() >= 0);
    screen_asks(SOS_CALL_WRITE, 3, 0, "x", 1);
    int slow = 0;
    while (t->mail == NATIVE_ASKED && slow < 100) {
        now += 2000000;
        CHECK(view());
        native_poll();
        slow++;
    }
    CHECK_EQ(answer(), 1);
    CHECK(slow > 3);
    CHECK(view());
    // Its own again: 1 s of it was gone.
    now += 3900000;
    CHECK(view());
    now += 200000;
    dropped_rest = 0;
    CHECK(ctrl_c_ends());
    // A wait for a connection that never answers, without the keys in it.
    connects();
    t->mail = NATIVE_NO_MAIL;
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && fs.ops);
    fs.ops->resize(fs.self, 30, 100);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    sos_poll_t l = { .handle = SOS_CONN_FIRST, .want = SOS_POLL_READ };
    screen_asks(SOS_CALL_POLL, SOS_POLL_FOREVER, 0, &l, sizeof l);
    CHECK(view());
    said[0] = '\0';
    key(0x03);
    uint64_t due = fs.ops->step(fs.h, fs.self);
    CHECK(due > now + 4900000 && due <= now + 5000000);     // it wakes for that
    now += 5000001;
    CHECK(!view() && place.stop && strstr(said, "^C"));
    core1_ends(NATIVE_STOPPED, 0);
    polls(3);
    nothing_held();
}

// A pipe into a program that has a screen: it reads while that is open, and waits for both.
static void waits_for_pipe(uint32_t ms, bool keys) {
    sos_poll_t l[2] = { { .handle = SOS_POLL_INPUT, .want = SOS_POLL_READ }, { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ } };
    screen_asks(SOS_CALL_POLL, ms, 0, l, (uint32_t)((1u + keys) * sizeof *l));
}
static int pipe_got(void) {             // bit 0: the pipe, bit 1: a key; -1: it waits
    if (t->mail == NATIVE_ASKED)
        return -1;
    sos_poll_t l[2];
    memcpy(l, t->aside->data, sizeof l);
    return answer() < 0 ? t->ans.value : l[0].got | (t->ans.len > sizeof *l ? l[1].got << 1 : 0);
}
static void piped_screen(void) {
    fresh();
    in_pipe = terminal = true;
    line_fed = line_on = line_ended = 0;
    native("native /prog");
    loaded();
    waits_for_pipe(SOS_POLL_FOREVER, true);
    CHECK_EQ(pipe_got(), -SOS_EBADF);           // no screen yet, so no keys
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    line_job = job;
    line_arg = job_arg;
    CHECK(step(false) && fs.ops && line_screen);
    fs.ops->resize(fs.self, 30, 100);
    CHECK(view());
    CHECK_EQ(answer(), 0);
}

TEST(a_screen_and_a_pipe) {
    piped_screen();
    reads(4);
    unsigned fed = line_fed;
    CHECK(view() && waits() && line_fed > fed);
    line_due = now + 700;                       // no faster than the others want it
    wake_on = 0;
    CHECK_EQ(fs.ops->step(fs.h, fs.self), line_due);
    CHECK(wake_on & WAKE_CORE1 && wake_on & 2);
    line_due = UINT64_MAX;
    piped_in = "one two";
    CHECK(view());
    CHECK(got("one "));
    // It leaves the pipe full and waits for a key alone.
    sos_poll_t k = { .handle = SOS_POLL_KEYS, .want = SOS_POLL_READ };
    screen_asks(SOS_CALL_POLL, SOS_POLL_FOREVER, 0, &k, sizeof k);
    CHECK(view() && waits());
    key('j');
    native_poll();
    CHECK_EQ(answer(), 1);
    waits_for_pipe(SOS_POLL_FOREVER, true);
    CHECK_EQ(pipe_got(), 3);
    reads(9);
    CHECK(view());
    CHECK(got("two"));
    screen_asks(SOS_CALL_SCREEN_KEY, 20, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    // Both are empty: it waits for the first of them.
    waits_for_pipe(SOS_POLL_FOREVER, true);
    CHECK(view() && view());
    CHECK_EQ(pipe_got(), -1);
    piped_in = "x";
    in_loop = true;                             // what comes wakes it at once, not when something else does
    due_at = UINT64_MAX;
    CHECK(view());
    CHECK_EQ(due_at, 0);
    in_loop = false;
    native_poll();
    CHECK_EQ(pipe_got(), 1);
    reads(9);
    CHECK(view());
    CHECK(got("x"));
    waits_for_pipe(SOS_POLL_FOREVER, true);
    CHECK(view());
    key(0x03);                                  // a key like the others
    native_poll();
    CHECK_EQ(pipe_got(), 2);
    screen_asks(SOS_CALL_SCREEN_KEY, 20, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    now += 6000000;
    CHECK(view() && !places[0].stop);           // taken: it isn't ended by it
    // The end, and it stays there. A cut input is an error.
    pipe_over = SHELL_IN_END;
    for (int i = 0; i < 2; i++) {
        waits_for_pipe(SOS_POLL_FOREVER, true);
        view();
        native_poll();
        CHECK_EQ(pipe_got(), 1);
        reads(9);
        CHECK(view());
        CHECK(got(""));
    }
    pipe_over = SHELL_IN_FAILED;
    reads(9);
    CHECK(view());
    CHECK_EQ(answer(), -SOS_EIO);
    sos_poll_t l = { .handle = SOS_POLL_INPUT, .want = SOS_POLL_WRITE };
    screen_asks(SOS_CALL_POLL, 0, 0, &l, sizeof l);
    CHECK_EQ(answer(), -SOS_EINVAL);
    // It closes the screen: the line is the shell's job again, and it may open another.
    screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
    CHECK(!view() && job && line_on == 1 && !line_screen);
    CHECK_EQ(answer(), 0);
    waits_for_pipe(0, false);
    CHECK_EQ(pipe_got(), 1);
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && fs.ops && line_screen);
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!view() && line_on == 2);
    step(false);
    CHECK(!line_ended);
    nothing_held();
}

TEST(ends_of_a_screen_and_a_pipe) {
    // Ctrl-\, and the session's end: the whole line.
    for (int session = 0; session < 2; session++) {
        piped_screen();
        waits_for_pipe(SOS_POLL_FOREVER, true);
        CHECK(view());
        if (session) {
            screen_ends(true);
        } else {
            key(0x1c);
            CHECK(!view());
        }
        CHECK(line_ended == 1 && !line_on && place.stop);
        core1_ends(NATIVE_STOPPED, 0);
        polls(3);
        nothing_held();
    }
    // `kill`: that one alone, as the line sees it.
    piped_screen();
    place.stop = true;
    core1_ends(NATIVE_STOPPED, 0);
    CHECK(!view());
    CHECK(line_on == 1 && !line_ended);
    step(false);
    nothing_held();
    // No memory for the screen: the line stays the shell's.
    fresh();
    in_pipe = terminal = no_host = true;
    native("native /prog");
    loaded();
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && !fs.ops && !line_screen);
    CHECK_EQ(answer(), -SOS_ENOMEM);
    no_host = false;
    core1_ends(NATIVE_EXITED, 0);
    step(false);
    nothing_held();
    // Without a pipe there is nothing to wait for.
    fresh();
    screen_open();
    waits_for_pipe(0, false);
    CHECK_EQ(answer(), -SOS_EBADF);
    core1_ends(NATIVE_EXITED, 0);
    while (fs.ops && view()) {}
    while (step(false)) {}
    nothing_held();
}

TEST(keys_and_connections) {
    connects();
    waits_for_both(SOS_CONN_FIRST, 0);
    CHECK_EQ(t->ans.value, -SOS_EBADF);         // no screen
    t->mail = NATIVE_NO_MAIL;
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && fs.ops);
    fs.ops->resize(fs.self, 30, 100);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    waits_for_both(SOS_CONN_FIRST, SOS_POLL_FOREVER);
    CHECK(view());
    CHECK_EQ(t->mail, NATIVE_ASKED);
    wake_on = 0;                                // nothing to do for the screen until core 1 asks again, or a key
    CHECK_EQ(fs.ops->step(fs.h, fs.self), FSHOST_NONE);
    CHECK_EQ(wake_on, WAKE_CORE1);
    key('a');
    CHECK(view());
    CHECK_EQ(both_got(), SOS_POLL_READ << 4);
    waits_for_both(SOS_CONN_FIRST, SOS_POLL_FOREVER);
    CHECK_EQ(both_got(), SOS_POLL_READ << 4);   // still there: a wait takes none
    fake_tls_gives(&fake_tls[0], "x");
    waits_for_both(SOS_CONN_FIRST, 0);
    CHECK_EQ(both_got(), SOS_POLL_READ | SOS_POLL_READ << 4);
    screen_asks(SOS_CALL_SCREEN_KEY, 20, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    waits_for_both(SOS_CONN_FIRST, 0);
    CHECK_EQ(both_got(), SOS_POLL_READ);
    CHECK_EQ(call_in(1, SOS_CALL_READ, SOS_CONN_FIRST, 10, NULL, 0).value, 1);
    fs.ops->resize(fs.self, 24, 80);            // a new size is a key
    waits_for_both(SOS_CONN_FIRST, SOS_POLL_FOREVER);
    CHECK_EQ(both_got(), SOS_POLL_READ << 4);
    screen_asks(SOS_CALL_SCREEN_KEY, 20, 0, NULL, 0);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    waits_for_both(SOS_CONN_FIRST, 50);
    CHECK_EQ(t->mail, NATIVE_ASKED);
    now += 50000;
    view();
    CHECK_EQ(both_got(), 0);
    sos_poll_t l = { .handle = SOS_POLL_KEYS, .want = SOS_POLL_WRITE };
    screen_asks(SOS_CALL_POLL, 0, 0, &l, sizeof l);
    view();
    CHECK_EQ(answer(), -SOS_EINVAL);
    core1_ends(NATIVE_EXITED, 0);
    while (fs.ops && view()) {}
    while (step(false)) {}
    nothing_held();
}

#ifdef SOS_TEST_COMMANDS
#include "core/polltime.h"

static polltime_call_t timed(const char *name) {
    for (unsigned i = 0; i < sos_polltime.calls; i++)
        if (!strcmp(sos_polltime.call[i].name, name))
            return sos_polltime.call[i];
    return (polltime_call_t){ 0 };
}

// `load polls`: each look at a call is counted once, by its kind, with the time it took.
TEST(calls_are_timed) {
    connects();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    polltime_reset(&sos_polltime, 0);
    CHECK_EQ(call(SOS_CALL_OPEN, SOS_O_RDWR | SOS_O_CREAT, 0644, "new").value, 3);
    CHECK_EQ(call(SOS_CALL_READ, 3, 10, NULL).value, 0);
    CHECK_EQ(call(SOS_CALL_READ, SOS_CONN_FIRST, 10, NULL).value, -SOS_EAGAIN);
    CHECK_EQ(call(99, 0, 0, NULL).value, -SOS_ENOSYS);
    CHECK_EQ(timed("open").looks, 1);
    CHECK_EQ(timed("open").answered, 1);
    CHECK_EQ(timed("read").looks, 1);
    CHECK_EQ(timed("conn read").looks, 1);
    CHECK_EQ(timed("unknown").answered, 1);
    CHECK_EQ(timed("open").max_us, 0);
    tick = 1000;                        // each look at the clock
    CHECK_EQ(call(SOS_CALL_GETCWD, 100, 0, NULL).value, 2);
    tick = 0;
    CHECK_EQ(timed("getcwd").max_us, 2000);        // one look for served_us, one at the end
    CHECK_EQ(timed("getcwd").slow, 1);
    // A write behind a gap: a look in each pass, answered in the last. A pass without a request is no look.
    CHECK_EQ(call(SOS_CALL_LSEEK, 3, SOS_SEEK_SET, NULL).value, 0);
    t->req = (openfiles_req_t){ .number = SOS_CALL_LSEEK, .arg = { 3, SOS_SEEK_SET, 20000, 0 } };
    t->mail = NATIVE_ASKED;
    polls(1);
    t->req = (openfiles_req_t){ .number = SOS_CALL_WRITE, .arg = { 3 }, .len = 1 };
    t->mail = NATIVE_ASKED;
    unsigned passes = 0;
    for (; t->mail != NATIVE_ANSWERED && passes < 100; passes++)
        polls(1);
    t->mail = NATIVE_NO_MAIL;
    polls(5);
    CHECK(passes > 1);
    CHECK_EQ(timed("write").looks, passes);
    CHECK_EQ(timed("write").answered, 1);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    nothing_held();
}

// What the shell's job answers: the screen's calls and a pipe.
TEST(calls_of_the_job_are_timed) {
    fresh();
    screen_open();
    polltime_reset(&sos_polltime, 0);
    screen_asks(SOS_CALL_SCREEN_DRAW, 0, 0, A_ROW, sizeof A_ROW);
    tick = 1000;
    CHECK(view());
    tick = 0;
    CHECK_EQ(answer(), 0);
    CHECK_EQ(timed("screen draw").answered, 1);
    CHECK_EQ(timed("screen draw").looks, 1);
    CHECK(timed("screen draw").max_us >= 1000);
    screen_asks(SOS_CALL_SCREEN_KEY, 12, 500, NULL, 0);
    CHECK(view() && waits());
    now += 400000;                      // waiting is no work
    key('x');
    CHECK(view());
    CHECK_EQ(answer(), 1);
    CHECK_EQ(timed("screen key").answered, 1);
    CHECK_EQ(timed("screen key").max_us, 0);
    screen_asks(SOS_CALL_SCREEN_KEY, 12, 500, NULL, 0);
    polls(20);
    CHECK_EQ(timed("screen key").looks, 1);     // however many passes one waits
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!view() && job);
    step(false);
    nothing_held();
    // A line typed, and nobody there to type one.
    native("native /prog");
    loaded();
    polltime_reset(&sos_polltime, 0);
    reads(10);
    polls(5);
    CHECK(!step(false) && question);
    polls(5);
    CHECK_EQ(timed("input").looks, 0);
    person("yes");
    CHECK(got("yes\n"));
    CHECK_EQ(timed("input").looks, 1);
    CHECK_EQ(timed("input").answered, 1);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false)) {}
    nothing_held();
}
#endif

// --- several programs (docs/design/two-programs.md) ---------------------------------------------------------

static void look_at(unsigned i) { cur = i; }

// The second beside a first that is loaded and runs.
static void two(void) {
    fresh();
    native("native /prog");
    loaded();
    native("native /prog");
    CHECK(!failed && cur == 1 && t && tasks[0]);
    loaded();
}

static void all_over(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        look_at(i);
        if (!t)
            continue;
        core1_ends(NATIVE_EXITED, 0);
        CHECK(!step(false));
    }
    nothing_held();
}

TEST(two_at_once) {
    two();
    CHECK(job_args[0] != job_args[1]);
    // Each has its own files and output, and both are served in one pass.
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    static const char *const names[] = { "a", "b" };
    for (unsigned i = 0; i < 2; i++) {
        look_at(i);
        t->req = (openfiles_req_t){ .number = SOS_CALL_OPEN, .arg = { SOS_O_RDWR | SOS_O_CREAT, 0644 }, .len = 1 };
        memcpy(t->aside->data, names[i], 1);
        t->mail = NATIVE_ASKED;
    }
    memset(news, 0, sizeof news);
    native_poll();
    CHECK(news[0] == 1 && news[1] == 1);
    for (unsigned i = 0; i < 2; i++) {
        look_at(i);
        CHECK(t->mail == NATIVE_ANSWERED && t->ans.value == 3);
        t->mail = NATIVE_NO_MAIL;
        CHECK_EQ(call(SOS_CALL_WRITE, 3, 0, names[i]).value, 1);
        core1_prints(names[i]);
        step(false);
    }
    CHECK(!strcmp(out, "ab"));
    // The first ends with its file open: the second's stays.
    look_at(0);
    core1_ends(NATIVE_EXITED, 0);
    while (step(false))
        ;
    CHECK(ends == 1 && !tasks[0] && kind && fs_mem_open_files() == 1);
    look_at(1);
    CHECK_EQ(call(SOS_CALL_WRITE, 3, 0, "c").value, 1);
    native("native /prog");             // its place is free again
    CHECK(!failed && cur == 0 && t);
    loaded();
    look_at(1);
    CHECK_EQ(call(SOS_CALL_CLOSE, 3, 0, NULL).value, 0);
    all_over();
}

// --- requests for files that follow one another, in one pass ---------------------------------------------------

// Their ends, with the file each has open.
static void ends_with_files(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        look_at(i);
        if (!t)
            continue;
        core1_ends(NATIVE_EXITED, 0);
        while (step(false)) {}
    }
    nothing_held();
}

static unsigned looked, answers[CORE1_PLACES], asks_left[CORE1_PLACES];
static unsigned want_after;             // the loop is wanted at this look; 0: never
static unsigned takes_us;               // what a program needs until its next request
static char order[64];

static void ask_size(unsigned i) {
    tasks[i]->req = (openfiles_req_t){ .number = SOS_CALL_FSTAT, .arg = { 3, sizeof(sos_stat_t) } };
    tasks[i]->mail = NATIVE_ASKED;
    loop_wake(WAKE_FILE_CALL);
}

// Core 1's part: who has an answer asks again, `asks_left` times.
static bool programs_go_on(uint64_t at) {
    (void)at;
    looked++;
    now += takes_us;
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (tasks[i] && tasks[i]->mail == NATIVE_ANSWERED) {
            CHECK(tasks[i]->ans.value > 0);
            size_t n = strlen(order);
            if (n < sizeof order - 1)
                order[n] = (char)('0' + i);
            answers[i]++;
            tasks[i]->mail = NATIVE_NO_MAIL;
            if (asks_left[i]) {
                asks_left[i]--;
                ask_size(i);
            }
        }
    return !want_after || looked < want_after;
}

static void follow_begins(unsigned a, unsigned b) {
    memset(answers, 0, sizeof answers);
    memset(order, 0, sizeof order);
    looked = want_after = woken = 0;
    takes_us = 50;
    asks_left[0] = a;
    asks_left[1] = b;
    following = programs_go_on;
}

static void open_one(unsigned i, const char *name) {
    look_at(i);
    t->req = (openfiles_req_t){ .number = SOS_CALL_OPEN, .arg = { SOS_O_RDWR | SOS_O_CREAT, 0644 }, .len = 1 };
    memcpy(t->aside->data, name, 1);
    t->mail = NATIVE_ASKED;
    native_poll();
    CHECK(t->mail == NATIVE_ANSWERED && t->ans.value == 3);
    t->mail = NATIVE_NO_MAIL;
}

TEST(file_calls_follow_in_one_pass) {
    two();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    open_one(0, "a");
    open_one(1, "b");

    // One program: all its calls in one pass, and when it asks no more the wait is short and leaves nothing behind.
    follow_begins(9, 0);
    ask_size(0);
    uint64_t from = now;
    native_poll();
    CHECK_EQ(answers[0], 10);
    CHECK(tasks[0]->mail == NATIVE_NO_MAIL && !(woken & WAKE_FILE_CALL));
    CHECK(now - from <= 10 * 50 + 300 + 50);

    // Two: in turns, whoever was first. (The first two answers of a pass are seen together, in no order.)
    for (unsigned first = 0; first < CORE1_PLACES; first++) {       // each pass begins one further
        follow_begins(6, 6);
        ask_size(0);
        ask_size(1);
        native_poll();
        CHECK(answers[0] == 7 && answers[1] == 7);
        for (unsigned i = 3; i < 14; i++)
            CHECK(order[i] != order[i - 1]);
    }

    // Without end: over after 10 ms, and who waits has the next pass at once.
    follow_begins(100000, 100000);
    ask_size(0);
    ask_size(1);
    from = now;
    native_poll();
    CHECK(now - from >= 10000 && now - from <= 10000 + 2 * 50);
    CHECK((tasks[0]->mail == NATIVE_ASKED || tasks[1]->mail == NATIVE_ASKED) && woken & WAKE_FILE_CALL);
    CHECK(answers[0] + 1 >= answers[1] && answers[1] + 1 >= answers[0]);
    asks_left[0] = asks_left[1] = 0;
    native_poll();
    CHECK(tasks[0]->mail == NATIVE_NO_MAIL && tasks[1]->mail == NATIVE_NO_MAIL);

    // Something else wants the loop: at once, and the request that is there isn't forgotten.
    follow_begins(100, 0);
    want_after = 3;
    ask_size(0);
    native_poll();
    CHECK(looked == 3 && answers[0] == 3 && tasks[0]->mail == NATIVE_ASKED && woken & WAKE_FILE_CALL);
    asks_left[0] = 0;
    want_after = 0;
    native_poll();
    CHECK_EQ(tasks[0]->mail, NATIVE_NO_MAIL);

    // After a wake from outside it is one call a pass, until it has been quiet for 50 ms.
    for (unsigned i = 0; i < 4; i++) {
        follow_begins(1, 0);
        from_outside = i == 0;
        now += i < 2 ? 0 : i == 2 ? 49000 : 1000;
        ask_size(0);
        native_poll();
        CHECK_EQ(answers[0], i < 3 ? 0 : 2);
        if (i == 3)
            break;
        CHECK(!looked && tasks[0]->mail == NATIVE_ANSWERED);
        tasks[0]->mail = NATIVE_NO_MAIL;
    }

    // A program that takes long to ask again isn't waited for.
    follow_begins(0, 0);
    takes_us = 400;
    ask_size(0);
    from = now;
    native_poll();
    CHECK(looked == 1 && answers[0] == 1 && now - from <= 400 && !(woken & WAKE_FILE_CALL));
    ask_size(0);
    following = NULL;
    native_poll();
    CHECK_EQ(tasks[0]->mail, NATIVE_ANSWERED);
    tasks[0]->mail = NATIVE_NO_MAIL;
    ends_with_files();
}

static bool stopped_then(uint64_t at) {
    bool more = programs_go_on(at);
    if (looked == 2)
        core1_place_stop(&place);
    return more;
}

static unsigned other_call;             // what the first program asks once it has its answer
static bool asks_other(uint64_t at) {
    (void)at;
    now += 50;
    if (tasks[0]->mail == NATIVE_ANSWERED) {
        tasks[0]->req = (openfiles_req_t){ .number = other_call, .arg = { 0, 16 } };
        tasks[0]->mail = NATIVE_ASKED;
        looked++;
    }
    return true;
}

// Only calls of files follow, and none of a program that was stopped.
TEST(other_calls_wait_for_their_pass) {
    fresh();
    native("native /prog");
    loaded();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    open_one(0, "a");
    static const unsigned others[] = { SOS_CALL_READ, SOS_CALL_RANDOM, SOS_CALL_GETCWD };
    for (unsigned i = 0; i < sizeof others / sizeof *others; i++) {
        other_call = others[i];
        looked = 0;
        following = asks_other;
        ask_size(0);
        native_poll();
        CHECK(looked == 1 && t->mail == NATIVE_ASKED);
        following = NULL;
        t->mail = NATIVE_NO_MAIL;
    }
    // Without a request no time is lost in looking for the next.
    follow_begins(0, 0);
    rests = 0;
    native_poll();
    CHECK(!looked && rests == 1);       // ... and who comes later in the pass is told apart
    // Stopped, with a request there: it isn't served.
    follow_begins(100, 0);
    following = stopped_then;
    ask_size(0);
    native_poll();
    CHECK(answers[0] == 2 && t->mail == NATIVE_ASKED);
    following = NULL;
    CHECK(!native_file_call(&(openfiles_req_t){ .number = SOS_CALL_WRITE, .arg = { SOS_CONN_FIRST } }));
    CHECK(!native_file_call(&(openfiles_req_t){ .number = SOS_CALL_CLOSE, .arg = { SOS_CONN_FIRST + SOS_CONN_MAX - 1 } }));
    CHECK(native_file_call(&(openfiles_req_t){ .number = SOS_CALL_WRITE, .arg = { 3 } }));
    CHECK(native_file_call(&(openfiles_req_t){ .number = SOS_CALL_RENAME, .arg = { SOS_CONN_FIRST } }));
    CHECK(native_file_call(&(openfiles_req_t){ .number = SOS_CALL_KEEP }) && native_file_call(&(openfiles_req_t){ .number = SOS_CALL_RENAME_AS }));
    CHECK(native_file_call(&(openfiles_req_t){ .number = SOS_CALL_SETATTR_IF }) && native_file_call(&(openfiles_req_t){ .number = SOS_CALL_MKDIR_STAT }));
    CHECK(!native_file_call(&(openfiles_req_t){ .number = SOS_CALL_PROGRESS }));      // the shell's job draws it
    CHECK(!native_file_call(&(openfiles_req_t){ .number = SOS_CALL_POLL }));
    CHECK(!native_file_call(&(openfiles_req_t){ .number = SOS_CALL_SCREEN_DRAW }));
    ends_with_files();
}

// As many as there are places, and no more. All are served in one pass, and one's end in the middle is no other's.
TEST(all_places_taken) {
    static const char names[] = "abcdefgh";
    core1_row_t r, last = {0};
    fresh();
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0777), FS_OK);
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        native("native /prog");
        CHECK(!failed && cur == i && t);
        loaded();
    }
    native("native /prog");
    CHECK(failed && strstr(said, "no place for another program") && !native_has_room());
    memset(news, 0, sizeof news);
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        look_at(i);
        CHECK(t && row(i, &r) && r.id > last.id);
        last = r;
        t->req = (openfiles_req_t){ .number = SOS_CALL_OPEN, .arg = { SOS_O_RDWR | SOS_O_CREAT, 0644 }, .len = 1 };
        t->aside->data[0] = (uint8_t)names[i];
        t->mail = NATIVE_ASKED;
    }
    CHECK(!row(CORE1_PLACES, &r));
    native_poll();
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        look_at(i);
        CHECK(news[i] == 1 && t->mail == NATIVE_ANSWERED && t->ans.value == 3);
        t->mail = NATIVE_NO_MAIL;
    }
    CHECK(fs_mem_open_files() == CORE1_PLACES);
    CHECK(row(1, &r) && !kill_it(r.id));
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        CHECK(places[i].stop == (i == 1));
    look_at(1);
    core1_ends(NATIVE_STOPPED, 0);
    while (step(false))                 // it left its file open
        ;
    CHECK(!tasks[1] && fs_mem_open_files() == CORE1_PLACES - 1 && native_has_room());
    look_at(CORE1_PLACES - 1);
    CHECK_EQ(call(SOS_CALL_WRITE, 3, 0, "x").value, 1);
    native("native /prog");             // into the gap
    CHECK(!failed && cur == 1 && t);
    loaded();
    for (unsigned i = 0; i < CORE1_PLACES; i++) {
        look_at(i);
        if (i != 1)
            CHECK_EQ(call(SOS_CALL_CLOSE, 3, 0, NULL).value, 0);
    }
    all_over();
}

TEST(kill_with_two) {
    core1_row_t r;
    two();
    CHECK(row(1, &r));
    CHECK(kill_it(r.id + 1) && kill_it(2) && kill_it(0));      // nobody's numbers
    CHECK(!places[0].stop && !places[1].stop && !native_stopping());
    CHECK(!kill_it(r.id));
    CHECK(!places[0].stop && places[1].stop && native_stopping());
    look_at(1);
    core1_ends(NATIVE_STOPPED, 0);
    CHECK(!step(false));
    native("native /prog");             // the next one has its place, not its number
    CHECK(!failed && cur == 1 && t);
    CHECK(kill_it(r.id) && !places[0].stop && !places[1].stop);
    loaded();
    all_over();
}

// What others see of a program's row when its path is cut: the name if it is still in there, and never a directory's.
TEST(the_name_of_a_long_path) {
#define D50 "private-private-private-private-private-private-xx"
    static const struct { const char *path; int at, len; } S[] = {
        {"/" D50 "/prog", 52, 4}, {"/" D50 "/" D50 "/prog", 95, 0},
    };
    fresh();
    CHECK(fs_mkdir(&FS_SYSTEM, "/" D50) == FS_OK && fs_mkdir(&FS_SYSTEM, "/" D50 "/" D50) == FS_OK);
    CHECK(fs_set_mode(&FS_SYSTEM, "/" D50, 0755) == FS_OK && fs_set_mode(&FS_SYSTEM, "/" D50 "/" D50, 0755) == FS_OK);
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        char words[160];
        core1_row_t r = {0};
        CHECK_EQ(fs_mem_put(S[i].path, file, file_len), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, S[i].path, 0755), FS_OK);
        snprintf(words, sizeof words, "native %s secret", S[i].path);
        native(words);
        loaded();
        CHECK(row(0, &r) && !strstr(r.what, "secret") && r.name_at == S[i].at && r.name_len == S[i].len);
        CHECK(!strcmp(job_of_place.name, S[i].len ? "prog" : "a program"));     // `health`'s, which everybody reads
        all_over();
    }
}

// `ps`: one row for each, numbers that don't come back, and what each is at.
TEST(the_rows_of_two) {
    core1_row_t r = {0}, q = {0};       // as core1_row() hands them over
    fresh();
    two();
    CHECK(row(0, &r) && row(1, &q) && !row(2, &q) && row(1, &q));
    CHECK(r.id >= 100 && q.id == r.id + 1);
    CHECK(r.uid == sh.login_uid && !strcmp(r.user, "ann") && r.shell == &sh && r.line == &sh.cwd && !r.cron);
    CHECK(r.age_s == 5 && q.age_s == 6 && r.cpu_us == 7000 && q.cpu_us == 7001 && r.mem_bytes == usual());
    CHECK(!strcmp(r.what, "/prog") && r.name_at == 1 && r.name_len == 4);
    places[0].waiting = CORE1_WAIT_NONE;
    CHECK(row(0, &r) && r.state == CORE1_ROW_RUNS);
    places[0].waiting = CORE1_WAIT_SLEEP;
    CHECK(row(0, &r) && r.state == CORE1_ROW_WAITS);
    places[0].waiting = CORE1_WAIT_NONE;
    kill_first();
    CHECK(row(0, &r) && r.state == CORE1_ROW_STOPPING);
    uint32_t first = r.id;
    look_at(0);
    core1_ends(NATIVE_STOPPED, 0);
    CHECK(row(0, &r) && r.state == CORE1_ROW_ENDS && r.id == first);
    CHECK(!step(false));
    CHECK(row(0, &r) && r.id == q.id && !row(1, &q));       // the other is the first now
    native("native /prog");             // in the first one's place
    CHECK(row(0, &r) && r.id == first + 2 && row(1, &q) && q.id == first + 1);
    loaded();
    all_over();
}

// It was refused memory. If it then failed by itself, a line says so, with SOS's own figures; `time` always has it.
TEST(refused_memory) {
#define GIVES(s) " (native -m " s " gives it more, or cc -heap-size=<bytes>)\n"
    static const struct { native_end_t end; int status; uint32_t more; const char *asked; } S[] = {
        { NATIVE_EXITED, 1, 1, GIVES("256K") }, { NATIVE_FAULTED, 0, 192 * 1024, GIVES("256K") }, { NATIVE_BAD_STACK, 0, 192 * 1024 + 1, GIVES("512K") },
        { NATIVE_EXITED, -1, 192 * 1024 + 1, " KB, which isn't free now\n" },
        { NATIVE_EXITED, 2, (7u << 20) + 960 * 1024, " KB, which isn't free now\n" },     // the last that is possible
        { NATIVE_EXITED, 1, (7u << 20) + 960 * 1024 + 1, " asked for more than a program can have\n" },
        { NATIVE_EXITED, 1, UINT32_MAX, " asked for more than a program can have\n" },
        // Nothing to say: it ended well, somebody stopped it, or it was refused nothing.
        { NATIVE_EXITED, 0, 1, NULL }, { NATIVE_EXITED, 130, 1, NULL }, { NATIVE_STOPPED, 0, 1, NULL }, { NATIVE_CUT, 0, 1, NULL },
        { NATIVE_DAMAGED, 0, 1, NULL }, { NATIVE_EXITED, 1, 0, NULL }, { NATIVE_FAULTED, 0, 0, NULL },
    };
    for (size_t i = 0; i < sizeof S / sizeof *S; i++)
        for (int from = 0; from < 2; from++) {          // at a prompt; in a pipe
            fresh();
            in_pipe = from;
            n_used = 0;
            native("native -m 64K /prog secret words");
            loaded();
            const load_t *l = &t->at;
            const uint32_t has = 64, wish = S[i].more > UINT32_MAX - l->stack_low ? UINT32_MAX : l->stack_low + S[i].more;
            t->use_at = l->heap;
            t->use.to = l->heap + 1000;
            t->refused = S[i].more ? wish : l->stack_low;
            void *taken = i == 3 ? psheap_alloc(POOL_BYTES * 5 / 8) : NULL;
            core1_ends(S[i].end, S[i].status);
            CHECK(!step(false));
            char want[120];
            snprintf(want, sizeof want, "native: /prog: was refused memory: it has %u KB and asked for %s", (unsigned)has, S[i].more == 1 ? "65 KB" : "");
            const char *line = strstr(said, "was refused");
            CHECK(!line == !S[i].asked && !strstr(said, "secret"));
            if (line) {
                CHECK(strstr(said, want) && strstr(said, S[i].asked) && !strstr(line + 1, "was refused"));
                CHECK(!strcmp(strstr(said, S[i].asked), S[i].asked));   // the last thing that is said
            }
            CHECK_EQ(n_used, 1);
            CHECK_EQ(used_most.refused, !S[i].more ? 0 : S[i].more > (7u << 20) + 960 * 1024 ? UINT32_MAX : 65536 + S[i].more);
            if (taken)
                psheap_free(taken);
            nothing_held();
        }
#undef GIVES
    for (int may = 0; may < 2; may++) {                 // who may not say `native` started an installed one by its name
        fresh();
        fs_mkdir(&FS_SYSTEM, "/var");
        fs_mkdir(&FS_SYSTEM, "/var/bin");
        wish(16384);
        CHECK_EQ(fs_mem_put("/var/bin/prog", file, file_len), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var", 0755), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin", 0755), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/prog", 0755), FS_OK);
        fs_set_card_owners(FS_OWNERS_OURS);
        gate_shut = !may;
        sh.by_name = true;
        native("native /var/bin/prog");
        CHECK(!failed && t);
        loaded();
        t->refused = t->at.stack_low + 1;
        core1_ends(NATIVE_EXITED, 1);
        CHECK(!step(false));
        CHECK(strstr(said, may ? " (native -m 256K gives it more, or cc -heap-size=<bytes>)\n" : " (root can give it more: native -m 256K)\n"));
        nothing_held();
    }
    fresh();                                            // Ctrl-C: the line has gone
    native("native /prog");
    loaded();
    t->refused = UINT32_MAX;
    CHECK(!step(true));
    core1_ends(NATIVE_EXITED, 1);
    polls(3);
    CHECK(!strstr(said, "refused"));
    nothing_held();
    native("native /prog");                             // nothing of it is the next one's
    loaded();
    CHECK(!t->refused);
    all_over();
}

// What `ps` and `time` get of a program's memory; nothing of it goes to the next one in its place.
TEST(the_memory_it_uses) {
    core1_row_t r = {0};
    fresh();
    n_used = 0;
    native("native /prog");
    kind->look(jobs_of_places[0].of);           // nothing of it runs yet
    CHECK(row(0, &r) && r.mem_bytes == usual() && !r.used_bytes);
    loaded();
    kind->look(jobs_of_places[0].of);
    CHECK(row(0, &r) && !r.used_bytes);          // it has said nothing
    const load_t *l = &t->at;
    const uint32_t rest = l->mem.data.end - l->mem.code.start - (l->stack_top - l->heap);
    t->use_at = l->heap;
    t->low_sp = l->stack_top - 64;
    t->use.now = 30000;
    t->use.most = 50000;
    t->use.to = l->heap + 60000;
    CHECK(row(0, &r) && r.used_bytes == rest + 30000);
    memset((void *)(uintptr_t)l->stack_low, 0, l->stack_top - l->stack_low);
    memset((void *)(uintptr_t)(l->stack_top - 5000), 1, 4);
    CHECK(row(0, &r) && r.used_bytes == rest + 30000);          // nobody has looked
    kind->look(jobs_of_places[0].of);
    CHECK(row(0, &r) && r.used_bytes == rest + 35000 && r.mem_bytes == usual());
    t->use.now = t->use.most = t->use.to = 0xffffffff;
    CHECK(row(0, &r) && r.used_bytes <= r.mem_bytes);
    t->use.now = 0;
    t->use.most = 50000;
    t->use.to = l->heap + 60000;
    t->stack_used = 7000;
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!n_used && !step(false));
    CHECK(n_used == 1 && !strcmp(used_most.name, "prog") && used_most.most == rest + 67000 && used_most.given == usual());
    CHECK(used_most.heap == 60000 && used_most.blocks == 50000 && used_most.stack == 7000 && !used_most.at_least);
    native("native /prog");                     // the next one: nothing of the last one's, not even how deep its stack was
    memset((void *)(uintptr_t)t->at.stack_low, 1, 64);          // the loader's
    kind->look(jobs_of_places[0].of);
    loaded();
    CHECK(row(0, &r) && !r.used_bytes);
    t->use_at = t->at.heap;
    t->use.to = t->at.heap + 1000;
    CHECK(row(0, &r) && r.used_bytes == rest + 1000);
    t->use_at = t->use.to = 0;
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!step(false) && n_used == 1);
    // Its line goes before it does, by Ctrl-C: said while the line is there, as of its last call.
    native("native /prog");
    loaded();
    t->use_at = t->at.heap;
    t->use.to = t->at.heap + 1000;
    t->low_sp = t->at.stack_top - 300;
    CHECK(!step(true) && n_used == 2 && used_most.most == rest + 1300 && used_most.stack == 300 && !used_most.blocks && used_most.at_least);
    core1_ends(NATIVE_STOPPED, 0);
    native_poll();
    CHECK_EQ(n_used, 2);                        // not once more: its line's number may be another one's by now
    // A stack too large to search: not sure, unless all of it was used.
    for (int all = 0; all < 2; all++) {
        native("native /prog");
        loaded();
        t->at.stack_low = t->at.stack_top - NATIVE_STACK_LOOK - 8;
        t->use_at = t->at.heap;
        t->use.to = t->at.heap + 1000;
        t->stack_used = all ? NATIVE_STACK_LOOK + 8 : 500;
        core1_ends(NATIVE_EXITED, 0);
        CHECK(!step(false) && used_most.stack == (all ? NATIVE_STACK_LOOK + 8 : 500) && used_most.at_least == !all);
    }
    nothing_held();
}

TEST(ctrl_c_and_user_del_with_two) {
    two();
    look_at(1);
    CHECK(!step(true));                 // Ctrl-C in the second's shell
    CHECK(!places[0].stop && places[1].stop);
    core1_ends(NATIVE_STOPPED, 0);
    polls(1);
    CHECK(!tasks[1] && tasks[0]);
    all_over();
    two();
    CHECK(native_stop_user(1000) && places[0].stop && places[1].stop);
    all_over();
    two();                              // their session ends
    native_forget(&sh);
    CHECK(places[0].stop && places[1].stop && native_stopping());
    for (unsigned i = 0; i < 2; i++) {
        look_at(i);
        core1_ends(NATIVE_STOPPED, 0);
        job = NULL;
    }
    polls(1);
    nothing_held();
}

// Two from one shell that both wait for a line: one's end leaves the other's question alone.
TEST(two_questions) {
    for (int stop = 0; stop < 2; stop++) {
        two();
        for (unsigned i = 0; i < 2; i++) {
            look_at(i);
            reads(9);
            CHECK(!step(false) && question);
        }
        polls(3);
        CHECK(!places[0].stop && !places[1].stop);
        look_at(0);
        if (stop) {
            kill_first();
            core1_ends(NATIVE_STOPPED, 0);
            polls(2);
        } else {
            question = NULL;            // it went with its line
            polls(1);
            CHECK(places[0].stop);
            core1_ends(NATIVE_STOPPED, 0);
            polls(2);
        }
        CHECK(!tasks[0] && questions[1] && !places[1].stop);
        look_at(1);
        person("x");
        CHECK(got("x\n"));
        all_over();
    }
}

// Each has its screen, in a session of its own: rows, keys and Ctrl-C reach only the one they are for.
static void screen_beside(void) {
    fresh();
    screen_open();
    native("native /prog");
    CHECK(!failed && cur == 1);
    loaded();
}
static bool screen_of(unsigned i) { return taskscreen_is_open(job_args[i]); }

TEST(two_screens) {
    screen_beside();
    // Until it has one the second is as any program without.
    CHECK_EQ(call(SOS_CALL_SCREEN_DRAW, 4096, 0, NULL).value, -SOS_EINVAL);
    CHECK_EQ(call(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL).value, 0);
    reads(9);
    CHECK_EQ(t->mail, NATIVE_ASKED);    // not refused: no screen of its own is in the way
    CHECK(!step(false) && question);
    person("x");
    CHECK(got("x\n"));
    CHECK(screen_of(0) && !screen_of(1));
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(waits());
    CHECK(step(false) && fs.ops && !job);
    CHECK(fs.self != hosts[0].self);
    fs.ops->resize(fs.self, 50, 80);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    CHECK(!memcmp(t->aside->data, "\x32\0\x50\0", 4));
    CHECK(screen_of(0) && screen_of(1));
    // A row and a key.
    screen_asks(SOS_CALL_SCREEN_DRAW, 0, 0, A_ROW, sizeof A_ROW);
    CHECK(view());
    CHECK_EQ(answer(), 0);
    CHECK(row_has(1, "a?bc"));
    look_at(0);
    CHECK(!row_has(1, "a?bc"));
    for (unsigned i = 0; i < 2; i++) {
        look_at(i);
        screen_asks(SOS_CALL_SCREEN_KEY, 12, SOS_SCREEN_FOREVER, NULL, 0);
        CHECK(view() && waits());
    }
    key('k');                           // the second's
    look_at(0);
    CHECK(view() && waits());
    look_at(1);
    CHECK(view());
    CHECK_EQ(answer(), 1);
    // Ctrl-\ there, and the other's screen closes between it and its view's end: only the second is stopped.
    key(0x1c);
    look_at(0);
    key('q');
    CHECK(view());
    CHECK_EQ(answer(), 1);
    screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
    CHECK(!view());
    CHECK_EQ(answer(), 0);
    CHECK(job && !places[0].stop);
    look_at(1);
    CHECK(!view() && places[1].stop && !places[0].stop);
    CHECK(!screen_of(0) && !screen_of(1));
    core1_ends(NATIVE_STOPPED, 0);
    polls(2);
    CHECK(!tasks[1] && tasks[0]);
    all_over();
}

// The end of one, seen or unseen, leaves the other's screen as it is; and one opens again beside it.
TEST(one_screen_ends) {
    for (int unseen = 0; unseen < 2; unseen++) {
        screen_beside();
        screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
        CHECK(step(false) && fs.ops);
        fs.ops->resize(fs.self, 50, 80);
        CHECK(view());
        CHECK_EQ(answer(), 0);
        void *arg = fs.then_arg;
        look_at(0);
        void *first = fs.then_arg;
        look_at(1);
        if (unseen) {                   // its shell doesn't come to it
            kill_last();
            core1_ends(NATIVE_STOPPED, 0);
            native_poll();
            now += 1000000;
            polls(1);
            CHECK(!tasks[1] && !taskscreen_is_open(arg));
            CHECK(!view());
        } else {
            core1_ends(NATIVE_EXITED, 0);
            CHECK(!view());
            CHECK(!step(false) && !tasks[1]);
        }
        CHECK(taskscreen_is_open(first) && !places[0].stop);
        look_at(0);
        screen_asks(SOS_CALL_SCREEN_DRAW, 0, 0, A_ROW, sizeof A_ROW);
        CHECK(view());
        CHECK_EQ(answer(), 0);
        CHECK(row_has(1, "a?bc"));
        screen_asks(SOS_CALL_SCREEN_CLOSE, 0, 0, NULL, 0);
        CHECK(!view());
        CHECK_EQ(answer(), 0);
        all_over();
    }
}

TEST(room_for_another) {
    fresh();
    CHECK(!native_has_room());          // nothing runs: it isn't what is asked
    native("native /prog");
    loaded();
    CHECK(native_has_room());
    refusal = "core 1 is still stopping what ran there: try again";
    CHECK(!native_has_room());
    refusal = NULL;
    for (unsigned i = 1; i < CORE1_PLACES; i++) {
        CHECK(native_has_room());
        native("native /prog");
        loaded();
    }
    CHECK(!native_has_room());
    all_over();
}

// One line may have two, with the end of each its own.
TEST(two_in_a_line) {
    static char line[2][8];
    fresh();
    in_pipeline(line[0]);
    in_pipe = true;
    native("native /prog");
    CHECK(!failed);
    loaded();
    in_pipe = false;
    out_pipe = true;
    native("native /prog");
    CHECK(!failed && tasks[1]);
    loaded();
    CHECK(!t->tty[0] && !t->tty[1]);
    reads(9);                           // the first has nobody to ask, and no screen
    CHECK(step(false));
    CHECK(got("") && !question);
    screen_asks(SOS_CALL_SCREEN_OPEN, 4, 0, NULL, 0);
    CHECK(step(false) && !fs.ops);
    CHECK_EQ(answer(), -SOS_ENOTTY);
    look_at(0);
    in_pipe = true;
    out_pipe = false;
    reads(9);                           // the second reads what the first writes
    CHECK(step(false));
    CHECK_EQ(t->mail, NATIVE_ASKED);
    piped_in = "from it";
    CHECK(step(false));
    CHECK(got("from it") && !question);
    look_at(1);                         // the first ends; the second goes on
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!step(false) && !tasks[1] && tasks[0]);
    look_at(0);
    CHECK(!places[0].stop);
    in_pipeline(line[1]);               // and another line beside it
    look_at(1);
    in_pipe = false;
    native("native /prog");
    CHECK(!failed && tasks[1]);
    loaded();
    CHECK(native_stop_user(sh.login_uid) && places[0].stop && places[1].stop);
    in_pipeline(NULL);
    all_over();
}

TEST(one_is_still_ending) {
    fresh();
    ending = no_memory = true;
    native("native /prog");
    CHECK(failed && strstr(said, "try again in a second"));
    nothing_held();
}

// --- code that several programs share (src/native/codeload.c) ----------------------------------------------------------

// tables-two.elf, whose code and whose data both say which version of the file it is.
static uint32_t in_code, in_data;       // where in the file
static uint8_t versions[3][16384];
static void put_version(const char *path, unsigned v, unsigned mode) {
    elf("tables-two.elf");
    fs_remove(&FS_SYSTEM, "/prog");
    uint32_t load[2] = { 0 }, n = 0, at, len;
    for (uint32_t i = 52; i < 52 + 32u * file[44]; i += 32)
        if (file[i] == 1 && n < 2)
            load[n++] = i;
    memcpy(&at, file + load[0] + 4, 4);
    memcpy(&len, file + load[0] + 16, 4);
    in_code = at + len - 1;
    memcpy(&at, file + load[1] + 4, 4);
    memcpy(&len, file + load[1] + 16, 4);
    in_data = at + len - 1;
    file[in_code] = file[in_data] = (uint8_t)(0x50 + v);
    memcpy(versions[v], file, file_len);
    CHECK_EQ(fs_mem_put(path, file, file_len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, path, mode), FS_OK);
}

static void shared_fresh(void) {
    fresh();
    flash_fresh();
    fs_remove(&FS_SYSTEM, "/prog");
    chip_busy = false;
    no_hash = false;
    now = 1000000;
    void *all = psheap_alloc(POOL_BYTES - 65536);       // what others left there
    CHECK(all != NULL);
    memset(all, 0xa5, POOL_BYTES - 65536);
    psheap_free(all);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
    fs_mkdir(&FS_SYSTEM, "/var");
    fs_mkdir(&FS_SYSTEM, "/var/bin");
    put_version("/var/bin/x", 0, 0755);
}

static const uint8_t *bytes(uint32_t address) { return (const uint8_t *)(uintptr_t)address; }

// The program in place i is loaded: all it has is of one version of the file, and nothing else is there. Which one; -1: it isn't right.
static int version_of(unsigned i) {
    const load_t *l = &tasks[i]->at;
    int found = -1;
    for (unsigned v = 0; v < 3; v++) {
        bool same = l->apart;
        for (int k = 0; k < LOAD_PIECES; k++)
            same = same && (!l->piece[k].len || !memcmp(bytes(l->piece[k].to), versions[v] + l->piece[k].from, l->piece[k].len));
        if (same)
            found = (int)v;
    }
    const load_piece_t *text = &l->piece[0];
    for (int k = 1; k < LOAD_PIECES; k++)
        if (l->piece[k].len && l->piece[k].to < l->mem.code.end && l->piece[k].to >= l->mem.code.start)
            text = &l->piece[k];
    for (uint32_t at = text->to + text->len; at < l->mem.code.end; at++)
        if (*bytes(at))
            return -1;                  // what the last one left
    return found;
}

static bool is_loaded(unsigned i);
static void load_all(void);

// Its code lies beside its arena: the next start needs room for both, and `time` counts what is its own of it.
TEST(refused_memory_beside_code) {
    unsigned free_for_arena = 0, other_has_it = 0;
    for (int others = 0; others < 2; others++)
        for (uint32_t n = POOL_BYTES / 4; n < POOL_BYTES * 3 / 4; n += 512) {
            shared_fresh();
            native("native -m 64K /var/bin/x");
            if (others)
                native("native -m 64K /var/bin/x");
            load_all();
            CHECK(is_loaded(0) && !others == !is_loaded(1) && parts_at(0) && !parts_at(1));
            const uint32_t code = parts_at(0)->bytes;
            const size_t piece = core1_mem_arena_piece(256 * 1024) + core1_mem_arena_piece(sizeof(native_aside_t)) - CORE1_ARENA_WAY;
            cur = 0;
            t->refused = t->at.stack_low + 1;
            void *taken = psheap_alloc(n);
            said[0] = '\0';
            core1_ends(NATIVE_EXITED, 1);
            CHECK(!step(false));
            CHECK(has_line() && !line_said);                    // its own memory is free when the line says what is
            const bool alone = heap_psram_top_fits(piece), both = heap_psram_top_fits(piece + code);
            const bool fits = others ? alone : both, says_no = strstr(said, "isn't free now") != NULL, says_yes = strstr(said, "native -m 256K") != NULL;
            CHECK(says_yes == fits && says_no != alone);
            *(others ? &other_has_it : &free_for_arena) += alone && !both;
            if (taken)
                psheap_free(taken);
            if (others) {
                cur = 1;
                core1_ends(NATIVE_EXITED, 0);
                CHECK(!step(false));
            }
        }
    CHECK(free_for_arena && other_has_it);              // the range had the sizes that tell the two apart
}

static void clears(unsigned i) {
    cur = i;
    if (t->stage == NATIVE_CLEARING)
        core1_clears();
}

static bool is_loaded(unsigned i) { return tasks[i] && tasks[i]->stage == NATIVE_LOADED; }

static void load_all(void) {
    for (unsigned i = 0; i < CORE1_PLACES; i++)
        if (tasks[i])
            clears(i);
    for (unsigned n = 0; n < 200; n++)
        native_poll();
}

static void ends_at(unsigned i) {
    cur = i;
    core1_ends(NATIVE_EXITED, 0);
    CHECK(!step(false));
}

TEST(two_share_their_code) {
    for (int soft = 0; soft < 2; soft++) {
        shared_fresh();
        chip_busy = soft;
        native("native /var/bin/x");
        CHECK(!failed && tasks[0]);
        uint32_t arena_bytes = (uint32_t)asked;
        CHECK_EQ(arena_bytes + (tasks[0]->at.mem.code.end - tasks[0]->at.mem.code.start), usual());
        CHECK(heap_room(tasks[0]) >= 1u << 20 && heap_room(tasks[0]) < (1u << 20) + 16384);
        CHECK_EQ(parts_users(parts_at(0)), 1);
        CHECK(!parts_at(0)->ready);
        load_all();
        CHECK(is_loaded(0) && parts_at(0)->ready);
        CHECK_EQ(version_of(0), 0);
        native("native /var/bin/x");
        CHECK(!failed && tasks[1]);
        load_all();
        CHECK(is_loaded(1) && !parts_at(1));
        CHECK_EQ(version_of(1), 0);
        CHECK_EQ(parts_users(parts_at(0)), 2);
        const load_t *a = &tasks[0]->at, *b = &tasks[1]->at;
        CHECK(a->mem.code.start == b->mem.code.start && a->mem.code.end == b->mem.code.end && a->entry == b->entry);
        CHECK(a->mem.data.start != b->mem.data.start && a->elf.data_base != b->elf.data_base);
        CHECK(!strcmp(parts_at(0)->file->path, "/var/bin/x"));
        wc_Sha256 h;
        uint8_t is[32];
        CHECK(!wc_InitSha256(&h) && !wc_Sha256Update(&h, versions[0], (word32)file_len) && !wc_Sha256Final(&h, is));
        CHECK_MEM(parts_at(0)->hash, is, 32);       // what sha256sum says
        // `ps`: what each has for itself, and the same numbers as in the list.
        core1_row_t r;
        CHECK(row(0, &r) && r.mem_bytes % 1024 == 0 && r.mem_bytes - arena_bytes < 1024 && parts_at(0)->users->next->id == r.id);
        CHECK(row(1, &r) && r.mem_bytes % 1024 == 0 && r.mem_bytes - arena_bytes < 1024 && parts_at(0)->users->id == r.id);
        // The code is no program's memory, and lies as arenas do.
        CHECK(a->mem.code.start % CORE1_ARENA_WAY == CORE1_ARENA_AT && a->mem.code.start > (uint32_t)(uintptr_t)parts_at(0)->mem);
        // The first one ends, and the second goes on with it.
        ends_at(0);
        CHECK_EQ(parts_users(parts_at(0)), 1);
        CHECK_EQ(version_of(1), 0);
        ends_at(1);
        nothing_held();
    }
}

// The second is started while the first is loaded: it reads nothing until that is done.
// The same bytes under another name, and a much longer one: one part, and each file is read once.
TEST(two_names_of_one_file) {
    static const char longer[] = "/var/bin/a-name-that-is-longer-than-the-first-one-by-far-and-goes-on";
    char line[128];
    snprintf(line, sizeof line, "native %s", longer);
    for (int first = 0; first < 2; first++) {
        shared_fresh();
        CHECK_EQ(fs_mem_put(longer, versions[0], file_len), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, longer, 0755), FS_OK);
        native(first ? line : "native /var/bin/x");
        load_all();
        native(first ? "native /var/bin/x" : line);
        load_all();
        CHECK(is_loaded(0) && is_loaded(1) && version_of(0) == 0 && version_of(1) == 0);
        CHECK(!parts_at(1) && parts_users(parts_at(0)) == 2);
        CHECK(!strcmp(parts_at(0)->file->path, first ? longer : "/var/bin/x"));
        all_over();
        fs_remove(&FS_SYSTEM, longer);
    }
}

TEST(a_start_waits_for_another) {
    shared_fresh();
    native("native /var/bin/x");
    native("native /var/bin/x");
    CHECK_EQ(parts_users(parts_at(0)), 1);
    tick = 0;
    clears(1);
    polls(3);
    CHECK(!is_loaded(0) && !is_loaded(1) && !parts_at(1));
    CHECK_EQ(due_at, now + CODELOAD_WAIT_US);
    load_all();
    CHECK(is_loaded(0) && is_loaded(1) && version_of(0) == 0 && version_of(1) == 0);
    CHECK_EQ(parts_users(parts_at(0)), 2);
    all_over();
}

// The one it waits for never ends its loading: after a while it loads its own. When the first is done after all, they share again.
TEST(waiting_has_an_end) {
    shared_fresh();
    tick = 0;
    native("native /var/bin/x");
    native("native /var/bin/x");
    clears(1);
    polls(3);
    now += CODELOAD_WAIT_US - 1;
    polls(3);
    CHECK(!is_loaded(1) && !parts_at(1));
    now += 1;
    polls(5);
    CHECK(is_loaded(1) && !is_loaded(0) && version_of(1) == 0 && parts_at(1));
    load_all();
    CHECK(is_loaded(0) && version_of(0) == 0 && !parts_at(1));
    CHECK_EQ(parts_users(parts_at(0)), 2);
    all_over();
}

// The one that loads is killed: who waited loads it itself.
TEST(the_loader_is_killed) {
    shared_fresh();
    native("native /var/bin/x");
    native("native /var/bin/x");
    clears(0);
    clears(1);
    native_poll();
    CHECK(!is_loaded(0));
    kill_first();
    ends_at(0);
    CHECK(!parts_at(0));
    load_all();
    CHECK(is_loaded(1) && version_of(1) == 0);
    all_over();
}

// Another file under the same name, as long as the old one: the old copy goes on with what it has, the new one has the new.
TEST(the_file_is_replaced) {
    shared_fresh();
    native("native /var/bin/x");
    load_all();
    put_version("/var/bin/x", 1, 0755);
    native("native /var/bin/x");
    load_all();
    CHECK(is_loaded(1) && version_of(0) == 0 && version_of(1) == 1 && parts_at(1) && !parts_at(2));
    native("native /var/bin/x");
    load_all();
    CHECK(is_loaded(2) && version_of(2) == 1 && !parts_at(2));
    all_over();
}

// Files that others than root can change, or put another in the place of: each program has its own code, and none is in the list.
TEST(what_is_not_shared) {
    static const struct { const char *path; unsigned mode, dir_mode; uint16_t uid, dir_uid; } S[] = {
        { "/var/bin/x", 0755, 0755, 1000, 0 }, { "/var/bin/x", 0775, 0755, 0, 0 }, { "/var/bin/x", 0757, 0755, 0, 0 },
        { "/var/bin/x", 0755, 0775, 0, 0 }, { "/var/bin/x", 0755, 01777, 0, 0 }, { "/var/bin/x", 0755, 0755, 0, 1000 },
    };
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        shared_fresh();
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, S[i].path, S[i].mode), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, S[i].path, S[i].uid, S[i].uid), FS_OK);
        const char *dir = i % 2 ? "/var" : "/var/bin";      // the directory itself, and the one above
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, dir, S[i].dir_mode), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, dir, S[i].dir_uid, S[i].dir_uid), FS_OK);
        native("native /var/bin/x");
        uint32_t arena_bytes = (uint32_t)asked;
        native("native /var/bin/x");
        load_all();
        CHECK(is_loaded(0) && is_loaded(1) && version_of(0) == 0 && version_of(1) == 0 && !parts_at(0));
        CHECK(tasks[0]->at.mem.code.start != tasks[1]->at.mem.code.start);
        core1_row_t r;
        CHECK(row(1, &r) && r.mem_bytes > arena_bytes);     // its code counts
        all_over();
    }
}

// A copy of what root's programs run, in a user's directory: the same bytes, and still nobody gets it from there.
TEST(a_users_copy) {
    shared_fresh();
    fs_mkdir(&FS_SYSTEM, "/home");
    fs_mkdir(&FS_SYSTEM, "/home/ann");
    CHECK_EQ(fs_set_owner(&FS_SYSTEM, "/home/ann", 1000, 1000), FS_OK);
    put_version("/home/ann/x", 0, 0755);
    native("native /home/ann/x");
    native("native /var/bin/x");
    native("native /home/ann/x");
    native("native /var/bin/x");
    load_all();
    CHECK(version_of(0) == 0 && version_of(1) == 0 && version_of(2) == 0 && version_of(3) == 0);
    CHECK(!parts_at(1) && parts_users(parts_at(0)) == 2);
    CHECK_EQ(tasks[1]->at.mem.code.start, tasks[3]->at.mem.code.start);
    CHECK(tasks[0]->at.mem.code.start != tasks[1]->at.mem.code.start && tasks[0]->at.mem.code.start != tasks[2]->at.mem.code.start);
    all_over();
}

// The file is written over while it is read: what the layout was made from has to be what is loaded. And one that gets shorter.
TEST(a_file_that_changes) {
    for (int what = 0; what < 3; what++) {
        shared_fresh();
        uint32_t note = (uint32_t)file_len, from;       // behind all else, not in the first bytes, which are looked at anyway
        for (uint32_t at = 52; at < 52 + 32u * file[44]; at += 32)
            if (file[at] == 4) {
                memcpy(&from, file + at + 4, 4);
                memcpy(file + note, file + from, 28);
                memcpy(file + at + 4, &note, 4);
            }
        file_len += 28;
        memcpy(versions[0], file, file_len);
        CHECK_EQ(fs_mem_put("/var/bin/x", file, file_len), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/x", 0755), FS_OK);
        native("native /var/bin/x");
        CHECK(!failed);
        file[what ? note + 20 : 24] ^= 2;       // the heap it asks for; the entry
        CHECK_EQ(fs_mem_put("/var/bin/x", what == 2 ? versions[0] : file, what == 2 ? file_len - 1 : file_len), FS_OK);
        load_all();
        CHECK(!is_loaded(0) && place.stop);
        core1_ends(NATIVE_STOPPED, 0);
        CHECK(!step(false) && failed && strstr(said, what == 2 ? "was cut short" : "changed while it was read"));
        nothing_held();
    }
}

// Its code is read while core 1 still clears its memory. One without data, which needs none of that, isn't started before it either.
TEST(before_its_memory_is_clear) {
    for (int no_data = 0; no_data < 2; no_data++) {
        shared_fresh();
        for (uint32_t i = 52, n = 0; i < 52 + 32u * file[44]; i += 32)
            if (file[i] == 1 && n++) {
                uint32_t from, to = 8192, len;
                memcpy(&from, file + i + 4, 4);
                memcpy(&len, file + i + 16, 4);
                to += from % 4096;      // the data far behind the code: in no block that has some of both
                memcpy(file + to, file + from, len);
                memcpy(file + i + 4, &to, 4);
                file_len = to + len;
                if (no_data)
                    file[i] = 0;
            }
        CHECK_EQ(fs_mem_put("/var/bin/x", file, file_len), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/x", 0755), FS_OK);
        native("native /var/bin/x");
        CHECK(!failed && !chip_hash);
        polls(20);
        CHECK(!is_loaded(0) && !t->stage);
        CHECK_MEM(bytes(t->at.mem.code.start), file, 52);
        load_all();
        CHECK(is_loaded(0));
        all_over();
    }
}

// No hash can be had: each start has its own code.
TEST(without_a_hash) {
    for (int when = 0; when < 2; when++) {
        shared_fresh();
        no_hash = !when;
        native("native /var/bin/x");
        load_all();
        no_hash = true;
        native("native /var/bin/x");
        load_all();
        CHECK(version_of(0) == 0 && version_of(1) == 0 && !parts_at((unsigned)when));
        CHECK(tasks[0]->at.mem.code.start != tasks[1]->at.mem.code.start);
        all_over();
    }
    // Such code is in both of `time`'s figures: what it had, and what it was refused.
    shared_fresh();
    no_hash = true;
    n_used = 0;
    native("native -m 64K /var/bin/x");
    load_all();
    cur = 0;
    t->use_at = t->at.heap;
    t->use.to = t->at.heap + 1000;
    t->refused = t->at.stack_low + 5000;
    core1_ends(NATIVE_EXITED, 1);
    CHECK(!step(false));
    CHECK(n_used == 1 && used_most.given > 65536 && used_most.refused == used_most.given + 5000);
    CHECK(strstr(said, "it has 64 KB and asked for 69 KB (native -m 256K"));
    nothing_held();
}

TEST(no_place_for_it) {
    shared_fresh();
    no_memory = true;
    native("native -m 1M /var/bin/x");
    CHECK(failed && strstr(said, "it needs 1.0 MB beside its code (native -m"));
    nothing_held();
    // The record still has code of a program that couldn't be given back: not used again, and not lost.
    codeload_has_t has = { .own = &has };
    codeload_heads_t is = { 0 };
    codeload_t *c;
    fs_file_t f;
    CHECK(strstr(codeload_begin(&c, &has, &f, "/x", &is, 32, 32, false, &FS_SYSTEM), "isn't free") && !c && has.own == &has);
}

// The code's size has an upper limit, 16 MB: in root's own file, also beside one of the same length, and in one that others can change.
// A size up to it is only a matter of free memory.
TEST(how_large_a_code_can_be) {
    enum { MOST_CODE = 16 * 1024 * 1024 };
    for (int way = 0; way < 3; way++)
        for (unsigned i = 0; i < 512; i++) {
            uint32_t far = i < 2 ? MOST_CODE - 0x20 + 0x20 * i : 0xffffc000 + 0x20 * (i - 2);
            if (way == 1 && !i)
                continue;               // (it is compared first, and then there is no memory: no_memory_for_the_code)
            shared_fresh();
            if (way == 1) {
                native("native /var/bin/x");
                load_all();
            }
            uint8_t f[sizeof file];
            memcpy(f, file, file_len);
            const uint32_t constants[8] = { 1, 0x7c0, far, far, 0x20, 0x20, 4, 4 };
            memcpy(f + 52 + 32, constants, sizeof constants);       // in place of its data
            CHECK_EQ(fs_mem_put("/var/bin/y", f, file_len), FS_OK);
            CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/y", way == 2 ? 0777 : 0755), FS_OK);
            native("native /var/bin/y");
            CHECK(failed && strstr(said, i ? "its code is too large" : "not enough memory for its code: "));
            if (way == 1)
                CHECK_EQ(version_of(0), 0);
            all_over();
        }
}

TEST(no_memory_for_the_code) {
    for (int later = 0; later < 2; later++) {
        shared_fresh();
        if (later) {                    // it seems to be there, and is another
            native("native /var/bin/x");
            load_all();
            put_version("/var/bin/x", 1, 0755);
        }
        void *rest[8] = { 0 };
        unsigned n = 0;
        for (size_t b = POOL_BYTES; b > 4096; b /= 2)
            while (n < 8 && (rest[n] = psheap_alloc(b)))
                n++;
        native("native /var/bin/x");
        CHECK(failed == !later);
        if (later) {
            load_all();
            CHECK(!is_loaded(1));
            core1_ends(NATIVE_STOPPED, 0);
            CHECK(!step(false) && failed);
        }
        CHECK(strstr(said, "not enough memory for its code: ") && strstr(said, " KB ('ps' shows what runs)"));
        while (n)
            psheap_free(rest[--n]);
        all_over();
    }
}

// Each read and each look at a file fails once, at the first program or at one that compares.
TEST(a_shared_start_that_fails) {
    static const fs_mem_op_t op[] = { FS_MEM_READ, FS_MEM_SEEK, FS_MEM_STAT, FS_MEM_FSTAT };
    unsigned bad = 0;
    for (unsigned o = 0; o < sizeof op / sizeof *op; o++)
        for (unsigned second = 0; second < 2; second++)
            for (unsigned nth = 1; nth < 12; nth++) {
                shared_fresh();
                if (second) {
                    native("native /var/bin/x");
                    load_all();
                }
                fs_mem_fail(op[o], nth, FS_IO);
                native("native /var/bin/x");
                bool begun = tasks[second] != NULL;
                load_all();
                fs_mem_fail(op[o], 0, FS_OK);
                if (begun && !is_loaded(second)) {
                    cur = second;
                    CHECK(place.stop);
                    core1_ends(NATIVE_STOPPED, 0);
                    CHECK(!step(false) && failed && strstr(said, "can't be read"));
                    bad++;
                } else if (begun) {
                    CHECK_EQ(version_of(second), 0);        // if not shared, then with code of its own
                } else {
                    bad++;
                }
                if (second)
                    CHECK_EQ(version_of(0), 0);
                all_over();
            }
    CHECK(bad > 10);
}

#if CODECOPY || defined SOS_SHARED_LIBS
static uint64_t read_bytes;
static fs_err_t read_counted(fs_file_store_t *f, void *buf, size_t n, size_t *got) {
    fs_err_t err = fs_mem_backend.read(f, buf, n, got);
    read_bytes += *got;
    return err;
}
#endif

#ifdef SOS_SHARED_LIBS
// --- shared libraries: tests/data/native/libs, `use` needs libtwo.so.1 and libone.so.1, and libtwo needs libone -------------------------

enum { L_USE, L_TWO, L_ONE };
static const char *const lib_files[] = { "use", "libtwo.so.1", "libone.so.1" };
#define LIB_MAX 24576
static uint8_t of_lib_file[3][LIB_MAX];
static size_t lib_len[3];

static const char *lib_path(int i) {
    static char path[3][64];
    snprintf(path[i], sizeof path[i], "%s/%s", i == L_USE ? "/var/bin" : "/var/lib", lib_files[i]);
    return path[i];
}

// As an update does it: another file, renamed over the old one.
static void put_lib(int i, const void *data, size_t n) {
    CHECK_EQ(fs_mem_put("/var/new", data, n), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/new", i == L_USE ? 0755 : 0644), FS_OK);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/var/new", lib_path(i), true), FS_OK);
}

static void libs_fresh(void) {
    shared_fresh();
    fs_mkdir(&FS_SYSTEM, "/var/lib");
    for (int i = 0; i < 3; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s/libs/%s", NATIVE_DATA, lib_files[i]);
        FILE *f = fopen(path, "rb");
        if (!f)
            abort();
        lib_len[i] = fread(of_lib_file[i], 1, sizeof of_lib_file[i], f);
        fclose(f);
        put_lib(i, of_lib_file[i], lib_len[i]);
    }
}

// The library's hash, put in as sdk/tools/lib-hash.py does.
static void hash_again(uint8_t *f, size_t n) {
    for (uint32_t at = 52; at < 52 + 32u * f[44]; at += 32) {
        uint32_t from;
        memcpy(&from, f + at + 4, 4);
        if (f[at] == 4 && f[at + 16] == 60) {       // a library's note
            wc_Sha256 h;
            uint8_t is[32];
            memset(f + from + LOAD_LIB_HASH, 0, 32);
            CHECK(!wc_InitSha256(&h) && !wc_Sha256Update(&h, f, (word32)n) && !wc_Sha256Final(&h, is));
            memcpy(f + from + LOAD_LIB_HASH, is, 32);
        }
    }
}

// The program in place i has all of itself and its libraries, and each library's code is where the box may read and run it.
static bool libs_right(unsigned i, uint8_t files[3][LIB_MAX]) {
    if (!is_loaded(i))
        return false;
    const load_t *l = &tasks[i]->at;
    const load_libs_t *libs = &tasks[i]->aside->libs;
    if ( libs->n != 2 || libs->uses[0][0] != 1 || libs->uses[0][1] != 2 || libs->uses[1][0] != 2 || libs->uses[2][0])
        return false;
    uint32_t last = l->piece[LOAD_PIECES - 1].to;
    for (int k = 0; k < 3; k++) {
        load_t at;
        const char *why;
        const uint8_t *f = files[k];
        uint32_t len, more = k ? load_lib_more_at(f, lib_len[k], &why) : load_more_at(f, lib_len[k], &len, &why);
        if (!k) {
            at = *l;
        } else {
            uint32_t data = libs->elf[k - 1].data_base + (libs->elf[k - 1].data & ~31u);      // where it begins
            if (data < last || l->mem.lib[k - 1].start % 32 || l->mem.lib[k - 1].start == l->mem.code.start)
                return false;
            last = data;
            if (load_lib_layout(&at, f, f + more, lib_len[k], l->mem.lib[k - 1].start, (core1_span_t){ data, l->stack_low }) || at.heap > l->heap)
                return false;
        }
        for (int p = 0; p < LOAD_PIECES; p++)
            if (at.piece[p].len && memcmp(bytes(at.piece[p].to), f + at.piece[p].from, at.piece[p].len))
                return false;
    }
    return l->heap % 8 == 0 && l->heap < l->stack_low && !l->mem.lib[2].end;
}

TEST(a_program_with_libraries) {
    for (int soft = 0; soft < 2; soft++) {
        libs_fresh();
        chip_busy = soft;
        native("native /var/bin/use");
        CHECK(!failed && tasks[0]);
        if (failed)
            fprintf(stderr, "%s", said);
        load_all();
        CHECK(libs_right(0, of_lib_file));
        CHECK(parts_at(2) && !parts_at(3));
        CHECK_EQ(fs_mem_open_files(), 2);       // the libraries', as long as their code is in memory
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(1, of_lib_file) && !parts_at(3));
        for (unsigned k = 0; k < 3; k++)
            CHECK_EQ(parts_users(parts_at(k)), 2);
        const load_t *a = &tasks[0]->at, *b = &tasks[1]->at;
        CHECK(a->mem.lib[0].start == b->mem.lib[0].start && a->mem.lib[1].start == b->mem.lib[1].start);
        CHECK(tasks[0]->aside->libs.elf[0].data_base != tasks[1]->aside->libs.elf[0].data_base);
        // Nothing of it counts for a program.
        core1_row_t r;
        CHECK(row(0, &r) && r.mem_bytes < (uint32_t)asked + 1024);
        ends_at(0);
        CHECK(libs_right(1, of_lib_file));
        ends_at(1);
        nothing_held();
    }
}

// What the second start reads of a library: its heads, as they can't be had elsewhere, and nothing more.
TEST(a_library_is_read_once) {
    uint64_t took[3], again = 0;
    for (int kept = 0; kept < 2; kept++) {
        libs_fresh();
        fs_backend_t seen = fs_mem_backend;
        seen.read = read_counted;
        fs_init(&seen);
        native("native /var/bin/use");
        load_all();
        if (!kept) {                            // SOS's reader is gone: somebody wrote to each and changed nothing
            for (int i = L_TWO; i <= L_ONE; i++)
                put_lib(i, of_lib_file[i], lib_len[i]);
        }
        read_bytes = 0;
        native("native /var/bin/use");
        load_all();
        took[kept] = read_bytes;
        CHECK(libs_right(1, of_lib_file) && !parts_at(3));      // the same content: shared in both cases
        // A third one has the reader again, in both.
        read_bytes = 0;
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(2, of_lib_file));
        took[2] = read_bytes;
        if (!kept)
            again = took[2];
        all_over();
    }
    CHECK_EQ(took[0] - took[1], lib_len[L_TWO] + lib_len[L_ONE]);
    CHECK(again == took[1] && took[2] == took[1]);
}

// The card was away, and came back with other bytes in the same file: the same numbers, length and time. Nobody gets the old code.
TEST(a_library_changed_in_a_pc) {
    for (int changed = 0; changed < 2; changed++) {
        libs_fresh();
        native("native /var/bin/use");
        load_all();
        uint8_t now_there[3][LIB_MAX];
        memcpy(now_there, of_lib_file, sizeof now_there);
        load_t at;
        const char *why;
        uint32_t more = load_lib_more_at(of_lib_file[L_ONE], lib_len[L_ONE], &why);
        CHECK(!load_lib_layout(&at, of_lib_file[L_ONE], of_lib_file[L_ONE] + more, lib_len[L_ONE], 4096, (core1_span_t){ BASE, BASE + 65536 }));
        const load_piece_t *text = &at.piece[0];
        if (changed)
            now_there[L_ONE][text->from + text->len - 1] ^= 1;
        hash_again(now_there[L_ONE], lib_len[L_ONE]);
        fs_stat_t before, after;
        CHECK_EQ(fs_stat(&FS_SYSTEM, lib_path(L_ONE), &before), FS_OK);
        fs_mem_card_change(true);
        CHECK_EQ(fs_mem_put(lib_path(L_ONE), now_there[L_ONE], lib_len[L_ONE]), FS_OK);
        CHECK_EQ(fs_stat(&FS_SYSTEM, lib_path(L_ONE), &after), FS_OK);
        CHECK(before.id.ino == after.id.ino && before.id.gen == after.id.gen && before.size == after.size);
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(1, now_there) && libs_right(0, of_lib_file));
        CHECK_EQ(parts_at(3) != NULL, changed);         // read, and found to be the same or not
        all_over();
    }
}

// The package to install: libone for libone.so.1, libone2 for libone.so.2.
TEST(a_later_library_is_missing) {
    uint8_t later[4096];
    libs_fresh();
    memcpy(later, of_lib_file[L_USE], lib_len[L_USE]);
    unsigned names = 0;
    for (size_t i = 0; i + 11 < lib_len[L_USE]; i++)
        if (!memcmp(later + i, "lib", 3) && !memcmp(later + i + 6, ".so.1", 6)) {
            later[i + 10] = '2';
            names++;
        }
    CHECK(names > 0);
    put_lib(L_USE, later, lib_len[L_USE]);
    native("native /var/bin/use");
    CHECK(failed && strstr(said, ".so.2, which isn't there") && !strstr(said, "pkg"));
    all_over();
}

// Replaced by an update while programs use it, written over in its place, and removed.
TEST(a_library_replaced) {
    for (int how = 0; how < 2; how++) {
        libs_fresh();
        native("native /var/bin/use");
        load_all();
        uint8_t newer[3][LIB_MAX];
        memcpy(newer, of_lib_file, sizeof newer);
        for (size_t i = 0; i + 4 < lib_len[L_ONE]; i++)
            if (!memcmp(newer[L_ONE] + i, "the first", 9))
                newer[L_ONE][i] = 'T';
        hash_again(newer[L_ONE], lib_len[L_ONE]);
        if (how) {
            fs_file_t f;
            size_t put;
            CHECK_EQ(fs_open(&f, &FS_SYSTEM, lib_path(L_ONE), FS_O_WRITE), FS_OK);       // its reader gives way
            native("native /var/bin/use");
            CHECK(failed && strstr(said, "/var/lib/libone.so.1: "));
            CHECK_EQ(fs_write(&f, newer[L_ONE], lib_len[L_ONE], &put), FS_OK);
            CHECK_EQ(fs_close(&f), FS_OK);
        } else {
            put_lib(L_ONE, newer[L_ONE], lib_len[L_ONE]);
        }
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(0, of_lib_file) && libs_right(1, newer) && parts_at(3) && !parts_at(4));
        CHECK_EQ(fs_remove(&FS_SYSTEM, lib_path(L_ONE)), FS_OK);
        native("native /var/bin/use");
        CHECK(failed && strstr(said, "needs /var/lib/libone.so.1, which isn't there"));
        CHECK(libs_right(0, of_lib_file) && libs_right(1, newer));
        all_over();
    }
}

// One that others than root can change, or put another in the place of, is for nobody.
TEST(a_library_that_others_can_change) {
    static const struct { const char *path; unsigned mode; uint16_t uid; } S[] = {
        { "/var/lib/libone.so.1", 0664, 0 }, { "/var/lib/libone.so.1", 0646, 0 }, { "/var/lib/libone.so.1", 0644, 1000 },
        { "/var/lib", 0775, 0 }, { "/var/lib", 01777, 0 }, { "/var/lib", 0755, 1000 }, { "/var", 0757, 0 }, { "/var", 0755, 1000 },
    };
    for (unsigned i = 0; i < 2 * sizeof S / sizeof *S; i++) {
        unsigned k = i / 2;
        libs_fresh();
        if (i % 2) {                            // also when its code is in memory
            native("native /var/bin/use");
            load_all();
        }
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, S[k].path, S[k].mode), FS_OK);
        CHECK_EQ(fs_set_owner(&FS_SYSTEM, S[k].path, S[k].uid, S[k].uid), FS_OK);
        native("native /var/bin/use");
        CHECK(failed && strstr(said, "others than root can change it: not used") && strstr(said, "/var/lib/lib"));
        all_over();
    }
}

// Somebody whom the gate keeps out starts what root installed, by its name: with root's libraries only, and not while root has closed them.
TEST(the_libraries_of_an_installed_program) {
    static const struct { const char *path; unsigned mode; const char *why; } S[] = {
        { "/var/lib/libone.so.1", 0664, "others than root can change it: not used" },
        { "/var/lib", 0775, "others than root can change it: not used" },
        { "/var/lib", 0700, "permission denied" },
        { "/var/lib/libone.so.1", 0644, NULL },
    };
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        libs_fresh();
        gate_shut = true;
        fs_set_card_owners(FS_OWNERS_OURS);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, S[i].path, S[i].mode), FS_OK);
        sh.by_name = true;
        native("native /var/bin/use");
        CHECK(S[i].why ? failed && strstr(said, S[i].why) && strstr(said, "/var/lib/lib") : !failed && job);
        all_over();
    }
}

// Each byte of a library changed, one at a time: never loaded. And cut short.
TEST(a_damaged_library) {
    unsigned at_start = 0, later = 0;
    for (size_t i = 0; i < lib_len[L_ONE] + 40; i++) {
        uint8_t hurt[4096];
        libs_fresh();
        size_t n = lib_len[L_ONE];
        memcpy(hurt, of_lib_file[L_ONE], n);
        if (i < n)
            hurt[i] ^= 1;
        else
            n -= 1 + (i - n) * 40;
        put_lib(L_ONE, hurt, n);
        native("native /var/bin/use");
        if (failed) {
            at_start++;
        } else {
            load_all();
            CHECK(!is_loaded(0) && place.stop);
            core1_ends(NATIVE_STOPPED, 0);
            CHECK(!step(false) && failed && strstr(said, "/var/lib/libone.so.1: damaged: install its package again"));
            later++;
        }
        nothing_held();
        if (!parts_at(0) && i % 64)
            i += 2;                             // (each third is enough, and the run short)
    }
    printf("a damaged library: %u refused by its heads, %u by its hash\n", at_start, later);
    CHECK(later > 100 && at_start > 20);
}

TEST(what_is_no_library) {
    libs_fresh();
    put_lib(L_TWO, of_lib_file[L_ONE], lib_len[L_ONE]);         // another one under its name
    native("native /var/bin/use");
    CHECK(failed && strstr(said, "/var/lib/libtwo.so.1: it says that it is libone.so.1"));
    nothing_held();
    libs_fresh();
    put_lib(L_TWO, of_lib_file[L_USE], lib_len[L_USE]);         // a program
    native("native /var/bin/use");
    CHECK(failed && strstr(said, "/var/lib/libtwo.so.1: "));
    nothing_held();
    libs_fresh();
    put_version("/var/lib/libtwo.so.1", 0, 0644);
    native("native /var/bin/use");
    CHECK(failed && strstr(said, "/var/lib/libtwo.so.1: "));
    nothing_held();
    // A name in the program's file that would lead out of the directory, or to the terminal.
    static const char *const names[] = { "../x.so.1\0\0", "..\0\0\0\0\0\0\0\0\0", "/etc/x.so.1", "\033[2J.so.1\0\0", "\0\0\0\0\0\0\0\0\0\0\0" };
    for (unsigned k = 0; k < sizeof names / sizeof *names; k++) {
        libs_fresh();
        uint8_t other_one[4096];
        memcpy(other_one, of_lib_file[L_USE], lib_len[L_USE]);
        unsigned found = 0;
        for (size_t i = 0; i + 11 < lib_len[L_USE]; i++)
            if (!memcmp(other_one + i, "libtwo.so.1", 11) && ++found)
                memcpy(other_one + i, names[k], 11);
        CHECK(found == 1);
        put_lib(L_USE, other_one, lib_len[L_USE]);
        native("native /var/bin/use");
        CHECK(failed && strstr(said, "a library's name in it isn't one") && !strchr(said, '\033'));
        nothing_held();
    }
}

// What core 1 found when it put the addresses in, in words. The name is the file's, and can be anything.
TEST(a_library_without_a_name) {
    static const struct { native_end_t end; uint32_t module; const char *name, *says; } S[] = {
        { NATIVE_MISSING, 0, "fmemopen", "native: /var/bin/use: it needs 'fmemopen', which the installed libraries don't have: update them\n" },
        { NATIVE_MISSING, 1, "fmemopen", "native: /var/bin/use: a library of it needs 'fmemopen', which the installed libraries don't have: update them\n" },
        { NATIVE_NO_ROOM, 0, "", "native: /var/bin/use: the program needs more memory\n" },
        { NATIVE_DAMAGED, 2, "", "native: /var/bin/use: a library of it is damaged\n" },
        { NATIVE_DAMAGED, 0, "", "native: /var/bin/use: the program file is damaged\n" },
        { NATIVE_MISSING, 0, "\033[2J", NULL },
    };
    for (unsigned i = 0; i < sizeof S / sizeof *S; i++) {
        libs_fresh();
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(0, of_lib_file));
        strcpy((char *)tasks[0]->aside->data, S[i].name);
        tasks[0]->module = S[i].module;
        core1_ends(S[i].end, 0);
        CHECK(!step(false) && failed && !strchr(said, '\033'));
        if (S[i].says)
            CHECK(!strcmp(said, S[i].says));
        nothing_held();
    }
}

// libone with other names: what it is called, and what it needs. The names go into its code, which doesn't run here.
static void put_named(const char *called, const char *const *needs, unsigned n) {
    enum { NAMES = 0x120, ROOM = 0x100 };
    uint8_t f[4096];
    size_t len = lib_len[L_ONE];
    memcpy(f, of_lib_file[L_ONE], len);
    uint32_t s[8] = { 0 }, used = 1;
    for (uint32_t at = 52; at < 52 + 32u * f[44] && s[0] != 2; at += 32)
        memcpy(s, f + at, sizeof s);
    CHECK(s[0] == 2 && s[1] >= NAMES + ROOM && of_lib_file[L_ONE][52 + 4] == 0);
    memset(f + NAMES, 0, ROOM);
    for (uint32_t at = s[1]; at < s[1] + s[4]; at += 8) {
        uint32_t w[2];
        memcpy(w, f + at, sizeof w);
        const char *name = NULL;
        if (w[0] == 14)                 // DT_SONAME
            name = called;
        else if (w[0] == 5)             // DT_STRTAB
            w[1] = NAMES;
        else if (w[0] == 10)            // DT_STRSZ
            w[1] = ROOM;
        else if (w[0] && n) {
            w[0] = 1;                   // DT_NEEDED
            name = needs[--n];
        }
        if (name) {
            strcpy((char *)f + NAMES + used, name);
            w[1] = used;
            used += (uint32_t)strlen(name) + 1;
        }
        memcpy(f + at, w, sizeof w);
    }
    CHECK(!n && used < ROOM);
    hash_again(f, len);
    char path[64];
    snprintf(path, sizeof path, "/var/lib/%s", called);
    CHECK_EQ(fs_mem_put("/var/new", f, len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/new", 0644), FS_OK);
    CHECK_EQ(fs_rename(&FS_SYSTEM, "/var/new", path, true), FS_OK);
}

// libtwo needs libone, and that needs libtwo, or itself: each is loaded once.
TEST(libraries_that_need_each_other) {
    for (int itself = 0; itself < 2; itself++) {
        libs_fresh();
        put_named("libone.so.1", &(const char *const){ itself ? "libone.so.1" : "libtwo.so.1" }, 1);
        native("native /var/bin/use");
        load_all();
        CHECK(!failed && is_loaded(0) && parts_at(2) && !parts_at(3));
        const load_libs_t *libs = &tasks[0]->aside->libs;
        CHECK(libs->n == 2 && libs->uses[1][0] == 2 && libs->uses[2][0] == (itself ? 2 : 1) && !libs->uses[2][1]);
        ends_at(0);
        nothing_held();
    }
}

TEST(as_many_libraries_as_there_may_be) {
    static const char *const more[] = { "libc3.so.1", "libd4.so.1", "libe5.so.1" };
    for (unsigned n = 2; n <= 3; n++) {
        libs_fresh();
        for (unsigned i = 0; i < 3; i++)
            put_named(more[i], NULL, 0);
        put_named("libone.so.1", more, n);
        native("native /var/bin/use");
        if (n == 2) {
            load_all();
            CHECK(!failed && is_loaded(0) && tasks[0]->aside->libs.n == 4 && parts_at(4) && !parts_at(5));
            CHECK(tasks[0]->at.mem.lib[3].end);
            ends_at(0);
        } else {
            CHECK(failed && strstr(said, "it needs more than four libraries"));
        }
        nothing_held();
    }
}

static void segment(uint8_t *f, unsigned i, uint32_t type, uint32_t from, uint32_t at, uint32_t len, uint32_t flags, uint32_t align) {
    const uint32_t s[8] = { type, from, at, at, len, len, flags, align };
    memcpy(f + 52 + 32 * i, s, sizeof s);
}

// A file whose code ends 4 GB further on, by its numbers: refused before anything is taken for it, alone or beside one of the same
// length, when it would be compared first.
TEST(a_library_as_large_as_all_memory) {
    for (int i = 0; i < 3; i += 2)              // the program, and a library
        for (int beside = 0; beside < 2; beside++)
            for (uint32_t far = 0xffffd800; far < 0xffffe000; far += 0x40) {
                libs_fresh();
                if (beside) {
                    native("native /var/bin/use");
                    load_all();
                }
                uint8_t f[4096];
                memcpy(f, of_lib_file[i], lib_len[i]);
                uint32_t dynamic[8], note[8], stack_at = 52 + 32 * 4;
                memcpy(dynamic, f + 52 + 32 * 2, 32);
                memcpy(note, f + 52 + 32 * 3, 32);
                CHECK(f[44] == 5 && dynamic[0] == 2 && note[0] == 4 && f[stack_at] == 0x51);
                uint32_t code = (uint32_t)lib_len[i] / 2;
                segment(f, 1, 1, 0x200, far, 0x20, 4, 4);                       // constants, far away, then data
                segment(f, 2, 1, 0x220, 0xffffe000, 0x40, 6, 4);
                memcpy(f + 52 + 32 * 3, dynamic, 32);
                memcpy(f + 52 + 32 * 4, note, 32);
                CHECK(code > 0x220);
                put_lib(i, f, lib_len[i]);
                native("native /var/bin/use");
                CHECK(failed && strstr(said, "its code is too large"));
                if (beside) {
                    CHECK(libs_right(0, of_lib_file));
                    ends_at(0);
                }
                nothing_held();
            }
}

// The marks of a library: its own code may be private, but running lines is a program's (SOS_NOTE_RUNS_LINES).
TEST(a_library_with_a_mark) {
    libs_fresh();
    const uint8_t *f = of_lib_file[L_ONE];
    const char *why = NULL;
    uint32_t at = load_lib_more_at(f, lib_len[L_ONE], &why);
    CHECK(at);
    for (int i = 0; i < 4; i++) {
        const uint32_t finds = (uint32_t[]){ 0, SOS_NOTE_PRIVATE, SOS_NOTE_RUNS_LINES, SOS_NOTE_RUNS_LINES | SOS_NOTE_PRIVATE }[i];
        uint8_t more[LOAD_LIB_MORE];
        memcpy(more, f + at, sizeof more);
        memcpy(more + 24, &finds, 4);
        load_t l;
        why = load_lib_layout(&l, f, more, lib_len[L_ONE], 4096, (core1_span_t){ BASE, BASE + 65536 });
        CHECK(i < 2 ? !why : why && strstr(why, "another version of SOS"));
    }
    nothing_held();
}

// A program and a library of the same hash, length and code size: each has a part of its own, whichever starts first. The library's
// note lies right before its dynamic section, so its hash is that section's first entries.
TEST(a_library_and_a_program_of_the_same_bytes) {
    enum { NAMES = 0x120, NOTE = 0x180, DYNAMIC = NOTE + 28, PROGRAMS_NOTE = 0x240 };
    for (int first = 0; first < 2; first++) {       // the program first, or the library
        libs_fresh();
        uint8_t files[3][LIB_MAX], both[4096];
        memcpy(files, of_lib_file, sizeof files);
        uint8_t *f = files[L_ONE];
        uint32_t code[8], dynamic[8], note[8], old[64], is[64] = { 0 }, n = 8;       // the first eight words: the hash
        memcpy(code, f + 52, 32);
        memcpy(dynamic, f + 52 + 32 * 2, 32);
        memcpy(note, f + 52 + 32 * 3, 32);
        CHECK(f[44] == 5 && dynamic[0] == 2 && note[0] == 4 && code[4] >= PROGRAMS_NOTE + 28 && dynamic[4] <= sizeof old - 48);
        memcpy(old, f + dynamic[1], dynamic[4]);
        memcpy(f + NOTE, f + note[1], 28);
        memcpy(f + PROGRAMS_NOTE, f + note[1], 28);
        const uint32_t twelve = 12, entry = 0x201;
        memcpy(f + PROGRAMS_NOTE + 4, &twelve, 4);
        memset(f + NAMES, 0, NOTE - NAMES);
        strcpy((char *)f + NAMES + 1, "libone.so.1");
        for (uint32_t i = 0; i < dynamic[4] / 4 && old[i]; i += 2) {
            is[n++] = old[i];
            is[n++] = old[i] == 14 ? 1 : old[i] == 5 ? NAMES : old[i] == 10 ? NOTE - NAMES : old[i + 1];
        }
        n += 2;
        memcpy(f + DYNAMIC, is, n * 4);
        segment(f, 2, 2, DYNAMIC, DYNAMIC, n * 4, 4, 4);
        segment(f, 3, 4, NOTE, NOTE, 60, 4, 4);
        segment(f, 4, 4, PROGRAMS_NOTE, PROGRAMS_NOTE, 28, 4, 4);
        memcpy(f + 24, &entry, 4);
        hash_again(f, lib_len[L_ONE]);
        memcpy(both, f, sizeof both);
        memset(both + NOTE + LOAD_LIB_HASH, 0, 32);
        put_lib(L_ONE, f, lib_len[L_ONE]);
        CHECK_EQ(fs_mem_put("/var/bin/both", both, lib_len[L_ONE]), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/both", 0755), FS_OK);
        for (int i = 0; i < 3; i++) {
            bool program = first ? i == 2 : i == 0;
            native(program ? "native /var/bin/both" : "native /var/bin/use");
            load_all();
            CHECK(!failed && is_loaded((unsigned)i));
            if (!program)
                CHECK(libs_right((unsigned)i, files));
        }
        CHECK(parts_at(3) && !parts_at(4));         // the program's code, `use`'s, and each library's
        for (unsigned i = 0; i < 3; i++)
            ends_at(i);
        nothing_held();
    }
}

// Killed after any number of steps; the other start goes on. Both begin at once, so each waits for parts that the other loads.
TEST(killed_while_its_libraries_load) {
    for (unsigned steps = 0; steps < 60; steps++)
        for (unsigned victim = 0; victim < 2; victim++) {
            libs_fresh();
            native("native /var/bin/use");
            native("native /var/bin/use");
            tick = 0;
            clears(0);
            clears(1);
            polls(steps);
            cur = victim;
            kill_it(job_of_place.id);
            core1_ends(NATIVE_STOPPED, 0);
            step(false);
            CHECK(!tasks[victim]);
            load_all();
            CHECK(libs_right(!victim, of_lib_file));
            all_over();
        }
}

// Each read and each look at a file fails once, in the first start or in one that finds all in memory.
TEST(a_start_with_libraries_that_fails) {
    static const fs_mem_op_t op[] = { FS_MEM_OPEN, FS_MEM_READ, FS_MEM_SEEK, FS_MEM_STAT, FS_MEM_FSTAT };
    unsigned bad = 0, good = 0;
    for (unsigned o = 0; o < sizeof op / sizeof *op; o++)
        for (unsigned second = 0; second < 2; second++)
            for (unsigned nth = 1; nth < 40; nth++) {
                libs_fresh();
                if (second) {
                    native("native /var/bin/use");
                    load_all();
                }
                fs_mem_fail(op[o], nth, FS_IO);
                native("native /var/bin/use");
                bool begun = tasks[second] != NULL;
                load_all();
                fs_mem_fail(op[o], 0, FS_OK);
                if (begun && !is_loaded(second)) {
                    cur = second;
                    CHECK(place.stop);
                    core1_ends(NATIVE_STOPPED, 0);
                    CHECK(!step(false) && failed);
                    bad++;
                } else if (begun) {
                    CHECK(libs_right(second, of_lib_file));
                    good++;
                } else {
                    CHECK(failed);
                    bad++;
                }
                if (second)
                    CHECK(libs_right(0, of_lib_file));
                all_over();
            }
    printf("starts with a failing card: %u refused, %u right\n", bad, good);
    CHECK(bad > 40 && good > 40);
}

// Memory is short: for the code of one of them, or for what is noted while they load.
TEST(no_memory_for_a_library) {
    unsigned refused = 0;
    for (unsigned free_kb = 1; free_kb < 24; free_kb++) {
        libs_fresh();
        void *rest[64] = { 0 };
        unsigned n = 0;
        for (size_t b = POOL_BYTES; b >= 512; b /= 2)
            while (n < 64 && (rest[n] = psheap_alloc(b)))
                n++;
        for (unsigned got = 0, k = n; k && got < free_kb * 1024; )
            got += 512u << (n - k), psheap_free(rest[--k]), rest[k] = NULL;
        native("native /var/bin/use");
        if (failed) {
            refused++;
            CHECK(!tasks[0]);
        } else {
            load_all();
            CHECK(libs_right(0, of_lib_file));
            ends_at(0);
        }
        for (unsigned k = 0; k < n; k++)
            if (rest[k])
                psheap_free(rest[k]);
        nothing_held();
    }
    printf("short of memory: %u of 23 starts refused\n", refused);
    CHECK(refused > 1);
}
// A program and libraries of several reads: their data made longer, with a pattern.
static void longer(int i, uint32_t more) {
    uint8_t *f = of_lib_file[i];
    uint32_t last = 0, s[8];
    for (uint32_t at = 52; at < 52 + 32u * f[44]; at += 32) {
        memcpy(s, f + at, sizeof s);
        if (s[0] == 1 && s[1])
            last = at;
    }
    CHECK(last);
    memcpy(s, f + last, sizeof s);
    uint32_t end = s[1] + s[4];
    CHECK(end <= lib_len[i] && lib_len[i] + more <= LIB_MAX);
    memmove(f + end + more, f + end, lib_len[i] - end);
    for (uint32_t k = 0; k < more; k++)
        f[end + k] = (uint8_t)(k * 7 + k / 251 + (uint32_t)i);
    s[4] += more;
    s[5] += more;
    memcpy(f + last, s, sizeof s);
    lib_len[i] += more;
    hash_again(f, lib_len[i]);
    put_lib(i, f, lib_len[i]);
}
// ... and its code, so that its data begins that much later. What it refers to is wrong then: nothing here is linked or run.
static void longer_code(int i, uint32_t more) {
    uint8_t *f = of_lib_file[i];
    uint32_t code[8], data[8], a = 52, b = 52 + 32;
    memcpy(code, f + a, sizeof code);
    memcpy(data, f + b, sizeof data);
    CHECK(more % 32 == 0 && code[0] == 1 && data[0] == 1 && !code[1] && code[4] == data[1] && lib_len[i] + more <= LIB_MAX);
    memmove(f + data[1] + more, f + data[1], lib_len[i] - data[1]);
    for (uint32_t k = 0; k < more; k++)
        f[data[1] + k] = (uint8_t)(k * 5 + k / 241 + (uint32_t)i);
    code[4] += more, code[5] += more;
    data[1] += more, data[2] += more, data[3] += more;
    memcpy(f + a, code, sizeof code);
    memcpy(f + b, data, sizeof data);
    lib_len[i] += more;
    hash_again(f, lib_len[i]);
    put_lib(i, f, lib_len[i]);
}
static void large_libs(void) {
    libs_fresh();
    longer(L_USE, 19000);
    longer(L_TWO, 17004);
    longer(L_ONE, 20400);
}
static void starts_right(void) {
    native("native /var/bin/use");
    CHECK(!failed);
    if (room_is)
        tick = 0;                       // small pieces: many in one pass
    load_all();
    CHECK(libs_right(0, of_lib_file));
    ends_at(0);
    nothing_held();
}

// What is read at once may be of any size, and another one in the middle of a file: the same program is there.
TEST(large_files_in_any_pieces) {
    large_libs();
    steps_large = steps_small = later_large = 0;
    starts_right();
    CHECK(steps_large > 9 && !steps_small);
    large_libs();
    sram_free = 0;
    steps_large = 0;
    starts_right();
    CHECK(!steps_large && steps_small > 15);
    for (unsigned pass = 0; pass < 24; pass++)          // the SRAM gets short after some passes, or is there again
        for (int first = 0; first < 2; first++) {
            large_libs();
            sram_free = first ? SIZE_MAX : 0;
            steps_large = steps_small = 0;
            native("native /var/bin/use");
            clears(0);
            for (unsigned k = 0; k < pass; k++)
                native_poll();
            sram_free = first ? 0 : SIZE_MAX;
            load_all();
            CHECK(libs_right(0, of_lib_file));
            CHECK(pass < 2 || pass > 6 || (steps_large && steps_small));
            ends_at(0);
            nothing_held();
        }
    sram_free = SIZE_MAX;
    large_libs();
    uint32_t note = 0;
    for (uint32_t at = 52; at < 52 + 32u * of_lib_file[L_ONE][44]; at += 32)
        if (of_lib_file[L_ONE][at] == 4)
            memcpy(&note, of_lib_file[L_ONE] + at + 4, 4);
    CHECK(note);
    for (uint32_t cut = 0; cut <= 32; cut++) {          // a library's hash across the end of a piece
        large_libs();
        room_is = note + LOAD_LIB_HASH + cut;
        starts_right();
    }
    uint32_t seed = 7;
    for (unsigned i = 0; i < 300; i++) {
        large_libs();
        native("native /var/bin/use");
        unsigned waits = i % 40;
        for (unsigned k = 0; k < 400 && !is_loaded(0); k++) {
            seed = seed * 1103515245u + 12345u;
            room_is = 1 + (seed >> 16) % 8192;
            sram_free = seed >> 30 ? SIZE_MAX : 0;
            if (k == waits) {                           // core 1 clears the memory only now: nothing may be there yet
                core1_span_t d = tasks[0]->at.mem.data;
                memset((void *)(uintptr_t)d.start, 0, d.end - d.start);
                clears(0);
            }
            native_poll();
        }
        CHECK(libs_right(0, of_lib_file));
        ends_at(0);
        nothing_held();
    }
    room_is = 0;
    sram_free = SIZE_MAX;
    CHECK(later_large > 100);
}

// Data that begins after the first 4 KB of a piece waits for core 1's clearing too.
TEST(data_late_in_a_piece) {
    for (uint32_t more = 0; more <= 12288; more += 1024) {
        libs_fresh();
        for (int i = 0; i < 3; i++)
            longer_code(i, more);
        native("native /var/bin/use");
        CHECK(!failed);
        for (unsigned k = 0; k < 50; k++)
            native_poll();
        CHECK(!is_loaded(0));
        core1_span_t d = tasks[0]->at.mem.data;
        memset((void *)(uintptr_t)d.start, 0, d.end - d.start);
        load_all();
        CHECK(libs_right(0, of_lib_file));
        ends_at(0);
        nothing_held();
    }
}

// The larger piece is taken only if so much stays free that a login and a connection have room besides, also one that is opening.
TEST(a_larger_read_leaves_room) {
    for (unsigned opening = 0; opening < 3; opening++) {
        size_t least = 8192 + (size_t)HEAP_RESERVE * (2 + opening);
        heap_reserve_opening(opening);
        for (int enough = 0; enough < 2; enough++) {
            large_libs();
            sram_free = least - !enough;
            steps_large = steps_small = 0;
            starts_right();
            CHECK(enough ? steps_large && !steps_small : steps_small && !steps_large);
        }
    }
    heap_reserve_opening(0);
    sram_free = SIZE_MAX;
}

static void with_libraries(void) {
    RUN(large_files_in_any_pieces);
    RUN(data_late_in_a_piece);
    RUN(a_larger_read_leaves_room);
    RUN(a_program_with_libraries);
    RUN(a_library_is_read_once);
    RUN(a_library_changed_in_a_pc);
    RUN(a_library_replaced);
    RUN(a_later_library_is_missing);
    RUN(a_library_that_others_can_change);
    RUN(the_libraries_of_an_installed_program);
    RUN(a_damaged_library);
    RUN(what_is_no_library);
    RUN(a_library_without_a_name);
    RUN(libraries_that_need_each_other);
    RUN(as_many_libraries_as_there_may_be);
    RUN(a_library_as_large_as_all_memory);
    RUN(a_library_with_a_mark);
    RUN(a_library_and_a_program_of_the_same_bytes);
    RUN(killed_while_its_libraries_load);
    RUN(a_start_with_libraries_that_fails);
    RUN(no_memory_for_a_library);
}
#else
static void with_libraries(void) { }
#endif

#if CODECOPY
// --- code that runs from flash --------------------------------------------------------------------------------------------

static bool from_flash(unsigned i) {
    const box_mem_t *m = &tasks[i]->at.mem;
    return m->code.start >= CODEFLASH_WINDOW && m->code.end <= CODEFLASH_WINDOW + CODEAREA_BYTES;
}

// /var/bin/x was run once and copied, and nobody runs it. What is read from here on is counted.
static codearea_copy_t *copied(void) {
    static fs_backend_t seen;
    native("native /var/bin/x");
    load_all();
    CHECK(is_loaded(0) && !from_flash(0) && copy_all() == 1 && !copy_all());
    ends_at(0);
    CHECK(!parts_at(0) && copies_in(CODEAREA_GOOD) == 1);
    seen = fs_mem_backend;
    seen.read = read_counted;
    fs_init(&seen);
    read_bytes = 0;
    return &codecopy_area()->copy[0];
}
// Bytes read since the last time, in whole files: a start looks at the heads too.
static unsigned readings(void) {
    unsigned n = (unsigned)(read_bytes / file_len);
    read_bytes = 0;
    return n;
}
// The code's bytes of a copy, for the one who writes the flash.
static uint8_t *code_of(const codearea_copy_t *c) { return flash + codearea_code(c); }

TEST(it_runs_from_flash) {
    for (int boot = 0; boot < 2; boot++) {
        shared_fresh();
        codearea_copy_t *c = copied();
        if (boot)
            codecopy_forget();
        uint8_t was[CODEAREA_SECTOR * 4];
        memcpy(was, flash, sizeof was);
        native("native /var/bin/x");
        CHECK(!failed && parts_at(0)->bytes < 1024);
        native("native /var/bin/x");            // it waits, and joins
        c = &codecopy_area()->copy[0];
        CHECK_EQ(c->users, 1);
        load_all();
        CHECK(from_flash(0) && from_flash(1) && version_of(0) == 0 && version_of(1) == 0);
        CHECK_EQ(readings(), 2);
        CHECK(parts_users(parts_at(0)) == 2 && !parts_at(1) && c->users == 1);
        const load_t *l = &tasks[0]->at;
        CHECK(l->mem.code.start == CODEFLASH_WINDOW + codearea_code(c) && l->mem.code.start % CORE1_ARENA_WAY == CORE1_ARENA_AT);
        CHECK(l->mem.code.end - l->mem.code.start == c->code && l->entry > l->mem.code.start && l->entry < l->mem.code.end);
        ends_at(0);
        CHECK(c->users == 1 && version_of(1) == 0);
        ends_at(1);
        CHECK(c->users == 0 && c->state == CODEAREA_GOOD && !memcmp(was, flash, sizeof was));
        nothing_held();
    }
}

// One bit of it is another: in its first byte, the last of the file's, the first and last of the filling, and in the middle. It runs from
// PSRAM, and the copy is no more.
TEST(a_damaged_copy) {
    for (int where = 0; where < 5; where++) {
        shared_fresh();
        codearea_copy_t *c = copied();
        CHECK(in_code + 2 < c->code);           // the filling is more than one byte
        code_of(c)[(uint32_t[]){ 0, in_code, in_code + 1, c->code - 1, c->code / 2 }[where]] ^= 16;
        native("native /var/bin/x");
        load_all();
        CHECK(!from_flash(0) && version_of(0) == 0 && readings() == 2);
        CHECK_EQ(c->state, CODEAREA_DAMAGED);
        CHECK(c->users == 0 && parts_users(parts_at(0)) == 1 && !parts_at(1));
        ends_at(0);
        native("native /var/bin/x");            // not looked at again
        load_all();
        CHECK(version_of(0) == 0 && !from_flash(0) && readings() == 1);
        all_over();
    }
}

// The window shows other bytes from some moment on, and is set again by this start or by another one's: no copy is called damaged for
// it, and what was compared meanwhile isn't believed.
TEST(the_window_is_lost) {
    unsigned before = 0, after = 0;
    for (unsigned k = 0; k < 14; k++)
        for (int another = 0; another < 2; another++) {
            shared_fresh();
            codearea_copy_t *c = copied();
            put_version("/var/bin/y", 1, 0755);
            uint32_t was = losses;
            native("native /var/bin/x");
            clears(0);
            tick = 20000;                       // one step in each pass
            polls(k);
            bool done = is_loaded(0);
            show(LOST);
            if (another) {
                native("native /var/bin/y");
                polls(1);
            }
            tick = 0;
            load_all();
            if (done && !another)
                show(RIGHT);                    // nobody looked since
            CHECK(is_loaded(0) && version_of(0) == 0 && (!another || version_of(1) == 1));
            CHECK(from_flash(0) == done && c->state == CODEAREA_GOOD && c->users == done);
            before += !done;
            after += done;
            CHECK(losses == was + (!done || another));
            all_over();
        }
    CHECK(before > 4 && after > 4);
}

// Another file as long as the old one. The copy is the old one's and stays; the new one isn't read twice at each start.
TEST(a_copy_of_another_file) {
    shared_fresh();
    codearea_copy_t *c = copied();
    put_version("/var/bin/x", 1, 0755);
    for (int k = 0; k < 3; k++) {
        native("native /var/bin/x");
        load_all();
        CHECK(!from_flash(0) && version_of(0) == 1);
        CHECK_EQ(readings(), k ? 1 : 2);
        CHECK(c->state == CODEAREA_GOOD && c->users == 0);
        if (k == 1)
            CHECK_EQ(copy_all(), 1);
        if (k == 1) {
            ends_at(0);
            break;
        }
        ends_at(0);
    }
    // Both files, in turn: each from its own copy, and after the first time without a second reading.
    put_version("/var/bin/y", 0, 0755);
    for (int k = 0; k < 6; k++) {
        native(k % 2 ? "native /var/bin/y" : "native /var/bin/x");
        load_all();
        CHECK_EQ(version_of(0), !(k % 2));
        CHECK(from_flash(0) == (k != 1));       // y wasn't seen yet: the newer copy is tried first
        CHECK_EQ(readings(), k == 1 ? 2 : 1);
        ends_at(0);
    }
    nothing_held();
}

// Who waits for the one that compares in vain goes on waiting, and joins what that one loads then: no second memory for the code.
TEST(two_at_a_damaged_copy) {
    for (int damaged = 0; damaged < 2; damaged++) {     // or another file's
        shared_fresh();
        codearea_copy_t *c = copied();
        if (damaged)
            code_of(c)[in_code] ^= 1;
        else
            put_version("/var/bin/x", 1, 0755);
        native("native /var/bin/x");
        native("native /var/bin/x");
        clears(0);
        clears(1);
        tick = 20000;
        for (unsigned n = 0; n < 60; n++) {
            native_poll();
            CHECK(!parts_at(1));
        }
        tick = 0;
        CHECK(is_loaded(0) && is_loaded(1) && version_of(0) == !damaged && version_of(1) == !damaged && !from_flash(0) && !from_flash(1));
        CHECK(c->state == (damaged ? CODEAREA_DAMAGED : CODEAREA_GOOD) && c->users == 0 && parts_users(parts_at(0)) == 2);
        CHECK_EQ(readings(), 3);
        flash_work();
        CHECK_EQ(copies_in(CODEAREA_DAMAGED), 0);
        all_over();
    }
}

// The first of three is killed while it compares. Nobody waits twice, so both others compare; in the end they have one part.
TEST(who_waited_compares) {
    shared_fresh();
    const codearea_copy_t *c = copied();
    for (int i = 0; i < 3; i++)
        native("native /var/bin/x");
    for (unsigned i = 0; i < 3; i++)
        clears(i);
    tick = 20000;
    polls(2);
    CHECK(!is_loaded(0));
    kill_first();
    ends_at(0);
    polls(60);
    CHECK(is_loaded(1) && is_loaded(2) && from_flash(1) && from_flash(2) && parts_users(parts_at(0)) == 2 && !parts_at(1) && c->users == 1);
    all_over();
}

// Were the data to end behind what core 1 has cleared, the program wouldn't start: nobody cleared what lies there.
TEST(data_behind_what_is_cleared) {
    for (int k = 0; k < 2; k++) {
        shared_fresh();
        native("native /var/bin/x");
        CHECK(tasks[0]->at.heap <= tasks[0]->cleared);
        tasks[0]->cleared = tasks[0]->at.heap - (uint32_t)k;
        load_all();
        CHECK(is_loaded(0) == !k);
        if (k) {
            cur = 0;
            core1_ends(NATIVE_STOPPED, 0);
            CHECK(!step(false) && failed && strstr(said, "its data don't lie where they were to (a bug)"));
        } else {
            ends_at(0);
        }
        all_over();
    }
}

// No memory for what belongs to a copy: refused, and the copy isn't in use.
TEST(no_memory_beside_a_copy) {
    shared_fresh();
    const codearea_copy_t *c = copied();
    void *rest[64] = { 0 };
    unsigned n = 0;
    for (size_t b = POOL_BYTES; b > 64; b /= 2)
        while (n < 64 && (rest[n] = psheap_alloc(b)))
            n++;
    native("native /var/bin/x");
    CHECK(failed && strstr(said, "not enough memory for its code: ") && c->users == 0);
    while (n)
        psheap_free(rest[--n]);
    native("native /var/bin/x");
    load_all();
    CHECK(from_flash(0));
    all_over();
}

// It is killed after each step, or a read fails: that says nothing about the copy.
TEST(a_comparison_that_ends_early) {
    unsigned early = 0;
    for (unsigned k = 0; k < 24; k++) {
        shared_fresh();
        codearea_copy_t *c = copied();
        tick = 20000;                           // one step in each pass
        if (k >= 12)
            fs_mem_fail(FS_MEM_READ, k - 11, FS_IO);
        native("native /var/bin/x");
        bool begun = tasks[0];
        if (begun && k < 12) {
            clears(0);
            polls(k);
            early += !is_loaded(0);
            kill_first();
            ends_at(0);
        } else if (begun) {
            load_all();
            early += !is_loaded(0);
            if (!is_loaded(0)) {
                core1_ends(NATIVE_STOPPED, 0);
                CHECK(!step(false) && failed);
            }
        }
        fs_mem_fail(FS_MEM_READ, 0, FS_OK);
        tick = 0;
        CHECK(c->state == CODEAREA_GOOD && (is_loaded(0) || c->users == 0));
        if (tasks[0])
            ends_at(0);
        native("native /var/bin/x");
        load_all();
        CHECK(from_flash(0) && version_of(0) == 0);
        all_over();
    }
    CHECK(early > 3);
}

// The file is written to between the two readings: refused. And a byte of its code during the comparison: never a mix.
static unsigned change_at;
static bool no_more_hash;               // what happens then: no second hash can be had; else the file is another
static fs_err_t read_then_change(fs_file_store_t *f, void *buf, size_t n, size_t *got) {
    fs_err_t err = read_counted(f, buf, n, got);
    if (!change_at || --change_at)
        return err;
    if (no_more_hash) {
        no_hash = true;
    } else {
        uint8_t other_one[sizeof file];
        memcpy(other_one, versions[0], file_len);
        other_one[in_data] ^= 3;
        CHECK_EQ(fs_mem_put("/var/bin/x", other_one, file_len), FS_OK);
    }
    return err;
}
TEST(a_file_changed_between_two_readings) {
    unsigned refused = 0;
    for (unsigned k = 1; k < 16; k++) {
        shared_fresh();
        codearea_copy_t *c = copied();
        code_of(c)[in_code] ^= 1;
        fs_backend_t b = fs_mem_backend;
        b.read = read_then_change;
        fs_init(&b);
        change_at = k;
        native("native /var/bin/x");
        load_all();
        change_at = 0;
        if (tasks[0] && !is_loaded(0)) {
            core1_ends(NATIVE_STOPPED, 0);
            CHECK(!step(false) && failed && strstr(said, "changed while it was read"));
            refused++;
        }
        all_over();
    }
    CHECK(refused > 0);
    // The same without a line in the list of shared code.
    unsigned alone = 0;
    for (unsigned k = 1; k < 16; k++) {
        shared_fresh();
        code_of(copied())[in_code] ^= 1;
        static part_ref_t others[PARTS_MAX];
        static uint8_t mem[PARTS_MAX];
        part_file_t o = { .path = "/o" };
        for (unsigned i = 0; i < PARTS_MAX; i++)
            CHECK(parts_new(&others[i], 1000 + i, 1, &mem[i], 1, 1, 1, &o));
        fs_backend_t b = fs_mem_backend;
        b.read = read_then_change;
        fs_init(&b);
        change_at = k;
        native("native /var/bin/x");
        load_all();
        change_at = 0;
        if (tasks[0] && !is_loaded(0)) {
            core1_ends(NATIVE_STOPPED, 0);
            CHECK(!step(false) && failed && strstr(said, "changed while it was read"));
            alone++;
        }
        for (unsigned i = 0; i < PARTS_MAX; i++)
            CHECK(parts_drop(&others[i]) == &mem[i]);
        all_over();
    }
    CHECK_EQ(alone, refused);
    // No hash can be had from some moment on; between the two readings is one of them: it has its own code then.
    unsigned between = 0;
    for (unsigned k = 1; k < 16; k++) {
        shared_fresh();
        codearea_copy_t *c = copied();
        code_of(c)[in_code] ^= 1;
        fs_backend_t b = fs_mem_backend;
        b.read = read_then_change;
        fs_init(&b);
        change_at = k;
        no_more_hash = true;
        native("native /var/bin/x");
        load_all();
        no_more_hash = no_hash = false;
        change_at = 0;
        CHECK(is_loaded(0) && version_of(0) == 0 && !from_flash(0) && c->users == 0);
        between += c->state == CODEAREA_DAMAGED && !parts_at(0);
        all_over();
    }
    CHECK(between > 0);
}

// What may not run from a copy though the same bytes are there: a user's file, and one that is no longer root's alone.
TEST(whose_file_it_is) {
    for (int k = 0; k < 2; k++) {
        shared_fresh();
        codearea_copy_t *c = copied();
        CHECK_EQ(k ? fs_set_owner(&FS_SYSTEM, "/var/bin/x", 1000, 1000) : fs_set_mode(&FS_SYSTEM, "/var/bin/x", 0775), FS_OK);
        native("native /var/bin/x");
        load_all();
        CHECK(!from_flash(0) && version_of(0) == 0 && c->users == 0 && c->state == CODEAREA_GOOD && readings() == 1);
        all_over();
    }
}

// Nothing can be hashed, or the list of shared code has no line: the first has its own code, the second runs from flash alone.
TEST(a_copy_without_the_list) {
    shared_fresh();
    codearea_copy_t *c = copied();
    no_hash = true;
    native("native /var/bin/x");
    load_all();
    CHECK(!from_flash(0) && version_of(0) == 0 && c->users == 0 && c->state == CODEAREA_GOOD);
    ends_at(0);
    no_hash = false;
    for (int bad = 0; bad < 2; bad++) {
        static part_ref_t others[PARTS_MAX];
        static uint8_t mem[PARTS_MAX];
        part_file_t f = { .path = "/o" };
        for (unsigned i = 0; i < PARTS_MAX; i++)
            CHECK(parts_new(&others[i], 1000 + i, 1, &mem[i], 1, 1, 1, &f));
        code_of(c)[in_code] ^= (uint8_t)bad;
        native("native /var/bin/x");
        load_all();
        CHECK(is_loaded(0) && from_flash(0) == !bad && version_of(0) == 0 && c->users == !bad);
        ends_at(0);
        if (bad) {                              // another file of the same length: read twice once, and remembered
            code_of(c)[in_code] ^= 1;           // before its record is gone
            codecopy_forget();
            put_version("/var/bin/x", 1, 0755);
            for (int k = 0; k < 3; k++) {
                read_bytes = 0;
                native("native /var/bin/x");
                load_all();
                CHECK(version_of(0) == 1 && readings() == (k ? 1 : 2));
                ends_at(0);
            }
        }
        for (unsigned i = 0; i < PARTS_MAX; i++)
            CHECK(parts_drop(&others[i]) == &mem[i]);
        CHECK_EQ(codecopy_area()->copy[0].users, 0);
    }
    nothing_held();
}

// More files than are remembered: the one used longest ago is forgotten, and costs a second reading.
TEST(what_is_remembered) {
    shared_fresh();
    copied();
    uint8_t key[CODEAREA_HASH] = { 1 };
    for (uint32_t i = 0; i < 40; i++) {
        fs_stat_t st = { .size = codecopy_area()->copy[0].file_len };
        st.id.ino = 5000 + i;
        codecopy_remember(&st, key);            // another key than the copy's
        st.id.ino = 5000;
        codecopy_remember(&st, key);
    }
    unsigned known = 0;
    const codearea_copy_t *c = codecopy_area()->copy;
    for (uint32_t i = 0; i < 40; i++) {
        fs_stat_t st = { .size = c->file_len };
        st.id.ino = 5000 + i;
        codearea_copy_t *got = codecopy_take(&st, c->code, c->at, NULL);
        CHECK(!got || got == c);
        CHECK(i || !got);                       // the one used again and again is still there
        known += !got;
        if (got)
            codecopy_unuse(got);
    }
    CHECK_EQ(known, 32);
    fs_stat_t st = { .size = c->file_len };
    st.id.ino = 5000;
    st.id.gen = 1;                              // the same number, another file
    codearea_copy_t *got = codecopy_take(&st, c->code, c->at, NULL);
    CHECK(got == c);
    codecopy_unuse(got);
    // Files of users' get no line: x, which is another file than the copy's, is read once after all of them.
    put_version("/var/bin/x", 1, 0755);
    for (int k = 0; k < 42; k++) {
        bool x = k < 2 || k == 41;
        if (!x)
            put_version("/var/bin/z", 2, 0777);
        read_bytes = 0;
        native(x ? "native /var/bin/x" : "native /var/bin/z");
        load_all();
        CHECK(version_of(0) == (x ? 1 : 2) && readings() == (k ? 1 : 2));
        ends_at(0);
    }
    fs_remove(&FS_SYSTEM, "/var/bin/z");
    nothing_held();
}

#ifdef SOS_SHARED_LIBS
// The program and its libraries, all from flash: the first start with SOS's reader gone, the second without reading the libraries.
TEST(libraries_from_flash) {
    for (int bad = 0; bad < 4; bad++) {         // 1 to 3: that one's copy is damaged
        libs_fresh();
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(0, of_lib_file) && copy_all() == 3);
        ends_at(0);
        for (int k = 0; k < 2; k++) {
            unsigned damaged = 0;
            for (unsigned i = 0; !k && bad && i < 3; i++) {
                codearea_copy_t *c = &codecopy_area()->copy[i];
                if (c->file_len == lib_len[bad - 1]) {
                    code_of(c)[c->code - 1] ^= 1;
                    damaged++;
                }
            }
            CHECK(k || damaged == (bad != 0));
            native("native /var/bin/use");
            load_all();
            CHECK(libs_right((unsigned)k, of_lib_file) && !parts_at(3));
            const box_mem_t *m = &tasks[k]->at.mem;
            CHECK(from_flash((unsigned)k) == (bad != 1));
            CHECK((m->lib[0].start < BASE) == (bad != 2) && (m->lib[1].start < BASE) == (bad != 3));
            CHECK(bad == 2 || m->lib[0].start % CORE1_ARENA_WAY == 1984);
            CHECK_EQ(copies_in(CODEAREA_DAMAGED), bad != 0);
            CHECK_EQ(fs_mem_open_files(), 2);   // SOS's readers, which spare the next start the reading
        }
        CHECK_EQ(fs_mem_open_files(), 2);
        ends_at(0);
        CHECK(libs_right(1, of_lib_file));
        all_over();
    }
}

// Two copies as long as each other of one library, the newer one written later: the older library finds its own at once.
TEST(two_versions_of_a_library) {
    libs_fresh();
    static uint8_t newer[3][LIB_MAX];
    memcpy(newer, of_lib_file, sizeof newer);
    fs_backend_t seen = fs_mem_backend;
    seen.read = read_counted;
    fs_init(&seen);
    uint64_t took[2];
    for (int k = 0; k < 4; k++) {
        bool n = k % 2;
        if (k == 1) {
            uint32_t at = 52, from, len;
            while (newer[L_ONE][at] != 1)
                at += 32;
            memcpy(&from, newer[L_ONE] + at + 4, 4);
            memcpy(&len, newer[L_ONE] + at + 16, 4);
            newer[L_ONE][from + len - 1] ^= 1;  // the last byte of its code
            hash_again(newer[L_ONE], lib_len[L_ONE]);
        }
        put_lib(L_ONE, n ? newer[L_ONE] : of_lib_file[L_ONE], lib_len[L_ONE]);
        read_bytes = 0;
        native("native /var/bin/use");
        load_all();
        took[k / 2] = read_bytes;
        CHECK(libs_right(0, n ? newer : of_lib_file) && (tasks[0]->at.mem.lib[1].start < BASE) == (k > 1));
        CHECK_EQ(copy_all(), k == 0 ? 3 : k == 1);
        ends_at(0);
    }
    CHECK_EQ(took[0], took[1]);
    nothing_held();
}

// A header that has a library's hash as it is, or a program's with the library's bit turned, is nobody's.
TEST(a_library_is_no_program) {
    for (int turned = 0; turned < 2; turned++) {
        libs_fresh();
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(0, of_lib_file));
        for (unsigned i = 0; i < 3; i++)
            parts_at(i)->hash[PARTS_HASH - 1] ^= (uint8_t)turned;
        CHECK_EQ(copy_all(), 3);
        for (unsigned i = 0; i < 3; i++)
            parts_at(i)->hash[PARTS_HASH - 1] ^= (uint8_t)turned;
        ends_at(0);
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(0, of_lib_file) && from_flash(0) == !turned);
        CHECK((tasks[0]->at.mem.lib[0].start < BASE) == !turned && (tasks[0]->at.mem.lib[1].start < BASE) == !turned);
        CHECK_EQ(copies_in(CODEAREA_GOOD), 3);
        all_over();
    }
}
#endif

// --- the writer -------------------------------------------------------------------------------------------------------------

// Passes of the main loop, each when the last one asked for it, until nothing more is asked for or `seconds` are over. In each at most
// one sector is erased, and one in a second; and no pass is asked for again and again that does nothing.
static void main_loop(unsigned seconds) {
    const uint64_t end = now + seconds * 1000000ull;
    unsigned idle = 0;
    while (now < end) {
        unsigned was = erases;
        due_at = UINT64_MAX;
        in_loop = true;
        native_poll();
        in_loop = false;
        CHECK(erases - was <= 1 && heap_tag_used_in(HEAP_NATIVE, HEAP_POOL_SRAM) < 4096);
        if (due_at == UINT64_MAX)
            return;
        idle = due_at <= now && !codearea_emptying(codecopy_area()) ? idle + 1 : 0;     // that looks at some of the flash in each
        CHECK(idle < 50);
        if (idle >= 50)
            return;
        now = due_at > now ? due_at : now;
    }
}
static void writer_fresh(void) {
    shared_fresh();
    conf.code_flash_off = 0;
    now = 5000000000;
    tick = 0;                           // it goes on in main_loop() only
    codecopy_rest(false);
}

// A program is over at once, or stays: its code gets a copy, and the next start runs from there. The PSRAM is given back.
TEST(it_writes_a_copy) {
    for (int stays = 0; stays < 2; stays++) {
        writer_fresh();
        native("native /var/bin/x");
        load_all();
        CHECK(is_loaded(0) && parts_users(parts_at(0)) == 2);
        if (!stays)
            ends_at(0);
        CHECK(parts_users(parts_at(0)) == 1u + (unsigned)stays);
        main_loop(3600);
        CHECK(now < 5000000000 + 20 * 1000000ull);
        CHECK(copies_in(CODEAREA_GOOD) == 1 && (parts_at(0) != NULL) == stays);
        char name[CODEAREA_NAME + 1];
        codearea_name(codecopy_area(), codearea_list(codecopy_area(), 0), name);
        CHECK(!strcmp(name, "x"));
        unsigned i = (unsigned)stays;
        for (; i < 3; i++)
            native("native /var/bin/x");
        load_all();
        for (i = (unsigned)stays; i < 3; i++)
            CHECK(from_flash(i) && version_of(i) == 0);
        if (stays) {
            CHECK(!from_flash(0) && version_of(0) == 0 && parts_users(parts_at(0)) == 1 && parts_users(parts_at(1)) == 2);
            ends_at(0);
        }
        CHECK(!parts_at(1) && parts_at(0)->bytes < 1024);
        unsigned was = erases;
        main_loop(3600);
        CHECK_EQ(erases, was);
        all_over();
    }
}

// Memory is short: who needs it gets what the writer holds, but only if that frees it. The next start begins the copy anew.
TEST(the_writer_gives_way) {
    for (int used = 0; used < 2; used++) {
        writer_fresh();
        native("native /var/bin/x");
        load_all();
        CHECK(codearea_writing(codecopy_area()));
        if (!used)
            ends_at(0);
        CHECK(!codecopy_give_way(POOL_BYTES));                      // that wouldn't fit without it either
        CHECK_EQ(codecopy_give_way(4096), !used);
        CHECK(!codecopy_give_way(4096) && codearea_writing(codecopy_area()) == used && (parts_at(0) != NULL) == used);
        main_loop(3600);
        CHECK_EQ(copies_in(CODEAREA_GOOD), used);
        if (!used) {
            native("native /var/bin/x");
            load_all();
            CHECK(!from_flash(0));
            ends_at(0);
            void *rest[64] = { 0 };
            unsigned n = 0;
            for (size_t b = POOL_BYTES; b > 64; b /= 2)
                while (n < 64 && (rest[n] = psheap_alloc(b)))
                    n++;
            CHECK(parts_at(0) && !heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, POOL_BYTES));   // more than there is
            CHECK(!heap_alloc_psram_top(HEAP_HEALTH, POOL_BYTES / 2) && !heap_psram_top_fits(POOL_BYTES / 2));
            CHECK(parts_at(0) && codearea_writing(codecopy_area()));
            void *got = heap_alloc_from(HEAP_HEALTH, HEAP_POOL_PSRAM, 4096);
            CHECK(got != NULL && !parts_at(0) && !codearea_writing(codecopy_area()));
            heap_release(HEAP_HEALTH, got);
            while (n)
                psheap_free(rest[--n]);
        }
        all_over();
    }
}

// New firmware is being installed, or on trial: what is being written is given up, and nothing is erased.
TEST(the_writer_rests) {
    for (int how = 0; how < 2; how++)
        for (unsigned seconds = 0; seconds < 2; seconds++) {
            writer_fresh();
            native("native /var/bin/x");
            load_all();
            main_loop(seconds);
            CHECK(codearea_writing(codecopy_area()));
            trial = how;
            codecopy_rest(!how);
            unsigned was = erases;
            main_loop(100);
            CHECK(erases == was && parts_users(parts_at(0)) == 1 && !copies_in(CODEAREA_GOOD));
            ends_at(0);
            trial = false;
            codecopy_rest(false);
            native("native /var/bin/x");
            load_all();
            main_loop(100);
            CHECK_EQ(copies_in(CODEAREA_GOOD), 1);
            all_over();
        }
}

// --- the switch ---
static void turn(bool on) {
    conf.code_flash_off = !on;
    codecopy_switched();
}

// Off while a copy is written: it is given up at once, and its memory given back. Nothing is written any more, for no start. On again:
// what still runs is copied without another start.
TEST(off_during_a_copy) {
    for (int stays = 0; stays < 2; stays++) {
        writer_fresh();
        native("native /var/bin/x");
        load_all();
        main_loop(1);
        CHECK(codearea_writing(codecopy_area()));
        if (!stays)
            ends_at(0);
        turn(false);
        CHECK(!codearea_writing(codecopy_area()) && (stays ? parts_users(parts_at(0)) == 1 : !parts_at(0)));
        unsigned was = erases;
        main_loop(3600);
        native("native /var/bin/x");
        load_all();
        main_loop(3600);
        CHECK(erases == was && !copies_in(CODEAREA_GOOD) && !from_flash(0) && parts_users(parts_at(0)) == 1u + (unsigned)stays);
        turn(true);
        main_loop(3600);
        CHECK(erases > was && copies_in(CODEAREA_GOOD) == 1);
        native("native /var/bin/x");
        load_all();
        CHECK(from_flash(1 + (unsigned)stays) && version_of(1 + (unsigned)stays) == 0);
        all_over();
    }
}

// Off with a copy there: it stays as it is, and no start gets it, also none beside a program that runs from it. That one runs on. On
// again: the copy is compared and used, also while the first still runs, whichever of the two ends first.
TEST(off_with_a_copy) {
    static uint8_t was[CODEAREA_BYTES];
    for (int first = 0; first < 2; first++) {
        writer_fresh();
        codecopy_rest(true);
        codearea_copy_t *c = copied();
        codecopy_rest(false);
        memcpy(was, flash, sizeof was);
        native("native /var/bin/x");
        load_all();
        CHECK(from_flash(0));
        turn(false);
        main_loop(100);
        native("native /var/bin/x");
        load_all();
        CHECK(from_flash(0) && version_of(0) == 0 && !from_flash(1) && version_of(1) == 0 && c->users == 1);
        ends_at(1);
        main_loop(100);
        CHECK(!memcmp(was, flash, sizeof was) && copies_in(CODEAREA_GOOD) == 1);
        turn(true);
        readings();
        native("native /var/bin/x");
        load_all();
        CHECK(from_flash(1) && version_of(1) == 0 && readings() == 1 && c->users == 2);
        ends_at((unsigned)first);
        CHECK(c->users == 1 && from_flash(!first) && version_of(!first) == 0);
        ends_at(!first);
        main_loop(100);
        CHECK(!c->users && !parts_at(0) && !memcmp(was, flash, sizeof was));
        all_over();
    }
}

// Off in the middle of a start, at each step of it, alone or beside one that runs from the copy: it has its code in memory unless it was
// loaded by then, and the next start doesn't get the copy, by whatever way. The copy is as good as before.
TEST(off_during_a_start) {
    unsigned before = 0, after = 0;
    for (unsigned k = 0; k < 28; k++) {
        const unsigned beside = k & 1, i = beside;
        writer_fresh();
        codecopy_rest(true);
        codearea_copy_t *c = copied();
        codecopy_rest(false);
        if (beside) {
            native("native /var/bin/x");
            load_all();
            CHECK(from_flash(0));
        }
        native("native /var/bin/x");
        clears(i);
        tick = 20000;
        polls(k / 2);
        const bool was = is_loaded(i);
        before += !was;
        after += was;
        turn(false);
        native("native /var/bin/x");
        tick = 0;
        load_all();
        CHECK(!beside || (from_flash(0) && version_of(0) == 0));
        CHECK(is_loaded(i) && version_of(i) == 0 && from_flash(i) == was && is_loaded(i + 1) && version_of(i + 1) == 0 && !from_flash(i + 1));
        CHECK(c->state == CODEAREA_GOOD && c->users == (beside || was));
        all_over();
        CHECK(!c->users);
    }
    printf("off during a start: %u before it was loaded, %u after\n", before, after);
    CHECK(before > 2 && after > 4);
}

#ifdef SOS_SHARED_LIBS
// Libraries' copies with the switch off at each step of a start: the next start has none of them from flash, and all runs right.
TEST(off_with_libraries) {
    unsigned some = 0;
    for (unsigned k = 0; k < 40; k++) {
        libs_fresh();
        conf.code_flash_off = 0;
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(0, of_lib_file) && copy_all() == 3);
        ends_at(0);
        native("native /var/bin/use");
        clears(0);
        tick = 20000;
        polls(k);
        some += !is_loaded(0);
        turn(false);
        native("native /var/bin/use");
        tick = 0;
        load_all();
        CHECK(libs_right(0, of_lib_file) && libs_right(1, of_lib_file) && copies_in(CODEAREA_GOOD) == 3);
        const box_mem_t *m = &tasks[1]->at.mem;
        CHECK(!from_flash(1) && m->lib[0].start >= BASE && m->lib[1].start >= BASE);
        ends_at(0);
        CHECK(libs_right(1, of_lib_file));
        all_over();
        conf.code_flash_off = 0;
    }
    printf("off during a start with libraries: %u of 40 before it was loaded\n", some);
    CHECK(some > 4 && some < 40);
}
#endif

// `progmem empty` works while it is off.
TEST(emptied_while_off) {
    writer_fresh();
    codecopy_rest(true);
    copied();
    codecopy_rest(false);
    turn(false);
    now += 1000000;
    CHECK(!codecopy_empty());
    main_loop(3600);
    CHECK(!codearea_emptying(codecopy_area()) && !copies_in(CODEAREA_GOOD));
    for (unsigned i = 0; i < CODEAREA_BYTES; i++)
        if (flash[i] != 0xff) {
            CHECK(!"blank");
            break;
        }
    all_over();
}

// Off since the board started, or its settings can't be read: no start looks for anything in flash or takes memory for it, nothing is written.
TEST(off_from_the_start) {
    for (int how = 0; how < 2; how++) {
        writer_fresh();
        codecopy_forget();
        conf.code_flash_off = !how;
        unread = how ? "damaged" : NULL;
        CHECK(codecopy_off());
        codecopy_switched();
        unsigned was = erases;
        for (unsigned i = 0; i < 2; i++) {
            native("native /var/bin/x");
            load_all();
            main_loop(100);
            CHECK(!from_flash(0) && version_of(0) == 0 && !codecopy_area() && erases == was);
            ends_at(0);
        }
        CHECK(!parts_at(0));
        native("native /var/bin/x");
        load_all();
        unread = NULL;
        turn(true);                     // what runs is copied, without another start
        main_loop(3600);
        CHECK(copies_in(CODEAREA_GOOD) == 1);
        all_over();
    }
}

// --- how much it is used ---
static const codeuse_line_t *used(const char *name) {
    for (unsigned i = 0; codecopy_use() && i < CODEUSE_LINES; i++)
        if (codecopy_use()->line[i].starts && !strcmp(codecopy_use()->line[i].name, name))
            return &codecopy_use()->line[i];
    return NULL;
}

// Every way a start gets its code counts once, when it has all of it; one that is killed before doesn't. Also with the switch off.
TEST(starts_are_counted) {
    writer_fresh();
    native("native /var/bin/x");                    // from the file
    CHECK(!used("x"));
    native("native /var/bin/x");                    // beside it
    load_all();
    const codeuse_line_t *l = used("x");
    CHECK(l && l->starts == 2 && !l->flash && l->running == 2);
    main_loop(3600);                                // the writer is no start
    CHECK(copies_in(CODEAREA_GOOD) == 1 && l->starts == 2);
    now += 100000000;
    ends_at(0);
    CHECK(l->running == 1 && l->last_s == now / 1000000);
    ends_at(1);
    main_loop(100);
    for (unsigned i = 0; i < 2; i++) {              // compared, then joined
        native("native /var/bin/x");
        load_all();
        CHECK(from_flash(i) && l->starts == 3 + i && l->flash == 1 + i && l->running == 1 + i);
    }
    native("native /var/bin/x");
    native_stop_user(1000);                         // all three, the last before it was loaded
    for (unsigned i = 0; i < 3; i++)
        if (tasks[i])
            ends_at(i);
    CHECK(l->starts == 4 && l->flash == 2 && !l->running);
    turn(false);
    native("native /var/bin/x");
    load_all();
    CHECK(l->starts == 5 && l->flash == 2 && l->running == 1);
    all_over();
    writer_fresh();
    turn(false);                                    // since the boot: there is no list of copies
    native("native /var/bin/x");
    load_all();
    CHECK(!codecopy_area() && used("x") && used("x")->starts == 1);
    all_over();
    conf.code_flash_off = 0;
}

#ifdef SOS_SHARED_LIBS
// A library counts once for each program that starts with it, whether it was read or was there.
TEST(libraries_are_counted) {
    libs_fresh();
    native("native /var/bin/use");
    load_all();
    native("native /var/bin/use");
    load_all();
    unsigned n = 0;
    for (unsigned i = 0; codecopy_use() && i < CODEUSE_LINES; i++) {
        const codeuse_line_t *l = &codecopy_use()->line[i];
        CHECK(!l->starts || (l->starts == 2 && !l->flash && l->running == 2));
        n += l->starts != 0;
    }
    CHECK_EQ(n, 3);
    ends_at(0);
    ends_at(1);
    for (unsigned i = 0; codecopy_use() && i < CODEUSE_LINES; i++)
        CHECK(!codecopy_use()->line[i].running);
    all_over();
}
#endif

// The budget doesn't cover the copy: nothing is erased for it, nothing held, and it is written once the budget does.
TEST(it_waits_for_the_budget) {
    writer_fresh();
    codecopy_rest(true);
    native("native /var/bin/x");
    load_all();
    codecopy_area()->credit = 0;
    codecopy_rest(false);
    unsigned was = erases;
    const uint64_t from = now;
    main_loop(100);
    CHECK(erases == was && parts_users(parts_at(0)) == 1 && !codearea_writing(codecopy_area()));
    main_loop(3600);
    CHECK(now - from < 1000 * 1000000ull);
    CHECK(copies_in(CODEAREA_GOOD) == 1 && erases > was && now - from >= (erases - was) * 56250000ull);
    all_over();
}

// What gets none: a file that isn't root's alone, one that is no longer there. And none is written twice.
TEST(what_is_not_copied) {
    for (int k = 0; k < 4; k++) {
        writer_fresh();
        codecopy_rest(true);
        if (!k)
            CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/x", 0775), FS_OK);
        native("native /var/bin/x");
        load_all();
        if (k == 1 || k == 2)
            fs_remove(&FS_SYSTEM, "/var/bin/x");
        if (k == 1)
            put_version("/var/bin/x", 1, 0755);
        if (k == 3)                     // written in place, with as many bytes
            CHECK_EQ(fs_set_times(&FS_SYSTEM, "/var/bin/x", (fs_time_t){ .sec = 1000000000 }), FS_OK);
        unsigned was = erases;
        codecopy_rest(false);
        main_loop(100);
        CHECK(erases == was && !copies_in(CODEAREA_GOOD) && (!parts_at(0) || parts_users(parts_at(0)) == 1));
        all_over();
    }
}

// What was started while the writer rested gets its copy afterwards, without another start.
TEST(it_rested_at_the_start) {
    writer_fresh();
    codecopy_rest(true);
    native("native /var/bin/x");
    load_all();
    unsigned was = erases;
    main_loop(5);
    CHECK_EQ(erases, was);
    codecopy_rest(false);
    main_loop(100);
    CHECK_EQ(copies_in(CODEAREA_GOOD), 1);
    all_over();
}

// The code runs from a copy that turned out damaged: the flash is no source for another one. The next start loads the file, and that is.
TEST(no_copy_of_a_copy) {
    writer_fresh();
    native("native /var/bin/x");
    load_all();
    ends_at(0);
    main_loop(100);
    native("native /var/bin/x");
    load_all();
    CHECK(from_flash(0));
    codecopy_damaged((codearea_copy_t *)(uintptr_t)codearea_list(codecopy_area(), 0));
    codecopy_made();
    main_loop(5);
    CHECK(!codearea_writing(codecopy_area()) && !copies_in(CODEAREA_GOOD) && parts_users(parts_at(0)) == 1);
    all_over();
}

// Root empties the area while the code runs from a copy, is being compared with one, or is being written: no start gets that copy any
// more, not through the part in memory either, and it is gone when its programs are over. A start after that is copied anew.
TEST(root_empties_the_area) {
    for (unsigned how = 0; how < 40; how++) {
        writer_fresh();
        native("native /var/bin/x");
        load_all();
        ends_at(0);
        if (!how)
            main_loop(2);               // it is half written
        else
            main_loop(100);
        native("native /var/bin/x");
        if (how == 1)
            load_all();
        for (unsigned i = 1; i < how; i++) {
            now += 1000;
            native_poll();
        }
        trial = true;
        CHECK(codecopy_empty() && !codearea_emptying(codecopy_area()));
        trial = false;
        codecopy_rest(true);
        CHECK(codecopy_empty() && !codearea_emptying(codecopy_area()));
        codecopy_rest(false);
        CHECK(!codecopy_empty() && codearea_emptying(codecopy_area()));
        load_all();
        CHECK(is_loaded(0) && version_of(0) == 0);
        bool was = from_flash(0);
        CHECK(how != 1 || was);
        native("native /var/bin/x");
        load_all();
        CHECK(is_loaded(1) && !from_flash(1) && version_of(1) == 0);
        main_loop(200);
        CHECK(!codearea_emptying(codecopy_area()) && copies_in(CODEAREA_GOOD) == 1 && copies_in(CODEAREA_LEAVING) == was);
        CHECK(version_of(0) == 0 && version_of(1) == 0);
        native("native /var/bin/x");
        load_all();
        CHECK(from_flash(2) && version_of(2) == 0);
        ends_at(0);
        main_loop(200);
        CHECK(copies_in(CODEAREA_LEAVING) == 0 && copies_in(CODEAREA_GOOD) == 1 && version_of(2) == 0);
        all_over();
    }
}

// A copy that is to go loses its last program while the writer rests, for an update or a trial: it is erased after that.
TEST(erased_after_the_rest) {
    for (int how = 0; how < 4; how++) {
        writer_fresh();
        native("native /var/bin/x");
        load_all();
        ends_at(0);
        main_loop(100);
        native("native /var/bin/x");
        load_all();
        CHECK(from_flash(0));
        if (how & 1)
            codecopy_damaged((codearea_copy_t *)(uintptr_t)codearea_list(codecopy_area(), 0));
        else
            CHECK(!codecopy_empty());
        main_loop(200);
        CHECK(codearea_list(codecopy_area(), 0) != NULL);
        trial = how & 2;
        codecopy_rest(!trial);
        ends_at(0);
        unsigned was = erases;
        main_loop(100);
        CHECK(erases == was && codearea_list(codecopy_area(), 0));
        if (trial)
            trial = false;              // nobody says so
        else
            codecopy_rest(false);
        main_loop(100);
        CHECK(!codearea_list(codecopy_area(), 0));
        nothing_held();
    }
}

// The file is replaced while its code is copied: the writer stops, and the memory is free.
TEST(replaced_while_it_is_copied) {
    writer_fresh();
    native("native /var/bin/x");
    load_all();
    ends_at(0);
    CHECK(codearea_writing(codecopy_area()));
    fs_remove(&FS_SYSTEM, "/var/bin/x");
    put_version("/var/bin/x", 1, 0755);
    now += 1000000;
    native_poll();
    CHECK(!codearea_writing(codecopy_area()) && !parts_at(0));
    main_loop(100);
    CHECK_EQ(copies_in(CODEAREA_GOOD), 0);
    native("native /var/bin/x");
    load_all();
    CHECK_EQ(version_of(0), 1);
    main_loop(100);
    CHECK_EQ(copies_in(CODEAREA_GOOD), 1);
    all_over();
}

#ifdef SOS_SHARED_LIBS
// --- the card goes, or another one comes, while copies are written ---

// What is on the card, and what another one has in its place: as long, and with one byte of each file's code changed.
static struct { const char *path; const uint8_t *is[2]; size_t len; unsigned mode; } on_card[3];
static unsigned on_card_n;
static uint8_t other_card[3][LIB_MAX];
static void put_card(int version) {
    for (unsigned i = 0; i < on_card_n; i++) {
        CHECK_EQ(fs_mem_put(on_card[i].path, on_card[i].is[version], on_card[i].len), FS_OK);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, on_card[i].path, on_card[i].mode), FS_OK);
    }
}

// A program and its two libraries: three copies of a sector each.
static void three_files(void) {
    libs_fresh();
    memcpy(other_card, of_lib_file, sizeof other_card);
    for (int i = 0; i < 3; i++) {
        uint8_t *f = other_card[i];
        uint32_t at = 52, from, len;
        while (at < 52 + 32u * f[44] && !(f[at] == 1 && (f[at + 24] & 1)))      // what is loaded and can run
            at += 32;
        memcpy(&from, f + at + 4, 4);
        memcpy(&len, f + at + 16, 4);
        f[from + len - 1] ^= 1;
        if (i != L_USE)
            hash_again(f, lib_len[i]);
        on_card[i].path = lib_path(i);
        on_card[i].is[0] = of_lib_file[i];
        on_card[i].is[1] = f;
        on_card[i].len = lib_len[i];
        on_card[i].mode = i == L_USE ? 0755 : 0644;
    }
    on_card_n = 3;
}

// A program with 10 KB of constants behind its code: one copy of several sectors, so it can be cut off within.
static void a_large_file(void) {
    enum { CONSTANTS = 10 * 1024, AT = 0x800 };
    shared_fresh();
    const uint32_t from = (uint32_t)(file_len + 31) & ~31u, constants[8] = { 1, from, AT, AT, CONSTANTS, CONSTANTS, 4, 4 };
    CHECK(from + CONSTANTS <= sizeof versions[0]);
    for (unsigned v = 0; v < 2; v++) {
        put_version("/var/bin/x", v, 0755);
        memset(versions[v] + file_len, 0, from - file_len);
        memcpy(versions[v] + 52 + 32, constants, sizeof constants);             // in place of its data
        for (uint32_t i = 0; i < CONSTANTS; i++)
            versions[v][from + i] = (uint8_t)(i * 7 + i / 251 + 1);
        on_card[0].is[v] = versions[v];
    }
    on_card[0].path = "/var/bin/x";
    on_card[0].len = from + CONSTANTS;
    on_card[0].mode = 0755;
    on_card_n = 1;
    put_card(0);
}

// One pass of the main loop, when the last one asked for it. False: nothing more is asked for.
static bool one_pass(void) {
    due_at = UINT64_MAX;
    in_loop = true;
    native_poll();
    in_loop = false;
    now = due_at != UINT64_MAX && due_at > now ? due_at : now;
    return due_at != UINT64_MAX;
}

// The code of each part that was loaded, by its key: what a copy with that key has to have.
static struct { uint8_t key[PARTS_HASH], code[32768]; uint32_t len; } code_seen[6];
static unsigned codes_seen;
static void note_loaded(void) {
    part_t *p;
    for (unsigned i = 0; (p = parts_at(i)); i++) {
        bool known = false;
        for (unsigned k = 0; k < codes_seen; k++)
            known = known || !memcmp(code_seen[k].key, p->hash, PARTS_HASH);
        if (known || !p->ready)
            continue;
        CHECK(codes_seen < 6 && p->code <= sizeof code_seen[0].code);
        memcpy(code_seen[codes_seen].key, p->hash, PARTS_HASH);
        memcpy(code_seen[codes_seen].code, bytes(p->at), p->code);
        code_seen[codes_seen++].len = p->code;
    }
}
// How many copies are marked as whole. Each has all its bytes.
static unsigned whole_copies(void) {
    unsigned n = 0;
    const codearea_copy_t *c;
    for (unsigned i = 0; codecopy_area() && (c = codearea_list(codecopy_area(), i)); i++) {
        bool right = false;
        if (c->state != CODEAREA_GOOD)
            continue;
        for (unsigned k = 0; k < codes_seen; k++)
            right = right || (!memcmp(code_seen[k].key, c->hash, PARTS_HASH) && !memcmp(code_seen[k].code, code_of(c), code_seen[k].len));
        CHECK(right);
        n++;
    }
    return n;
}

static void mount_card(void) {
    fs_why_t why;
    const char *is, *no;
    CHECK_EQ(fs_mount(&why, &is, &no), FS_MOUNTED);
}

typedef enum { PULLED, FORMATTED, ANOTHER, SAME_NUMBERS, PUT_BACK, CARD_EVENTS } card_event_t;
static void card_event(card_event_t e) {
    static uint8_t work[FS_MEM_FORMAT_WORK];
    fs_why_t why;
    fs_id_t was[3] = { 0 };
    if (e == PULLED || e == FORMATTED) {
        fs_unmount();
        (void)one_pass();               // the loop goes on between the steps of `sd format`
        if (e == FORMATTED) {
            CHECK_EQ(fs_format(work, sizeof work, &why), FS_OK);
            (void)one_pass();
            mount_card();
        }
    } else if (e == ANOTHER) {
        fs_mem_card_change(false);
        CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
        put_card(1);
    } else {                            // the same card, as it was or changed in a PC: every file has its number, size and time
        fs_stat_t st;
        for (unsigned i = 0; i < on_card_n; i++) {
            CHECK_EQ(fs_stat(&FS_SYSTEM, on_card[i].path, &st), FS_OK);
            was[i] = st.id;
        }
        fs_mem_card_change(true);
        if (e == SAME_NUMBERS)
            put_card(1);
        for (unsigned i = 0; i < on_card_n; i++) {
            CHECK_EQ(fs_stat(&FS_SYSTEM, on_card[i].path, &st), FS_OK);
            CHECK(st.id.ino == was[i].ino && st.id.gen == was[i].gen && st.size == on_card[i].len);
        }
    }
}

// The writer copies from memory and reads nothing of the card. So a copy is right in all its bytes or isn't marked as whole, whenever
// the card goes; and what is started from the next card has that card's code, also if its files have the same numbers as the old ones.
static bool card_right(unsigned i, bool large, int version) {
    return large ? is_loaded(i) && version_of(i) == version : libs_right(i, version ? other_card : of_lib_file);
}
static void card_changes(bool large) {
    const char *const line = large ? "native /var/bin/x" : "native /var/bin/use";
    unsigned cut[CARD_EVENTS] = { 0 }, done[CARD_EVENTS] = { 0 }, within = 0;
    for (int e = 0; e < CARD_EVENTS; e++)
        for (int stays = 0; stays < 2; stays++)
            for (unsigned at = 0;; at++) {
                writer_fresh();
                if (large)
                    a_large_file();
                else
                    three_files();
                now = 5000000000;
                tick = 0;
                fs_backend_t counted = fs_mem_backend;
                counted.read = read_counted;
                fs_init(&counted);
                codes_seen = 0;
                native(line);
                load_all();
                CHECK(card_right(0, large, 0));
                note_loaded();
                CHECK_EQ(codes_seen, on_card_n);
                if (!stays)
                    ends_at(0);
                codecopy_rest(false);
                read_bytes = 0;
                bool more = true;
                for (unsigned i = 0; i < at && more; i++)
                    more = one_pass();
                const bool writes = codecopy_area() && codearea_writing(codecopy_area());
                const unsigned before = whole_copies();
                within += writes && codecopy_area()->sector > 0 && e <= ANOTHER;
                card_event((card_event_t)e);
                main_loop(200);
                const unsigned after = whole_copies();
                CHECK_EQ(read_bytes, 0);                            // not of the old card, and not of the new one
                CHECK(codecopy_area() == NULL || !codearea_writing(codecopy_area()));
                if (e == PULLED || e == FORMATTED || e == ANOTHER)  // for nobody: at most the one is finished that was nearly done
                    CHECK(after <= before + writes);
                cut[e] += writes && after == before;
                done[e] += after > before;
                CHECK(!stays || card_right(0, large, 0));        // who runs goes on with what it has

                // The next card, and starts from it. Each gives one file its copy, so the fourth can run from flash.
                if (e == PULLED)
                    mount_card();
                if (e == PULLED || e == FORMATTED) {
                    fs_mem_card_change(false);
                    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/", 0755), FS_OK);
                    put_card(1);
                }
                for (int k = 0; k < 4; k++) {
                    const unsigned i = (unsigned)stays;
                    native(line);
                    load_all();
                    CHECK(card_right(i, large, e != PUT_BACK));
                    if (k == 3)
                        CHECK(from_flash(i) || stays);      // a file as long as that of who runs is compared with that one alone
                    note_loaded();
                    ends_at(i);
                    main_loop(200);
                    (void)whole_copies();
                }
                all_over();
                if (!more)
                    break;
                CHECK(at < 200);
                if (at >= 200)
                    return;
            }
    CHECK(cut[PULLED] && cut[FORMATTED] && cut[ANOTHER] && done[SAME_NUMBERS] && done[PUT_BACK]);
    CHECK(!large || within > 10);       // with some sectors written and others not
}
TEST(the_card_changes_during_a_copy) { card_changes(false); }
TEST(the_card_changes_within_a_copy) { card_changes(true); }
#endif

// What was loaded right before that gets its copy afterwards, without another start.
TEST(loaded_before_it_is_emptied) {
    writer_fresh();
    codecopy_rest(true);
    native("native /var/bin/x");
    load_all();
    codecopy_rest(false);
    CHECK(!codecopy_empty());
    main_loop(200);
    CHECK_EQ(copies_in(CODEAREA_GOOD), 1);
    all_over();
}

// The file says that its code stays out of flash. Each file's mark is for its own code.
static void mark_private(uint8_t *f, size_t n) {
    for (uint32_t at = 52; at < 52 + 32u * f[44]; at += 32) {
        uint32_t from, bits = SOS_NOTE_PRIVATE;
        memcpy(&from, f + at + 4, 4);
        if (f[at] == 4 && !memcmp(f + from + 12, "SOS", 4))
            memcpy(f + from + 24, &bits, 4);
    }
    hash_again(f, n);
}
TEST(private_code) {
    writer_fresh();
    put_version("/var/bin/x", 0, 0755);
    mark_private(file, file_len);
    CHECK_EQ(fs_mem_put("/var/bin/x", file, file_len), FS_OK);
    CHECK_EQ(fs_set_mode(&FS_SYSTEM, "/var/bin/x", 0755), FS_OK);
    unsigned was = erases;
    native("native /var/bin/x");
    native("native /var/bin/x");
    load_all();
    CHECK(is_loaded(0) && is_loaded(1) && parts_users(parts_at(0)) == 2);       // it is shared in memory as any other
    main_loop(100);
    CHECK(erases == was && !copies_in(CODEAREA_GOOD) && parts_users(parts_at(0)) == 2);
    all_over();
#ifdef SOS_SHARED_LIBS
    for (int k = 0; k < 3; k++) {
        libs_fresh();
        now = 5000000000;
        tick = 0;
        codecopy_rest(false);
        mark_private(of_lib_file[k], lib_len[k]);
        put_lib(k, of_lib_file[k], lib_len[k]);
        native("native /var/bin/use");
        load_all();
        CHECK(libs_right(0, of_lib_file));
        main_loop(3600);
        CHECK_EQ(copies_in(CODEAREA_GOOD), 2);
        native("native /var/bin/use");
        load_all();
        const box_mem_t *m = &tasks[1]->at.mem;
        CHECK(libs_right(1, of_lib_file) && from_flash(1) == (k != L_USE));
        CHECK((m->lib[0].start < BASE) + (m->lib[1].start < BASE) == (k == L_USE ? 2 : 1));
        all_over();
    }
#endif
}

// The budget is used up, or no sector takes: the memory isn't held for that.
TEST(it_cannot_be_written) {
    for (int k = 0; k < 2; k++) {
        writer_fresh();
        native("native /var/bin/x");
        load_all();
        ends_at(0);
        if (k)
            no_program = true;
        else
            codecopy_area()->credit = 0;
        main_loop(15);
        CHECK(!parts_at(0) && !codearea_writing(codecopy_area()) && !copies_in(CODEAREA_GOOD));
        CHECK(codearea_off(codecopy_area()) == k);
        now += 3600 * 1000000ull;
        for (int again = 0; again < 2; again++) {
            unsigned was = erases;
            native("native /var/bin/x");
            load_all();
            ends_at(0);
            main_loop(100);
            CHECK(k ? erases == was && !parts_at(0) : copies_in(CODEAREA_GOOD) == 1);
        }
        nothing_held();
    }
}

#ifdef SOS_SHARED_LIBS
// One start, and all three get a copy, one after the other, while it runs.
TEST(copies_of_a_program_and_its_libraries) {
    libs_fresh();
    now = 5000000000;
    tick = 0;                           // it goes on in main_loop() only
    codecopy_rest(false);
    native("native /var/bin/use");
    load_all();
    main_loop(3600);
    CHECK_EQ(copies_in(CODEAREA_GOOD), 3);
    native("native /var/bin/use");
    load_all();
    const box_mem_t *m = &tasks[1]->at.mem;
    CHECK(from_flash(1) && m->lib[0].start < BASE && m->lib[1].start < BASE);
    CHECK(libs_right(0, of_lib_file) && libs_right(1, of_lib_file) && parts_at(5) && !parts_at(6));
    ends_at(0);
    CHECK(!parts_at(3) && libs_right(1, of_lib_file));
    all_over();
}
#endif

static void with_copies(void) {
    RUN(it_writes_a_copy);
    RUN(the_writer_gives_way);
    RUN(the_writer_rests);
    RUN(off_during_a_copy);
    RUN(off_with_a_copy);
    RUN(off_during_a_start);
    RUN(emptied_while_off);
#ifdef SOS_SHARED_LIBS
    RUN(off_with_libraries);
#endif
    RUN(off_from_the_start);
    RUN(starts_are_counted);
#ifdef SOS_SHARED_LIBS
    RUN(libraries_are_counted);
#endif
    RUN(it_waits_for_the_budget);
    RUN(what_is_not_copied);
    RUN(it_rested_at_the_start);
    RUN(no_copy_of_a_copy);
    RUN(private_code);
    RUN(root_empties_the_area);
    RUN(loaded_before_it_is_emptied);
    RUN(erased_after_the_rest);
    RUN(replaced_while_it_is_copied);
    RUN(it_cannot_be_written);
#ifdef SOS_SHARED_LIBS
    RUN(the_card_changes_during_a_copy);
    RUN(the_card_changes_within_a_copy);
    RUN(copies_of_a_program_and_its_libraries);
#endif
    RUN(it_runs_from_flash);
    RUN(a_damaged_copy);
    RUN(the_window_is_lost);
    RUN(who_waited_compares);
    RUN(data_behind_what_is_cleared);
    RUN(no_memory_beside_a_copy);
    RUN(a_copy_of_another_file);
    RUN(two_at_a_damaged_copy);
    RUN(a_comparison_that_ends_early);
    RUN(a_file_changed_between_two_readings);
    RUN(whose_file_it_is);
    RUN(a_copy_without_the_list);
    RUN(what_is_remembered);
#ifdef SOS_SHARED_LIBS
    RUN(libraries_from_flash);
    RUN(two_versions_of_a_library);
    RUN(a_library_is_no_program);
#endif
}
#else
static void with_copies(void) { }
#endif

// Anything at any time: starts, ends, kills, files replaced, a chip whose hash is taken, long waits. Whoever is loaded has one version
// of the file, whole, and keeps it.
TEST(in_any_order) {
    uint32_t seed = 1;
    unsigned shared = 0, loads = 0, copies = 0, from_flash = 0;
    shared_fresh();
    int had[CORE1_PLACES];
    unsigned version = 0;
    for (unsigned i = 0; i < 40000; i++) {
        seed = seed * 1103515245u + 12345u;
        unsigned x = seed >> 16, u = x % CORE1_PLACES, what = x / CORE1_PLACES % 16;
        tick = 0;
        now += 100000;
        if (what < 3) {
            if (free_place() < CORE1_PLACES) {
                native(what ? "native /var/bin/x" : "native /var/bin/y");
                CHECK(!failed || strstr(said, "for its code") || strstr(said, "such"));
                had[cur] = failed ? had[cur] : -1;
            }
        } else if (what == 3) {
            version = (version + 1) % 3;
            put_version("/var/bin/new", version, 0755);         // as an update does it: who reads the old one goes on with that
            CHECK_EQ(fs_rename(&FS_SYSTEM, "/var/bin/new", x & 4096 ? "/var/bin/x" : "/var/bin/y", true), FS_OK);
        } else if (what == 4) {
            chip_busy = x & 4096;
        } else if (what < 7 && tasks[u]) {
            cur = u;
            if (what == 5)
                kill_it(job_of_place.id);
            if (what == 5 || is_loaded(u) || place.stop) {
                core1_ends(what == 5 ? NATIVE_STOPPED : NATIVE_EXITED, 0);
                step(false);
                CHECK(!tasks[u]);
            }
        } else if (what == 7 && !(x & 2048)) {
            sram_free = x & 4096 ? SIZE_MAX : 0;
            room_is = x & 8192 ? 1500 + seed % 2500 : 0;
        } else if (what == 7) {
            copies += copy_all();
#if CODECOPY
            codecopy_rest(x & 1024);
#endif
        } else if (what < 10 && tasks[u]) {
            clears(u);
        } else {
            tick = 20000;
            native_poll();
        }
        for (unsigned k = 0; k < CORE1_PLACES; k++)
            if (is_loaded(k)) {
                int v = version_of(k);
                loads += had[k] < 0;
                from_flash += had[k] < 0 && tasks[k]->at.mem.code.start < BASE;
                CHECK(v >= 0 && (had[k] < 0 || v == had[k]));
                had[k] = v;
            }
        for (unsigned k = 0; parts_at(k); k++)
            shared += parts_users(parts_at(k)) > 1;
    }
    printf("shared starts: %u loaded, %u steps with a part in use twice\n", loads, shared);
    CHECK(loads > 500 && shared > 500);
    printf("%u copies made, %u starts from flash\n", copies, from_flash);
    CHECK(!CODECOPY || (copies && from_flash > 100));
    sram_free = SIZE_MAX;
    room_is = 0;
    all_over();
}

TEST_MAIN(
    map_arena();
#ifdef SOS_TEST_COMMANDS
    RUN(calls_are_timed);
    RUN(calls_of_the_job_are_timed);
#endif
    RUN(roots_connections);
    RUN(connections);
    RUN(a_secret);
    RUN(connections_of_a_stopped_one);
    RUN(connections_go_on);
    RUN(a_screen_and_a_pipe);
    RUN(ends_of_a_screen_and_a_pipe);
    RUN(keys_and_connections);
    RUN(a_run);
    RUN(memory_of_one_that_does_not_say);
    RUN(memory_a_program_asks_for);
    RUN(loads_in_shares);
    RUN(loads_block_by_block);
    RUN(an_elf_file);
    RUN(how_it_ends);
    RUN(who_may_start_it);
    RUN(refusals);
    RUN(a_read_that_fails);
    RUN(ctrl_c);
    RUN(stopped_from_elsewhere);
    RUN(user_del_and_a_second_start);
    RUN(user_and_home_go_by_the_rights); RUN(roots_program_has_roots_rights); RUN(a_program_whose_user_is_deleted);
    RUN(roots_changes_to_protected_paths_are_recorded); RUN(files);
    RUN(files_of_a_stopped_one);
    RUN(unfinished_files);
    RUN(a_directory_in_use);
    RUN(a_progress_line);
    RUN(messages);
    RUN(much_output);
    RUN(its_messages_kept_in_a_file_have_no_terminal);
    RUN(lines_from_a_person);
    RUN(a_question_waits_for_the_output);
    RUN(what_is_in_front_of_the_line);
    RUN(asks_in_the_background);
    RUN(asks_as_a_part_of_a_background_list); RUN(nobody_to_ask_in_the_background);
    RUN(stops_at_a_question);
    RUN(an_output_that_is_cut);
    RUN(from_a_pipe);
    RUN(aside_is_core_0s_own);
    RUN(time_and_directory);
    RUN(a_screen);
    RUN(a_line);
    RUN(a_line_that_cant_run);
    RUN(who_may_run_a_line);
    RUN(a_line_inside_a_line);
    RUN(the_mark_is_its_own_files);
    RUN(a_line_beside_a_pipe);
    RUN(a_line_that_isnt_one);
    RUN(a_line_goes_through); RUN(who_may_run_a_line_through); RUN(a_stopped_program_cleans_up);
    RUN(a_line_that_goes_through_ends_with_its_program); RUN(a_program_writes_to_the_log); RUN(the_line_ends_with_its_program);
    RUN(keys_while_a_line_runs);
    RUN(roots_lines_are_logged);
    RUN(a_second_line_doesnt_hold_the_first);
    RUN(a_line_freed_in_its_own_step);
    RUN(a_screen_over_a_progress_line);
    RUN(screen_refusals);
    RUN(last_words);
    RUN(last_words_and_the_line_before);
    RUN(a_forgotten_screen_and_the_next);
    RUN(screen_stops);
    RUN(ctrl_backslash_is_the_end_key);
    RUN(ctrl_c_is_a_key);
    RUN(a_paste_waits_for_the_program);
    RUN(a_slow_program_does_not_hold_ctrl_backslash_back);
    RUN(an_end_in_the_middle_of_a_paste);
    RUN(ctrl_c_and_a_slow_call);
    RUN(two_at_once);
    RUN(file_calls_follow_in_one_pass);
    RUN(other_calls_wait_for_their_pass);
    RUN(all_places_taken);
    RUN(kill_with_two);
    RUN(the_rows_of_two);
    RUN(refused_memory);
    RUN(the_memory_it_uses);
    RUN(the_name_of_a_long_path);
    RUN(ctrl_c_and_user_del_with_two);
    RUN(two_questions);
    RUN(two_screens);
    RUN(one_screen_ends);
    RUN(room_for_another);
    RUN(two_in_a_line);
    RUN(one_is_still_ending);
    RUN(refused_memory_beside_code);
    RUN(two_share_their_code);
    RUN(two_names_of_one_file);
    RUN(a_start_waits_for_another);
    RUN(waiting_has_an_end);
    RUN(the_loader_is_killed);
    RUN(the_file_is_replaced);
    RUN(what_is_not_shared);
    RUN(a_users_copy);
    RUN(a_file_that_changes);
    RUN(before_its_memory_is_clear);
    RUN(without_a_hash);
    RUN(no_place_for_it);
    RUN(how_large_a_code_can_be);
    RUN(no_memory_for_the_code);
    RUN(a_shared_start_that_fails);
    with_libraries();
    with_copies();
    RUN(in_any_order);
)
