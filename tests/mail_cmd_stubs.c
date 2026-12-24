// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See mail_cmd_stubs.h. Every function here stands in for the board's own, with the same
// declaration (the board's headers are included, so a changed signature fails the build).

#include "mail_cmd_stubs.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/time.h"

#include "core/heap.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/random.h"
#include "core/settings.h"
#include "edit/edit.h"
#include "edit/pager.h"
#include "files/bigjob.h"
#include "files/files.h"
#include "files/sdcard.h"
#include "fs/fs.h"
#include "fs/fs_mem.h"
#include "mail/account.h"
#include "mail/mail_cmd.h"
#include "mail/mailkey.h"
#include "mail/reader.h"
#include "time/timesync.h"
#include "tls/tls.h"
#include "tls/tls_errtext.h"
#include "shell_nth_stub.h"

stub_world_t W;
static bool card_in;                // the card in memory (fs_mem.h), mounted
static unsigned reads_this_step;
static size_t written_this_step;
static bool moved_this_step;        // bytes to or from a server
static bool said_this_step, waited_this_step, waited_last_step;
static bool handshake_this_step;    // after STARTTLS: the fake one ends without the wake of a real one
static uint64_t clock_us = 1000000;

// --- the clock --------------------------------------------------------------------------------

uint64_t time_us_64(void) {
    return clock_us;
}

void stub_clock_add_ms(uint64_t ms) {
    clock_us += ms * 1000;
}

bool timesync_clock_set(void) {
    return true;
}

// --- the shell --------------------------------------------------------------------------------

// The reader's capture, as shell_core.c has it (shell_capture_call() and shell_capture_feed()):
// one at a time, the work and what it hands over to stepped by the feed with the host's own job
// put aside, everything printed meanwhile going to a fixed block. What it mirrors: the handover
// (a job the step started becomes the captured one), the host's fn/arg/key/failed put aside and
// back, a failure being the capture's, a question or a raw job refused and told it was
// cancelled, and a full block: the write that doesn't fit is cut, the block is done, the job
// running is ended as head ends it and a job handed over to never runs (capture_append() and the
// two `p->done` branches of the feed). What it does not: the host's `wait`, the busy check's
// pipeline and chain tests, the block's allocation failing, and shell_job_failed() between feeds
// (the host's here, counted in W.failed). test_shell_line.c pins those in the real code.
static struct {
    bool active;                    // from the call to the end
    bool capturing;                 // inside the call or a feed: output goes to the block
    bool cut, done;                 // the block is full
    shell_job_fn prod;
    void *prod_arg;
    char *buf;
    size_t len, cap;
    bool failed;
} capt;

static void put(bool err, const char *s, size_t n) {
    if (capt.active && capt.capturing) {
        if (capt.cut)
            return;
        if (n > capt.cap - capt.len) {
            n = capt.cap - capt.len;
            capt.cut = capt.done = true;
        }
        memcpy(capt.buf + capt.len, s, n);
        capt.len += n;
        return;
    }
    if (W.out_len + n < sizeof(W.out)) {
        memcpy(W.out + W.out_len, s, n);
        W.out_len += n;
        W.out[W.out_len] = '\0';
    }
    if (err && W.err_len + n < sizeof(W.err)) {
        memcpy(W.err + W.err_len, s, n);
        W.err_len += n;
        W.err[W.err_len] = '\0';
    }
}

static void vput(bool err, const char *fmt, va_list ap) {
    char buf[4096];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n > 0)
        put(err, buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

// The shell's line identity (shell_core.c): the shell itself here, as one line per shell.
const void *shell_job_owner(shell_t *sh) {
    return sh;
}

void shell_bigjob_busy(shell_t *sh, const char *prefix, const char *other) {
    shell_eprintf(sh, "%sbusy: %s is running in another shell\n", prefix, other);
}

void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    vput(false, fmt, ap);
    va_end(ap);
}

void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    vput(true, fmt, ap);
    va_end(ap);
}

void shell_write(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    put(false, buf, len);
}

void shell_ewrite(shell_t *sh, const char *buf, size_t len) {
    (void)sh;
    put(true, buf, len);
}

int shell_write_space(shell_t *sh) {
    (void)sh;
    return W.write_space;
}

void shell_job_wait_room(shell_t *sh, uint64_t until_us) {
    (void)sh;
    (void)until_us;
    said_this_step = true;
}

bool shell_job_room(shell_t *sh, int need) {
    if (shell_write_space(sh) >= need)
        return true;
    shell_job_wait_room(sh, 0);
    return false;
}

bool shell_output_piped(const shell_t *sh) {
    (void)sh;
    return capt.active && capt.capturing;     // to_pipe (shell_core.c)
}

void shell_job_failed(shell_t *sh) {
    (void)sh;
    if (capt.active && capt.capturing)
        capt.failed = true;                  // the capture's, not the host's
    else
        W.failed++;
}

void shell_job_ready(shell_t *sh) {     // the main loop's sleep (#1079): counted
    (void)sh;
    W.hurries++;
    said_this_step = true;
}

void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until_us) {
    (void)sh;
    uint64_t now = shell_now_us(), us = until_us - now;
    if (classes != WAKE_NET || until_us <= now || us > SHELL_WAIT_MAX_US) {
        fprintf(stderr, "a mail job's wait: classes %#x, %lld us\n", (unsigned)classes, (long long)us);
        exit(1);
    }
    said_this_step = waited_this_step = true;
    W.net_waits++;
    if (!W.net_wait_min_us || us < W.net_wait_min_us)
        W.net_wait_min_us = us;
    if (us > W.net_wait_max_us)
        W.net_wait_max_us = us;
}

void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) {
    sh->job.fn = step;
    sh->job.arg = arg;
}

void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    put(false, prompt, strlen(prompt));
    sh->ask.fn = answer;
    sh->ask.arg = arg;
    sh->ask.secret = secret;
    W.asked++;
    W.secret_asked |= secret;
}

// The caller's job, put aside around the work and every step (shell_core.c's host_aside()).
typedef struct {
    shell_job_fn fn;
    void *arg;
    shell_key_fn key;
    bool failed;
} host_t;

static host_t host_aside(shell_t *sh) {
    host_t h = {sh->job.fn, sh->job.arg, sh->job.key, sh->job.failed};
    sh->job.fn = NULL;
    sh->job.arg = NULL;
    sh->job.key = NULL;
    sh->job.failed = false;
    return h;
}

static void host_back(shell_t *sh, host_t h) {
    sh->job.fn = h.fn;
    sh->job.arg = h.arg;
    sh->job.key = h.key;
    sh->job.failed = h.failed;
}

static void cap_end(shell_t *sh, shell_job_fn fn, void *arg) {
    for (int i = 0; fn && i < 4; i++) {
        fn(sh, arg, true);
        fn = sh->job.fn;
        arg = sh->job.arg;
        sh->job.fn = NULL;
        sh->job.arg = NULL;
        sh->job.key = NULL;
    }
}

// A question a captured job asked is told it was cancelled (its callback drops what it held), the
// words it says going to the block, which is then dropped (shell_core.c's capture_unask()).
static void cap_unask(shell_t *sh) {
    shell_answer_fn fn = sh->ask.fn;
    void *arg = sh->ask.arg;
    sh->ask.fn = NULL;
    sh->ask.arg = NULL;
    capt.capturing = true;
    fn(sh, NULL, arg);
    capt.capturing = false;
}

static void cap_drop(void) {
    free(capt.buf);
    memset(&capt, 0, sizeof(capt));
}

const char *shell_capture_call(shell_t *sh, shell_capture_fn fn, void *arg, size_t size) {
    if (!fn)
        return "nothing to run";
    if (capt.active)
        return "the shell's line is busy";
    capt.buf = malloc(size ? size : 1);
    capt.cap = size;
    capt.active = capt.capturing = true;
    host_t host = host_aside(sh);
    fn(sh, arg);
    shell_job_fn inner = sh->job.fn;
    void *inner_arg = sh->job.arg;
    bool raw = sh->job.key != NULL;
    host_back(sh, host);
    if (raw || sh->ask.fn) {
        host = host_aside(sh);
        cap_end(sh, inner, inner_arg);
        host_back(sh, host);
        if (sh->ask.fn)
            cap_unask(sh);
        cap_drop();
        return raw ? "it takes the whole screen" : "it asks a question";
    }
    capt.capturing = false;
    capt.prod = inner;
    capt.prod_arg = inner_arg;
    return NULL;
}

bool shell_captured_for_view(const shell_t *sh) {
    (void)sh;
    return capt.active;                      // from the call to the end, between feeds too
}

shell_capture_t shell_capture_feed(shell_t *sh, bool cancel, char **text, size_t *len,
                                   bool *failed, const char **why) {
    *text = NULL;
    *len = 0;
    *failed = false;
    *why = NULL;
    if (!capt.active)
        return SHELL_CAPTURE_GONE;
    shell_job_fn step = capt.prod;
    void *arg = capt.prod_arg;
    capt.capturing = true;
    host_t host = host_aside(sh);
    bool more = step && step(sh, arg, cancel);
    shell_job_fn next = sh->job.fn;
    void *next_arg = sh->job.arg;
    bool raw = next && sh->job.key;
    sh->job.fn = NULL;
    sh->job.arg = NULL;
    sh->job.key = NULL;
    if (next && cancel) {
        cap_end(sh, next, next_arg);
        next = NULL;
        raw = false;
    }
    if (next)
        more = false;
    if (more && capt.done && !sh->ask.fn && !cancel) {      // full: ended quietly
        cap_end(sh, step, arg);
        more = false;
    }
    if (next && !raw && !sh->ask.fn && capt.done) {         // full: the job handed over to never runs
        cap_end(sh, next, next_arg);
        next = NULL;
    }
    host_back(sh, host);
    if (cancel) {
        cap_drop();
        return SHELL_CAPTURE_GONE;
    }
    if (raw || sh->ask.fn) {
        host = host_aside(sh);
        if (more)
            cap_end(sh, step, arg);
        cap_end(sh, next, next_arg);
        host_back(sh, host);
        if (sh->ask.fn)
            cap_unask(sh);
        cap_drop();
        *why = raw ? "it takes the whole screen" : "it asks a question";
        return SHELL_CAPTURE_GONE;
    }
    if (next) {
        capt.prod = next;
        capt.prod_arg = next_arg;
        more = true;
    }
    capt.capturing = false;
    if (more)
        return SHELL_CAPTURE_MORE;
    *text = capt.buf;
    *len = capt.len;
    *failed = capt.failed;
    capt.buf = NULL;                         // the caller's from here
    cap_drop();
    return SHELL_CAPTURE_DONE;
}

void stub_answers(unsigned n, const char *const *answers) {
    W.nanswers = n < 10 ? n : 10;
    W.answered = 0;
    for (unsigned i = 0; i < W.nanswers; i++)
        W.answers[i] = answers[i];
}

bool stub_said(const char *text) {
    return strstr(W.out, text) != NULL;
}

// Between steps the stack is written over, as the board's main loop does with whatever it runs
// next: a job that left a pointer into its own frame for a later step then reads this (#481).
static void __attribute__((noinline)) scribble_the_stack(void) {
    volatile const char *junk[1024];
    for (size_t i = 0; i < sizeof(junk) / sizeof(junk[0]); i++)
        junk[i] = STUB_STACK_JUNK;
    (void)junk[0];
}

// The files holds (files_hold() below, #849): see mail_cmd_stubs.h.
int stub_holders, stub_bad_releases, stub_most_holders;
unsigned stub_hold_leaks;
static files_card_t stub_hold_card;

// Step the job; answer a question. True while there's something to do.
static bool step_once(unsigned *steps, unsigned cancel_at) {
    shell_t *sh = &W.sh;
    if (sh->ask.fn) {
        if (W.before_answer)
            W.before_answer();
        shell_answer_fn fn = sh->ask.fn;
        void *arg = sh->ask.arg;
        sh->ask.fn = NULL;
        sh->ask.arg = NULL;
        char line[SHELL_LINE_MAX + 1];
        const char *a = W.answered < W.nanswers ? W.answers[W.answered++] : NULL;
        if (a) {
            snprintf(line, sizeof(line), "%s", a);
            put(false, "\n", 1);
            fn(sh, line, arg);
        } else {
            fn(sh, NULL, arg);              // Ctrl-C, or no answer left in the script
        }
        scribble_the_stack();
        return true;
    }
    if (sh->job.fn) {
        reads_this_step = 0;
        written_this_step = 0;
        moved_this_step = said_this_step = waited_this_step = handshake_this_step = false;
        size_t out_was = W.out_len;
        bool cancel = cancel_at && *steps >= cancel_at;
        shell_job_fn job = sh->job.fn;
        void *arg = sh->job.arg;
        if (!job(sh, arg, cancel)) {
            if (sh->job.fn == job && sh->job.arg == arg) {
                sh->job.fn = NULL;
                sh->job.arg = NULL;
            }
        } else if (sh->job.fn == job && sh->job.arg == arg && !said_this_step &&
                   W.out_len == out_was) {      // (a job it handed over to starts at once)
            W.silent_steps++;
        }
        if (waited_last_step && moved_this_step && !cancel && !W.reads_per_step &&
            !W.smtp_write_blocked && !W.imap_write_per_step && !W.smtp_write_per_step)
            W.missed_steps++;
        waited_last_step = waited_this_step && !handshake_this_step;
        (*steps)++;
        if (stub_holders > stub_most_holders)
            stub_most_holders = stub_holders;
        if (W.swap_at_step && *steps == W.swap_at_step)
            W.gen++;                        // the card was pulled and put back
        if (W.short_at_step && *steps == W.short_at_step)
            W.heap_free = HEAP_RESERVE;
        stub_clock_add_ms(W.ms_per_step ? W.ms_per_step : 10);
        scribble_the_stack();
        return true;
    }
    return false;
}

static const shell_io_t console_io = {.name = "console", .console = true};
static const shell_io_t ssh_io = {.name = "ssh", .console = false};

// Run the mail command on a shell as the board's table does: its words copied, the handler called.
static bool begin(shell_t *sh, int argc, const char *const *argv) {
    char *args[16];
    char copy[16][256];
    int n = argc < 16 ? argc : 16;
    for (int i = 0; i < n; i++) {
        snprintf(copy[i], sizeof(copy[i]), "%s", argv[i]);
        args[i] = copy[i];
    }
    const shell_cmd_t *cmd = NULL;
    for (const shell_cmd_t *c = mail_commands; c->name; c++)
        if (!strcmp(c->name, "mail"))
            cmd = c;
    if (!cmd || !cmd->runv)
        return false;
    cmd->runv(sh, n, args);
    return true;
}

// Who the shell is: the console is root; over SSH it is root or an ordinary user (alice), by
// W.ssh_root, as a login's user is (docs/design/users.md §6).
static void set_user(shell_t *sh, uint16_t uid, const char *name) {    // shell_set_user()
    sh->uid = uid;
    snprintf(sh->user, sizeof(sh->user), "%s", name);
}

static void as_the_user(void) {
    W.sh.io = W.console ? &console_io : &ssh_io;
    // A scheduled entry's runner is its entry's user, who is any of these (permissions.md §8.1):
    // cron_runner only says no one is typing.
    if (W.console || W.ssh_root)
        set_user(&W.sh, SHELL_UID_ROOT, "root");
    else if (W.user == 1001)
        set_user(&W.sh, 1001, "bob");
    else if (W.user == 1002)                        // carol: no credential record (files_cred_own())
        set_user(&W.sh, 1002, "carol");
    else
        set_user(&W.sh, 1000, "alice");
}

void stub_begin(bool other, int argc, const char *const *argv) {
    if (other) {
        W.other.io = W.other_ssh ? &ssh_io : &console_io;
        set_user(&W.other, SHELL_UID_ROOT, "root");
        W.other.slot = W.other_ssh ? 2 : 0;
    } else {
        as_the_user();
    }
    begin(other ? &W.other : &W.sh, argc, argv);
}

static bool run(unsigned max_steps, unsigned cancel_at, int argc, const char *const *argv) {
    as_the_user();
    int n = argc;
    stub_most_holders = 0;
    if (!begin(&W.sh, argc, argv))
        return false;
    unsigned steps = 0;
    while (steps < max_steps && step_once(&steps, cancel_at))
        ;
    W.steps = steps;
    bool ended = !W.sh.job.fn && !W.sh.ask.fn;
    if (ended && stub_holders && sdcard_generation() == stub_hold_card) {
        printf("  %d hold(s) left after:", stub_holders);
        for (int i = 0; i < n; i++)
            printf(" %s", argv[i]);
        printf("\n");
        stub_hold_leaks++;
        stub_holders = 0;
    }
    return ended;
}

bool stub_mail(unsigned max_steps, int argc, const char *const *argv) {
    return run(max_steps, 0, argc, argv);
}

bool stub_continue(unsigned max_steps) {
    unsigned steps = 0;
    while (steps < max_steps && step_once(&steps, 0))
        ;
    W.steps += steps;
    bool ended = !W.sh.job.fn && !W.sh.ask.fn;
    if (ended && stub_holders && sdcard_generation() == stub_hold_card) {
        printf("  %d hold(s) left after a continued command\n", stub_holders);
        stub_hold_leaks++;
        stub_holders = 0;
    }
    return ended;
}

bool stub_mail_cancel(unsigned steps, int argc, const char *const *argv) {
    return run(100000, steps ? steps : 1, argc, argv);
}

static shell_capture_t cap_pass(bool cancel) {
    reads_this_step = 0;                    // what a step's network may take (step_once())
    written_this_step = 0;
    char *text;
    size_t len;
    bool failed;
    shell_capture_t r = shell_capture_feed(&W.sh, cancel, &text, &len, &failed, &W.cap_why);
    W.cap_feeds++;
    if (r == SHELL_CAPTURE_DONE) {
        W.cap_len = len < sizeof(W.cap_text) - 1 ? len : sizeof(W.cap_text) - 1;
        memcpy(W.cap_text, text, W.cap_len);
        W.cap_text[W.cap_len] = '\0';
        W.cap_failed = failed;
        free(text);
    }
    stub_clock_add_ms(W.ms_per_step ? W.ms_per_step : 10);
    scribble_the_stack();
    return r;
}

static shell_capture_t cap_loop(unsigned max_steps) {
    shell_capture_t r = SHELL_CAPTURE_MORE;
    for (unsigned i = 0; i < max_steps && r == SHELL_CAPTURE_MORE; i++)
        r = cap_pass(false);
    if (r != SHELL_CAPTURE_MORE && stub_holders && sdcard_generation() == stub_hold_card) {
        printf("  %d hold(s) left after a captured run\n", stub_holders);
        stub_hold_leaks++;
        stub_holders = 0;
    }
    return r;
}

shell_capture_t stub_capture(unsigned max_steps, shell_capture_fn fn, void *arg, size_t size) {
    W.sh.io = W.console ? &console_io : &ssh_io;
    W.cap_len = 0;
    W.cap_text[0] = '\0';
    W.cap_failed = false;
    W.cap_feeds = 0;
    stub_most_holders = 0;
    W.cap_why = shell_capture_call(&W.sh, fn, arg, size);
    if (W.cap_why)
        return SHELL_CAPTURE_GONE;
    return cap_loop(max_steps);
}

shell_capture_t stub_capture_more(unsigned max_steps) {
    return cap_loop(max_steps);
}

shell_capture_t stub_capture_cancel(void) {
    shell_capture_t r = cap_pass(true);
    if (stub_holders && sdcard_generation() == stub_hold_card) {
        printf("  %d hold(s) left after a captured run\n", stub_holders);
        stub_hold_leaks++;
        stub_holders = 0;
    }
    return r;
}

// --- the card ---------------------------------------------------------------------------------

void stub_reset(void) {
    stub_done();
    memset(&W.sh, 0, sizeof(W.sh));
    memset(&W.other, 0, sizeof(W.other));
    nth_clear();
    nth_bind(&W.sh);
    nth_bind(&W.other);
    cap_drop();
    W.out_len = W.err_len = 0;
    W.out[0] = W.err[0] = '\0';
    W.cap_len = 0;
    W.cap_text[0] = '\0';
    W.cap_failed = false;
    W.cap_why = NULL;
    W.cap_feeds = 0;
    W.nanswers = W.answered = W.asked = W.failed = 0;
    W.secret_asked = false;
    W.console = false;
    W.ssh_root = false;
    W.cron_runner = false;
    W.user = 0;
    as_the_user();                  // for the tests that call the mail entries with &W.sh themselves
    W.other_ssh = false;
    W.imap_opens = W.smtp_opens = 0;
    W.clear_caps = "250-smtp.example.com\r\n250 STARTTLS\r\n";
    W.clear_go = "220 go\r\n";
    W.clear_close = false;
    memset(W.clear_sent, 0, sizeof(W.clear_sent));
    W.clear_sent_len = 0;
    W.imap_fail_connect = W.smtp_fail_connect = false;
    W.reads_per_step = 0;
    W.write_space = 4096;
    W.hurries = 0;
    W.net_waits = W.silent_steps = W.missed_steps = 0;
    W.net_wait_min_us = W.net_wait_max_us = 0;
    waited_last_step = false;
    W.smtp_write_blocked = false;
    W.smtp_write_per_step = W.imap_write_per_step = 0;
    W.ms_per_step = 0;
    W.log_len = 0;
    W.log[0] = '\0';
    W.views = 0;
    W.viewed[0] = '\0';
    W.readers = 0;
    W.reader_account[0] = W.reader_folder[0] = '\0';
    W.before_answer = NULL;
    W.gen = 1;
    W.swap_at_step = 0;
    W.heap_free = 256 * 1024;
    W.short_at_step = 0;
    W.short_from_call = W.free_calls = 0;
    W.budget = 0;
    W.largest = 0;
    W.tls_session = 40 * 1024;
    W.tls_up = 0;
    W.opening_after_open = false;
    heap_reserve_opening(0);
    fake_imap_free(&W.imap);
    fake_imap_init(&W.imap);
    fake_smtp_init(&W.smtp);
    fs_mem_reset();
    fs_mem_set_capacity(32u << 20);
    fs_init(&fs_mem_backend);    // stage.c's calls go through the layer to this card
    card_in = true;
}

void stub_done(void) {
    if (W.silent_steps || W.missed_steps) {
        fprintf(stderr, "mail jobs: %u steps said nothing of what they wait for, %u waited for "
                        "what was there already\n", W.silent_steps, W.missed_steps);
        exit(1);
    }
    card_in = false;
}

bool sdcard_mount(shell_t *sh) {
    (void)sh;
    return card_in;
}

bool sdcard_mounted(void) {
    return card_in;
}

uint32_t sdcard_generation(void) {
    return card_in ? W.gen : 0;
}

files_card_t files_card(void) {
    return sdcard_generation();
}

bool files_card_changed(files_card_t card) {
    return card != sdcard_generation();
}

// As the layer's fs_card_last(): the card mounted last, kept while none is.
files_card_t files_card_last(void) {
    static files_card_t last;
    if (sdcard_generation())
        last = sdcard_generation();
    return last;
}

// The files holds (files/holds.h): counted as files.c does, per card (#849).

files_hold_t files_hold(void) {
    if (stub_hold_card != sdcard_generation()) {
        stub_hold_card = sdcard_generation();
        stub_holders = 0;
    }
    stub_holders++;
    return stub_hold_card;
}

void files_release(files_hold_t hold) {
    if (stub_hold_card != sdcard_generation()) {
        stub_hold_card = sdcard_generation();
        stub_holders = 0;
    }
    if (hold != stub_hold_card)
        return;
    if (stub_holders > 0)
        stub_holders--;
    else
        stub_bad_releases++;
}

// files.c's rule: a user's own record (root's is FS_ROOT, nobody's FS_USER), as the tests' users are
// alice (1000) and bob (1001).
static const fs_cred_t alice_cred = {.uid = 1000, .gid = 1000};
static const fs_cred_t bob_cred = {.uid = 1001, .gid = 1001};

const fs_cred_t *files_cred_own(uint16_t uid) {
    return uid == 0 ? &FS_ROOT : uid == 1000 ? &alice_cred : uid == 1001 ? &bob_cred : NULL;
}

const fs_cred_t *files_cred_of(uint16_t uid) {
    const fs_cred_t *c = files_cred_own(uid);
    return c ? c : &FS_USER;
}

const fs_cred_t *files_cred(const shell_t *sh) {
    return sh && sh->io ? files_cred_of(sh->uid) : &FS_USER;
}

const char *files_user_name(uint16_t uid) {
    return uid == 0 ? "root" : uid == 1000 ? "alice" : uid == 1001 ? "bob" : NULL;
}

int files_user_uid(const char *name) {
    return !strcmp(name, "root") ? 0 : !strcmp(name, "alice") ? 1000 : !strcmp(name, "bob") ? 1001 : -1;
}

#include "cron/cron.h"
bool cron_is_runner(const shell_t *sh) {
    return W.cron_runner && sh == &W.sh;
}

// As files.c's, made as FS_SYSTEM: the caller's write check doesn't apply here.
fs_err_t files_make_dirs(const fs_cred_t *who, const char *path, bool self) {
    (void)who;
    char p[256];
    snprintf(p, sizeof(p), "%s", path);
    size_t n = strlen(p);
    if (!self) {
        char *slash = strrchr(p, '/');
        if (!slash || slash == p)
            return FS_OK;
        *slash = '\0';
        n = strlen(p);
    }
    for (size_t i = 1; i <= n; i++) {
        if (p[i] == '/' || p[i] == '\0') {
            char c = p[i];
            p[i] = '\0';
            fs_err_t err = fs_mkdir(&FS_SYSTEM, p);
            p[i] = c;
            if (err != FS_OK && err != FS_EXIST)
                return err;
        }
    }
    return FS_OK;
}

void files_cat(shell_t *sh, const char *who, const char *arg) {
    (void)who;
    fs_file_t f;
    if (fs_open(&f, &FS_SYSTEM, arg, FS_O_READ) != FS_OK)
        return;
    char buf[512];
    size_t got;
    while (fs_read(&f, buf, sizeof(buf), &got) == FS_OK && got)
        shell_write(sh, buf, got);
    fs_close(&f);
}

const char *bigjob_try_begin(const char *name, const void *owner) {
    (void)name;
    (void)owner;
    W.bigjobs++;
    return NULL;
}

void bigjob_end(const void *owner) {
    (void)owner;
    if (W.bigjobs)
        W.bigjobs--;
}

// --- the pager and the editor -----------------------------------------------------------------

// The pager takes what the real one does for a text of 16 KB or more (edit/view.c, #1373), given
// back at once: its state and its host's, then its window, which keeps the reserve in SRAM.
#define PAGER_STATE (6 * 1024)

void edit_view_file_need(size_t *state, size_t *window) {
    *state = PAGER_STATE;
    *window = heap_bulk_sram(PAGER_WINDOW);
}

void edit_view_file(shell_t *sh, const char *path, const char *name) {
    W.short_from_call = 0;                  // that shortness is the command's, over by now
    void *state = heap_alloc(HEAP_EDIT, PAGER_STATE);
    void *window = heap_alloc_or_reclaim_in(HEAP_EDIT, HEAP_BULK, PAGER_WINDOW);
    if (window) {
        W.views++;
        snprintf(W.viewed, sizeof(W.viewed), "%s", path);
    } else {
        shell_eprintf(sh, "%s: not enough free memory for the pager (closing an SSH session "
                          "may help)\n", name);
        shell_job_failed(sh);
    }
    heap_release(HEAP_EDIT, window);
    heap_release(HEAP_EDIT, state);
}

// The mail reader (mail/reader.c, tested in test_mail_reader.c): what the `mail` command passed.
void mail_reader_run(shell_t *sh, const char *account, const char *folder) {
    (void)sh;
    W.readers++;
    snprintf(W.reader_account, sizeof(W.reader_account), "%s", account ? account : "");
    snprintf(W.reader_folder, sizeof(W.reader_folder), "%s", folder ? folder : "");
}

void edit_command(shell_t *sh, int argc, char **argv) {
    (void)sh;
    (void)argc;
    (void)argv;
}

// --- the rest of the board --------------------------------------------------------------------

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    size_t n = strlen(line);
    if (W.log_len + n + 1 < sizeof(W.log)) {
        memcpy(W.log + W.log_len, line, n);
        W.log_len += n;
        W.log[W.log_len++] = '\n';
        W.log[W.log_len] = '\0';
    }
}

size_t heap_free(void) {
    if (W.short_from_call && ++W.free_calls >= W.short_from_call)
        return HEAP_RESERVE;
    if (W.budget) {
        // SRAM's part only: a block in the PSRAM pool (test_mail_cmd_psram) takes nothing from
        // the board's heap, and without a pool every block is SRAM's.
        size_t used = (size_t)W.tls_up * W.tls_session;
        for (unsigned t = 0; t < HEAP_TAGS; t++)
            used += heap_tag_used_in((heap_tag_t)t, HEAP_POOL_SRAM);
        return used < W.budget ? W.budget - used : 0;
    }
    return W.heap_free;
}

size_t heap_largest_free(void) {
    size_t n = heap_free();
    return W.largest && W.largest < n ? W.largest : n;
}

bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    static uint32_t x = 12345;
    for (size_t i = 0; i < len; i++) {
        x = x * 1103515245u + 12345u;
        out[i] = (uint8_t)(x >> 16);
    }
    return true;
}

void keyprov_wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--)
        *v++ = 0;
}

const sos_config_t *settings(void) {
    static sos_config_t cfg;                // no time zone: UTC
    return &cfg;
}

// Account passwords: kept as they are, behind a marker (the sealing itself is tested in
// test_mailseal; here only that the commands carry it).
// Longer than SEALER_OVERHEAD, as a real sealed password is.
#define SEAL_MARK "stub-sealed-password-for-the-tests:"

const char *mailkey_unavailable(void) {
    return NULL;
}

// The seal binds the owner (permissions.md §9: the associated data's owner=): two bytes after the
// marker, which a different owner's open refuses.
const char *mailkey_seal(mail_account_t *a, const char *pw, size_t n) {
    if (n + sizeof(SEAL_MARK) + 2 > sizeof(a->sealed))
        return "too long";
    size_t m = sizeof(SEAL_MARK) - 1;
    memcpy(a->sealed, SEAL_MARK, m);
    a->sealed[m] = (uint8_t)(a->owner >> 8);
    a->sealed[m + 1] = (uint8_t)a->owner;
    memcpy(a->sealed + m + 2, pw, n);
    a->sealed_len = m + 2 + n;
    return NULL;
}

const char *mailkey_open(const mail_account_t *a, char *out, size_t cap) {
    size_t m = sizeof(SEAL_MARK) - 1;
    if (a->sealed_len < m + 2 || memcmp(a->sealed, SEAL_MARK, m) ||
        a->sealed[m] != (uint8_t)(a->owner >> 8) || a->sealed[m + 1] != (uint8_t)a->owner ||
        a->sealed_len - m - 2 >= cap)
        return "can't open the password";
    memcpy(out, a->sealed + m + 2, a->sealed_len - m - 2u);
    out[a->sealed_len - m - 2u] = '\0';
    return NULL;
}

// --- TLS: a connection is one to a fake server -----------------------------------------------

// A new SMTP connection: the server's state anew, the test's knobs kept.
static void smtp_connect(void) {
    static fake_smtp_t k;
    k = W.smtp;
    fake_smtp_init(&W.smtp);
    W.smtp.auth = k.auth;
    W.smtp.size = k.size;
    W.smtp.refuse_literal = k.refuse_literal;
    W.smtp.refuse_rcpt = k.refuse_rcpt;
    W.smtp.refuse_mail = k.refuse_mail;
    W.smtp.data_code = k.data_code;
    W.smtp.dot_code = k.dot_code;
    W.smtp.close_after_dot = k.close_after_dot;
    W.smtp.silent_after_dot = k.silent_after_dot;
    W.smtp.talk_in_data = k.talk_in_data;
    W.smtp.chunk = k.chunk;
    W.smtp.wchunk = k.wchunk;
    W.smtp.user = k.user;
    W.smtp.password = k.password;
}

struct tls_conn {
    mail_io_t io;
    bool fail;
    bool closed_by_server;
    const size_t *write_per_step;       // W's knob for this server
    tls_stats_t stats;
    bool clear;                         // TLS_CLEAR
    const char *say;                    // what the server says there, until it has been read
    unsigned quiet;                     // polls with nothing said
    char why[TLS_ERROR_MAX];
};

tls_conn_t *tls_open(const char *host, uint16_t port, const char *alpn, uint32_t timeout_ms,
                     tls_use_t use) {
    (void)host;
    (void)alpn;
    (void)timeout_ms;
    (void)use;
    tls_conn_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    W.tls_up++;
    if (W.opening_after_open)
        heap_reserve_opening(1);
    if (port == STUB_IMAP_PORT) {
        W.imap_opens++;
        fake_imap_connect(&W.imap);
        c->io = fake_imap_io(&W.imap);
        c->fail = W.imap_fail_connect;
        c->write_per_step = &W.imap_write_per_step;
    } else if (port == STUB_SMTP_PORT || port == STUB_STARTTLS_PORT || port == STUB_OTHER_PORT) {
        W.smtp_opens++;
        smtp_connect();
        c->io = fake_smtp_io(&W.smtp);
        c->fail = W.smtp_fail_connect;
        c->write_per_step = &W.smtp_write_per_step;
    } else {
        c->fail = true;
    }
    return c;
}

// The part in the clear (tls_opts_t.clear_first): real tls.c's rules, a scripted server.
tls_conn_t *tls_open_ex(const char *host, uint16_t port, const tls_opts_t *opts,
                        uint32_t timeout_ms, tls_use_t use) {
    tls_conn_t *c = tls_open(host, port, NULL, timeout_ms, use);
    if (c && opts && opts->clear_first) {
        c->clear = true;
        c->say = "220 smtp.example.com\r\n";
    }
    return c;
}

int tls_clear_read(tls_conn_t *c, void *buf, size_t len) {
    if (!c->clear || c->fail)
        return -1;
    size_t n = c->say ? strlen(c->say) : 0;
    if (!n && W.clear_close && W.clear_sent_len) {
        tls_clear_fail(c, "the server closed the connection before TLS began");
        return -1;
    }
    if (n > len)
        n = len;
    if (n) {
        memcpy(buf, c->say, n);
        c->say += n;
    }
    return (int)n;
}

int tls_clear_write(tls_conn_t *c, const void *buf, size_t len) {
    if (!c->clear || c->fail || W.clear_sent_len + len >= sizeof(W.clear_sent))
        return -1;
    memcpy(W.clear_sent + W.clear_sent_len, buf, len);
    W.clear_sent_len += len;
    if (len > 8 && !memcmp(buf, "STARTTLS", 8))
        c->say = W.clear_go;
    else
        c->say = W.clear_close ? NULL : W.clear_caps;
    return (int)len;
}

void tls_clear_fail(tls_conn_t *c, const char *why) {
    if (!c->clear || c->fail)
        return;
    c->fail = true;
    snprintf(c->why, sizeof(c->why), "%s", why);
}

bool tls_start_tls(tls_conn_t *c) {
    if (!c->clear || c->fail)
        return false;
    if (c->say && *c->say) {
        tls_clear_fail(c, "the server sent something in the clear after agreeing to TLS");
        return false;
    }
    c->clear = false;
    handshake_this_step = true;
    W.smtp.out_len = 0;                 // it greeted in the clear, and doesn't again
    return true;
}

tls_state_t tls_poll(tls_conn_t *c) {
    if (!c || c->fail)
        return TLS_FAILED;
    if (c->clear) {
        if (++c->quiet < 50)
            return TLS_CLEAR;
        tls_clear_fail(c, "asking for TLS (STARTTLS) timed out");
        return TLS_FAILED;
    }
    return c->closed_by_server ? TLS_CLOSED : TLS_READY;
}

int tls_read(tls_conn_t *c, void *buf, size_t len) {
    if (!c || c->fail || c->clear)
        return -1;
    if (W.reads_per_step && reads_this_step >= W.reads_per_step)
        return 0;                           // nothing more has arrived in this step
    reads_this_step++;
    int r = c->io.read(c->io.ctx, buf, len);
    moved_this_step |= r > 0;
    if (r < 0)
        c->closed_by_server = true;
    return r;
}

int tls_write(tls_conn_t *c, const void *buf, size_t len) {
    if (!c || c->fail || c->clear)
        return -1;
    if (W.smtp_write_blocked && c->write_per_step == &W.smtp_write_per_step)
        return 0;
    size_t most = c->write_per_step ? *c->write_per_step : 0;
    if (most) {                             // a server that takes the bytes slowly
        size_t room = most > written_this_step ? most - written_this_step : 0;
        if (room == 0)
            return 0;
        if (len > room)
            len = room;
    }
    int w = c->io.write(c->io.ctx, buf, len);
    if (w > 0)
        written_this_step += (size_t)w;
    moved_this_step |= w > 0;
    return w;
}

void tls_close(tls_conn_t *c) {
    if (c)
        W.tls_up--;
    free(c);
}

const char *tls_error(const tls_conn_t *c) {
    return c && c->why[0] ? c->why : c && c->fail ? "connection refused (test)" : "closed";
}

const tls_stats_t *tls_stats(const tls_conn_t *c) {
    return c ? &c->stats : NULL;
}
