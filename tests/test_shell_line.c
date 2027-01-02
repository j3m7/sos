// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/shell_core.c: shell line editing and output. Built twice: as on a
// Pico 2 W (no PSRAM pool) and, as test_shell_line_psram, over a pool (core/psheap.c over a
// buffer, docs/design/psram.md §7 phase 3), where `| more`'s and watch's captures, a chain's rings
// and the glob lists are HEAP_BULK's.

#include <stdint.h>
#include <stdlib.h>

#include "core/heap.h"
#include "core/settings.h"
#include "stub_hostname.h"
#include "core/heaptag.h"
#ifdef SOS_SHELL_PSRAM
#include "core/psheap.h"
#endif
#include "files/bigjob.h"
#include "files/partname.h"
#include "files/path.h"
#include "shell/byname.h"
#include "shell/clear_cmd.h"
#include "shell/complete.h"
#include "core/sudocheck.h"
#include "shell/sudo.h"
#include "shell/fileform.h"
#include "shell/login.h"
#include "core/log.h"
#include "shell/script.h"
#include "shell/shell.h"
#include "shell/tabfile.h"
#include "shell/words.h"
#include "bg_entry.h"
#include "test.h"
#include "core/loopwake.h"
#include "vt_model.h"
#include "script_fake_fs.h"
#include "stub_glob_fs.h"
#include "files/glob_fs.h"

// The main loop's check at a pass's end (core/loopwake.h): did a step ask for no sleep? The next
// pass's start clears it, as loop_pass_begin() does on the board.
static bool hurry_take(void) {
    bool hurried = loop_due_at() == 0;
    (void)loop_pass_begin();
    return hurried;
}

// --- fake channel ----------------------------------------------------------------------------

#define X10 "xxxxxxxxxx"
#define X100 X10 X10 X10 X10 X10 X10 X10 X10 X10 X10

typedef struct {
    const char *in;
    size_t in_len, in_pos;
    size_t chunk;               // bytes delivered per read() (0 = as many as asked for)
    char out[8192];
    size_t out_len;
    int logouts;
} fake_t;

static uint64_t slow_read_us, slow_read_at;  // the read from this offset on takes so long

static void take_read_time(size_t at);

static int fake_read(void *ctx, char *buf, int len) {
    fake_t *f = ctx;
    if (slow_read_us && f->in_pos == slow_read_at)
        take_read_time(f->in_pos);
    size_t n = f->in_len - f->in_pos;
    if (n > (size_t)len)
        n = (size_t)len;
    if (f->chunk && n > f->chunk)
        n = f->chunk;
    memcpy(buf, f->in + f->in_pos, n);
    f->in_pos += n;
    return (int)n;
}

static void fake_write(void *ctx, const char *buf, int len) {
    fake_t *f = ctx;
    CHECK(f->out_len + (size_t)len < sizeof(f->out));
    memcpy(f->out + f->out_len, buf, (size_t)len);
    f->out_len += (size_t)len;
    f->out[f->out_len] = '\0';
}

// As ssh_session_drop_to(): of the `ready` bytes the channel has ready.
static size_t fake_ready = SIZE_MAX;
static bool fake_drop_to(void *ctx, char c) {
    fake_t *f = ctx;
    size_t end = 0;
    for (size_t i = f->in_pos; i < f->in_len && i - f->in_pos < fake_ready; i++)
        if (f->in[i] == c)
            end = i + 1;
    if (end)
        f->in_pos = end;
    return end != 0;
}

static void fake_logout(void *ctx) {
    ((fake_t *)ctx)->logouts++;
}

// Line editing's terminal width (shell_io_t.columns): fake_cols, 0 = a terminal of unknown width.
static int fake_cols;
static int fake_columns(void *ctx) {
    (void)ctx;
    return fake_cols;
}
static int no_terminal(void *ctx) {         // an SSH session without a pty
    (void)ctx;
    return -1;
}

static const shell_io_t io_plain = {        // like the USB console, but with a logout
    .name = "plain", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = false,
    .columns = fake_columns,
};
static const shell_io_t io_crlf = {         // like an SSH session
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = true,
    .columns = fake_columns,
};
static const shell_io_t io_noterm = {       // an SSH session without a pty (ssh -T)
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = true,
    .columns = no_terminal,
};
#define SHELL_PROMPT "sos> "     // a shell without a user, as most here

static const shell_io_t io_console = {      // can't be logged out of
    .name = "console", .read = fake_read, .write = fake_write, .logout = NULL, .crlf = false,
};
static const shell_io_t io_user = {         // an SSH session without a pty, without "\r\n"
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = false,
    .columns = no_terminal,
};
static const shell_io_t io_admin = {        // the console: its lock (login_gate below), and
                                            // Tab offers admin commands too
    .name = "console", .read = fake_read, .write = fake_write, .logout = NULL, .crlf = false,
    .console = true,
};

// --- fake command module ---------------------------------------------------------------------

static bool here_step(shell_t *s, void *arg, bool cancel);
static char executed[16][SHELL_LINE_MAX + 1];

// The shell's clock (weak in shell_core.c): `time <line>` reads it (#1001).
static uint64_t fake_now_us;
static void take_read_time(size_t at) {
    (void)at;
    fake_now_us += slow_read_us;
    slow_read_us = 0;
}
static uint32_t line_takes_us, tab_takes_us;    // what a command and a Tab move it on by
uint64_t shell_now_us(void) {
    return fake_now_us;
}
// What each poll through type_n()/feed() moves that clock on by: 0 (start()) keeps it where a
// test puts it; 5000 is a pass of the main loop with its 5 ms sleep, for the console's width
// wait, a time since a hurried pass is short (#1079).
static uint64_t pass_us;
static int n_executed;

// "job": starts a job that prints "step N" for job_steps steps (without a final newline when
// job_partial), then finishes. Records cancels.
static int job_steps, job_calls, job_cancels;
// As whom each command, step and answer below acted (shell_uid()), in order: 'r' root, 'u' the login.
static char acted[256];
static void act(const shell_t *s) {
    size_t n = strlen(acted);
    CHECK(shell_is_root(s) == !strcmp(shell_user(s), "root"));
    if (n + 1 < sizeof(acted))
        acted[n] = shell_is_root(s) ? 'r' : 'u';
}
static uint32_t job_step_us;            // each call of its step takes this long (#1014)
static uint32_t job_sectors, job_bytes; // each call of its step moves these (#1015)
static uint32_t card_sectors;
bool meter_card_sectors(uint32_t *read, uint32_t *written) {
    *read = *written = card_sectors;
    return true;
}
static uint32_t job_core1_ms;           // its first step starts a task on core 1, busy this long
static bool job_partial;
static int job_drop_step;               // the step at which it drops what was typed ahead
static int job_arg_token;
static bool job_ask_secret;                 // no echo: a password
static int job_ask_step;                    // the step that asks a question (0: none)
static int job_silent;                      // steps from the first that print nothing
static int piped_seen = -1;                 // shell_output_piped() in the last "probe" or job step
static int job_space;                       // shell_write_space() its last step saw
static int msgroom[2];                      // `msgroom`: the room for output and for messages
static int call_seen = -1;                  // shell_captured_for_view() in the last job step
static int pending_seen = -1;               // shell_question_pending(fake_answer) in the last step
static char asked_with[2];              // what the questions below are asked with
#define fake_answer_arg ((void *)&asked_with[0])
#define deny_answer_arg ((void *)&asked_with[1])
static void fake_answer(shell_t *sh, char *answer, void *arg);

// #1079: a job with items ready (each step does one and asks for no sleep while more are left),
// and one that only waits (as ping or a network read does): it never asks.
static int hurry_left, wait_left;

static bool hurry_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel || hurry_left == 0)
        return false;
    if (--hurry_left == 0)
        return false;
    shell_job_ready(sh);
    return true;
}

static bool wait_step(shell_t *sh, void *arg, bool cancel) {
    (void)sh, (void)arg;
    return !cancel && --wait_left > 0;
}

static bool fake_job(shell_t *sh, void *arg, bool cancel) {
    act(sh);
    fake_now_us += job_step_us;
    card_sectors += job_sectors;
    meter_net_in(job_bytes);
    if (job_core1_ms && !job_calls) {
        meter_core1_start();
        for (uint32_t ms = 10; ms <= job_core1_ms; ms += 10)
            meter_core1_sample(10000);
        meter_core1_end();
    }
    CHECK(arg == &job_arg_token);
    piped_seen = shell_output_piped(sh);
    call_seen = shell_captured_for_view(sh);
    pending_seen = shell_question_pending(sh, fake_answer);
    job_calls++;
    if (cancel) {
        job_cancels++;
        return false;
    }
    job_space = shell_write_space(sh);
    if (job_calls > job_silent)
        shell_printf(sh, job_partial ? "step %d" : "step %d\n", job_calls);
    if (job_calls == job_drop_step)
        shell_ahead_drop(sh);
    if (job_calls == job_ask_step)
        shell_ask(sh, "Really? ", job_ask_secret, fake_answer, NULL);
    return job_calls < job_steps;
}

// "chunky <total> <chunk>": writes <total> letters, <chunk> at a time and only when the room
// offered takes a whole chunk, as a paced `cat` does: it waits for more room than may be left.
typedef struct {
    int left, chunk;
} chunky_t;

static bool chunky_step(shell_t *sh, void *arg, bool cancel) {
    chunky_t *c = arg;
    if (cancel) {
        free(c);
        return false;
    }
    int n = c->left < c->chunk ? c->left : c->chunk;
    if (shell_write_space(sh) >= n) {
        char buf[2048];
        for (int i = 0; i < n; i++)
            buf[i] = (char)('a' + i % 26);
        shell_write(sh, buf, (size_t)n);
        c->left -= n;
    }
    if (c->left > 0)
        return true;
    free(c);
    return false;
}

// "raw": starts a raw-mode job that records its keys and finishes after Ctrl-Q, on its next step.
static int raw_keys_got[64], n_raw_keys, raw_steps, raw_cancels;
static bool raw_quit;
static uint64_t raw_key_us;                 // what each key takes
static bool raw_drops;                      // it ends with shell_input_drop()
static int raw_then;                        // ... and its own job goes on for so many steps
static bool after_screen(shell_t *s, void *arg, bool cancel);
static int after_steps;
static int raw_holds;                       // steps that say the next pass gives no key

static void fake_raw_key(shell_t *sh, int key, void *arg) {
    fake_now_us += raw_key_us;
    (void)sh;
    CHECK(arg == &job_arg_token);
    if (n_raw_keys < 64)
        raw_keys_got[n_raw_keys] = key;
    n_raw_keys++;
    if (key == 'F')                     // this one took all a pass has
        shell_raw_pass_full(sh);
    if (key == 0x11)
        raw_quit = true;
}

static bool fake_raw_step(shell_t *sh, void *arg, bool cancel) {
    act(sh);
    CHECK(arg == &job_arg_token);
    raw_steps++;
    if (raw_holds > 0) {
        raw_holds--;
        shell_raw_pass_full(sh);
    }
    if (cancel) {
        raw_cancels++;
        return false;
    }
    if (raw_quit && raw_drops)
        shell_input_drop(sh, 0);
    if (raw_quit && raw_then) {
        after_steps = raw_then;
        shell_run_job(sh, after_screen, NULL);
        return true;
    }
    return !raw_quit;
}

// The pager: records what it was given (`| more`), as shell.c's would show it.
static char paged_name[64], paged_text[SHELL_PIPE_MAX + 128];
static size_t paged_len;
static int paged_calls;
static heap_pool_t paged_pool;              // where the capture was

void shell_page(shell_t *sh, const char *name, char *text, size_t len) {
    (void)sh;
    paged_calls++;
    paged_pool = heap_pool_of(text);
    snprintf(paged_name, sizeof(paged_name), "%s", name);
    paged_len = len < sizeof(paged_text) - 1 ? len : sizeof(paged_text) - 1;
    memcpy(paged_text, text, paged_len);
    paged_text[paged_len] = '\0';
    heap_release(HEAP_EDIT, text);
}

// The card behind `tee`: one file, in memory (the stub of files.c's pipe_file_*()).
static char tee_card[2 * SHELL_PIPE_MAX + 64];
static size_t tee_len;
static char tee_path[PIPE_FILE_PATH];       // the path opened
static const shell_t *tee_shell;            // the shell it was opened as
static char tee_checked[PIPE_FILE_PATH];    // the path last checked
static bool tee_append, tee_refuse, tee_open_now;
static size_t good_len;                     // what the second file, /good, got
static int good_dummy;
static const char *tee_no_open;             // pipe_file_open() fails with this
static int tee_full_at;                     // the write that would pass this size fails (0: never)
static int tee_dummy;

bool pipe_file_check(shell_t *s, const char *name, char *path, size_t size, uint32_t *card) {
    *card = 1;
    tee_checked[0] = '\0';
    if (tee_refuse || !path_resolve(s->cwd, name, path, size)) {
        shell_printf(s, "tee: %s: not allowed to change this path (needs root)\n", name);
        return false;
    }
    snprintf(tee_checked, sizeof(tee_checked), "%s", path);
    return true;
}

pipe_file_t *pipe_file_open(shell_t *s, const char *path, bool append, uint32_t card,
                            const char **why) {
    CHECK_EQ(card, 1);
    if (!strcmp(path, "/good")) {              // a second file, which never fails
        good_len = 0;
        return (pipe_file_t *)&good_dummy;
    }
    if (tee_no_open) {
        *why = tee_no_open;
        return NULL;
    }
    if (tee_open_now) {                         // the fake card holds one file
        *why = "in use";
        return NULL;
    }
    tee_shell = s;
    snprintf(tee_path, sizeof(tee_path), "%s", path);
    tee_append = append;
    tee_open_now = true;
    if (!append)
        tee_len = 0;
    return (pipe_file_t *)&tee_dummy;
}

const char *pipe_file_write(pipe_file_t *f, const char *buf, size_t len) {
    if (f == (pipe_file_t *)&good_dummy) {
        good_len += len;
        return NULL;
    }
    if (tee_full_at && tee_len + len > (size_t)tee_full_at)
        return "card full";
    memcpy(tee_card + tee_len, buf, len);
    tee_len += len;
    tee_card[tee_len] = '\0';
    return NULL;
}

static int tee_ticks;                       // pipe_file_tick() calls while the file is open

const char *pipe_file_tick(pipe_file_t *f) {
    if (f == (pipe_file_t *)&good_dummy)
        return NULL;
    CHECK(f == (pipe_file_t *)&tee_dummy && tee_open_now);
    tee_ticks++;
    return NULL;
}

static bool tee_close_fails;

// How the file fails: it can't be opened, a write fails part of the way, or its close does; TEE_OK: none.
typedef enum { TEE_NO_OPEN, TEE_FULL, TEE_NO_CLOSE, TEE_OK } tee_fail_t;
static void tee_fails(tee_fail_t how) {
    tee_len = 0;
    tee_no_open = how == TEE_NO_OPEN ? "in use" : NULL;
    tee_full_at = how == TEE_FULL ? 450 : 0;
    tee_close_fails = how == TEE_NO_CLOSE;
}
static const char *const tee_says[] = {"tee: /f: in use\n", "tee: /f: card full\n", "tee: /f: card error\n"};

const char *pipe_file_close(pipe_file_t *f) {
    if (f == (pipe_file_t *)&good_dummy)
        return NULL;
    tee_open_now = false;
    return tee_close_fails ? "card error" : NULL;
}

// The pager over a command that still runs (shell_page_growing): a raw-mode job that uses
// shell_pipe_feed() exactly as view.c does (the same calls, in the same order in a pass: keys,
// then the command's step or end, then the pager's own output), without the screen. It records
// what it was given, every size the text grew to, and a copy of what it would show. q quits,
// Ctrl-C stops the command while it runs (then quits, as the pager's key does). Each step writes
// "[frame]" to the terminal: the pager's own output, which must never land in the capture.
static struct {
    bool on, live, quit, stop, owned, stopped;
    char *text;                     // what it shows: the shell's block while live, then its own
    size_t len, first_len;
    int starts, frames, grows, keys, space;
    shell_fed_t last;
    bool refuse;                    // as if out of memory: shell_page_growing() fails
    char name[64], shown[SHELL_PIPE_MAX + 128];
} gp;

static void gp_key(shell_t *s, int key, void *arg) {
    (void)s;
    CHECK(arg == &gp);
    gp.keys++;
    if (gp.quit)
        return;
    if (key == 0x03 && gp.live)
        gp.stop = true;
    else if (key == 'q' || key == 0x03)
        gp.quit = true;
}

static bool gp_step(shell_t *s, void *arg, bool cancel) {
    CHECK(arg == &gp);
    char *t;
    size_t n;
    if (gp.live && (cancel || gp.quit)) {
        gp.last = shell_pipe_feed(s, cancel ? SHELL_FEED_CANCEL : SHELL_FEED_QUIT, &t, &n);
        CHECK(gp.last == SHELL_FED_GONE && t == NULL);
        gp.live = false;
    }
    if (!cancel && !gp.quit && gp.live) {
        gp.last = shell_pipe_feed(s, gp.stop ? SHELL_FEED_STOP : SHELL_FEED_STEP, &t, &n);
        if (gp.last == SHELL_FED_GONE) {
            gp.live = false;
            gp.quit = true;
        } else {
            CHECK(n >= gp.len);                 // the text only grows
            gp.grows += n > gp.len;
            gp.text = t;
            gp.len = n;
            memcpy(gp.shown, t, n < sizeof(gp.shown) - 1 ? n : sizeof(gp.shown) - 1);
            gp.shown[n < sizeof(gp.shown) - 1 ? n : sizeof(gp.shown) - 1] = '\0';
            if (gp.last == SHELL_FED_DONE) {
                gp.live = false;
                gp.owned = true;
                gp.stopped = gp.stop;
            }
        }
    }
    if (cancel || gp.quit) {
        if (gp.owned)
            heap_release(HEAP_EDIT, gp.text);
        gp.text = NULL;
        gp.on = false;
        if (!cancel)
            shell_write(s, "[leave]", 7);
        return false;
    }
    gp.space = shell_write_space(s);
    shell_write(s, "[frame]", 7);
    gp.frames++;
    return true;
}

bool shell_page_growing(shell_t *sh, const char *name, char *text, size_t len) {
    gp.starts++;
    if (gp.refuse) {
        shell_printf(sh, "%s: out of memory\n", name);
        return false;
    }
    snprintf(gp.name, sizeof(gp.name), "%s", name);
    gp.on = gp.live = true;
    gp.quit = gp.stop = gp.owned = gp.stopped = false;
    gp.text = (char *)text;
    gp.len = gp.first_len = len;
    memcpy(gp.shown, text, len);
    gp.shown[len] = '\0';
    shell_write(sh, "[enter]", 7);
    shell_run_raw(sh, gp_step, gp_key, &gp);
    return true;
}

static void gp_reset(void) {
    memset(&gp, 0, sizeof(gp));
}

static void answerjob_answer(shell_t *sh, char *answer, void *arg) {
    (void)answer, (void)arg;
    act(sh);
    job_calls = job_cancels = 0;
    shell_run_job(sh, fake_job, &job_arg_token);
}

static int fake_answer_cancels;             // fake_answer() heard NULL

static void deny_answer(shell_t *sh, char *answer, void *arg) {
    (void)answer, (void)arg;
    shell_job_failed(sh);
}
static void fake_answer(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    fake_answer_cancels += !answer;
    act(sh);
    shell_printf(sh, "answered <%s>\n", answer ? answer : "(cancelled)");
}

// What `hostile` prints: a title change (OSC ending in BEL), a raw C1 byte (CSI on 8-bit
// terminals), UTF-8 C1, RIGHT-TO-LEFT OVERRIDE, invalid bytes and a cut sequence; then text that
// passes: a tab, accented, CJK and an emoji.
#define HOSTILE "\x1b]0;x\x07|\x9b|\xc2\x9b|\xe2\x80\xae|\xff|\xe2\x82\n" \
                "\t\xc3\xa9\xe6\x97\xa5\xf0\x9f\x98\x80 \x1b[31mred\n"
#define HOSTILE_SHOWN ".]0;x.|.|.|.|.|.\n\t\xc3\xa9\xe6\x97\xa5\xf0\x9f\x98\x80 .[31mred\n"

// Commands for lines of several commands (docs/design/binary-pipes.md).
// "src <n>": a job that writes n bytes (a, b, c, ... z, a, ...) as fast as its output takes them,
// at most 700 a step; "srcfail": writes 500 bytes, then fails on its second step, saying so;
// "srcsay": writes "data1", a message, "data2"; "sync <n>": writes n bytes at once, not a job.
static size_t src_left, src_made;
static int src_steps, src_cancels;
static bool src_fail, src_say, src_whole;    // whole: "srcbad", which fails with its 500 bytes written
static bool src_skip;                         // "srcskip", which fails before its 900 bytes and writes them all

static char pattern_at(size_t i) {
    return (char)('a' + i % 26);
}

static bool fake_src(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        src_cancels++;
        shell_eprintf(s, "src: stopped\n");    // what a stopped producer says (if heard)
        return false;
    }
    src_steps++;
    if (src_say && src_steps == 1)
        shell_eprintf(s, "src: going\n");
    if (src_skip && src_steps == 1) {
        shell_eprintf(s, "srcskip: one left out\n");
        shell_job_failed_whole(s);
    }
    if (src_fail && src_steps == 2) {
        shell_eprintf(s, src_whole ? "srcbad: a bad result\n" : "srcfail: broke\n");
        if (src_whole)
            shell_job_failed_whole(s);
        else
            shell_job_failed(s);
        return false;
    }
    int space = shell_write_space(s);
    size_t n = src_left < 700 ? src_left : 700;
    if ((size_t)space < n)
        n = space > 0 ? (size_t)space : 0;
    char buf[700];
    for (size_t i = 0; i < n; i++)
        buf[i] = pattern_at(src_made + i);
    shell_write(s, buf, n);
    src_made += n;
    src_left -= n;
    return src_left > 0 || (src_fail && src_steps < 2);
}

// "rd": reads its pipe to the end, keeping what came, then prints how much; a failed input is
// said as a message. "rdq": stops after its first bytes. "rdno": refuses to start.
static char rd_got[40000];
static size_t rd_len;
static int rd_cancels;
static bool rd_quick, rd_echo;                // rdecho: a line out for each piece read
static int rd_reads = 4;                      // reads of up to 600 bytes a step (rd_slow: 1)

static bool rd_room;                        // "rdroom": asks for room first, as a printer does

static bool fake_rd(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        rd_cancels++;
        return false;
    }
    if (rd_room)
        (void)shell_write_space(s);
    for (int i = 0; i < rd_reads; i++) {
        char buf[600];
        int n = shell_read_in(s, buf, sizeof(buf));
        if (n == 0)
            return true;
        if (n == SHELL_IN_END) {
            shell_printf(s, "rd: %zu bytes\n", rd_len);
            return false;
        }
        if (n == SHELL_IN_FAILED) {
            shell_eprintf(s, "rd: input failed\n");
            shell_job_failed_whole(s);      // cut all the same: its input was
            return false;
        }
        CHECK(rd_len + (size_t)n <= sizeof(rd_got));
        memcpy(rd_got + rd_len, buf, (size_t)n);
        rd_len += (size_t)n;
        if (rd_echo)
            shell_printf(s, "got %d\n", n);
        if (rd_quick) {
            shell_printf(s, "rdq: enough\n");
            return false;
        }
    }
    return true;
}

static bool pattern_ok(const char *buf, size_t len) {
    for (size_t i = 0; i < len; i++)
        if (buf[i] != pattern_at(i))
            return false;
    return true;
}

// Waits for jobs (wake-on-event.md §3.4). "nap <ms>": a job that, each step, waits <ms> before
// its next (nap_left steps, then it ends). "napev": waits for WAKE_CORE1, or 1 s. "napr": waits,
// then says it has work ready after all. "rawnap": a raw-mode job that waits 10 s a step.
static int nap_steps, nap_cancels, nap_left;
static unsigned nap_ms;
static bool nap_event, nap_ready;

static bool fake_nap(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        nap_cancels++;
        return false;
    }
    nap_steps++;
    if (--nap_left <= 0)
        return false;
    if (nap_event)
        shell_job_wait_event(s, WAKE_CORE1, shell_now_us() + 1000000);
    else
        shell_job_wait_until(s, shell_now_us() + (uint64_t)nap_ms * 1000);
    if (nap_ready)
        shell_job_ready(s);
    return true;
}

static int rawnap_keys;
static void fake_rawnap_key(shell_t *s, int key, void *arg) {
    (void)s, (void)key, (void)arg;
    rawnap_keys++;
}

static void nap_reset(int steps) {
    nap_steps = nap_cancels = rawnap_keys = 0;
    nap_left = steps;
    nap_ms = 100;
    nap_event = nap_ready = false;
}

// "roomjob": prints a line once its output has room for room_need bytes (shell_job_room()).
static int room_steps, room_need = 64;
// "srclate": writes nothing, and says 100 messages once the screen of the command behind it is open.
static int late_at;
static bool late_parts;                 // ... in parts, without an end of line

// "rdscreen": a command that opens the whole screen in its second step, as a program does (edit/taskscreen.c). Keys: q closes it
// and the command ends; o closes it and the command opens another; Ctrl-\ ends the line.
static size_t scr_reads;                // bytes it takes in each step
static struct scr {
    bool started, open, again, closing, cancelled, killed, fails, ready;
    int opens, end;
    uint64_t due;
    size_t len;
    char got[20000 + 1];
} scr;

static bool srclate_step(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (!cancel && scr.open && late_at < 100)
        for (int i = 0; i < 10; i++)
            shell_eprintf(s, late_parts ? "part %d, a message with no end, " : "srclate: late %d\n", late_at++);
    return !cancel && late_at < 100;
}

static bool scr_step(shell_t *s, void *arg, bool cancel);

static void scr_key(shell_t *s, int key, void *arg) {
    (void)s, (void)arg;
    scr.closing = key == 'q' || key == 'o' || key == 0x1c;
    scr.again = key == 'o';
    scr.killed = key == 0x1c;
    scr.fails = key == 'k';
    scr.closing |= scr.fails;
}

static bool scr_job(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        scr.cancelled = true;
        return false;
    }
    if (scr.started) {
        scr.started = false;
        return true;
    }
    if (!scr.opens || scr.again) {
        scr.opens++;
        scr.again = scr.closing = false;
        shell_line_screen(s, true);
        shell_run_raw(s, scr_step, scr_key, NULL);
        shell_write(s, "[on]", 4);
        scr.open = true;
        return true;
    }
    if (scr.fails) {                    // k: as a program stopped by `kill`
        shell_eprintf(s, "scr: stopped\n");
        shell_job_failed(s);
        return false;
    }
    shell_printf(s, "scr: %u bytes\n", (unsigned)scr.len);
    return false;
}

static bool scr_step(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel || scr.closing) {
        CHECK(shell_line_has_screen(s));
        scr.open = false;
        if (!cancel)
            shell_write(s, "[off]", 5);
        return shell_line_goes_on(s, cancel || scr.killed);
    }
    size_t room = sizeof scr.got - scr.len, n = scr_reads < room ? scr_reads : room;
    int r = n ? shell_read_in(s, scr.got + scr.len, n) : 0;
    if (r > 0)
        scr.len += (size_t)r;
    else if (r < 0)
        scr.end = r;
    uint32_t wake_on = 0;
    scr.due = shell_line_feed(s, &wake_on);
    scr.ready = shell_input_ready(s);
    return true;
}

static bool fake_roomjob(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return false;
    room_steps++;
    if (!shell_job_room(s, room_need))
        return true;
    shell_write(s, "room\n", 5);
    return false;
}

static int nap_command(shell_t *s, const char *cmd) {
    if (!strcmp(cmd, "roomjob")) {
        room_steps = 0;
        shell_run_job(s, fake_roomjob, NULL);
        return 1;
    }
    if (!strncmp(cmd, "nap ", 4)) {
        nap_ms = (unsigned)atoi(cmd + 4);
        shell_run_job(s, fake_nap, NULL);
        return 1;
    }
    if (!strcmp(cmd, "napev") || !strcmp(cmd, "napr")) {
        nap_event = !strcmp(cmd, "napev");
        nap_ready = !strcmp(cmd, "napr");
        shell_run_job(s, fake_nap, NULL);
        return 1;
    }
    if (!strcmp(cmd, "rawnap")) {
        nap_ms = 10000;
        shell_run_raw(s, fake_nap, fake_rawnap_key, NULL);
        return 1;
    }
    return 0;
}

static int chain_command(shell_t *s, const char *cmd) {
    if (nap_command(s, cmd))
        return 1;
    if (!strncmp(cmd, "src ", 4) || !strcmp(cmd, "srcfail") || !strcmp(cmd, "srcbad") ||
        !strcmp(cmd, "srcskip") || !strncmp(cmd, "srcmsg ", 7)) {
        src_whole = !strcmp(cmd, "srcbad");
        src_fail = src_whole || !strcmp(cmd, "srcfail");
        src_say = !strncmp(cmd, "srcmsg ", 7);
        src_skip = !strcmp(cmd, "srcskip");
        src_left = src_skip ? 900 : src_fail ? 500 : (size_t)atoi(cmd + (src_say ? 7 : 4));
        src_made = 0;
        src_steps = src_cancels = 0;
        shell_run_job(s, fake_src, NULL);
        return 1;
    }
    if (!strcmp(cmd, "srclate")) {
        late_at = 0;
        shell_run_job(s, srclate_step, NULL);
        return true;
    }
    if (!strcmp(cmd, "srcsay")) {
        shell_write(s, "data1", 5);
        shell_eprintf(s, "srcsay: a message\n");
        shell_write(s, "data2", 5);
        return 1;
    }
    if (!strncmp(cmd, "sync ", 5)) {
        size_t n = (size_t)atoi(cmd + 5);
        for (size_t i = 0; i < n; i++) {
            char c = pattern_at(i);
            shell_write(s, &c, 1);
        }
        return 1;
    }
    if (!strcmp(cmd, "syncno")) {           // ... and one with nothing to write
        shell_job_failed_whole(s);
        return 1;
    }
    if (!strcmp(cmd, "syncbad")) {          // not a job: some output, and a bad result
        shell_write(s, "data\n", 5);
        shell_job_failed_whole(s);
        return 1;
    }
    if (!strcmp(cmd, "srcno")) {            // a producer that refuses at its start
        shell_eprintf(s, "srcno: refused\n");
        shell_job_failed(s);
        return 1;
    }
    if (!strcmp(cmd, "rd") || !strcmp(cmd, "rdq") || !strcmp(cmd, "rdecho") ||
        !strcmp(cmd, "rdslow") || !strcmp(cmd, "rdstuck") || !strcmp(cmd, "rdroom")) {
        if (!shell_input_piped(s)) {
            shell_printf(s, "usage: <command> | rd\n");
            return 1;
        }
        rd_reads = !strcmp(cmd, "rdslow") ? 1 : !strcmp(cmd, "rdstuck") ? 0 : 4;
        rd_quick = !strcmp(cmd, "rdq");
        rd_echo = !strcmp(cmd, "rdecho");
        rd_room = !strcmp(cmd, "rdroom");
        rd_len = 0;
        rd_cancels = 0;
        shell_run_job(s, fake_rd, NULL);
        return 1;
    }
    if (!strcmp(cmd, "rdno")) {
        shell_printf(s, "rdno: refused\n");
        return 1;
    }
    return 0;
}

// Background jobs (docs/design/jobs.md). "gen <n>": like src, but each run has its own state,
// so that several run at once; it writes as its output takes it and records the owner it saw.
// "msgjob": a job whose first step gets a message from outside (as a log line arrives, between
// shell_hide_input() and shell_show_input()), then prints "own" and ends.
typedef struct {
    size_t left, made;
} gen_t;
static int gen_cancels, gen_ends;
static const void *gen_owner;

static bool fake_gen(shell_t *s, void *arg, bool cancel) {
    gen_t *g = arg;
    gen_owner = shell_job_owner(s);
    if (cancel) {
        gen_cancels++;
        shell_eprintf(s, "gen: stopped: %s\n", shell_stop_reason(s));
        free(g);
        return false;
    }
    int space = shell_write_space(s);
    size_t n = g->left < 700 ? g->left : 700;
    if ((size_t)space < n)
        n = space > 0 ? (size_t)space : 0;
    char buf[700];
    for (size_t i = 0; i < n; i++)
        buf[i] = (char)('a' + (g->made + i) % 26);
    shell_write(s, buf, n);
    g->made += n;
    g->left -= n;
    if (g->left)
        return true;
    gen_ends++;
    free(g);
    return false;
}

// "askend": as `sd check fix` and `cert add`: its last step asks, returns false, and the answer's
// callback frees the job's state. Once it has returned false the job must never be stepped
// again (ASan sees the freed state otherwise).
typedef struct {
    int magic;
} askend_t;
static int askend_steps;

static void askend_answer(shell_t *s, char *answer, void *arg) {
    askend_t *x = arg;
    CHECK_EQ(x->magic, 42);
    act(s);
    shell_printf(s, "askend: %s\n", answer ? answer : "(cancelled)");
    free(x);
}

static bool askend_step(shell_t *s, void *arg, bool cancel) {
    askend_t *x = arg;
    CHECK_EQ(x->magic, 42);
    askend_steps++;
    if (cancel) {
        free(x);
        return false;
    }
    shell_ask(s, "Fix? ", false, askend_answer, x);
    return false;
}

// "askagain": a question whose callback asks again whatever the answer, as the Lua prompt does on
// Ctrl-C; counts its calls.
static int askagain_calls;

static void askagain_answer(shell_t *s, char *answer, void *arg) {
    (void)answer;
    act(s);
    askagain_calls++;
    shell_ask(s, "Again? ", false, askagain_answer, arg);
}

// "cat-files <filter> /endless ...": files.c's job as a later stage finds it (#986 review): the
// names in a heap block of the job's, the file marked, then each step a line's end and the start
// of the next ("x\nab"), so grep always holds a partial line. Cancelled, it frees the names with
// no end mark (as cat_step()), and the line's end() then flushes grep's held piece: a stage that
// kept a pointer to the name, not a copy, reads freed memory (ASan).
static int endless_cancels;
static bool endless_step(shell_t *s, void *arg, bool cancel) {
    char *name = arg;
    if (cancel) {
        endless_cancels++;
        memset(name, 'Z', strlen(name));    // freed: its bytes no longer the name's
        free(name);
        return false;
    }
    shell_write(s, "x\nab", 4);
    return true;
}

// "bigj <n>": a job holding the big-job slot for n steps, as tar or fetch do: the owner taken at
// its start (shell_job_owner() then) is the one it ends with.
// "bigjlate <w> <n>": the same, asking for the slot only after w steps.
typedef struct {
    int left;
    int wait;
    const void *big;
} bigj_t;

static bool bigj_step(shell_t *s, void *arg, bool cancel) {
    bigj_t *b = arg;
    if (!cancel && b->wait > 0 && --b->wait == 0) {
        const char *other = bigjob_try_begin("bigj", shell_job_owner(s));
        if (other) {
            shell_bigjob_busy(s, "", other);
            shell_job_failed(s);
            free(b);
            return false;
        }
        b->big = shell_job_owner(s);
        return true;
    }
    if (!cancel && (b->wait > 0 || --b->left > 0)) {
        shell_printf(s, "bigj %d\n", b->left);
        return true;
    }
    bigjob_end(b->big);
    free(b);
    return false;
}

static bool fake_msgjob(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return false;
    shell_hide_input(s);
    shell_printf(s, "MSG from outside\n");
    shell_show_input(s);
    act(s);
    shell_printf(s, "own\n");
    return false;
}

// --- scripts run by their name (docs/design/run-by-name.md) ---------------------------------------
// shell_byname() is the real search and first line (shell/byname.c) over a card that is this table
// of files; the fake shell_execute() below doesn't know the words "bn-*" or any with a '/', and
// takes the `native <file>` and `sh <file>` they become for the files of the table, recording them.

typedef struct {
    const char *path;
    const char *text;
    bool dir;
} bn_file_t;

static const bn_file_t bn_files[] = {
    {"/var/bin/bn-kit", "\177ELF\x01", false},
    {"/var/bin/bn-sh", "echo hi\n", false},
    {"/var/bin/bn-env", "#!/usr/bin/env lua\nprint(1)\n", false},
    {"/home/alice/tools/bn-opts", "#!/sys/bin/lua -p -m 512K -f\n", false},      // the one Lua script
    {"/var/bin/bn-badopt", "#!/sys/bin/lua -x\n", false},
    {"/var/bin/bn-mine", "echo the system's\n", false},
    {"/home/alice/bin/bn-mine", "\177ELF\x01", false},
    {"/home/alice/bin/bn-hid", "\177ELF\x01", false},
    {"/home/bob/bin/bn-bobs", "\177ELF\x01", false},
    {"/home/alice/bin/bn-dir", "", true},
    {"/var/bin/bn-dir", "\177ELF\x01", false},
    {"/home/alice/bin/ls", "\177ELF\x01", false},
    {"/var/bin/ls", "\177ELF\x01", false},
    {"/home/alice/bn-here", "\177ELF\x01", false},
    {"/home/alice/bn-cwd", "\177ELF\x01", false},
    {"/home/alice/tools/bn-x", "\177ELF\x01", false},
    {"/var/bin/pn-prog", "\177ELF\x01", false},
    {"/var/bin/less", "\177ELF\x01", false}, {"/var/bin/man", "\177ELF\x01", false},
    {"/var/bin/bn-flat", "\177ELF\x01", false},       // not marked to run (bn_may_exec())
    {"/var/tab/bn-kit", ": get key list del! web://+\nget: {/docs-t/*.txt} {/docs-u/*.txt}\nkey: -f {file}\n"
                        "list: {/mail/%uid/*} {/big/*}\n"
                        "both: {/docs-t/*.txt} {/docs-u/*.txt} {/docs-v/*.txt}\nurl: sp/+ {file}\n"
                        "many: {/docs-u/*} {/docs-u/*} {/docs-u/*} {/docs-u/*} {/mail/1000/*}\n", false},
    {NULL, NULL, false},
};

static bool bn_tabfiles;                // the files of /var/tab are there
static bool bn_card = true;             // false: no card, or one that isn't adopted
static int bn_looks;                    // times shell_byname() was asked
static int bn_touched;                  // questions the card was asked
static char bn_word[64];                // the word it was last asked about
static int bn_nwords;                   // and the words after it
static char bn_ran[8][512];             // the `native` and `sh` lines run, words joined by '|'
static int bn_ran_n;
static bool bn_named[8];                // was the command told that the line was made of a name?

static const bn_file_t *bn_at(const char *path) {
    for (const bn_file_t *f = bn_files; f->path; f++)
        if (!strcmp(f->path, path))
            return f;
    return NULL;
}

static bool bn_is_file(void *ctx, const char *path) {
    (void)ctx;
    bn_touched++;
    const bn_file_t *f = bn_at(path);
    return f && !f->dir;
}

static int bn_head(void *ctx, const char *path, char *buf, size_t cap, const char **why) {
    (void)ctx;
    const bn_file_t *f = bn_at(path);
    if (!f) {                           // the search reads only what is_file found
        *why = "no such file";
        return -1;
    }
    size_t n = strlen(f->text);
    if (n > cap)
        n = cap;
    memcpy(buf, f->text, n);
    return (int)n;
}

static bool bn_resolve(void *ctx, const char *word, char *path, size_t size) {
    return path_resolve(((const shell_t *)ctx)->cwd, word, path, size);
}

// The names Tab offers (byname_names(), the lister and the checks over the same table of files):
// off unless a test turns it on, so that the lists of the older tests stay lists of commands.
static bool bn_tab;
static bool bn_shut;                    // the programs' gate refuses the caller
static int bn_lists;                    // directories listed
static size_t bn_limit;                 // the `limit` Tab last asked with

static size_t bn_list(void *ctx, const char *dir, const char *prefix, size_t plen,
                      char (*names)[BYNAME_NAME_MAX + 1], size_t max, bool *more) {
    (void)ctx;
    bn_lists++;
    size_t dl = strlen(dir), n = 0;
    for (const bn_file_t *f = bn_files; f->path; f++) {
        const char *p = f->path;
        if (f->dir || strncmp(p, dir, dl) || p[dl] != '/' || strchr(p + dl + 1, '/') ||
            strncmp(p + dl + 1, prefix, plen) || !byname_name_ok(p + dl + 1))
            continue;
        if (n == max) {
            *more = true;
            break;
        }
        snprintf(names[n++], BYNAME_NAME_MAX + 1, "%s", p + dl + 1);
    }
    return n;
}

static bool bn_may_exec(void *ctx, const char *path, byname_kind_t kind) {
    (void)ctx, (void)kind;
    return bn_at(path) && !strstr(path, "-flat");
}

static const char *bn_gate(void *ctx, byname_kind_t kind, const char *path) {
    (void)path;
    (void)ctx;
    return kind == BYNAME_NATIVE && bn_shut ? "ls -l /sys/bin/native" : NULL;
}

static const byname_card_t bn_card_ops = {bn_is_file, bn_head, bn_resolve, bn_list, bn_may_exec,
                                          bn_gate};

static const char *bn_user(const shell_t *s) {
    return !shell_user_is_root(s->login_uid) && s->login_uid != SHELL_UID_NOBODY && s->login_user[0] ? s->login_user : NULL;
}

byname_kind_t shell_byname(shell_t *s, const char *word, int nwords, char *path, size_t psize,
                           script_opts_t *opts, char *msg, size_t msize) {
    bn_looks++;
    snprintf(bn_word, sizeof(bn_word), "%s", word);
    bn_nwords = nwords;
    if (!bn_card || (!strchr(word, '/') && !byname_name_ok(word)))
        return BYNAME_NOT;
    return byname_find(word, bn_user(s), nwords, &bn_card_ops, s, path, psize, opts, msg, msize);
}

size_t shell_byname_names(shell_t *s, const char *prefix, size_t limit, byname_name_fn fn, void *arg,
                          bool *more) {
    static byname_scratch_t scratch;
    if (more)
        *more = false;
    if (!bn_tab || !bn_card)
        return 0;
    bn_limit = limit;
    return byname_names(prefix, limit, bn_user(s), &bn_card_ops, s, &scratch, fn, arg, more);
}

bool shell_byname_app(shell_t *s, const char *word, bool root, shell_tab_fn use, void *arg) {
    char path[BYNAME_PATH_MAX], msg[BYNAME_MSG_MAX];
    if (!bn_tab || !bn_card || (!strchr(word, '/') && !byname_name_ok(word)))
        return false;
    if (!byname_is_app(byname_find(word, root ? NULL : bn_user(s), 1, &bn_card_ops, s, path, sizeof(path), NULL, msg, sizeof(msg))))
        return false;
    const bn_file_t *f = bn_tabfiles && !strchr(word, '/') && tabfile_path(path) ? bn_at(path) : NULL;
    use(f ? f->text : NULL, f ? strlen(f->text) : 0, root ? SHELL_UID_ROOT : shell_uid(s), arg);
    return true;
}

static void bn_reset(void) {
    bn_card = true;
    bn_tab = bn_shut = bn_tabfiles = false;
    bn_lists = 0;
    bn_looks = bn_touched = bn_ran_n = 0;
    bn_word[0] = '\0';
    memset(bn_ran, 0, sizeof(bn_ran));
}

// `through [-k] <line>`: a program whose line goes through (native/run_host.c), and with -k a second one after it, "say second". It says how it ended.
typedef struct {
    shell_through_t line;
    bool runs, second, last;
    char text[SHELL_LINE_MAX + 1], cwd[SHELL_PATH_MAX];
} through_t;

static bool through_over(shell_t *sh, through_t *t, shell_sub_result_t r) {
    static const char *const how[] = {[SHELL_SUB_FAILED] = "failed", [SHELL_SUB_ASKED] = "asks", [SHELL_SUB_SCREEN] = "screen"};
    CHECK(r != SHELL_SUB_WAITS);
    t->runs = r == SHELL_SUB_RUNS;
    if (t->runs)
        return true;
    if (r != SHELL_SUB_DONE) {
        shell_eprintf(sh, "through: %s\n", how[r]);
        shell_job_failed(sh);
    } else if (t->second && !t->last) {
        t->last = true;
        snprintf(t->text, sizeof(t->text), "say second");
        return true;
    }
    heap_release(HEAP_SHELL, t);
    return false;
}

static bool through_step(shell_t *sh, void *arg, bool cancel) {
    through_t *t = arg;
    const bool line = sh->program_line, screen = sh->program_screen, inside = sh->program_through;
    if (cancel) {
        if (t->runs)
            shell_through_step(sh, &t->line, true);
        CHECK(sh->program_line == line && sh->program_screen == screen && sh->program_through == inside);
        heap_release(HEAP_SHELL, t);
        return false;
    }
    shell_sub_result_t r;
    const char *why;
    if (t->runs) {
        r = shell_through_step(sh, &t->line, false);
        CHECK(sh->program_line == line && sh->program_screen == screen && sh->program_through == inside);
        return through_over(sh, t, r);
    }
    if (!shell_through_start(sh, &t->line, t->text, t->cwd, &r, &why)) {
        shell_eprintf(sh, "through: %s\n", why);
        r = SHELL_SUB_FAILED;
    }
    CHECK(sh->program_line == line && sh->program_screen == screen && sh->program_through == inside);
    return through_over(sh, t, r);
}

static void through_command(shell_t *sh, int argc, char **argv) {
    through_t *t = heap_zalloc(HEAP_SHELL, sizeof(*t));
    if (!t)
        return;
    int i = 1;
    if (i < argc && !strcmp(argv[i], "-k")) {
        t->second = true;
        i++;
    }
    size_t n = 0;
    for (; i < argc && n < sizeof(t->text); i++)
        n += (size_t)snprintf(t->text + n, sizeof(t->text) - n, "%s%s", n ? " " : "", argv[i]);
    snprintf(t->cwd, sizeof(t->cwd), "%s", sh->cwd);
    shell_run_job(sh, through_step, t);
}

static int fake_held = -1;             // heldq: shell_output_held() when it ran
static int fake_attaches;              // attach went on (shell_jobs_warn() let it)
// Behind the real gate, shell_dispatch().
static void gated_run(shell_t *sh, int argc, char **argv) {
    (void)argc;
    shell_printf(sh, "<%s>\n", argv[0]);
}
static const shell_word_t gated_words[] = {{"sync", NULL, SHELL_ROOT}, {0}};
static const shell_cmd_t t_gated[] = {{"gated", NULL, gated_run, NULL, SHELL_ROOT}, {"gatedc", NULL, gated_run, NULL, SHELL_CONSOLE},
                                      {"gatedw", NULL, gated_run, gated_words, 0}, {0}};
static const shell_cmd_t *const gated_tables[] = {t_gated, NULL};

// Output and a message, in turn: `both` at once, `bothjob` in three steps, `bothask` with a question between
// the first two and a job after it.
static int both_steps;

static void both_say(shell_t *sh, int i) {
    shell_printf(sh, "out %d\n", i);
    shell_eprintf(sh, "msg %d\n", i);
}

static bool both_step(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return false;
    both_say(sh, ++both_steps);
    return both_steps < 3;
}

static void both_answer(shell_t *sh, char *answer, void *arg) {
    if (!answer) {
        shell_eprintf(sh, "msg: no answer\n");
        return;
    }
    both_say(sh, ++both_steps);
    shell_run_job(sh, both_step, arg);
}

static bool both_command(shell_t *sh, const char *cmd) {
    for (int n = !strncmp(cmd, "sayerr ", 7) ? atoi(cmd + 7) : 0; n > 0; n -= 100)
        shell_eprintf(sh, "%99d\n", n);
    if (!strncmp(cmd, "sayerr ", 7))
        return true;
    both_steps = 0;
    if (!strcmp(cmd, "both") || !strcmp(cmd, "bothask"))
        both_say(sh, ++both_steps);
    else if (strcmp(cmd, "bothjob"))
        return false;
    if (!strcmp(cmd, "bothask"))
        shell_ask(sh, "Really? ", false, both_answer, NULL);
    if (!strcmp(cmd, "bothjob"))
        shell_run_job(sh, both_step, NULL);
    return true;
}

bool shell_execute(shell_t *sh, int argc, char **argv) {
    if (!strncmp(argv[0], "gated", 5))
        return shell_dispatch(sh, gated_tables, argc, argv);
    char cmd[SHELL_LINE_MAX + 2];
    fake_now_us += line_takes_us;
    if (!strncmp(argv[0], "bn-", 3) || !strncmp(argv[0], "pn-", 3) || strchr(argv[0], '/') || strchr(argv[0], ':') ||
        argv[0][0] == '-' || argv[0][0] == '.')
        return false;                       // a script by its name: no table knows it
    static const char *const programs[] = {"lua", "tar", "unzip", "less", "edit", "pkg", "http", "zcat"};
    for (unsigned i = 0; i < sizeof(programs) / sizeof(programs[0]); i++)
        if (!strcmp(argv[0], programs[i]))
            return false;
    if (strcmp(argv[0], "nosuch") && !shell_redirect_open(sh))     // as shell_dispatch()
        return true;
    bool app = !strcmp(argv[0], "native");
    if ((app || !strcmp(argv[0], "sh")) && argc > 1 && bn_at(argv[1])) {
        char *to = bn_ran[bn_ran_n < 8 ? bn_ran_n : 7];
        bn_named[bn_ran_n < 8 ? bn_ran_n : 7] = sh->by_name;
        to[0] = '\0';
        for (int i = 0; i < argc; i++)       // each word as it reached the command
            snprintf(to + strlen(to), 512 - strlen(to), i ? "|%s" : "%s", argv[i]);
        bn_ran_n++;
        if (app && shell_input_piped(sh)) {     // after a `|`: reads it, as a program does
            rd_reads = 4;
            rd_quick = rd_room = false;
            rd_echo = true;
            rd_len = 0;
            rd_cancels = 0;
            shell_run_job(sh, fake_rd, NULL);
            return true;
        }
        shell_printf(sh, "%s-out\n", argv[0]);
        return true;
    }
    if (!strcmp(argv[0], "jobs")) {         // the real commands (shell_core.c), before words_join()
        shell_jobs_command(sh, argc, argv);
        return true;
    }
    if (!strcmp(argv[0], "kill") && argc > 1 && argv[1][0] != '%') {    // shell/ps_cmd.c's
        shell_printf(sh, "<kill %s>\n", argv[1]);
        return true;
    }
    if (!strcmp(argv[0], "kill")) {
        shell_kill_command(sh, argc, argv);
        return true;
    }
    if (!strcmp(argv[0], "fg")) {
        shell_fg_command(sh, argc, argv);
        return true;
    }
    if (!strcmp(argv[0], "bg")) {
        shell_bg_command(sh, argc, argv);
        return true;
    }
    if (!strcmp(argv[0], "flat")) {         // its words as one text, as shell_dispatch() makes it
        shell_printf(sh, "<%s>\n", words_join(argc, argv));
        return true;
    }
    if (!strcmp(argv[0], "heldq")) {        // where its output goes: shell_output_held()
        fake_held = shell_output_held(sh) ? 1 : 0;
        return true;
    }
    if (!strcmp(argv[0], "slow300")) {      // a command that takes 300 ms to start
        fake_now_us += 300000;
        return true;
    }
    if (!strcmp(argv[0], "logout")) {       // as shell.c's
        shell_logout(sh);
        return true;
    }
    if (!strcmp(argv[0], "attach")) {       // as sshd_attach(): asks first with jobs
        if (!shell_jobs_warn(sh, "attach", ", or drop the connection"))
            fake_attaches++;
        return true;
    }
    if (!strcmp(argv[0], "through")) {
        through_command(sh, argc, argv);
        return true;
    }
    if (!strcmp(argv[0], "sh")) {           // the real command (src/shell/script.c), on ff_fs
        script_command(sh, argc, argv, &ff_fs);
        return true;
    }
    if ((!strcmp(argv[0], "chdir") || !strcmp(argv[0], "cd")) && argc == 2) {   // the working directory
        snprintf(sh->cwd, sizeof(sh->cwd), "%s", argv[1]);
        return true;
    }
    if (!strcmp(argv[0], "msgroom")) {
        msgroom[0] = shell_write_space(sh);
        msgroom[1] = shell_ewrite_space(sh);
        return true;
    }
    if (!strcmp(argv[0], "pwdx")) {
        shell_printf(sh, "cwd %s\n", sh->cwd);
        return true;
    }
    if (!strcmp(argv[0], "needadmin")) {    // checks the user's rights itself, as shell.c's
        if (shell_require_root(sh))           // configuration commands do (not flagged)
            shell_printf(sh, "changed\n");
        return true;
    }
    if (!strcmp(argv[0], "needconsole")) {  // and the console's, as setup and passwd do
        if (shell_require_console(sh))
            shell_printf(sh, "console's\n");
        return true;
    }
    if (!strcmp(argv[0], FILEFORM_CAT) && argc >= 4 && !strcmp(argv[2], "/endless")) {
        char *name = strdup(argv[2]);
        shell_file_mark(sh, name, true);
        shell_run_job(sh, endless_step, name);
        return true;
    }
    if (!strcmp(argv[0], FILEFORM_CAT) && argc >= 3 && !strcmp(argv[2], "/nocard")) {   // it ends before its job
        shell_eprintf(sh, "no card in the slot\n");
        shell_job_failed(sh);
        return true;
    }
    if (!strcmp(argv[0], FILEFORM_CAT) && argc >= 3) {  // files.c's: each file marked (#986)
        size_t len = 0;                     // logged without words_join(), which would clobber
        cmd[0] = '\0';                      // the names: a runv command's words stay as they are
        for (int i = 0; i < argc && len < sizeof(cmd) - 1; i++)    // cut to fit (#970: 40 names)
            len += (size_t)snprintf(cmd + len, sizeof(cmd) - len, i ? " %s" : "%s", argv[i]);
        if (n_executed < 16)
            strcpy(executed[n_executed], cmd);
        n_executed++;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "/gone")) {
                shell_eprintf(sh, "%s: %s: no such file\n", argv[1], argv[i]);
                shell_job_failed_whole(sh);         // as files.c: the others' output is all there
                continue;
            }
            shell_file_mark(sh, argv[i], argc > 3);
            shell_write(sh, "one\ntwo\nthree\nfour\n", 19);
            shell_file_mark(sh, NULL, argc > 3);
        }
        return true;
    }
    if (!strcmp(argv[0], "rejoin") || !strcmp(argv[0], "rejoing")) {  // watch's join (#970)
        char line[SHELL_LINE_MAX + 1];
        if (shell_args_line(sh, argc - 1, argv + 1, line, sizeof(line)))
            shell_printf(sh, "[%s]\n", line);
        else
            shell_printf(sh, "too long\n");
        return true;
    }
    if (!strcmp(argv[0], "sudo")) {         // the real command: refuses
        sudo_command(sh, argc, argv);
        return true;
    }
    size_t len = 0;                         // not in place: expanded words don't lie one after the other
    cmd[0] = '\0';
    for (int i = 0; i < argc && len < sizeof(cmd) - 1; i++)
        len += (size_t)snprintf(cmd + len, sizeof(cmd) - len, i ? " %s" : "%s", argv[i]);
    const char *args = cmd[strlen(argv[0])] && cmd[strlen(argv[0]) + 1] ? cmd + strlen(argv[0]) + 1 : NULL;    // as words_join()
    if (!args)
        cmd[strlen(argv[0])] = '\0';
    if (!strcmp(argv[0], "nosuch"))        // no such command: shell.c's returns false
        return false;
    if (n_executed < 16)
        strcpy(executed[n_executed], cmd);
    n_executed++;
    if (!strcmp(cmd, "quiet"))
        return true;
    if (!strcmp(argv[0], "who")) {          // as whom it acts
        act(sh);
        shell_printf(sh, "who: %s %u\n", shell_user(sh), shell_uid(sh));
        return true;
    }
    if (!strcmp(cmd, "answerjob")) {        // a question whose answer starts a job
        shell_ask(sh, "Start? ", false, answerjob_answer, NULL);
        return true;
    }
    if (!strcmp(argv[0], "clear")) {        // the real command (src/shell/clear_cmd.c)
        char text[SHELL_LINE_MAX + 1];      // its arguments as shell.c hands them: writable
        if (args)
            snprintf(text, sizeof(text), "%s", args);
        clear_command(sh, args ? text : NULL);
        return true;
    }
    if (chain_command(sh, cmd))
        return true;
    if (!strcmp(argv[0], "cat") && argc == 2) {     // a file of four lines (#715's file forms)
        shell_write(sh, "one\ntwo\nthree\nfour\n", 19);
        return true;
    }
    if (!strcmp(cmd, "hostile")) {          // a file's bytes, as cat writes them
        shell_write(sh, HOSTILE, sizeof(HOSTILE) - 1);
        return true;
    }
    if (!strcmp(cmd, "split")) {            // one character in two writes
        shell_write(sh, "\xc3", 1);
        shell_write(sh, "\x96\n", 2);
        return true;
    }
    if (!strcmp(cmd, "half")) {             // ends on half a character
        shell_write(sh, "a\xc3", 2);
        return true;
    }
    if (!strcmp(cmd, "ctl")) {              // a deliberate control sequence, then text
        shell_term_ctl(sh, "\r\x1b[K");
        shell_printf(sh, "x\n");
        return true;
    }
    if (!strcmp(cmd, "probe")) {            // records whether its output is piped
        piped_seen = shell_output_piped(sh);
        return true;
    }
    if (!strcmp(cmd, "toolong")) {          // a 300-byte format: cut, ending in a newline (#650)
        shell_eprintf(sh, X100 X100 X100);
        return true;
    }
    if (!strcmp(cmd, "toolong2")) {         // another long format: logged once, however often
        shell_eprintf(sh, "y" X100 X100 X100);
        return true;
    }
    if (!strcmp(cmd, "toolongp")) {         // over the limit through an argument, cut mid-character
        shell_printf(sh, "%.*s%s\n", 253, X100 X100 X100, "\xc3\xa9\xc3\xa9");
        return true;
    }
    if (!strcmp(cmd, "fits")) {             // 255 bytes exactly: unchanged
        shell_eprintf(sh, "%.*s\n", 254, X100 X100 X100);
        return true;
    }
    if (!strcmp(cmd, "bye")) {              // ends the session, as logout does on SSH
        shell_printf(sh, "bye\n");
        shell_end(sh);
        return true;
    }
    if (!strcmp(cmd, "big")) {              // more than the pager takes
        for (int i = 0; i < 400; i++)
            shell_printf(sh, "line %3d: %-90s|\n", i, i % 10 ? "the lazy dog" : "the quick brown fox");
        return true;
    }
    if (!strcmp(cmd, "ask")) {
        shell_printf(sh, "before the question\n");
        shell_ask(sh, "Really? ", false, fake_answer, fake_answer_arg);
        return true;
    }
    if (!strcmp(cmd, "askdeny")) {          // any answer, and none, fails its line
        shell_ask(sh, "Really? ", false, deny_answer, deny_answer_arg);
        return true;
    }
    if (!strcmp(cmd, "askhere")) {          // a job that prints its question itself
        shell_run_job(sh, here_step, NULL);
        return true;
    }
    if (!strcmp(cmd, "askodd")) {           // a prompt with U+E0100 (a variation selector the
        // filter hides, of no width by itself) and a sequence broken after its first byte
        shell_ask(sh, "a\xf3\xa0\x84\x80" "b\xe2? ", false, fake_answer, NULL);
        return true;
    }
    if (!strcmp(cmd, "asksecret")) {        // as passwd asks: no echo
        shell_ask(sh, "Password: ", true, fake_answer, NULL);
        return true;
    }
    if (!strcmp(cmd, "askfresh")) {         // as sudo asks: nothing typed before is an answer
        shell_input_fresh(sh);
        shell_ask(sh, "Password: ", true, fake_answer, NULL);
        return true;
    }
    if (!strcmp(cmd, "asksecretjob")) {     // a password question while a job runs
        shell_ask(sh, "Password: ", true, fake_answer, NULL);
        job_calls = job_cancels = 0;
        shell_run_job(sh, fake_job, &job_arg_token);
        return true;
    }
    if (!strcmp(cmd, "askjob")) {           // a job with a question pending (as chat's can be)
        shell_printf(sh, "hold on\n");
        shell_ask(sh, "Really? ", false, fake_answer, NULL);
        job_calls = job_cancels = 0;
        shell_run_job(sh, fake_job, &job_arg_token);
        return true;
    }
    if (!strcmp(cmd, "jobnow")) {           // a job that prints before its first step
        shell_printf(sh, "now\n");
        job_calls = job_cancels = 0;
        shell_run_job(sh, fake_job, &job_arg_token);
        return true;
    }
    if (!strcmp(cmd, "hurryjob")) {         // three items, ready one after another (#1079)
        hurry_left = 3;
        shell_run_job(sh, hurry_step, NULL);
        return true;
    }
    if (!strcmp(cmd, "waitjob")) {          // three steps that only wait (#1079)
        wait_left = 3;
        shell_run_job(sh, wait_step, NULL);
        return true;
    }
    if (!strcmp(cmd, "job") || !strcmp(argv[0], "jobg")) {  // jobg: job, its words expanded
        job_calls = job_cancels = 0;
        shell_run_job(sh, fake_job, &job_arg_token);
        return true;
    }
    if (!strncmp(cmd, "gen ", 4)) {
        gen_t *g = calloc(1, sizeof(*g));
        g->left = (size_t)atoi(cmd + 4);
        gen_owner = shell_job_owner(sh);
        shell_run_job(sh, fake_gen, g);
        return true;
    }
    if (!strcmp(cmd, "askagain")) {
        askagain_calls = 0;
        shell_ask(sh, "Again? ", false, askagain_answer, NULL);
        return true;
    }
    if (!strcmp(cmd, "askend")) {
        askend_t *x = calloc(1, sizeof(*x));
        x->magic = 42;
        askend_steps = 0;
        shell_run_job(sh, askend_step, x);
        return true;
    }
    if (!strncmp(cmd, "chunky ", 7)) {
        chunky_t *c = calloc(1, sizeof(*c));
        char *end;
        c->left = (int)strtol(cmd + 7, &end, 10);
        c->chunk = atoi(end);
        shell_run_job(sh, chunky_step, c);
        return true;
    }
    if (!strncmp(cmd, "bigjlate ", 9)) {
        bigj_t *b = calloc(1, sizeof(*b));
        char *end;
        b->wait = (int)strtol(cmd + 9, &end, 10);
        b->left = atoi(end);
        shell_run_job(sh, bigj_step, b);
        return true;
    }
    if (!strncmp(cmd, "bigj ", 5)) {
        const char *other = bigjob_try_begin("bigj", shell_job_owner(sh));
        if (other) {
            shell_bigjob_busy(sh, "", other);
            shell_job_failed(sh);
            return true;
        }
        bigj_t *b = calloc(1, sizeof(*b));
        b->left = atoi(cmd + 5);
        b->big = shell_job_owner(sh);
        shell_run_job(sh, bigj_step, b);
        return true;
    }
    if (!strcmp(cmd, "chat")) {             // stands for chat's room: a job with a prompt
        job_calls = job_cancels = 0;
        shell_run_job(sh, fake_job, &job_arg_token);
        return true;
    }
    if (!strcmp(cmd, "msgnow")) {           // the same, not a job: while the line starts
        fake_msgjob(sh, NULL, false);
        return true;
    }
    if (!strcmp(cmd, "msgjob")) {
        shell_run_job(sh, fake_msgjob, NULL);
        return true;
    }
    if (!strcmp(cmd, "fails")) {            // says why and fails, not a job
        shell_eprintf(sh, "fails: no\n");
        shell_job_failed(sh);
        return true;
    }
    if (both_command(sh, cmd))
        return true;
    if (!strcmp(cmd, "wrong")) {            // typed wrong: its usage
        shell_eprintf(sh, "usage: wrong\n");
        shell_job_misused(sh);
        return true;
    }
    if (!strcmp(cmd, "raw")) {
        n_raw_keys = raw_steps = raw_cancels = 0;
        raw_quit = false;
        shell_run_raw(sh, fake_raw_step, fake_raw_key, &job_arg_token);
        return true;
    }
    if (!strcmp(cmd, "rdscreen")) {
        scr = (struct scr){ .started = true };
        shell_run_job(sh, scr_job, NULL);
        return true;
    }
    shell_printf(sh, "<%s>\n", cmd);
    return true;
}

// Command tables for Tab: two, as shell.c has (its own and the file commands').
// Tab reads them only (the fake shell_execute() above dispatches by name), so no handlers.
#define W(name) {name, NULL, 0}
#define C(name) {name, NULL, NULL, NULL, 0}
static const shell_word_t t_levels[] = {W("err"), W("warning"), {0}};
static const shell_word_t t_time[] = {
    {"sync", (const shell_word_t[]){{"sntp", NULL, SHELL_ROOT}, {0}}, 0},
    {"server", (const shell_word_t[]){W("default"), {0}}, 0},
    {"secret", NULL, SHELL_HIDDEN},
    W("stats"),
    W("status"),
    {0}};
static const shell_word_t t_url[] = {{"https://", NULL, SHELL_NOSPACE}, {0}};
static const shell_word_t t_http[] = {{"get", t_url, 0}, {0}};
// Values from a function, as shell.c's key numbers: notes from outside, one with an escape
// sequence and a line break; a value with a space, offered escaped.
static void t_key_numbers(shell_t *s, shell_value_fn fn, void *arg) {
    (void)s;
    char buf[8];
    static const char *const notes[] = {"laptop", "evil\x1b[2J\nx", NULL};
    for (int i = 0; i < 3; i++) {
        snprintf(buf, sizeof(buf), "%d", i == 2 ? 12 : i + 1);
        fn(buf, notes[i], arg);         // the buffer is reused: Tab must copy
    }
    fn("a b", NULL, arg);
}
static const shell_values_t t_keys = SHELL_VALUES_INIT(t_key_numbers);
static const shell_word_t t_key[] = {{"del", SHELL_VALUES_OF(t_keys), 0}, {0}};
static const shell_word_t t_log[] = {{"console", t_levels, 0}, {"history", t_levels, 0}, {0}};
static const shell_cmd_t t_commands[] = {
    C("help"), C("hostname"), {"timectl", NULL, NULL, t_time, 0},
    {"setup", NULL, NULL, NULL, SHELL_CONSOLE}, {"?", NULL, NULL, NULL, SHELL_HIDDEN},
    {"web", NULL, NULL, t_http, 0},
    {"key", NULL, NULL, t_key, 0}, {0}};
static const shell_word_t t_lid[] = {{"-b", NULL, SHELL_PATH}, W("ps"), {0}};
static const shell_cmd_t t_files[] = {
    C("ls"),
    {"lid", NULL, NULL, t_lid, SHELL_PATH},      // takes a file, as a word of its own and after -b
    {"log", NULL, NULL, t_log, 0},
    {"cat", NULL, NULL, NULL, SHELL_PATH | SHELL_GLOB},
    {FILEFORM_CAT, NULL, NULL, NULL, SHELL_HIDDEN},
    // The commands whose words are expanded (globbing.md §3.1), hidden from Tab's tests.
    {"head", NULL, NULL, NULL, SHELL_PATH | SHELL_GLOB | SHELL_HIDDEN},
    {"grep", NULL, NULL, NULL, SHELL_PATH | SHELL_GLOB | SHELL_HIDDEN},
    {"wc", NULL, NULL, NULL, SHELL_PATH | SHELL_GLOB | SHELL_HIDDEN},
    {"cp", NULL, NULL, NULL, SHELL_PATH | SHELL_GLOB | SHELL_GLOB_DEST | SHELL_HIDDEN},
    {"mv", NULL, NULL, NULL, SHELL_PATH | SHELL_GLOB | SHELL_GLOB_DEST | SHELL_HIDDEN},
    {"rm", NULL, NULL, NULL, SHELL_PATH | SHELL_GLOB | SHELL_HIDDEN},
    {"cd", NULL, NULL, NULL, SHELL_PATH | SHELL_DIR},
    {"echo", NULL, NULL, NULL, 0},
    {"chat", NULL, NULL, NULL, SHELL_SCREEN | SHELL_HIDDEN},
    {"jobs", NULL, NULL, NULL, SHELL_SCREEN | SHELL_HIDDEN},
    {"fg", NULL, NULL, NULL, SHELL_SCREEN | SHELL_HIDDEN},
    {"bg", NULL, NULL, NULL, SHELL_SCREEN | SHELL_HIDDEN},
    {"kill", NULL, NULL, NULL, SHELL_HIDDEN}, {0}};
static const shell_cmd_t t_readers[] = {      // commands that read a pipe (SHELL_STDIN)
    {"rd", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"rdq", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"rdscreen", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"rdno", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"rdecho", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"rdslow", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"rdstuck", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"rdroom", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"srclate", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"native", NULL, NULL, NULL, SHELL_STDIN | SHELL_HIDDEN},
    {"src", NULL, NULL, NULL, SHELL_HIDDEN},    {"srcbad", NULL, NULL, NULL, SHELL_HIDDEN},
    {"srcskip", NULL, NULL, NULL, SHELL_HIDDEN},
    {"srcfail", NULL, NULL, NULL, SHELL_HIDDEN}, {"srcno", NULL, NULL, NULL, SHELL_HIDDEN}, {0}};
// The fake commands scripts run (shell_sub_check() looks them up): hidden from Tab.
#define H(name) {name, NULL, NULL, NULL, SHELL_HIDDEN}
static void flat_run(shell_t *s, char *args) { (void)s, (void)args; }     // shell_execute() runs it
static const shell_cmd_t t_script[] = {
    {"sudo", NULL, sudo_command, NULL, SHELL_PREFIX | SHELL_SCREEN | SHELL_HIDDEN},
    H("sh"), H("through"), H("say"), H("who"), H("fails"), H("wrong"), H("both"), H("bothjob"), H("bothask"), H("ask"), H("askdeny"), H("askhere"), H("asksecret"), H("job"), H("jobnow"), H("raw"),
    H("quiet"), H("chdir"), H("pwdx"), H("msgroom"), H("needadmin"), H("needconsole"), H("probe"), H("ctl"), H("src"),
    {"flat", flat_run, NULL, NULL, SHELL_HIDDEN},
    {"jobg", NULL, NULL, NULL, SHELL_HIDDEN | SHELL_GLOB},
    {"rejoin", NULL, NULL, NULL, SHELL_HIDDEN | SHELL_KEEPS}, {"rejoing", NULL, NULL, NULL, SHELL_HIDDEN | SHELL_GLOB},
    H("gen"), H("msgjob"), H("msgnow"), H("bigj"), H("heldq"), H("nap"), H("napev"), H("napr"),
    H("rawnap"),
    {"time", NULL, NULL, NULL, SHELL_PREFIX | SHELL_HIDDEN},
    {"admincmd", NULL, NULL, NULL, SHELL_ROOT | SHELL_HIDDEN},
    {"consolecmd", NULL, NULL, NULL, SHELL_CONSOLE | SHELL_HIDDEN}, {0}};
static const shell_cmd_t *const t_tables[] = {t_commands, t_files, t_readers, t_script, NULL};
static bool no_tables;          // as on a locked console

// The console's lock (login.c's, not linked here): refuses while no_tables, saying what it got.
bool login_gate(shell_t *s, const char *cmd) {
    if (!no_tables)
        return false;
    shell_printf(s, "locked: %s\n", cmd);
    return true;
}

const shell_cmd_t *const *shell_command_tables(const shell_t *s) {
    (void)s;
    return no_tables ? NULL : t_tables;
}

const shell_cmd_t *const *shell_all_tables(void) {     // as shell.c does: whatever the lock
    return t_tables;
}

// A card for Tab: directories by absolute path, a trailing '/' marking a subdirectory.
static const struct {
    const char *dir;
    const char *entries[8];
} t_card[] = {
    {"/", {"docs/", "data/", "readme.txt", "notes.md", "my file", "esc\x1b[2J", "u/", "big/"}},
    {"/docs", {"guide.txt", "gui/"}},
    {"/docs/gui", {0}},
    {"/data", {"x.csv"}},
    {"/u", {"\xc3\xa9" "1", "\xc3\xa8" "2", "Mj\xc3\xb6lnir.txt", "bad\xc2\x9b" "c", "\xff"}},
    {"/big", {"zz", "aa"}},     // listed as cut short
    {"/sp", {"my file.txt", "my notes/", "it's", "a|b>c"}},     // to be quoted on the line
    {"/case", {"README.TXT", "ReadMe.md", "x.Bin", "\xc3\x96l.txt", "Docs/"}},
    // Look like something they aren't: U+202E (right-to-left override), U+200B (zero-width
    // space), U+00A0 and U+3000 (spaces that don't separate words), U+FEFF; then a plain one.
    {"/home/alice", {"notes.txt", "docs/"}},
    {"/tilde", {"~odd"}},
    {"/docs-t", {"alpha.txt", "beta.txt", "dir.txt/", ".hid.txt", ".txt", "notes.md", "e\x1b[2J.txt"}},
    {"/docs-u", {"gamma.txt"}},
    {"/docs-v", {"alpha.txt"}},
    {"/mail/1000", {"work"}},
    {"/signs", {"a&b;c<d"}},
    {"/amp", {"&1", "&1x"}},
    {"/marks", {"photo (1).jpg", "st*r", "wh?t"}},
    {"/hash", {"#notes"}},
    {"/bs", {"a\\\"b", "c\\\\d", "e$?f", "g\\$?h", "i\\j", "k\\"}},
    {"/look", {"safe\xe2\x80\xaetxt.exe", "a\xe2\x80\x8b" "b", "a\xc2\xa0" "b",
               "a\xe3\x80\x80" "b", "\xef\xbb\xbf" "c", "ab"}},
};
static bool no_card;
static int n_listed;
static char listed[SHELL_LINE_MAX + 1];     // the directory Tab last asked for, as typed

complete_dir_t shell_list_dir(shell_t *s, const char *dir, complete_entry_fn fn, void *arg) {
    char path[SHELL_PATH_MAX];
    snprintf(listed, sizeof(listed), "%s", dir);
    fake_now_us += tab_takes_us;
    n_listed++;
    if (no_card || !path_resolve(s->cwd, dir, path, sizeof(path)))
        return COMPLETE_DIR_NONE;
    for (size_t i = 0; i < sizeof(t_card) / sizeof(t_card[0]); i++) {
        if (strcmp(t_card[i].dir, path))
            continue;
        for (int j = 0; j < 8 && t_card[i].entries[j]; j++) {
            char name[64];
            snprintf(name, sizeof(name), "%s", t_card[i].entries[j]);
            size_t n = strlen(name);
            bool is_dir = n && name[n - 1] == '/';
            if (is_dir)
                name[n - 1] = '\0';
            fn(name, is_dir, arg);
        }
        return strcmp(path, "/big") ? COMPLETE_DIR_ALL : COMPLETE_DIR_PART;
    }
    return COMPLETE_DIR_NONE;
}

// The home a ~ means (files.c's): /home/<name>, /root; none for bob. home_mounts counts the calls
// that would mount a card, home_card false is a card that isn't mounted.
static int home_mounts;
static bool home_card = true;
const char *shell_home(shell_t *s, uint16_t uid, const char *user, bool mount, char *out, size_t cap) {
    (void)s;
    home_mounts += mount;
    if (!home_card && !mount)
        return "~: the card isn't mounted";
    if (!strcmp(user, "bob") || uid == SHELL_UID_NOBODY)
        return "~: you have no home directory";
    snprintf(out, cap, "%s%s", uid ? "/home/" : "/root", uid ? user : "");
    return NULL;
}

// --- helpers ---------------------------------------------------------------------------------

static fake_t fake;
static shell_t sh;

// Fresh shell on the given channel; output from shell_init() is discarded.
static void start(const shell_io_t *io) {
    memset(&fake, 0, sizeof(fake));
    fake_cols = 0;
    pass_us = 0;
    n_executed = 0;
    job_step_us = job_core1_ms = job_sectors = job_bytes = 0;
    bn_reset();
    fake_now_us = 0;
    no_tables = false;
    no_card = false;
    tee_len = 0;
    tee_card[0] = '\0';
    tee_refuse = tee_open_now = false;
    tee_full_at = 0;
    gp_reset();
    job_silent = 0;
    raw_key_us = 0;
    raw_holds = 0;
    slow_read_us = 0;
    stub_glob_fs_set(NULL);
    shell_init(&sh, io, &fake);
    fake.out_len = 0;
    fake.out[0] = '\0';
}

// Deliver input (may contain NULs, hence the explicit length) and poll once.
static void type_n(const char *s, size_t n) {
    fake.in = s;
    fake.in_len = n;
    fake.in_pos = 0;
    shell_poll(&sh);
    fake_now_us += pass_us;
    CHECK_EQ(fake.in_pos, n);   // shell_poll() drains everything available
}
#define type(s) type_n((s), sizeof(s) - 1)

// Deliver input and poll once, without requiring it all to be read.
static void feed(const char *s) {
    fake.in = s;
    fake.in_len = strlen(s);
    fake.in_pos = 0;
    shell_poll(&sh);
    fake_now_us += pass_us;
}

static void clear_out(void) {
    fake.out_len = 0;
    fake.out[0] = '\0';
}

static int fake_space = -1;
static int fake_write_space(void *ctx) { (void)ctx; return fake_space; }
static const shell_io_t io_space = {
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = false,
    .write_space = fake_write_space,
};

// An SSH session's room comes with its own class (sshd.c's session_room_wake()).
static uint32_t fake_room_wake(void *ctx) { (void)ctx; return WAKE_SSH_ROOM(0); }
static const shell_io_t io_room = {
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = false,
    .write_space = fake_write_space, .room_wake = fake_room_wake,
};

static bool fake_backlog;
static bool fake_out_backlog(void *ctx) { (void)ctx; return fake_backlog; }
static const shell_io_t io_drop = {        // as SSH: it can drop what waits up to a Ctrl-C
    .name = "ssh", .read = fake_read, .drop_to = fake_drop_to, .write = fake_write, .logout = fake_logout,
    .crlf = false,
};
static const shell_io_t io_backlog = {      // an SSH session whose output is still going out
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = false,
    .write_space = fake_write_space, .out_backlog = fake_out_backlog, .line_waits = fake_out_backlog,
};
// The same as the server has it (session_read()): with a backlog only read_ahead gives what was typed.
static int held_read(void *ctx, char *buf, int len) { return fake_backlog ? 0 : fake_read(ctx, buf, len); }
static const shell_io_t io_held = {
    .name = "ssh", .read = held_read, .read_ahead = fake_read, .write = fake_write, .logout = fake_logout,
    .crlf = false, .write_space = fake_write_space, .out_backlog = fake_out_backlog,
    .line_waits = fake_out_backlog,
};

// A pipeline is set up: filters, or a capture for the pager.
static bool piped_now(void) {
    const pipeline_t *p = &sh.job.pipe;
    return p->first != NULL || p->sink != PIPE_SINK_TERMINAL || p->buf != NULL;
}

#define CHECK_OUT(expected) do {                                                            \
        test_checks++;                                                                      \
        if (strcmp(fake.out, (expected)) != 0) {                                            \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: output\n  got:      \"%s\"\n  expected: \"%s\"\n",   \
                    __FILE__, __LINE__, test_current, fake.out, (expected));                \
        }                                                                                   \
    } while (0)

// --- tests -----------------------------------------------------------------------------------

// The log (core/log.c) behind shell_printf()'s cut note (#650).
static uint64_t log_now(void) { return 0; }
static bool log_irq(void) { return false; }
static uint32_t log_lock(void) { return 0; }
static void log_unlock(uint32_t saved) { (void)saved; }
static void log_write(const char *s, size_t n) { (void)s, (void)n; }
static const log_hooks_t log_hooks = {
    .now_us = log_now, .in_irq = log_irq, .lock = log_lock, .unlock = log_unlock, .write = log_write,
};

// How many history lines contain `text`.
static int logged(const char *text) {
    uint32_t cur = 0;
    char line[LOG_LINE_MAX + 32];
    int n = 0;
    while (log_history_next(&cur, line, sizeof(line), NULL))
        n += strstr(line, text) != NULL;
    return n;
}

// Output over shell_printf()'s 255 bytes is cut to end in a newline, so the prompt is on its own
// line, and the cut is logged at debug, once per format (#650).
TEST(output_over_the_limit_ends_in_a_newline_and_is_logged) {
    log_init(&log_hooks);
    log_set_history_level(SOS_LOG_DEBUG);
    log_set_console_level(SOS_LOG_ERR);
    start(&io_plain);
    clear_out();
    type("toolong\r");
    char want[512];
    snprintf(want, sizeof(want), "toolong\n%.*s\nsos> ", 254, X100 X100 X100);
    CHECK_OUT(want);
    CHECK_EQ(logged("shell: output over 255 bytes cut: \"" X10 X10 X10 X10 "\""), 1);
    clear_out();
    type("toolong2\r");
    snprintf(want, sizeof(want), "toolong2\ny%.*s\nsos> ", 253, X100 X100 X100);
    CHECK_OUT(want);
    CHECK_EQ(logged("shell: output over 255 bytes cut"), 2);   // a second format: logged too
    clear_out();
    type("toolong2\r");
    CHECK_EQ(logged("shell: output over 255 bytes cut"), 2);   // the same one again: not again
    clear_out();
    type("toolongp\r");                     // 253 x's, then é cut at byte 255: x's and a newline
    snprintf(want, sizeof(want), "toolongp\n%.*s\nsos> ", 253, X100 X100 X100);
    CHECK_OUT(want);
    clear_out();
    type("fits\r");                         // exactly 255 bytes: as it was
    snprintf(want, sizeof(want), "fits\n%.*s\nsos> ", 254, X100 X100 X100);
    CHECK_OUT(want);
    CHECK_EQ(logged("shell: output over 255 bytes cut"), 3);   // toolongp's; fits logs nothing
    log_init(NULL);
}

TEST(init_prints_greeting_and_prompt) {
    memset(&fake, 0, sizeof(fake));
    shell_init(&sh, &io_plain, &fake);
    CHECK_OUT("\nSOS 0123456789ab\nType 'help' for commands.\nsos> ");
    CHECK_EQ(sh.le.len, 0);
}

static bool line_is(const char *text);
static int count_in_out(const char *what);

TEST(command_is_echoed_and_executed) {
    start(&io_plain);
    type("help\r");
    CHECK_OUT("help\n<help>\nsos> ");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "help"));
}

// The longest temporary a writer leaves (files/partname.h, #882: "/" + 254 characters gives 253
// bytes) can be removed at the prompt: `rm <it>` is 256 bytes, all the line takes, and reaches
// the command whole. A byte more and the line is refused, never run cut (#1067).
TEST(rm_of_the_longest_temporary_can_be_typed) {
    char name[300] = "/", temp[300], line[400];
    memset(name + 1, 'c', 254);
    name[255] = '\0';
    CHECK(part_name(temp, sizeof(temp), name));
    CHECK_EQ(strlen(temp), PARTNAME_PATH_BYTES);
    start(&io_plain);
    int n = snprintf(line, sizeof(line), "rm %s\r", temp);
    CHECK_EQ(n - 1, SHELL_LINE_MAX);
    type_n(line, (size_t)n);
    CHECK_EQ(n_executed, 1);
    line[n - 1] = '\0';
    CHECK(!strcmp(executed[0], line));
    start(&io_plain);
    n = snprintf(line, sizeof(line), "rm %sx\r", temp);      // "x": one byte past the limit
    type_n(line, (size_t)n);
    CHECK_EQ(n_executed, 0);
    CHECK(strstr(fake.out, "line over 256 bytes; not run\n"));
}

TEST(line_endings) {
    start(&io_plain);
    type("a\r\nb\nc\r");                   // CRLF, LF and CR each end one line
    CHECK_EQ(n_executed, 3);
    CHECK(!strcmp(executed[0], "a") && !strcmp(executed[1], "b") && !strcmp(executed[2], "c"));
    CHECK_OUT("a\n<a>\nsos> b\n<b>\nsos> c\n<c>\nsos> ");
}

TEST(crlf_split_across_reads_counts_once) {
    start(&io_plain);
    type("x\r");
    type("\n");                             // LF of the same CRLF, arriving later
    CHECK_EQ(n_executed, 1);
    CHECK_OUT("x\n<x>\nsos> ");
}

TEST(empty_lines_prompt_without_executing) {
    start(&io_plain);
    type("\r\r\n\n");                       // CR, CRLF, LF: three empty lines
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("\nsos> \nsos> \nsos> ");
}

TEST(lf_then_cr_is_two_lines) {
    start(&io_plain);
    type("\n\r");
    CHECK_OUT("\nsos> \nsos> ");
}

TEST(spaces_are_trimmed) {
    start(&io_plain);
    type("   mem  \r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "mem"));
    type("     \r");                        // only spaces: nothing to run
    CHECK_EQ(n_executed, 1);
}

TEST(backspace_and_delete_edit_the_line) {
    start(&io_plain);
    type("ab");                             // a key at a time: each shown as it comes
    type("\x7f");                           // DEL removes b
    type("c");
    type("\b");                             // BS removes c
    type("d\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "ad"));
    CHECK_OUT("ab\b \bc\b \bd\n<ad>\nsos> ");
}

TEST(backspace_on_empty_line_does_nothing) {
    start(&io_plain);
    type("\x7f\b\x7f");
    CHECK_OUT("");
    CHECK_EQ(sh.le.len, 0);
}

TEST(ctrl_c_discards_the_line) {
    start(&io_plain);
    type("abc\x03");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("abc^C\nsos> ");
    type("d\r");
    CHECK(!strcmp(executed[0], "d"));
}

TEST(ctrl_d_on_empty_line_logs_out) {
    start(&io_plain);
    type("\x04");
    CHECK_EQ(fake.logouts, 1);
    CHECK_OUT("\nsos> ");
}

TEST(ctrl_d_with_text_is_ignored) {
    start(&io_plain);
    type("ab\x04" "c\r");
    CHECK_EQ(fake.logouts, 0);
    CHECK(!strcmp(executed[0], "abc"));
}

TEST(ctrl_d_on_console_explains) {
    start(&io_console);
    type("\x04");
    CHECK_OUT("\nlogout: the console session can't be ended\nsos> ");
}

TEST(logout_uses_channel) {
    start(&io_plain);
    shell_logout(&sh);
    CHECK_EQ(fake.logouts, 1);
    CHECK_OUT("");
}

// A line takes SHELL_LINE_MAX bytes; typed past that, the rest isn't taken (nor echoed), and
// Enter refuses the line rather than run the part that fit (#1067). The bell says so at the first
// byte that didn't fit, once.
TEST(line_length_is_limited) {
    char in[SHELL_LINE_MAX + 21], want[SHELL_LINE_MAX + 1];
    memset(in, 'x', SHELL_LINE_MAX + 20);
    in[SHELL_LINE_MAX + 20] = '\r';
    memset(want, 'x', SHELL_LINE_MAX);
    want[SHELL_LINE_MAX] = '\0';
    start(&io_plain);
    type_n(in, sizeof(in) - 1);
    CHECK(!strncmp(fake.out, want, SHELL_LINE_MAX));        // extra characters not echoed
    CHECK(fake.out[SHELL_LINE_MAX] == '\a');                // the bell, once
    CHECK_EQ(count_in_out("\a"), 1);
    type("\r");
    CHECK_EQ(n_executed, 0);
    CHECK(strstr(fake.out, "\nline over 256 bytes; not run\nsos> "));
    type("\x1b[A");                                         // nor kept for Up: no history
    CHECK(line_is(""));
    type("\x03");
    clear_out();
    type("help\r");                                         // the next line is whole again
    CHECK_EQ(n_executed, 1);
}

// Without a terminal (no pty) the editing keys stay ignored, as before line editing.
TEST(control_and_high_bytes_are_ignored) {
    static const char in[] = "a\x01" "b\0c\x02" "d\x80" "e\xff" "f\x7f\x7f" "g\t\r";
    start(&io_noterm);
    type_n(in, sizeof(in) - 1);
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "abcdg"));                   // DEL DEL removed e and f
}

TEST(byte_at_a_time_matches_bulk) {
    static const char in[] = "  he\x7flp \x1b[A\r\nfoo\x03" "b\x1bOPar\x1b[1;5C\r\n\r";
    char bulk[sizeof(fake.out)];
    start(&io_plain);
    type(in);
    strcpy(bulk, fake.out);
    int bulk_n = n_executed;
    start(&io_plain);
    fake.chunk = 1;
    type(in);
    CHECK_EQ(n_executed, bulk_n);
    CHECK(!strcmp(fake.out, bulk));
}

// --- escape sequences (arrow keys etc.) -------------------------------------------------------

TEST(arrow_keys_are_ignored_without_a_terminal) {
    start(&io_noterm);
    type("up\x1b[A\x1b[B\x1b[C\x1b[Dx\r");          // Up, Down, Right, Left
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "upx"));
    CHECK_OUT("upx\r\n<upx>\r\nsos> ");              // nothing echoed for the keys
}

TEST(csi_sequences_with_parameters_are_ignored) {
    start(&io_plain);
    type("a\x1b[3~b\x1b[1;5Cc\x1b[200~d\r");        // Delete, Ctrl+Right, paste start
    CHECK(!strcmp(executed[0], "abcd"));
}

TEST(ss3_sequences_are_ignored) {
    start(&io_plain);
    type("a\x1bOAb\x1bOPc\r");                      // application-mode Up, F1
    CHECK(!strcmp(executed[0], "abc"));
}

TEST(alt_key_is_ignored) {
    start(&io_plain);
    type("a\x1bxb\r");                                // Alt+x
    CHECK(!strcmp(executed[0], "ab"));
}

TEST(escape_sequence_split_across_reads) {
    start(&io_plain);
    type("a\x1b");
    type("[");
    type("1;5");
    type("Cb\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "ab"));
}

TEST(control_character_cancels_escape) {
    start(&io_plain);
    type("ab\x1b\r");                                 // stray ESC doesn't swallow Enter
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "ab"));
    type("cd\x1b[\x03");                              // nor Ctrl-C inside a sequence
    CHECK_EQ(n_executed, 1);
    static const char tail[] = "cd^C\nsos> ";
    CHECK(!strcmp(fake.out + strlen(fake.out) - (sizeof(tail) - 1), tail));
    type("ef\x1b[1\r");                               // nor Enter inside a sequence
    CHECK_EQ(n_executed, 2);
    CHECK(!strcmp(executed[1], "ef"));
}

TEST(state_is_reset_by_init) {
    start(&io_plain);
    type("\x1b[");                                     // session ends mid-sequence
    start(&io_plain);
    type("Ab\r");                                      // new session: plain text
    CHECK(!strcmp(executed[0], "Ab"));
}

// --- questions (shell_ask) and input redraw ---------------------------------------------------

static char answers[4][SHELL_LINE_MAX + 1];
static int n_answers, n_cancelled;

static void on_answer(shell_t *s, char *answer, void *arg) {
    (void)arg;
    if (!answer) {
        n_cancelled++;
        shell_printf(s, "cancelled\n");
        return;
    }
    strcpy(answers[n_answers++ % 4], answer);
}

static void on_first(shell_t *s, char *answer, void *arg) {   // chains a second, secret question
    on_answer(s, answer, arg);
    if (answer)
        shell_ask(s, "Password: ", true, on_answer, NULL);
}

static void start_ask(const shell_io_t *io) {
    start(io);
    n_answers = n_cancelled = 0;
}

TEST(answer_goes_to_callback_not_command) {
    start_ask(&io_plain);
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    shell_show_input(&sh);                      // the question's prompt
    type("  bob  \r");
    CHECK_EQ(n_executed, 0);
    CHECK_EQ(n_answers, 1);
    CHECK(!strcmp(answers[0], "  bob  "));     // answers are not trimmed
    CHECK_OUT("Name:   bob  \nsos> ");          // back to the normal prompt
    type("x\r");
    CHECK_EQ(n_executed, 1);                    // next line is a command again
}

// A job prints the question itself and asks it there (shell_ask_here()).
static const char *here_prints = "", *here_prompt = "";
static bool here_step(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return false;
    shell_write(s, here_prints, strlen(here_prints));
    shell_ask_eof(s, here_prompt, on_answer, NULL);
    shell_ask_here(s);
    return false;
}

// The same with a pause between the two: it asks once here_steps is 1.
static int here_steps;
static bool here_late_step(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel)
        return false;
    if (!here_steps) {
        shell_write(s, here_prints, strlen(here_prints));
        here_steps = 2;
    }
    if (here_steps == 2)
        return true;
    shell_ask_eof(s, here_prompt, on_answer, NULL);
    shell_ask_here(s);
    return false;
}

TEST(a_question_the_job_printed) {
    here_prints = "hello\nname? ";
    here_prompt = "name? ";
    for (int crlf = 0; crlf < 2; crlf++) {
        start_ask(crlf ? &io_crlf : &io_plain);
        shell_run_job(&sh, here_step, NULL);
        type("");
        CHECK_OUT(crlf ? "hello\r\nname? " : "hello\nname? ");
        type("bob\r");
        CHECK(n_answers == 1 && !strcmp(answers[0], "bob"));
        CHECK_OUT(crlf ? "hello\r\nname? bob\r\nsos> " : "hello\nname? bob\nsos> ");
    }
    // A message from outside: from then on the row is the shell's to draw, the question with it.
    start_ask(&io_plain);
    shell_run_job(&sh, here_step, NULL);
    type("");
    type("bo");
    size_t at = fake.out_len;
    shell_hide_input(&sh);
    shell_printf(&sh, "note\n");
    shell_show_input(&sh);
    CHECK(strstr(fake.out + at, "note\nname? bo") != NULL);
    type("b\r");
    CHECK(!strcmp(answers[0], "bob"));
    // Something else came between the text and the question: it is drawn again.
    for (int fg = 0; fg < 2; fg++) {
        start_ask(&io_plain);
        shell_run_job(&sh, here_late_step, NULL);
        here_steps = 0;
        type("");
        CHECK_OUT("hello\nname? ");
        if (fg) {
            type("\x1a");
            type("fg\r");
        } else {
            shell_hide_input(&sh);
            shell_printf(&sh, "note\n");
            shell_show_input(&sh);
        }
        here_steps = 1;
        type("");
        size_t end = strlen("\nname? ");
        CHECK(fake.out_len > end && !strcmp(fake.out + fake.out_len - end, "\nname? "));
        type("bob\r");
        CHECK(n_answers == 1 && !strcmp(answers[0], "bob"));
    }
    // The next question is one of the usual kind.
    shell_write(&sh, "x", 1);
    shell_ask(&sh, "Q: ", false, on_answer, NULL);
    CHECK(!sh.ask.here);
    // With no terminal: not a byte that the job didn't print.
    here_prompt = "";
    start_ask(&io_noterm);
    shell_run_job(&sh, here_step, NULL);
    type("");
    CHECK_OUT("hello\r\nname? ");
}

TEST(secret_answer_is_not_echoed) {
    start_ask(&io_plain);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("hunter2x\x7f\r");                    // backspace works, silently
    CHECK(!strcmp(answers[0], "hunter2"));
    CHECK(strstr(fake.out, "hunter") == NULL);
    CHECK_OUT("\nsos> ");
}

TEST(empty_answer_is_passed) {
    start_ask(&io_plain);
    shell_ask(&sh, "Q: ", false, on_answer, NULL);
    type("\r");
    CHECK_EQ(n_answers, 1);
    CHECK_EQ(answers[0][0], 0);
}

TEST(ctrl_c_cancels_question) {
    start_ask(&io_plain);
    shell_ask(&sh, "Q: ", true, on_answer, NULL);
    type("abc\x03");
    CHECK_EQ(n_cancelled, 1);
    CHECK_EQ(n_answers, 0);
    CHECK_OUT("^C\ncancelled\nsos> ");
    type("d\r");                               // echo is back on, and it's a command again
    CHECK(!strcmp(executed[0], "d"));
}

// A question taken from its shell (question.c, users.md §8.1): as Ctrl-C drops it, the callback
// hears NULL, the shell's terminal shows the one line and the prompt, and a half-typed answer
// (a secret too) does not become a command. One in a stopped background job is taken the same.
TEST(a_question_taken_over_is_cancelled_as_ctrl_c_does) {
    start_ask(&io_plain);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("abc");
    CHECK(!shell_question_cancel(&sh, NULL, "x"));
    CHECK(shell_question_cancel(&sh, on_answer, "root/2 took over 'x'"));
    CHECK_EQ(n_cancelled, 1);
    CHECK_EQ(n_answers, 0);
    CHECK(sh.ask.fn != on_answer);
    CHECK_EQ(sh.le.len, 0u);
    CHECK(strstr(fake.out, "root/2 took over 'x'\ncancelled\nEnter goes on: ") != NULL);
    CHECK(!shell_question_cancel(&sh, on_answer, "again"));     // nothing left to take
    // The rest of what was being typed is neither shown, nor run, nor remembered.
    int ran = n_executed;
    type("def\r");
    CHECK_EQ(n_executed, ran);
    CHECK_EQ(n_answers, 0);
    CHECK(strstr(fake.out, "abc") == NULL && strstr(fake.out, "def") == NULL);
    CHECK(memmem(sh.line, sizeof(sh.line), "ef", 2) == NULL);   // nor kept
    type("\x1b[A\r");
    CHECK_EQ(n_executed, ran);
    type("say hi\r");
    CHECK_EQ(n_executed, ran + 1);              // the next line is a command again
    // An answer half typed goes the same way; with nothing typed the prompt is back at once.
    start_ask(&io_plain);
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    type("rm notes");
    CHECK(shell_question_cancel(&sh, on_answer, "root/2 took over 'x'"));
    ran = n_executed;
    type(".txt\r");
    CHECK_EQ(n_executed, ran);
    CHECK(sh.ask.fn == NULL);
    start_ask(&io_plain);
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    CHECK(shell_question_cancel(&sh, on_answer, "root/2 took over 'x'"));
    CHECK(sh.ask.fn == NULL);
    CHECK(strstr(fake.out, "root/2 took over 'x'\ncancelled\nsos> ") != NULL);
}

TEST(a_timed_line_whose_question_is_taken_prints_no_timing_line) {
    start_ask(&io_plain);
    sh.job.timed = true;
    sh.job.time_from_us = 0;
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    CHECK(shell_question_cancel(&sh, on_answer, "root/2 took over 'x'"));
    CHECK(strstr(fake.out, "time:") == NULL);
    CHECK(!sh.job.timed && !sh.job.time_cancel);
    // As against Ctrl-C, which does say it: the line ends with its time and what stopped it.
    start_ask(&io_plain);
    sh.job.timed = true;
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    type("\x03");
    CHECK(strstr(fake.out, "time: ") != NULL && strstr(fake.out, "stopped by Ctrl-C") != NULL);
}

// Ctrl-D: with shell_ask_eof it answers SHELL_EOF and nothing is logged out; with a plain
// question it still logs out (and the question stays pending).
static int n_eof;
static void on_eof_answer(shell_t *s, char *answer, void *arg) {
    (void)arg;
    if (answer == SHELL_EOF) {
        n_eof++;
        return;
    }
    on_answer(s, answer, arg);
    shell_ask_eof(s, "> ", on_eof_answer, NULL);      // keep asking, like an interactive prompt
}

TEST(ctrl_d_ends_input_for_eof_question) {
    start_ask(&io_plain);
    n_eof = 0;
    shell_ask_eof(&sh, "> ", on_eof_answer, NULL);
    type("1+1\r");
    CHECK_EQ(n_answers, 1);
    CHECK(!strcmp(answers[0], "1+1"));
    CHECK_OUT("1+1\n> ");
    clear_out();
    type("x\x04");                              // not on an empty line: ignored
    CHECK_EQ(n_eof, 0);
    type("\b\x04");                            // empty line now: end of input
    CHECK_EQ(n_eof, 1);
    CHECK_EQ(fake.logouts, 0);
    type("ls\r");                               // the question is gone: a command again
    CHECK(!strcmp(executed[0], "ls"));
}

// The end of an SSH client's input (#1155): the open question hears it, and only then.
static int n_over;
static void on_over_answer(shell_t *s, char *answer, void *arg) {
    n_over += s->input_over;
    on_answer(s, answer, arg);
}

TEST(input_ended_answers_an_eof_question) {
    start_ask(&io_plain);
    n_eof = 0;
    CHECK(!shell_input_ended(&sh));             // nothing asked: nothing happens
    CHECK_EQ(fake.logouts, 0);
    shell_ask_eof(&sh, "> ", on_eof_answer, NULL);
    type("one\rhalf");                          // half a line: dropped, not an answer
    CHECK_EQ(n_answers, 1);
    CHECK(shell_input_ended(&sh));
    CHECK_EQ(n_eof, 1);
    CHECK_EQ(n_answers, 1);
    CHECK_EQ(fake.logouts, 0);
    CHECK_EQ(sh.le.len, 0);
    CHECK(!sh.input_over);
    CHECK(!shell_input_ended(&sh));             // answered: nothing left to hear it
}

TEST(input_ended_cancels_a_plain_question) {
    start_ask(&io_plain);
    n_over = 0;
    shell_ask(&sh, "Type 'yes': ", false, on_over_answer, NULL);
    type("yes");                                // no Enter: not a yes
    CHECK(shell_input_ended(&sh));
    CHECK_EQ(n_cancelled, 1);
    CHECK_EQ(n_over, 1);
    CHECK_EQ(fake.logouts, 0);
    shell_ask(&sh, "Password: ", true, on_over_answer, NULL);
    type("sec\x1b[");                           // half an escape sequence doesn't take the key
    CHECK(shell_input_ended(&sh));
    CHECK_EQ(n_cancelled, 2);
    CHECK(strstr(fake.out, "sec") == NULL);
    shell_ask(&sh, "Q: ", false, on_over_answer, NULL);
    type("\x03");                               // from the keyboard: not the input's end
    CHECK_EQ(n_cancelled, 3);
    CHECK_EQ(n_over, 2);
    CHECK_EQ(n_answers, 0);
}

TEST(cancelled_question_gives_commands_back) {
    start_ask(&io_plain);
    shell_ask_eof(&sh, "> ", on_answer, NULL);
    shell_cancel_question(&sh);
    type("ls\r");                               // a command again, not an answer
    CHECK_EQ(n_answers, 0);
    CHECK(!strcmp(executed[0], "ls"));
    type("\x04");                               // and Ctrl-D logs out again
    CHECK_EQ(fake.logouts, 1);
}

TEST(ctrl_d_on_plain_question_still_logs_out) {
    start_ask(&io_plain);
    shell_ask(&sh, "Q: ", false, on_answer, NULL);
    type("\x04");
    CHECK_EQ(fake.logouts, 1);
    CHECK_EQ(n_answers, 0);
    type("a\r");                                // still waiting for the answer
    CHECK_EQ(n_answers, 1);
}

TEST(questions_chain) {
    start_ask(&io_plain);
    shell_ask(&sh, "User: ", false, on_first, NULL);
    type("alice\r");
    CHECK_OUT("alice\nPassword: ");             // second question's prompt follows
    type("s3cret\r");
    CHECK_EQ(n_answers, 2);
    CHECK(!strcmp(answers[0], "alice") && !strcmp(answers[1], "s3cret"));
    CHECK(strstr(fake.out, "s3cret") == NULL);
}

TEST(init_clears_pending_question) {
    start_ask(&io_plain);
    shell_ask(&sh, "Q: ", true, on_answer, NULL);
    start_ask(&io_plain);                       // new session on the same shell
    type("cmd\r");
    CHECK_EQ(n_answers, 0);
    CHECK_EQ(n_executed, 1);
    CHECK(strstr(fake.out, "cmd") != NULL);     // echoed: not secret anymore
}

TEST(hide_and_redraw_input) {
    start(&io_plain);
    type("hel");
    fake.out_len = 0;
    shell_hide_input(&sh);
    CHECK_OUT("\r\x1b[K");
    fake.out_len = 0;
    shell_show_input(&sh);
    CHECK_OUT("sos> hel");
    type("p\r");                               // the typed text survived the redraw
    CHECK(!strcmp(executed[0], "help"));
}

TEST(redraw_hides_secret_text) {
    start_ask(&io_plain);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("abc");
    fake.out_len = 0;
    shell_show_input(&sh);
    CHECK_OUT("Password: ");
}

TEST(crlf_channel_translates_newlines) {
    start(&io_crlf);
    type("hi\r");
    CHECK_OUT("hi\r\n<hi>\r\nsos> ");
    fake.out_len = 0;
    shell_printf(&sh, "a\nb\n\nc");
    CHECK_OUT("a\r\nb\r\n\r\nc");
}

TEST(plain_channel_leaves_newlines) {
    start(&io_plain);
    shell_printf(&sh, "a\nb\n");
    CHECK_OUT("a\nb\n");
}

TEST(printf_truncates_long_output) {
    char long_text[400];
    memset(long_text, 'y', sizeof(long_text) - 1);
    long_text[sizeof(long_text) - 1] = '\0';
    start(&io_plain);
    shell_printf(&sh, "%s", long_text);
    CHECK_EQ(fake.out_len, 255);                            // 256-byte buffer, NUL excluded
}

// --- `| more` --------------------------------------------------------------------------------

TEST(pipe_to_more_pages_a_commands_output) {
    start(&io_plain);
    paged_calls = 0;
    type("help | more\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "help"));        // the command runs without the suffix
    CHECK_OUT("help | more\nsos> ");            // its output isn't on screen (and the pager
                                                // stub starts no job, so the prompt follows)
    CHECK_EQ(paged_calls, 1);
    CHECK(!strcmp(paged_name, "help | more"));
    CHECK(!strcmp(paged_text, "<help>\n"));
    CHECK(sh.job.pipe.buf == NULL);
    clear_out();
    type("hostname |more\r");                   // no space before more is fine
    CHECK(!strcmp(executed[1], "hostname"));
    CHECK_EQ(paged_calls, 2);
    CHECK(!strcmp(paged_text, "<hostname>\n"));
    CHECK_OUT("hostname |more\nsos> ");
    type("ls '| morex'\r");                     // quoted: text (the stage-name rule is retired)
    CHECK(!strcmp(executed[2], "ls | morex"));
    CHECK_EQ(paged_calls, 2);
    type("| more\r");                           // nothing to run
    CHECK_EQ(n_executed, 3);
    CHECK(strstr(fake.out, "usage: <command> | more") != NULL);
    CHECK(sh.hist.len > 0 && strstr(sh.hist.buf, "help | more") != NULL);   // as typed
}

TEST(a_foreground_job_waits_while_its_output_is_still_going_out) {
    fake_backlog = false;
    start(&io_backlog);
    job_steps = 3;
    job_partial = false;
    type("job\r");
    CHECK(shell_job_running(&sh));
    int calls = job_calls;
    fake_backlog = true;                        // the channel holds more than a step's worth
    for (int i = 0; i < 5; i++)
        type("");
    CHECK_EQ(job_calls, calls);                 // not stepped meanwhile
    CHECK(shell_job_running(&sh));
    fake_backlog = false;                       // gone out
    type("");
    CHECK_EQ(job_calls, calls + 1);
    while (shell_job_running(&sh) && job_calls < 10)
        type("");
    CHECK(!shell_job_running(&sh));
    CHECK(strstr(fake.out, "step 3\n") != NULL);
}

TEST(pipe_to_more_pages_a_job_as_it_runs) {
    start(&io_plain);
    paged_calls = 0;
    job_steps = 4;
    job_partial = false;
    type("job | more\r");
    CHECK(shell_job_running(&sh));
    CHECK(sh.job.pipe.pending);
    CHECK_EQ(gp.starts, 0);                     // nothing to show yet
    clear_out();
    type("");                                   // step 1, the first output: the pager takes over
    CHECK_EQ(job_calls, 1);
    CHECK_EQ(gp.starts, 1);
    CHECK(gp.on && gp.live && shell_raw_mode(&sh));
    CHECK(!strcmp(gp.name, "job | more"));
    CHECK(!strcmp(gp.shown, "step 1\n"));
    CHECK_OUT("[enter]");                       // the pager's output only, not the job's
    type("");                                   // the pager steps the job: the text grows
    CHECK_EQ(job_calls, 2);
    CHECK(gp.last == SHELL_FED_MORE);
    CHECK(!strcmp(gp.shown, "step 1\nstep 2\n"));
    CHECK(gp.text == sh.job.pipe.buf);              // still the shell's block
    CHECK_OUT("[enter][frame]");
    type("");
    type("");                                   // the last step: the text is complete, the pager's
    CHECK(gp.last == SHELL_FED_DONE);
    CHECK(!gp.live && gp.owned && !gp.stopped);
    CHECK(!strcmp(gp.shown, "step 1\nstep 2\nstep 3\nstep 4\n"));
    CHECK_EQ(gp.grows, 3);
    CHECK_EQ(job_cancels, 0);
    CHECK(!piped_now());
    CHECK(gp.on && shell_job_running(&sh));     // the pager stays until q
    CHECK_OUT("[enter][frame][frame][frame]");
    type("");
    CHECK_EQ(job_calls, 4);                     // not stepped again
    type("q");
    CHECK(!gp.on && !shell_job_running(&sh));
    CHECK_EQ(paged_calls, 0);                   // the finished-text path wasn't taken
    CHECK_OUT("[enter][frame][frame][frame][frame][leave]\nsos> ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);

    start(&io_plain);                           // output with the command: the pager at once
    job_steps = 2;
    type("jobnow | more\r");
    CHECK_EQ(job_calls, 0);
    CHECK_EQ(gp.starts, 1);
    CHECK(!strcmp(gp.shown, "now\n"));
    CHECK_OUT("jobnow | more\n[enter]");
    type("");
    type("");
    CHECK(gp.last == SHELL_FED_DONE);
    CHECK(!strcmp(gp.shown, "now\nstep 1\nstep 2\n"));
    type("q");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_to_more_q_cancels_the_job_quietly) {
    start(&io_plain);
    job_steps = 100;
    job_partial = false;
    type("job | more\r");
    type("");
    type("");
    CHECK(gp.live);
    clear_out();
    type("q");                                  // leaves at once, the job ended first
    CHECK_EQ(job_cancels, 1);
    CHECK_EQ(job_calls, 3);                     // two steps, then the cancel
    CHECK(gp.last == SHELL_FED_GONE);
    CHECK(!gp.on && !shell_job_running(&sh));
    CHECK(!piped_now());
    CHECK_OUT("[leave]\nsos> ");                // no ^C, nothing of the text
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_to_more_ctrl_c_stops_the_job_and_pages_on) {
    start(&io_plain);
    job_steps = 100;
    job_partial = false;
    type("job | more\r");
    type("");
    type("");
    clear_out();
    type("\x03");                               // a key for the pager: the job stops
    CHECK_EQ(job_cancels, 1);
    CHECK(gp.last == SHELL_FED_DONE);
    CHECK(gp.on && gp.stopped && gp.owned);
    CHECK(!strcmp(gp.shown, "step 1\nstep 2\n")); // the text is kept, and no ^C in it
    CHECK(shell_job_running(&sh));
    CHECK(!piped_now());
    CHECK_OUT("[frame]");
    type("");
    CHECK_EQ(job_calls, 3);                     // not stepped any more
    type("\x03");                               // the pager's own key now: it leaves
    CHECK(!gp.on && !shell_job_running(&sh));
    CHECK_OUT("[frame][frame][leave]\nsos> ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);

    start(&io_plain);                           // a filter's held text goes in at the stop
    job_steps = 100;
    job_partial = true;                         // grep holds the line still being written
    type("jobnow | grep -v x | more\r");
    CHECK(gp.on);
    type("");
    type("");
    CHECK(!strcmp(gp.shown, "now\n"));
    type("\x03");
    CHECK(gp.stopped);
    CHECK(!strcmp(gp.shown, "now\nstep 1step 2\n"));
    job_partial = false;
    type("q");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_to_more_is_dropped_by_ctrl_c) {
    start(&io_plain);
    paged_calls = 0;
    job_steps = 5;
    job_silent = 5;                             // before any output: no pager yet
    job_partial = false;
    type("job | more\r");
    type("");
    type("\x03");
    CHECK_EQ(job_cancels, 1);
    CHECK_EQ(paged_calls, 0);
    CHECK_EQ(gp.starts, 0);
    CHECK(sh.job.pipe.buf == NULL);
    CHECK(strstr(fake.out, "^C\nsos> ") != NULL);
}

TEST(pipe_to_more_cuts_at_the_limit) {
    start(&io_plain);
    paged_calls = 0;
    type("big | more\r");
    CHECK_EQ(paged_calls, 1);
    CHECK(paged_len > SHELL_PIPE_MAX);          // the limit, then the note
    CHECK(paged_len < SHELL_PIPE_MAX + 100);
    CHECK(strstr(paged_text, "[output cut here") != NULL);
    CHECK(!strncmp(paged_text, "line   0:", 9));
    CHECK_OUT("big | more\nsos> ");
}

TEST(pipe_to_more_with_nothing_says_so) {
    start(&io_plain);
    paged_calls = 0;
    type("quiet | more\r");
    CHECK_EQ(paged_calls, 0);
    CHECK_OUT("quiet | more\nquiet | more: no output\nsos> ");
}

TEST(pipe_to_more_lets_a_question_through) {
    start(&io_plain);
    paged_calls = 0;
    type("ask | more\r");
    CHECK_EQ(paged_calls, 0);
    CHECK(sh.job.pipe.buf == NULL);
    CHECK_OUT("ask | more\nbefore the question\nReally? ");    // output so far, then the prompt
    type("yes\r");
    CHECK(strstr(fake.out, "answered <yes>") != NULL);
    CHECK_EQ(paged_calls, 0);
}

TEST(pipe_to_more_leaves_a_full_screen_program_alone) {
    start(&io_plain);
    paged_calls = 0;
    type("raw | more\r");
    CHECK(shell_raw_mode(&sh));
    CHECK(sh.job.pipe.buf == NULL);                 // not capturing: it draws its own screen
    type("x\x11");
    type("");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(paged_calls, 0);
    CHECK_EQ(raw_keys_got[0], 'x');
}

// A key handler that says its pass is full gets the keys after that one in the next pass: all of
// them, in order, those still in the channel behind them.
TEST(a_full_raw_pass_keeps_the_keys_after_it_for_the_next) {
    start(&io_plain);
    type("raw\r");
    char in[80];
    for (int i = 0; i < 60; i++)
        in[i] = (char)('a' + i % 26);
    in[3] = in[40] = 'F';
    fake.in = in;
    fake.in_len = 60;
    fake.in_pos = 0;
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 4);
    CHECK_EQ(fake.in_pos, 32);              // one read: the rest waits in the channel
    shell_poll(&sh);                        // what was held, then the channel again
    CHECK_EQ(n_raw_keys, 41);
    shell_poll(&sh);
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 60);
    CHECK_EQ(sh.ahead.len, 0);
    for (int i = 0; i < 60; i++)
        CHECK_EQ(raw_keys_got[i], in[i]);
    type("\x11");
    CHECK(!shell_job_running(&sh));
}

// The same for keys typed behind the command, and a key split over two passes.
TEST(a_full_raw_pass_holds_typeahead_and_escape_sequences_whole) {
    start(&io_plain);
    type("raw\raFb\x1b[AF\x1b[Bc");
    type("");
    CHECK_EQ(n_raw_keys, 2);
    type("");
    CHECK_EQ(n_raw_keys, 5);
    type("");
    CHECK_EQ(n_raw_keys, 7);
    static const int want[] = {'a', 'F', 'b', KEY_UP, 'F', KEY_DOWN, 'c'};
    for (int i = 0; i < 7; i++)
        CHECK_EQ(raw_keys_got[i], want[i]);
    type("\x11");
    CHECK(!shell_job_running(&sh));
}

// A command line that waits for the output before it, its program's keys behind it in the same
// read: they are the program's, all of them and in order, whatever a pass leaves, none a command.
TEST(keys_behind_a_line_that_waits_reach_its_program) {
    start(&io_backlog);
    fake_backlog = true;
    char in[400] = "raw\r";
    int at = (int)strlen(in);
    for (int i = 0; i < 300; i++)
        in[at + i] = (char)('a' + i % 26);
    in[at + 3] = in[at + 200] = 'F';
    in[at + 299] = '\x11';
    fake.in = in;
    fake.in_len = (size_t)at + 300;
    fake.in_pos = 0;
    shell_poll(&sh);
    CHECK(!shell_job_running(&sh));
    fake_backlog = false;
    for (int i = 0; i < 40 && (i < 1 || shell_job_running(&sh)); i++)
        shell_poll(&sh);
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(n_raw_keys, 300);
    for (int i = 0; i < 64; i++)
        CHECK_EQ(raw_keys_got[i], in[at + i]);
    CHECK_EQ(n_executed, 1);
    CHECK_EQ(sh.ahead.len, 0);
    CHECK_EQ(sh.le.len, 0);
}

// Keys that take long end a pass after 100 ms: the rest wait and arrive in order, a sequence
// whole.
TEST(a_raw_pass_ends_after_100_ms_of_keys) {
    start(&io_plain);
    type("raw\r");
    raw_key_us = 40000;
    static const char in[] = "abc\x1b[Ade\x1b[Bfghijklmnopqrstuvwxyz0123456789";
    fake.in = in;
    fake.in_len = sizeof(in) - 1;
    fake.in_pos = 0;
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 3);
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 6);
    for (int i = 0; i < 30 && fake.in_pos + sh.ahead.len > 0 && n_raw_keys < 38; i++)
        shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 38);
    static const int want[] = {'a', 'b', 'c', KEY_UP, 'd', 'e', KEY_DOWN, 'f'};
    for (int i = 0; i < 8; i++)
        CHECK_EQ(raw_keys_got[i], want[i]);
    CHECK_EQ(raw_keys_got[37], '9');
    raw_key_us = 0;
    type("\x11");
    CHECK(!shell_job_running(&sh));
}

// The time over in the middle of a sequence (its end is in a later read): the pass goes on to
// that end, and stops there.
TEST(a_raw_pass_does_not_end_inside_a_sequence) {
    start(&io_plain);
    type("raw\r");
    char in[48];
    memset(in, 'a', sizeof(in));
    memcpy(in + 31, "\x1b[A", 3);           // ESC ends the first read of 32
    fake.in = in;
    fake.in_len = sizeof(in);
    fake.in_pos = 0;
    slow_read_at = 32;
    slow_read_us = 200000;
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 32);               // the 31 before it and the arrow whole
    CHECK_EQ(raw_keys_got[31], KEY_UP);
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 46);
    type("\x11");
    CHECK(!shell_job_running(&sh));
}

// A program that Ctrl-C ends, with page keys that each take a pass: a Ctrl-C behind 256 of them is its
// next key, and they are dropped. Behind more than the type-ahead holds, the channel is asked.
static void ctrl_c_behind_page_keys(const shell_io_t *io, int keys) {
    start(io);
    type("raw\r");
    shell_raw_ctrl_c_first(&sh, true);
    raw_key_us = 200000;
    static char in[2048];
    int len = 0;
    for (int i = 0; i < keys; i++, len += 4)
        memcpy(in + len, "\x1b[6~", 4);
    in[len++] = '\x03';
    in[len++] = 'z';
    fake.in = in;
    fake.in_len = (size_t)len;
    fake.in_pos = 0;
    n_raw_keys = 0;
    shell_poll(&sh);                        // one page key taken, the rest wait
    CHECK_EQ(n_raw_keys, 1);
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 2);
    CHECK_EQ(raw_keys_got[1], 0x03);
    raw_key_us = 0;
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 3);
    CHECK_EQ(raw_keys_got[2], 'z');
    type("\x11");
    CHECK(!shell_job_running(&sh));
}

TEST(ctrl_c_overtakes_the_keys_that_wait) {
    ctrl_c_behind_page_keys(&io_drop, 256);
    ctrl_c_behind_page_keys(&io_plain, 40);     // all in the type-ahead: no drop_to needed
}

// A channel that gives only so much in a pass.
static int pass_left;                       // what a pass may still read
static int part_read(void *ctx, char *buf, int len) {
    int n = fake_read(ctx, buf, len < pass_left ? len : pass_left);
    pass_left -= n;
    return n;
}
static const shell_io_t io_parts = {
    .name = "ssh", .read = part_read, .write = fake_write, .logout = fake_logout, .crlf = false,
    .write_space = fake_write_space,
};

// A program that ends in the middle of a paste: with shell_input_drop() no line of the rest runs, in the type-ahead or
// behind it, whatever comes after the screen: nothing, the program's own job for some steps, another part of the line.
static bool after_screen(shell_t *s, void *arg, bool cancel) {
    (void)s, (void)arg;
    return !cancel && --after_steps > 0;
}
static int lines_run_of_a_paste(const char *line, bool drops, int steps, size_t each) {
    start(&io_parts);
    pass_left = 1000;
    type_n(line, strlen(line));
    raw_drops = drops;
    raw_then = steps;
    static char in[9000];
    size_t n = (size_t)snprintf(in, sizeof in, "\x11");
    while (n < (drops ? sizeof in : 3000) - 20)     // those that run are all shown
        n += (size_t)snprintf(in + n, sizeof in - n, "l1 of a paste\r");
    int before = n_executed;
    feed(in);
    for (int i = 0; i < 400; i++) {
        pass_left = (int)each;
        shell_poll(&sh);
        fake_now_us += 20000;
    }
    raw_drops = false;
    raw_then = 0;
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(fake.in_pos, fake.in_len);
    int ran = 0;
    for (int i = before; i < n_executed; i++)
        ran += i < (int)(sizeof executed / sizeof executed[0]) && !strncmp(executed[i], "l1", 2);
    CHECK_EQ(drops, strstr(fake.out, "input that the program didn't take was dropped (") != NULL);
    before = n_executed;
    pass_left = 1000;
    type("l2\r");
    CHECK_EQ(n_executed, before + 1);
    return ran;
}
TEST(the_rest_of_a_paste_is_not_for_the_prompt) {
    CHECK(lines_run_of_a_paste("raw\r", false, 0, 1000) > 0);
    for (size_t each = 30; each <= 30000; each *= 10)
        for (int steps = 0; steps <= 10; steps += steps ? 9 : 1) {
            CHECK_EQ(lines_run_of_a_paste("raw\r", true, steps, each), 0);
            CHECK_EQ(lines_run_of_a_paste("raw ; l3\r", true, steps, each), 0);
        }
}

// The network's pauses in the rest of a paste: nothing for some passes after the program's end, then another segment.
// How many lines of that one run.
static int after_a_pause(uint32_t pause_us) {
    start(&io_parts);
    pass_left = 1000;
    type("raw\r");
    raw_drops = true;
    pass_left = 1000;
    type("\x11");                            // it ends here
    raw_drops = false;
    int before = n_executed;
    for (uint32_t us = 0; us < pause_us; us += 10000) {
        fake_now_us += 10000;
        shell_poll(&sh);
    }
    pass_left = 1000;
    feed("rest of it\rl1 of a paste\r");
    for (int i = 0; i < 50; i++) {
        fake_now_us += 10000;
        pass_left = 1000;
        shell_poll(&sh);
    }
    return n_executed - before;
}
TEST(a_paste_with_pauses) {
    CHECK_EQ(after_a_pause(0), 0);
    CHECK_EQ(after_a_pause(90000), 0);
    CHECK_EQ(after_a_pause(250000), 0);
    CHECK_EQ(after_a_pause(350000), 2);     // longer than it waits: typed, for all it knows
    // What was typed ahead by then goes too.
    start(&io_plain);
    type("raw\r");
    raw_drops = true;
    raw_key_us = 200000;                    // one key a pass: the rest waits in the type-ahead
    int ran = n_executed;
    type("\x11l1\rl1\r");
    raw_drops = false;
    raw_key_us = 0;
    CHECK(!shell_job_running(&sh) && !sh.ahead.len);
    fake_now_us += 400000;
    shell_poll(&sh);
    CHECK_EQ(n_executed, ran);
    CHECK(strstr(fake.out, "was dropped (6 bytes)"));
    // ... and with it perhaps the beginning of a line whose end comes after a pause: that end doesn't run.
    fake_now_us += 100000;
    feed("of it\rl2\r");
    shell_poll(&sh);
    CHECK_EQ(n_executed, ran + 1);
    CHECK(!strcmp(executed[ran], "l2"));
    CHECK(strstr(fake.out, "line without its beginning; not run"));
    // It ends within a sequence, whose end is dropped: the next key is itself.
    start(&io_plain);
    type("raw\r");
    raw_drops = true;
    type("\x11\x1b[");
    raw_drops = false;
    shell_poll(&sh);
    fake_now_us += 400000;
    shell_poll(&sh);
    int before = n_executed;
    type("A2\r");
    CHECK_EQ(n_executed, before + 1);
    CHECK(!strcmp(executed[before], "A2"));
}

// What ends the drop: a key by itself, after a moment without one; Ctrl-C and Ctrl-Z at once. Not a few bytes of a paste.
static void drop_then(const char *line, int steps) {
    start(&io_plain);
    type_n(line, strlen(line));
    raw_drops = true;
    raw_then = steps;
    type("\x11");
    raw_drops = false;
    raw_then = 0;
}
static void typed(const char *s, uint32_t gap_us) {
    for (; *s; s++) {
        fake_now_us += gap_us;
        type_n(s, 1);
        shell_poll(&sh);
    }
}
TEST(who_types_after_the_program_is_heard) {
    drop_then("raw\r", 0);
    int before = n_executed;
    typed("one two\r", 200000);             // 5 keys a second, from the end on
    CHECK_EQ(n_executed, before + 1);
    CHECK(!strcmp(executed[before], "one two"));
    CHECK(!strstr(fake.out, "was dropped"));
    for (int job = 0; job < 2; job++) {     // its beginning came too fast and is gone: the rest of that line doesn't run
        drop_then("raw\r", job ? 20 : 0);
        before = n_executed;
        typed("echo ", 60000);
        fake_now_us += 100000;
        typed("keep\r", 60000);
        for (int i = 0; i < 30; i++)
            shell_poll(&sh);
        CHECK_EQ(n_executed, before);
        CHECK(strstr(fake.out, "was dropped (5 bytes)"));
        CHECK(strstr(fake.out, "line without its beginning; not run"));
        CHECK(!strstr(fake.out, "while a job ran"));
        typed("l9\r", 60000);               // the next one does
        CHECK_EQ(n_executed, before + 1);
    }
    for (int late = 0; late < 2; late++) {  // the pause was longer than the drop; a second later it is a new line
        drop_then("raw\r", 0);
        before = n_executed;
        typed("echo ", 60000);
        fake_now_us += 400000;
        shell_poll(&sh);
        CHECK(strstr(fake.out, "was dropped (5 bytes)"));
        fake_now_us += late ? 1000000 : 100000;
        typed("keep\r", 60000);
        CHECK_EQ(n_executed, before + late);
    }
    // While the job goes on, more than the type-ahead holds comes behind such a line: that is said as ever, and the
    // line that was cut there doesn't run, whatever completes it.
    drop_then("raw\r", 1000);
    typed("echo ", 60000);
    fake_now_us += 100000;
    typed("k\r", 60000);
    static char many[SHELL_LINE_MAX + 100];
    for (size_t i = 0; i < sizeof many - 1; i++)
        many[i] = i % 20 == 19 ? '\r' : 'r';
    feed(many);
    after_steps = 0;
    before = n_executed;
    for (int i = 0; i < 40; i++)
        shell_poll(&sh);
    type("XYZ\r");
    shell_poll(&sh);
    CHECK(strstr(fake.out, "while a job ran; some lost"));
    CHECK(strstr(fake.out, "line without its beginning; not run"));
    CHECK(n_executed > before);
    for (int i = before; i < n_executed && i < 16; i++)
        CHECK(!strcmp(executed[i], "rrrrrrrrrrrrrrrrrrr"));
    drop_then("raw\r", 1000);               // erased while the job goes on: those behind it run, though one starts a job
    typed("echo ", 60000);
    fake_now_us += 100000;
    typed("k\x7fjob\rl7\r", 60000);
    after_steps = 0;
    before = n_executed;
    for (int i = 0; i < 40; i++)
        shell_poll(&sh);
    CHECK_EQ(n_executed, before + 2);
    CHECK(!strstr(fake.out, "not run"));
    for (int way = 0; way < 4; way++) {     // after Ctrl-C or Ctrl-Z the next line is whole; or without the type-ahead
        drop_then("raw\r", 1000);
        typed("echo ", 60000);
        if (way & 1) {
            fake_now_us += 100000;
            typed("k", 60000);              // (the mark is there)
        }
        fake_now_us += 1000;
        if (way == 3)
            shell_ahead_drop(&sh);
        else
            type_n(way == 2 ? "\x1a" : "\x03", 1);
        shell_poll(&sh);
        after_steps = 0;
        before = n_executed;
        typed("l7\r", 60000);
        for (int i = 0; i < 10; i++)
            shell_poll(&sh);
        CHECK_EQ(n_executed, before + 1);
        CHECK(!strstr(fake.out, "not run"));
        if (way == 2)
            type("fg\r");                   // it was stopped: to its end
        for (int i = 0; i < 10; i++)
            shell_poll(&sh);
        CHECK(!shell_busy(&sh));
    }
    drop_then("raw\r", 0);                  // at the prompt Ctrl-Z is no part of a line
    typed("echo ", 60000);
    fake_now_us += 1000;
    type("\x1a");
    before = n_executed;
    typed("l7\r", 60000);
    CHECK_EQ(n_executed, before + 1);
    drop_then("raw\r", 1000);               // in one read with the Ctrl-C
    typed("echo ", 60000);
    fake_now_us += 100000;
    typed("k", 60000);
    before = n_executed;
    type("\x03l7\r");
    for (int i = 0; i < 10; i++)
        shell_poll(&sh);
    CHECK_EQ(n_executed, before + 1);
    CHECK(!strstr(fake.out, "not run"));
    drop_then("raw\r", 0);                  // left by Ctrl-C: a later line that is too long is called that
    typed("echo ", 60000);
    fake_now_us += 100000;
    typed("keep\x03", 60000);
    static char longer[SHELL_LINE_MAX + 20];
    memset(longer, 'x', sizeof longer - 2);
    longer[sizeof longer - 2] = '\r';
    feed(longer);
    shell_poll(&sh);
    CHECK(strstr(fake.out, "line over "));
    drop_then("raw\r", 0);                  // an arrow key and a character past ASCII are keys too
    fake_now_us += 150000;
    type("\xc3\xa9");
    shell_poll(&sh);
    CHECK(strstr(fake.out, "\xc3\xa9"));
    drop_then("raw\r", 0);                  // the last bytes of a paste aren't
    before = n_executed;
    fake_now_us += 150000;
    type("ls\r");
    fake_now_us += 400000;
    shell_poll(&sh);
    CHECK_EQ(n_executed, before);
    CHECK(strstr(fake.out, "was dropped (3 bytes)"));
    drop_then("raw\r", 1000);               // Ctrl-C reaches what runs behind the screen, however soon
    CHECK(shell_job_running(&sh));
    type("l1\rl1\r");
    fake_now_us += 1000;
    type("\x03");
    shell_poll(&sh);
    CHECK(!shell_job_running(&sh));
    drop_then("raw\r", 0);                  // the next login isn't told
    type("l1\rl1\r");
    shell_discard_input(&sh);
    clear_out();
    fake_now_us += 400000;
    shell_poll(&sh);
    CHECK(!strstr(fake.out, "was dropped"));
}

// Ctrl-\ has the same right of way in a program whose own key Ctrl-C is, which waits its turn there.
TEST(another_end_key_overtakes_the_keys_that_wait) {
    for (int k = 0; k < 2; k++) {
        start(&io_drop);
        type("raw\r");
        shell_raw_end_key(&sh, 0x1c);
        raw_holds = 3;
        type("");
        n_raw_keys = 0;
        static char in[1201];
        memset(in, 'x', 1200);
        in[1199] = k ? 0x03 : 0x1c;
        feed(in);
        shell_poll(&sh);
        CHECK_EQ(n_raw_keys, k ? 0 : 1);
        if (!k)
            CHECK_EQ(raw_keys_got[0], 0x1c);
        raw_holds = 0;
        while (fake.in_pos < fake.in_len || sh.ahead.len)
            shell_poll(&sh);
        CHECK_EQ(n_raw_keys, k ? 1200 : 1);
        type("\x11");
        shell_poll(&sh);                        // the step before may have held it
        CHECK(!shell_job_running(&sh));
    }
}

// The same while the program's work holds every key (a page of a very tall terminal): the next pass.
TEST(ctrl_c_overtakes_work_that_holds_the_keys) {
    start(&io_drop);
    type("raw\r");
    shell_raw_ctrl_c_first(&sh, true);
    raw_holds = 100;
    type("");
    n_raw_keys = 0;
    fake.in = "  \x03";
    fake.in_len = 3;
    fake.in_pos = 0;
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 1);
    CHECK_EQ(raw_keys_got[0], 0x03);
    raw_holds = 0;
    type("\x11");                            // the step before held: the pass after it
    shell_poll(&sh);
    CHECK(!shell_job_running(&sh));
}

// Where Ctrl-C is an ordinary key (the editor copies with it), everything arrives in its turn.
TEST(ctrl_c_waits_its_turn_in_other_programs) {
    start(&io_drop);
    type("raw\r");
    raw_key_us = 200000;
    n_raw_keys = 0;
    fake.in = "ab\x03";
    fake.in_len = 3;
    fake.in_pos = 0;
    shell_poll(&sh);
    shell_poll(&sh);
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 3);
    CHECK_EQ(raw_keys_got[1], 'b');
    CHECK_EQ(raw_keys_got[2], 0x03);
    raw_key_us = 0;
    type("\x11");
    CHECK(!shell_job_running(&sh));
}

// A step that says so gets no key in the next pass: its work goes first.
TEST(a_raw_step_can_hold_the_keys_for_a_pass) {
    start(&io_plain);
    type("raw\r");
    raw_holds = 2;
    type("");                               // the step holds
    int steps = raw_steps;
    fake.in = "ab";
    fake.in_len = 2;
    fake.in_pos = 0;
    shell_poll(&sh);                        // no key, the step holds again
    CHECK_EQ(n_raw_keys, 0);
    CHECK_EQ(fake.in_pos, 0);
    CHECK_EQ(raw_steps, steps + 1);
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 0);
    shell_poll(&sh);
    CHECK_EQ(n_raw_keys, 2);
    type("\x11");
    CHECK(!shell_job_running(&sh));
}

// Keys waiting for a full-screen program that is ended are not the prompt's.
TEST(keys_held_for_an_ended_program_go_with_it) {
    start(&io_plain);
    type("raw\r");
    type("Fecho hi\r");
    CHECK(sh.ahead.len > 0);
    sh.job.elevated = SHELL_ELEVATED_LEFT;
    clear_out();
    type("");
    type("");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(sh.ahead.len, 0);
    CHECK(strstr(fake.out, "echo") == NULL);
}

TEST(pipe_to_more_drops_input_typed_during_the_job) {
    start(&io_plain);
    paged_calls = 0;
    job_steps = 3;
    job_silent = 1;
    job_partial = false;
    type("job | more\r");
    type("q\r");                                // would quit the pager, or run as a command
    CHECK(sh.ahead.len > 0);                    // kept while the job prints nothing
    CHECK_EQ(gp.starts, 0);
    type("");                                   // the first output: the pager, and that input goes
    CHECK_EQ(gp.starts, 1);
    CHECK_EQ(sh.ahead.len, 0);
    CHECK_EQ(gp.keys, 0);
    type("");
    CHECK(gp.on);
    CHECK_EQ(n_executed, 1);
    type("q");
    CHECK(!gp.on);

    start(&io_plain);                           // typed with the line, the pager started at once
    job_steps = 3;
    type("jobnow | more\rq\r");
    CHECK(gp.on);
    CHECK_EQ(sh.ahead.len, 0);
    type("");
    CHECK_EQ(gp.keys, 0);
    CHECK(gp.on);
    CHECK_EQ(n_executed, 1);
    type("q");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_to_more_lets_a_jobs_question_through) {
    start(&io_plain);
    paged_calls = 0;
    job_steps = 1;
    job_partial = false;
    type("askjob | more\r");                    // a job that asked at once: released now
    CHECK(!sh.job.pipe.pending && sh.job.pipe.buf == NULL);
    CHECK_OUT("askjob | more\nhold on\n");
    clear_out();
    type("");
    CHECK_EQ(paged_calls, 0);
    CHECK_OUT("step 1\nReally? ");               // runs unpiped, then the question's prompt
    type("y\r");

    start(&io_plain);                           // a job that asks on its way: released then
    paged_calls = 0;
    job_steps = 2;
    job_ask_step = 2;
    type("job | more\r");
    CHECK(sh.job.pipe.pending);
    clear_out();
    type("");
    CHECK_OUT("[enter]");                       // step 1, captured, and paged
    type("");                                   // step 2 asks and ends the job: the pager leaves
    CHECK_EQ(paged_calls, 0);
    CHECK(gp.last == SHELL_FED_GONE && !gp.on);
    CHECK(sh.job.pipe.buf == NULL && !piped_now());
    CHECK_OUT("[enter][leave]step 1\nstep 2\nReally? ");
    type("y\r");
    CHECK(strstr(fake.out, "answered <y>") != NULL);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);

    start(&io_plain);                           // ...and runs on: the shell's job again, unpiped
    job_steps = 3;
    job_ask_step = 2;
    type("job | more\r");
    clear_out();
    type("");
    type("");
    CHECK(!gp.on);
    CHECK(shell_job_running(&sh) && !shell_raw_mode(&sh));
    CHECK_OUT("[enter][leave]step 1\nstep 2\n");
    type("");
    CHECK(!shell_job_running(&sh));
    CHECK_OUT("[enter][leave]step 1\nstep 2\nstep 3\nReally? ");
    CHECK_EQ(job_cancels, 0);
    type("n\r");
    CHECK(strstr(fake.out, "answered <n>") != NULL);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    job_ask_step = 0;
}

// The lock is checked on the raw line before it is split (login_gate(), faked above): the
// refusal, not a pipeline, nor a message about the line's quotes or grammar.
TEST(pipe_to_more_on_a_locked_console_runs_plain) {
    start(&io_admin);
    no_tables = true;                           // as shell.c's tables are while locked
    paged_calls = 0;
    type("help | more\r");
    CHECK_EQ(paged_calls, 0);
    CHECK_EQ(n_executed, 0);
    CHECK(strstr(fake.out, "locked: help | more\n") != NULL);
    CHECK(!piped_now());
    type("say don't\r");
    type("x | nosuch\r");
    type("> f\r");
    CHECK_EQ(n_executed, 0);
    CHECK(strstr(fake.out, "locked: say don't\n") != NULL);
    CHECK(strstr(fake.out, "quote") == NULL && strstr(fake.out, "filter") == NULL &&
          strstr(fake.out, "usage") == NULL);
    no_tables = false;
    type("help\r");                             // open again: it runs
    CHECK_EQ(n_executed, 1);
}

TEST(pipe_to_more_holds_the_screen_for_messages) {
    start(&io_plain);
    job_steps = 3;
    job_silent = 1;
    type("job | more\r");
    CHECK(shell_screen_held(&sh));
    clear_out();
    shell_hide_input(&sh);                      // a message wanting the line: nothing to hide
    CHECK_OUT("");
    type("");                                   // still capturing, no pager yet
    CHECK(shell_screen_held(&sh) && !shell_raw_mode(&sh));
    type("");                                   // the pager, the job still running
    CHECK(gp.live);
    CHECK(shell_screen_held(&sh) && shell_raw_mode(&sh));  // raw: the console holds its log lines
    clear_out();
    shell_hide_input(&sh);
    CHECK_OUT("");
    type("q");
    CHECK(!shell_screen_held(&sh));
}

TEST(pipe_to_more_under_the_pager_sizes_output_by_its_sink) {
    start(&io_space);
    fake_space = 100;
    job_steps = 3;
    type("job | more\r");
    type("");                                   // step 1, into the capture
    CHECK_EQ(job_space, 1024);
    CHECK(gp.on);
    type("");                                   // step 2, under the pager: still the capture's
    CHECK_EQ(job_space, 1024);
    CHECK_EQ(gp.space, 100);                    // the pager's frames wait for the channel
    CHECK_EQ(shell_write_space(&sh), 100);      // between the job's steps too
    type("q");
    fake_space = -1;
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_to_more_pages_at_the_end_if_the_pager_cant_start) {
    start(&io_plain);
    gp.refuse = true;
    paged_calls = 0;
    job_steps = 3;
    type("job | more\r");
    type("");
    CHECK_EQ(gp.starts, 1);
    CHECK(strstr(fake.out, "job | more: out of memory\n") != NULL);
    CHECK(sh.job.pipe.pending && shell_job_running(&sh) && !shell_raw_mode(&sh));
    type("");
    CHECK_EQ(gp.starts, 1);                     // not tried again
    type("");                                   // the end: paged as before
    CHECK_EQ(paged_calls, 1);
    CHECK(!strcmp(paged_text, "step 1\nstep 2\nstep 3\n"));
    CHECK(!piped_now());
}

TEST(pipe_to_more_with_filters_pages_as_it_runs) {
    start(&io_plain);
    job_steps = 4;
    type("job | grep -v 3 | more\r");
    type("");
    CHECK(gp.on);
    type("");
    type("");
    type("");
    CHECK(gp.last == SHELL_FED_DONE);
    CHECK(!strcmp(gp.shown, "step 1\nstep 2\nstep 4\n"));
    type("q");

    start(&io_plain);                           // head ends the job silently, the pager stays
    job_steps = 100;
    type("job | head 3 | more\r");
    type("");
    type("");
    type("");
    CHECK(gp.last == SHELL_FED_DONE && gp.on && !gp.stopped);
    CHECK_EQ(job_cancels, 1);
    CHECK_EQ(job_calls, 4);
    CHECK(!strcmp(gp.shown, "step 1\nstep 2\nstep 3\n"));
    CHECK(strstr(fake.out, "^C") == NULL);
    type("q");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_to_more_on_a_command_that_ends_the_session) {
    start(&io_plain);
    paged_calls = 0;
    type("bye | more\r");
    CHECK_EQ(paged_calls, 0);
    CHECK(sh.job.pipe.buf == NULL);
    CHECK(strstr(fake.out, "no output") == NULL);   // nothing said into a closed session
}

TEST(pipe_to_more_ends_with_the_session) {
    start(&io_plain);
    paged_calls = 0;
    job_steps = 5;
    type("job | more\r");
    shell_end(&sh);
    CHECK(sh.job.pipe.buf == NULL);
    CHECK_EQ(paged_calls, 0);

    start(&io_plain);                           // under the pager: both go, the job first
    job_steps = 100;
    type("job | more\r");
    type("");
    type("");
    clear_out();
    shell_end(&sh);
    CHECK_EQ(job_cancels, 1);
    CHECK(!gp.on && !shell_job_running(&sh));
    CHECK(!piped_now());
    CHECK_OUT("");                              // nothing said into a closed session
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);

    start(&io_plain);                           // after a stop: the pager's text goes
    job_steps = 100;
    type("job | more\r");
    type("");
    type("\x03");
    CHECK(gp.owned);
    shell_end(&sh);
    CHECK(!gp.on);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// --- filters: `| grep`, `| head`, `| tail`, `| wc` --------------------------------------------

TEST(pipe_to_tee_writes_the_file_and_shows_the_output) {
    start(&io_crlf);
    type("cmd | tee /f\r");
    CHECK(!strcmp(executed[0], "cmd"));         // the command runs without the stage
    CHECK_OUT("cmd | tee /f\r\n<cmd>\r\nsos> ");
    CHECK(!strcmp(tee_card, "<cmd>\n"));        // the file has the raw bytes
    CHECK(!strcmp(tee_path, "/f") && !tee_append && !tee_open_now);
    CHECK(tee_shell == &sh);                    // opened as the line's shell (files_cred())
    CHECK(!piped_now());
    clear_out();
    type("cmd | tee -a /f | grep -v cm\r");     // after tee, a filter still filters
    CHECK_OUT("cmd | tee -a /f | grep -v cm\r\nsos> ");
    CHECK(!strcmp(tee_card, "<cmd>\n<cmd>\n") && tee_append);

    start(&io_plain);
    strcpy(sh.cwd, "/docs");                    // relative paths: the stub resolves them
    type("cmd | tee x\r");
    CHECK(!strcmp(tee_path, "/docs/x"));
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_to_tee_then_more_pages_what_it_wrote) {
    start(&io_plain);
    paged_calls = 0;
    type("cmd | tee /f | more\r");
    CHECK_OUT("cmd | tee /f | more\nsos> ");    // nothing on screen: it is in the pager
    CHECK_EQ(paged_calls, 1);
    CHECK(!strcmp(paged_text, "<cmd>\n"));
    CHECK(!strcmp(tee_card, "<cmd>\n"));
    CHECK(!tee_open_now);
    start(&io_plain);                           // a job: the file grows as the pager steps it
    job_steps = 3;
    type("job | tee /j | more\r");
    type("");
    type("");
    type("");
    CHECK(!strcmp(tee_card, "step 1\nstep 2\nstep 3\n"));
    type("q");
    CHECK(!tee_open_now);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// A full capture (32 KB) with a tee before the pager doesn't end the command: the file gets the
// whole stream and only the capture stops, with its note (found on dev-1, #364 §7).
TEST(pipe_to_tee_then_more_full_capture_drains_into_the_file) {
    start(&io_plain);
    type("src 50000 | tee /j | more\r");
    for (int i = 0; i < 600 && (!gp.on || gp.live); i++)    // until the command has ended
        type("");
    CHECK_EQ(src_cancels, 0);
    CHECK_EQ(src_made, 50000);
    CHECK_EQ(tee_len, 50000);
    CHECK(pattern_ok(tee_card, tee_len));
    CHECK(strstr(gp.shown, "[output cut here: the pager takes 32 KB at most]") != NULL);
    type("q");
    CHECK(!gp.on);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// The same in a chain: the tee sits between two commands, the pager after the last (found on
// dev-1: the line never ended).
TEST(chain_q_drains_into_an_earlier_file) {
    start(&io_plain);
    type("srcmsg 20000 | tee /j | rd | more\r");
    type("");                                   // the message: the pager starts on it
    type("");
    CHECK(gp.live);
    type("q");
    CHECK(!gp.on);
    for (int i = 0; i < 400 && shell_job_running(&sh); i++)
        type("");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(src_cancels, 0);
    CHECK_EQ(tee_len, 20000);
    CHECK(sh.job.chain == NULL && !piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// q in the pager with a tee before it: the command runs on to its end into the file, as the
// shell's job; nothing more reaches the screen, and no note (#364 §7, the user's decision).
TEST(pipe_to_tee_then_more_q_drains_into_the_file) {
    start(&io_plain);
    job_steps = 6;
    type("job | tee /j | more\r");
    type("");                                   // step 1: the pager takes over
    type("");                                   // step 2
    CHECK(gp.live);
    clear_out();
    type("q");                                  // leaves; the job isn't cancelled
    CHECK(!gp.on);
    CHECK_EQ(job_cancels, 0);
    CHECK(strstr(fake.out, "writing the rest into the file; Ctrl-C stops\n") != NULL);
    CHECK(shell_job_running(&sh));
    for (int i = 0; i < 10 && shell_job_running(&sh); i++)
        type("");
    CHECK(!shell_job_running(&sh));
    CHECK(!strcmp(tee_card, "step 1\nstep 2\nstep 3\nstep 4\nstep 5\nstep 6\n"));
    CHECK(strstr(fake.out, "step 3") == NULL);  // nothing past the tee on the screen
    CHECK(strstr(fake.out, "incomplete") == NULL);
    CHECK(strstr(fake.out, "sos> ") != NULL);
    CHECK(!tee_open_now && !piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);

    start(&io_plain);                           // Ctrl-C while it drains: stopped, with the note
    job_steps = 100;
    type("job | tee /j | more\r");
    type("");
    type("");
    type("q");
    type("");
    type("\x03");
    CHECK_EQ(job_cancels, 1);
    CHECK(strstr(fake.out, "/j: incomplete, ") != NULL);
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);

    start(&io_plain);                           // no file stage: q stops it as before
    job_steps = 100;
    type("job | more\r");
    type("");
    type("");
    type("q");
    CHECK_EQ(job_cancels, 1);
    CHECK(!shell_job_running(&sh));
}

TEST(pipe_to_tee_refused_runs_nothing) {
    start(&io_plain);
    tee_refuse = true;
    type("cmd | tee /certs/x\r");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("cmd | tee /certs/x\ntee: /certs/x: not allowed to change this path (needs root)\nsos> ");
    clear_out();
    tee_refuse = false;
    type("cmd | tee\r");
    CHECK_OUT("cmd | tee\nusage: <command> | tee [-a] <path>\nsos> ");
    CHECK_EQ(n_executed, 0);
}

TEST(pipe_to_tee_write_error_ends_the_job_once) {
    start(&io_plain);
    job_steps = 100;
    tee_full_at = 10;                           // "step 1\n" fits, the second line doesn't
    type("job | tee /f\r");
    for (int i = 0; i < 4; i++)
        type("");
    CHECK(strstr(fake.out, "tee: /f: card full\n") != NULL);
    CHECK(strstr(strstr(fake.out, "card full") + 1, "card full") == NULL);     // once
    CHECK_EQ(job_cancels, 1);
    CHECK(job_calls <= 3);
    CHECK(!tee_open_now && !piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_to_tee_cancelled_by_ctrl_c_leaves_the_partial_file) {
    start(&io_plain);
    job_steps = 100;
    type("job | tee /f\r");
    type("");
    type("");
    type("\x03");
    CHECK(!strncmp(tee_card, "step 1\n", 7));
    CHECK(!tee_open_now && !piped_now());
}

// --- waits for jobs (wake-on-event.md §3.4) --------------------------------------------------

static void idle(int passes);

// A foreground job that waits for a time isn't stepped before it; then it is, once.
TEST(wait_until_holds_a_foreground_job_until_its_time) {
    start(&io_plain);
    pass_us = 5000;                             // the loop's passes, 5 ms apart
    nap_reset(4);
    type("nap 100\r");
    idle(1);                                    // its first step: wait 100 ms
    CHECK_EQ(nap_steps, 1);
    idle(18);                                   // 90 ms on: still held
    CHECK_EQ(nap_steps, 1);
    idle(3);
    CHECK_EQ(nap_steps, 2);                     // stepped at its time, and waits again
    idle(5);
    CHECK_EQ(nap_steps, 2);
    type("\x03");
    CHECK_EQ(nap_cancels, 1);
    CHECK(!sh.job.fn);
}

// Nothing behind it in the same input runs, as nothing after `exit` does on Linux.
TEST(no_line_runs_after_a_logout) {
    start(&io_plain);
    feed("logout\rsecond\rthird\r");
    CHECK_EQ(fake.logouts, 1);
    CHECK_EQ(n_executed, 0);                    // (`logout` itself isn't counted here)
    start(&io_plain);
    feed("\x04" "second\r");
    CHECK_EQ(fake.logouts, 1);
    CHECK_EQ(n_executed, 0);
    start(&io_plain);                           // typed ahead of a job's end
    job_steps = 2;
    type("job\rlogout\rsecond\rthird\r");
    idle(8);
    CHECK_EQ(fake.logouts, 1);
    CHECK(n_executed == 1 && !strcmp(executed[0], "job"));
}

// Ctrl-C ends the wait at once, as input does; typeahead doesn't (the job doesn't read it).
TEST(ctrl_c_ends_a_wait_and_typeahead_does_not) {
    start(&io_plain);
    pass_us = 5000;
    nap_reset(100);
    type("nap 10000\r");
    idle(1);
    CHECK_EQ(nap_steps, 1);
    type("ls");                                 // kept for the prompt: no step
    CHECK_EQ(nap_steps, 1);
    type("\x03");                               // the cancel step, 10 s early
    CHECK_EQ(nap_cancels, 1);
    CHECK(!sh.job.fn);
}

// Ready beats a wait made in the same step: stepped every pass.
TEST(ready_beats_a_wait) {
    start(&io_plain);
    pass_us = 5000;
    nap_reset(6);
    type("napr\r");
    idle(8);
    CHECK_EQ(nap_steps, 6);
    CHECK(!sh.job.fn);
}

// An event wait ends with a wake of its class taken by a later pass, not one of another class,
// and at its deadline at the latest (decision 2, decision 7).
TEST(event_wait_ends_on_its_class_or_its_deadline) {
    start(&io_plain);
    pass_us = 5000;
    nap_reset(100);
    (void)loop_pass_begin();
    type("napev\r");
    idle(1);
    CHECK_EQ(nap_steps, 1);
    loop_wake(WAKE_CONSOLE);                    // another class
    (void)loop_pass_begin();
    idle(2);
    CHECK_EQ(nap_steps, 1);
    loop_wake(WAKE_CORE1);                      // came during the step's pass: the next takes it
    idle(1);
    CHECK_EQ(nap_steps, 1);                     // not taken yet
    (void)loop_pass_begin();
    idle(1);
    CHECK_EQ(nap_steps, 2);                     // ended, and it waits again
    (void)loop_pass_begin();
    idle(150);                                  // 750 ms: no wake
    CHECK_EQ(nap_steps, 2);
    idle(60);                                   // past its 1 s
    CHECK_EQ(nap_steps, 3);
    type("\x03");
    CHECK_EQ(nap_cancels, 1);
}

// A waiting background job takes no turn: the busy one beside it gets every pass.
TEST(waiting_background_jobs_take_no_turns) {
    start(&io_plain);
    pass_us = 5000;
    nap_reset(1000);
    type("nap 500 &\r");
    type("nap 500 &\r");
    idle(2);                                    // each has had its first step: both wait
    int naps = nap_steps;
    CHECK_EQ(naps, 2);
    job_steps = 40;
    job_silent = 1000;
    job_calls = 0;
    type("job &\r");
    idle(40);                                   // 200 ms: the naps are held throughout
    CHECK_EQ(nap_steps, naps);
    CHECK_EQ(job_calls, 40);                    // one step a pass
    idle(70);                                   // past 500 ms: each nap steps once more
    CHECK_EQ(nap_steps, naps + 2);
    shell_end(&sh);
    CHECK_EQ(nap_cancels, 2);                   // the session's end cancels them, waits or not
    job_silent = 0;
}

// `kill` gets its cancel step to a waiting background job.
TEST(kill_ends_a_waiting_background_job) {
    start(&io_plain);
    pass_us = 5000;
    nap_reset(1000);
    type("nap 10000 &\r");
    idle(2);
    type("kill %1\r");
    CHECK_EQ(nap_cancels, 1);
    idle(2);
    shell_end(&sh);
}

// A pipeline waits while every command waits: one reading an empty ring waits on its writer.
// One whose writer has work runs every pass.
TEST(a_line_waits_only_while_every_command_waits) {
    start(&io_plain);
    pass_us = 5000;
    nap_reset(1000);
    type("nap 100 | rd\r");
    idle(2);
    CHECK(sh.job.chain != NULL);
    int naps = nap_steps;
    CHECK(sh.job.wait.at != 0);                 // the line waits as nap does
    idle(15);
    CHECK_EQ(nap_steps, naps);
    idle(10);
    CHECK_EQ(nap_steps, naps + 1);
    type("\x03");
    CHECK(!sh.job.fn);
    // A reader that doesn't ask its ring for input (as Lua serving core 1 doesn't) isn't held by
    // its writer's wait: the line is stepped every pass, as before.
    start(&io_plain);
    pass_us = 5000;
    nap_reset(1000);
    type("nap 100 | rdstuck\r");
    idle(2);
    CHECK(sh.job.chain != NULL);
    CHECK_EQ(sh.job.wait.at, 0);
    type("\x03");
    CHECK(!sh.job.fn);
    // Nor is one offered no room for its output: held for room, it is stepped every pass (room
    // waits are phase 3's). With room, the same reader waits on its writer.
    for (int room = 0; room < 2; room++) {
        start(&io_space);
        fake_space = room ? 4096 : 0;
        pass_us = 5000;
        nap_reset(1000);
        type("nap 100 | rdroom\r");
        idle(2);
        CHECK(sh.job.chain != NULL);
        CHECK(room ? sh.job.wait.at != 0 : sh.job.wait.at == 0);
        type("\x03");
        CHECK(!sh.job.fn);
    }
    fake_space = -1;
    start(&io_plain);
    type("src 20000 | rd\r");
    for (int i = 0; i < 200 && sh.job.fn; i++) {
        CHECK_EQ(sh.job.wait.at, 0);            // never a wait
        type("");
    }
    CHECK_EQ(rd_len, 20000);
}

// A script's line passes its wait on to the script, in the foreground and the background.
TEST(a_scripts_line_waits_as_the_script) {
    for (int bg = 0; bg < 2; bg++) {
        start(&io_plain);
        pass_us = 5000;
        ff_reset();
        ff_put("/s", "nap 100\n");
        nap_reset(3);
        if (bg)
            type("sh /s &\r");
        else
            type("sh /s\r");
        for (int i = 0; i < 10 && !nap_steps; i++)
            idle(1);
        CHECK_EQ(nap_steps, 1);
        idle(15);                               // 75 ms
        CHECK_EQ(nap_steps, 1);
        idle(10);
        CHECK_EQ(nap_steps, 2);
        idle(25);
        CHECK_EQ(nap_steps, 3);                 // the line ended
        idle(5);
        CHECK(!sh.job.fn && !bg_at(&sh, 0)->job.fn);
        shell_end(&sh);
    }
}

// A raw-mode job: every key ends its wait.
TEST(a_key_ends_a_raw_jobs_wait) {
    start(&io_plain);
    pass_us = 5000;
    nap_reset(100);
    type("rawnap\r");
    idle(1);
    CHECK_EQ(nap_steps, 1);
    idle(5);
    CHECK_EQ(nap_steps, 1);
    type("x");
    CHECK_EQ(rawnap_keys, 1);
    CHECK_EQ(nap_steps, 2);
    shell_raw_key(&sh, KEY_RESIZED);            // a resize, delivered from outside
    idle(1);
    CHECK_EQ(nap_steps, 3);
    shell_end(&sh);
}

// A background line with a file stage waits half a second at most: its tick (the file's sync)
// runs only in its steps.
TEST(a_waiting_line_with_a_file_still_ticks) {
    start(&io_plain);
    pass_us = 5000;
    nap_reset(1000);
    type("nap 10000 > /f &\r");
    idle(2);
    CHECK(bg_at(&sh, 0)->job.fn != NULL);
    uint64_t at = bg_at(&sh, 0)->job.wait.at;
    CHECK(at != 0 && at <= fake_now_us + 500000);
    int naps = nap_steps;
    idle(90);                                   // 450 ms: still held
    CHECK_EQ(nap_steps, naps);
    idle(20);                                   // past 500 ms: stepped (and ticked), not at 10 s
    CHECK_EQ(nap_steps, naps + 1);
    shell_end(&sh);
}

// Phase 3: a job's next step tells the loop when it is due. A job that said nothing is due within
// 5 ms (the old sleep); a waiting one at its time; a new one at once.
TEST(a_jobs_next_step_is_the_loops_due_time) {
    start(&io_plain);
    pass_us = 0;
    fake_now_us = 1000000;
    job_steps = 3;
    job_silent = 1000;
    (void)loop_pass_begin();
    type("job\r");
    CHECK_EQ(loop_due_at(), 0);                 // its first step: the next pass
    (void)loop_pass_begin();
    feed("");                                   // a step that says nothing
    CHECK_EQ(loop_due_at(), fake_now_us + 5000);
    for (int i = 0; i < 10 && sh.job.fn; i++)
        type("");
    job_silent = 0;
    nap_reset(3);
    type("nap 100\r");
    (void)loop_pass_begin();
    feed("");
    CHECK_EQ(loop_due_at(), fake_now_us + 100000);
    (void)loop_pass_begin();
    feed("");                                   // held: still its time
    CHECK_EQ(loop_due_at(), fake_now_us + 100000);
    type("\x03");
}

// Room on an SSH channel comes with its room class: a job short of room waits for it, not for
// input, and for 1 s at the latest.
TEST(a_job_short_of_room_waits_for_its_channels_room_wake) {
    start(&io_room);
    pass_us = 5000;
    fake_space = 0;
    (void)loop_pass_begin();
    type("roomjob\r");
    idle(1);
    CHECK_EQ(room_steps, 1);
    CHECK_EQ(sh.job.wait.on, WAKE_SSH_ROOM(0));
    idle(10);
    CHECK_EQ(room_steps, 1);                    // held
    loop_wake(WAKE_SSH_IN(0));                  // input is not room
    (void)loop_pass_begin();
    idle(2);
    CHECK_EQ(room_steps, 1);
    loop_wake(WAKE_SSH_ROOM(0));
    (void)loop_pass_begin();
    idle(1);
    CHECK_EQ(room_steps, 2);                    // woken: still no room, waits again
    idle(210);                                  // past 1 s without a wake
    CHECK_EQ(room_steps, 3);
    fake_space = 1000;
    loop_wake(WAKE_SSH_ROOM(0));
    (void)loop_pass_begin();
    idle(1);
    CHECK_EQ(room_steps, 4);
    CHECK(!sh.job.fn);
    fake_space = -1;
}

// A channel with no room wake (the console) waits SHELL_ROOM_WAIT_US.
TEST(a_job_short_of_room_without_a_room_wake_waits_a_short_time) {
    start(&io_space);
    pass_us = 500;
    fake_space = 0;
    type("roomjob\r");
    idle(1);
    CHECK_EQ(room_steps, 1);
    CHECK_EQ(sh.job.wait.on, 0u);
    CHECK(sh.job.wait.at <= fake_now_us + SHELL_ROOM_WAIT_US);
    idle(1);
    CHECK_EQ(room_steps, 1);                    // 0.5 ms on: held
    idle(2);
    CHECK_EQ(room_steps, 2);                    // past 1 ms
    type("\x03");
    fake_space = -1;
}

// --- lines of several commands (docs/design/binary-pipes.md) -------------------------------

// Step the line until it ends (at most `max` passes).
static void run_out(int max) {
    for (int i = 0; i < max && sh.job.fn; i++)
        type("");
}

TEST(chain_passes_the_bytes_exactly_and_paces_the_writer) {
    start(&io_space);
    fake_space = 100;                       // a slow terminal: the ring, not it, paces src
    type("src 20000 | rd\r");
    CHECK(sh.job.chain != NULL && sh.job.fn != NULL);
    run_out(200);
    CHECK_EQ(rd_len, 20000);
    CHECK(pattern_ok(rd_got, rd_len));
    CHECK(src_steps > 20000 / 700);         // held back by the ring's room at times
    CHECK_OUT("src 20000 | rd\nrd: 20000 bytes\nsos> ");
    CHECK(sh.job.chain == NULL && !sh.job.fn && !piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// wake-on-event.md §3.1: passes after which the loop skips its sleep, stepping the line until it
// ends or `max` passes, as the main loop takes the flag.
static int chain_hurries(int max) {
    (void)hurry_take();
    int n = 0;
    for (int i = 0; i < max && sh.job.fn; i++) {
        type("");
        n += hurry_take();
    }
    return n;
}

// A reader that keeps up: its writer always has room, and nothing hurries the line.
TEST(chain_with_room_to_spare_sleeps_between_passes) {
    start(&io_space);
    fake_space = 100000;
    type("src 20000 | rd\r");
    CHECK_EQ(chain_hurries(200), 0);
    CHECK_EQ(rd_len, 20000);
}

// A reader slower than its writer: once the writer is offered under half the ring, every step in
// which the reader drains it hurries, so the writer's room comes back without a sleep.
TEST(chain_reader_draining_a_short_ring_hurries) {
    start(&io_space);
    fake_space = 100000;
    type("src 40000 | rdslow\r");
    int hurried = chain_hurries(400);
    CHECK(!sh.job.fn);
    CHECK_EQ(rd_len, 40000);
    CHECK(hurried > 0);
    // Not before the ring passed half full: the writer runs about 57 steps (700 bytes each), and
    // gains 100 bytes a step on the reader, so about 20 of them come first.
    CHECK(hurried < 45);
}

// A reader that takes nothing: the writer's ring stays full, and with no bytes moved the line
// doesn't hurry, however short the writer's room.
TEST(chain_with_a_stuck_reader_does_not_hurry) {
    start(&io_space);
    fake_space = 100000;
    type("src 40000 | rdstuck\r");
    CHECK_EQ(chain_hurries(50), 0);
    CHECK(sh.job.fn != NULL);
    type("\x03");
    CHECK(!sh.job.fn);
}

// A producer that isn't a job writes everything at once: the ring takes it (up to 32 KB).
TEST(chain_takes_a_command_that_is_not_a_job) {
    start(&io_plain);
    type("sync 9000 | rd\r");
    run_out(50);
    CHECK_EQ(rd_len, 9000);
    CHECK(pattern_ok(rd_got, rd_len));
    CHECK_OUT("sync 9000 | rd\nrd: 9000 bytes\nsos> ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// Past 32 KB it isn't cut silently: the writer fails. It failed at its start (it isn't a job),
// so the reader is stopped without reading a byte, as for any producer that fails to start.
TEST(chain_ring_over_32_kb_is_a_failure) {
    start(&io_plain);
    rd_len = 0;
    type("sync 40000 | rd\r");
    run_out(50);
    CHECK_OUT("sync 40000 | rd\nsync: output over 32 KB for a pipe\nsos> ");
    CHECK_EQ(rd_len, 0);
    CHECK_EQ(rd_cancels, 1);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// Messages go to the terminal, never into the next command's input.
TEST(chain_messages_skip_the_pipe) {
    start(&io_plain);
    type("srcsay | rd\r");
    run_out(10);
    CHECK_EQ(rd_len, 10);
    CHECK(!memcmp(rd_got, "data1data2", 10));
    CHECK_OUT("srcsay | rd\nsrcsay: a message\nrd: 10 bytes\nsos> ");
}

TEST(chain_writer_failure_reaches_the_reader) {
    start(&io_plain);
    type("srcfail | rd\r");
    run_out(10);
    CHECK_EQ(rd_len, 500);                  // what came before the failure
    CHECK_OUT("srcfail | rd\nsrcfail: broke\nrd: input failed\nsos> ");
    CHECK_EQ(src_cancels, 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// The last command with the whole screen: its job is the shell's, and steps the others.
TEST(chain_goes_on_beside_a_screen) {
    start(&io_plain);
    scr_reads = 0;
    type("src 20000 | rdscreen\r");
    run_out(60);
    CHECK(scr.open && shell_raw_mode(&sh) && !shell_output_piped(&sh));
    CHECK(src_made >= 4096 && src_made < 20000);        // the pipe is full, and nobody reads
    CHECK(scr.ready && scr.due != UINT64_MAX);
    size_t made = src_made;
    run_out(20);
    CHECK_EQ(src_made, made);
    scr_reads = 700;
    run_out(200);
    CHECK_EQ(scr.len, 20000);
    CHECK(pattern_ok(scr.got, scr.len));
    CHECK(scr.end == SHELL_IN_END && scr.due == UINT64_MAX);    // nothing to wait for but keys
    CHECK(scr.open && scr.ready);                       // its end is there for good
    type("q");
    run_out(5);
    CHECK_OUT("src 20000 | rdscreen\n[on][off]scr: 20000 bytes\nsos> ");
    CHECK(!sh.job.fn && !sh.job.chain && src_cancels == 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(chain_screen_that_ends_first_stops_the_writer_quietly) {
    start(&io_plain);
    scr_reads = 100;
    type("src 100000 | rdscreen\r");
    run_out(10);
    CHECK(scr.open);
    type("q");
    run_out(5);
    CHECK_EQ(src_cancels, 1);
    CHECK(strstr(fake.out, "[off]scr: ") && !strstr(fake.out, "src: "));
    CHECK(!sh.job.fn && !sh.job.chain);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// ... but for a file, which gets all of it.
TEST(chain_screen_that_ends_first_leaves_a_whole_file) {
    start(&io_plain);
    scr_reads = 100;
    type("src 20000 | tee /f | rdscreen\r");
    run_out(10);
    CHECK(scr.open && tee_len < 20000);
    type("q");
    run_out(200);
    CHECK_EQ(src_cancels, 0);
    CHECK_EQ(tee_len, 20000);
    CHECK(pattern_ok(tee_card, tee_len) && !tee_open_now);
    CHECK(!strstr(fake.out, "incomplete"));
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// ... unless it was stopped or crashed: as any command that fails, it cuts the line, and the file says so (§6).
TEST(chain_screen_that_is_stopped_cuts_the_file) {
    start(&io_plain);
    scr_reads = 100;
    type("src 20000 | tee /f | rdscreen\r");
    run_out(10);
    CHECK(scr.open);
    type("k");
    run_out(200);
    CHECK_EQ(src_cancels, 1);
    CHECK(tee_len < 20000 && !tee_open_now);
    CHECK(strstr(fake.out, "[off]scr: stopped\n") && strstr(fake.out, "/f: incomplete, "));
    CHECK(!strstr(fake.out, "src: ") && !sh.job.fn && !sh.job.chain);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// What the others say meanwhile would be in the middle of the screen: it comes after it.
TEST(chain_messages_wait_for_the_screen_to_go) {
    start(&io_plain);
    scr_reads = 4096;
    type("srcsay | rdscreen\r");
    run_out(20);
    CHECK_EQ(scr.len, 10);
    CHECK_OUT("srcsay | rdscreen\nsrcsay: a message\n[on]");       // said before it opened
    type("q");
    run_out(5);
    clear_out();
    type("srcfail | rdscreen\r");
    run_out(20);
    CHECK_EQ(scr.end, SHELL_IN_FAILED);
    CHECK_EQ(scr.len, 500);
    type("q");
    run_out(5);
    CHECK(strstr(fake.out, "srcfail: broke\n"));
    clear_out();
    type("nap 30 | srclate | rdscreen\r");
    run_out(40);
    CHECK(scr.open && !strstr(fake.out, "late 0"));
    type("q");
    run_out(5);
    char *off = strstr(fake.out, "[off]");
    CHECK(off && strstr(off, "srclate: late 0\n") && strstr(off, "srclate: late 10\n"));
    CHECK(off && strstr(off, "(there were more messages than are kept while a screen is open)\n"));
    CHECK(!strstr(fake.out, "late 99"));
    clear_out();
    late_parts = true;
    type("nap 30 | srclate | rdscreen\r");
    run_out(40);
    type("q");
    run_out(5);
    late_parts = false;
    off = strstr(fake.out, "[off]part 0, ");
    CHECK(off && strstr(off, "no end, \n(there were more messages"));
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// The key that ends the program ends the line, and so does the session's end.
TEST(chain_with_a_screen_is_ended_whole) {
    for (int session = 0; session < 2; session++) {
        start(&io_plain);
        scr_reads = 100;
        type("src 100000 | rdscreen\r");
        run_out(10);
        CHECK(scr.open);
        if (session)
            shell_end(&sh);
        else
            type("\x1c");
        run_out(3);
        CHECK_EQ(src_cancels, 1);
        CHECK(scr.cancelled && !sh.job.fn && !sh.job.chain);
        CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    }
}

// Closed and opened again, it reads on where it was.
TEST(chain_screen_twice) {
    start(&io_plain);
    scr_reads = 700;
    type("src 20000 | rdscreen\r");
    run_out(5);
    size_t had = scr.len;
    CHECK(scr.open && had && had < 20000);
    type("o");
    run_out(200);
    CHECK_EQ(scr.opens, 2);
    CHECK_EQ(scr.len, 20000);
    CHECK(pattern_ok(scr.got, scr.len));
    type("q");
    run_out(5);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// A reader that ends first stops the writer without a word (the SIGPIPE).
TEST(chain_reader_ending_early_stops_the_writer_quietly) {
    start(&io_plain);
    type("src 100000 | rdq\r");
    run_out(10);
    CHECK_EQ(src_cancels, 1);
    CHECK(src_made < 100000);
    CHECK_OUT("src 100000 | rdq\nrdq: enough\nsos> ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// ... unless a file stage sits between them: the file gets the whole stream.
TEST(chain_reader_ending_early_drains_into_a_file_before_it) {
    start(&io_plain);
    type("src 20000 | tee /f | rdq\r");
    run_out(200);
    CHECK_EQ(src_cancels, 0);
    CHECK_EQ(src_made, 20000);
    CHECK_EQ(tee_len, 20000);
    CHECK(pattern_ok(tee_card, tee_len));
    CHECK(!tee_open_now);
    CHECK_OUT("src 20000 | tee /f | rdq\nrdq: enough\nsos> ");    // no note: the file is whole
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// head at the end of the line, a tee between two commands before it: the file still gets the
// whole stream (binary-pipes.md §6), and no note.
TEST(chain_head_at_the_end_drains_into_an_earlier_file) {
    start(&io_plain);
    type("src 20000 | tee /f | rdecho | head 1\r");
    run_out(200);
    CHECK_EQ(src_cancels, 0);
    CHECK_EQ(src_made, 20000);
    CHECK_EQ(tee_len, 20000);
    CHECK(pattern_ok(tee_card, tee_len));
    CHECK_EQ(rd_len, 20000);                // the reader ran on, its output dropped
    CHECK(!strncmp(fake.out, "src 20000 | tee /f | rdecho | head 1\ngot ", 41));
    CHECK(strstr(fake.out, "incomplete") == NULL);
    CHECK(strstr(strstr(fake.out, "got ") + 1, "got ") == NULL);    // one line shown
    CHECK(!sh.job.fn && sh.job.chain == NULL && !piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    clear_out();
    job_steps = 20;                         // and a later line's head still ends its job
    type("job | head 2\r");
    run_out(40);
    CHECK_EQ(job_cancels, 1);
    CHECK_OUT("job | head 2\nstep 1\nstep 2\nsos> ");
}

// The shell's own refusals while a chain starts come after the line's `>` file is set up: they
// are messages, so the file never gets them (#364 §6).
TEST(chain_refusals_stay_out_of_the_file) {
    start(&io_plain);
    tee_len = 0;
    tee_card[0] = '\0';
    type("nosuch | rd > /f\r");
    CHECK(strstr(fake.out, "nosuch: unknown command (try 'help')\n") != NULL);
    CHECK(strstr(tee_card, "unknown") == NULL);
    CHECK(!sh.job.fn && sh.job.chain == NULL);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// A producer that refuses at its start: the reader is stopped without a word, as the line has
// done nothing; a producer that isn't a job and succeeded feeds it as usual.
TEST(chain_refused_producer_stops_the_reader_quietly) {
    start(&io_plain);
    type("srcno | rd\r");
    CHECK_OUT("srcno | rd\nsrcno: refused\nsos> ");
    CHECK_EQ(rd_cancels, 1);
    CHECK(!sh.job.fn && sh.job.chain == NULL);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// The readers start first; one that refuses means nothing ran.
TEST(chain_refused_reader_runs_nothing) {
    start(&io_plain);
    n_executed = 0;
    type("src 100 | rdno\r");
    CHECK_OUT("src 100 | rdno\nrdno: refused\nsos> ");
    CHECK_EQ(n_executed, 1);                // src never started
    CHECK(sh.job.chain == NULL && !sh.job.fn);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(chain_only_readers_follow_a_pipe) {
    start(&io_plain);
    type("src 100 | ls\r");
    CHECK_OUT("src 100 | ls\nls: doesn't read a pipe\nsos> ");
    CHECK(!sh.job.fn);
    clear_out();
    type("src 1 | rd | rd | rd\r");
    CHECK_OUT("src 1 | rd | rd | rd\nrd: 3 commands in a line at most\nsos> ");
    clear_out();
    type("src 1 | more | rd\r");
    CHECK_OUT("src 1 | more | rd\nmore: only at the end of the line\nsos> ");
    clear_out();
    type("rd\r");                           // no pipe in: the usage, never the keyboard
    CHECK_OUT("rd\nusage: <command> | rd\nsos> ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// The last command's output goes through the filters typed after it.
TEST(chain_last_command_feeds_the_filters) {
    start(&io_plain);
    type("src 3000 | rd | wc\r");
    run_out(50);
    CHECK_OUT("src 3000 | rd | wc\n1 3 15\nsos> ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(chain_ctrl_c_stops_every_command) {
    start(&io_plain);
    type("src 100000 | rd\r");
    type("");
    type("\x03");
    CHECK(!sh.job.fn && sh.job.chain == NULL);
    CHECK_EQ(src_cancels, 1);
    CHECK_EQ(rd_cancels, 1);
    CHECK(strstr(fake.out, "^C\nsrc: stopped\n") != NULL);   // said: it's no SIGPIPE
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// `| more` after several commands: the pager steps the whole line, and a message from a command
// before the last lands in the pager's text, not in the next command's input.
TEST(chain_pages_with_more) {
    start(&io_plain);
    type("srcsay | rd | more\r");
    run_out(20);
    CHECK_EQ(rd_len, 10);
    CHECK(!memcmp(rd_got, "data1data2", 10));
    CHECK(gp.on);
    CHECK(strstr(gp.shown, "srcsay: a message\n") != NULL);
    CHECK(strstr(gp.shown, "rd: 10 bytes\n") != NULL);
    type("q");
    CHECK(!gp.on && !shell_job_running(&sh) && sh.job.chain == NULL);
    clear_out();
    type("srcmsg 50000 | rd | more\r");    // q while it runs: every command ends, quietly
    type("");                               // the message: the pager starts on it
    type("");
    CHECK(gp.live);
    CHECK(!strcmp(gp.shown, "src: going\n"));
    type("q");
    CHECK(!gp.on && !shell_job_running(&sh) && sh.job.chain == NULL);
    CHECK_EQ(src_cancels, 1);
    CHECK_EQ(rd_cancels, 1);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// A failed line says that its `>` file is incomplete; a whole one says nothing.
TEST(failed_line_says_its_file_is_incomplete) {
    start(&io_plain);
    type("srcfail > /f\r");
    run_out(10);
    CHECK_EQ(tee_len, 500);
    CHECK(strstr(fake.out, "srcfail: broke\n/f: incomplete, 500 bytes written (the line was stopped)\n") != NULL);
    clear_out();
    type("src 900 > /f\r");
    run_out(10);
    CHECK_OUT("src 900 > /f\nsos> ");
    clear_out();
    type("src 100000 > /f\r");              // Ctrl-C: the same note, after the ^C
    type("");
    type("\x03");
    CHECK(strstr(fake.out, "^C\n/f: incomplete, ") != NULL);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// A failed line without stages of its own (`srcfail | rd`) leaves nothing behind: a later line's
// tee doesn't call its whole file incomplete (found on dev-1).
TEST(a_failure_does_not_linger_into_the_next_line) {
    start(&io_plain);
    type("srcfail | rd\r");
    run_out(10);
    CHECK(strstr(fake.out, "rd: input failed\n") != NULL);
    clear_out();
    job_steps = 3;
    type("job | tee /f | head 2\r");
    run_out(10);
    CHECK_OUT("job | tee /f | head 2\nstep 1\nstep 2\nsos> ");
    CHECK(strstr(tee_card, "step 3\n") != NULL);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// head after a tee doesn't cut the file: the stream goes on to the end (binary-pipes.md §6).
TEST(head_after_tee_drains_into_the_file) {
    start(&io_plain);
    job_steps = 20;
    type("job | tee /f | head 2\r");
    run_out(40);
    CHECK_EQ(job_calls, 20);
    CHECK_EQ(job_cancels, 0);
    CHECK(strstr(tee_card, "step 20\n") != NULL);
    CHECK_OUT("job | tee /f | head 2\nstep 1\nstep 2\nsos> ");
    clear_out();
    type("job | head 2 > /f\r");            // head before the file: a normal end, no note
    run_out(40);
    CHECK_EQ(job_cancels, 1);
    CHECK(!strcmp(tee_card, "step 1\nstep 2\n"));
    CHECK_OUT("job | head 2 > /f\nsos> ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(output_piped_is_true_only_while_a_line_has_stages) {
    start(&io_plain);
    CHECK(!shell_output_piped(&sh));            // idle
    piped_seen = -1;
    type("probe\r");
    CHECK_EQ(piped_seen, 0);                    // no stages
    type("probe | wc\r");
    CHECK_EQ(piped_seen, 1);                    // a filter
    type("probe | more\r");
    CHECK_EQ(piped_seen, 1);                    // the capture for the pager
    type("probe | grep x | more\r");
    CHECK_EQ(piped_seen, 1);
    CHECK(!shell_output_piped(&sh));            // the line ended
    type("ls | morex\r");                      // not a stage: an error, nothing piped
    piped_seen = -1;
    type("probe\r");
    CHECK_EQ(piped_seen, 0);
    job_steps = 2;                              // a job's steps ask too
    piped_seen = -1;
    type("job | wc\r");
    type("");
    type("");
    CHECK_EQ(piped_seen, 1);
    CHECK(!shell_output_piped(&sh));
}

TEST(pipe_to_grep_streams_to_the_terminal) {
    start(&io_crlf);
    type("cmd | grep cm\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "cmd"));
    CHECK_OUT("cmd | grep cm\r\n<cmd>\r\nsos> ");     // through the terminal's translation
    clear_out();
    type("cmd | grep -v cm\r");
    CHECK_OUT("cmd | grep -v cm\r\nsos> ");
    CHECK(!piped_now());

    start(&io_plain);                           // a job's lines as they come
    job_steps = 4;
    job_partial = false;
    type("job | grep 2\r");
    CHECK(sh.job.pipe.pending && !shell_screen_held(&sh));
    clear_out();
    type("");
    CHECK_OUT("");
    type("");
    CHECK_OUT("step 2\n");
    type("");
    type("");
    CHECK(!shell_job_running(&sh));
    CHECK_OUT("step 2\nsos> ");
    CHECK_EQ(job_cancels, 0);
    CHECK(!piped_now());
}

TEST(pipe_to_head_ends_the_job_quietly) {
    start(&io_plain);
    job_steps = 100;
    job_partial = false;
    type("job | head 2\r");
    type("");
    type("");                                   // the second line: enough
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(job_cancels, 1);
    CHECK(strstr(fake.out, "^C") == NULL);
    CHECK_OUT("job | head 2\nstep 1\nstep 2\nsos> ");
    CHECK(!piped_now());

    start(&io_plain);                           // head then wc: the count after the cut
    job_steps = 100;
    type("job | head 3 | wc\r");
    type("");
    type("");
    type("");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(job_cancels, 1);
    CHECK_OUT("job | head 3 | wc\n3 6 21\nsos> ");

    start(&io_plain);                           // a command that isn't a job: output dropped
    type("big | head 1\r");
    CHECK_OUT("big | head 1\nline   0: the quick brown fox"
              "                                                                       |\nsos> ");
}

TEST(pipe_to_more_ends_a_job_at_the_limit) {
    start(&io_plain);
    paged_calls = 0;
    job_steps = 100000;
    job_partial = false;
    type("job | more\r");
    for (int i = 0; i < 5000 && (gp.live || !gp.starts); i++) {
        type("");
        clear_out();                            // a frame a pass
    }
    CHECK(!gp.live && gp.on && gp.owned);
    CHECK(gp.last == SHELL_FED_DONE && !gp.stopped);
    CHECK_EQ(job_cancels, 1);                   // ended, not run to its end
    CHECK(job_calls < 5000);
    CHECK_EQ(paged_calls, 0);
    CHECK(gp.len > SHELL_PIPE_MAX && gp.len < SHELL_PIPE_MAX + 100);   // the limit, the note
    CHECK(strstr(gp.shown, "[output cut here") != NULL);
    CHECK(strstr(fake.out, "^C") == NULL);
    type("q");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_grep_then_more_keeps_every_match) {
    start(&io_plain);
    paged_calls = 0;
    type("big | grep fox | more\r");
    CHECK(!strcmp(executed[0], "big"));
    CHECK_EQ(paged_calls, 1);
    CHECK(!strcmp(paged_name, "big | grep fox | more"));
    CHECK_EQ(paged_len, 40 * 102);              // every tenth line of 400, and no note
    CHECK(strstr(paged_text, "[output cut") == NULL);
    CHECK(!strncmp(paged_text + 39 * 102, "line 390:", 9));
    CHECK_OUT("big | grep fox | more\nsos> ");
    CHECK(!piped_now());
}

// '|' is always a pipe now (the stage-name rule of shell-pipes.md §2 is retired): a word after
// it that isn't a stage name is an error, and quoting makes a '|' text.
TEST(pipe_not_a_stage_is_an_error) {
    start(&io_plain);
    type("ls | morex\r");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("ls | morex\nmorex: not a filter (grep, head, tail, wc, tee, more)\nsos> ");
    clear_out();
    type("echo a | nosuch\r");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("echo a | nosuch\nnosuch: not a filter (grep, head, tail, wc, tee, more)\nsos> ");
    type("echo 'x|y'\r");                       // quoted: text
    CHECK(!strcmp(executed[0], "echo x|y"));
    CHECK(strstr(fake.out, "<echo x|y>\n") != NULL);
    type("x | wc\r");                           // a stage
    CHECK(!strcmp(executed[1], "x"));
    CHECK(strstr(fake.out, "1 1 4\n") != NULL);
    type("echo a|grep a\r");                    // no spaces needed
    CHECK(!strcmp(executed[2], "echo a"));
    CHECK(strstr(fake.out, "<echo a>\n") != NULL);
    CHECK(!piped_now());
}

// --- quoting (docs/design/shell-quoting.md) ------------------------------------------------------

TEST(quotes_keep_spaces_and_unquoted_words_are_single_spaced) {
    start(&io_plain);
    type("echo \"a   b\"\r");
    CHECK_OUT("echo \"a   b\"\n<echo a   b>\nsos> ");
    clear_out();
    type("echo a   b\r");
    CHECK_OUT("echo a   b\n<echo a b>\nsos> ");
    type("echo 'x|y' a\\>b \"it's\"\r");
    CHECK(!strcmp(executed[2], "echo x|y a>b it's"));
    type("echo \"\"\r");                         // an empty word: no arguments for the handler
    CHECK(!strcmp(executed[3], "echo"));
    type("echo \"\" \"\"\r");                    // two: the space between them
    CHECK(!strcmp(executed[4], "echo  "));
    type("\"\"\r");                              // an empty command name
    CHECK_EQ(n_executed, 6);
    CHECK(!strcmp(executed[5], ""));
    CHECK(strstr(sh.hist.buf, "echo \"a   b\"") != NULL);     // the history has it as typed
}

TEST(a_line_that_does_not_split_runs_nothing) {
    start(&io_plain);
    type("wall don't\r");
    CHECK_OUT("wall don't\nunmatched quote\nsos> ");
    clear_out();
    type("echo \"abc\r");
    CHECK_OUT("echo \"abc\nunmatched quote\nsos> ");
    clear_out();
    type("echo a\\\r");
    CHECK_OUT("echo a\\\nline ends in \\\nsos> ");
    clear_out();
    type("a b c d e f g h i j k l m n o p q r s t u v w x y z 1 2 3 4 5 6 7\r");
    CHECK(strstr(fake.out, "too many words\n") != NULL);
    CHECK_EQ(n_executed, 0);
    CHECK(strstr(sh.hist.buf, "wall don't") != NULL);   // kept, to be fixed with Up
}

TEST(redirect_writes_the_output_to_a_file_and_nothing_to_the_terminal) {
    start(&io_plain);
    type("echo a > /f\r");
    CHECK_OUT("echo a > /f\nsos> ");
    CHECK(!strcmp(executed[0], "echo a"));
    CHECK(!strcmp(tee_card, "<echo a>\n") && !tee_append && !tee_open_now);
    CHECK(!strcmp(tee_path, "/f"));
    clear_out();
    type("echo b >> /f\r");
    CHECK_OUT("echo b >> /f\nsos> ");
    CHECK(!strcmp(tee_card, "<echo a>\n<echo b>\n") && tee_append);
    type("echo c>/f\r");                        // no spaces needed
    CHECK(!strcmp(tee_card, "<echo c>\n"));
    type("echo 'a > b' > \"/my file\"\r");     // a quoted '>' is text; a quoted path
    CHECK(!strcmp(tee_card, "<echo a > b>\n") && !strcmp(tee_path, "/my file"));
    type("cmd | grep -v x > /g\r");             // after filters
    CHECK(!strcmp(tee_card, "<cmd>\n") && !strcmp(tee_path, "/g"));
    tee_len = 0;
    strcpy(tee_card, "old");
    type("quiet > /e\r");                       // no output: the file is still made, empty
    CHECK(tee_len == 0 && !strcmp(tee_path, "/e") && !tee_open_now);
    piped_seen = -1;
    type("probe > /p\r");                       // a stage: the command's output is piped
    CHECK_EQ(piped_seen, 1);
    CHECK(!shell_output_piped(&sh) && !piped_now());
    job_steps = 3;                               // a job: the file grows as it runs
    type("job > /j\r");
    type("");
    type("");
    type("");
    CHECK(!strcmp(tee_card, "step 1\nstep 2\nstep 3\n"));
    CHECK(strstr(fake.out, "step") == NULL);
    CHECK(!tee_open_now && !piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// An unknown command feeds no stage: the message is on the terminal, unfiltered, and a
// redirect's file isn't made (the line is dropped, never ended).
TEST(unknown_command_is_said_on_the_terminal_and_runs_no_stage) {
    start(&io_plain);
    type("nosuch\r");
    CHECK_OUT("nosuch\nnosuch: unknown command (try 'help')\nsos> ");
    clear_out();
    tee_path[0] = '\0';
    type("nosuch a b > /x\r");
    CHECK_OUT("nosuch a b > /x\nnosuch: unknown command (try 'help')\nsos> ");
    CHECK(tee_path[0] == '\0' && !tee_open_now);   // the tee stub saw no open
    clear_out();
    type("nosuch | grep zzz\r");
    CHECK_OUT("nosuch | grep zzz\nnosuch: unknown command (try 'help')\nsos> ");
    clear_out();
    paged_calls = 0;
    type("nosuch | more\r");
    CHECK_EQ(paged_calls, 0);
    CHECK_OUT("nosuch | more\nnosuch: unknown command (try 'help')\nsos> ");
    CHECK(!piped_now());
    CHECK_EQ(n_executed, 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(redirect_refused_runs_nothing) {
    start(&io_plain);
    tee_refuse = true;
    type("echo a > /certs/x\r");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("echo a > /certs/x\ntee: /certs/x: not allowed to change this path (needs root)\nsos> ");
}

// A redirect target is held as typed in SHELL_PATH_MAX characters, as `tee`'s is: a longer one
// (up to what a line holds) is refused before anything is checked or opened, and one that fits
// opens exactly the path that was checked.
TEST(redirect_target_longer_than_a_typed_path_is_refused) {
    static const size_t lens[] = {SHELL_PATH_MAX + 1, 152, 200, 246};
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
        char target[256], line[300];
        size_t n = lens[i] - strlen("/var/conf/p") - 1;
        target[0] = '/';
        memset(target + 1, 'a', n);
        strcpy(target + 1 + n, "/var/conf/p");
        CHECK_EQ(strlen(target), lens[i]);
        snprintf(line, sizeof(line), "echo a > %s\r", target);
        start(&io_plain);
        tee_path[0] = tee_checked[0] = '\0';
        type_n(line, strlen(line));
        CHECK(strstr(fake.out, "\npath too long\n") != NULL);
        CHECK_EQ(n_executed, 0);
        CHECK_EQ(tee_path[0], '\0');           // nothing opened
        CHECK_EQ(tee_checked[0], '\0');        // refused before the check
        snprintf(line, sizeof(line), "echo a | tee %s\r", target);
        type_n(line, strlen(line));
        CHECK_EQ(n_executed, 0);
        CHECK_EQ(tee_path[0], '\0');
        shell_end(&sh);
    }
    char target[SHELL_PATH_MAX + 1], line[300];           // exactly SHELL_PATH_MAX: runs
    target[0] = '/';
    memset(target + 1, 'b', SHELL_PATH_MAX - 1);
    target[SHELL_PATH_MAX] = '\0';
    snprintf(line, sizeof(line), "echo a > %s\r", target);
    start(&io_plain);
    type_n(line, strlen(line));
    CHECK(!strcmp(tee_card, "<echo a>\n"));
    CHECK(!strcmp(tee_path, tee_checked));
    CHECK(!strcmp(tee_path, target));
    shell_end(&sh);
}

TEST(lines_against_the_grammar_run_nothing) {
    static const struct {
        const char *line, *says;
    } bad[] = {
        {"a > f | grep x\r", ">: only at the end of the line\n"},
        {"a >\r", "usage: <command> > <path>\n"},
        {"a >>\r", "usage: <command> >> <path>\n"},
        {"a > f > g\r", ">: one in a line at most\n"},
        {"a > f g\r", ">: one path (quote a name that has spaces)\n"},
        {"> f\r", "usage: <command> | more, or <command> | grep|head|tail|wc|tee ..., "
                  "or <command> > <path>\n"},
        {"| grep x\r", "usage: <command> | more"},
        {"a |\r", "|: a filter must follow (grep, head, tail, wc, tee, more)\n"},
        {"a | more > f\r", "more: only at the end of the line\n"},
        {"echo a | nosuch\r", "nosuch: not a filter (grep, head, tail, wc, tee, more)\n"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        start(&io_plain);
        type_n(bad[i].line, strlen(bad[i].line));
        CHECK_EQ(n_executed, 0);
        if (!strstr(fake.out, bad[i].says)) {
            fprintf(stderr, "  %s: got \"%s\"\n", bad[i].line, fake.out);
            CHECK(false);
        }
        CHECK(tee_path[0] == '\0' || !tee_open_now);
        CHECK(!piped_now());
        CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    }
}

TEST(pipe_stage_that_does_not_parse_runs_nothing) {
    start(&io_plain);
    type("x | grep\r");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("x | grep\nusage: <command> | grep [-vinq] <text>\nsos> ");
    clear_out();
    type("job | head x | more\r");
    CHECK_EQ(n_executed, 0);
    CHECK(!shell_job_running(&sh));
    CHECK(strstr(fake.out, "usage: <command> | head") != NULL);
    type("| wc\r");
    CHECK_EQ(n_executed, 0);
    CHECK(strstr(fake.out, "usage: <command> | more") != NULL);
    CHECK(!piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    // A later stage's usage isn't filtered by the stages before it (nor sent to a sink that
    // isn't set up yet: the first test on a fresh shell has none).
    start(&io_plain);
    type("x | grep usage | head y\r");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("x | grep usage | head y\n"
              "usage: <command> | head [-n <lines> | -c <bytes>]\nsos> ");
    clear_out();
    type("x | grep zzz | tail 0\r");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("x | grep zzz | tail 0\n"
              "usage: <command> | tail [-n <lines> | -c <bytes>]\nsos> ");
    CHECK(!piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_ctrl_c_drops_what_tail_holds) {
    start(&io_plain);
    job_steps = 10;
    job_partial = false;
    type("job | tail 2\r");
    type("");
    type("");
    clear_out();
    type("\x03");
    CHECK_EQ(job_cancels, 1);
    CHECK_OUT("^C\nsos> ");                     // no step lines
    CHECK(!piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);

    start(&io_plain);                           // run to its end, it gives them
    job_steps = 3;
    type("job | tail 2\r");
    type("");
    type("");
    clear_out();
    type("");
    CHECK_OUT("step 2\nstep 3\nsos> ");
}

// #718: watch's inner line, captured while a full-screen job (here "raw") holds the screen.
static shell_capture_t capture(const char *line, size_t cap, char **text, size_t *len,
                               bool *failed, const char **why) {
    static char buf[SHELL_LINE_MAX + 1];
    snprintf(buf, sizeof(buf), "%s", line);
    *why = shell_capture_start(&sh, buf, sizeof(buf), cap);
    if (*why)
        return SHELL_CAPTURE_GONE;
    shell_capture_t r;
    for (int i = 0; i < 100; i++)
        if ((r = shell_capture_feed(&sh, false, text, len, failed, why)) != SHELL_CAPTURE_MORE)
            return r;
    return SHELL_CAPTURE_MORE;
}

TEST(capture_runs_a_line_under_a_full_screen_job) {
    start(&io_plain);
    type("raw\r");
    CHECK(shell_raw_mode(&sh));
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    // A command that prints and returns, through a filter: the text, nothing on the terminal.
    CHECK_EQ(capture("cmd x | grep cm", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(len == 8 && !memcmp(text, "<cmd x>\n", 8) && !failed);
    heap_release(HEAP_EDIT, text);
    CHECK_OUT("");
    CHECK(shell_raw_mode(&sh) && sh.job.key == fake_raw_key);   // the full-screen job is untouched
    // A job: stepped by the feed, never the shell's; piped, with the capture's room.
    job_steps = 3;
    job_partial = false;
    CHECK_EQ(capture("job", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(len == 21 && !memcmp(text, "step 1\nstep 2\nstep 3\n", 21));
    CHECK(piped_seen == 1 && job_space == 1024 && job_cancels == 0);
    heap_release(HEAP_EDIT, text);
    CHECK(sh.job.fn == fake_raw_step);
    // A screen's worth: the rest isn't kept, and a job is ended once it's full.
    CHECK_EQ(capture("big", 100, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(len == 100);
    heap_release(HEAP_EDIT, text);
    job_steps = 100;
    CHECK_EQ(capture("job", 20, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(len == 20 && job_cancels == 1);
    heap_release(HEAP_EDIT, text);
    // Unknown: said in the text, as on the terminal.
    CHECK_EQ(capture("nosuch", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(strstr(text, "nosuch: unknown command") != NULL);
    heap_release(HEAP_EDIT, text);
    CHECK_OUT("");
    CHECK(!piped_now());
}

// #754: what the watched command says (shell_eprintf: an error, a usage line) is part of the
// frame, as its output is; a filter on the line doesn't take it; nothing reaches the terminal.
TEST(capture_keeps_the_commands_messages) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK_EQ(capture("fails", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(failed && text && len == 10 && !memcmp(text, "fails: no\n", 10));
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(capture("fails | grep nothing", 4096, &text, &len, &failed, &why),
             SHELL_CAPTURE_DONE);
    CHECK(failed && text && strstr(text, "fails: no") != NULL);
    heap_release(HEAP_EDIT, text);
    CHECK_OUT("");
    CHECK(sh.job.fn == fake_raw_step && sh.job.key == fake_raw_key && !piped_now());
    type("\x11");
}

// shell_job_misused(): a failure too, and the line's alone: the next one, a filter's and a captured
// line leave no trace of it.
TEST(a_line_typed_wrong_is_told_from_one_that_failed) {
    start(&io_plain);
    type("wrong\r");
    CHECK(sh.job.failed && sh.job.misused);
    type("fails\r");
    CHECK(sh.job.failed && !sh.job.misused);
    type("wrong | grep x\r");
    CHECK(sh.job.misused);
    type("cmd\r");
    CHECK(!sh.job.failed && !sh.job.misused);
    type("raw\r");
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK_EQ(capture("wrong", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(failed && !sh.job.failed && !sh.job.misused);
    heap_release(HEAP_EDIT, text);
    type("\x11");
}

TEST(capture_refuses_what_cant_be_watched) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    // A question: refused, nothing left asking, the outer job still there.
    CHECK_EQ(capture("ask", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "it asks a question") && !sh.ask.fn);
    CHECK(sh.job.fn == fake_raw_step && sh.job.key == fake_raw_key);
    // A job that asks halfway: ended, the question dropped.
    job_steps = 5;
    job_ask_step = 2;
    CHECK_EQ(capture("job", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "it asks a question") && !sh.ask.fn && job_cancels == 1);
    job_ask_step = 0;
    // `| more`: refused before anything runs.
    int before = n_executed;
    CHECK_EQ(capture("cmd | more", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && strstr(why, "more") && n_executed == before);
    // A trailing `&`: refused before anything runs (no background under watch).
    before = n_executed;
    CHECK_EQ(capture("job &", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && strstr(why, "'&'") && n_executed == before);
    // Cancelled mid-run (q in watch): the job ended silently, nothing kept.
    job_steps = 100;
    char line[] = "job";
    CHECK(shell_capture_start(&sh, line, sizeof(line), 4096) == NULL);
    CHECK_EQ(shell_capture_feed(&sh, false, &text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(job_cancels == 1 && !piped_now());
    CHECK_OUT("");
    CHECK(sh.job.fn == fake_raw_step);
}

// Under watch, the commands that work on the shell's own jobs or take the prompt are refused
// before anything runs, as `&` refuses them; a plain `jobs` lists the table.
TEST(capture_refuses_job_control_and_lists_jobs) {
    start(&io_plain);
    job_steps = 1000;
    job_partial = false;
    job_silent = 1000;                          // holds no output: `fg` would install it at once
    type("job &\r");
    CHECK(bg_at(&sh, 0)->state == SHELL_BG_RUNNING);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    static const char *const refused[] = {"fg", "fg %1", "bg", "kill %1", "jobs -o %1", "chat"};
    for (size_t i = 0; i < sizeof(refused) / sizeof(*refused); i++) {
        int before = n_executed;
        CHECK_EQ(capture(refused[i], 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
        CHECK(why && strstr(why, "can't be watched") && n_executed == before);
        CHECK(sh.job.fn == fake_raw_step && sh.job.key == fake_raw_key);
        CHECK(bg_at(&sh, 0)->state == SHELL_BG_RUNNING && !piped_now());
    }
    CHECK(strstr(why, "chat") != NULL);
    CHECK(capture("jobs -o %1", 4096, &text, &len, &failed, &why) == SHELL_CAPTURE_GONE &&
          !strcmp(why, "jobs -o can't be watched: it runs only at the prompt"));
    CHECK(capture("kill %1", 4096, &text, &len, &failed, &why) == SHELL_CAPTURE_GONE &&
          !strcmp(why, "kill %1 can't be watched: it runs only at the prompt"));
    CHECK(capture("kill -9 %1", 4096, &text, &len, &failed, &why) == SHELL_CAPTURE_GONE);
    CHECK_EQ(capture("kill 104", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);    // no job of this shell's
    CHECK(text && strstr(text, "<kill 104>") != NULL);
    heap_release(HEAP_EDIT, text);
    // The plain list runs, and so does a filter on it.
    CHECK_EQ(capture("jobs", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(text && strstr(text, "[1] running") != NULL);
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(capture("jobs | grep job", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(text && strstr(text, "[1] running") != NULL);
    heap_release(HEAP_EDIT, text);
    CHECK_OUT("");
    CHECK(sh.job.fn == fake_raw_step && bg_at(&sh, 0)->state == SHELL_BG_RUNNING);
    // The console locks while watch runs (it goes on behind the lock): still refused.
    no_tables = true;
    int before = n_executed;
    CHECK_EQ(capture("fg", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && strstr(why, "can't be watched") && n_executed == before);
    CHECK(bg_at(&sh, 0)->state == SHELL_BG_RUNNING && sh.job.fn == fake_raw_step);
    no_tables = false;
    type("\x11");                               // leave the full-screen job
    type("kill %1\r");
    for (int i = 0; i < 8 && bg_at(&sh, 0)->state; i++)
        type("\r");
    CHECK(!bg_at(&sh, 0)->state);
    job_silent = 0;
}

// A question the captured line asks is told it was cancelled (NULL, as Ctrl-C does), at the
// start and halfway through a job; what it says then isn't on the terminal.
TEST(capture_tells_a_dropped_question) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    fake_answer_cancels = 0;
    CHECK_EQ(capture("ask", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(fake_answer_cancels == 1 && !sh.ask.fn);
    job_steps = 5;
    job_ask_step = 2;
    CHECK_EQ(capture("job", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(fake_answer_cancels == 2 && !sh.ask.fn && job_cancels == 1);
    job_ask_step = 0;
    CHECK_OUT("");
    CHECK(sh.job.fn == fake_raw_step && sh.job.key == fake_raw_key && !piped_now());
    type("\x11");
}

// #718 with #722: background steps (bg_enter/bg_leave swap the whole context, pipe_move()) run
// at the start of a pass, between watch's steps, never inside one: a capture parked in the
// foreground's pipeline comes back whole, and the background job's output stays its own.
TEST(capture_survives_background_steps) {
    start(&io_plain);
    job_steps = 4;
    job_partial = false;
    type("job &\r");                            // a background job: its lines are held
    type("raw\r");                              // the foreground: a full-screen job
    clear_out();
    char line[] = "big | head 3";
    CHECK(shell_capture_start(&sh, line, sizeof(line), 4096) == NULL);
    for (int i = 0; i < 3; i++)
        type("");                               // passes: the background job steps
    CHECK(job_calls >= 2);
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK_EQ(shell_capture_feed(&sh, false, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(text && len > 0 && !memmem(text, len, "step", 4));    // only the captured line's
    CHECK(len > 6 && !memcmp(text, "line   0", 8));
    int lines = 0;
    for (size_t i = 0; i < len; i++)
        lines += text[i] == '\n';
    CHECK_EQ(lines, 3);
    heap_release(HEAP_EDIT, text);
    CHECK(sh.job.fn == fake_raw_step && sh.job.key == fake_raw_key);
    CHECK(!strstr(fake.out, "step"));           // held, not on the full-screen job's terminal
    type("\x11");                               // leave the full-screen job
    for (int i = 0; i < 8 && bg_at(&sh, 0)->state; i++)
        type("\r");                             // the background job ends; its notice is shown
    CHECK(!bg_at(&sh, 0)->state);                      // nothing left for the next test
}

// #718 with #724: Ctrl-Z while watch (a full-screen job) runs a captured job is watch's key:
// nothing is stopped into the background, and the captured run goes on to its end.
TEST(capture_ctrl_z_is_the_full_screen_jobs_key) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    job_steps = 3;
    job_partial = false;
    char line[] = "job";
    CHECK(shell_capture_start(&sh, line, sizeof(line), 4096) == NULL);
    type("\x1a");                               // Ctrl-Z
    CHECK(n_raw_keys >= 1 && raw_keys_got[n_raw_keys - 1] == 0x1a);
    for (int i = 0; i < SHELL_BG_MAX; i++)
        CHECK(!bg_at(&sh, i)->state);                 // nothing stopped
    CHECK(sh.job.fn == fake_raw_step && sh.job.key == fake_raw_key);
    char *text = NULL;
    size_t len = 0;
    bool failed;
    const char *why;
    shell_capture_t r;
    int n = 0;
    while ((r = shell_capture_feed(&sh, false, &text, &len, &failed, &why)) == SHELL_CAPTURE_MORE &&
           n++ < 10)
        ;
    CHECK_EQ(r, SHELL_CAPTURE_DONE);
    CHECK(len == 21 && !memcmp(text, "step 1\nstep 2\nstep 3\n", 21));
    heap_release(HEAP_EDIT, text);
    CHECK(!strstr(fake.out, "stopped"));
    type("\x11");
}

// The capture for a C entry (shell_capture_call()) and the handover to a job that a captured
// job's last step starts (mail reply: render, quote, editor). A "hand" job prints a line a step,
// and from its last step starts what its `then` says: the next hand job, a full-screen job, a
// question, or nothing.
enum { THEN_NONE, THEN_JOB, THEN_RAW, THEN_ASK, THEN_JOB_AND_GO_ON, THEN_CAPTURE };
typedef struct {
    int steps, n, then;
    int early;                  // THEN_RAW or THEN_ASK at the first step, which goes on
    bool fail;                  // says it failed at its first step
    bool cancel_starts;         // its cancel path starts the next hand job
} hand_t;
static hand_t hands[4];
static int hand_calls[4], hand_cancels[4];
static const char *hand_nested;             // what a capture started from a step was told
static int hand_seen_call[4];               // shell_captured_for_view() in each job's last step
static int entry_seen_call = -1;            // ... and in the entry

static int hand_id(const hand_t *h) {
    return (int)(h - hands);
}

static char say_hello[] = "hello", say_nogood[] = "no good", say_x[] = "x";

static void entry_say(shell_t *s, void *arg) {
    shell_printf(s, "%s\n", (const char *)arg);
}

static bool hand_step(shell_t *s, void *arg, bool cancel) {
    hand_t *h = arg;
    int id = hand_id(h);
    hand_calls[id]++;
    if (cancel) {
        hand_cancels[id]++;
        if (h->cancel_starts)
            shell_run_job(s, hand_step, &hands[id + 1]);
        return false;
    }
    shell_printf(s, "job %d step %d\n", id, ++h->n);
    hand_seen_call[id] = shell_captured_for_view(s);
    if (h->n == 1 && h->fail)
        shell_job_failed(s);
    if (h->n == 1 && h->early == THEN_RAW)
        shell_run_raw(s, fake_raw_step, fake_raw_key, &job_arg_token);
    if (h->n == 1 && h->early == THEN_ASK)
        shell_ask(s, "Send? ", false, fake_answer, NULL);
    if (h->n < h->steps)
        return true;
    switch (h->then) {
    case THEN_JOB:
    case THEN_JOB_AND_GO_ON:
        shell_run_job(s, hand_step, &hands[id + 1]);
        return h->then == THEN_JOB_AND_GO_ON;
    case THEN_RAW:
        n_raw_keys = 0;
        shell_run_raw(s, fake_raw_step, fake_raw_key, &job_arg_token);
        break;
    case THEN_ASK:
        shell_ask(s, "Send? ", false, fake_answer, NULL);
        break;
    case THEN_CAPTURE:
        hand_nested = shell_capture_call(s, entry_say, say_x, 64);
        break;
    default:
        break;
    }
    return false;
}

static void hand_reset(void) {
    memset(hands, 0, sizeof(hands));
    memset(hand_calls, 0, sizeof(hand_calls));
    memset(hand_cancels, 0, sizeof(hand_cancels));
    memset(hand_seen_call, 0, sizeof(hand_seen_call));
    entry_seen_call = -1;
    hand_nested = NULL;
    raw_cancels = 0;
    fake_answer_cancels = 0;
}

static void entry_fail(shell_t *s, void *arg) {
    shell_eprintf(s, "%s\n", (const char *)arg);
    shell_job_failed(s);
}

static void entry_hand(shell_t *s, void *arg) {
    entry_seen_call = shell_captured_for_view(s);
    shell_printf(s, "entry\n");
    shell_run_job(s, hand_step, arg);
}

static void entry_raw(shell_t *s, void *arg) {
    (void)arg;
    shell_printf(s, "entry\n");
    shell_run_raw(s, fake_raw_step, fake_raw_key, &job_arg_token);
}

static void entry_ask(shell_t *s, void *arg) {
    (void)arg;
    shell_ask(s, "Send? ", false, fake_answer, NULL);
}

// The host (the "raw" job) and the terminal are as the capture found them.
#define HOST_INTACT() \
    CHECK(sh.job.fn == fake_raw_step && sh.job.key == fake_raw_key && sh.job.arg == &job_arg_token \
          && !sh.ask.fn)

#define TEXT_IS(want) CHECK(len == strlen(want) && !memcmp(text, want, len))

static shell_capture_t feed_once(char **text, size_t *len, bool *failed, const char **why) {
    return shell_capture_feed(&sh, false, text, len, failed, why);
}

TEST(capture_call_a_c_entry_that_prints_and_ends) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK(shell_capture_call(&sh, entry_say, say_hello, 4096) == NULL);
    CHECK(sh.job.pipe.sink == PIPE_SINK_CAPTURE);
    HOST_INTACT();
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(len == 6 && !memcmp(text, "hello\n", 6) && !failed);
    heap_release(HEAP_EDIT, text);
    CHECK(!piped_now() && sh.job.pipe.sink == PIPE_SINK_TERMINAL);
    // A failure is reported, with its message in the text.
    CHECK(shell_capture_call(&sh, entry_fail, say_nogood, 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(failed && len == 8 && !memcmp(text, "no good\n", 8));
    heap_release(HEAP_EDIT, text);
    CHECK_OUT("");
    HOST_INTACT();
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    // Ended at once, never fed to its end: a cancel frees the block.
    CHECK(shell_capture_call(&sh, entry_say, say_hello, 4096) == NULL);
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(!text && !piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    type("\x11");
}

TEST(capture_call_a_c_entry_that_starts_a_job) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    hand_reset();
    hands[0].steps = 3;
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    HOST_INTACT();
    int mores = 0;
    shell_capture_t r;
    while ((r = feed_once(&text, &len, &failed, &why)) == SHELL_CAPTURE_MORE && mores < 10) {
        mores++;
        HOST_INTACT();
    }
    CHECK_EQ(r, SHELL_CAPTURE_DONE);
    CHECK_EQ(mores, 2);
    TEXT_IS("entry\njob 0 step 1\njob 0 step 2\njob 0 step 3\n");
    heap_release(HEAP_EDIT, text);
    CHECK(hand_calls[0] == 3 && hand_cancels[0] == 0);
    CHECK_OUT("");
    HOST_INTACT();
    CHECK(!piped_now());
    type("\x11");
}

TEST(capture_hands_over_to_the_job_a_step_starts) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    hand_reset();
    hands[0] = (hand_t){.steps = 2, .then = THEN_JOB};      // a job that starts a second ...
    hands[1] = (hand_t){.steps = 1, .then = THEN_JOB};      // ... that starts a third
    hands[2] = (hand_t){.steps = 2, .then = THEN_NONE};
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    int fed = 0;
    shell_capture_t r;
    while ((r = feed_once(&text, &len, &failed, &why)) == SHELL_CAPTURE_MORE && fed < 20) {
        fed++;
        HOST_INTACT();                      // the host's job is never replaced
        CHECK(sh.job.pipe.sink == PIPE_SINK_CAPTURE);
    }
    CHECK_EQ(r, SHELL_CAPTURE_DONE);
    CHECK_EQ(fed, 4);                       // 2 + 1 + 2 steps, the last one is the DONE
    TEXT_IS("entry\njob 0 step 1\njob 0 step 2\njob 1 step 1\njob 2 step 1\njob 2 step 2\n");
    heap_release(HEAP_EDIT, text);
    for (int i = 0; i < 3; i++)
        CHECK(hand_calls[i] == hands[i].steps && hand_cancels[i] == 0);
    CHECK_OUT("");
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    type("\x11");
}

TEST(capture_refuses_a_raw_job_or_a_question_started_from_a_step) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    // A full-screen job from the last step: refused as at the start, ended once, unrun.
    hand_reset();
    hands[0] = (hand_t){.steps = 2, .then = THEN_RAW};
    int steps_before = raw_steps;
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "it takes the whole screen") && !text);
    CHECK(raw_cancels == 1 && raw_steps == steps_before + 1);   // ended, never stepped
    CHECK(hand_cancels[0] == 0 && !piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    // A question from the last step (mail send: the build ends with it): told it was cancelled.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_ASK};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "it asks a question") && fake_answer_cancels == 1);
    CHECK(hand_cancels[0] == 0 && !piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    // The second job asked, a few jobs along.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 2, .then = THEN_ASK};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "it asks a question") && fake_answer_cancels == 1);
    CHECK(hand_cancels[0] == 0 && hand_cancels[1] == 0 && heap_tag_used(HEAP_EDIT) == 0);
    // Refused at the entry itself, as for a line.
    hand_reset();
    CHECK(!strcmp(shell_capture_call(&sh, entry_raw, NULL, 4096), "it takes the whole screen"));
    CHECK(raw_cancels == 1 && !piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    CHECK(!strcmp(shell_capture_call(&sh, entry_ask, NULL, 4096), "it asks a question"));
    CHECK(fake_answer_cancels == 1 && !piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    CHECK_OUT("");
    HOST_INTACT();
    type("\x11");
}

TEST(capture_cancel_in_every_state) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    // Before the first step of the job the entry started: it is ended, once.
    hand_reset();
    hands[0] = (hand_t){.steps = 3};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(hand_calls[0] == 1 && hand_cancels[0] == 1 && !text);
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    // During it.
    hand_reset();
    hands[0] = (hand_t){.steps = 3};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(hand_calls[0] == 2 && hand_cancels[0] == 1 && !piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    // During the job handed over to: that one is ended, once; the first had ended already.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 3};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);   // 0's last step
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);   // 1's first
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(hand_cancels[0] == 0 && hand_calls[1] == 2 && hand_cancels[1] == 1);
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    // Right after the handover, before the second job's first step.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 3};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(hand_calls[1] == 1 && hand_cancels[1] == 1 && heap_tag_used(HEAP_EDIT) == 0);
    // A step that returns true although it started a job: the job it started is the capture's
    // (the first is not stepped or ended again); nothing is left running or parked after a cancel.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB_AND_GO_ON};
    hands[1] = (hand_t){.steps = 5};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK(hand_cancels[0] == 0 && hand_calls[1] == 0);
    HOST_INTACT();
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK(hand_calls[1] == 1 && hand_cancels[1] == 0);
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(hand_cancels[0] == 0 && hand_cancels[1] == 1 && !piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    CHECK_OUT("");
    HOST_INTACT();
    type("\x11");
}

TEST(capture_refuses_a_question_or_a_raw_job_from_a_later_job_too) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    // The third job asks at its first step, going on: refused there, all ended once.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[2] = (hand_t){.steps = 3, .early = THEN_ASK};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "it asks a question") && fake_answer_cancels == 1);
    CHECK(hand_cancels[0] == 0 && hand_cancels[1] == 0 && hand_cancels[2] == 1);
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0 && !sh.ask.fn);
    HOST_INTACT();
    // The second goes raw at its first step: refused, the raw job ended unrun.
    hand_reset();
    hands[0] = (hand_t){.steps = 2, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 3, .early = THEN_RAW};
    int steps_before = raw_steps;
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "it takes the whole screen"));
    // The raw job is ended unrun; the job that replaced itself is not called again.
    CHECK(raw_cancels == 1 && raw_steps == steps_before + 1 && hand_cancels[1] == 0);
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    CHECK_OUT("");
    type("\x11");
}

TEST(capture_cancel_that_starts_a_job_ends_it_too) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    // The cancel path of a job starts a second, whose cancel starts a third: each is ended once,
    // never kept, and the host's job is what it was.
    hand_reset();
    hands[0] = (hand_t){.steps = 3, .cancel_starts = true};
    hands[1] = (hand_t){.steps = 3, .cancel_starts = true};
    hands[2] = (hand_t){.steps = 3};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    for (int i = 0; i < 3; i++)
        CHECK_EQ(hand_cancels[i], 1);
    CHECK(hand_calls[1] == 1 && hand_calls[2] == 1);        // only their cancels
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    // The same when the job ends itself at a full block (capture_end() of a job that goes on).
    hand_reset();
    hands[0] = (hand_t){.steps = 50, .cancel_starts = true};
    hands[1] = (hand_t){.steps = 3};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 30) == NULL);
    shell_capture_t r;
    int n = 0;
    while ((r = feed_once(&text, &len, &failed, &why)) == SHELL_CAPTURE_MORE && n++ < 20)
        ;
    CHECK_EQ(r, SHELL_CAPTURE_DONE);
    heap_release(HEAP_EDIT, text);
    CHECK(hand_cancels[0] == 1 && hand_cancels[1] == 1 && hand_calls[1] == 1);
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    // Four jobs in a row (capture_end()'s limit): all ended.
    hand_reset();
    hands[0] = (hand_t){.steps = 3, .cancel_starts = true};
    hands[1] = (hand_t){.steps = 3, .cancel_starts = true};
    hands[2] = (hand_t){.steps = 3, .cancel_starts = true};
    hands[3] = (hand_t){.steps = 3};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    for (int i = 0; i < 4; i++)
        CHECK_EQ(hand_cancels[i], 1);
    CHECK(!piped_now());
    HOST_INTACT();
    // No function: refused, nothing started.
    CHECK(!strcmp(shell_capture_call(&sh, NULL, NULL, 64), "nothing to run"));
    CHECK(!piped_now() && sh.job.pipe.sink == PIPE_SINK_TERMINAL && heap_tag_used(HEAP_EDIT) == 0);
    CHECK_OUT("");
    type("\x11");
}

TEST(capture_refuses_a_raw_job_from_the_third_job) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[2] = (hand_t){.steps = 1, .then = THEN_RAW};
    int steps_before = raw_steps;
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "it takes the whole screen"));
    CHECK(raw_cancels == 1 && raw_steps == steps_before + 1);
    CHECK(hand_cancels[0] == 0 && hand_cancels[1] == 0 && hand_cancels[2] == 0);
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    type("\x11");
}

TEST(capture_failure_is_the_captures_not_the_hosts) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK(!sh.job.failed);
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 2, .fail = true};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    shell_capture_t r;
    int n = 0;
    while ((r = feed_once(&text, &len, &failed, &why)) == SHELL_CAPTURE_MORE && n++ < 10)
        CHECK(!sh.job.failed);              // never the host's, at any step
    CHECK_EQ(r, SHELL_CAPTURE_DONE);
    CHECK(failed && !sh.job.failed);
    heap_release(HEAP_EDIT, text);
    // The entry's own failure (it starts no job), and a host that has failed itself stays so.
    sh.job.failed = true;
    CHECK(shell_capture_call(&sh, entry_fail, say_nogood, 4096) == NULL);
    CHECK(sh.job.failed);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(failed && sh.job.failed);
    heap_release(HEAP_EDIT, text);
    sh.job.failed = false;
    // A command line, as watch runs it: the same.
    char line[] = "fails";
    CHECK(shell_capture_start(&sh, line, sizeof(line), 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(failed && !sh.job.failed);
    heap_release(HEAP_EDIT, text);
    // The host's wait is the host's: not the captured job's.
    sh.job.wait = (shell_wait_t){.at = 12345};
    hand_reset();
    hands[0] = (hand_t){.steps = 2};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(sh.job.wait.at, 12345);
    sh.job.wait = (shell_wait_t){0};
    HOST_INTACT();
    CHECK_OUT("");
    type("\x11");
}

TEST(shell_captured_for_view_tells_the_captures_apart) {
    start(&io_plain);
    CHECK(!shell_captured_for_view(&sh));                       // a real line, nothing running
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK(!shell_captured_for_view(&sh));                       // the host alone
    // A watched line: false in its steps, though the output is piped.
    job_steps = 2;
    job_partial = false;
    char line[] = "job";
    call_seen = -1;
    CHECK(shell_capture_start(&sh, line, sizeof(line), 4096) == NULL);
    CHECK(!shell_captured_for_view(&sh));
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK(piped_seen == 1 && call_seen == 0 && !shell_captured_for_view(&sh));
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    heap_release(HEAP_EDIT, text);
    CHECK(!shell_captured_for_view(&sh));
    // A C entry: true in the entry, its job and the job handed over to; false when it is over.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 1};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK(entry_seen_call == 1 && shell_captured_for_view(&sh));
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);
    CHECK(hand_seen_call[0] == 1 && shell_captured_for_view(&sh));
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(hand_seen_call[1] == 1);
    heap_release(HEAP_EDIT, text);
    CHECK(!shell_captured_for_view(&sh));
    // Cancelled, refused: false after, too.
    CHECK(shell_capture_call(&sh, entry_say, say_hello, 64) == NULL);
    CHECK(shell_captured_for_view(&sh));
    CHECK_EQ(shell_capture_feed(&sh, true, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(!shell_captured_for_view(&sh));
    CHECK(shell_capture_call(&sh, entry_raw, NULL, 64) != NULL);
    CHECK(!shell_captured_for_view(&sh));
    type("\x11");
}

TEST(capture_call_full_block_ends_the_job_and_the_one_after) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    // The block fills during the first job: it is ended quietly, DONE with what fits.
    hand_reset();
    hands[0] = (hand_t){.steps = 50};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 30) == NULL);
    shell_capture_t r;
    int n = 0;
    while ((r = feed_once(&text, &len, &failed, &why)) == SHELL_CAPTURE_MORE && n++ < 20)
        ;
    CHECK_EQ(r, SHELL_CAPTURE_DONE);
    CHECK(len == 30 && hand_cancels[0] == 1 && hand_calls[0] < 10);
    heap_release(HEAP_EDIT, text);
    // It fills as the first job hands over: the second job never runs, but is ended once.
    hand_reset();
    hands[0] = (hand_t){.steps = 3, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 3};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 40) == NULL);
    n = 0;
    while ((r = feed_once(&text, &len, &failed, &why)) == SHELL_CAPTURE_MORE && n++ < 20)
        ;
    CHECK_EQ(r, SHELL_CAPTURE_DONE);
    CHECK(len == 40);
    CHECK(hand_calls[1] == 1 && hand_cancels[1] == 1);
    heap_release(HEAP_EDIT, text);
    // The second job fills it: ended as the first is.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_JOB};
    hands[1] = (hand_t){.steps = 50};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 60) == NULL);
    n = 0;
    while ((r = feed_once(&text, &len, &failed, &why)) == SHELL_CAPTURE_MORE && n++ < 20)
        ;
    CHECK_EQ(r, SHELL_CAPTURE_DONE);
    CHECK(len == 60 && hand_cancels[1] == 1 && hand_cancels[0] == 0);
    heap_release(HEAP_EDIT, text);
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    CHECK_OUT("");
    HOST_INTACT();
    type("\x11");
}

TEST(capture_while_one_runs_is_refused) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    hand_reset();
    hands[0] = (hand_t){.steps = 2};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK(!strcmp(shell_capture_call(&sh, entry_say, say_x, 64), "the shell's line is busy"));
    char line[] = "cmd";
    CHECK(!strcmp(shell_capture_start(&sh, line, sizeof(line), 64), "the shell's line is busy"));
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_MORE);   // the first is intact
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    TEXT_IS("entry\njob 0 step 1\njob 0 step 2\n");
    heap_release(HEAP_EDIT, text);
    // From inside the entry's job and from a step of it.
    hand_reset();
    hands[0] = (hand_t){.steps = 1, .then = THEN_CAPTURE};
    CHECK(shell_capture_call(&sh, entry_hand, &hands[0], 4096) == NULL);
    CHECK_EQ(feed_once(&text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(hand_nested && !strcmp(hand_nested, "the shell's line is busy"));
    heap_release(HEAP_EDIT, text);
    CHECK(!piped_now() && heap_tag_used(HEAP_EDIT) == 0);
    HOST_INTACT();
    type("\x11");
}

// #748/#749: a full-screen program (edit) gets Ctrl-Z as a key, never job control's stop, and the
// Shift+movement codes as they are; at the prompt Shift+Up is Up (history), as before.
TEST(full_screen_job_gets_ctrl_z_and_shift_keys) {
    start(&io_plain);
    type("raw\r");
    type("\x1a");                               // Ctrl-Z
    type("\x1b[1;2C");                          // Shift+Right
    CHECK(n_raw_keys >= 2 && raw_keys_got[0] == 0x1a && raw_keys_got[1] == KEY_SHIFT_RIGHT);
    for (int i = 0; i < SHELL_BG_MAX; i++)
        CHECK(!bg_at(&sh, i)->state);                 // nothing stopped
    CHECK(sh.job.fn == fake_raw_step);
    type("\x11");                               // the raw job ends
    clear_out();
    type("echo hi\r");
    clear_out();
    type("\x1b[1;2A");                          // Shift+Up at the prompt: the last command
    CHECK(strstr(fake.out, "echo hi") != NULL);
    type("\x15\r");
}

// #715, #986: head, grep and wc with files are `cat-files <filter> <file>... | ...`, stages after
// them kept; without a file they are what they were (only after a pipe), reaching the command
// table. With one file the output is as for a pipe.
TEST(filters_with_a_file_run_cat_through_them) {
    start(&io_plain);
    type("head 2 /f\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], FILEFORM_CAT " head /f"));
    CHECK_OUT("head 2 /f\none\ntwo\nsos> ");
    clear_out();
    type("grep -v t '/my file' | wc\r");
    CHECK(!strcmp(executed[1], FILEFORM_CAT " grep /my file"));
    CHECK_OUT("grep -v t '/my file' | wc\n2 2 9\nsos> ");
    clear_out();
    type("wc /f > /out\r");                    // a redirect after it: the count goes to the file
    CHECK(!strcmp(executed[2], FILEFORM_CAT " wc /f"));
    clear_out();
    type("head 5\r");                         // a count, no file: the command, as before
    CHECK(!strcmp(executed[3], "head 5"));
}

// #986: with several files, GNU's markers: grep's `<file>:`, head's headers, wc's line per file
// and total. They come from the file marks, so a stage after the filter sees them as text.
TEST(filters_with_several_files_mark_each_file) {
    start(&io_plain);
    type("head 1 /a /b\r");
    CHECK(!strcmp(executed[0], FILEFORM_CAT " head /a /b"));
    CHECK_OUT("head 1 /a /b\n==> /a <==\none\n\n==> /b <==\none\nsos> ");
    clear_out();
    type("grep -n o /a /b\r");
    CHECK_OUT("grep -n o /a /b\n/a:1:one\n/a:2:two\n/a:4:four\n/b:1:one\n/b:2:two\n/b:4:four\n"
              "sos> ");
    clear_out();
    type("wc /a /b\r");
    CHECK_OUT("wc /a /b\n4 4 19 /a\n4 4 19 /b\n8 8 38 total\nsos> ");
    clear_out();
    type("grep t /a /b | wc\r");             // the prefix is part of the lines counted
    CHECK_OUT("grep t /a /b | wc\n4 4 32\nsos> ");
}

#ifdef SOS_SHELL_PSRAM
#define POOL (256 * 1024)
static _Alignas(16) uint64_t region[POOL / sizeof(uint64_t)];

// Take all the pool will give but about `left` bytes, under HEAP_HEALTH; give it back with drain().
static void *fill[64];
static void fill_pool_but(size_t left) {
    for (int i = 0; i < 64 && psheap_largest_free() > left; i++)
        fill[i] = heap_alloc_in(HEAP_HEALTH, HEAP_BULK, psheap_largest_free() - left);
    CHECK(psheap_largest_free() <= left);
}

static void drain(void) {
    for (int i = 0; i < 64; i++) {
        heap_release(HEAP_HEALTH, fill[i]);
        fill[i] = NULL;
    }
}
#endif

// Only SRAM for the shell's bulk blocks, as on a Pico 2 W: the pool, if any, is filled until
// sram_done().
static void sram_only(void) {
#ifdef SOS_SHELL_PSRAM
    fill_pool_but(0);
#endif
}

static void sram_done(void) {
#ifdef SOS_SHELL_PSRAM
    drain();
#endif
}

// --- globbing (docs/design/globbing.md, #970 phase 2) ----------------------------------------

// The heap's free bytes as heap_alloc_reserved() sees them (core/heap.c's, weak in host builds):
// plenty, unless a test sets glob_heap_left (bytes past the reserve).
static long glob_heap_left = -1;
size_t heap_free(void) {
    return glob_heap_left < 0 ? (size_t)1 << 30 : heap_reserve() + (size_t)glob_heap_left;
}

static const char *const glob_logs[] = {"/a.log", "/B.log", "/c.txt", "/logs/", "/logs/x.log",
                                        "/logs/old/", "/logs/old/y.log", NULL};

// §5, §7.1: patterns are expanded before the file-form rewrite, so grep and head get the files.
// The other way round, cat-files would get `*.log` (it has no SHELL_GLOB) and fail on it.
TEST(glob_expands_before_the_file_form) {
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    type("grep o *.log | wc\r");
    CHECK(!strcmp(executed[0], FILEFORM_CAT " grep B.log a.log"));     // by code point
    CHECK_OUT("grep o *.log | wc\n6 6 62\nsos> ");    // with the file prefixes
    clear_out();
    type("head 1 *.log\r");
    CHECK(!strcmp(executed[1], FILEFORM_CAT " head B.log a.log"));
    CHECK_OUT("head 1 *.log\n==> B.log <==\none\n\n==> a.log <==\none\nsos> ");
    clear_out();
    type("cat /logs/*/*.log logs/*.log\r");     // wildcards in a directory
    CHECK(!strcmp(executed[2], "cat /logs/old/y.log logs/x.log"));
    type("cat logs/*.LOG b.log\r");             // case counts: no match, the words as typed
    CHECK(!strcmp(executed[3], "cat logs/*.LOG b.log"));
}

// §4.6: a line can grow past SHELL_WORDS_MAX words; the rewrite tests the array's capacity.
TEST(glob_line_past_the_typed_word_limit_still_rewrites) {
    static char names[40][16];
    static const char *card[41];
    for (int i = 0; i < 40; i++) {
        snprintf(names[i], sizeof(names[i]), "/f%02d.log", i);
        card[i] = names[i];
    }
    card[40] = NULL;
    start(&io_plain);
    stub_glob_fs_set(card);
    type("wc *.log\r");
    CHECK(!strncmp(executed[0], FILEFORM_CAT " wc f00.log f01.log", 27));
    CHECK(strstr(fake.out, "4 4 19 f39.log\n160 160 760 total\n") != NULL);
}

// §3.1: the words that name one file refuse several matches, take one, pass none on.
TEST(glob_words_that_name_one_file) {
    static const char *const card[] = {"/o1", "/o2", "/a.tar", "/b.tar", "/d1/", "/d2/", NULL};
    static const char *const one[] = {"/a.tar", "/d1/", NULL};
    start(&io_plain);
    stub_glob_fs_set(card);
    type("cat /x > o*\r");
    CHECK_OUT("cat /x > o*\nambiguous redirect: o*\nsos> ");
    clear_out();
    type("cat /x | tee -a o*\r");
    CHECK_OUT("cat /x | tee -a o*\nambiguous redirect: o*\nsos> ");
    clear_out();
    type("cp /x d*\r");
    CHECK_OUT("cp /x d*\nambiguous destination: d*\nsos> ");
    CHECK_EQ(n_executed, 0);
    stub_glob_fs_set(one);
    type("cp *.tar d*\r");
    CHECK(!strcmp(executed[0], "cp a.tar d1"));
    type("cp a* *.zip\r");                      // none: as typed, for cp to refuse
    CHECK(!strcmp(executed[1], "cp a.tar *.zip"));
}

// #987: cp's and mv's last path word is a destination: one name, as the words above.
TEST(glob_destination_names_one_file) {
    static const char *const card[] = {"/a.txt", "/b.txt", "/d1/", "/d2/", NULL};
    static const char *const one[] = {"/a.txt", "/b.txt", "/d1/", NULL};
    start(&io_plain);
    stub_glob_fs_set(card);
    type("cp *.txt d*\r");
    CHECK_OUT("cp *.txt d*\nambiguous destination: d*\nsos> ");
    clear_out();
    type("cp *.txt\r");                         // the only path word is the destination too
    CHECK_OUT("cp *.txt\nambiguous destination: *.txt\nsos> ");
    clear_out();
    type("mv * /d1\r");                         // * names a.txt b.txt d1 d2 as sources: fine
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "mv a.txt b.txt d1 d2 /d1"));
    stub_glob_fs_set(one);
    type("mv *.txt d*\r");                      // one match: the destination
    CHECK(!strcmp(executed[1], "mv a.txt b.txt d1"));
    type("cp a* new*\r");                       // none: as typed, a new name
    CHECK(!strcmp(executed[2], "cp a.txt new*"));
    type("rm *.txt d*\r");                      // rm has no destination: all expand
    CHECK(!strcmp(executed[3], "rm a.txt b.txt d1"));
}

// §3.3: a relative match that reads as an option or a count gets ./ in front; sorted by name.
TEST(glob_option_and_count_names_get_dot_slash) {
    static const char *const card[] = {"/a", "/-r", "/10", "/-", "/sub/", "/sub/-x", NULL};
    start(&io_plain);
    stub_glob_fs_set(card);
    type("cat *\r");
    CHECK(!strcmp(executed[0], "cat ./- ./-r ./10 a sub"));
    type("cat /*\r");                           // absolute: already safe
    CHECK(!strcmp(executed[1], "cat /- /-r /10 /a /sub"));
    type("cat sub/*\r");                        // under a directory: already safe
    CHECK(!strcmp(executed[2], "cat sub/-x"));
    type("cat */\r");                           // a trailing '/': directories only
    CHECK(!strcmp(executed[3], "cat sub/"));
}

// §3.4: no match passes the word on; the rest of the line runs. Mixed quoting refuses.
TEST(glob_no_match_and_mixed_quotes) {
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    type("cat /a *.none /b\r");
    CHECK(!strcmp(executed[0], "cat /a *.none /b"));
    clear_out();
    type("cat \"a*\"*\r");
    CHECK_OUT("cat \"a*\"*\nmixes a quoted * or ? with a wildcard: a**\nsos> ");
    type("cat 'a*'\r");                         // quoted only: text
    CHECK(!strcmp(executed[1], "cat a*"));
    CHECK_EQ(n_executed, 2);
}

// §3.1: every bare word: a command's that takes no paths, grep's text, an option, a filter's; a quoted one never.
// A line with no pattern reads nothing.
TEST(glob_in_every_bare_word) {
    static const char *const card[] = {"/a1", "/a2", "/-n", "/x.log", NULL};
    start(&io_plain);
    stub_glob_fs_set(card);
    (void)stub_glob_fs_asked();
    type("cat /a\r");
    type("echo 'a*' \"?\" \\*\r");
    CHECK_EQ(stub_glob_fs_opens(), 0);
    CHECK_EQ(stub_glob_fs_asked(), -1);
    CHECK(!strcmp(executed[1], "echo a* ? *"));
    type("echo a* ? b*\r");
    CHECK(!strcmp(executed[2], "echo a1 a2 ? b*"));       // no match: as typed
    CHECK_EQ(stub_glob_fs_asked(), GLOB_CARD_MOUNTED);
    type("cat -* /x\r");
    CHECK(!strcmp(executed[3], "cat ./-n /x"));
    CHECK_EQ(stub_glob_fs_asked(), GLOB_CARD_NEEDED);
    type("grep -n a* *.log\r");                 // its text is the first match, the rest are files
    CHECK(!strcmp(executed[4], FILEFORM_CAT " grep a2 x.log"));
    (void)stub_glob_fs_asked();
    type("cat /x | grep x*\r");
    CHECK_EQ(stub_glob_fs_asked(), GLOB_CARD_MOUNTED);
    type("lid t.txt *.log\r");
    CHECK_EQ(stub_glob_fs_asked(), GLOB_CARD_QUIET);
    CHECK(!strcmp(executed[n_executed - 1], "lid t.txt x.log"));
    type("rejoin a*\r");                        // kept for later: as typed
    CHECK(strstr(fake.out, "[a*]") != NULL);
    CHECK_EQ(stub_glob_fs_asked(), -1);
}

// A word that isn't a file command's stays as typed when it can't be looked up, and the line runs: no card,
// a directory that can't be read or is too large, too many names, a quoted star beside a bare one.
// A pattern that starts with '-' is no option: the words that must match one name still must.
TEST(glob_a_pattern_with_a_dash_is_no_option) {
    static const char *const card[] = {"/-a\r", "/-b", "/b1.tgz", "/b2.tgz", "/czf", "/src", NULL};
    static const char *const lines[][2] = {
        {"cp -*\r", "ambiguous destination: -*\n"},
        {"mv src -*\r", "ambiguous destination: -*\n"},
        {"echo x | tee -*\r", "ambiguous redirect: -*\n"},
    };
    start(&io_plain);
    stub_glob_fs_set(card);
    for (unsigned i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        clear_out();
        feed(lines[i][0]);
        idle(2);
        CHECK_EQ(n_executed, 0);
        CHECK(strstr(fake.out, lines[i][1]) != NULL);
    }
    stub_glob_fs_set(NULL);
}

TEST(glob_other_words_stay_as_typed) {
    static char names[1100][16];
    static const char *card[1102];
    card[0] = "/big/";
    for (int i = 1; i < 1100; i++) {
        snprintf(names[i], sizeof(names[i]), "/big/%04d", i);
        card[i] = names[i];
    }
    card[1100] = "/one";
    start(&io_plain);
    stub_glob_fs_set(card);
    type("echo /big/x* o*\r");
    CHECK(!strcmp(executed[0], "echo /big/x* o*"));       // the line's 1,024 entries are read
    card[300] = NULL;                           // 299 names
    type("echo /big/* z\r");
    CHECK(!strcmp(executed[1], "echo /big/* z"));
    type("echo \"*\"* *\"?\"\r");
    CHECK(!strcmp(executed[2], "echo ** *?"));
    stub_glob_fs_set(glob_logs);
    stub_glob_fs_bad("/logs/", 1);
    type("echo /logs/* *.txt\r");               // and the next word is looked up
    CHECK(!strcmp(executed[3], "echo /logs/* c.txt"));
    stub_glob_fs_set(glob_logs);
    stub_glob_fs_fail(true);
    clear_out();
    type("echo *\r");
    CHECK(!strcmp(executed[4], "echo *"));
    CHECK(!strstr(fake.out, "no card"));
    type("cat *\r");
    CHECK(strstr(fake.out, "no card\n") != NULL);
    stub_glob_fs_fail(false);
    sram_only();
    glob_heap_left = 0;
    type("echo *.log\r");
    glob_heap_left = -1;
    sram_done();
    CHECK(!strcmp(executed[5], "echo *.log"));
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    clear_out();
    type("echo x > *.log\r");                   // the file a line writes is one, always
    CHECK(strstr(fake.out, "ambiguous redirect: *.log\n") != NULL);
}

// §3.4, §6: a limit refuses the whole line; so does a card that can't be mounted.
TEST(glob_limits_refuse_the_line) {
    static char names[1100][64];
    static const char *card[1101];
    card[0] = "/big/";
    for (int i = 1; i < 1100; i++) {
        snprintf(names[i], sizeof(names[i]), "/big/%04d", i);
        card[i] = names[i];
    }
    card[1100] = NULL;
    start(&io_plain);
    stub_glob_fs_set(card);
    type("cat /big/x*\r");                      // matches none, but reads all 1,099
    CHECK_OUT("cat /big/x*\ntoo many names to read: /big/x* (1024 directory entries in a line "
              "at most)\nsos> ");
    clear_out();
    type("cat /big/x*/y\r");                    // the message names the whole pattern
    CHECK_OUT("cat /big/x*/y\ntoo many names to read: /big/x*/y (1024 directory entries in a "
              "line at most)\nsos> ");
    clear_out();
    card[300] = NULL;                           // 299 names: past the words
    type("cat /big/*\r");
    CHECK_OUT("cat /big/*\ntoo many matches: /big/* (256 words in a line at most)\nsos> ");
    clear_out();
    card[256] = NULL;                           // 255 names: 256 words with cat, no more
    type("cat /big/* a b c\r");
    CHECK_OUT("cat /big/* a b c\ntoo many matches: /big/* (256 words in a line at most)\nsos> ");
    clear_out();
    CHECK_EQ(n_executed, 0);
    type("cat /big/*\r");
    CHECK_EQ(n_executed, 1);
    n_executed = 0;
    clear_out();
    for (int i = 1; i < 200; i++)               // 199 names of 46 bytes: past the bytes
        snprintf(names[i], sizeof(names[i]), "/big/%040d", i);
    card[200] = NULL;
    type("cat /big/*\r");
    CHECK_OUT("cat /big/*\ntoo many matches: /big/* (8 KB of names in a line at most)\nsos> ");
    CHECK_EQ(n_executed, 0);
    clear_out();
    stub_glob_fs_fail(true);
    type("cat *\r");
    CHECK_OUT("cat *\nno card\nsos> ");
    CHECK_EQ(n_executed, 0);
    stub_glob_fs_fail(false);
    clear_out();
    sram_only();
    glob_heap_left = 0;                         // no room at all: the first block
    type("cat /big/*\r");
    CHECK_OUT("cat /big/*\nnot enough free memory to expand the line's patterns\nsos> ");
    clear_out();
    glob_heap_left = 2000;                      // room to start, not to grow
    type("cat /big/*\r");
    CHECK_OUT("cat /big/*\nnot enough free memory to expand /big/*\nsos> ");
    glob_heap_left = -1;
    sram_done();
    CHECK_EQ(n_executed, 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);      // nothing kept from a refused line
}

// watch's line from several words (shell_args_line()): quoted again where typed quoted, so a
// bare pattern is a pattern again at each run and a quoted one stays text; an expanded word
// (here, as a SHELL_GLOB command gets it) is a name; outside a handler's start every word is
// taken as quoted, and nothing keeps the line's words once it has ended.
TEST(args_line_quotes_what_was_quoted) {
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    type("rejoin cat *.log '*.txt' a\\?b \"x y\" '' it\\'s \"a*\"*\r");
    CHECK_OUT("rejoin cat *.log '*.txt' a\\?b \"x y\" '' it\\'s \"a*\"*\n"
              "[cat *.log '*.txt' 'a?b' 'x y' '' 'it'\\''s' 'a**']\nsos> ");
    clear_out();
    type("rejoing *.log *.none\r");             // expanded names, and a pattern with no match
    CHECK_OUT("rejoing *.log *.none\n[B.log a.log *.none]\nsos> ");
    CHECK(sh.words == NULL);
    type("cat /x > o*\r");                      // refused, and unknown: nothing left either
    type("nosuch *\r");
    CHECK(sh.words == NULL);
    char a[] = "a*", b[] = "b";
    char *v[] = {a, b, NULL};
    char line[16];
    CHECK(shell_args_line(&sh, 2, v, line, sizeof(line)) && !strcmp(line, "'a*' b"));
    CHECK(!shell_args_line(&sh, 2, v, line, 4));
}

// §4.4: the block lives as long as the line's words: gone once a foreground line is done, kept
// while a line sent to the background runs until the next line is typed, gone with the shell.
TEST(glob_block_lives_with_the_line) {
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    type("cat *.log\r");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    job_steps = 1000;
    job_silent = 1000;
    type("jobg *.log &\r");
    CHECK(heap_tag_used(HEAP_EDIT) > 0);        // its words, while it runs
    idle(3);
    CHECK(heap_tag_used(HEAP_EDIT) > 0);
    type("cat /a\r");                           // the next line: `line` is its now
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    type("jobg *.log\r");                       // a foreground job: kept while it runs
    CHECK(heap_tag_used(HEAP_EDIT) > 0);
    shell_end(&sh);
    shell_forget(&sh);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    job_steps = job_silent = 0;
}

// §4.5: a directory that can't be read refuses the line, never a partial list or a pattern
// passed on as if nothing matched.
TEST(glob_read_errors_refuse_the_line) {
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    stub_glob_fs_bad("/logs/", -1);
    type("cat /logs/*\r");
    CHECK_OUT("cat /logs/*\ncan't read: disk error\nsos> ");
    clear_out();
    stub_glob_fs_bad("/logs/", 1);              // part way through
    type("cat /logs/*\r");
    CHECK_OUT("cat /logs/*\ncan't read: disk error\nsos> ");
    CHECK_EQ(n_executed, 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// #987: a line that changes the card is refused whole before its command starts: at a limit or
// a read error rm, cp and mv never run, not even for the paths typed before the pattern.
TEST(glob_refused_changes_never_start) {
    static char names[1100][64];
    static const char *card[1101];
    card[0] = "/big/";
    for (int i = 1; i < 1100; i++) {
        snprintf(names[i], sizeof(names[i]), "/big/%04d", i);
        card[i] = names[i];
    }
    card[1100] = NULL;
    start(&io_plain);
    stub_glob_fs_set(card);
    type("rm /keep /big/x*\r");                 // matches none, but reads all 1,099
    CHECK_OUT("rm /keep /big/x*\ntoo many names to read: /big/x* (1024 directory entries in a "
              "line at most)\nsos> ");
    clear_out();
    card[300] = NULL;                           // 299 names
    type("rm -r /keep /big/*\r");               // 299 matches: past the words
    CHECK_OUT("rm -r /keep /big/*\ntoo many matches: /big/* (256 words in a line at most)\nsos> ");
    clear_out();
    type("mv /keep /big/* /d\r");
    CHECK_OUT("mv /keep /big/* /d\ntoo many matches: /big/* (256 words in a line at most)\nsos> ");
    clear_out();
    stub_glob_fs_set(glob_logs);
    stub_glob_fs_bad("/logs/", 1);              // a read error part way
    type("rm /keep /logs/*\r");
    CHECK_OUT("rm /keep /logs/*\ncan't read: disk error\nsos> ");
    clear_out();
    type("cp /logs/* /d\r");
    CHECK_OUT("cp /logs/* /d\ncan't read: disk error\nsos> ");
    CHECK_EQ(n_executed, 0);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// §4.5: what the walk makes the card read is counted: the entries, and each directory opened past
// the first at a fixed price (16); a part without wildcards is read for, not stat()ed.
TEST(glob_counts_what_the_walk_reads) {
    static char names[600][16];
    static const char *card[602];
    int n = 0;
    card[n++] = "/m/";
    for (int d = 0; d < 50; d++) {
        snprintf(names[n], sizeof(names[n]), "/m/d%02d/", d);
        card[n] = names[n];
        n++;
        for (int f = 0; f < 10; f++) {
            snprintf(names[n], sizeof(names[n]), "/m/d%02d/%c", d, f ? 'a' + f : 'x');
            card[n] = names[n];
            n++;
        }
    }
    card[n] = NULL;
    start(&io_plain);
    stub_glob_fs_set(card);
    // 50 + 50 x (16 + 10) entries: past 1024, though only 550 are listed.
    type("cat /m/*/x\r");
    CHECK_OUT("cat /m/*/x\ntoo many names to read: /m/*/x (1024 directory entries in a line at "
              "most)\nsos> ");
    type("cat /m/d0*/x\r");                     // 50 + 10 x (16 + 10)
    CHECK(!strncmp(executed[0], "cat /m/d00/x /m/d01/x", 21));
    CHECK(strstr(executed[0], "/m/d09/x") != NULL);
}

// Partial paths don't count as words: 10 directories of 25 logs give 250 words, though the walk
// holds 260 paths at its peak.
TEST(glob_partial_paths_are_not_words) {
    static char names[300][16];
    static const char *card[300];
    int n = 0;
    for (int d = 0; d < 10; d++) {
        snprintf(names[n], sizeof(names[n]), "/d%d/", d);
        card[n] = names[n];
        n++;
        for (int f = 0; f < 25; f++) {
            snprintf(names[n], sizeof(names[n]), "/d%d/%02d.log", d, f);
            card[n] = names[n];
            n++;
        }
    }
    card[n] = NULL;
    start(&io_plain);
    stub_glob_fs_set(card);
    type("cat */*.log\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strncmp(executed[0], "cat d0/00.log d0/01.log", 23));
}

// §5: a script's line and watch's line expand too; a refused script line fails the script.
TEST(glob_in_script_and_capture_lines) {
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    ff_reset();
    ff_put("/s", "cat *.log\ncat /x > *.log\nsay not-reached\n");
    type("sh /s\r");
    idle(10);
    bool ran = false;
    for (int i = 0; i < n_executed && i < 16; i++)
        ran |= !strcmp(executed[i], "cat B.log a.log");
    CHECK(ran);
    CHECK(strstr(fake.out, "ambiguous redirect: *.log") != NULL);
    CHECK(strstr(fake.out, "not-reached") == NULL);
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK_EQ(capture("head 1 *.log", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(text && memmem(text, len, "==> B.log <==", 13) != NULL);
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(capture("cat > *.log", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && !strcmp(why, "ambiguous redirect: *.log"));
}

// #986 review: the job naming the files can end, its names freed, with grep holding a piece of a
// line and no end mark; end() then flushes that piece under its file's name. grep keeps a copy,
// so each of the three ways a line ends that way prints the name, never freed bytes (ASan).
TEST(grep_keeps_its_file_name_past_the_job) {
    start(&io_plain);
    // head 1 has its line: the shell cancels the job, then ends the stages.
    endless_cancels = 0;
    type("grep -v zzz /endless /b | head 1\r");
    for (int i = 0; i < 10 && shell_job_running(&sh); i++)
        type("");
    CHECK(!shell_job_running(&sh) && endless_cancels == 1);
    CHECK(strstr(fake.out, "/endless:x\n") != NULL && !strstr(fake.out, "ZZ"));
    // In a chain (a reader after the filters): the command is stopped quietly, muted.
    clear_out();
    endless_cancels = 0;
    type("grep -v zzz /endless /b | head 1 | rdq\r");
    for (int i = 0; i < 20 && shell_job_running(&sh); i++)
        type("");
    CHECK(!shell_job_running(&sh) && endless_cancels == 1);
    CHECK(!strstr(fake.out, "ZZ"));
    // A capture that fills up (watch's inner line): ended there, then the stages flushed.
    type("raw\r");
    CHECK(shell_raw_mode(&sh));
    endless_cancels = 0;
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK_EQ(capture("grep -v zzz /endless /b", 40, &text, &len, &failed, &why),
             SHELL_CAPTURE_DONE);
    CHECK(endless_cancels == 1);
    CHECK(len >= 11 && !memcmp(text, "/endless:x\n", 11) && !memmem(text, len, "ZZ", 2));
    heap_release(HEAP_EDIT, text);
    // A trailing '&' is refused before the file form: it isn't read as a second file.
    CHECK_EQ(capture("grep x /a &", 40, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && strstr(why, "can't be watched") != NULL);
}

TEST(pipe_with_a_filter_lets_a_question_and_raw_mode_through) {
    start(&io_plain);
    type("ask | grep nothing\r");              // released: the question and its prompt show
    CHECK(!piped_now());
    CHECK_OUT("ask | grep nothing\nReally? ");  // grep had dropped the line before it
    type("y\r");
    clear_out();
    type("ask | grep before\r");               // and passed this one
    CHECK_OUT("ask | grep before\nbefore the question\nReally? ");
    type("yes\r");
    CHECK(strstr(fake.out, "answered <yes>") != NULL);

    start(&io_plain);                           // a job that asks on its way
    job_steps = 2;
    job_ask_step = 2;
    type("job | wc\r");
    CHECK(sh.job.pipe.pending);
    clear_out();
    type("");
    type("");
    CHECK(!piped_now());
    CHECK_OUT("Really? ");                      // what wc counted is dropped, no count shown
    type("y\r");
    job_ask_step = 0;

    start(&io_plain);
    type("raw | tail 1 | more\r");
    CHECK(shell_raw_mode(&sh));
    CHECK(!piped_now());                        // released: it draws its own screen
    type("x\x11");
    type("");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(raw_keys_got[0], 'x');
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(pipe_messages_from_outside_skip_the_filters) {
    start(&io_plain);
    job_steps = 3;
    type("job | grep nothing\r");
    type("");
    clear_out();
    shell_hide_input(&sh);                      // as chat_deliver() does
    shell_write(&sh, "a message\n", 10);
    shell_show_input(&sh);
    CHECK_OUT("a message\n");
    type("");                                   // the job's output is filtered again
    CHECK_OUT("a message\n");
    shell_end(&sh);
    CHECK(!piped_now());
}

TEST(pipe_with_a_filter_ends_with_the_session) {
    start(&io_plain);
    job_steps = 5;
    type("job | tail 3\r");
    type("");
    shell_end(&sh);
    CHECK_EQ(job_cancels, 1);
    CHECK(!piped_now());
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(job_runs_in_steps_then_prompts) {
    start(&io_plain);
    job_steps = 3;
    job_partial = false;
    type("job\r");
    CHECK(shell_job_running(&sh));
    CHECK_OUT("job\n");                        // no prompt while the job runs
    CHECK_EQ(job_calls, 0);                     // the first step runs on the next poll
    clear_out();
    type("");
    CHECK_OUT("step 1\n");
    type("");
    type("");
    CHECK_EQ(job_calls, 3);
    CHECK(!shell_job_running(&sh));
    CHECK_OUT("step 1\nstep 2\nstep 3\nsos> ");
    type("");                                   // finished: not called again
    CHECK_EQ(job_calls, 3);
}

TEST(job_ends_output_with_newline_before_prompt) {
    start(&io_plain);
    job_steps = 1;
    job_partial = true;
    type("job\r");
    clear_out();
    type("");
    CHECK_OUT("step 1\nsos> ");
}

TEST(input_during_job_runs_afterwards) {
    start(&io_plain);
    job_steps = 3;
    job_partial = false;
    type("job\r");
    type("ls\r");                              // kept, not run during the job
    CHECK_EQ(n_executed, 1);
    CHECK_EQ(job_calls, 1);
    type("");
    type("");                                   // job finishes: prompt
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(n_executed, 1);
    clear_out();
    type("");                                   // then the kept line runs, echoed as typed
    CHECK_EQ(n_executed, 2);
    CHECK(!strcmp(executed[1], "ls"));
    CHECK_OUT("ls\n<ls>\nsos> ");
}

TEST(ctrl_c_cancels_job) {
    start(&io_plain);
    job_steps = 100;
    job_partial = true;
    type("job\r");
    type("");
    clear_out();
    type("x\x03");                             // also drops "x", typed during the job
    CHECK_EQ(job_cancels, 1);
    CHECK(!shell_job_running(&sh));
    CHECK_OUT("\n^C\nsos> ");                 // the partial line is ended first
    type("a\r");                               // back to normal
    CHECK(!strcmp(executed[1], "a"));
}

TEST(piped_commands_run_in_order) {
    start(&io_plain);
    job_steps = 2;
    job_partial = false;
    feed("job\rls\rjob\rpwd\r");            // one read, like commands piped into ssh
    CHECK_EQ(n_executed, 1);                    // "ls" waits for the job
    for (int i = 0; i < 8; i++)
        feed("");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(n_executed, 4);
    CHECK(!strcmp(executed[1], "ls") && !strcmp(executed[2], "job") && !strcmp(executed[3], "pwd"));
}

TEST(busy_while_job_or_type_ahead) {
    start(&io_plain);
    CHECK(!shell_busy(&sh));
    job_steps = 2;
    job_partial = false;
    feed("job\rls\r");
    CHECK(shell_busy(&sh));                     // job running, "ls" waiting
    feed("");
    feed("");                                   // job done; "ls" still to run
    CHECK(!shell_job_running(&sh));
    CHECK(shell_busy(&sh));
    feed("");                                   // "ls" runs
    CHECK(!shell_busy(&sh));
}

// Input typed during a job that ends in this pass runs in the next pass at once: nothing else
// wakes the loop for it (it has been read), and the console's prompt brings no ACK.
TEST(a_line_typed_during_a_job_that_ends_is_due_at_once) {
    start(&io_plain);
    job_steps = 2;
    job_partial = false;
    feed("job\rls\r");
    (void)hurry_take();
    while (shell_job_running(&sh)) {
        CHECK(sh.ahead.len > 0);
        feed("");
    }
    CHECK(sh.ahead.len > 0);                    // the job ended; "ls" still to run
    CHECK(hurry_take());
    feed("");                                   // "ls" runs
    CHECK(!shell_busy(&sh));
}

TEST(full_type_ahead_leaves_input_unread) {
    static char lots[SHELL_LINE_MAX + 100];
    start(&io_plain);
    job_steps = 3;
    type("job\r");
    memset(lots, 'z', sizeof(lots) - 1);
    lots[sizeof(lots) - 1] = '\0';
    feed(lots);
    CHECK_EQ(fake.in_pos, SHELL_LINE_MAX);      // the rest stays in the channel
    CHECK_EQ(sh.ahead.len, SHELL_LINE_MAX);
}

TEST(shell_end_cancels_job) {
    start(&io_plain);
    job_steps = 100;
    type("job\r");
    type("");
    shell_end(&sh);
    CHECK_EQ(job_cancels, 1);
    CHECK(!shell_job_running(&sh));
    shell_end(&sh);                             // idempotent
    CHECK_EQ(job_cancels, 1);
}

TEST(init_resets_job_and_cwd) {
    start(&io_plain);
    strcpy(sh.cwd, "/docs");
    job_steps = 100;
    type("job\r");
    shell_end(&sh);
    shell_init(&sh, &io_plain, &fake);
    CHECK(!shell_job_running(&sh));
    CHECK(!strcmp(sh.cwd, "/"));
}

TEST(redraw_during_job_keeps_output) {
    start(&io_plain);
    job_steps = 100;
    job_partial = true;
    type("job\r");
    type("");                                   // "step 1" with no newline
    clear_out();
    shell_hide_input(&sh);                      // a log line arrives: end the line, don't erase
    CHECK_OUT("\n");
    clear_out();
    shell_show_input(&sh);                      // and no prompt afterwards
    CHECK_OUT("");
    job_partial = false;
    type("");                                   // "step 2\n"
    clear_out();
    shell_hide_input(&sh);                      // at a line start: nothing to do
    CHECK_OUT("");
}

TEST(write_space) {
    start(&io_plain);
    CHECK_EQ(shell_write_space(&sh), 1024);     // channel without a limit
    start(&io_space);
    fake_space = 300;
    CHECK_EQ(shell_write_space(&sh), 300);
    fake_space = -5;
    CHECK_EQ(shell_write_space(&sh), 0);
    CHECK_EQ(shell_ewrite_space(&sh), 0);
    fake_space = 300;
    CHECK_EQ(shell_ewrite_space(&sh), 300);
    // In a pipe the output's room is the pipe's, and the messages' still the terminal's.
    msgroom[0] = msgroom[1] = -1;
    type("msgroom | grep x\r");
    CHECK(msgroom[0] == 300 && msgroom[1] == 300);
    type("msgroom > /f\r");
    CHECK(msgroom[0] == SHELL_FILE_SPACE && msgroom[1] == 300);
    type("msgroom &\r");                        // both into its ring
    CHECK(msgroom[0] == msgroom[1] && msgroom[0] > 300);
}

// More room than the output has when empty is never there: a job that asks for it goes on at what
// there is (#1377), and at less it still waits.
TEST(a_need_above_what_the_output_offers_is_met) {
    static const shell_io_t io_small = {
        .name = "cron", .read = fake_read, .write = fake_write, .write_space = fake_write_space,
        .space_max = 480,
    };
    room_need = 4096;
    start(&io_plain);                           // no write_space: SHELL_ROOM_MAX
    type("roomjob\r");
    type("");
    CHECK(!sh.job.fn);
    CHECK(strstr(fake.out, "room\n") != NULL);
    start(&io_plain);
    type("roomjob | more\r");                   // the pager's capture
    type("");
    type("");
    CHECK(!sh.job.fn);
    start(&io_space);
    fake_space = SHELL_ROOM_MAX - 1;
    CHECK(!shell_has_room(&sh, 4096));
    CHECK(shell_has_room(&sh, SHELL_ROOM_MAX - 1));
    fake_space = SHELL_ROOM_MAX;
    CHECK(shell_has_room(&sh, 4096));
    start(&io_small);
    fake_space = 479;
    CHECK(!shell_has_room(&sh, 768));
    CHECK(shell_has_room(&sh, 479));
    fake_space = 480;
    CHECK(shell_has_room(&sh, 768));
    fake_space = -1;
    room_need = 64;
}

// `> path`: the output goes to the card, so the channel's room doesn't pace it; a tee still sends
// to the terminal, so it does. While the line runs, each pass ticks the file (the sync of a
// stalled stream).
TEST(write_space_into_a_file_and_the_ticks) {
    start(&io_space);
    fake_space = 100;
    job_steps = 3;
    tee_ticks = 0;
    type("job > /j\r");
    CHECK(tee_open_now);                    // before the command starts
    type("");                               // the tick, then step 1
    CHECK_EQ(job_space, SHELL_FILE_SPACE);
    CHECK_EQ(tee_ticks, 1);
    type("");                               // the tick, then step 2
    CHECK_EQ(tee_ticks, 2);
    type("");                               // the tick, then step 3: the line ends
    CHECK_EQ(tee_ticks, 3);
    CHECK(!tee_open_now);
    type("");
    CHECK_EQ(tee_ticks, 3);                 // no more ticks
    job_calls = 0;
    type("job | tee /j\r");
    type("");
    CHECK_EQ(job_space, 100);
    type("");
    type("");
    CHECK_EQ(shell_write_space(&sh), 100);  // idle again
}

TEST(raw_write_translates_newlines) {
    start(&io_crlf);
    shell_write(&sh, "a\0b\n", 4);
    CHECK_EQ(fake.out_len, 5);
    CHECK(!memcmp(fake.out, "a.b\r\n", 5));         // the NUL shows as '.' (terminal sink)
}


// --- raw input mode (shell_run_raw) ----------------------------------------------------------

TEST(raw_job_gets_every_key) {
    start(&io_plain);
    type("raw\r");
    CHECK(shell_job_running(&sh));
    clear_out();
    type("a\x03\x04\x7f\x1b[A\x1b[3~\xc3\xa9");      // Ctrl-C and Ctrl-D are keys too
    CHECK(shell_job_running(&sh));
    CHECK_EQ(n_raw_keys, 8);
    CHECK_EQ(raw_keys_got[0], 'a');
    CHECK_EQ(raw_keys_got[1], 0x03);
    CHECK_EQ(raw_keys_got[2], 0x04);
    CHECK_EQ(raw_keys_got[3], 0x7f);
    CHECK_EQ(raw_keys_got[4], KEY_UP);
    CHECK_EQ(raw_keys_got[5], KEY_DELETE);
    CHECK_EQ(raw_keys_got[6], 0xc3);                    // UTF-8 bytes as they come
    CHECK_EQ(raw_keys_got[7], 0xa9);
    CHECK_OUT("");                                      // nothing echoed
    CHECK_EQ(raw_cancels, 0);
    CHECK_EQ(fake.logouts, 0);
    CHECK_EQ(n_executed, 1);
}

// A job that reads its own input (shell_run_bytes), from the step of an ordinary one.
static char bytes_got[64];
static size_t n_bytes_got;
static int bytes_steps, bytes_key;

static void bytes_on_key(shell_t *s, int key, void *arg) {
    (void)s, (void)arg;
    bytes_key = key;
}
static bool bytes_step(shell_t *s, void *arg, bool cancel) {
    if (cancel)
        return false;
    if (!bytes_steps++) {
        shell_run_bytes(s, bytes_step, bytes_on_key, arg);
        return true;
    }
    int n = shell_read_bytes(s, bytes_got + n_bytes_got, 20);
    n_bytes_got += n > 0 ? (size_t)n : 0;
    shell_job_wait_until(s, shell_now_us() + 10000000);
    return !memchr(bytes_got, 'Q', n_bytes_got);
}

TEST(bytes_job_reads_what_is_typed_as_it_is) {
    start(&io_plain);
    n_bytes_got = 0;
    bytes_steps = bytes_key = 0;
    shell_run_job(&sh, bytes_step, NULL);
    clear_out();
    type("ab");                                         // ahead of it: kept for it
    shell_poll(&sh);
    type("\r\n\x03\x1b[A~\x1a");
    for (int i = 0; i < 6; i++)
        shell_poll(&sh);                                // at every pass, though it waits
    CHECK_EQ(n_bytes_got, 10);
    CHECK(!memcmp(bytes_got, "ab\r\n\x03\x1b[A~\x1a", 10));
    shell_raw_key(&sh, KEY_RESIZED);
    CHECK_EQ(bytes_key, KEY_RESIZED);
    CHECK_OUT("");
    type("Q");
    for (int i = 0; i < 3; i++)
        shell_poll(&sh);
    CHECK(!shell_job_running(&sh));
    type("raw\r");                                      // the next raw job gets keys again
    type("\x1b[A");
    CHECK_EQ(n_raw_keys, 1);
    shell_end(&sh);
}

TEST(raw_enter_is_cr) {
    start(&io_plain);
    type("raw\r");
    type("\r\n\n\r");                                   // CRLF, LF, CR
    CHECK_EQ(n_raw_keys, 3);
    CHECK_EQ(raw_keys_got[0], '\r');
    CHECK_EQ(raw_keys_got[1], '\r');
    CHECK_EQ(raw_keys_got[2], '\r');
    type("\n");                                         // LF of a CRLF split across reads
    CHECK_EQ(n_raw_keys, 3);
}

TEST(raw_job_ends_with_its_step) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    type("x\x11");                                      // Ctrl-Q: the step after it finishes
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(raw_cancels, 0);
    CHECK_OUT("sos> ");
    type("ls\r");                                       // a command again
    CHECK_EQ(n_executed, 2);
    CHECK(!strcmp(executed[1], "ls"));
}

TEST(raw_job_gets_rest_of_command_read) {
    start(&io_plain);
    type("raw\rab\x1b[");                               // typed with the command
    CHECK_EQ(n_raw_keys, 0);
    type("B");                                           // sequence completed in the next read
    CHECK_EQ(n_raw_keys, 3);
    CHECK_EQ(raw_keys_got[0], 'a');
    CHECK_EQ(raw_keys_got[1], 'b');
    CHECK_EQ(raw_keys_got[2], KEY_DOWN);
}

// #1079: the main loop's sleep is skipped after a pass in which a step asked; the flag is the
// pass's (taking it clears it).
TEST(hurry_is_cleared_by_taking_it) {
    start(&io_plain);
    (void)hurry_take();
    CHECK(!hurry_take());
    shell_job_ready(&sh);
    CHECK(hurry_take());
    CHECK(!hurry_take());                         // the next pass sleeps again
}

// Polls until the job ends, taking the flag after each pass as the main loop does: how many
// passes asked for no sleep.
static int hurried_passes(void) {
    int hurried = hurry_take();                   // the pass that started it
    for (int i = 0; i < 20 && shell_job_running(&sh); i++) {
        feed("");
        hurried += hurry_take();
    }
    CHECK(!shell_job_running(&sh));
    return hurried;
}

TEST(a_job_with_items_ready_hurries_until_its_last_step) {
    start(&io_plain);
    (void)hurry_take();
    type("hurryjob\r");
    CHECK_EQ(hurried_passes(), 3);          // its first step, then three items: none after 3
    CHECK(!hurry_take());                         // the job has ended: sleep again
}

TEST(a_waiting_job_hurries_only_for_its_first_step) {
    start(&io_plain);
    (void)hurry_take();
    type("waitjob\r");
    CHECK_EQ(hurried_passes(), 1);                      // only for its first step
}

TEST(raw_input_is_bounded_per_pass) {
    static char lots[600];
    memset(lots, 'z', sizeof(lots));
    start(&io_plain);
    type("raw\r");
    fake.in = lots;
    fake.in_len = sizeof(lots);
    fake.in_pos = 0;
    shell_poll(&sh);
    CHECK(fake.in_pos >= 256 && fake.in_pos < sizeof(lots));
    CHECK_EQ(raw_steps, 1);                             // a step after each bounded batch
    while (fake.in_pos < fake.in_len)
        shell_poll(&sh);
    CHECK_EQ(n_raw_keys, (int)sizeof(lots));
}

TEST(shell_end_cancels_raw_job) {
    start(&io_plain);
    type("raw\r");
    type("q");
    shell_end(&sh);
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(raw_cancels, 1);
    start(&io_plain);                                   // next session: lines again
    type("ab\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "ab"));
}

TEST(raw_mode_and_redraw) {
    start(&io_plain);
    CHECK(!shell_raw_mode(&sh));
    job_steps = 2;
    job_partial = false;
    type("job\r");
    CHECK(!shell_raw_mode(&sh));                        // a plain job isn't raw
    type("");
    type("");
    type("raw\r");
    CHECK(shell_raw_mode(&sh));
    clear_out();
    shell_hide_input(&sh);                              // log output around a raw job: nothing
    shell_show_input(&sh);
    CHECK_OUT("");
    type("\x11");
    CHECK(!shell_raw_mode(&sh));
}

TEST(plain_job_after_raw_job_still_stashes) {
    start(&io_plain);
    type("raw\r");
    type("\x11");
    CHECK(!shell_job_running(&sh));
    job_steps = 2;
    job_partial = false;
    type("job\r");
    type("ls\r");                                       // a plain job keeps input for later
    CHECK_EQ(n_raw_keys, 1);
    type("");                                           // step 2: the job ends
    type("");                                           // then the kept line runs
    CHECK_EQ(n_executed, 3);
    CHECK(!strcmp(executed[2], "ls"));
}

// UTF-8 is taken into the line (a Wi-Fi network named "Mjölnir"); Backspace removes a whole
// character, and as many columns as it takes.
TEST(utf8_characters_are_taken) {
    start(&io_plain);
    type("wifi Mj\xc3\xb6lnir\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "wifi Mj\xc3\xb6lnir"));
    CHECK_OUT("wifi Mj\xc3\xb6lnir\n<wifi Mj\xc3\xb6lnir>\nsos> ");
}

TEST(utf8_byte_at_a_time) {
    fake.chunk = 0;
    start(&io_plain);
    fake.chunk = 1;
    type("\xe2\x82\xac" "5\r");                                // euro sign, three bytes
    CHECK(!strcmp(executed[0], "\xe2\x82\xac" "5"));
}

TEST(backspace_removes_a_whole_utf8_character) {
    start(&io_plain);
    type("a\xc3\xb6");                                         // ö then Backspace
    type("\x7f");
    type("b\r");
    CHECK(!strcmp(executed[0], "ab"));
    CHECK_OUT("a\xc3\xb6\b \bb\n<ab>\nsos> ");
    start(&io_plain);
    type("\xe4\xb8\xad");                                      // a wide CJK character: 2 columns
    type("\x7f\r");
    CHECK_EQ(n_executed, 0);
    CHECK_OUT("\xe4\xb8\xad\b \b\b \b\nsos> ");
}

TEST(broken_utf8_is_dropped) {
    start(&io_plain);
    type("a\xb6" "b\xc3" "c\xc0\xaf" "d\xf8" "e\xc3\r");     // stray, cut short, overlong, invalid
    CHECK(!strcmp(executed[0], "abcde"));
    start(&io_plain);
    type("x\xc3\xff\xc3\xc1\xc3\xf5\r");                 // invalid bytes can't continue one
    CHECK(!strcmp(executed[0], "x"));
    start(&io_plain);
    type("y\xc3\xff\xb6\r");                              // ...nor end it: the ö still completes
    CHECK(!strcmp(executed[0], "y\xc3\xb6"));
}

TEST(utf8_character_must_fit_the_line) {
    char in[SHELL_LINE_MAX + 4];
    memset(in, 'x', SHELL_LINE_MAX - 1);
    memcpy(in + SHELL_LINE_MAX - 1, "\xc3\xb6\r", 3);         // one byte of room: ö doesn't fit
    start(&io_plain);
    type_n(in, SHELL_LINE_MAX + 2);
    CHECK_EQ(n_executed, 0);                                // the ö was lost: refused
    CHECK(strstr(fake.out, "line over 256 bytes; not run\n"));
    // A loss in the middle: the ö doesn't fit, a 1-byte x after it does. Still refused.
    start(&io_plain);
    memset(in, 'x', SHELL_LINE_MAX - 1);
    memcpy(in + SHELL_LINE_MAX - 1, "\xc3\xb6" "x\r", 4);
    type_n(in, SHELL_LINE_MAX + 3);
    CHECK_EQ(n_executed, 0);
    CHECK(strstr(fake.out, "line over 256 bytes; not run\n"));
}

// --- command history (Up/Down) ---------------------------------------------------------------

#define UP "\x1b[A"
#define DOWN "\x1b[B"

// Does the history hold this text anywhere?
static bool history_has(const char *text) {
    size_t n = strlen(text);
    for (size_t i = 0; i + n <= sizeof(sh.hist.buf); i++)
        if (!memcmp(sh.hist.buf + i, text, n))
            return true;
    return false;
}

// Is the line being typed exactly this?
static bool line_is(const char *text) {
    return sh.le.len == strlen(text) && !memcmp(sh.le.text, text, sh.le.len);
}

TEST(up_recalls_previous_commands) {
    start(&io_plain);
    type("one\rtwo\r");
    clear_out();
    type(UP);
    CHECK_OUT("\r\x1b[Ksos> two");                 // the line is cleared and redrawn
    CHECK(line_is("two"));
    type(UP);
    CHECK(line_is("one"));
    type("\r");
    CHECK_EQ(n_executed, 3);
    CHECK(!strcmp(executed[2], "one"));
}

TEST(up_stops_at_the_oldest) {
    start(&io_plain);
    type("one\rtwo\r" UP UP);
    clear_out();
    type(UP);                                        // nothing older: nothing happens
    CHECK_OUT("");
    CHECK(line_is("one"));
}

TEST(down_goes_forward_then_back_to_the_draft) {
    start(&io_plain);
    type("one\rtwo\rdra");
    type(UP UP);
    CHECK(line_is("one"));
    type(DOWN);
    CHECK(line_is("two"));
    clear_out();
    type(DOWN);                                      // past the newest: what was being typed
    CHECK_OUT("\r\x1b[Ksos> dra");
    CHECK(line_is("dra"));
    clear_out();
    type(DOWN);                                      // and no further
    CHECK_OUT("");
    type("ft\r");
    CHECK(!strcmp(executed[2], "draft"));
}

TEST(up_and_down_with_no_history_do_nothing) {
    start(&io_plain);
    type("ab" UP DOWN "c\r");
    CHECK(!strcmp(executed[0], "abc"));
    CHECK_OUT("abc\n<abc>\nsos> ");
}

TEST(history_keeps_commands_trimmed_and_skips_repeats) {
    start(&io_plain);
    type("  ls  \rls\r\r   \rpwd\rpwd\r");
    type(UP);
    CHECK(line_is("pwd"));
    type(UP);
    CHECK(line_is("ls"));                            // one "ls", one "pwd"; no empty lines
    clear_out();
    type(UP);
    CHECK_OUT("");
}

TEST(an_edited_recalled_line_is_a_new_command) {
    start(&io_plain);
    type("one\rtwo\r" UP "\x7f" "o\r");             // "two" recalled, edited to "two" -> "tw" + "o"
    CHECK(!strcmp(executed[2], "two"));
    type(UP "x\r");
    CHECK(!strcmp(executed[3], "twox"));
    type(UP);
    CHECK(line_is("twox"));
    type(UP);
    CHECK(line_is("two"));                           // the repeat of "two" wasn't stored twice
    type(UP);
    CHECK(line_is("one"));
}

TEST(ctrl_c_after_up_starts_again_from_the_newest) {
    start(&io_plain);
    type("one\rtwo\r" UP UP "\x03");
    CHECK_EQ(sh.le.len, 0);
    type(UP);
    CHECK(line_is("two"));
}

TEST(answers_are_not_in_the_history) {
    start_ask(&io_plain);
    type("passwd\r");
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("hunter22\r");
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    clear_out();
    type(UP);                                        // during a question: nothing
    CHECK_OUT("");
    CHECK_EQ(sh.le.len, 0);
    type("bob\r");
    CHECK_EQ(n_answers, 2);
    type(UP);
    CHECK(line_is("passwd"));                        // only the command
    clear_out();
    type(UP);
    CHECK_OUT("");
    CHECK(!history_has("hunter22"));
    CHECK(!history_has("bob"));
}

TEST(history_is_per_session_and_wiped) {
    start(&io_plain);
    type("secret-cmd\r");
    start(&io_plain);                                // a new session (shell_init)
    clear_out();
    type(UP);
    CHECK_OUT("");
    type("again\r");
    shell_discard_input(&sh);                        // the console locking itself
    type(UP);
    CHECK_EQ(sh.le.len, 0);
    CHECK_EQ(sh.hist.len, 0);
    type("third\r");
    shell_clear_history(&sh);                        // `logout` on the console
    type(UP);
    CHECK_EQ(sh.le.len, 0);
    for (size_t i = 0; i < sizeof(sh.hist.buf); i++)
        CHECK(sh.hist.buf[i] == 0);
}

TEST(oldest_commands_make_room) {
    start(&io_plain);
    char cmd[120];
    for (int i = 0; i < 20; i++) {                   // each 101 bytes stored: 10 fit in 1024
        snprintf(cmd, sizeof(cmd), "c%02d%097d\r", i, 0);
        type_n(cmd, strlen(cmd));
    }
    CHECK(sh.hist.len <= sizeof(sh.hist.buf));
    int seen = 0;
    char newest[4] = "", oldest[4] = "";
    for (;;) {
        clear_out();
        type(UP);
        if (!fake.out_len)
            break;
        if (!seen)
            memcpy(newest, sh.le.text, 3);
        memcpy(oldest, sh.le.text, 3);
        seen++;
    }
    CHECK_EQ(seen, 10);
    CHECK(!memcmp(newest, "c19", 3));
    CHECK(!memcmp(oldest, "c10", 3));
}

TEST(shell_end_wipes_the_history) {
    start(&io_plain);
    type("one\r");
    shell_end(&sh);                                  // the SSH session ended
    CHECK_EQ(sh.hist.len, 0);
    CHECK(!history_has("one"));
}

TEST(keys_that_change_nothing_keep_the_recall) {
    start(&io_plain);
    type("one\rtwo\rthree\r" UP UP);
    CHECK(line_is("two"));
    type("\t" "\x04" "\x01");                         // Tab, Ctrl-D on a line, Ctrl-A: ignored
    type(UP);
    CHECK(line_is("one"));                           // still going back, not from the newest
    type("x" UP);                                    // a real edit: Up starts again
    CHECK(line_is("three"));
}

TEST(cancelling_a_secret_question_wipes_the_half_typed_answer) {
    start_ask(&io_plain);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("hunt");
    shell_cancel_question(&sh);
    CHECK_EQ(sh.le.len, 0);
    for (size_t i = 0; i < sizeof(sh.le.text); i++)
        CHECK(sh.le.text[i] == 0);
    type("\r");
    CHECK_EQ(n_executed, 0);                         // nothing ran as a command
    CHECK(!history_has("hunt"));
}

TEST(history_on_a_crlf_channel) {
    start(&io_crlf);
    type("one\r");
    clear_out();
    type(UP);
    CHECK_OUT("\r\x1b[Ksos> one");
}

// --- Tab completion ----------------------------------------------------------------------------

TEST(tab_completes_a_unique_command_and_adds_a_space) {
    start(&io_plain);
    type("ti\t");
    CHECK_OUT("timectl ");
    CHECK(line_is("timectl "));
    type("\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "timectl"));
}

TEST(tab_completes_from_both_tables) {
    start(&io_plain);
    type("li\t");
    CHECK(line_is("lid "));
}

TEST(tab_extends_to_what_the_matches_share) {
    start(&io_plain);
    type("timectl st\t");                            // stats, status
    CHECK_OUT("timectl stat");                       // no space: not a whole word yet
    CHECK(line_is("timectl stat"));
    clear_out();
    type("\t");                                      // can't go further: the bell, not a list
    CHECK_OUT("\a");
    type("u\t");
    CHECK(line_is("timectl status "));
}

TEST(tab_rings_then_lists_when_it_cant_extend) {
    start(&io_plain);
    type("h\t");
    CHECK_OUT("h\a");                                // help, hostname: nothing in common
    CHECK(line_is("h"));
    clear_out();
    type("\t");
    CHECK_OUT("\nhelp      hostname\nsos> h");      // columns, no trailing spaces
    CHECK(line_is("h"));
    clear_out();
    type("\t");                                      // and again
    CHECK_OUT("\a");
}

TEST(tab_another_key_in_between_starts_over) {
    start(&io_plain);
    type("h\t" "\x1b[A" "\t");                       // Up (no history) between the Tabs
    CHECK_OUT("h\a\a");
}

TEST(tab_on_an_empty_line_lists_the_commands) {
    start(&io_plain);
    type("\t\t");
    // Not setup (admin only), not ? (hidden).
    CHECK_OUT("\a\nhelp      hostname  timectl   web       key       ls        lid       log\n"
              "cat       cd        echo\nsos> ");
    start(&io_admin);
    type("\t\t");
    CHECK_OUT("\a\nhelp      hostname  timectl   setup     web       key       ls        lid\n"
              "log       cat       cd        echo\nroot@sos# ");
}

TEST(tab_list_wraps_rows_on_a_crlf_channel) {
    start(&io_crlf);
    type("l\t\t");
    CHECK_OUT("l\a\r\nls   lid  log\r\nsos> l");
}

TEST(tab_completes_subcommands) {
    start(&io_plain);
    type("timectl s\t");
    CHECK(line_is("timectl s"));                     // sync, server
    type("y\t");
    CHECK(line_is("timectl sync "));
    start(&io_plain);
    type("log c\t");
    CHECK(line_is("log console "));
    type("w\t");
    CHECK(line_is("log console warning "));
}

TEST(tab_completes_pipeline_stages_and_their_options) {
    start(&io_plain);
    type("ls | \t\t");                             // the stage names, not the commands
    CHECK(strstr(fake.out, "grep  head  more  tail  tee   wc") != NULL);
    CHECK(line_is("ls | "));
    start(&io_plain);
    type("cat docs/x | gr\t");                       // after a path command too
    CHECK(line_is("cat docs/x | grep "));
    type("-\t\t");
    CHECK(strstr(fake.out, "-i  -n  -q  -v") != NULL);
    type("v\t");
    CHECK(line_is("cat docs/x | grep -v "));
    type("fox | w\t");
    CHECK(line_is("cat docs/x | grep -v fox | wc "));
    start(&io_plain);
    type("timectl sync|m\t");                       // no space needed after the '|'
    CHECK(line_is("timectl sync|more "));
    start(&io_plain);
    type("ls | head \t");                           // a count: nothing to offer
    CHECK(line_is("ls | head "));
    start(&io_plain);
    type("ls | x \t");                              // not a stage: as without the '|'
    CHECK(line_is("ls | x "));
}

TEST(tab_completes_tee_and_its_paths) {
    start(&io_plain);
    type("ls | te\t");
    CHECK(line_is("ls | tee "));
    type("-\t");
    CHECK(line_is("ls | tee -a "));
    type("rea\t");                                // a path on the card, after the option too
    CHECK(line_is("ls | tee -a readme.txt "));
    start(&io_plain);
    type("ls | tee do\t");
    CHECK(line_is("ls | tee docs/"));
}

TEST(tab_lists_subcommands_without_hidden_ones) {
    start(&io_plain);
    type("timectl \t");                              // all four start with s
    CHECK_OUT("timectl s");
    clear_out();
    type("\t\t");
    CHECK_OUT("\a\nsync    server  stats   status\nsos> timectl s");
}

TEST(tab_admin_words_only_on_an_admin_channel) {
    start(&io_plain);
    type("se\t");
    CHECK_OUT("se\a");
    type("\x7f\x7f" "timectl sync \t");
    CHECK(line_is("timectl sync "));
    CHECK(fake.out[fake.out_len - 1] == '\a');
    start(&io_admin);
    type("se\t");
    CHECK(line_is("setup "));
    start(&io_admin);
    type("timectl sync \t");
    CHECK(line_is("timectl sync sntp "));
}

TEST(tab_nothing_after_unknown_words_or_free_text) {
    start(&io_plain);
    type("foo b\t");
    CHECK_OUT("foo b\a");
    start(&io_plain);
    type("help x\t");                                // help takes no words
    CHECK_OUT("help x\a");
    start(&io_plain);
    type("timectl server default \t");               // nothing after default
    CHECK_OUT("timectl server default \a");
    start(&io_plain);
    type("ls \t");                                   // file names: not (yet)
    CHECK_OUT("ls \a");
}

TEST(tab_spaces_before_and_between_words) {
    start(&io_plain);
    type("  ti\t");
    CHECK(line_is("  timectl "));
    type(" sy\t");
    CHECK(line_is("  timectl  sync "));
}

TEST(tab_does_not_overflow_the_line) {
    char in[SHELL_LINE_MAX];
    start(&io_plain);
    memset(in, ' ', SHELL_LINE_MAX - 4);
    memcpy(in + SHELL_LINE_MAX - 4, "ti\t", 3);      // 254 bytes, "mectl " would make 260
    type_n(in, SHELL_LINE_MAX - 1);
    CHECK_EQ(sh.le.len, SHELL_LINE_MAX - 2);
    CHECK(fake.out[fake.out_len - 1] == '\a');
    start(&io_plain);
    memset(in, ' ', SHELL_LINE_MAX - 8);
    memcpy(in + SHELL_LINE_MAX - 8, "ti\t", 3);      // exactly fills it
    type_n(in, SHELL_LINE_MAX - 5);
    CHECK_EQ(sh.le.len, SHELL_LINE_MAX);
}

TEST(tab_does_nothing_in_a_question) {
    start_ask(&io_plain);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("ti\t\t");
    CHECK_OUT("");                                   // not even a bell
    CHECK_EQ(sh.le.len, 2);
    type("\r");
    CHECK_EQ(n_answers, 1);
    CHECK(!strcmp(answers[0], "ti"));
    start_ask(&io_plain);
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    type("ti\t");
    CHECK_OUT("ti");
}

TEST(tab_does_nothing_without_tables) {
    start(&io_plain);
    no_tables = true;
    type("ti\t\t");
    CHECK_OUT("ti");
    CHECK(line_is("ti"));
}

TEST(tab_completion_after_up_is_a_new_command) {
    start(&io_plain);
    type("ls\r" "timectl sy\r" UP);
    CHECK(line_is("timectl sy"));
    type("\t");
    CHECK(line_is("timectl sync "));
    type(UP);                                        // an edit: Up starts again from the newest
    CHECK(line_is("timectl sy"));
}

TEST(tab_completes_a_file_name) {
    start(&io_plain);
    type("cat r\t");
    CHECK(line_is("cat readme.txt "));
    CHECK(!strcmp(listed, ""));                       // the working directory
}

TEST(tab_completes_a_directory_with_a_slash_then_inside_it) {
    start(&io_plain);
    type("cat do\t");
    CHECK_OUT("cat docs/");                          // no space: the path goes on
    type("g\t");                                     // guide.txt, gui: as far as they agree
    CHECK(line_is("cat docs/gui"));
    CHECK(!strcmp(listed, "docs/"));
    clear_out();
    type("\t\t");
    CHECK_OUT("\a\nguide.txt  gui/\nsos> cat docs/gui");
}

TEST(tab_lists_names_with_a_slash_after_directories) {
    start(&io_plain);
    type("cat d\t\t");
    CHECK_OUT("cat d\a\ndocs/  data/\nsos> cat d");
}

TEST(tab_offers_only_directories_where_one_is_wanted) {
    start(&io_plain);
    type("cd \t");                                   // docs, data, u, big: nothing in common
    clear_out();
    type("\t");
    CHECK_OUT("\ndocs/  data/  u/     big/\nsos> cd ");
    start(&io_plain);
    type("cd r\t");                                  // readme.txt is a file
    CHECK_OUT("cd r\a");
}

TEST(tab_completes_every_path_argument) {
    start(&io_plain);
    type("cat readme.txt do\t");
    CHECK(line_is("cat readme.txt docs/"));
}

TEST(tab_paths_relative_to_the_working_directory_and_absolute) {
    start(&io_plain);
    strcpy(sh.cwd, "/docs");
    type("cat gu\t");
    CHECK(line_is("cat gui"));
    type(" ../r\t");
    CHECK(line_is("cat gui ../readme.txt "));
    type("/data/\t");
    CHECK(line_is("cat gui ../readme.txt /data/x.csv "));
}

TEST(tab_skips_names_it_cannot_type_or_show) {
    start(&io_plain);
    type("cat my\t");                                // "my file": offered since #207, escaped
    CHECK_OUT("cat my\\ file ");
    start(&io_plain);
    type("cat es\t");                                // an escape sequence
    CHECK_OUT("cat es\a");
    start(&io_plain);
    type("cat u/b\t");                               // a C1 control in UTF-8 (CSI)
    CHECK_OUT("cat u/b\a");
}

TEST(tab_skips_names_that_look_like_something_else) {
    start(&io_plain);
    type("cat look/s\t");                            // a right-to-left override
    CHECK_OUT("cat look/s\a");
    start(&io_plain);
    type("cat look/a\t");                            // only "ab" is offered
    CHECK(line_is("cat look/ab "));
    start(&io_plain);
    type("cat look/\t");
    CHECK(line_is("cat look/ab "));                  // not U+FEFF c
}

// A name is its bytes on the card (ext4): Tab offers the names that start with what was typed,
// case included.
TEST(tab_file_names_match_by_their_bytes) {
    start(&io_plain);
    type("cat case/x.b\t");                          // x.Bin: another name
    CHECK_OUT("cat case/x.b\a");
    start(&io_plain);
    type("cat case/x.B\t");
    CHECK(line_is("cat case/x.Bin "));
    start(&io_plain);
    type("cat case/read\t");                         // README.TXT, ReadMe.md: neither
    CHECK_OUT("cat case/read\a");
    start(&io_plain);
    type("cat case/Re\t");
    CHECK(line_is("cat case/ReadMe.md "));
    start(&io_plain);
    type("cat case/RE\t");
    CHECK(line_is("cat case/README.TXT "));
    start(&io_plain);
    type("cat case/readme.txt\t");                   // whole, but in another case
    CHECK_OUT("cat case/readme.txt\a");
    start(&io_plain);
    type("cd case/d\t");
    CHECK_OUT("cd case/d\a");
    start(&io_plain);
    type("cd case/D\t");
    CHECK(line_is("cd case/Docs/"));
    start(&io_plain);
    type("cat case/\xc3\xb6\t");                     // ö doesn't match Ö
    CHECK_OUT("cat case/\xc3\xb6\a");
    start(&io_plain);
    type("cat case/\xc3\x96\t");
    CHECK(line_is("cat case/\xc3\x96l.txt "));
}

TEST(tab_commands_stay_case_sensitive) {
    start(&io_plain);
    type("TI\t");
    CHECK_OUT("TI\a");
    start(&io_plain);
    type("timectl SY\t");
    CHECK_OUT("timectl SY\a");
}

TEST(tab_completes_the_file_after_echo_redirect) {
    start(&io_plain);
    type("echo hi > r\t");
    CHECK(line_is("echo hi > readme.txt "));
    start(&io_plain);
    type("echo hi >> do\t");
    CHECK(line_is("echo hi >> docs/"));
    start(&io_plain);
    type("echo hi>r\t");                             // no spaces: echo still writes to it
    CHECK(line_is("echo hi>readme.txt "));
    start(&io_plain);
    type("echo a > b >r\t");                         // an error once run, but a path
    CHECK(line_is("echo a > b >readme.txt "));
    start(&io_plain);
    type("echo hi > case/RE\t");                     // as for other paths
    CHECK(line_is("echo hi > case/README.TXT "));
    start(&io_plain);
    type("echo a>b\t");                              // a '>' inside the text, no spaces at all
    CHECK(line_is("echo a>big/"));
    start(&io_plain);
    type("echo a >> r\t");                           // append: the name after the last '>'
    CHECK(line_is("echo a >> readme.txt "));
    start(&io_plain);
    type("echo > \t\t");                             // nothing typed yet: the working directory
    CHECK(strstr(fake.out, "readme.txt") != NULL);
}

// A name with a backslash, a quote or $? in it, whatever of it was typed and how: the line means the name.
TEST(tab_spells_a_name_that_means_itself) {
    static const struct { const char *typed, *name; } t[] = {
        {"\"/bs/a", "a\\\"b"}, {"\"/bs/a\\", "a\\\"b"}, {"\"/bs/a\\\\", "a\\\"b"}, {"/bs/a", "a\\\"b"}, {"'/bs/a\\", "a\\\"b"},
        {"\"/bs/c", "c\\\\d"}, {"\"/bs/c\\", "c\\\\d"}, {"\"/bs/c\\\\", "c\\\\d"}, {"\"/bs/c\\\\\\", "c\\\\d"}, {"/bs/c\\\\", "c\\\\d"},
        {"\"/bs/e", "e$?f"}, {"\"/bs/e$", "e$?f"}, {"/bs/e", "e$?f"}, {"/bs/e$", "e$?f"}, {"'/bs/e$", "e$?f"},
        {"\"/bs/g", "g\\$?h"}, {"\"/bs/g\\", "g\\$?h"}, {"\"/bs/g\\\\$", "g\\$?h"}, {"/bs/g", "g\\$?h"},
        {"\"/bs/i", "i\\j"}, {"\"/bs/i\\", "i\\j"}, {"\"/bs/k", "k\\"},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start(&io_plain);
        type("cat ");
        feed(t[i].typed);
        type("\t");
        const char q[2] = {strchr("\"'", t[i].typed[0]) ? t[i].typed[0] : '\0', '\0'};
        if (*q)
            feed(q);
        char line[SHELL_LINE_MAX + 1];
        snprintf(line, sizeof(line), "%.*s", (int)sh.le.len, sh.le.text);
        CHECK(words_put_status(line, SIZE_MAX, sizeof(line), 7));
        words_t w;
        const bool ok = !words_split(line, &w) && w.n == 2 && !strncmp(w.v[1], "/bs/", 4) && !strcmp(w.v[1] + 4, t[i].name);
        if (!ok)
            fprintf(stderr, "  %s: %.*s\n", t[i].typed, (int)sh.le.len, sh.le.text);
        CHECK(ok);
    }
}

TEST(tab_echo_text_is_free) {
    start(&io_plain);
    type("echo r\t");                                // no '>': text, not a path
    CHECK_OUT("echo r\a");
    start(&io_plain);
    type("echo hi > my f\t");                        // a word after the redirect's path
    CHECK_OUT("echo hi > my f\a");
    start(&io_plain);
    type("echo hi > readme.txt and\t");
    CHECK_OUT("echo hi > readme.txt and\a");
}

// 2>&1 is an operator, not a path that starts with &: such a name is quoted.
TEST(tab_offers_no_file_for_2_to_1) {
    static const char *const none[] = {"echo hi 2>&1", "echo hi 2>&", "echo hi >&1", "echo hi > &1"};
    for (size_t i = 0; i < sizeof(none) / sizeof(none[0]); i++) {
        start(&io_plain);
        strcpy(sh.cwd, "/amp");
        feed(none[i]);
        type("\t");
        CHECK(line_is(none[i]));
    }
    start(&io_plain);
    strcpy(sh.cwd, "/amp");
    type("echo hi 2>\\&1x\t");
    CHECK(line_is("echo hi 2>\\&1x "));
    start(&io_plain);
    strcpy(sh.cwd, "/amp");
    type("echo hi 2>'&\t");
    CHECK(line_is("echo hi 2>'&1"));
}

TEST(tab_a_word_that_ends_with_nothing) {
    start(&io_plain);
    type("web g\t");
    CHECK(line_is("web get "));
    type("h\t");
    CHECK_OUT("web get https://");                   // no space: the URL goes on
    CHECK(line_is("web get https://"));
    clear_out();
    type("\t");                                      // complete already: nothing to add
    CHECK_OUT("");
}

TEST(tab_values_from_a_function) {
    start(&io_plain);
    type("key del 2\t");
    CHECK(line_is("key del 2 "));
    start(&io_plain);
    type("key del 1\t");                             // 1 and 12
    CHECK_OUT("key del 1\a");
    start(&io_plain);
    type("key del \t");
    clear_out();
    type("\t");
    // One a line with notes; the note's escape and line break can't reach the terminal.
    // "a b" too since #207: a value with a space is offered, and escaped on the line.
    CHECK_OUT("\n1    laptop\n2    evil.[2J x\n12\na b\nsos> key del ");
    start(&io_plain);
    type("key del a\t");
    CHECK_OUT("key del a\\ b ");
    start(&io_plain);
    type("key del 2 \t");                            // nothing after a value
    CHECK_OUT("key del 2 \a");
}

// A question's completer, like the SSID question's: names with spaces and signal notes, one
// that would clear the screen, and a "still scanning" answer.
static bool ssids_partial;
static int ssids_calls;
static bool t_ssids(shell_t *s, shell_value_fn fn, void *arg) {
    (void)s;
    ssids_calls++;
    char note[16];
    static const struct { const char *ssid; int rssi; } nets[] = {
        {"Home Net", -40}, {"Hotel Guest", -70}, {"Ho\x1b[2J", -50}, {"Cafe", -60},
        // Would look like another name: spaces at an end, or two in a row.
        {"Cafe ", -45}, {" Cafe", -45}, {"Home  Net", -45}};
    for (int i = 0; i < 7; i++) {
        snprintf(note, sizeof(note), "%d dBm", nets[i].rssi);
        fn(nets[i].ssid, note, arg);
    }
    return ssids_partial;
}

TEST(tab_completes_a_question_from_its_completer) {
    start_ask(&io_plain);
    ssids_partial = false;
    shell_ask(&sh, "SSID: ", false, on_answer, NULL);
    shell_ask_complete(&sh, t_ssids);
    type("C\t");
    CHECK(line_is("Cafe"));                          // nothing after it: Enter sends it
    CHECK_OUT("Cafe");                               // "C" typed, "afe" from Tab
    type("\r");
    CHECK_EQ(n_answers, 1);
    CHECK(!strcmp(answers[0], "Cafe"));
}

TEST(tab_question_answers_hold_spaces) {
    start_ask(&io_plain);
    ssids_partial = false;
    shell_ask(&sh, "SSID: ", false, on_answer, NULL);
    shell_ask_complete(&sh, t_ssids);
    type("H\t");                                     // Home Net, Hotel Guest: not the escape one
    CHECK(line_is("Ho"));
    type("m\t");
    CHECK(line_is("Home Net"));
    start_ask(&io_plain);
    shell_ask(&sh, "SSID: ", false, on_answer, NULL);
    shell_ask_complete(&sh, t_ssids);
    type("Ho\t");
    clear_out();
    type("\t");
    CHECK_OUT("\nHome Net     -40 dBm\nHotel Guest  -70 dBm\nSSID: Ho");
}

TEST(tab_question_list_still_growing) {
    start_ask(&io_plain);
    ssids_partial = true;                            // the scan is still running
    shell_ask(&sh, "SSID: ", false, on_answer, NULL);
    shell_ask_complete(&sh, t_ssids);
    type("C\t");                                     // only Cafe so far: not completed yet
    CHECK_OUT("C\a");
    clear_out();
    type("\t");
    CHECK_OUT("\nCafe  -60 dBm\n(more may come: Tab again in a moment)\nSSID: C");
    ssids_partial = false;                           // scan done
    type("\t");
    CHECK(line_is("Cafe"));
}

TEST(tab_never_completes_a_secret_question) {
    start_ask(&io_plain);
    ssids_calls = 0;
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    shell_ask_complete(&sh, t_ssids);                // refused
    CHECK(sh.ask.complete == NULL);
    type("C\t\t");
    CHECK_OUT("");
    CHECK_EQ(ssids_calls, 0);
    CHECK_EQ(sh.le.len, 1);
}

TEST(tab_question_completes_the_last_word_when_asked_to) {
    start_ask(&io_plain);
    ssids_partial = false;
    shell_ask(&sh, "> ", false, on_answer, NULL);
    shell_ask_complete_words(&sh, t_ssids);          // single words only: "Cafe" here
    type("at the C\t");
    CHECK(line_is("at the Cafe "));                  // a word gets a space
    type("H\t");                                     // Home Net, Hotel Guest: not one word
    CHECK_OUT("at the Cafe H\a");
    start_ask(&io_plain);
    ssids_calls = 0;
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    shell_ask_complete_words(&sh, t_ssids);          // refused, like shell_ask_complete
    CHECK(sh.ask.complete == NULL);
    type("C\t");
    CHECK_OUT("");
    CHECK_EQ(ssids_calls, 0);
}

// Like the Lua prompt's completer: dotted names.
static bool t_lua_names(shell_t *s, shell_value_fn fn, void *arg) {
    (void)s;
    fn("string.format", NULL, arg);
    fn("string.find", NULL, arg);
    fn("print", NULL, arg);
    return false;
}

TEST(tab_question_word_of_given_characters) {
    start_ask(&io_plain);
    shell_ask(&sh, "> ", false, on_answer, NULL);
    shell_ask_complete_chars(&sh, t_lua_names, "abcdefghijklmnopqrstuvwxyz.:");
    type("x = (pr\t");                               // the word starts after "("
    CHECK(line_is("x = (print"));                    // nothing added: '(' or '.' is up to you
    type(" .. string.fo\t");
    CHECK(line_is("x = (print .. string.format"));
    start_ask(&io_plain);
    shell_ask(&sh, "> ", false, on_answer, NULL);
    shell_ask_complete_chars(&sh, t_lua_names, "abcdefghijklmnopqrstuvwxyz.:");
    type("string.f\t");
    CHECK(line_is("string.f"));                      // format, find
    type("\t");
    CHECK_OUT("string.f\a\nstring.format  string.find\n> string.f");
}

TEST(tab_question_completer_ends_with_the_question) {
    start_ask(&io_plain);
    shell_ask(&sh, "SSID: ", false, on_answer, NULL);
    shell_ask_complete(&sh, t_ssids);
    type("\x03");                                    // cancelled
    CHECK(sh.ask.complete == NULL);
    type("ti\t");                                    // a command line again: the tables
    CHECK(line_is("timectl "));
    start_ask(&io_plain);
    shell_ask_complete(&sh, t_ssids);                // no question pending: ignored
    CHECK(sh.ask.complete == NULL);
    shell_ask(&sh, "SSID: ", false, on_answer, NULL);
    shell_ask_complete(&sh, t_ssids);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);    // the next question: not inherited
    CHECK(sh.ask.complete == NULL);
    shell_cancel_question(&sh);
    shell_ask(&sh, "SSID: ", false, on_answer, NULL);
    shell_ask_complete(&sh, t_ssids);
    shell_cancel_question(&sh);
    CHECK(sh.ask.complete == NULL);
}

TEST(tab_utf8_names) {
    start(&io_plain);
    type("cat u/M\t");
    CHECK(line_is("cat u/Mj\xc3\xb6lnir.txt "));
    start(&io_plain);
    type("cat u/\t");                                // é1, è2: the first byte is the same
    CHECK(line_is("cat u/"));                        // not half a character
    clear_out();
    type("\t");
    // Columns, not bytes: é1 takes 2 of them, Mjölnir.txt 11.
    CHECK_OUT("\n\xc3\xa9" "1           \xc3\xa8" "2           Mj\xc3\xb6lnir.txt\nsos> cat u/");
}

TEST(tab_in_a_directory_cut_short) {
    start(&io_plain);
    type("cat big/z\t");                             // zz, but there may be more z names
    CHECK_OUT("cat big/z\a");                        // not even extended: they may not share it
    clear_out();
    type("\t");
    CHECK_OUT("\nzz\n(more: too many names to list here)\nsos> cat big/z");
}

TEST(tab_no_card_or_no_such_directory) {
    start(&io_plain);
    type("cat nodir/\t");
    CHECK_OUT("cat nodir/\a");
    start(&io_plain);
    no_card = true;
    type("cat r\t");
    CHECK_OUT("cat r\a");
}

TEST(tab_words_and_file_names_together) {
    start(&io_plain);
    type("lid -b r\t");                              // -b takes a file
    CHECK(line_is("lid -b readme.txt "));
    start(&io_plain);
    type("lid n\t");
    CHECK(line_is("lid notes.md "));
}

// --- Tab with the shell's quoting (#207) -----------------------------------------------------

TEST(tab_completes_inside_an_open_quote_and_leaves_it_open) {
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat 'my f\t");
    CHECK(line_is("cat 'my file.txt"));             // no space: it would be in the name
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat \"my f\t");
    CHECK(line_is("cat \"my file.txt"));
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat 'my n\t");                            // a directory still ends in '/'
    CHECK(line_is("cat 'my notes/"));
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat 'it\t");                              // a quote in '...': closed, escaped, reopened
    CHECK(line_is("cat 'it'\\''s"));
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat \"it\t");                             // in "...": as it is
    CHECK(line_is("cat \"it's"));
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat \"a\t");                              // in "...": '|' and '>' as they are
    CHECK(line_is("cat \"a|b>c"));
}

TEST(tab_escapes_what_the_shell_would_split) {
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat my\\ f\t");
    CHECK(line_is("cat my\\ file.txt "));
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat i\t");
    CHECK(line_is("cat it\\'s "));
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat a\t");
    CHECK(line_is("cat a\\|b\\>c "));
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat my\\\t");                             // the line ends in '\': it escapes the space
    CHECK(line_is("cat my\\ "));
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat it\\'s\\\t");                         // whole, after a '\': no space added to it
    CHECK(line_is("cat it\\'s\\"));
    start(&io_plain);
    type("cat 'docs'/g\t");                         // a quoted directory part: listed de-quoted
    CHECK(line_is("cat 'docs'/gui"));
    CHECK(!strcmp(listed, "docs/"));
}

// What the line would read as a pattern, a bracket or a comment is escaped too, and the line then runs with that name.
TEST(tab_escapes_patterns_brackets_and_comments) {
    static const struct { const char *dir, *keys, *line, *runs; } t[] = {
        {"/marks", "cat ph\t", "cat photo\\ \\(1\\).jpg ", "cat photo (1).jpg"},
        {"/marks", "cat photo\\ \\(\t", "cat photo\\ \\(1\\).jpg ", "cat photo (1).jpg"},
        {"/marks", "cat s\t", "cat st\\*r ", "cat st*r"},
        {"/marks", "cat w\t", "cat wh\\?t ", "cat wh?t"},
        {"/marks", "cat 'ph\t'", "cat 'photo (1).jpg'", "cat photo (1).jpg"},
        {"/hash", "cat \t", "cat \\#notes ", "cat #notes"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start(&io_plain);
        strcpy(sh.cwd, t[i].dir);
        feed(t[i].keys);
        CHECK(line_is(t[i].line));
        n_executed = 0;
        type("\r");
        idle(3);
        CHECK(n_executed == 1 && !strcmp(executed[0], t[i].runs));
    }
}

TEST(tab_lists_names_with_spaces) {
    start(&io_plain);
    strcpy(sh.cwd, "/sp");
    type("cat m\t");                                // "my file.txt", "my notes": "my " shared
    CHECK(line_is("cat my\\ "));
    clear_out();
    type("\t\t");
    CHECK_OUT("\a\nmy file.txt  my notes/\nsos> cat my\\ ");
    type("n\t");
    CHECK(line_is("cat my\\ notes/"));
}

TEST(tab_redirect_and_pipe_only_when_unquoted) {
    start(&io_plain);
    type("echo \"a>b\" > do\t");                     // a path after the real '>'
    CHECK(line_is("echo \"a>b\" > docs/"));
    start(&io_plain);
    type("echo 'a|b' | gr\t");                       // a stage after the real '|'
    CHECK(line_is("echo 'a|b' | grep "));
    start(&io_plain);
    type("echo \"a>b\" r\t");                        // echo's text, not a path
    CHECK_OUT("echo \"a>b\" r\a");
    start(&io_plain);
    type("echo a\\>r\t");
    CHECK_OUT("echo a\\>r\a");
    start(&io_plain);
    type("echo 'a|b' gr\t");                         // not a stage
    CHECK_OUT("echo 'a|b' gr\a");
    start(&io_plain);
    type("cat 'a > r\t");                            // one quoted word: no such file
    CHECK_OUT("cat 'a > r\a");
    start(&io_plain);
    type("echo \"x | gr\t");
    CHECK_OUT("echo \"x | gr\a");
    start(&io_plain);
    type("echo hi > 'do\t");                         // a quoted path after a '>'
    CHECK(line_is("echo hi > 'docs/"));
    start(&io_plain);
    type("ls | 'gr\t");                              // a quoted stage name
    CHECK(line_is("ls | 'grep"));
}

TEST(tab_matches_earlier_words_de_quoted) {
    start(&io_plain);
    type("\"timectl\" sy\t");
    CHECK(line_is("\"timectl\" sync "));
    start(&io_plain);
    type("'timectl' st\t");
    CHECK(line_is("'timectl' stat"));
    start(&io_plain);
    type("ti\\mectl s\"y\"\t");                      // the word at the cursor too
    CHECK(line_is("ti\\mectl s\"y\"nc "));
    start(&io_plain);
    type("ls | \"grep\" -\t\t");
    CHECK(strstr(fake.out, "-i  -n  -q  -v") != NULL);
    start(&io_plain);
    type("\"ti me\" \t");                            // not a command
    CHECK_OUT("\"ti me\" \a");
}

TEST(tab_completion_keeps_the_quoting) {
    start(&io_plain);
    type("cat 'case/REA\t");
    CHECK(line_is("cat 'case/README.TXT"));          // the quote stays open
    start(&io_plain);
    type("cat case/RE\\A\t");                       // an escaped letter: still that letter
    CHECK(line_is("cat case/RE\\ADME.TXT "));
    start(&io_plain);
    type("cat \"case/x.\"B\t");
    CHECK(line_is("cat \"case/x.\"Bin "));
}

// --- the terminal sink: what reaches the terminal is text (docs/design/terminal-sink.md) -----

TEST(terminal_shows_controls_and_hidden_characters_as_dots) {
    start(&io_plain);
    type("hostile\r");
    CHECK_OUT("hostile\n" HOSTILE_SHOWN "sos> ");
}

TEST(terminal_filter_runs_before_crlf) {
    start(&io_crlf);
    shell_write(&sh, "a\nb\r\n", 5);              // the file's CR goes, the channel's stays
    CHECK_OUT("a\r\nb\r\n");
}

TEST(redirect_and_tee_keep_the_bytes) {
    start(&io_plain);
    type("hostile > /f\r");
    CHECK_OUT("hostile > /f\nsos> ");
    CHECK(tee_len == sizeof(HOSTILE) - 1 && !memcmp(tee_card, HOSTILE, tee_len));
    clear_out();
    type("hostile | tee /g\r");                     // the file raw, the screen filtered
    CHECK_OUT("hostile | tee /g\n" HOSTILE_SHOWN "sos> ");
    CHECK(tee_len == sizeof(HOSTILE) - 1 && !memcmp(tee_card, HOSTILE, tee_len));
    clear_out();
    type("hostile | grep red > /h\r");              // grep gets the bytes, and passes them on
    CHECK(!strcmp(tee_card, "\t\xc3\xa9\xe6\x97\xa5\xf0\x9f\x98\x80 \x1b[31mred\n"));
    clear_out();
    type("hostile | grep red\r");                   // ... and the terminal shows them as text
    CHECK_OUT("hostile | grep red\n\t\xc3\xa9\xe6\x97\xa5\xf0\x9f\x98\x80 .[31mred\nsos> ");
}

TEST(terminal_joins_a_character_split_between_writes) {
    start(&io_plain);
    type("split\r");
    CHECK_OUT("split\n\xc3\x96\nsos> ");
    clear_out();
    type("half\r");                                 // the cut character shows before the prompt
    CHECK_OUT("half\na.sos> ");
}

TEST(term_ctl_passes_unfiltered_and_not_into_a_pipe) {
    start(&io_crlf);
    type("ctl\r");
    CHECK_OUT("ctl\r\n\r\x1b[Kx\r\nsos> ");
    clear_out();
    type("ctl > /f\r");                             // nothing of it in the file, nor on screen
    CHECK_OUT("ctl > /f\r\nsos> ");
    CHECK(!strcmp(tee_card, "x\n"));
}

// `clear` (#671): the screen and the scrollback, on any terminal; nothing without one, nothing
// into a file or a pipe, and arguments are refused.
TEST(clear_sends_home_clear_and_scrollback_on_a_terminal) {
    start(&io_crlf);                                // SSH with a pty
    type("clear\r");
    CHECK_OUT("clear\r\n" CLEAR_SEQ "sos> ");
    start(&io_console);                             // the console, its width not asked yet
    type("clear\r");
    CHECK_OUT("clear\n" CLEAR_SEQ "sos> ");
}

TEST(clear_sends_nothing_without_a_terminal) {
    start(&io_noterm);                              // ssh -T (a detached shell: columns -1 too)
    type("clear\r");
    CHECK(!strstr(fake.out, "\x1b"));
    CHECK(strstr(fake.out, "sos> ") != NULL);
}

TEST(clear_sends_nothing_into_a_file_or_a_pipe) {
    start(&io_crlf);
    type("clear > /f\r");
    CHECK_OUT("clear > /f\r\nsos> ");
    CHECK(!strcmp(tee_card, ""));
    clear_out();
    type("clear | rd\r");
    run_out(10);
    CHECK_EQ(rd_len, 0);
    CHECK_OUT("clear | rd\r\nrd: 0 bytes\r\nsos> ");
}

TEST(clear_refuses_arguments) {
    start(&io_crlf);
    type("clear all\r");
    CHECK_OUT("clear all\r\nusage: clear\r\nsos> ");
}

TEST(rebind_drops_half_a_character_held_for_the_old_terminal) {
    start(&io_crlf);
    shell_write(&sh, "\xe2\x82", 2);               // held, waiting for its last byte
    CHECK_OUT("");
    shell_rebind(&sh, &io_crlf, &fake);
    shell_write(&sh, "z", 1);
    CHECK_OUT("z");                                 // no '.' on the new terminal
}

TEST(line_refuses_characters_the_terminal_would_not_show) {
    start(&io_plain);
    type("a\xe2\x80\xae" "b");                       // RIGHT-TO-LEFT OVERRIDE: not taken
    CHECK(line_is("ab"));
    CHECK_OUT("ab");
    type("\xc2\x9b\xe2\x80\x8b\xe0\x80\x80\xed\xa0\x80");   // C1, ZWSP, overlong, surrogate
    CHECK(line_is("ab"));
    CHECK_OUT("ab");
    type("\xc3");                                   // shown once whole
    CHECK_OUT("ab");
    type("\x96");
    CHECK(line_is("ab\xc3\x96"));
    CHECK_OUT("ab\xc3\x96");
    clear_out();
    type("\xe6\x97\xa5");                            // a wide character, and backspace
    type("\x7f");
    CHECK(line_is("ab\xc3\x96"));
    CHECK_OUT("\xe6\x97\xa5\b \b\b \b");
}


// --- line editing (#355, docs/design/line-editing.md) --------------------------------------------

#define LEFT  "\x1b[D"
#define RIGHT "\x1b[C"

static vt_t vt_shell, vt_ref;

// Everything sent since start() on a terminal `width` wide, against a fresh terminal given the
// prompt and the line: the same screen (a space and an empty cell alike), the cursor at the line's.
// `prompt`: the prompt the screen should show now (the search prompt during a Ctrl-R search).
static bool screen_shows(unsigned width, const char *prompt) {
    vt_init(&vt_shell, width);
    vt_feed(&vt_shell, SHELL_PROMPT, strlen(SHELL_PROMPT));
    vt_feed(&vt_shell, fake.out, fake.out_len);
    vt_init(&vt_ref, width);
    vt_feed(&vt_ref, prompt, strlen(prompt));
    vt_feed(&vt_ref, sh.le.text, sh.le.cursor);
    unsigned r1, c1, r2, c2;
    vt_cursor(&vt_ref, &r2, &c2);
    vt_feed(&vt_ref, sh.le.text + sh.le.cursor, sh.le.len - sh.le.cursor);
    vt_cursor(&vt_shell, &r1, &c1);
    if (vt_shell.broken || !vt_same_screen(&vt_shell, &vt_ref) || r1 != r2 || c1 != c2) {
        fprintf(stderr, "  screen differs (cursor %u,%u, want %u,%u)\n", r1, c1, r2, c2);
        return false;
    }
    return true;
}

static bool screen_shows_line(unsigned width) {
    return screen_shows(width, SHELL_PROMPT);
}

TEST(editing_moves_and_inserts) {
    start(&io_crlf);
    type("cho hi");
    type("\x01");                                   // Ctrl-A, start
    type("e");
    CHECK(line_is("echo hi"));
    CHECK_EQ(sh.le.cursor, 1);
    CHECK(screen_shows_line(80));
    type("\x05" LEFT LEFT "\x02");                  // Ctrl-E, Left, Left, Ctrl-B
    type("X");
    CHECK(line_is("echoX hi"));
    CHECK(screen_shows_line(80));
    type("\x1b[H" RIGHT "\x06");                    // Home, Right, Ctrl-F
    CHECK_EQ(sh.le.cursor, 2);
    type("\x1b[F!\r");                              // End
    CHECK(!strcmp(executed[0], "echoX hi!"));
}

TEST(editing_deletes_and_kills) {
    start(&io_crlf);
    type("cp /var/log/a /tmp/b");
    type("\x17");                                   // Ctrl-W: back to whitespace
    CHECK(line_is("cp /var/log/a "));
    type("\x1b\x7f");                               // Alt-Backspace: stops at punctuation
    CHECK(line_is("cp /var/log/"));
    type("\x01" "\x1b" "f");                        // Ctrl-A, Alt-F: after "cp"
    type("\x1b" "d");                               // Alt-D: " /var"
    CHECK(line_is("cp/log/"));
    type("\x1b[3~");                                // Delete
    CHECK(line_is("cp" "log/"));
    type("\x04");                                   // Ctrl-D in a line: delete too
    CHECK(line_is("cpog/"));
    CHECK(screen_shows_line(80));
    type("\x15");                                   // Ctrl-U: start to cursor
    CHECK(line_is("og/"));
    type("\x05\x19");                               // Ctrl-E, Ctrl-Y: "cp" back at the end
    CHECK(line_is("og/cp"));
    type("\x01\x0b");                               // Ctrl-A, Ctrl-K: everything
    CHECK(line_is(""));
    type("\x19");
    CHECK(line_is("og/cp"));
    CHECK(screen_shows_line(80));
}

TEST(editing_on_a_wrapped_line) {
    start(&io_crlf);
    fake_cols = 20;                                 // "sos> " + 30 characters: two rows
    type("abcdefghijklmnopqrstuvwxyz0123");
    CHECK(screen_shows_line(20));
    type("\x01");
    type("X");
    CHECK(screen_shows_line(20));
    type("\x1b" "f" "\x1b" "d");
    CHECK(screen_shows_line(20));
    type("\x05\x7f\x7f");
    CHECK(screen_shows_line(20));
    type(LEFT LEFT LEFT);
    type("\x0b");
    CHECK(screen_shows_line(20));
}

TEST(width_change_redraws_the_line) {
    start(&io_crlf);
    fake_cols = 20;
    type("abcdefghijklmnopqrstuvwxyz");
    clear_out();
    fake_cols = 40;                                 // an SSH window-change
    type("");
    CHECK(strstr(fake.out, SHELL_PROMPT) != NULL);  // erased and drawn again at the new width
    CHECK_EQ(sh.shown.width, 40);
}

// A terminal's answer that is a string leaves nothing in the line and runs nothing, in one read or
// many; one without an end gives the keyboard back after a second.
TEST(a_string_answer_is_not_typed) {
    start(&io_plain);
    n_executed = 0;
    feed("ec\x1b]10;rgb:ff\recho no\r\x1b\\ho a");
    CHECK_EQ(n_executed, 0);
    feed("\x1bP1$r");
    fake_now_us += 200000;
    feed("echo no\r\x1b\\b\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "echo ab"));
    feed("\x1b]0;never\r");
    fake_now_us += 1100000;
    feed("echo c\r");
    CHECK_EQ(n_executed, 2);
    CHECK(!strcmp(executed[1], "echo c"));
    // A command in the same read, before it, took long: the string is as new as it is.
    feed("slow300\r\x1b]");
    feed("10;x\recho no\r\x07");
    CHECK_EQ(n_executed, 2);
    feed("\x1b]");                            // Alt+], then a digit when a hand gets to it
    fake_now_us += 150000;
    feed("7\r");
    CHECK_EQ(n_executed, 3);
    CHECK(!strcmp(executed[2], "7"));
    shell_end(&sh);
}

TEST(tab_completes_at_the_cursor) {
    start(&io_crlf);
    type("cat r X");
    type(LEFT LEFT);
    type("\t");
    CHECK(line_is("cat readme.txt  X"));
    CHECK_EQ(sh.le.cursor, strlen("cat readme.txt "));
    CHECK(screen_shows_line(80));
}

TEST(history_then_edit_in_the_middle) {
    start(&io_crlf);
    type("one\r");
    clear_out();
    type("\x1b[A");
    CHECK(line_is("one"));
    type(LEFT "X\r");
    CHECK(!strcmp(executed[1], "onXe"));
    type("\x1b[A");
    CHECK(line_is("onXe"));
}

TEST(secret_prompt_ignores_editing_keys) {
    start_ask(&io_crlf);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("hunter");
    type(LEFT "\x01\x17\x15\x0b\x1b" "d");          // moves and kills: nothing happens
    CHECK_EQ(sh.le.kill_len, 0);
    CHECK_EQ(sh.le.cursor, 6);
    CHECK_OUT("");                                  // nothing shown
    type("2\r");
    CHECK(!strcmp(answers[0], "hunter2"));
}

TEST(output_mid_edit_puts_the_cursor_back) {
    start(&io_crlf);
    type("abcdef");
    type(LEFT LEFT LEFT);
    clear_out();
    shell_hide_input(&sh);                          // a chat message or a log line arrives
    shell_show_input(&sh);
    CHECK_OUT("\r\x1b[Ksos> abcdef\b\b\b");
}

TEST(paste_in_the_middle_is_one_redraw) {
    start(&io_crlf);
    fake_cols = 200;
    char tail[41], paste[500];
    memset(tail, 't', 40);
    tail[40] = '\0';
    type_n(tail, 40);
    type("\x01");
    clear_out();
    memset(paste, 'p', sizeof(paste));              // more than fits: the line takes 216
    type_n(paste, sizeof(paste));
    CHECK_EQ(sh.le.len, SHELL_LINE_MAX);
    CHECK(fake.out_len <= SHELL_LINE_MAX + 32);     // the line from the change, once
}

// Without a terminal a long line is echoed as it is: no CR LF at a margin, no cursor moves, and
// Backspace "\b \b" even where a terminal would have wrapped (Reviewer's review of #368).
TEST(no_terminal_long_line_echoes_as_before) {
    char line[200];
    memset(line, 'k', sizeof(line));
    start(&io_noterm);
    type_n(line, sizeof(line));
    CHECK_EQ(fake.out_len, sizeof(line));                   // the characters only
    CHECK(!memcmp(fake.out, line, sizeof(line)));
    clear_out();
    type("\x7f\x7f\x7f");
    CHECK_OUT("\b \b\b \b\b \b");
    type("\x7f");
    type("\xe6\x97\xa5");                                  // a wide character, then Backspace
    type("\x7f");
    CHECK(memchr(fake.out, 0x1b, fake.out_len) == NULL);
    CHECK(strstr(fake.out, "\r\n") == NULL);
    clear_out();
    shell_hide_input(&sh);
    shell_show_input(&sh);                                  // redrawn as plain text too
    CHECK(strstr(fake.out, "\r\n") == NULL);
    CHECK_EQ(sh.le.len, 196);
}

TEST(no_terminal_sends_no_escapes) {
    start(&io_noterm);
    type("abc" LEFT "\x01\x17" RIGHT "\x7f");
    CHECK(line_is("ab"));
    CHECK(memchr(fake.out, 0x1b, fake.out_len) == NULL);
}

TEST(kill_buffer_is_wiped) {
    start(&io_crlf);
    type("secret word");
    type("\x17");
    CHECK(sh.le.kill_len > 0);
    shell_clear_history(&sh);                       // logout, session end, login
    CHECK_EQ(sh.le.kill_len, 0);
    for (size_t i = 0; i < sizeof(sh.le.kill); i++)
        CHECK_EQ(sh.le.kill[i], 0);
    start_ask(&io_crlf);
    shell_ask(&sh, "Passphrase: ", false, on_answer, NULL);
    type("pass phrase");
    type("\x17");
    CHECK(sh.le.kill_len > 0);
    type("\x03");                                   // Ctrl-C at a question
    CHECK_EQ(sh.le.kill_len, 0);
}

static bool sent_query(void) {
    static const char q[] = "\x1b" "7\x1b[999;999H\x1b[6n\x1b" "8";
    for (size_t i = 0; i + sizeof(q) - 1 <= fake.out_len; i++)
        if (!memcmp(fake.out + i, q, sizeof(q) - 1))
            return true;
    return false;
}

TEST(console_asks_its_width_once_when_needed) {
    char a[70];
    memset(a, 'a', sizeof(a));
    start(&io_console);                             // no columns(): the console
    type_n(a, 60);
    CHECK(!sent_query());                           // short lines never ask
    clear_out();
    type_n(a, 10);                                  // 5 + 70 columns: near 80
    CHECK(sent_query());
    type("\x1b[24;100R");                           // the answer
    CHECK_EQ(sh.term.cols, 100);
    clear_out();
    type_n(a, 5);
    CHECK(!sent_query());                           // once per session
    start(&io_console);
    type_n(a, 70);
    pass_us = 5000;                                 // passes with their sleep: 70 x 5 ms
    for (int i = 0; i < 70; i++)                    // no answer within the wait
        type("");
    type("\x1b[24;100R");                           // late: just the bytes of a key
    CHECK_EQ(sh.term.cols, 0);
    CHECK_EQ(sh.le.len, 70);
}


// --- Ctrl-L, Ctrl-T, Ctrl-R (#371, docs/design/line-editing-2.md) -------------------------------

#define CLEAR "\x1b[H\x1b[2J"
#define UP    "\x1b[A"
#define DOWN  "\x1b[B"

static int count_in_out(const char *what) {
    int n = 0;
    size_t len = strlen(what);
    for (size_t i = 0; i + len <= fake.out_len; i++)
        if (!memcmp(fake.out + i, what, len))
            n++;
    return n;
}

static bool all_zero(const void *p, size_t n) {
    const unsigned char *b = p;
    for (size_t i = 0; i < n; i++)
        if (b[i])
            return false;
    return true;
}

TEST(ctrl_l_clears_and_draws_the_line_again) {
    start(&io_crlf);
    type("one\r");
    type(UP);
    type(LEFT LEFT);
    clear_out();
    type("\x0c");
    CHECK_EQ(count_in_out(CLEAR), 1);
    CHECK(screen_shows_line(80));                   // the prompt and line alone, cursor in place
    CHECK(line_is("one"));
    CHECK_EQ(sh.le.cursor, 1);
    CHECK_EQ(sh.hist.pos, 0);                    // still the recalled line, not an edit
}

TEST(ctrl_l_several_in_a_batch_clear_once) {
    start(&io_crlf);
    fake_cols = 20;
    type("abcdefghijklmnopqrstuvwxyz");
    clear_out();
    type("\x0c\x0c\x0c" "01");
    CHECK_EQ(count_in_out(CLEAR), 1);
    CHECK(screen_shows_line(20));                   // wrapped over two rows
}

TEST(ctrl_l_at_a_question_and_a_secret_prompt) {
    start_ask(&io_crlf);
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    type("bob");
    clear_out();
    type("\x0c");
    CHECK_OUT(CLEAR "Name: bob");
    start_ask(&io_crlf);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("hunter");
    clear_out();
    type("\x0c");                                   // D8: the prompt alone, nothing of the secret
    CHECK_OUT(CLEAR "Password: ");
    type("2\r");
    CHECK(!strcmp(answers[0], "hunter2"));
}

TEST(ctrl_l_t_r_do_nothing_without_a_terminal) {
    start(&io_noterm);
    type("ls\r");
    clear_out();
    type("ab\x0c\x14\x12" "l");
    CHECK_OUT("abl");
    CHECK(!sh.hist.search.on);
    CHECK(line_is("abl"));
}

TEST(console_ctrl_l_asks_its_width_and_draws_once_answered) {
    start(&io_console);
    type("abc");
    clear_out();
    type("\x0c");
    CHECK(strstr(fake.out, CLEAR) == fake.out);
    CHECK(sent_query());
    CHECK(strstr(fake.out, SHELL_PROMPT) == NULL);  // held until the answer
    type("d");                                      // typed meanwhile: still the line's
    CHECK(strstr(fake.out, SHELL_PROMPT) == NULL);
    type("\x1b[24;60R");
    CHECK_EQ(sh.term.cols, 60);
    CHECK(!sh.term.redraw_held);
    CHECK(screen_shows_line(60));
    CHECK(line_is("abcd"));
}

TEST(console_ctrl_l_without_an_answer_keeps_the_last_width) {
    start(&io_console);
    type("\x0c");
    type("\x1b[24;100R");
    CHECK_EQ(sh.term.cols, 100);
    type("xyz");
    clear_out();
    type("\x0c");
    pass_us = 5000;                                 // passes with their sleep: 70 x 5 ms
    for (int i = 0; i < 70; i++)                    // no answer within the wait
        type("");
    CHECK(!sh.term.redraw_held);
    CHECK_EQ(sh.term.cols, 100);                 // D2: the last width, not 80
    CHECK(screen_shows_line(100));
    type("\x1b[24;50R");                            // late: dropped, never typed
    CHECK_EQ(sh.term.cols, 100);
    CHECK(line_is("xyz"));
}

// #1079: a job that hurries the main loop makes its passes short; the wait is a time, so the
// answer still counts after many of them.
TEST(console_width_wait_is_a_time_not_passes) {
    char a[70];
    memset(a, 'a', sizeof(a));
    start(&io_console);
    type_n(a, 70);
    CHECK(sent_query());
    pass_us = 0;                                    // hurried passes, no sleep between
    for (int i = 0; i < 200; i++)
        type("");
    type("\x1b[24;100R");                           // still within 320 ms: counted
    CHECK_EQ(sh.term.cols, 100);
    start(&io_console);
    type("\x0c");
    pass_us = 0;
    for (int i = 0; i < 200; i++)
        type("");
    CHECK(sh.term.redraw_held);                          // Ctrl-L still holds its drawing
    fake_now_us += 320000;
    type("");
    CHECK(!sh.term.redraw_held);                         // and gives up once the time is out
}

TEST(console_ctrl_l_wait_ends_early_for_enter) {
    start(&io_console);
    type("\x0c");
    type("\x0c");                                   // again while waiting: one question
    CHECK_EQ(count_in_out("\x1b[6n"), 1);
    CHECK_EQ(count_in_out(CLEAR), 2);
    clear_out();
    shell_hide_input(&sh);                          // a log line while waiting: nothing to erase
    shell_show_input(&sh);
    CHECK_OUT("");
    type("x\r");
    CHECK(strstr(fake.out, SHELL_PROMPT "x\n<x>") != NULL);   // drawn, then run
    CHECK(!sh.term.redraw_held);
}

TEST(ctrl_t_through_the_shell) {
    start(&io_crlf);
    type("sl");
    type("\x14");
    CHECK(line_is("ls"));
    type(" -al" LEFT "\x14");                    // "ls -a|l": a and l swap
    CHECK(line_is("ls -la"));
    CHECK(screen_shows_line(80));
    start_ask(&io_crlf);
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("ab\x14");
    CHECK_EQ(sh.le.len, 2);
    CHECK(!memcmp(sh.le.text, "ab", 2));            // a secret prompt: nothing moves
}

// History: "echo one", "ls /sys", "echo two" (the newest).
static void search_history(const shell_io_t *io) {
    start(io);
    type("echo one\r");
    type("ls /sys\r");
    type("echo two\r");
    clear_out();
}

TEST(ctrl_r_finds_newest_first_then_older) {
    search_history(&io_crlf);
    type("\x12");
    CHECK(sh.hist.search.on);
    CHECK(strstr(fake.out, "(reverse-i-search)'': ") != NULL);
    type("echo");
    CHECK(line_is("echo two"));
    CHECK_EQ(sh.le.cursor, 0);
    CHECK(screen_shows(80, "(reverse-i-search)'echo': "));
    type("\x12");
    CHECK(line_is("echo one"));
    type("\x12");                                   // nothing older: failed, the match stays
    CHECK(sh.hist.search.failed);
    CHECK(line_is("echo one"));
    CHECK(screen_shows(80, "(failed reverse-i-search)'echo': "));
    type("\x7f");                                   // D6: from the newest again
    CHECK(!sh.hist.search.failed);
    CHECK(line_is("echo two"));
    type("\r");
    CHECK(!strcmp(executed[n_executed - 1], "echo two"));
    CHECK(!sh.hist.search.on);
    CHECK(all_zero(sh.hist.search.q, sizeof(sh.hist.search.q)));
    CHECK_EQ(sh.hist.search.last_len, 3);                // "ech", for Ctrl-R Ctrl-R
}

TEST(ctrl_r_twice_reuses_the_last_query) {
    search_history(&io_crlf);
    type("\x12" "ls" "\x03");
    type("\x12\x12");
    CHECK(line_is("ls /sys"));
    CHECK_EQ(sh.hist.search.q_len, 2);
}

TEST(ctrl_r_matches_the_last_occurrence_in_an_entry) {
    start(&io_crlf);
    type("cp a a\r");
    type("\x12" "a");
    CHECK(line_is("cp a a"));
    CHECK_EQ(sh.le.cursor, 5);
    type("\x12");                                   // D7: one stop per entry
    CHECK(sh.hist.search.failed);
}

TEST(ctrl_g_puts_back_the_line_typed_before) {
    search_history(&io_crlf);
    type("draft" LEFT);
    type("\x12" "ls");
    CHECK(line_is("ls /sys"));
    type("\x07");
    CHECK(!sh.hist.search.on);
    CHECK(line_is("draft"));
    CHECK_EQ(sh.le.cursor, 4);
    CHECK_EQ(sh.hist.pos, -1);
    CHECK(all_zero(sh.hist.draft, sizeof(sh.hist.draft)));
    CHECK(screen_shows_line(80));
    type(UP);                                       // and from a recalled line
    CHECK(line_is("echo two"));
    type("\x12" "one");
    CHECK(line_is("echo one"));
    type("\x07");
    CHECK(line_is("echo two"));
    CHECK_EQ(sh.hist.pos, 0);
}

TEST(ctrl_c_in_a_search_discards_the_line) {
    search_history(&io_crlf);
    type("typed");
    type("\x12" "ls");
    type("\x03");
    CHECK(!sh.hist.search.on);
    CHECK(line_is(""));
    CHECK(strstr(fake.out, "^C") != NULL);
    CHECK_EQ(sh.hist.pos, -1);
    CHECK(all_zero(sh.hist.draft, sizeof(sh.hist.draft)));
    CHECK(all_zero(sh.hist.search.q, sizeof(sh.hist.search.q)));
}

TEST(other_keys_end_the_search_and_act) {
    search_history(&io_crlf);
    type("\x12" "sys");
    type(RIGHT);
    CHECK(!sh.hist.search.on);
    CHECK(line_is("ls /sys"));
    CHECK_EQ(sh.le.cursor, 5);                      // after the match's first character
    CHECK(screen_shows_line(80));
    type("\x05" "X");                               // and an edit
    CHECK(line_is("ls /sysX"));
    CHECK_EQ(sh.hist.pos, -1);
}

TEST(a_search_that_never_matched_leaves_the_typed_line_and_no_copy) {
    search_history(&io_crlf);
    type("typed");
    type("\x12" "zzz");
    CHECK(sh.hist.search.failed);
    type(RIGHT);                                    // ends the search: the line as it was
    CHECK(!sh.hist.search.on);
    CHECK(line_is("typed"));
    CHECK_EQ(sh.hist.pos, -1);
    CHECK(all_zero(sh.hist.draft, sizeof(sh.hist.draft)));    // no second copy of it left behind
}

TEST(up_and_down_after_a_search_go_on_from_the_match) {
    search_history(&io_crlf);
    type("typed");
    type("\x12" "ls");
    type(UP);
    CHECK(!sh.hist.search.on);
    CHECK(line_is("echo one"));
    type(DOWN);
    CHECK(line_is("ls /sys"));
    type(DOWN);
    CHECK(line_is("echo two"));
    type(DOWN);
    CHECK(line_is("typed"));                        // the line typed before the search
}

TEST(ctrl_r_wide_query_on_a_wrapped_line) {
    start(&io_crlf);
    fake_cols = 40;
    type("echo \xe6\x97\xa5\xe6\x9c\xac aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r");
    clear_out();
    type("\x12" "\xe6\x97\xa5");
    CHECK_EQ(sh.le.cursor, 5);
    CHECK(screen_shows(40, "(reverse-i-search)'\xe6\x97\xa5': "));
    type("\xcc\x81");                               // a mark after a base: part of the query
    CHECK(sh.hist.search.failed);
}

// A wide character of the prompt that doesn't fit in a row's last column leaves it empty: the line starts one column
// further on, in a question and in a search.
TEST(a_wide_character_wraps_inside_a_prompt) {
#define HAN "\xe6\xbc\xa2"
    static const char *const prompts[] = {
        HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN "? ", "a" HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN "? ",
        "Name of " HAN "a" HAN HAN HAN "b" HAN HAN HAN HAN HAN ": ",
    };
    for (size_t i = 0; i < sizeof(prompts) / sizeof(prompts[0]); i++)
        for (int width = 8; width < 42; width++) {
            start(&io_crlf);
            fake_cols = width;
            type("");
            shell_hide_input(&sh);
            shell_ask(&sh, prompts[i], false, fake_answer, NULL);
            shell_show_input(&sh);
            for (int k = 0; k < width + 3; k++)
                type("x");
            CHECK(screen_shows((unsigned)width, prompts[i]));
            type("\x01" "A");
            CHECK(screen_shows((unsigned)width, prompts[i]));
            type("\x01\x1b[3~");
            CHECK(screen_shows((unsigned)width, prompts[i]));
            shell_hide_input(&sh);
            shell_show_input(&sh);
            CHECK(screen_shows((unsigned)width, prompts[i]));
            shell_end(&sh);
        }
    for (int width = 30; width < 64; width++) {
        start(&io_crlf);
        fake_cols = width;
        type("echo " HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN HAN " aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r");
        clear_out();
        type("\x12");
        char prompt[128] = "(reverse-i-search)'";
        for (int k = 0; k < 11; k++) {
            type(HAN);
            char want[136];
            strcat(prompt, HAN);
            snprintf(want, sizeof(want), "%s': ", prompt);
            CHECK(screen_shows((unsigned)width, want));
        }
        shell_end(&sh);
    }
#undef HAN
}

// An empty line after a prompt wider than the terminal (Reviewer's review of #443): the cursor's
// row is the prompt's last, so each redraw erases the whole prompt, not only its last row.
TEST(ctrl_r_long_failing_query_on_an_empty_line) {
    search_history(&io_crlf);
    fake_cols = 40;
    type("\x12");
    char prompt[128];
    for (int i = 0; i < 45; i++) {                  // a key per batch: a redraw each
        type("z");
        CHECK(sh.hist.search.failed);
    }
    CHECK(line_is(""));
    snprintf(prompt, sizeof(prompt), "(failed reverse-i-search)'%.*s': ", 45,
             "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");
    CHECK(screen_shows(40, prompt));
    CHECK_EQ(sh.shown.row, 1);
}

TEST(ctrl_r_query_never_starts_with_a_mark) {
    search_history(&io_crlf);
    type("\x12" "\xcc\x81");
    CHECK_EQ(sh.hist.search.q_len, 0);
}

// #495: a history entry that starts with a zero-width character (typed after a space before the
// fix, or kept from before it). lineedit_set() leaves the mark out of the line, so the match's
// offset in the entry is past the line's end unless the cursor is moved back by what was left
// out. Each edit key after the search must keep cursor <= len (ASan: a memmove of SIZE_MAX).
static const char *const edit_keys[] = {"\x15", "\x17", "x", "\x7f", "\x14", "\x0b", "\x04",
                                        "\x19", NULL};

static void history_put_raw(const char *entry) {
    size_t n = strlen(entry) + 1;
    memcpy(sh.hist.buf + sh.hist.len, entry, n);
    sh.hist.len += n;
}

TEST(ctrl_r_on_an_entry_that_starts_with_a_mark) {
    for (int k = 0; edit_keys[k]; k++) {
        start(&io_crlf);
        history_put_raw("\xcc\x81" "ab");
        type("\x12" "b");
        CHECK(line_is("ab"));
        CHECK_EQ(sh.le.cursor, 1);                  // at "b": 3 in the entry, less the mark's 2
        type_n(edit_keys[k], strlen(edit_keys[k]));
        CHECK(sh.le.cursor <= sh.le.len);
        CHECK(sh.le.len <= LINEEDIT_MAX);
    }
    start(&io_crlf);                                // the query is the mark's letter's neighbour
    history_put_raw("\xcc\x81" "ab");
    type("\x12" "a");
    CHECK_EQ(sh.le.cursor, 0);
}

// The audit's sequence: a line typed as space, combining mark, "ab"; then Ctrl-R b and each edit
// key. The history keeps "ab" (no mark first), and nothing goes past the line's end.
TEST(a_mark_after_a_leading_space_stays_out_of_the_history) {
    start(&io_crlf);
    type(" \xcc\x81" "ab\r");
    CHECK(!strcmp(executed[n_executed - 1], "ab"));
    type(UP);
    CHECK(line_is("ab"));
    for (int k = 0; edit_keys[k]; k++) {
        start(&io_crlf);
        type(" \xcc\x81" "ab\r");
        type("\x12" "b");
        CHECK(line_is("ab"));
        CHECK_EQ(sh.le.cursor, 1);
        type_n(edit_keys[k], strlen(edit_keys[k]));
        CHECK(sh.le.cursor <= sh.le.len);
    }
}

TEST(ctrl_r_pasted_query_is_one_redraw) {
    char line[100], q[SHELL_SEARCH_MAX + 10];
    memset(line, 'x', sizeof(line));
    start(&io_crlf);
    fake_cols = 200;
    type_n(line, sizeof(line));
    type("\r\x12");
    clear_out();
    memset(q, 'x', sizeof(q));                      // more than a query holds
    type_n(q, sizeof(q));
    CHECK_EQ(sh.hist.search.q_len, SHELL_SEARCH_MAX);
    CHECK(!sh.hist.search.failed);
    CHECK(fake.out_len <= 300);                     // erase, prompt (~90), line (100): once
}

TEST(ctrl_r_only_at_the_command_prompt) {
    start_ask(&io_crlf);
    type("ls\r");
    shell_ask(&sh, "Name: ", false, on_answer, NULL);
    type("\x12" "l");
    CHECK(!sh.hist.search.on);
    CHECK(line_is("l"));
    type("\r");
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    type("\x12" "l");
    CHECK(!sh.hist.search.on);
    CHECK(all_zero(sh.hist.search.q, sizeof(sh.hist.search.q)));
}

TEST(ctrl_r_last_query_wiped_with_the_history) {
    search_history(&io_crlf);
    type("\x12" "ls\r");
    CHECK_EQ(sh.hist.search.last_len, 2);
    shell_clear_history(&sh);
    CHECK(all_zero(&sh.hist.search.last, sizeof(sh.hist.search.last)));
    CHECK_EQ(sh.hist.search.last_len, 0);
    search_history(&io_crlf);
    type("\x12" "ls");                              // a session ending mid-search
    shell_end(&sh);
    CHECK(!sh.hist.search.on);
    CHECK(all_zero(sh.hist.search.q, sizeof(sh.hist.search.q)));
}

TEST(output_mid_search_draws_the_search_prompt_again) {
    search_history(&io_crlf);
    type("\x12" "two");
    clear_out();
    shell_hide_input(&sh);
    shell_show_input(&sh);
    CHECK(strstr(fake.out, "(reverse-i-search)'two': echo two") != NULL);
    type("\x0c");                                   // Ctrl-L keeps the search
    CHECK(sh.hist.search.on);
    CHECK(screen_shows(80, "(reverse-i-search)'two': "));
}

// --- the input loop's budgets (#536) ----------------------------------------------------------

// A paste fills the typeahead while a job runs, then Ctrl-C: the job is still cancelled (F185).
TEST(ctrl_c_after_a_full_typeahead_cancels_the_job) {
    start(&io_plain);
    job_steps = 100000;
    type("job\r");
    static char paste[600];
    memset(paste, 'x', sizeof(paste) - 2);
    paste[sizeof(paste) - 2] = 0x03;
    paste[sizeof(paste) - 1] = '\0';
    feed(paste);
    for (int i = 0; i < 5 && fake.in_pos < fake.in_len; i++)
        shell_poll(&sh);                    // a few passes: the reads are bounded per pass
    CHECK_EQ(fake.in_pos, fake.in_len);     // all read, the excess dropped
    CHECK_EQ(job_cancels, 1);
    CHECK_EQ(sh.ahead.len, 0u);             // Ctrl-C drops what was typed ahead
}

// A paste of many command lines runs a few a pass, the rest waiting as typeahead (F186).
TEST(a_paste_of_lines_runs_a_few_a_pass) {
    start(&io_plain);
    feed("l1\rl2\rl3\rl4\rl5\rl6\rl7\rl8\rl9\rl10\r");
    CHECK(n_executed > 0 && n_executed <= 4);
    int passes = 1;
    while (n_executed < 10 && passes < 10) {
        shell_poll(&sh);
        passes++;
    }
    CHECK_EQ(n_executed, 10);
    CHECK(passes >= 3);
    for (int i = 0; i < 10; i++) {         // in order
        char want[8];
        snprintf(want, sizeof(want), "l%d", i + 1);
        CHECK(!strcmp(executed[i], want));
    }
}

// A question that takes nothing typed before it (shell_input_fresh()) drops all of it, however long the pass has run.
TEST(what_is_dropped_is_read_to_its_end_in_a_slow_pass) {
    for (uint32_t us = 0; us <= 150000; us += 50000) {
        start(&io_plain);
        line_takes_us = us;
        feed("l1\raskfresh\rwords behind it, more than one read of 32 bytes\rl2 and more words, as many again\rl3\r");
        for (int i = 0; i < 4; i++)
            shell_poll(&sh);
        CHECK_EQ(fake.in_pos, fake.in_len);
        CHECK(strstr(fake.out, "Password: ") != NULL);
        CHECK(!strstr(fake.out, "answered"));
        CHECK_EQ(n_executed, 2);                     // l1 and the question
        line_takes_us = 0;
        fake_now_us += 100000;
        type("pw\r");
        CHECK(strstr(fake.out, "answered <pw>") != NULL);
    }
}

// So is a paste that comes in over several passes, as one longer than SSH's buffer does: it ends when
// nothing has come for 100 ms.
TEST(what_is_dropped_may_come_in_over_several_passes) {
    char paste[1200] = "askfresh\r";
    while (strlen(paste) < sizeof(paste) - 20)
        strcat(paste, "a line of it\r");
    start(&io_parts);
    pass_left = 100;
    feed(paste);
    while (fake.in_pos < fake.in_len) {
        CHECK(hurry_take());                        // the rest is there: no sleep before it
        pass_left = 100;
        shell_poll(&sh);
    }
    for (int i = 0; i < 3; i++) {                   // the network's pauses
        fake_now_us += 90000;
        shell_poll(&sh);
        pass_left = 100;
        feed("and more of it\r");
        CHECK(sh.ask.fn != NULL);
    }
    shell_poll(&sh);                                // this one brings nothing
    CHECK_EQ(n_executed, 1);
    fake_now_us += 100000;
    pass_left = 100;
    CHECK(!strstr(fake.out, "answered"));
    (void)hurry_take();
    feed("pw\r");
    CHECK(strstr(fake.out, "answered <pw>") != NULL);
    CHECK(!hurry_take());
}

// The bytes behind the Enter in one read count too: what comes in a pass later is dropped with them.
TEST(what_is_dropped_goes_on_after_the_rest_of_one_read) {
    start(&io_parts);
    pass_left = 100;
    feed("askfresh\rtail");
    pass_left = 100;
    feed(" and its end\r");
    CHECK(!strstr(fake.out, "answered"));
    CHECK(sh.ask.fn != NULL);
    start(&io_parts);                               // nothing behind it: the answer counts at once
    pass_left = 100;
    feed("askfresh\r");
    pass_left = 100;
    feed("pw\r");
    CHECK(strstr(fake.out, "answered <pw>") != NULL);
}

// The client has ended its input behind the paste: the question is cancelled, and the loop sleeps again.
TEST(what_is_dropped_ends_with_the_clients_input) {
    start(&io_parts);
    pass_left = 100;
    feed("askfresh\rmore\r");
    CHECK(shell_input_ended(&sh));
    CHECK(sh.ask.fn == NULL);
    CHECK(!strstr(fake.out, "answered <more>"));
    (void)hurry_take();
    for (int i = 0; i < 3; i++) {
        shell_poll(&sh);
        CHECK(!shell_input_ended(&sh));
    }
    CHECK(!hurry_take());
}

// A pass that has run 100 ms starts nothing more: one slow line a pass, in order, none lost or run
// twice, and the loop is asked to come back at once.
TEST(slow_lines_run_one_a_pass) {
    start(&io_plain);
    line_takes_us = 150000;
    static const char paste[] = "l1\r\nl2\r\nl3\r\nl4 with some more words, past one read of 32 bytes\r\nl5\r\nl6";
    (void)hurry_take();
    feed(paste);
    CHECK_EQ(n_executed, 1);
    CHECK(hurry_take());
    for (int n = 2; n <= 5; n++) {
        shell_poll(&sh);
        CHECK_EQ(n_executed, n);
    }
    shell_poll(&sh);
    CHECK_EQ(n_executed, 5);
    CHECK(line_is("l6"));                       // the last one has no Enter yet
    CHECK(!strcmp(executed[0], "l1") && !strcmp(executed[4], "l5"));
    CHECK(!strcmp(executed[3], "l4 with some more words, past one read of 32 bytes"));
    line_takes_us = 40000;                      // three quick ones fit: the third starts at 80 ms
    feed("\rm1\rm2\rm3\rm4\r");
    CHECK_EQ(n_executed, 8);
    shell_poll(&sh);
    CHECK_EQ(n_executed, 10);
    CHECK(!strcmp(executed[9], "m4"));
    line_takes_us = 0;
}

// A Tab reads a directory: the same.
TEST(slow_tabs_run_one_a_pass) {
    start(&io_plain);
    tab_takes_us = 150000;
    n_listed = 0;
    feed("cat /docs/\t /docs/\t /docs/\t\r");      // each completes to /docs/gui
    CHECK_EQ(n_listed, 1);
    shell_poll(&sh);
    CHECK_EQ(n_listed, 2);
    shell_poll(&sh);
    CHECK_EQ(n_listed, 3);
    CHECK_EQ(n_executed, 0);
    shell_poll(&sh);
    CHECK(n_executed == 1 && !strcmp(executed[0], "cat /docs/gui /docs/gui /docs/gui"));
    tab_takes_us = 0;
}

// What else can lie in a paste: a question's answer, a Ctrl-C, a job, a logout.
TEST(a_pass_that_ends_keeps_the_meaning_of_what_follows) {
    start(&io_plain);
    line_takes_us = 150000;
    feed("ask\ryes\rl2\rabc\x03l3\r");
    for (int i = 0; i < 6; i++)
        shell_poll(&sh);
    CHECK(strstr(fake.out, "answered <yes>") != NULL);
    CHECK(!strcmp(executed[n_executed - 2], "l2") && !strcmp(executed[n_executed - 1], "l3"));
    start(&io_plain);                           // start() doesn't touch the time a line takes
    job_steps = 3;
    feed("l1\rjob\rl2\r");
    CHECK_EQ(n_executed, 1);
    idle(8);
    CHECK(n_executed == 3 && !strcmp(executed[2], "l2"));
    start(&io_plain);
    feed("l1\rlogout\rl2\r");
    idle(4);
    CHECK_EQ(fake.logouts, 1);
    CHECK_EQ(n_executed, 1);
    line_takes_us = 0;
}

// A channel with much still to send: no line starts, nothing typed is lost, and the loop isn't kept
// awake for it (the room wakes it). Keys go on into the line.
TEST(a_line_waits_for_the_output_before_it) {
    start(&io_backlog);
    fake_backlog = true;
    fake_space = 4096;
    (void)hurry_take();
    feed("l1\r\nl2\r\n");
    CHECK_EQ(n_executed, 0);
    CHECK(line_is("l1"));
    CHECK(!hurry_take());
    shell_poll(&sh);
    CHECK_EQ(n_executed, 0);
    CHECK(!hurry_take());
    CHECK(shell_busy(&sh));                     // the client's end of input waits for them
    fake_backlog = false;
    shell_poll(&sh);
    CHECK(n_executed == 2 && !strcmp(executed[0], "l1") && !strcmp(executed[1], "l2"));
    CHECK_EQ(sh.ahead.len, 0u);
}

// Ctrl-C behind a line that waits: neither it nor what was typed after it runs, at once; what follows does.
// A paste longer than the type-ahead stays in the channel meanwhile, none of it lost.
TEST(ctrl_c_drops_a_line_that_waits) {
    start(&io_backlog);
    fake_backlog = true;
    feed("l1\rl2\r");
    clear_out();
    feed("l3\r\x03l4\r");
    CHECK_OUT("^C\nsos> ");
    CHECK_EQ(n_executed, 0);
    fake_backlog = false;
    idle(3);
    CHECK(n_executed == 1 && !strcmp(executed[0], "l4"));
    start(&io_backlog);
    fake_backlog = true;
    char many[1024] = "";
    for (int i = 0; i < 100; i++)
        snprintf(many + strlen(many), sizeof(many) - strlen(many), "l%d\r", i);
    feed(many);
    shell_poll(&sh);
    shell_poll(&sh);
    CHECK_EQ(n_executed, 0);
    CHECK(!sh.ahead.lost);
    fake_backlog = false;
    for (int i = 0; i < 60; i++)
        shell_poll(&sh);
    CHECK(n_executed == 100);
    CHECK(!strstr(fake.out, "lost"));
}

// A command whose output is stuck isn't stepped, but Ctrl-C ends it at once, as on Linux, and Ctrl-Z
// stops it. What is typed besides is type-ahead as far as that has room; the rest stays in the channel.
TEST(ctrl_c_ends_a_command_whose_output_is_stuck) {
    start(&io_held);
    type("src 100000\r");
    int steps = src_steps;
    fake_backlog = true;
    feed("l1\r");
    shell_poll(&sh);
    CHECK_EQ(src_steps, steps);
    CHECK_EQ(src_cancels, 0);
    feed("\x03l2\r");
    CHECK_EQ(src_cancels, 1);
    CHECK(!shell_job_running(&sh));
    fake_backlog = false;
    idle(3);
    CHECK(n_executed && !strcmp(executed[n_executed - 1], "l2"));
    for (int i = 0; i < n_executed; i++)
        CHECK(strcmp(executed[i], "l1"));               // it went with the Ctrl-C
    start(&io_held);
    type("src 100000\r");
    fake_backlog = true;
    char many[1024] = "";
    for (int i = 0; i < 100; i++)
        snprintf(many + strlen(many), sizeof(many) - strlen(many), "l%d\r", i);
    feed(many);
    shell_poll(&sh);
    CHECK(shell_job_running(&sh) && !sh.ahead.lost && sh.ahead.len <= sizeof(sh.ahead.buf));
    fake_backlog = false;
    type("\x03");
    CHECK_EQ(src_cancels, 1);
    start(&io_held);
    type("src 100000\r");
    fake_backlog = true;
    feed("\x1a");
    CHECK(!shell_job_running(&sh) && src_cancels == 0);
    CHECK(sh.jobs.tab[0] != NULL);
    fake_backlog = false;
}

// A terminal's answer isn't cut in two by either: its Enter is no line's.
TEST(a_pass_ends_before_or_after_a_string_answer_not_in_it) {
    start(&io_backlog);
    fake_space = 4096;
    fake_backlog = true;
    feed("\x1b]10;abc\rrm x\r\x1b\\l1\r");
    fake_now_us += 3000000;
    shell_poll(&sh);
    CHECK_EQ(n_executed, 0);
    CHECK(line_is("l1"));
    fake_backlog = false;
    shell_poll(&sh);
    CHECK(n_executed == 1 && !strcmp(executed[0], "l1"));
    start(&io_plain);
    line_takes_us = 150000;
    feed("l1\r\x1b]10;a\rrm x\r\x1b\\l2\r");
    for (int i = 0; i < 4; i++) {
        fake_now_us += 3000000;
        shell_poll(&sh);
    }
    CHECK(n_executed == 2 && !strcmp(executed[1], "l2"));
    line_takes_us = 0;
}

// Without a terminal (ssh -T) Up and Down don't reach the history: the line stays as typed (F172).
TEST(history_keys_need_a_terminal) {
    start(&io_noterm);
    type("first\r");
    type("xy\x1b[A");
    CHECK_EQ(sh.le.len, 2u);
    CHECK(!memcmp(sh.le.text, "xy", 2));
    type("\x1b[B\r");
    CHECK(!strcmp(executed[n_executed - 1], "xy"));
}

// --- a question's own history (shell_ask_history, #669) ----------------------------------------

static char qhist[64];                          // the Lua prompt's buffer, small here
static int n_qanswers;

// Like the Lua prompt: every answer but SHELL_EOF or a Ctrl-C asks again, with the history.
static void on_repl(shell_t *s, char *answer, void *arg) {
    (void)arg;
    if (!answer || answer == SHELL_EOF)
        return;
    n_qanswers++;
    shell_ask_eof(s, "> ", on_repl, NULL);
    shell_ask_history(s, qhist, sizeof(qhist));
}

static void start_repl(const shell_io_t *io) {
    start(io);
    memset(qhist, 0, sizeof(qhist));
    n_qanswers = 0;
    type("before\r");                           // a command, in the command history
    shell_ask_eof(&sh, "> ", on_repl, NULL);
    shell_ask_history(&sh, qhist, sizeof(qhist));
}

TEST(question_history_recalls_its_answers) {
    start_repl(&io_crlf);
    type("x = 1\r\rprint(x)\rprint(x)\r");      // the empty answer and the repeat aren't stored
    CHECK_EQ(n_qanswers, 4);
    CHECK(!strcmp(shell_last_command(&sh), "before"));  // listings show the command
    type(UP);
    CHECK(line_is("print(x)"));
    type(UP);
    CHECK(line_is("x = 1"));
    type(UP);                                   // never the command history's "before"
    CHECK(line_is("x = 1"));
    type(DOWN DOWN);
    CHECK_EQ(sh.le.len, 0);
    type("dr" UP DOWN);                         // the draft comes back
    CHECK(line_is("dr"));
    type("\x15" "\x12" "x =");                  // Ctrl-U, then Ctrl-R
    CHECK(sh.hist.search.on);
    CHECK(line_is("x = 1"));
    type("\r");
    CHECK_EQ(n_qanswers, 5);
    CHECK(history_has("before"));               // the command history holds no answer
    CHECK(!history_has("x = 1"));
}

// The takeover goes as Ctrl-C goes, and as an asynchronous note comes (C1): a Ctrl-R search at
// the holder ends with the question and leaves the normal prompt, what was typed is erased from
// the screen before the note (no half-typed answer left above it), and a `time <line>` that
// asked prints no timing line (nobody stopped it, and the wait was not its time).
TEST(a_question_taken_over_leaves_a_search_and_hides_the_typed_line) {
    start_repl(&io_crlf);
    type("x = 1\r");
    fake.out_len = 0;
    fake.out[0] = '\0';
    type("par\x12" "x");                        // half an answer, then a search for "x"
    CHECK(sh.hist.search.on);
    CHECK(shell_question_cancel(&sh, on_repl, "root/2 took over 'lua'"));
    CHECK(!sh.hist.search.on && sh.hist.pos == -1);
    CHECK_EQ(sh.le.len, 0u);
    CHECK(sh.ask.fn != on_repl);                        // on_repl hears NULL and does not ask again
    CHECK(strstr(fake.out, "\r\x1b[K\r\nroot/2 took over 'lua'\r\nEnter goes on: ") != NULL ||
          strstr(fake.out, "\r\x1b[Kroot/2 took over 'lua'\r\nEnter goes on: ") != NULL);
                                                        // erased, then the note
    type("\r");
    CHECK(strstr(fake.out, "^C") == NULL);
    CHECK(strstr(fake.out, "sos> ") != NULL);           // the shell's own prompt, below the note
    CHECK(strstr(fake.out, "reverse-i-search)'x': \r\n") == NULL);
}

TEST(question_history_drops_the_oldest_and_skips_eof_and_ctrl_c) {
    start_repl(&io_crlf);
    type("aaaaaaaaaaaaaaaaaaaa\rbbbbbbbbbbbbbbbbbbbb\rcccccccccccccccccccc\rdddd\r");
    CHECK(memchr(qhist, 'a', sizeof(qhist)) == NULL);     // 64 bytes: "aaa..." made room
    type("typed\x03");                          // Ctrl-C: cancelled, not stored
    CHECK(sh.ask.fn == NULL);
    CHECK(sh.ask.hist == NULL);                 // ends with the question
    CHECK(memmem(qhist, sizeof(qhist), "typed", 5) == NULL);
    shell_ask_eof(&sh, "> ", on_repl, NULL);
    shell_ask_history(&sh, qhist, sizeof(qhist));
    type(UP);
    CHECK(line_is("dddd"));
    type("\x15" "\x04");                        // Ctrl-D on an empty line: SHELL_EOF
    CHECK(sh.ask.fn == NULL);
    type(UP);                                   // back at sos>: the commands only
    CHECK(line_is("before"));
}

TEST(question_without_history_and_secret_question_get_none) {
    start_repl(&io_crlf);
    type("one\r");
    shell_cancel_question(&sh);
    CHECK(sh.ask.hist == NULL);
    CHECK_EQ(sh.hist.pos, -1);
    shell_ask(&sh, "Name: ", false, on_answer, NULL);    // no history: Up and Ctrl-R do nothing
    clear_out();
    type(UP "\x12");
    CHECK_OUT("");
    CHECK(!sh.hist.search.on);
    type("\r");
    shell_ask(&sh, "Password: ", true, on_answer, NULL);
    shell_ask_history(&sh, qhist, sizeof(qhist));        // refused
    CHECK(sh.ask.hist == NULL);
    type(UP "pw\r");
    CHECK(memmem(qhist, sizeof(qhist), "pw", 2) == NULL);
}

TEST(question_history_needs_a_terminal) {
    start_repl(&io_noterm);
    type("one\r");
    type("xy\x1b[A\r");
    CHECK_EQ(n_qanswers, 2);
    CHECK(memmem(qhist, sizeof(qhist), "xy", 3) != NULL); // answers still stored, never recalled
}

// --- abort paths reset what they started (#537) ------------------------------------------------

// A question in a chain is refused ("not in a pipeline"), and all of it goes: a secret question
// left echo off, so the next line typed didn't show (F163, `passwd | wc` on the console).
TEST(a_secret_question_refused_in_a_chain_leaves_echo_on) {
    start(&io_plain);
    type("asksecret | rd\r");
    CHECK(strstr(fake.out, "asksecret: not in a pipeline") != NULL);
    CHECK(!sh.ask.secret);
    CHECK(!sh.ask.eof);
    CHECK(sh.ask.fn == NULL);
    clear_out();
    type("abc");
    CHECK_OUT("abc");                           // echoed, as at any prompt
    type("\r");
    CHECK_EQ(n_executed, 3);                   // asksecret and rd, then abc as a command
    CHECK(!strcmp(executed[2], "abc"));
}

// The question refused in a chain is told it was cancelled (NULL, as Ctrl-C gives it), so its
// owner frees what it holds; then all of it goes, as above.
TEST(a_question_refused_in_a_chain_hears_cancel) {
    start(&io_plain);
    fake_answer_cancels = 0;
    type("asksecret | rd\r");
    CHECK(strstr(fake.out, "asksecret: not in a pipeline") != NULL);
    CHECK_EQ(fake_answer_cancels, 1);
    CHECK(sh.ask.fn == NULL && !sh.ask.secret);
    type("ask | rd\r");
    CHECK_EQ(fake_answer_cancels, 2);
    CHECK(sh.ask.fn == NULL && sh.job.fn == NULL);
}

// shell_end() leaves nothing that was typed in RAM: the line being edited, the last line
// entered (an answer the question refused included) and input typed ahead (F169).
// shell_nth(): a shell is listed from shell_bind() to shell_forget(), through shell_end() (the
// console's auto-lock ends its session and keeps its working directory: rm -r must still see it).
static bool in_shell_list(const shell_t *s) {
    for (unsigned i = 0; shell_nth(i); i++)
        if (shell_nth(i) == s)
            return true;
    return false;
}

TEST(shells_are_listed_until_forgotten) {
    start(&io_plain);
    CHECK(in_shell_list(&sh));
    static shell_t other;
    memset(&other, 0, sizeof(other));
    shell_bind(&other, &io_plain, &fake);
    shell_bind(&other, &io_plain, &fake);   // bound again: listed once
    unsigned n = 0;
    for (unsigned i = 0; shell_nth(i); i++)
        n += shell_nth(i) == &other;
    CHECK_EQ(n, 1);
    shell_end(&sh);
    CHECK(in_shell_list(&sh));
    shell_forget(&other);
    CHECK(!in_shell_list(&other) && in_shell_list(&sh));
    shell_end(&other);
}

TEST(the_end_of_a_session_wipes_what_was_typed) {
    start(&io_plain);
    type("hello\r");
    type("half typed");
    memcpy(sh.ahead.buf, "ahead", 5);
    sh.ahead.len = 5;
    CHECK(!all_zero(sh.line, sizeof(sh.line)));
    CHECK(sh.le.len > 0);
    shell_end(&sh);
    CHECK(all_zero(sh.le.text, sizeof(sh.le.text)));
    CHECK_EQ(sh.le.len, 0u);
    CHECK(all_zero(sh.line, sizeof(sh.line)));
    CHECK(all_zero(sh.ahead.buf, sizeof(sh.ahead.buf)));
    CHECK_EQ(sh.ahead.len, 0u);
    // A secret question pending when the session ends: its state goes too.
    start(&io_plain);
    type("asksecret\r");
    CHECK(sh.ask.secret);
    type("hunter2");
    shell_end(&sh);
    CHECK(!sh.ask.secret);
    CHECK(sh.ask.fn == NULL);
    CHECK(all_zero(sh.le.text, sizeof(sh.le.text)));
}


// --- background jobs (docs/design/jobs.md, phase 1) -----------------------------------------

#define CHECK_HAS(text) do {                                                                \
        test_checks++;                                                                      \
        if (!strstr(fake.out, (text))) {                                                    \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: output lacks \"%s\"\n  got: \"%s\"\n", __FILE__,     \
                    __LINE__, test_current, (text), fake.out);                              \
        }                                                                                   \
    } while (0)
#define CHECK_LACKS(text) do {                                                              \
        test_checks++;                                                                      \
        if (strstr(fake.out, (text))) {                                                     \
            test_failures++;                                                                \
            fprintf(stderr, "%s:%d: %s: output has \"%s\"\n  got: \"%s\"\n", __FILE__,       \
                    __LINE__, test_current, (text), fake.out);                              \
        }                                                                                   \
    } while (0)

static void idle(int passes) {
    for (int i = 0; i < passes; i++)
        feed("");
}

// Taken from a stopped job while another line runs: that line hasn't failed, nor has its output.
TEST(a_stopped_jobs_question_taken_over_leaves_the_running_line_alone) {
    start(&io_plain);
    type("askdeny &\r");
    idle(3);
    job_steps = 6;
    type("job | rd > /f\r");                         // two commands: a chain
    CHECK(sh.job.fn != NULL && sh.job.chain != NULL);
    CHECK(shell_question_cancel(&sh, deny_answer, "taken over"));
    CHECK(sh.job.fn != NULL && !sh.job.failed && !sh.job.cut && !sh.job.pipe.failed && !sh.job.pipe.broken);
    idle(12);
    CHECK(!sh.job.fn && !sh.job.failed);
    CHECK_LACKS("incomplete");
    shell_end(&sh);
}

// A command with a bad result that wrote all it had to: its file is whole, and nothing is said of it.
// The line has failed all the same.
TEST(a_failed_command_with_its_output_whole) {
    start(&io_plain);
    type("srcbad > /f\r");
    run_out(10);
    CHECK_EQ(tee_len, 500);
    CHECK_OUT("srcbad > /f\nsrcbad: a bad result\nsos> ");
    CHECK(sh.job.failed);
    clear_out();
    type("srcbad | wc | tee /f\r");
    run_out(10);
    CHECK(sh.job.failed);
    CHECK_HAS("srcbad: a bad result\n");
    CHECK(!strstr(fake.out, "incomplete"));
    clear_out();
    type("syncbad > /f\r");
    run_out(10);
    CHECK_EQ(tee_len, 5);
    CHECK_OUT("syncbad > /f\nsos> ");
    CHECK(sh.job.failed);
    clear_out();
    type("src 900 > /f\r");                 // the next line starts afresh
    run_out(10);
    CHECK_OUT("src 900 > /f\nsos> ");
    CHECK(!sh.job.failed);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// As tar with a file it can't read: the failure comes first and the output after it. `&&` stops there; in a pipe the
// next command reads everything, and its own result is the line's, as on Linux.
TEST(a_failure_before_an_output_that_is_whole) {
    start(&io_plain);
    type("srcskip > /f && say b\r");
    run_out(10);
    idle(5);
    CHECK_EQ(tee_len, 900);
    CHECK_HAS("srcskip: one left out\n");
    CHECK_LACKS("<say b>");
    CHECK_LACKS("incomplete");
    clear_out();
    type("say $?\r");
    idle(5);
    CHECK_HAS("<say 1>\n");
    clear_out();
    rd_len = 0;
    type("srcskip | rd && say $?\r");
    run_out(20);
    idle(5);
    CHECK_EQ(rd_len, 900);
    CHECK_HAS("srcskip: one left out\nrd: 900 bytes\n<say 0>\nsos> ");
    shell_end(&sh);
}

// What reads it gets a normal end, a job or not; a file before that reader is whole as well.
TEST(a_failed_command_with_its_output_whole_before_a_reader) {
    start(&io_plain);
    type("srcbad | rd > /f\r");
    run_out(10);
    CHECK_EQ(rd_len, 500);
    CHECK_OUT("srcbad | rd > /f\nsrcbad: a bad result\nsos> ");
    CHECK_EQ(tee_len, 14);                  // "rd: 500 bytes\n"
    CHECK(sh.job.failed);
    clear_out();
    type("srcbad | tee /f | rd\r");
    run_out(10);
    CHECK_EQ(tee_len, 500);
    CHECK_OUT("srcbad | tee /f | rd\nsrcbad: a bad result\nrd: 500 bytes\nsos> ");
    clear_out();
    type("syncbad | rd\r");
    run_out(10);
    CHECK_OUT("syncbad | rd\nrd: 5 bytes\nsos> ");
    CHECK(sh.job.failed);
    clear_out();
    tee_len = 0;                            // nothing written: it refused, and the file stays as it was
    type("syncno | rd > /f\r");
    run_out(10);
    CHECK_EQ(tee_len, 0);
    CHECK_OUT("syncno | rd > /f\nsos> ");
    CHECK(sh.job.failed);
    clear_out();
    type("srcfail | rdecho | rd\r");        // one that was cut is told on, through each reader
    run_out(10);
    CHECK_LACKS(" bytes");
    clear_out();
    type("srcfail | rdecho > /f\r");
    run_out(10);
    CHECK_HAS("rd: input failed\n/f: incomplete, ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// A `>` or tee file that can't be opened, written to its end or closed: the line has failed, wherever it runs.
TEST(a_file_that_cant_be_written_fails_the_line) {
    static const char *const lines[] = {"src 900 > /f", "src 900 >> /f", "srcbad > /f", "src 900 | tee /f",
                                        "src 900 | tee /f | wc", "src 900 | tee /f | rd",
                                        "src 900 | tee /f | rdecho | rd"};
    char line[80];
    for (tee_fail_t how = 0; how < TEE_OK; how++)
        for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
            start(&io_plain);
            tee_fails(how);
            snprintf(line, sizeof(line), "time %s\r", lines[i]);
            feed(line);
            run_out(20);
            CHECK_HAS(tee_says[how]);
            CHECK_HAS(" s (failed)\n");
            CHECK(sh.job.failed);
            CHECK_LACKS("incomplete");
            if (!strcmp(lines[i], "src 900 | tee /f | rd")) {
                if (how == TEE_NO_CLOSE)
                    CHECK_HAS("rd: 900 bytes\n");       // all of it came by
                else
                    CHECK_LACKS(" bytes\n");            // it was cut, and the reader knows
            }
            clear_out();
            tee_fails(how);
            snprintf(line, sizeof(line), "%s &\r", lines[i]);
            feed(line);
            idle(20);
            feed("\r");
            CHECK_HAS("[1] failed: ");
            clear_out();
            char script[96];
            snprintf(script, sizeof(script), "%s\nsay second\n", lines[i]);
            ff_put("/x.sh", script);
            tee_fails(how);
            type("sh x.sh\r");
            run_out(40);
            CHECK_HAS("sh: x.sh:1: ");
            CHECK_HAS("failed; stopped\n");
            CHECK_LACKS("second");
            CHECK(sh.job.failed);
            clear_out();
            tee_fails(TEE_OK);
            type("src 900 > /f\r");                     // the next line starts afresh
            run_out(20);
            CHECK(!sh.job.failed);
            CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
        }
}

// Another file of the line whose /f can't be written is said to be incomplete just when it is.
TEST(the_other_file_of_a_line_whose_file_cant_be_written) {
    static const struct { const char *line; size_t whole; } l[] = {
        {"src 900 | tee /f > /good", 900}, {"src 900 | tee /good > /f", 900}, {"src 900 | tail | tee /f > /good", 0},
        {"src 900 | wc | tee /f > /good", 0}, {"say a | tee /f > /good", 8}, {"say a | tee /good > /f", 8},
        {"src 20000 | tee /good | rdecho > /f", 20000}, {"src 900 | tee /f | rdecho > /good", 0},
        {"src 900 | tee /good | tee /f | rd", 900},
    };
    char line[80];
    for (tee_fail_t how = 0; how < TEE_OK; how++)
        for (size_t i = 0; i < sizeof(l) / sizeof(l[0]); i++)
            for (int script = 0; script < 2; script++) {
                start(&io_plain);
                size_t whole = l[i].whole;
                snprintf(line, sizeof(line), "%s\r", l[i].line);
                if (!whole) {                   // what a filter makes of it: as without /f's failure
                    tee_fails(TEE_OK);
                    good_len = 0;
                    feed(line);
                    run_out(60);
                    whole = good_len;
                    clear_out();
                }
                tee_fails(how);
                if (how == TEE_FULL && whole < 450)
                    tee_full_at = 3;            // a short one: not even that fits
                good_len = 0;
                if (script) {
                    line[strlen(line) - 1] = '\n';
                    ff_put("/x.sh", line);
                    snprintf(line, sizeof(line), "sh x.sh\r");
                }
                feed(line);
                run_out(60);
                CHECK_HAS(tee_says[how]);
                bool said = strstr(fake.out, "/good: incomplete") != NULL;
                if (!good_len && how == TEE_NO_OPEN)
                    whole = 0;                  // the line's `> /f`: opened first, and nothing ran
                if (said != (good_len < whole))
                    fprintf(stderr, "%s (%d): /good has %zu of %zu\n", l[i].line, how, good_len, whole);
                CHECK_EQ(said, good_len < whole);
                tee_fails(TEE_OK);
            }
}

// A line at the prompt that couldn't start has failed; the next one starts afresh.
TEST(a_line_that_cant_start_has_failed) {
    static const char *const bad[] = {"nosuch\r", "nosuch > /f\r", "say 'a\r", "say a &&\r", "| wc\r",
                                      "say a | nosuch\r", "say a | head x\r", "time time x\r", "time nosuch\r",
                                      "say a | tee /no\r", "nosuch | rd\r"};
    start(&io_plain);
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        tee_refuse = strstr(bad[i], "/no\r") != NULL;
        feed(bad[i]);
        run_out(5);
        tee_refuse = false;
        if (!sh.job.failed)
            fprintf(stderr, "not failed: %s\n", bad[i]);
        CHECK(sh.job.failed);
        feed("say fine\r");
        CHECK(!sh.job.failed);
    }
}

// A captured line (`watch`) reports it as its own, and the job that captures hasn't failed.
TEST(a_captured_line_whose_file_cant_be_written) {
    for (tee_fail_t how = 0; how < TEE_OK; how++) {
        start(&io_plain);
        tee_fails(how);
        char *text = NULL;
        size_t len = 0;
        bool failed = false;
        const char *why = NULL;
        sh.job.failed = false;
        CHECK_EQ(capture("src 900 > /f", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
        CHECK(failed);
        CHECK(!sh.job.failed);
        heap_release(HEAP_EDIT, text);
        tee_fails(TEE_OK);
    }
}

// A script's own `>` file: cut only if the line that failed was writing to it and was cut.
TEST(a_failed_line_of_a_script_and_the_scripts_file) {
    start(&io_plain);
    ff_put("/x.sh", "src 900\nsrcbad\nsrc 5\n");
    type("sh x.sh > /f\r");
    run_out(30);
    CHECK_EQ(tee_len, 1400);
    CHECK_HAS("sh: x.sh:2: srcbad failed; stopped\n");
    CHECK(!strstr(fake.out, "incomplete"));
    CHECK(sh.job.failed);
    clear_out();
    ff_put("/x.sh", "src 900\nsrcno\n");    // it wrote nothing: what the others wrote is whole
    type("sh x.sh > /f\r");
    run_out(30);
    CHECK_HAS("srcno failed; stopped\n");
    CHECK(!strstr(fake.out, "incomplete"));
    clear_out();
    ff_put("/x.sh", "src 900\nsrcfail\n");
    type("sh x.sh > /f\r");
    run_out(30);
    CHECK_HAS("srcfail failed; stopped\n/f: incomplete, 1400 bytes written");
    clear_out();
    ff_put("/x.sh", "srcfail | wc\n");      // through a filter, and by a reader of a cut input
    type("sh x.sh > /f\r");
    run_out(30);
    CHECK_HAS("srcfail failed; stopped\n/f: incomplete, ");
    clear_out();
    ff_put("/x.sh", "srcfail | rdecho\n");
    type("sh x.sh > /f\r");
    run_out(30);
    CHECK_HAS("srcfail failed; stopped\n/f: incomplete, ");
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// A question refused in a chain (a_question_refused_in_a_chain_hears_cancel): what its callback
// says then goes to the terminal, not into the line's stages. A `>` file is
// empty then, as in sh, and a `>>` file as it was: neither gets the callback's "answered
// <(cancelled)>" (#878), in the foreground, in the background and in a script's line, chain or not.
TEST(a_question_refused_in_a_chain_leaves_the_lines_file_alone) {
    static const char *const lines[] = {"ask | rd > /keep.txt\r", "ask | rd >> /keep.txt\r",
                                        "ask | rd | rd > /keep.txt\r", "ask | rd > /keep.txt &\r"};
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        start(&io_plain);
        strcpy(tee_card, "PRECIOUS");
        tee_len = strlen(tee_card);
        tee_path[0] = '\0';
        fake_answer_cancels = 0;
        type_n(lines[i], strlen(lines[i]));
        idle(3);
        CHECK(strstr(fake.out, "ask: not in a pipeline") != NULL);
        CHECK_EQ(fake_answer_cancels, 1);
        CHECK(!tee_open_now);
        CHECK_EQ(tee_len, strstr(lines[i], ">>") ? strlen("PRECIOUS") : 0);
        CHECK(strstr(fake.out, "incomplete") == NULL);
        if (i < 3)
            CHECK(strstr(fake.out, "answered <(cancelled)>") != NULL);   // said on the terminal
        CHECK(sh.ask.fn == NULL && sh.job.fn == NULL);
        tee_len = 0;
        tee_card[0] = '\0';
        shell_end(&sh);
    }
    start(&io_plain);                               // a script's line, the same
    ff_reset();
    ff_put("/x.sh", "ask | rd > /keep.txt\n");
    strcpy(tee_card, "PRECIOUS");
    tee_len = strlen(tee_card);
    tee_path[0] = '\0';
    job_steps = 3;
    job_partial = false;
    job_ask_step = 0;
    type("sh x.sh\r");
    idle(60);
    CHECK(strstr(fake.out, "ask: not in a pipeline") != NULL);
    CHECK(!tee_open_now && tee_len == 0);
    shell_end(&sh);
    // A script's line that is the question alone (sub_settle()): what the command printed
    // before it asked is the file's, the cancelled callback's text is not.
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", "ask > /keep.txt\n");
    job_steps = 3;
    job_partial = false;
    job_ask_step = 0;
    type("sh x.sh\r");
    idle(60);
    CHECK(strstr(fake.out, "asks a question; stopped") != NULL);
    CHECK(!strcmp(tee_card, "before the question\n"));
    CHECK(strstr(fake.out, "answered <(cancelled)>") != NULL);
    tee_len = 0;
    tee_card[0] = '\0';
    shell_end(&sh);
}

static int bg_used(const shell_t *s) {
    int n = 0;
    for (int i = 0; i < SHELL_BG_MAX; i++)
        n += s->jobs.tab[i] != NULL;
    return n;
}

static size_t held_now(const shell_t *s) {
    size_t n = 0;
    for (int i = 0; i < SHELL_BG_MAX; i++)
        n += bg_at(s, i)->held.cap;
    return n;
}

// `job &`: the prompt comes back at once; the job's output is held, never on screen while it
// runs; when it ends, its notice and output are shown at the prompt and the entry is free.
TEST(a_background_job_is_held_until_its_notice) {
    start(&io_plain);
    job_steps = 6;
    job_partial = false;
    type("job &\r");
    CHECK_HAS("[1] job\n");
    CHECK(fake.out_len >= 5 && !strcmp(fake.out + fake.out_len - 5, "sos> "));
    CHECK(!shell_job_running(&sh));
    CHECK(shell_busy(&sh));                     // a job runs: an SSH client's EOF waits
    clear_out();
    type("help\r");                             // the foreground is free meanwhile
    CHECK_HAS("<help>");
    idle(2);
    CHECK_LACKS("step");                        // held
    CHECK_EQ(bg_used(&sh), 1);
    idle(10);
    CHECK_HAS("[1] done: job\n");
    CHECK_HAS("step 1\nstep 2\nstep 3\nstep 4\nstep 5\nstep 6\n");
    CHECK(strstr(fake.out, "[1] done") < strstr(fake.out, "step 1"));
    CHECK_EQ(bg_used(&sh), 0);
    CHECK(!shell_worth_keeping(&sh));
    CHECK_EQ(held_now(&sh), 0u);
    shell_end(&sh);
}

// `&` is a word of its own at the end, unquoted. Any other bare one refuses the line (words.h).
TEST(only_a_last_unquoted_word_and_sends_to_the_background) {
    start(&io_plain);
    type("echo a& \r");
    CHECK_HAS("& works only at the end of a line, after a space");
    CHECK_LACKS("<echo");
    clear_out();
    type("echo '&'\r");
    CHECK_HAS("<echo &>");
    clear_out();
    type("echo \\ &\r");                        // the space is a word's, the & right after it
    CHECK_HAS("& works only at the end of a line, after a space");
    CHECK_LACKS("<echo");
    clear_out();
    type("&\r");
    CHECK_HAS("usage: <command>");
    CHECK_HAS("then & to run it in the background");
    CHECK_EQ(bg_used(&sh), 0);
    clear_out();
    type("echo hi   &\r");                      // spaces before it: the line kept without them
    CHECK_HAS("[1] echo hi\n");
    idle(3);
    CHECK_HAS("[1] done: echo hi\n<echo hi>\n");
    shell_end(&sh);
}

// A full-screen program can't run in the background: by its flag, or the sink `more`.
TEST(full_screen_programs_are_refused_with_and) {
    start(&io_plain);
    type("chat &\r");
    CHECK_HAS("&: chat runs only in the foreground");
    CHECK(sh.job.failed);
    clear_out();
    type("big | more &\r");
    CHECK_HAS("&: more runs only in the foreground");
    CHECK(sh.job.failed);
    CHECK_EQ(n_executed, 0);
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

// Until phase 2, a background job that asks a question or turns raw ends as failed: the question
// is cancelled (its callback hears NULL) and never becomes the foreground's prompt.
// A background job that asks a question or needs the screen stops (§3.4): its question waits in
// its entry, never the foreground's prompt; `fg` poses it, or gives the program the screen.
TEST(a_background_question_stops_and_fg_poses_it) {
    start(&io_plain);
    type("ask &\r");
    CHECK(sh.ask.fn == NULL);
    idle(3);
    CHECK_HAS("[1] stopped: ask (asks a question; 'fg %1')\n");
    CHECK_LACKS("Really?");
    CHECK_LACKS("before the question");     // held for fg
    clear_out();
    type("jobs\r");
    CHECK_HAS("[1] stopped");
    CHECK_HAS("ask  (asks a question)");
    clear_out();
    type("bg %1\r");
    CHECK_HAS("bg: [1] asks a question: 'fg %1' answers it");
    clear_out();
    type("fg\r");
    idle(3);
    CHECK_HAS("fg\nask\nbefore the question\n");
    CHECK(sh.ask.fn != NULL);
    CHECK(fake.out_len >= 8 && !strcmp(fake.out + fake.out_len - 8, "Really? "));
    clear_out();
    type("yes\r");
    CHECK_HAS("answered <yes>");
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

TEST(a_background_job_that_printed_its_question) {
    here_prints = "hello\nname? ";
    here_prompt = "name? ";
    start_ask(&io_plain);
    type("askhere &\r");
    idle(3);
    CHECK(sh.ask.fn == NULL);
    CHECK_HAS("[1] stopped: askhere (asks a question; 'fg %1')\n");
    CHECK_LACKS("name?");
    type("say free\r");                     // the shell is
    clear_out();
    type("fg\r");
    idle(3);
    CHECK_OUT("fg\naskhere\nhello\nname? ");
    type("bob\r");
    CHECK(n_answers == 1 && !strcmp(answers[0], "bob"));
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

TEST(a_background_full_screen_program_stops_until_fg) {
    start(&io_plain);
    type("raw &\r");
    idle(3);
    CHECK_EQ(raw_cancels, 0);
    CHECK(!shell_raw_mode(&sh));
    CHECK_HAS("[1] stopped: raw (needs the screen; 'fg %1')\n");
    int steps = raw_steps;
    idle(3);
    CHECK_EQ(raw_steps, steps);             // a stopped job isn't stepped
    clear_out();
    type("fg %1\r");
    CHECK(shell_raw_mode(&sh));
    CHECK(n_raw_keys >= 1 && raw_keys_got[n_raw_keys - 1] == KEY_ATTACHED);   // redraws whole
    type("\x11");                           // Ctrl-Q: it quits
    idle(2);
    CHECK(!shell_raw_mode(&sh));
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

// A stopped job with a question, killed: the question's callback hears NULL, then the job ends.
// --- a line as root (docs/design/sudo.md §5.1) ---------------------------------------------------

static void start_alice(void) {
    start(&io_plain);
    shell_set_user(&sh, 1000, "alice");
    ff_reset();
    job_steps = 3;
    job_ask_step = 0;
    job_partial = false;
    acted[0] = '\0';
    memset(acted, 0, sizeof(acted));
}

static void as_root(const char *line) {
    char *kept = heap_alloc(HEAP_SHELL, strlen(line) + 1);
    strcpy(kept, line);
    shell_run_elevated(&sh, kept);
    feed("");
}

// Nothing runs or asks in the foreground: the next line is alice's, and so is what it starts.
#define CHECK_ALICES() do {                                                                         \
        CHECK(!sh.job.fn && !sh.ask.fn && !sh.job.elevated && !shell_is_root(&sh));                 \
        CHECK_EQ(shell_uid(&sh), 1000);                                                             \
        CHECK_EQ(shell_rights(&sh), 0u);                                                            \
        job_steps = 3;                                                                              \
        job_ask_step = 0;                                                                           \
        memset(acted, 0, sizeof(acted));                                                            \
        type("who\r");                                                                              \
        type("job\r");                                                                              \
        idle(4);                                                                                    \
        CHECK(!strcmp(acted, "uuuu"));                                                              \
    } while (0)
#define CHECK_ACTED(s) do {                                                                         \
        if (strcmp(acted, (s)))                                                                     \
            fprintf(stderr, "  acted \"%s\", expected \"%s\"\n", acted, (s));                        \
        CHECK(!strcmp(acted, (s)));                                                                 \
    } while (0)

// Each way a root line ends by itself, or by what is typed at it: `acted`, whole, and then alice's line.
TEST(a_root_line_leaves_nothing_to_the_next) {
    static const struct { const char *line, *keys, *acted; } t[] = {
        {"who", "", "r"},
        {"who | grep who", "", "r"},
        {"who > /f", "", "r"},
        {"time who", "", "r"},
        {"nosuch", "", ""},
        {"who | nosuch", "", ""},
        {"who \"x", "", ""},
        {"", "", ""},
        {"fails", "", ""},
        {"job", "", "rrr"},
        {"job | grep step", "", "rrr"},
        {"time job", "", "rrr"},
        {"job", "\x03", "r"},                       // Ctrl-C at its first step
        {"job | more", "", "rrr"},
        {"who | more", "", "r"},
        {"ask", "y\r", "r"},
        {"ask", "\x03", "r"},
        {"asksecret", "pw\r", "r"},
        {"askend", "y\r", "r"},
        {"askend", "\x03", "r"},
        {"answerjob", "y\r", "rrrr"},
        {"answerjob", "\x03", "rrrr"},
        {"raw", "\x11", "r"},
        {"msgnow", "", "r"},                        // a message draws the prompt while it starts
        {"msgjob", "", "r"},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start_alice();
        as_root(t[i].line);
        if (!strcmp(t[i].line, "askend"))
            idle(1);                                // its first step asks
        if (t[i].keys[0])
            feed(t[i].keys);
        idle(6);
        if (strstr(t[i].line, "job | more")) {      // the pager is the line's: root's until it quits
            CHECK(gp.on && sh.job.elevated);
            feed("q");
            idle(6);
        }
        if (strcmp(acted, t[i].acted))
            fprintf(stderr, "  case %u: %s\n", i, t[i].line);
        CHECK_ACTED(t[i].acted);
        CHECK_ALICES();
        shell_end(&sh);
    }
    // An answer longer than a line cancels the question; the callback is still root's.
    start_alice();
    as_root("ask");
    char big[SHELL_LINE_MAX + 20];
    memset(big, 'a', sizeof(big) - 2);
    big[sizeof(big) - 2] = '\r';
    big[sizeof(big) - 1] = '\0';
    feed(big);
    idle(20);
    CHECK_ACTED("r");
    CHECK_ALICES();
    shell_end(&sh);
}

// While it asks, the shell itself is alice's: only the answer is root's. One that asks again keeps it.
TEST(a_root_question_is_roots_and_the_shell_is_not) {
    start_alice();
    as_root("askagain");
    CHECK(sh.ask.fn && sh.ask.elevated && !sh.job.elevated && !shell_is_root(&sh));
    CHECK(shell_question_is_root(&sh, askagain_answer) && !shell_question_is_root(&sh, fake_answer));
    CHECK(!shell_question_is_root(&sh, NULL));
    type("x\r");
    type("\x03");
    CHECK_ACTED("rr");
    CHECK(sh.ask.fn && sh.ask.elevated && !shell_is_root(&sh));
    type("\x1a");                                   // not a job: Ctrl-Z at a question does nothing here
    shell_question_drop(&sh, askagain_answer);
    CHECK_ALICES();
    type("askagain\r");
    CHECK(!sh.ask.elevated && !shell_question_is_root(&sh, askagain_answer));
    shell_question_drop(&sh, askagain_answer);
    // The session's end hears it as root, and leaves nothing.
    as_root("ask");
    memset(acted, 0, sizeof(acted));
    shell_end(&sh);
    CHECK_ACTED("r");
    CHECK(!sh.job.elevated);
    start_alice();
    as_root("job");
    shell_end(&sh);
    CHECK_ACTED("r");
    CHECK(!sh.job.elevated);
}

// `&`: the job is root's at each step, the foreground alice's at once, in both directions.
TEST(root_and_the_login_side_by_side) {
    start_alice();
    job_steps = 6;
    as_root("job &");
    CHECK(!sh.job.elevated && bg_at(&sh, 0)->job.elevated);
    CHECK_ACTED("r");
    memset(acted, 0, sizeof(acted));
    for (int i = 0; i < 8; i++)
        type("who\r");                             // each pass: her line, then a step of root's
    CHECK(!strncmp(acted, "urururururu", 11));
    idle(4);
    CHECK_EQ(bg_used(&sh), 0);
    CHECK_ALICES();
    job_steps = 6;
    type("job &\r");
    memset(acted, 0, sizeof(acted));
    for (int i = 0; i < 4; i++) {
        as_root("who");
    }
    CHECK(!strncmp(acted, "rururu", 6));
    CHECK(!bg_at(&sh, 0)->job.elevated);
    idle(8);
    CHECK_ALICES();
    // A message during the background job's step draws alice's prompt; the job goes on as root.
    memset(acted, 0, sizeof(acted));
    clear_out();
    as_root("msgjob &");
    idle(1);
    CHECK_ACTED("r");
    CHECK_HAS("alice@sos> ");
    CHECK_LACKS("root@");
    idle(4);
    // An unknown command and a refused start leave nothing either.
    as_root("nosuch &");
    idle(4);
    as_root("raw | more &");
    CHECK_ALICES();
    shell_end(&sh);
}

// Ctrl-Z, `bg`, `fg`, `kill`: the flag goes with the job, whoever typed those.
TEST(a_stopped_root_job_stays_roots) {
    start_alice();
    job_steps = 8;
    as_root("job");
    idle(1);
    type("\x1a");
    CHECK(bg_at(&sh, 0)->state == SHELL_BG_STOPPED && bg_at(&sh, 0)->job.elevated);
    CHECK(!sh.job.elevated && !shell_is_root(&sh));
    memset(acted, 0, sizeof(acted));
    type("who\r");
    CHECK_ACTED("u");
    type("bg\r");
    idle(2);
    CHECK(!strncmp(acted, "urr", 3) && !strchr(acted + 1, 'u'));
    type("fg\r");
    idle(2);
    CHECK(sh.job.elevated && shell_is_root(&sh));
    type("\x03");
    CHECK(!strchr(acted + 1, 'u'));
    idle(2);
    CHECK_ALICES();
    // Killed while stopped at its question: both hear it as root.
    job_steps = 5;
    job_ask_step = 2;
    as_root("job &");
    idle(4);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_STOPPED);
    CHECK(bg_at(&sh, 0)->ask.elevated && shell_question_is_root(&sh, fake_answer));
    memset(acted, 0, sizeof(acted));
    type("kill %1\r");
    CHECK_ACTED("rr");
    idle(4);
    job_ask_step = 0;
    CHECK_ALICES();
    // Brought back by `fg`, which only then asks: answered as root; the prompt after it is alice's.
    as_root("ask &");
    idle(3);
    type("fg\r");
    idle(3);
    CHECK(sh.ask.fn && sh.ask.elevated && !shell_is_root(&sh));
    memset(acted, 0, sizeof(acted));
    type("y\r");
    CHECK_ACTED("r");
    CHECK_ALICES();
    // Alice's own stopped job doesn't become root's.
    job_steps = 6;
    type("job\r");
    type("\x1a");
    as_root("who");
    memset(acted, 0, sizeof(acted));
    type("fg\r");
    idle(8);
    CHECK(acted[0] == 'u' && !strchr(acted, 'r'));
    CHECK_ALICES();
    shell_end(&sh);
}

// A stopped job's question is cancelled from outside while another line runs in the foreground: the
// callback is the question's, and the line goes on as whoever's it is. Both ways round.
TEST(a_question_cancelled_beside_a_line_of_the_other_user) {
    for (int roots = 0; roots < 2; roots++) {
        start_alice();
        if (roots)
            as_root("ask &");
        else
            type("ask &\r");
        idle(3);
        CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_STOPPED);
        job_steps = 4;
        if (roots)
            type("job\r");
        else
            as_root("job");
        idle(1);
        memset(acted, 0, sizeof(acted));
        CHECK(shell_question_cancel(&sh, fake_answer, "taken"));
        CHECK_ACTED(roots ? "r" : "u");
        CHECK(sh.job.elevated == !roots);
        idle(8);
        CHECK(strlen(acted) > 1 && !strchr(acted + 1, roots ? 'r' : 'u'));
        CHECK_ALICES();
        shell_end(&sh);
    }
    // The foreground's own question, with a job of the line's still running beside it.
    start_alice();
    job_steps = 6;
    as_root("askjob");
    memset(acted, 0, sizeof(acted));
    CHECK(shell_question_cancel(&sh, fake_answer, "taken"));
    idle(8);
    CHECK(acted[0] == 'r' && !strchr(acted, 'u'));
    shell_end(&sh);
}

// Every line of a script is its shell's: root's under a root line, and the script's question too.
TEST(a_root_scripts_lines_are_roots) {
    start_alice();
    ff_put("/x.sh", "who\njob\nwho | grep who\n");
    as_root("sh x.sh");
    idle(12);
    CHECK_ACTED("rrrrr");
    CHECK_ALICES();
    ff_put("/y.sh", "admincmd\n");
    memset(acted, 0, sizeof(acted));
    clear_out();
    as_root("sh y.sh");
    idle(4);
    CHECK_LACKS("needs root");
    type("sh y.sh\r");
    idle(4);
    CHECK_HAS("needs root");
    ff_put("/z.sh", "ask\n");
    memset(acted, 0, sizeof(acted));
    as_root("sh z.sh &");
    idle(6);
    CHECK_ACTED("r");
    CHECK_ALICES();
    ff_put("/x.sh", "job\njob\n");
    as_root("sh x.sh");
    idle(1);
    type("\x03");
    idle(3);
    CHECK_ALICES();
    shell_end(&sh);
}

// What a full-screen root program captures is root's (watch), and it stays root's after a question
// in the capture was dropped.
TEST(a_root_capture_is_roots) {
    start_alice();
    as_root("raw");
    char *text;
    size_t len;
    bool failed;
    const char *why;
    memset(acted, 0, sizeof(acted));
    CHECK_EQ(capture("ask", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK_ACTED("r");
    CHECK(sh.job.fn == fake_raw_step && sh.job.elevated);
    CHECK_EQ(capture("answerjob", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(!strchr(acted, 'u') && sh.job.elevated);
    type("\x11");
    idle(2);
    CHECK_ALICES();
    // The guard: not beside a line or a question, and a new session starts as nobody's root.
    type("ask\r");
    memset(acted, 0, sizeof(acted));
    as_root("who");
    CHECK_ACTED("");
    CHECK(sh.ask.fn == fake_answer);
    shell_end(&sh);
    sh.job.elevated = true;
    shell_bind(&sh, &io_plain, &fake);
    CHECK(!sh.job.elevated);
    shell_end(&sh);
}

// --- `sudo` (src/shell/sudo.c): the password's check is the test's ---------------------------------

static const char *sc_no;               // why no answer would be checked
static int sc_steps, sc_begun, sc_aborts;
static bool sc_right, sc_runs;
static const char *sc_off;              // why it is off for a remembered password too
static uint64_t sc_stamp;
const char *sudocheck_off(void) { return sc_off; }
uint64_t sudocheck_stamp(void) { return sc_stamp; }
static char sc_got[64];
const char *sudocheck_refused(char why[SUDOCHECK_WHY_MAX]) { (void)why; return sc_no; }
const char *sudocheck_begin(const char *answer, char why[SUDOCHECK_WHY_MAX]) {
    (void)why;
    if (sc_no)
        return sc_no;
    sc_begun++;
    snprintf(sc_got, sizeof(sc_got), "%s", answer);
    sc_right = !strcmp(answer, "right");
    sc_runs = true;
    sc_steps = 2;
    return NULL;
}
int sudocheck_step(void) {
    if (!sc_runs)
        return -1;
    if (sc_steps-- > 0)
        return 0;
    sc_runs = false;
    return sc_right ? 1 : -1;
}
void sudocheck_abort(void) {
    sc_aborts += sc_runs;
    sc_runs = false;
}

static bool key_ok;
static bool key_may_sudo(const shell_t *s) { (void)s; return key_ok; }
static const shell_io_t io_sudo = {
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = false,
    .columns = fake_columns, .may_sudo = key_may_sudo,
};
static const shell_io_t io_sudo_noterm = {
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = false,
    .columns = no_terminal, .may_sudo = key_may_sudo,
};

static void start_sudo(const shell_io_t *io) {
    start_alice();
    sh.io = io;
    key_ok = true;
    sc_no = sc_off = NULL;
    sc_stamp = 7;
    sc_begun = sc_aborts = 0;
    sc_runs = false;
    sc_got[0] = '\0';
}

TEST(sudo_runs_one_line_after_the_password) {
    start_sudo(&io_sudo);
    type("sudo who > /f\r");
    CHECK_HAS("Console password: ");
    CHECK(sh.ask.fn && sh.ask.secret && !shell_is_root(&sh));
    CHECK_ACTED("");
    clear_out();
    type("right\r");
    CHECK(!strstr(fake.out, "right") && !shell_is_root(&sh));
    idle(6);
    CHECK_ACTED("r");
    CHECK(!strcmp(sc_got, "right") && sc_begun == 1);
    CHECK(!strstr(sh.line, "right"));
    CHECK(!strcmp(shell_last_command(&sh), "sudo who > /f"));
    CHECK_ALICES();
    // Its stages, `time`, `&` and a job, each root's.
    static const struct { const char *line, *acted; } t[] = {
        {"sudo who | grep who", "r"}, {"sudo time who", "r"}, {"sudo   job", "rrr"},
        {"  sudo job &", "rrr"}, {"sudo time job &", "rrr"}, {"sudo admincmd", ""},
        {"sudo needconsole", ""},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start_sudo(&io_sudo);
        feed(t[i].line);
        type("\r");
        type("right\r");
        idle(12);
        CHECK_ACTED(t[i].acted);
        CHECK_LACKS("needs root");
        CHECK_LACKS("console's\n");             // the console's own stays there
        CHECK_ALICES();
        shell_end(&sh);
    }
    CHECK_HAS("only on the serial console");
}

// --- the home: ~ (#1771) ---------------------------------------------------------------------------

static void home_is(const char *line, const char *want) {
    n_executed = 0;
    clear_out();
    feed(line);
    type("\r");
    idle(6);
    if (n_executed < 1 || strcmp(executed[0], want))
        fprintf(stderr, "  %s: ran '%s'\n", line, n_executed ? executed[0] : "nothing");
    CHECK(n_executed >= 1 && !strcmp(executed[0], want));
}

TEST(home_in_every_bare_word) {
    start_alice();
    home_is("echo ~", "echo /home/alice");
    home_is("echo ~/", "echo /home/alice/");
    home_is("echo a ~/x ~ b", "echo a /home/alice/x /home/alice b");
    home_is("echo ~/'a  b'", "echo /home/alice/a  b");
    home_is("cp ~/a ~/b", "cp /home/alice/a /home/alice/b");
    home_is("echo '~' \"~/x\" \\~ a~ x/~ ~bob ./~ ~~", "echo ~ ~/x ~ a~ x/~ ~bob ./~ ~~");
    CHECK(!strcmp(shell_last_command(&sh), "echo '~' \"~/x\" \\~ a~ x/~ ~bob ./~ ~~"));
    CHECK(!sh.glob_line);                       // the block went with the line
    home_is("echo hi > ~/f", "echo hi");
    CHECK(!strcmp(tee_path, "/home/alice/f"));
    home_is("echo hi | tee ~/g", "echo hi");
    CHECK(!strcmp(tee_path, "/home/alice/g"));
    // A program by its path.
    bn_ran_n = 0;
    type("~/tools/bn-x ~/data\r");
    CHECK(bn_ran_n == 1 && !strcmp(bn_ran[0], "native|/home/alice/tools/bn-x|/home/alice/data"));
}

TEST(home_before_the_patterns) {
    static const char *const card[] = {"/home/", "/home/alice/", "/home/alice/a.txt",
                                       "/home/alice/b.txt", NULL};
    start_alice();
    stub_glob_fs_set(card);
    home_is("rm ~/*.txt", "rm /home/alice/a.txt /home/alice/b.txt");
    CHECK(!sh.glob_line);
    home_is("rm ~/x ~/*.none", "rm /home/alice/x /home/alice/*.none");
    clear_out();
    n_executed = 0;
    stub_glob_fs_fail(true);
    type("rm ~/*.txt\r");                       // the pattern refused: the home's block goes too
    CHECK(!n_executed && !sh.glob_line);
    stub_glob_fs_fail(false);
}

TEST(home_none_refuses_the_line) {
    start_alice();
    shell_set_user(&sh, 1001, "bob");
    static const char *const lines[] = {"rm ~/x", "echo ~", "who > ~/f", "cat /x | tee ~/f", "~/plot"};
    for (unsigned i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        n_executed = 0;
        clear_out();
        feed(lines[i]);
        type("\r");
        CHECK(!n_executed);
        CHECK_HAS("\n~: you have no home directory\n");
    }
    home_is("echo '~'", "echo ~");
}

// Only a line that takes a path there mounts a card for it.
TEST(home_mounts_only_for_a_path) {
    static const struct { const char *line; bool mounts; } t[] = {
        {"cp ~/a /b", true}, {"cd ~", true}, {"who > ~/f", true}, {"who | tee ~/f", true},
        {"echo ~", false}, {"who ~", false}, {"echo ~ > /f", false},
    };
    start_alice();
    home_card = false;
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        home_mounts = 0;
        clear_out();
        feed(t[i].line);
        type("\r");
        CHECK_EQ(home_mounts, t[i].mounts);
        if (!t[i].mounts)
            CHECK_HAS("~: the card isn't mounted\n");
    }
    home_card = true;
}

// A line is never longer than one that can be typed.
TEST(home_keeps_the_lines_limit) {
    start_alice();
    char line[SHELL_LINE_MAX + 1] = "echo ", want[2 * SHELL_LINE_MAX] = "echo";
    for (int i = 0; i < 20; i++) {
        strcat(line, i ? " ~" : "~");
        strcat(want, " /home/alice");
    }
    home_is(line, want);                        // 4 + 20 * 12 bytes
    n_executed = 0;
    clear_out();
    strcat(line, " ~ ~");
    feed(line);
    type("\r");
    CHECK(!n_executed);
    CHECK_HAS("the line is too long with the home in place of ~\n");
}

// A line kept for later keeps its bare ~, quoted ones stay quoted (watch, cron add).
TEST(home_stays_in_a_line_kept_for_later) {
    start_alice();
    clear_out();
    type("rejoin ls ~ ~/x ~/'a b' '~' '~/y' ~bob 'a&b'\r");
    CHECK_HAS("\n[ls ~ ~/x ~/'a b' '~' '~/y' ~bob 'a&b']\n");
    type("rejoin ls > ~/f\r");                  // the redirect is this line's own
    CHECK(!strcmp(tee_path, "/home/alice/f"));
    char *text;
    size_t len;
    bool failed;
    const char *why;
    n_executed = 0;                             // and each run of it looks the home up
    CHECK_EQ(capture("echo ~/x", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(n_executed == 1 && !strcmp(executed[0], "echo /home/alice/x"));
    heap_release(HEAP_EDIT, text);
    CHECK(!sh.glob_capture);
}

// A command the user may not run doesn't touch the line's file, wherever it stands; one that fails by itself does.
TEST(a_refused_command_leaves_the_file) {
    static const struct { const char *line; bool opens; } t[] = {
        {"gated > /f\r", false},           {"gated >> /f\r", false},     {"gatedc > /f\r", false},
        {"who; gated > /f\r", false},      {"who && gatedc > /f\r", false}, {"time gated > /f\r", false},
        {"gated | grep x > /f\r", false},  {"gated > /f &\r", false},    {"who && gated > /f &\r", false},
        {"say a | gated > /f\r", false},   {"gatedw sync > /f\r", false}, {"gated | tee /good > /f\r", false},
        {"fails > /f\r", true},               {"who > /f\r", true},             {"gatedw > /f\r", true},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start_sudo(&io_sudo);
        tee_path[0] = '\0';
        feed(t[i].line);
        idle(10);
        if ((tee_path[0] != '\0') != t[i].opens)
            fprintf(stderr, "%s: %s\n%s\n", t[i].line, tee_path, fake.out);
        CHECK((tee_path[0] != '\0') == t[i].opens);
        CHECK(!tee_open_now);
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_EDIT), 0u);
    }
}

// `sudo`: the home of whoever typed the line (sudo.md §3); a script's lines, of whom it runs as.
TEST(home_with_sudo_and_in_a_script) {
    // Typed, but run as one job: the typist's home, in root's part and in the others.
    start_sudo(&io_sudo);
    n_executed = 0;
    type("sudo cp ~/a /b && cp ~/c /d &\r");
    type("right\r");
    idle(20);
    CHECK(n_executed == 2 && !strcmp(executed[0], "cp /home/alice/a /b") && !strcmp(executed[1], "cp /home/alice/c /d"));
    start_sudo(&io_sudo);                           // sudo watch 'cp ~/a /b; cp ~/c /d'
    type("raw\r");
    CHECK(shell_raw_mode(&sh));
    sh.job.elevated = 1;
    char *text;
    size_t len;
    bool gone;
    const char *why_not;
    n_executed = 0;
    CHECK_EQ(capture("cp ~/a /b; cp ~/c /d", 4096, &text, &len, &gone, &why_not), SHELL_CAPTURE_DONE);
    heap_release(HEAP_EDIT, text);
    CHECK(n_executed == 2 && !strcmp(executed[0], "cp /home/alice/a /b") && !strcmp(executed[1], "cp /home/alice/c /d"));
    start_sudo(&io_sudo);
    n_executed = 0;
    type("sudo cp ~/a /b\r");
    type("right\r");
    idle(6);
    CHECK(n_executed == 1 && !strcmp(executed[0], "cp /home/alice/a /b"));
    start_sudo(&io_sudo);
    ff_reset();
    ff_put("/s", "cp ~/a /b\n~/tools/bn-x\n");
    n_executed = 0;
    bn_ran_n = 0;
    type("sh /s\r");
    idle(10);
    CHECK(bn_ran_n == 1 && !strcmp(bn_ran[0], "native|/home/alice/tools/bn-x"));
    bool hers = false, roots = false;
    for (int i = 0; i < n_executed && i < 16; i++)
        hers |= !strcmp(executed[i], "cp /home/alice/a /b");
    CHECK(hers);
    start_sudo(&io_sudo);
    ff_reset();
    ff_put("/s", "cp ~/a /b\n");
    n_executed = 0;
    type("sudo sh /s\r");
    type("right\r");
    idle(12);
    for (int i = 0; i < n_executed && i < 16; i++)
        roots |= !strcmp(executed[i], "cp /root/a /b");
    CHECK(roots);
    char why[120];
    CHECK(shell_sub_check(&sh, "~/tools/bn-x a", true, why, sizeof(why)) == NULL);
    const char *no = shell_sub_check(&sh, "~/tools/nosuch", false, why, sizeof(why));
    CHECK(no && strstr(no, "unknown command"));
    shell_set_user(&sh, 1001, "bob");
    no = shell_sub_check(&sh, "~/tools/bn-x", false, why, sizeof(why));
    CHECK(no && !strcmp(no, "~: you have no home directory"));
}

// Tab after ~/ looks in the home and leaves the ~; a name that starts with one is escaped.
TEST(home_tab) {
    start_alice();
    type("cat ~\t");
    CHECK(line_is("cat ~/"));
    type("no\t");
    CHECK(!strcmp(listed, "/home/alice/"));
    CHECK(line_is("cat ~/notes.txt "));
    start_alice();
    type("who > ~/no\t");
    CHECK(line_is("who > ~/notes.txt "));
    start_alice();
    type("cat '~/no\t");                        // quoted: a directory called ~
    CHECK(!strcmp(listed, "~/"));
    start_alice();
    type("cat /tilde/\t");
    CHECK(line_is("cat /tilde/~odd "));
    start_alice();
    snprintf(sh.cwd, sizeof(sh.cwd), "/tilde");
    type("cat \t");
    CHECK(line_is("cat \\~odd "));
    start_alice();
    type("cat /signs/\t");                      // what the line would refuse goes in escaped
    CHECK(line_is("cat /signs/a\\&b\\;c\\<d "));
    start_alice();
    bn_tab = true;                              // an app by its path: file names follow
    type("~/tools/bn-x ~/no\t");
    CHECK(line_is("~/tools/bn-x ~/notes.txt "));
    shell_set_user(&sh, 1001, "bob");
    type("\x15" "cat ~/no\t");
    CHECK(line_is("cat ~/no"));
}

// Wrong, Ctrl-C at the question, nothing typed, Ctrl-C during the check, the session's end: no root.
TEST(sudo_without_the_right_password_runs_nothing) {
    static const struct { const char *keys; int begun, aborts; const char *says; } t[] = {
        {"wrong\r", 1, 0, "sudo: wrong password\n"},
        {"\x03", 0, 0, "^C"},
        {"\r", 0, 0, ""},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start_sudo(&io_sudo);
        type("sudo who\r");
        feed(t[i].keys);
        idle(6);
        CHECK_ACTED("");
        CHECK_EQ(sc_begun, t[i].begun);
        CHECK_HAS(t[i].says);
        CHECK(sh.job.failed);
        CHECK_ALICES();
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    }
    start_sudo(&io_sudo);
    type("sudo who\r");
    feed("right\r");
    feed("ls\x1a\x03who\r");                   // the check's keys: only Ctrl-C counts
    idle(6);
    CHECK_EQ(sc_aborts, 1);
    CHECK_ACTED("");
    CHECK_ALICES();
    type("sudo who\r");
    feed("right\r");
    memset(acted, 0, sizeof(acted));
    shell_end(&sh);
    CHECK_EQ(sc_aborts, 2);
    CHECK_ACTED("");
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
}

static int sudo_ran;
static void sudo_ran_run(shell_t *s, int argc, char **argv) { (void)s, (void)argc, (void)argv; sudo_ran++; }
static const shell_cmd_t t_dispatch[] = {
    {"fg", NULL, sudo_ran_run, NULL, SHELL_SCREEN}, {"cd", NULL, sudo_ran_run, NULL, 0},
    {"native", NULL, sudo_ran_run, NULL, 0}, {0}};
static const shell_cmd_t *const sudo_tables[] = {t_dispatch, NULL};

TEST(sudo_is_refused_before_it_asks) {
    start_sudo(&io_sudo);
    key_ok = false;
    type("sudo who\r");
    CHECK_HAS("sudo: this session's key may not");
    CHECK(!sh.ask.fn);
    key_ok = true;
    sc_no = "no console password is set";
    type("sudo who\r");
    CHECK_HAS("sudo: no console password is set\n");
    CHECK(!sh.ask.fn);
    sc_no = NULL;
    static const char *const own[] = {"sudo who", "fg", "bg", "jobs", "kill %1", "cd /", "exit", "logout",
                                      "attach 1", "time fg", "logout | wc"};
    for (unsigned i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
        clear_out();
        type("sudo ");
        feed(own[i]);
        type("\r");
        CHECK_HAS("is the session's own");
        CHECK(!sh.ask.fn);
    }
    char kill[] = "kill", nine[] = "-9", job1[] = "%1", id[] = "104";
    CHECK(sudo_session_word(3, (char *[]){kill, nine, job1, NULL}));    // seen when it starts, behind the password
    CHECK(sudo_session_word(3, (char *[]){kill, id, job1, NULL}));
    CHECK(!sudo_session_word(3, (char *[]){kill, nine, id, NULL}));
    clear_out();
    type("sudo kill 104\r");                    // by its number it is root's to stop
    CHECK_LACKS("is the session's own");
    CHECK(sh.ask.fn);
    type("\x03");
    clear_out();
    type("sudo\r");
    CHECK_HAS("usage: sudo <command line>");
    type("time sudo who\r");
    CHECK(!sh.ask.fn);
    // In quotes it passes that look, and the dispatch refuses it when the line runs. A script's line may
    // `cd`: it has a directory of its own.
    static char fg_word[] = "fg", cd_word[] = "cd", file[] = "x.bin";
    char *fg_argv[] = {fg_word, NULL}, *cd_argv[] = {cd_word, NULL};
    sh.job.elevated = SHELL_ELEVATED;
    clear_out();
    CHECK(shell_dispatch(&sh, sudo_tables, 1, fg_argv));
    CHECK_HAS("sudo: 'fg' is the session's own");
    CHECK_EQ(sudo_ran, 0);
    sh.job.route = (void *)&sh;
    CHECK(shell_dispatch(&sh, sudo_tables, 1, cd_argv));
    sh.job.route = NULL;
    CHECK_EQ(sudo_ran, 1);
    static char native_word[] = "native";
    char *native_argv[] = {native_word, file, NULL};
    CHECK(shell_dispatch(&sh, sudo_tables, 2, native_argv));    // a program is root
    CHECK_LACKS("\"nobody\"");
    sh.job.elevated = 0;
    clear_out();
    CHECK(shell_dispatch(&sh, sudo_tables, 1, fg_argv));
    CHECK(shell_dispatch(&sh, sudo_tables, 2, native_argv));
    CHECK_LACKS("sudo");
    CHECK_EQ(sudo_ran, 4);
    shell_end(&sh);
    start_sudo(&io_sudo_noterm);
    type("sudo who\r");
    CHECK_HAS("sudo: needs a terminal");
    CHECK(!sh.ask.fn);
    shell_end(&sh);
    // The key lost its right between the question and the answer, or during the check.
    for (int k = 0; k < 2; k++) {
        start_sudo(&io_sudo);
        type("sudo who\r");
        key_ok = k;
        feed("right\r");
        key_ok = false;
        idle(6);
        CHECK_EQ(sc_begun, k);
        CHECK_ACTED("");
        CHECK_HAS("sudo: this session's key may not");
        CHECK_ALICES();
        shell_end(&sh);
    }
    // In a script, root's too.
    start_sudo(&io_sudo);
    ff_put("/x.sh", "sudo who\n");
    type("sh x.sh\r");
    idle(6);
    as_root("sh x.sh");
    idle(6);
    CHECK_ACTED("");
    CHECK(!sh.ask.fn);
    shell_end(&sh);
}

// The rest of a pasted block isn't the password, in one read or many, nor typed ahead of the line.
TEST(what_came_with_the_sudo_line_is_not_its_answer) {
    start_sudo(&io_sudo);
    feed("sudo who\rright\rwho\r");
    CHECK(sh.ask.fn && sc_begun == 0);
    CHECK_EQ(sh.ahead.len, 0u);
    idle(4);
    CHECK(sh.ask.fn && sc_begun == 0);
    CHECK_ACTED("");
    fake_now_us += 100000;
    type("right\r");                            // typed now: it is
    idle(6);
    CHECK_ACTED("r");
    type("sudo -k\r");
    memset(acted, 0, sizeof(acted));
    sc_begun = 0;
    type("job\r");
    feed("sudo who\rright\r");
    idle(8);
    CHECK(sh.ask.fn && sc_begun == 0);
    CHECK_ACTED("uuu");
    char big[400];
    fake_now_us += 100000;
    type("\x03");
    snprintf(big, sizeof(big), "sudo who\r%0300d\rright\r", 0);
    feed(big);
    CHECK(sh.ask.fn && sc_begun == 0);
    CHECK_EQ(sh.le.len, 0u);
    shell_end(&sh);
}

// A finished job's notice and output wait for the line the password was given for.
TEST(a_notice_does_not_take_the_place_of_the_sudo_line) {
    start_sudo(&io_sudo);
    job_steps = 2;
    type("job &\r");
    type("sudo who\r");
    idle(6);                                    // it ends while the question is open
    memset(acted, 0, sizeof(acted));
    feed("right\r");
    idle(8);
    CHECK_ACTED("r");
    CHECK_HAS("[1] done: job");
    CHECK_EQ(bg_used(&sh), 0);
    CHECK_ALICES();
    shell_end(&sh);
}

// Input held back because the pass's output was used up is dropped too, when it can be read.
static int tight_space;
static int tight_read(void *ctx, char *buf, int len) { return tight_space > 0 ? fake_read(ctx, buf, len) : 0; }
static bool tight_queued;                   // by output still going out, not by the budget
static int tight_room(void *ctx) { (void)ctx; return tight_queued ? 100 : tight_space; }
static bool tight_backlog(void *ctx) { (void)ctx; return tight_queued && !tight_space; }
static void tight_write(void *ctx, const char *buf, int len) {
    if (len > 1 && !memcmp(buf + len - 2, ": ", 2))
        tight_space = 0;                        // the question took the rest of the pass
    fake_write(ctx, buf, len);
}
TEST(a_paste_cut_by_the_output_budget_is_not_the_answer) {
    static const shell_io_t io = {
        .name = "ssh", .read = tight_read, .write = tight_write, .logout = fake_logout,
        .columns = fake_columns, .write_space = tight_room, .out_backlog = tight_backlog,
        .may_sudo = key_may_sudo,
    };
    for (int q = 0; q < 2; q++) {
        tight_queued = q;
        start_sudo(&io);
        tight_space = 4096;
        char paste[120];
        snprintf(paste, sizeof(paste), "sudo who\r%060d\rright\r", 0);
        feed(paste);
        CHECK(sh.ask.fn && fake.in_pos < strlen(paste));
        shell_poll(&sh);                        // still no room
        tight_space = 4096;
        shell_poll(&sh);
        CHECK_EQ(fake.in_pos, strlen(paste));
        CHECK(sh.ask.fn && sc_begun == 0 && sh.le.len == 0);
        CHECK(hurry_take());
        shell_poll(&sh);                        // nothing more of it
        fake_now_us += 100000;
        feed("right\r");
        idle(6);
        CHECK_EQ(sc_begun, 1);
        CHECK_ACTED("r");
        shell_end(&sh);
    }
}

// Tab after `sudo` offers root's words (never the console's), also after `sudo time`; without it, not.
TEST(tab_after_sudo_offers_roots_words) {
    start_sudo(&io_sudo);
    char got[64];
    static const struct { const char *typed, *line; } t[] = {
        {"sudo hostn", "sudo hostname "}, {"sudo time hostn", "sudo time hostname "},
        {"sudo timectl sync sn", "sudo timectl sync sntp "}, {"timectl sync sn", "timectl sync sn"},
        {"time sudo hostn", "time sudo hostn"}, {"sudo setu", "sudo setu"},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        type("\x15");
        feed(t[i].typed);
        type("\t");
        snprintf(got, sizeof(got), "%.*s", (int)sh.le.len, sh.le.text);
        if (strcmp(got, t[i].line))
            fprintf(stderr, "  \"%s\" gave \"%s\"\n", t[i].typed, got);
        CHECK(!strcmp(got, t[i].line));
    }
    shell_end(&sh);
}

TEST(sudo_in_a_root_shell_asks_nothing) {
    start(&io_plain);
    shell_set_user(&sh, SHELL_UID_ROOT, "root");
    memset(acted, 0, sizeof(acted));
    type("sudo who\r");
    CHECK_ACTED("r");
    CHECK(!sh.ask.fn && !sh.job.elevated);
    CHECK_HAS("who: root 0");
    shell_end(&sh);
}

// --- the password, remembered for a minute (docs/design/sudo.md §5.5) ----------------------------

#define SUDO_MINUTE 60000000ull
// alice gave the password at 1 s, and her root line has run.
static void start_remembered(void) {
    start_sudo(&io_sudo);
    fake_now_us = 1000000;
    type("sudo who\r");
    type("right\r");
    idle(6);
    CHECK_ACTED("r");
    memset(acted, 0, sizeof(acted));
    clear_out();
}
// Does `sudo who` run now without a question? If it asks, nothing has run, and the question is closed.
static bool runs_unasked(void) {
    memset(acted, 0, sizeof(acted));
    int begun = sc_begun;
    type("sudo who\r");
    bool asked = sh.ask.fn != NULL;
    CHECK(asked == !*acted && sc_begun == begun);
    if (asked)
        type("\x03");
    CHECK(!sh.job.elevated && !shell_is_root(&sh));
    memset(acted, 0, sizeof(acted));
    return !asked;
}

TEST(sudo_asks_nothing_for_a_minute_from_the_last_line) {
    start_remembered();
    CHECK_ALICES();                             // the line between is hers
    fake_now_us = 1000000 + SUDO_MINUTE - 1;
    CHECK(runs_unasked());
    fake_now_us += SUDO_MINUTE - 1;                  // that one began the minute again
    CHECK(runs_unasked());
    fake_now_us += SUDO_MINUTE;
    CHECK(!runs_unasked());
    CHECK(!runs_unasked());                     // the question alone gives nothing
    shell_end(&sh);
    // From the line's start: a root job longer than a minute leaves nothing.
    start_remembered();
    job_steps = 3;
    type("sudo job\r");
    fake_now_us += SUDO_MINUTE;
    idle(6);
    CHECK(!sh.job.fn && !runs_unasked());
    shell_end(&sh);
    // A line that fails has begun it again, one that is refused hasn't.
    start_remembered();
    fake_now_us += SUDO_MINUTE - 1;
    type("sudo nosuchcommand\r");
    fake_now_us += SUDO_MINUTE - 1;
    type("sudo cd /\r");
    CHECK_HAS("session's own");
    fake_now_us += 1;
    CHECK(!runs_unasked());
    shell_end(&sh);
}

static void f_k(void) { type("sudo -k\r"); }
static void f_k_and(void) { type("sudo -k &\r"); CHECK_HAS("usage: sudo <command line>"); }
static void f_logout(void) { feed("logout\rwho\r"); idle(1); fake_now_us += 100000; CHECK_EQ(fake.logouts, 1); memset(acted, 0, sizeof(acted)); }
static void f_password(void) { sc_stamp++; }
static void f_left(void) { shell_left(&sh); }
static void f_rebind(void) { shell_rebind(&sh, &io_sudo, &fake); }
static void f_user(void) { shell_set_user(&sh, 1001, "bob"); shell_set_user(&sh, 1000, "alice"); }
static void f_session(void) {
    shell_end(&sh);
    shell_bind(&sh, &io_sudo, &fake);
    shell_set_user(&sh, 1000, "alice");
}
static void f_end(void) { shell_end(&sh); }
static void f_bind(void) { shell_bind(&sh, &io_sudo, &fake); shell_set_user(&sh, 1000, "alice"); }
static void f_key(void) { key_ok = false; type("sudo who\r"); key_ok = true; }
static void f_off(void) { sc_off = "off"; type("sudo who\r"); CHECK_HAS("sudo: off\n"); sc_off = NULL; }

TEST(each_way_the_remembered_password_is_forgotten) {
    static void (*const ways[])(void) = {f_k, f_k_and, f_logout, f_password, f_left,
                                         f_rebind, f_user, f_session, f_end, f_bind, f_key, f_off};
    for (unsigned i = 0; i < sizeof(ways) / sizeof(ways[0]); i++) {
        start_remembered();
        CHECK(runs_unasked());
        ways[i]();
        CHECK_ACTED("");
        bool forgot = !runs_unasked();
        if (!forgot)
            fprintf(stderr, "  way %u\n", i);
        CHECK(forgot);
        shell_end(&sh);
    }
}

// Only a right answer is remembered: not a wrong one, a cancelled check, or one whose key lost its right.
TEST(only_a_right_answer_is_remembered) {
    for (int k = 0; k < 3; k++) {
        start_sudo(&io_sudo);
        type("sudo who\r");
        feed(k == 0 ? "wrong\r" : "right\r");
        if (k == 1)
            feed("\x03");
        key_ok = k != 2;
        idle(6);
        key_ok = true;
        CHECK_ACTED("");
        CHECK(!runs_unasked());
        shell_end(&sh);
    }
}

// Nothing but a line typed at this prompt has it: another session of the same user, a script, a line
// in its middle, a background job.
TEST(nothing_else_has_the_remembered_password) {
    start_remembered();
    static shell_t other;
    shell_init(&other, &io_sudo, &fake);
    shell_set_user(&other, 1000, "alice");
    CHECK(!other.sudo_until_us && sh.sudo_until_us);
    shell_end(&other);
    shell_forget(&other);
    ff_put("/x.sh", "sudo who\n");
    type("sh x.sh\r");
    idle(6);
    CHECK_ACTED("");
    type("time sudo who\r");
    type("who | sudo who\r");
    CHECK(!strchr(acted, 'r') && !sh.ask.fn);
    memset(acted, 0, sizeof(acted));
    job_steps = 3;
    type("job &\r");
    CHECK(runs_unasked());
    idle(6);
    CHECK(!strchr(acted, 'r'));
    CHECK_ALICES();
    // Without a terminal it is refused all the same.
    sh.io = &io_sudo_noterm;
    memset(acted, 0, sizeof(acted));
    type("sudo who\r");
    CHECK_HAS("needs a terminal");
    CHECK_ACTED("");
    shell_end(&sh);
}

// Within the minute a pasted block's `sudo` lines run as typed ones do (§7), each line its own user's.
TEST(a_paste_within_the_minute_runs) {
    start_remembered();
    feed("sudo who\rwho\rsudo who\r");
    idle(4);
    CHECK_ACTED("rur");
    shell_end(&sh);
}

// A wait after someone's wrong answer, or their check, holds up a password, not a remembered one.
TEST(a_remembered_password_waits_for_nobody) {
    start_remembered();
    log_init(&log_hooks);
    log_set_history_level(SOS_LOG_DEBUG);
    sc_no = "too soon after a wrong password";
    CHECK(runs_unasked());
    CHECK_EQ(logged("sudo: who (password remembered)"), 1);     // the log tells the two apart
    sc_no = NULL;
    type("sudo -k\r");
    type("sudo who\r");
    type("right\r");
    idle(6);
    CHECK_EQ(logged("sudo: who"), 2);
    CHECK_EQ(logged("(password remembered)"), 1);
    shell_end(&sh);
}

// --- a program's line (shell_program_line_start(), native/progrun.h) --------------------------------

static char pl_says[128];
static const char *pl_why;
static bool pl_failed;
static char pl_text[2048];              // what it gave

static shell_capture_t program_line(const char *line) {
    static char buf[SHELL_LINE_MAX + 1];
    char *text = NULL;
    size_t len = 0;
    snprintf(buf, sizeof(buf), "%s", line);
    pl_text[0] = '\0';
    pl_why = shell_program_line_start(&sh, buf, sizeof(buf), 1024, pl_says, sizeof(pl_says));
    CHECK(!sh.program_line && !sh.program_says);
    shell_capture_t r = pl_why ? SHELL_CAPTURE_GONE : SHELL_CAPTURE_MORE;
    for (int i = 0; i < 100 && r == SHELL_CAPTURE_MORE; i++) {
        r = shell_program_line_feed(&sh, false, &text, &len, &pl_failed, &pl_why);
        CHECK(!sh.program_line);
    }
    if (r == SHELL_CAPTURE_DONE) {
        snprintf(pl_text, sizeof(pl_text), "%.*s", (int)len, text);
        heap_release(HEAP_EDIT, text);
    }
    CHECK(shell_raw_mode(&sh) && sh.job.key == fake_raw_key);
    return r;
}

// Root at the serial console: what only that console may do is refused in a line that a program runs, whatever
// stands around it, and is allowed again right behind it.
TEST(a_programs_line_hasnt_the_consoles_rights) {
    start(&io_admin);
    type("gatedc\r");
    CHECK_HAS("<gatedc>");
    type("needconsole\r");
    CHECK_LACKS("only on the serial console");
    ff_reset();
    ff_write("/s", "needconsole\n", 12, false);
    ff_write("/t", "consolecmd\n", 11, false);
    ff_write("/u", "sh /s\n", 6, false);
    type("raw\r");
    clear_out();
    static const char *const lines[] = {"gatedc", "needconsole", "quiet; needconsole", "fails || needconsole", "quiet; consolecmd",
                                        "sh /s", "sh /t", "sh /u", "quiet; sh /u", "needconsole | head 3"};
    for (size_t i = 0; i < sizeof(lines) / sizeof(*lines); i++) {
        shell_capture_t r = program_line(lines[i]);
        const char *said = r == SHELL_CAPTURE_DONE ? pl_text : pl_why ? pl_why : "";
        CHECK(strstr(said, "only on the serial console"));
        CHECK(!strstr(pl_text, "<gatedc>") && !strstr(pl_text, "<consolecmd>"));
        CHECK(shell_is_console(&sh));
        CHECK(shell_rights(&sh) == (SHELL_ROOT | SHELL_CONSOLE));
    }
    CHECK_OUT("");
    // Root's own right stays, and the record still names the channel.
    CHECK_EQ(program_line("gated"), SHELL_CAPTURE_DONE);
    CHECK(strstr(pl_text, "<gated>"));
    sh.program_line = true;
    char by[80];
    shell_by_as(&sh, SHELL_UID_ROOT, by, sizeof(by));
    CHECK(!strcmp(by, "root on the console"));
    CHECK(!shell_is_console(&sh) && shell_is_root(&sh));
    sh.program_line = false;
    type("\x11");
    shell_end(&sh);
}

// Within the minute that the password is remembered: no line of a program's runs as root, asks, or begins the minute again.
TEST(a_programs_line_cant_sudo) {
    static const char *const card[] = {"/sudo", NULL};
    static const char *const lines[] = {
        "sudo who", "\"sudo\" who", "'su'do who", "time sudo who", "who; sudo who", "sudo who; who", "fails || sudo who", "who && sudo who",
        "who | sudo who", "sud* who", "who; sud* who", "sh /s", "sh /u", "who; sh /s"};
    start_remembered();
    ff_reset();
    ff_write("/s", "sudo who\n", 9, false);
    ff_write("/u", "sh /s\n", 6, false);
    stub_glob_fs_set(card);
    type("raw\r");
    clear_out();
    const uint64_t until = sh.sudo_until_us;
    const int begun = sc_begun;
    CHECK(until);
    for (size_t i = 0; i < sizeof(lines) / sizeof(*lines); i++) {
        memset(acted, 0, sizeof(acted));
        fake_now_us += 1000;
        (void)program_line(lines[i]);
        CHECK(!strchr(acted, 'r') && !strstr(pl_text, "root"));
        CHECK(!sh.root_line && !sh.ask.fn && !shell_any_elevated(&sh));
        CHECK(sh.sudo_until_us == until && sc_begun == begun);
    }
    CHECK_OUT("");
    type("\x11");
    idle(3);
    CHECK_ALICES();
    stub_glob_fs_set(NULL);
    shell_end(&sh);
}

// A program that `sudo` started: its lines are root's, and nothing of that stays.
TEST(a_programs_line_has_its_jobs_rights) {
    start_sudo(&io_sudo);
    as_root("raw");
    CHECK(shell_raw_mode(&sh));
    CHECK_EQ(program_line("who; who"), SHELL_CAPTURE_DONE);
    CHECK(strstr(pl_text, "who: root 0"));
    type("\x11");
    idle(3);
    CHECK_ALICES();
    shell_end(&sh);
}

// What can't run in one, and that the terminal hears nothing of it.
TEST(a_programs_line_refuses_what_watch_does) {
    static const struct {
        const char *line, *why;
    } rows[] = {
        {"ask", "it asks a question"},     {"raw", "it takes the whole screen"}, {"quiet; raw", NULL},
        {"cmd | more", "'| more'"},        {"cmd | nofilter", "nofilter"},       {"cmd |", "a filter must follow"},
        {"cmd > ", "usage: <command> > <path>"},    {"; cmd", "a command before it"},     {"job &", "'&'"},
        {"who; job &", "'&'"},             {"fg", "can't be watched"},           {"fg; who", "only at the prompt"},
        {"kill %1; who", "only at the prompt"}, {"chat", "can't be watched"},  {"who; chat", "only at the prompt"},
        {"", "nothing to run"},            {"who 'x", NULL},
    };
    start(&io_plain);
    type("raw\r");
    clear_out();
    for (size_t i = 0; i < sizeof(rows) / sizeof(*rows); i++) {
        const int before = n_executed;
        const shell_capture_t r = program_line(rows[i].line);
        CHECK(!sh.ask.fn && !piped_now());
        if (rows[i].why) {
            CHECK_EQ(r, SHELL_CAPTURE_GONE);
            if (!(strstr(pl_says, rows[i].why) || (pl_why && strstr(pl_why, rows[i].why))))
                printf("%s: says '%s', why '%s'\n", rows[i].line, pl_says, pl_why ? pl_why : "");
            CHECK(strstr(pl_says, rows[i].why) || (pl_why && strstr(pl_why, rows[i].why)));
        }
        if (i >= 3 && rows[i].why)
            CHECK_EQ(n_executed, before);
    }
    CHECK_OUT("");
    // Behind the console's lock, where no command is offered: the same line runs, the same is refused.
    no_tables = true;
    CHECK_EQ(program_line("who"), SHELL_CAPTURE_DONE);
    CHECK(strstr(pl_text, "who: "));
    CHECK_EQ(program_line("fg"), SHELL_CAPTURE_GONE);
    no_tables = false;
    // Its session goes to another channel meanwhile (a detached session): it runs on.
    job_steps = 3;
    char line[] = "job", *text;
    size_t len;
    CHECK(!shell_program_line_start(&sh, line, sizeof(line), 1024, pl_says, sizeof(pl_says)));
    CHECK_EQ(shell_program_line_feed(&sh, false, &text, &len, &pl_failed, &pl_why), SHELL_CAPTURE_MORE);
    shell_rebind(&sh, &io_noterm, sh.ctx);
    while (shell_program_line_feed(&sh, false, &text, &len, &pl_failed, &pl_why) == SHELL_CAPTURE_MORE) {}
    CHECK(len && strstr(text, "step 3"));
    heap_release(HEAP_EDIT, text);
    shell_rebind(&sh, &io_plain, sh.ctx);
    type("\x11");
    raw_cancels = 0;                            // the captured one's
}

TEST(sudo_k_says_nothing_and_a_root_shell_takes_it) {
    start_sudo(&io_sudo);
    type("sudo -k\r");
    CHECK(!strstr(fake.out, "usage") && !sh.ask.fn && !sh.job.failed);
    type("sudo -k who\r");
    CHECK_HAS("sudo -k ");
    CHECK(!sh.ask.fn);
    CHECK_ACTED("");
    shell_set_user(&sh, SHELL_UID_ROOT, "root");
    clear_out();
    type("sudo -k\r");
    CHECK_LACKS("usage");
    CHECK_LACKS("unknown");
    CHECK(!sh.sudo_until_us);
    shell_end(&sh);
}

TEST(needs_root_names_sudo_where_it_works) {
    start_sudo(&io_sudo);
    type("needadmin\r");
    CHECK_HAS("this needs root: type it again with sudo in front");
    key_ok = false;
    clear_out();
    type("needadmin\r");
    CHECK_LACKS("sudo");
    CHECK_HAS("log in as root");
    shell_end(&sh);
}

// The connection goes (§5.3): questions, programs and the password end; a job goes on, and ends when
// it asks. Alice's own things stay.
TEST(a_dropped_connection_ends_what_a_root_line_could_be_told) {
    start_sudo(&io_sudo);
    as_root("ask");
    memset(acted, 0, sizeof(acted));
    CHECK(shell_any_elevated(&sh));
    shell_left(&sh);
    CHECK_ACTED("r");
    CHECK_HAS("answered <(cancelled)>");
    CHECK(!shell_any_elevated(&sh));
    CHECK_ALICES();
    as_root("askagain");                        // it asks again whatever it hears
    shell_left(&sh);
    CHECK(!sh.ask.fn && !shell_any_elevated(&sh));
    CHECK_ALICES();
    int cancels = raw_cancels;
    as_root("raw");
    shell_left(&sh);
    CHECK(raw_cancels == cancels + 1 && !sh.job.fn);
    CHECK_ALICES();
    type("sudo who\r");
    shell_left(&sh);
    CHECK(!sh.ask.fn);
    type("sudo who\r");
    feed("right\r");
    shell_left(&sh);
    CHECK_EQ(sc_aborts, 1);
    idle(6);
    CHECK_ALICES();
    // Jobs: one that only runs goes on as root; one that asks later is cancelled, attached or not.
    job_steps = 6;
    as_root("job");
    memset(acted, 0, sizeof(acted));
    shell_left(&sh);
    CHECK(sh.job.fn && shell_is_root(&sh));
    idle(8);
    CHECK(strlen(acted) >= 4 && !strchr(acted, 'u'));
    CHECK_ALICES();
    for (int bg = 0; bg < 2; bg++) {
        job_steps = 6;
        job_ask_step = 3;
        clear_out();
        as_root(bg ? "job &" : "job");
        shell_left(&sh);
        fake_answer_cancels = 0;
        idle(10);
        CHECK_EQ(fake_answer_cancels, 1);
        CHECK(!sh.ask.fn && !shell_any_elevated(&sh) && bg_used(&sh) == 0);
        CHECK_ALICES();
    }
    // Stopped with its question, in the background.
    as_root("ask &");
    idle(4);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_STOPPED);
    CHECK(shell_any_elevated(&sh));
    fake_answer_cancels = 0;
    shell_left(&sh);
    CHECK_EQ(fake_answer_cancels, 1);
    idle(4);
    CHECK_EQ(bg_used(&sh), 0);
    CHECK_ALICES();
    // A password a job asks for once detached: nothing is left to answer.
    static const shell_io_t io_gone = {
        .name = "ssh (detached)", .read = fake_read, .write = fake_write, .columns = no_terminal,
        .detached = true,
    };
    as_root("job &");
    shell_left(&sh);
    sh.io = &io_gone;
    idle(6);
    job_ask_secret = true;
    job_steps = 6;
    job_ask_step = 4;
    as_root("job");
    shell_left(&sh);
    fake_answer_cancels = 0;
    clear_out();
    idle(10);
    CHECK_EQ(fake_answer_cancels, 1);
    const char *said = strstr(fake.out, "sudo: ended");
    CHECK(said && !strstr(said + 1, "sudo: ended"));            // once
    CHECK(!sh.ask.fn && !sh.job.fn);            // no "Enter goes on:" for whoever attaches
    job_ask_secret = false;
    sh.io = &io_sudo;
    idle(6);
    CHECK_ALICES();
    // Root's own login loses nothing: `sudo` changed nothing for it.
    shell_set_user(&sh, SHELL_UID_ROOT, "root");
    type("sudo ask\r");
    shell_left(&sh);
    CHECK(sh.ask.fn == fake_answer);
    type("\x03");
    shell_set_user(&sh, 1000, "alice");
    // Alice's question and program stay.
    type("ask\r");
    shell_left(&sh);
    CHECK(sh.ask.fn == fake_answer);
    type("\x03");
    type("raw\r");
    shell_left(&sh);
    CHECK(sh.job.fn == fake_raw_step);
    type("\x11");
    idle(2);
    CHECK_ALICES();
    shell_end(&sh);
}

// It goes into no history, and `!`-like recall gives alice the line before.
TEST(a_root_line_is_not_in_the_history) {
    start_alice();
    type("who a\r");
    as_root("who b");
    CHECK(!strcmp(shell_last_command(&sh), "who a"));
    shell_end(&sh);
}

TEST(killing_a_stopped_job_cancels_its_question) {
    start(&io_plain);
    job_steps = 5;
    job_ask_step = 2;
    type("job &\r");
    idle(4);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_STOPPED);
    CHECK_EQ(job_cancels, 0);
    clear_out();
    type("kill %1\r");
    idle(4);
    CHECK_EQ(job_cancels, 1);
    CHECK_HAS("[1] killed: job\n");
    CHECK_HAS("answered <(cancelled)>");
    CHECK_EQ(bg_used(&sh), 0);
    job_ask_step = 0;
    shell_end(&sh);
}

// Ctrl-Z stops the foreground job (not a full-screen program's: its key); `bg` runs it on in the
// background, `fg` brings it back with what it printed meanwhile.
TEST(ctrl_z_stops_the_foreground_job_bg_and_fg_resume_it) {
    start(&io_plain);
    job_steps = 60;
    job_partial = false;
    type("job\r");
    idle(2);
    clear_out();
    type("\x1a");
    CHECK_HAS("^Z\n[1] stopped: job\n");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_STOPPED);
    int calls = job_calls;
    idle(4);
    CHECK_EQ(job_calls, calls);
    clear_out();
    type("bg\r");
    CHECK_HAS("[1] job &\n");
    idle(4);
    CHECK(job_calls > calls);
    CHECK_LACKS("step");                    // held
    clear_out();
    type("fg\r");
    idle(3);
    CHECK_HAS("fg\njob\nstep ");          // the held steps first
    CHECK(shell_job_running(&sh));
    clear_out();
    idle(2);
    CHECK_HAS("step ");                     // then live
    type("\x03");
    CHECK_EQ(job_cancels, 1);
    CHECK_EQ(bg_used(&sh), 0);
    clear_out();
    type("raw\r");
    type("\x1a");                           // the program's key
    CHECK(shell_raw_mode(&sh));
    CHECK(n_raw_keys >= 1 && raw_keys_got[n_raw_keys - 1] == 0x1a);
    CHECK_EQ(bg_used(&sh), 0);
    type("\x11");
    idle(2);
    clear_out();
    type("fg\r");
    CHECK_HAS("fg: no background job ('jobs')");
    clear_out();
    type("bg\r");
    CHECK_HAS("bg: no stopped job ('jobs')");
    shell_end(&sh);
}

// Ctrl-Z with a password half typed (typed ahead while the job runs): the stop wipes it, it never
// runs as a command, and `fg` asks again from an empty line.
TEST(ctrl_z_at_a_secret_question_wipes_what_was_typed) {
    start(&io_plain);
    job_steps = 40;
    job_silent = 40;
    type("asksecretjob\r");
    type("hunt");                           // typed ahead: the start of the password
    CHECK_EQ(sh.ahead.len, 4u);
    clear_out();
    type("er\x1a");
    CHECK_HAS("[1] stopped: asksecretjob\n");
    CHECK_EQ(sh.ahead.len, 0u);
    for (size_t i = 0; i < sizeof(sh.ahead.buf); i++)
        CHECK(sh.ahead.buf[i] == 0);
    CHECK_EQ(sh.le.len, 0u);
    CHECK(sh.ask.fn == NULL);
    int ran = n_executed;
    idle(3);
    CHECK_EQ(n_executed, ran);              // nothing typed ran as a command
    CHECK_LACKS("hunt");
    clear_out();
    type("fg\r");
    idle(2);
    CHECK(sh.ask.fn != NULL && sh.ask.secret);
    CHECK_EQ(sh.le.len, 0u);
    type("\x03");                           // Ctrl-C: the job; then the question
    idle(2);
    type("\x03");
    CHECK_HAS("answered <(cancelled)>");
    CHECK_LACKS("hunt");
    job_silent = 0;
    shell_end(&sh);
}

// A question's prompt may hold what the terminal filter draws as '.' (sos.input's is a script's
// text, #1138): the line editor counts the columns drawn. Counted from the bytes these would be
// 3: the selector none, and the broken sequence read as one character with the two bytes after.
TEST(a_prompt_is_as_wide_as_it_is_drawn) {
    start(&io_plain);
    clear_out();
    type("askodd\r");
    CHECK_HAS("a.b.? ");
    CHECK_EQ(sh.shown.prompt_cols, 6u);
    type("\x03");
    CHECK_EQ(sh.shown.prompt_cols, (unsigned)strlen(SHELL_PROMPT));
    shell_end(&sh);
}

TEST(a_stopped_jobs_question_is_taken_over_too) {
    start(&io_plain);
    type("ask &\r");
    idle(2);
    CHECK(shell_question_pending(&sh, fake_answer));
    CHECK(shell_question_cancel(&sh, fake_answer, "console took over 'ask'"));
    CHECK(!shell_question_pending(&sh, fake_answer));
    idle(3);
    CHECK_HAS("console took over 'ask'\n");
    CHECK_HAS("[1] failed: ask\n");
    CHECK_EQ(bg_used(&sh), 0);
    // While a line runs into a file or a filter: the note is for the terminal.
    type("ask &\r");
    idle(2);
    job_steps = 5;
    clear_out();
    type("job > /out.txt\r");
    CHECK(shell_question_cancel(&sh, fake_answer, "console took over 'ask'"));
    idle(8);
    CHECK_HAS("console took over 'ask'\n");
    CHECK(strstr(tee_card, "took over") == NULL && strstr(tee_card, "cancelled") == NULL);
    CHECK(strstr(tee_card, "step") != NULL);
    idle(3);
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

// Two jobs of one shell that ask with the same function, as two programs do: each is found and dropped by its argument.
TEST(questions_are_told_apart_by_their_argument) {
    static int one, two, none;
    start(&io_plain);
    type("ask &\r");
    idle(2);
    type("ask &\r");
    idle(2);
    int *const args[] = {&one, &two};
    int n = 0;
    for (int i = 0; i < SHELL_BG_MAX; i++)
        if (sh.jobs.tab[i] && n < 2)
            sh.jobs.tab[i]->ask.arg = args[n++];
    CHECK_EQ(n, 2);
    CHECK(shell_question_pending_by(&sh, fake_answer, &one) && shell_question_pending_by(&sh, fake_answer, &two));
    CHECK(!shell_question_pending_by(&sh, fake_answer, &none) && !shell_question_pending_by(&sh, fake_answer, NULL));
    shell_question_drop_by(&sh, fake_answer, &none);
    CHECK_EQ(bg_used(&sh), 2);
    shell_question_drop_by(&sh, fake_answer, &one);
    CHECK(!shell_question_pending_by(&sh, fake_answer, &one) && shell_question_pending_by(&sh, fake_answer, &two));
    CHECK(shell_question_pending(&sh, fake_answer));
    shell_question_drop_by(&sh, fake_answer, &two);
    CHECK(!shell_question_pending(&sh, fake_answer));
    idle(8);                                // two notices
    CHECK_EQ(bg_used(&sh), 0);
    type("ask\r");                          // the foreground's
    sh.ask.arg = &one;
    shell_question_drop_by(&sh, fake_answer, &two);
    CHECK(shell_question_pending_by(&sh, fake_answer, &one));
    shell_question_drop_by(&sh, fake_answer, &one);
    CHECK(sh.ask.fn == NULL);
}

// For Lua's prompt and chat (shell.h): a question or job is found in the foreground or in a
// stopped background job, and dropping a stopped job's question ends a job left with nothing.
TEST(questions_and_jobs_are_found_in_background_entries) {
    start(&io_plain);
    type("ask &\r");
    idle(2);
    CHECK(shell_question_pending(&sh, fake_answer));
    CHECK(sh.ask.fn == NULL);
    shell_question_drop(&sh, fake_answer);
    CHECK(!shell_question_pending(&sh, fake_answer));
    idle(3);
    CHECK_HAS("[1] failed: ask\n");
    CHECK_EQ(bg_used(&sh), 0);
    type("ask\r");                          // the foreground's
    CHECK(shell_question_pending(&sh, fake_answer));
    type("rm x");                           // half an answer: it goes with the question, so the
    shell_question_drop(&sh, fake_answer);  // next Enter can't run it as a command (#1138)
    CHECK(sh.ask.fn == NULL);
    CHECK_EQ(sh.le.len, 0u);
    int ran = n_executed;
    type("\r");
    CHECK_EQ(n_executed, ran);
    job_steps = 30;
    type("job &\r");
    CHECK(shell_job_is(&sh, fake_job, bg_at(&sh, 0)->job.arg));
    CHECK(!shell_job_is(&sh, fake_job, &sh));       // the same function for something else
    CHECK(!shell_job_is(&sh, fake_raw_step, bg_at(&sh, 0)->job.arg));
    type("kill %1\r");
    idle(3);
    CHECK(!shell_job_is(&sh, fake_job, NULL));
    // A background job of the same shell, stepped while the foreground waits for an answer, sees
    // the foreground's question as pending (a module asking from inside such a step must not take
    // it for dropped).
    job_steps = 30;
    type("job &\r");
    idle(1);
    CHECK_EQ(pending_seen, 0);
    type("ask\r");
    pending_seen = -1;
    idle(3);
    CHECK_EQ(pending_seen, 1);
    CHECK(sh.ask.fn == fake_answer);
    type("no\r");
    idle(1);
    pending_seen = -1;
    idle(2);
    CHECK_EQ(pending_seen, 0);
    type("kill %1\r");
    idle(3);
    shell_end(&sh);
}

// One question at a time (users.md §8.1, shell/question.c) over the real list of shells
// (shell_bind(), shell_nth()) and real pending questions: the foreground's, a stopped background
// job's, a question of another shell; the message says which, and a shell that has ended, or
// answered, holds nothing.
static void type_in(shell_t *s, fake_t *f, const char *text);

TEST(one_question_at_a_time_over_the_real_shell_list) {
    static const shell_answer_fn asking[] = {fake_answer};
    static shell_t other;
    static fake_t ofake;
    start(&io_admin);                           // the console
    memset(&ofake, 0, sizeof(ofake));
    shell_init(&other, &io_noterm, &ofake);     // alice, session 2
    shell_set_user(&other, 1000, "alice");
    other.slot = 2;
    CHECK(!shell_question_taken(&sh, "demo", SHELL_QUESTIONS(asking)));
    CHECK(shell_question_holder(SHELL_QUESTIONS(asking)) == NULL);
    // The console's question in the foreground: another shell is told who has it, this one that
    // the question is its own and shown.
    type("ask\r");
    CHECK(shell_question_holder(SHELL_QUESTIONS(asking)) == &sh);
    CHECK(shell_question_taken(&other, "demo", SHELL_QUESTIONS(asking)));
    type_in(&other, &ofake, "");                // the message goes out on its next pass
    CHECK(strstr(ofake.out, "demo: busy: console has a question open: try again when it is "
                            "answered\r\n") != NULL);          // (this channel ends lines in CR LF)
    clear_out();
    CHECK(shell_question_taken(&sh, "demo", SHELL_QUESTIONS(asking)));
    CHECK_HAS("demo: busy: a question of this shell's is open: answer it first\n");
    type("no\r");                               // answered: nothing is held
    CHECK(!shell_question_taken(&other, "demo", SHELL_QUESTIONS(asking)));
    // A stopped background job's question: found, and its own shell is sent to `fg`.
    type("ask &\r");
    idle(2);
    CHECK(sh.ask.fn == NULL && shell_question_pending(&sh, fake_answer));
    clear_out();
    CHECK(shell_question_taken(&sh, "demo", SHELL_QUESTIONS(asking)));
    CHECK_HAS("demo: busy: a question of this shell's is open in a stopped job: 'fg' answers "
              "it\n");
    ofake.out_len = 0;
    ofake.out[0] = '\0';
    CHECK(shell_question_taken(&other, "demo", SHELL_QUESTIONS(asking)));
    type_in(&other, &ofake, "");
    CHECK(strstr(ofake.out, "demo: busy: console has a question open") != NULL);
    shell_question_drop(&sh, fake_answer);      // dropped without an answer: holds nothing
    CHECK(!shell_question_taken(&other, "demo", SHELL_QUESTIONS(asking)));
    idle(3);
    // The other way round: alice's question, named with its session.
    type_in(&other, &ofake, "ask\r");
    CHECK(shell_question_holder(SHELL_QUESTIONS(asking)) == &other);
    clear_out();
    CHECK(shell_question_taken(&sh, "demo", SHELL_QUESTIONS(asking)));
    CHECK_HAS("demo: busy: alice/2 has a question open: try again when it is answered (or taken "
              "over: in 5:00 it has been open for 5 minutes)\n");
    shell_end(&other);                          // ended: the question went with it
    CHECK(!shell_question_taken(&sh, "demo", SHELL_QUESTIONS(asking)));
    shell_forget(&other);
    shell_end(&sh);
}

// An ordinary user's question goes by its age, wherever it waits and whatever is typed meanwhile
// (permissions.md §9): 5 minutes after its flow began, anyone who asks takes its place, once; and
// a user never takes root's.
static void form_step(shell_t *s, char *answer, void *arg);
static const shell_answer_fn form[] = {form_step};
static int form_dropped;

static void form_step(shell_t *s, char *answer, void *arg) {
    if (answer)
        shell_ask(s, "Next: ", false, form_step, arg);      // the flow goes on
    else
        form_dropped++;
}

static bool form_start(shell_t *s) {
    if (shell_question_taken(s, "demo", SHELL_QUESTIONS(form)))
        return false;
    shell_ask(s, "First: ", false, form_step, NULL);
    return true;
}

TEST(a_users_question_goes_by_its_age) {
    enum { MINUTE = 60000000 };
    static shell_t alice, bob;
    static fake_t afake, bfake;
    start(&io_admin);                           // the console: root
    memset(&afake, 0, sizeof(afake));
    memset(&bfake, 0, sizeof(bfake));
    shell_init(&alice, &io_noterm, &afake);
    shell_set_user(&alice, 1000, "alice");
    alice.slot = 2;
    shell_init(&bob, &io_noterm, &bfake);
    shell_set_user(&bob, 1001, "bob");
    bob.slot = 3;
    fake_now_us = 1000ull * MINUTE;
    form_dropped = 0;
    // Alice answers a question every minute, and the next one comes: the flow is what ages.
    CHECK(form_start(&alice));
    for (int i = 0; i < 4; i++) {
        fake_now_us += MINUTE;
        type_in(&alice, &afake, "x\r");
        CHECK(alice.ask.fn == form_step);
    }
    CHECK(!form_start(&bob));
    CHECK(!form_start(&sh));                    // root waits as well
    CHECK_HAS("(or taken over: in 1:00 it has been open for 5 minutes)");
    fake_now_us += MINUTE;
    CHECK(form_start(&bob));                    // another user takes it
    CHECK(alice.ask.fn == NULL && bob.ask.fn == form_step);
    CHECK_EQ(form_dropped, 1);
    type_in(&alice, &afake, "");
    CHECK(strstr(afake.out, "bob/3 took over 'demo': it was open for 5 minutes; its question is "
                            "dropped") != NULL);
    // Bob's is new: its time starts now, for alice as for root.
    CHECK(!form_start(&alice));
    fake_now_us += 5ull * MINUTE;
    CHECK(form_start(&sh));                     // root takes it
    CHECK(bob.ask.fn == NULL && sh.ask.fn == form_step);
    // Root's own is no user's to take, however old.
    fake_now_us += 60ull * MINUTE;
    CHECK(!form_start(&bob));
    CHECK(!form_start(&alice));
    CHECK(sh.ask.fn == form_step);
    type("\x03");
    CHECK_EQ(form_dropped, 3);
    // In a stopped background job, her prompt used for other things: it ages all the same, and
    // `fg` in between doesn't make it new.
    static const shell_answer_fn asking[] = {fake_answer};
    for (int fg = 0; fg < 2; fg++) {
        type_in(&alice, &afake, "ask &\r");
        for (int i = 0; i < 3; i++)
            type_in(&alice, &afake, "");
        CHECK(alice.ask.fn == NULL && shell_question_pending(&alice, fake_answer));
        fake_now_us += 3ull * MINUTE;
        type_in(&alice, &afake, fg ? "fg\r" : "say on\r");
        for (int i = 0; i < 4; i++)
            type_in(&alice, &afake, "");
        CHECK_EQ(alice.ask.fn == fake_answer, fg);
        fake_now_us += 1ull * MINUTE;
        CHECK(shell_question_taken(&bob, "demo", SHELL_QUESTIONS(asking)));
        fake_now_us += 1ull * MINUTE;
        CHECK(!shell_question_taken(&bob, "demo", SHELL_QUESTIONS(asking)));
        CHECK(!shell_question_pending(&alice, fake_answer));
        CHECK(!strcmp(bob.question_cmd, "demo"));
        for (int i = 0; i < 4; i++)
            type_in(&alice, &afake, "");
    }
    shell_end(&alice);
    shell_forget(&alice);
    shell_end(&bob);
    shell_forget(&bob);
    shell_end(&sh);
}

// The table of shells holds SHELL_MAX_SHELLS: one more is not listed (and the log says so), the
// ones before it stay, and forgetting them leaves room again.
TEST(a_full_table_of_shells_leaves_the_last_one_out_of_the_list) {
    static shell_t extra[SHELL_MAX_SHELLS + 1];
    unsigned in_list = 0;
    for (unsigned i = 0; i < SHELL_MAX_SHELLS + 1; i++) {
        memset(&extra[i], 0, sizeof(extra[i]));
        shell_bind(&extra[i], &io_plain, &fake);
    }
    for (unsigned i = 0; shell_nth(i); i++)
        in_list++;
    CHECK_EQ(in_list, (unsigned)SHELL_MAX_SHELLS);
    CHECK(!in_shell_list(&extra[SHELL_MAX_SHELLS]));
    for (unsigned i = 0; i < SHELL_MAX_SHELLS + 1; i++)
        shell_forget(&extra[i]);
    shell_bind(&extra[0], &io_plain, &fake);
    CHECK(in_shell_list(&extra[0]));
    shell_forget(&extra[0]);
}

// Ctrl-Z counts against the caps: with 3 background jobs the job runs on and Ctrl-Z says why.
TEST(ctrl_z_at_the_cap_leaves_the_job_running) {
    start(&io_plain);
    for (int i = 0; i < 3; i++)
        type("gen 100000 &\r");
    job_steps = 30;
    type("job\r");
    clear_out();
    int ran = n_executed;
    type("abc\x1a" "def");                   // refused: neither side is kept, nor joined
    CHECK_HAS("Ctrl-Z: this shell has 3 background jobs already");
    CHECK(shell_job_running(&sh));
    CHECK_EQ(sh.ahead.len, 0u);
    type("\x03");
    idle(2);
    CHECK_EQ(n_executed, ran);
    shell_end(&sh);
}

// The Reviewer's #724 probes, as tests.
// A job that asked as it ended: `fg` closes its line (a `>` file, filters) before posing the
// question, which then goes to the terminal, as everything after it does.
TEST(fg_of_a_job_that_asked_as_it_ended_closes_its_line) {
    start(&io_plain);
    type("askend > /out.txt &\r");
    idle(3);
    clear_out();
    type("fg\r");
    idle(2);
    CHECK_HAS("Fix? ");
    CHECK(!tee_open_now);
    CHECK(strstr(tee_card, "Fix?") == NULL);
    type("no\r");
    type("help\r");
    CHECK_HAS("askend: no\n");
    CHECK_HAS("<help>");
    CHECK(strstr(tee_card, "help") == NULL);
    clear_out();
    type("askend | grep zzz &\r");
    idle(3);
    type("fg\r");
    idle(2);
    CHECK_HAS("Fix? ");
    type("\x03");
    CHECK_HAS("askend: (cancelled)");
    CHECK(!piped_now());
    shell_end(&sh);
}

// The big-job slot follows its job through Ctrl-Z, bg, fg and kill: always freed at the end.
TEST(the_big_job_slot_follows_its_job_through_stop_and_resume) {
    start(&io_plain);
    type("bigj 5\r");
    type("\x1a");                           // stopped: the slot is the entry's job's
    CHECK(bigjob_running() != NULL);
    type("bg\r");
    idle(8);
    CHECK(bigjob_running() == NULL);
    type("bigj 5 &\r");
    type("fg\r");
    idle(8);
    CHECK(bigjob_running() == NULL);
    type("bigj 50\r");
    type("\x1a");
    type("kill %1\r");
    idle(4);
    CHECK(bigjob_running() == NULL);
    clear_out();
    type("bigj 3\r");                       // free again for anyone
    idle(4);
    CHECK_LACKS("busy");
    shell_end(&sh);
}

// The slot's owner is the line, not where it runs (#719): after Ctrl-Z (and `bg`) the next
// foreground line is another owner and is refused, naming the job; the slot is freed at the end.
TEST(a_stopped_big_job_keeps_the_slot_from_the_next_line) {
    start(&io_plain);
    type("bigj 20\r");
    type("\x1a");                           // [1] stopped, still holding the slot
    clear_out();
    type("bigj 3\r");
    CHECK_HAS("busy: bigj is running in job 1\n");
    CHECK(!shell_busy(&sh));
    type("bg\r");
    clear_out();
    type("bigj 3\r");                       // the same while it runs in the background
    CHECK_HAS("busy: bigj is running in job 1\n");
    idle(30);
    CHECK_HAS("[1] done: bigj 20");
    CHECK(bigjob_running() == NULL);
    clear_out();
    type("bigj 3\r");
    idle(4);
    CHECK_LACKS("busy");
    CHECK(bigjob_running() == NULL);
    shell_end(&sh);
}

// Through `fg` and back: the job keeps its line's owner wherever it runs (#719).
TEST(a_big_job_brought_forward_and_back_keeps_its_owner) {
    start(&io_plain);
    type("bigj 30 &\r");
    type("fg\r");                           // the entry is freed; bigj runs in the foreground
    idle(2);
    CHECK_EQ(bg_used(&sh), 0);
    type("\x1a");                           // an entry again
    type("bg\r");
    clear_out();
    type("bigj 3\r");
    CHECK_HAS("busy: bigj is running in job 1\n");
    clear_out();
    type("bigj 3 &\r");
    idle(2);
    type("jobs -o %2\r");
    idle(4);
    CHECK_HAS("busy: bigj is running in job 1\n");
    idle(40);
    CHECK(bigjob_running() == NULL);
    clear_out();
    type("bigj 3 &\r");
    idle(6);
    CHECK_LACKS("busy");
    CHECK(bigjob_running() == NULL);
    shell_end(&sh);
}

// A background job asking while the foreground holds the slot is told so, and the foreground
// job brought there by `fg` is still the holder.
TEST(a_background_big_job_refused_by_the_foreground_says_so) {
    start(&io_plain);
    type("bigjlate 6 2 &\r");               // [1] asks after 6 steps
    type("bigj 30 &\r");                    // [2] holds the slot
    type("fg %2\r");                        // ... and is the foreground now
    idle(40);
    CHECK_HAS("[1] failed: bigjlate 6 2");
    CHECK_HAS("busy: bigj is running in the foreground\n");
    CHECK(bigjob_running() == NULL);
    shell_end(&sh);
}

// `ps`: which job a line is, wherever it goes. None while it is in front.
TEST(a_line_knows_its_jobs_number) {
    start(&io_plain);
    job_steps = 200;
    type("job &\r");
    type("job\r");
    const void *line = shell_job_owner(&sh);
    CHECK(line && !shell_job_number(&sh, line) && !shell_job_number(&sh, NULL));
    type("\x1a");
    CHECK_HAS("[2] stopped: job");
    CHECK_EQ(shell_job_number(&sh, line), 2);
    type("bg %2\r");
    idle(2);
    CHECK_EQ(shell_job_number(&sh, line), 2);
    type("fg %2\r");
    for (int i = 0; i < 50 && sh.job.fn != fake_job; i++)
        idle(1);                        // what it held is shown first
    CHECK_EQ(shell_job_number(&sh, line), 0);
    CHECK(sh.job.fn == fake_job && shell_job_owner(&sh) == line);
    type("\x03");
    type("kill %1\r");
    idle(5);
    CHECK_EQ(shell_job_number(&sh, line), 0);
    shell_end(&sh);
}

// `cmd | more` stopped before its first output: `bg` would start the pager behind; refused.
TEST(bg_refuses_a_line_ending_in_more) {
    start(&io_plain);
    job_steps = 40;
    job_silent = 40;
    type("job | more\r");
    type("\x1a");
    CHECK_HAS("[1] stopped: job | more");
    clear_out();
    type("bg\r");
    CHECK_HAS("bg: [1] ends in | more: 'fg %1'");
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_STOPPED);
    type("kill %1\r");
    idle(3);
    CHECK_EQ(bg_used(&sh), 0);
    job_silent = 0;
    shell_end(&sh);
}

// Ctrl-C while `fg` shows what a job held: the job is cancelled too (it was being brought to the
// foreground); its end is shown as its notice.
TEST(ctrl_c_during_fg_replay_cancels_the_job) {
    start(&io_plain);
    gen_cancels = 0;
    type("gen 100000 &\r");
    idle(12);                                   // 4 KB held, paused
    type("fg\r");
    type("\x03");
    idle(10);
    CHECK_EQ(gen_cancels, 1);
    CHECK_HAS("[1] failed: gen 100000\n");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

// Ctrl-Z on a job with a question: stopped as asking, so `bg` refuses it up front.
TEST(ctrl_z_with_a_question_marks_it_asking) {
    start(&io_plain);
    job_steps = 40;
    type("askjob\r");
    type("\x1a");
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_STOPPED);
    clear_out();
    type("bg\r");
    CHECK_HAS("bg: [1] asks a question: 'fg %1' answers it");
    type("kill %1\r");
    idle(3);
    shell_end(&sh);
}

// Foreground-only commands: chat (its room), the job commands: refused with &, never stopped.
TEST(foreground_only_commands_refuse_and_and_ctrl_z) {
    start(&io_plain);
    type("chat &\r");
    CHECK_HAS("&: chat runs only in the foreground");
    type("fg &\r");
    CHECK_HAS("&: fg runs only in the foreground");
    type("jobs &\r");
    CHECK_HAS("&: jobs runs only in the foreground");
    CHECK_EQ(bg_used(&sh), 0);
    job_steps = 40;
    type("chat\r");
    clear_out();
    type("\x1a");
    CHECK_HAS("^Z: chat can't be stopped");
    CHECK(shell_job_running(&sh));
    CHECK_EQ(bg_used(&sh), 0);
    type("\x03");
    shell_end(&sh);
}

// A job whose last step asks (and returns false) isn't stepped again: it stops with only its
// question left; `kill` cancels the question, whose callback frees the state (ASan watches).
TEST(a_question_asked_on_the_way_out_ends_cleanly) {
    start(&io_plain);
    type("askend &\r");
    idle(4);
    CHECK_EQ(askend_steps, 1);
    CHECK_HAS("[1] stopped: askend (asks a question; 'fg %1')\n");
    CHECK(bg_at(&sh, 0)->job.fn == NULL);
    clear_out();
    type("kill %1\r");
    idle(4);
    CHECK_EQ(askend_steps, 1);
    CHECK_HAS("[1] killed: askend\naskend: (cancelled)\n");
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

// Ctrl-C is the foreground's: at the prompt it clears the line and leaves background jobs alone.
TEST(ctrl_c_at_the_prompt_leaves_background_jobs) {
    start(&io_plain);
    gen_cancels = 0;
    type("gen 100000 &\r");
    type("abc\x03");
    idle(2);
    CHECK_EQ(gen_cancels, 0);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_RUNNING);
    shell_end(&sh);
}

// `> file &` writes the file, holding nothing; a line of several commands runs whole.
TEST(a_background_redirect_and_chain) {
    start(&io_plain);
    type("big > /out.txt &\r");
    idle(4);
    CHECK(tee_len > 30000);
    CHECK(strstr(tee_card, "line 399") != NULL);
    CHECK_HAS("[1] done: big > /out.txt\n");
    CHECK_LACKS("line 399");
    clear_out();
    type("src 3000 | rd &\r");
    idle(20);
    CHECK_HAS("[1] done: src 3000 | rd\nrd: 3000 bytes\n");
    CHECK_EQ(rd_len, 3000u);
    CHECK(pattern_ok(rd_got, rd_len));
    shell_end(&sh);
}

// With background jobs, logout says so; a second one in a row ends them and the session.
TEST(logout_with_background_jobs_asks_twice) {
    start(&io_plain);
    gen_cancels = 0;
    type("gen 100000 &\r");
    clear_out();
    type("logout\r");
    CHECK_HAS("logout: 1 background job ('jobs'): logout again to end it, or drop the connection");
    CHECK_EQ(fake.logouts, 0);
    type("help\r");                         // not in a row
    clear_out();
    type("logout\r");
    CHECK_HAS("logout: 1 background job");
    CHECK_EQ(fake.logouts, 0);
    type("\x04");                           // Ctrl-D on an empty line: the second in a row
    CHECK_EQ(fake.logouts, 1);
    CHECK_EQ(gen_cancels, 1);
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

// A background job's own output is held (newest pushing out oldest); a file's, a pipe's into
// another command and the foreground's are not.
TEST(output_is_held_only_for_a_background_jobs_own_output) {
    start(&io_plain);
    fake_held = -1;
    type("heldq\r");
    CHECK_EQ(fake_held, 0);
    type("heldq &\r");
    idle(3);
    CHECK_EQ(fake_held, 1);
    fake_held = -1;
    type("heldq > /held-q &\r");
    idle(3);
    CHECK_EQ(fake_held, 0);
    fake_held = -1;
    type("heldq | rd &\r");
    idle(3);
    CHECK_EQ(fake_held, 0);
    shell_end(&sh);
}

// attach ends the shell that runs it, its jobs too: it asks first, as logout does, and only a
// second attach in a row goes on (a logout's question isn't attach's).
TEST(attach_with_background_jobs_asks_twice) {
    start(&io_plain);
    fake_attaches = 0;
    type("attach\r");                       // no jobs: goes on at once
    CHECK_EQ(fake_attaches, 1);
    type("gen 100000 &\r");
    clear_out();
    type("attach\r");
    CHECK_HAS("attach: 1 background job ('jobs'): attach again to end it, or drop the connection");
    CHECK_EQ(fake_attaches, 1);
    type("logout\r");                       // logout's own question, not a second attach
    CHECK_HAS("logout: 1 background job");
    clear_out();
    type("attach\r");
    CHECK_HAS("attach: 1 background job");
    CHECK_EQ(fake_attaches, 1);
    type("attach\r");                       // the second in a row
    CHECK_EQ(fake_attaches, 2);
    CHECK_EQ(fake.logouts, 0);
    // Refused, then the connection drops and the shell is attached from another: the first
    // attach or logout there asks again, though no line ran in between.
    type("attach\r");
    CHECK_HAS("attach: 1 background job");
    shell_rebind(&sh, &io_plain, &fake);
    clear_out();
    type("attach\r");
    CHECK_HAS("attach: 1 background job");
    CHECK_EQ(fake_attaches, 2);
    shell_rebind(&sh, &io_plain, &fake);
    clear_out();
    type("logout\r");
    CHECK_HAS("logout: 1 background job");
    CHECK_EQ(fake.logouts, 0);
    shell_end(&sh);
}

// The caps (§3.2): 3 background jobs in a shell (4 with the foreground), 6 on the board, and a
// finished job counts until its notice has been shown.
#define RING_STEP_TEST 1024                 // shell_core.c's RING_STEP
static shell_t sh2, sh3;
static fake_t fake2, fake3;

static void type_in(shell_t *s, fake_t *f, const char *text) {
    f->in = text;
    f->in_len = strlen(text);
    f->in_pos = 0;
    shell_poll(s);
}

TEST(the_caps_count_running_and_unshown_jobs) {
    start(&io_plain);
    memset(&fake2, 0, sizeof(fake2));
    memset(&fake3, 0, sizeof(fake3));
    shell_init(&sh2, &io_plain, &fake2);
    shell_init(&sh3, &io_plain, &fake3);
    type("gen 100000 &\r");
    type("gen 100000 &\r");
    type("gen 100000 &\r");
    CHECK_EQ(bg_used(&sh), 3);
    clear_out();
    type("gen 1 &\r");
    CHECK_HAS("&: this shell has 3 background jobs already");
    CHECK(sh.job.failed);
    type_in(&sh2, &fake2, "gen 100000 &\r");
    // `fails` ends at once; in the same pass the foreground asks, so its notice waits.
    type_in(&sh2, &fake2, "fails &\rask\r");
    for (int i = 0; i < 4; i++)
        type_in(&sh2, &fake2, "");
    CHECK_EQ(bg_used(&sh2), 2);                 // gen running, fails done but unshown
    CHECK(sh2.ask.fn != NULL);
    type_in(&sh3, &fake3, "gen 100000 &\r");
    CHECK_EQ(bg_used(&sh3), 1);                 // the sixth
    fake3.out_len = 0;
    type_in(&sh3, &fake3, "gen 1 &\r");
    CHECK(strstr(fake3.out, "&: too many background jobs (6 on the board)") != NULL);
    type_in(&sh2, &fake2, "y\r");               // answered: the notice shows, the entry is free
    for (int i = 0; i < 4; i++)
        type_in(&sh2, &fake2, "");
    CHECK(strstr(fake2.out, "[2] failed: fails\nfails: no\n") != NULL);
    CHECK_EQ(bg_used(&sh2), 1);
    fake3.out_len = 0;
    type_in(&sh3, &fake3, "gen 1 &\r");
    CHECK(strstr(fake3.out, "[2] gen 1") != NULL);
    shell_end(&sh2);
    shell_end(&sh3);
    shell_forget(&sh2);
    shell_forget(&sh3);
    shell_end(&sh);
}

// Held output (§3.2, §3.3): a ring grows to 4 KB; a job that paces itself pauses at a full
// ring instead of losing output, `jobs` says so, and `jobs -o` shows it all, after which it goes on.
TEST(a_full_ring_pauses_its_job_until_shown) {
    start(&io_plain);
    gen_ends = 0;
    type("gen 6000 &\r");
    idle(20);
    CHECK_EQ(bg_at(&sh, 0)->held.len, (size_t)SHELL_JOB_RING);
    CHECK_EQ(bg_at(&sh, 0)->held.dropped, 0u);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_RUNNING);
    clear_out();
    type("jobs\r");
    CHECK_HAS("[1] running");
    CHECK(bg_at(&sh, 0)->paused);
    CHECK(!shell_busy(&sh));
    CHECK_HAS("gen 6000  (paused: 'jobs -o' shows its output)");
    CHECK_HAS("4096 bytes of output held");
    clear_out();
    type("jobs -o %1\r");
    idle(30);
    CHECK_EQ(gen_ends, 1);
    CHECK_HAS("abcdefghijklmnopqrstuvwxyzabc");
    CHECK_HAS("[1] done: gen 6000\n");
    // Everything, in order: what -o showed, then the rest with the notice.
    size_t letters = 0;
    for (size_t i = 0; i < fake.out_len; i++)
        letters += fake.out[i] >= 'a' && fake.out[i] <= 'z';
    CHECK(letters >= 6000);
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

// A paced job wanting more room than is left (a 1000-byte chunk, 96 bytes free) is paused as at a
// full ring (#719): `jobs` says so and it isn't busy; shown, it goes on. A job that waits with
// plenty of room (a fetch on the network) isn't paused.
TEST(a_job_waiting_for_more_room_than_is_left_is_paused) {
    start(&io_plain);
    type("chunky 6000 1000 &\r");
    idle(20);
    CHECK_EQ(bg_at(&sh, 0)->held.len, (size_t)4000);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_RUNNING);
    CHECK(bg_at(&sh, 0)->paused);
    CHECK(!shell_busy(&sh));
    clear_out();
    type("jobs\r");
    CHECK_HAS("chunky 6000 1000  (paused: 'jobs -o' shows its output)");
    clear_out();
    type("jobs -o %1\r");
    idle(30);
    CHECK_HAS("[1] done: chunky 6000 1000\n");
    CHECK_EQ(bg_used(&sh), 0);
    job_steps = 40;
    job_silent = 40;
    type("job &\r");                           // silent, with the whole ring's room
    idle(4);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_RUNNING);
    CHECK(!bg_at(&sh, 0)->paused);
    CHECK(shell_busy(&sh));
    type("kill %1\r");
    idle(4);
    shell_end(&sh);
}

// A job that prints whatever the room isn't paused by a full ring: it runs on, keeping its newest
// output, and is busy (a detached shell with it doesn't count as idle); `jobs` doesn't say paused.
TEST(a_job_that_ignores_the_room_is_not_paused) {
    start(&io_plain);
    job_steps = 3000;
    job_partial = false;
    type("job &\r");
    idle(700);
    CHECK_EQ(bg_at(&sh, 0)->held.len, (size_t)SHELL_JOB_RING);
    CHECK(bg_at(&sh, 0)->held.dropped > 0);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_RUNNING);
    CHECK(!bg_at(&sh, 0)->paused);
    CHECK(shell_busy(&sh));
    clear_out();
    type("jobs\r");
    CHECK_LACKS("paused");
    shell_end(&sh);
}

// The board-wide 16 KB (§3.2): five rings that each want 4 KB stop at 16 KB in all; nothing is
// dropped, and the jobs past the limit pause until output is shown.
TEST(held_output_stops_at_16_kb_on_the_board) {
    start(&io_plain);
    memset(&fake2, 0, sizeof(fake2));
    shell_init(&sh2, &io_plain, &fake2);
    for (int i = 0; i < 3; i++)
        type("gen 5000 &\r");
    type_in(&sh2, &fake2, "gen 5000 &\r");
    type_in(&sh2, &fake2, "gen 5000 &\r");
    for (int i = 0; i < 40; i++) {
        idle(1);
        type_in(&sh2, &fake2, "");
    }
    CHECK_EQ(held_now(&sh) + held_now(&sh2), (size_t)SHELL_HELD_MAX);
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        CHECK_EQ(bg_at(&sh, i)->held.dropped, 0u);
        CHECK_EQ(bg_at(&sh2, i)->held.dropped, 0u);
    }
    CHECK_EQ(bg_at(&sh2, 1)->state, SHELL_BG_RUNNING);
    CHECK(bg_at(&sh2, 1)->held.cap < SHELL_JOB_RING);  // the last could not grow to 4 KB
    clear_out();
    type("jobs -o 1\r");                        // shown: its ring is freed, others grow
    idle(20);
    for (int i = 0; i < 20; i++)
        type_in(&sh2, &fake2, "");
    // Job 1 of sh takes 1 KB back for the rest of its output; the paused one gets the other 3.
    CHECK_EQ(bg_at(&sh2, 1)->held.cap, (size_t)3 * 1024);
    CHECK(held_now(&sh) + held_now(&sh2) <= (size_t)SHELL_HELD_MAX);
    shell_end(&sh2);
    shell_forget(&sh2);
    shell_end(&sh);
    CHECK_EQ(held_now(&sh), 0u);
}

// Every shell can run one background job, whatever other shells hold (§3.2): with the board's
// 16 KB held by two shells, a third shell's first job still gets one 1 KB step and completes; its
// second pauses, and `jobs` and `jobs -o` say the board's held output is full. The board goes
// over by that one step, no more.
TEST(a_shell_can_always_run_one_background_job_with_output) {
    start(&io_plain);
    memset(&fake2, 0, sizeof(fake2));
    memset(&fake3, 0, sizeof(fake3));
    shell_init(&sh2, &io_plain, &fake2);
    shell_init(&sh3, &io_plain, &fake3);
    for (int i = 0; i < 3; i++)
        type("gen 5000 &\r");
    type_in(&sh2, &fake2, "gen 5000 &\r");
    for (int i = 0; i < 40; i++) {
        idle(1);
        type_in(&sh2, &fake2, "");
    }
    CHECK_EQ(held_now(&sh) + held_now(&sh2), (size_t)SHELL_HELD_MAX);
    // The third shell: a job that waits for room before each chunk, as rm -r does, completes
    // (its notice shows at the idle prompt).
    type_in(&sh3, &fake3, "chunky 600 200 &\r");
    for (int i = 0; i < 40; i++)
        type_in(&sh3, &fake3, "");
    CHECK(strstr(fake3.out, "[1] done: chunky 600 200") != NULL);
    CHECK_EQ(bg_used(&sh3), 0);
    // Two at once: the first gets the shell's one step past the board's 16 KB, the second none.
    type_in(&sh3, &fake3, "chunky 6000 200 &\r");
    type_in(&sh3, &fake3, "chunky 600 200 &\r");
    for (int i = 0; i < 40; i++)
        type_in(&sh3, &fake3, "");
    CHECK_EQ(bg_at(&sh3, 0)->state, SHELL_BG_RUNNING);
    CHECK_EQ(bg_at(&sh3, 0)->held.len, (size_t)1000);
    CHECK_EQ(bg_at(&sh3, 1)->state, SHELL_BG_RUNNING);
    CHECK(bg_at(&sh3, 1)->paused && bg_at(&sh3, 1)->held.cap == 0);
    CHECK_EQ(held_now(&sh) + held_now(&sh2) + held_now(&sh3),
             (size_t)SHELL_HELD_MAX + RING_STEP_TEST);
    fake3.out_len = 0;
    type_in(&sh3, &fake3, "jobs\r");
    CHECK(strstr(fake3.out, "chunky 6000 200  (paused: 'jobs -o' shows its output)") != NULL);
    CHECK(strstr(fake3.out, "chunky 600 200  (paused: the board's held output is full)") != NULL);
    fake3.out_len = 0;
    type_in(&sh3, &fake3, "jobs -o %2\r");
    CHECK(strstr(fake3.out, "[2] no output held (paused: the board's held output is full") !=
          NULL);
    shell_end(&sh2);
    shell_end(&sh3);
    shell_forget(&sh2);
    shell_forget(&sh3);
    shell_end(&sh);
    CHECK_EQ(held_now(&sh) + held_now(&sh2) + held_now(&sh3), 0u);
}

// The same for the board's 6 entries: a shell with none may start one more (the 7th), never two;
// a shell that has one is refused at 6 as before.
TEST(a_shell_can_always_start_one_background_job) {
    start(&io_plain);
    memset(&fake2, 0, sizeof(fake2));
    memset(&fake3, 0, sizeof(fake3));
    shell_init(&sh2, &io_plain, &fake2);
    shell_init(&sh3, &io_plain, &fake3);
    for (int i = 0; i < 3; i++) {
        type("gen 100000 &\r");
        type_in(&sh2, &fake2, "gen 100000 &\r");
    }
    CHECK_EQ(bg_used(&sh) + bg_used(&sh2), SOS_JOBS_BG_MAX);
    type_in(&sh3, &fake3, "gen 100000 &\r");
    CHECK_EQ(bg_used(&sh3), 1);                 // its first, the 7th on the board
    fake3.out_len = 0;
    type_in(&sh3, &fake3, "gen 1 &\r");
    CHECK(strstr(fake3.out, "&: too many background jobs (7 on the board)") != NULL);
    CHECK_EQ(bg_used(&sh3), 1);
    type("kill %1\r");
    idle(10);
    clear_out();
    type("gen 1 &\r");                         // sh has two: the board's count applies
    CHECK_HAS("&: too many background jobs (6 on the board)");
    shell_end(&sh2);
    shell_end(&sh3);
    shell_forget(&sh2);
    shell_forget(&sh3);
    shell_end(&sh);
}

// The entries are allocated as jobs start (HEAP_SHELL). shell_core.c's calls come here first.
static bool no_entry;                           // the next ones get no memory
void *__real_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n);
void *__wrap_heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    if (no_entry && tag == HEAP_SHELL)
        return NULL;
    return __real_heap_zalloc_in(tag, cls, n);
}

// A shell without background jobs holds no memory for them, and a job's goes with its notice.
TEST(a_background_job_holds_memory_only_while_it_is_there) {
    start(&io_plain);
    size_t before = heap_tag_used(HEAP_SHELL);
    type("gen 100 &\r");
    idle(20);
    CHECK_HAS("[1] done: gen 100\n");
    CHECK_EQ(heap_tag_used(HEAP_SHELL), before);
    type("gen 100000 &\r");
    CHECK(heap_tag_used(HEAP_SHELL) - before >= sizeof(shell_bg_t));
    type("gen 100000 &\r");
    CHECK(heap_tag_used(HEAP_SHELL) - before >= 2 * sizeof(shell_bg_t));
    shell_end(&sh);                             // the session's end releases them too
    CHECK_EQ(heap_tag_used(HEAP_SHELL), before);
}

// No memory for a job's entry: `&` starts nothing and says so in one line; Ctrl-Z leaves the job
// in the foreground, running.
TEST(no_memory_for_a_background_job) {
    start(&io_plain);
    no_entry = true;
    type("gen 100 &\r");
    CHECK_HAS("&: out of memory for a background job\n");
    CHECK_LACKS("[1]");
    CHECK_EQ(bg_used(&sh), 0);
    CHECK(!shell_busy(&sh));                    // nothing started
    clear_out();
    job_steps = 6;
    job_partial = false;
    type("job\r");
    type("\x1a");
    CHECK_HAS("Ctrl-Z: out of memory for a background job\n");
    CHECK_EQ(bg_used(&sh), 0);
    no_entry = false;
    idle(10);
    CHECK_HAS("step 6\n");                      // it ran on to its end
    CHECK(!shell_job_running(&sh));
    clear_out();
    type("gen 100 &\r");                        // and with memory again, one starts
    CHECK_HAS("[1] gen 100\n");
    shell_end(&sh);
}

// The background jobs end while one's output is being shown (the client's input ended, sshd.c):
// the showing ends too, and touches nothing of the entry, which is gone.
TEST(background_jobs_end_while_one_is_shown) {
    start(&io_space);
    fake_space = 100;
    type("gen 3000 &\r");
    type("raw\r");
    idle(12);
    type("\x11");
    idle(1);
    CHECK(sh.job.fn != NULL && bg_at(&sh, 0)->showing);
    shell_end_background(&sh, "the input ended");
    CHECK_EQ(bg_used(&sh), 0);
    CHECK_EQ(held_now(&sh), 0u);
    fake_space = 2048;
    idle(2);
    CHECK(sh.job.fn == NULL);
    clear_out();
    type("help\r");
    CHECK_HAS("<help>");
    fake_space = -1;
    shell_end(&sh);
}

// #755: a done notice starts by itself at the prompt; Ctrl-C then cuts it, but what the job
// held is kept for `jobs -o` (said so), and the notice doesn't start again by itself.
TEST(ctrl_c_on_a_done_notice_keeps_the_rest) {
    start(&io_space);
    fake_space = 100;                           // a slow client: the notice takes several passes
    type("gen 3000 &\r");
    type("raw\r");                              // busy in the foreground while it runs and ends
    idle(12);
    type("\x11");                               // back at the prompt: the notice starts
    idle(1);
    CHECK(bg_at(&sh, 0)->state == SHELL_BG_DONE && bg_at(&sh, 0)->held.len > 0);
    size_t held = bg_at(&sh, 0)->held.len;
    clear_out();
    type("\x03");                               // Ctrl-C
    idle(5);
    CHECK_EQ(bg_at(&sh, 0)->state, SHELL_BG_DONE);
    CHECK(bg_at(&sh, 0)->held.len > 0 && bg_at(&sh, 0)->held.len <= held && !bg_at(&sh, 0)->showing);
    CHECK_HAS("[1] the rest is kept: 'jobs -o %1' shows it\n");
    CHECK(sh.job.fn == NULL);                      // not started again
    clear_out();
    type("jobs\r");
    CHECK_HAS("[1] done");
    fake_space = 2048;
    clear_out();
    type("jobs -o %1\r");
    idle(20);
    CHECK_HAS("[1] done: gen 3000\n");
    CHECK_EQ(bg_used(&sh), 0);                  // shown: freed
    shell_end(&sh);
}

// Held output fits the room as it goes out, "\n" as "\r\n": what doesn't fit a console whose reader
// has stopped is lost.
TEST(held_output_fits_the_room_with_its_line_ends) {
    start(&io_space);
    fake_space = 2048;
    type("gen 3000 &\r");
    type("raw\r");
    idle(12);
    holdbuf_t *h = &sh.jobs.tab[0]->held;
    CHECK(h->len > 1000);
    for (size_t i = 0; i < h->cap; i += 2)      // as if it had printed many short lines
        h->buf[i] = '\n';
    type("\x11");
    fake_space = 100;
    idle(1);                                    // the notice's own line, and a first piece
    unsigned steps = 0, lines = 0;
    while (bg_at(&sh, 0)->held.len && steps < 200) {
        clear_out();
        idle(1);
        size_t cost = fake.out_len;
        for (size_t i = 0; i < fake.out_len; i++)
            if (fake.out[i] == '\n') {
                cost++;
                lines++;
            }
        CHECK(cost <= 100);
        if (bg_at(&sh, 0)->held.len)
            CHECK(cost >= 98);                  // and uses it
        steps++;
    }
    CHECK(steps > 10 && steps < 200);
    CHECK(lines > 10);
    fake_space = -1;
    shell_end(&sh);
}

// `kill %n` cancels the job (its step hears cancel, with "killed" as the reason) and shows its
// notice and held output at once; a bad or finished job is said so.
TEST(kill_stops_a_background_job) {
    start(&io_plain);
    gen_cancels = 0;
    type("gen 100000 &\r");
    idle(3);
    clear_out();
    type("kill %1\r");
    idle(20);
    CHECK_EQ(gen_cancels, 1);
    CHECK_HAS("[1] killed: gen 100000\n");
    CHECK_HAS("gen: stopped: killed\n");
    CHECK_EQ(bg_used(&sh), 0);
    clear_out();
    type("kill %2\r");
    CHECK_HAS("kill: no job %2 in this shell ('jobs')");
    // In a script's line, however the word came about, and in the background: this shell's jobs aren't its own.
    type("gen 100000 &\r");
    clear_out();
    type("kill %1 &\r");
    CHECK_HAS("&: kill %<n> runs only in the foreground");
    type("kill 104 &\r");
    idle(20);
    CHECK_HAS("<kill 104>");
    static shell_sub_t sub;
    CHECK_EQ(shell_sub_start(&sh, &sub, "kill %1"), SHELL_SUB_FAILED);      // without the look before it
    CHECK_HAS("kill: a shell's jobs are its own: not in a script");
    CHECK(gen_cancels == 1 && bg_used(&sh) == 1);
    type("kill %1\r");
    idle(20);
    CHECK(gen_cancels == 2 && !bg_used(&sh));
    clear_out();
    type("kill\r");
    CHECK_HAS("usage: kill %<n>");
    clear_out();
    type("jobs\r");
    CHECK_HAS("no background jobs");
    shell_end(&sh);
}

// A background script's line with stages starts while the foreground waits at a question: the
// line is the script's, and so are its stages (filters, a file), whatever the foreground does.
TEST(script_line_keeps_its_stages_while_the_foreground_asks) {
    start(&io_plain);
    ff_reset();
    ff_put("/s", "job\n-gen 60 | grep nothing-matches\nsay counted | wc\n");
    job_steps = 6;                              // line 1 runs for a few passes
    job_silent = 100;
    type("sh /s &\r");
    idle(2);
    type("ask\r");                              // the foreground now waits at a question
    CHECK(sh.ask.fn != NULL);
    idle(30);                                   // the script's lines 2 and 3 start meanwhile
    CHECK(sh.ask.fn != NULL);
    type("y\r");                                // answered; the done notice follows
    idle(10);
    CHECK(strstr(fake.out, "abcdefgh") == NULL);       // grep kept nothing
    CHECK(strstr(fake.out, "1 2 14") != NULL);            // wc counted
    shell_end(&sh);
    job_silent = 0;
}

TEST(script_line_writes_its_file_while_the_foreground_asks) {
    start(&io_plain);
    ff_reset();
    ff_put("/s", "job\ngen 600 > /copy\nsay next-line-ran\n");
    job_steps = 6;
    job_silent = 100;
    type("sh /s &\r");
    idle(2);
    type("ask\r");
    idle(30);
    type("y\r");
    idle(10);
    CHECK_EQ(tee_len, 600);                     // all of it in the file
    CHECK(strstr(fake.out, "abcdefgh") == NULL);       // none of it held for the terminal
    CHECK(strstr(fake.out, "next-line-ran") != NULL);
    shell_end(&sh);
    // A command that writes all at once: the file is whole and nothing says it was cut.
    start(&io_plain);
    ff_reset();
    ff_put("/s", "job\nsay one-go > /copy\nsay after\n");
    type("sh /s &\r");
    idle(2);
    type("ask\r");
    idle(30);
    type("y\r");
    idle(10);
    CHECK_EQ(tee_len, 13);                      // "<say one-go>\n"
    CHECK(strstr(fake.out, "incomplete") == NULL && strstr(fake.out, "stopped") == NULL);
    CHECK(strstr(fake.out, "after") != NULL);
    shell_end(&sh);
    job_silent = 0;
}

// The session's end cancels every background job and frees its ring; the console's own lock
// (shell_end_foreground_because) leaves them running.
TEST(the_session_end_cancels_background_jobs_the_lock_does_not) {
    start(&io_plain);
    gen_cancels = 0;
    type("gen 100000 &\r");
    type("gen 100000 &\r");
    idle(4);
    shell_end_foreground_because(&sh, "the console locked");
    CHECK_EQ(gen_cancels, 0);
    CHECK_EQ(bg_used(&sh), 2);
    shell_end(&sh);
    CHECK_EQ(gen_cancels, 2);
    CHECK_EQ(bg_used(&sh), 0);
    CHECK_EQ(held_now(&sh), 0u);
    CHECK(!shell_busy(&sh));
}

// Inside a background step: the owner for bigjob is the job's own line, the job has no
// terminal, and a message from outside (a log line) still reaches the screen, not the ring.
TEST(a_background_step_has_its_own_owner_and_no_terminal) {
    start(&io_plain);
    type("gen 10\r");                           // the foreground's line
    const void *fg_owner = gen_owner;
    CHECK(fg_owner != NULL);
    idle(3);
    type("gen 10 &\r");
    CHECK(gen_owner != NULL && gen_owner != fg_owner);
    const void *bg_owner = gen_owner;
    idle(1);
    CHECK(gen_owner == bg_owner);               // the same at each of its steps
    idle(6);
    clear_out();
    type("msgjob &\r");                        // steps, prints and ends in this pass
    idle(4);
    CHECK_HAS("MSG from outside\n");
    CHECK_HAS("[1] done: msgjob\nown\n");
    CHECK(strstr(fake.out, "MSG from outside") < strstr(fake.out, "[1] done: msgjob"));
    CHECK(strstr(strstr(fake.out, "MSG from outside"), "own") > strstr(fake.out, "[1] done"));
    shell_end(&sh);
}

// A line with stages runs whole in the background: its filters, and head ending the producer.
TEST(a_background_line_keeps_its_stages) {
    start(&io_plain);
    type("big | grep fox &\r");
    idle(12);
    CHECK_HAS("[1] done: big | grep fox\n");
    CHECK_HAS("line   0: the quick brown fox");
    CHECK_LACKS("lazy dog");
    clear_out();
    job_steps = 50;
    job_partial = false;
    type("job | head 1 &\r");
    idle(10);
    CHECK_HAS("[1] done: job | head 1\nstep 1\n");
    CHECK_LACKS("step 2");
    CHECK_EQ(job_cancels, 1);                  // head ended it, quietly
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
}

// A question open when the session ends hears NULL, so a command whose state lives only in the
// question's argument frees it (#731; LSan sees the leak otherwise).
TEST(a_question_open_at_session_end_is_cancelled) {
    start(&io_plain);
    type("askend\r");
    idle(2);
    CHECK_HAS("Fix? ");
    CHECK(sh.ask.fn != NULL);
    shell_end(&sh);
    CHECK_HAS("askend: (cancelled)\n");
    CHECK(sh.ask.fn == NULL);
}

// The console's lock ends its foreground (shell_end_foreground_because()): the same.
TEST(a_question_open_when_the_console_locks_is_cancelled) {
    start(&io_plain);
    type("askend\r");
    idle(2);
    CHECK_HAS("Fix? ");
    shell_end_foreground_because(&sh, "the console locked");
    CHECK_HAS("askend: (cancelled)\n");
    CHECK(sh.ask.fn == NULL);
    shell_end(&sh);
}

// A callback that asks again on NULL (the Lua prompt) is answered a few times, then dropped: no
// question is left on the ended session.
TEST(a_question_asking_again_at_session_end_is_dropped) {
    start(&io_plain);
    type("askagain\r");
    CHECK(sh.ask.fn != NULL);
    shell_end(&sh);
    CHECK_EQ(askagain_calls, 4);
    CHECK(sh.ask.fn == NULL);
}

// --- shell scripts: `sh <file>` (#685, src/shell/script.c) -----------------------------------

// Run `sh x.sh` for `text` and the passes it takes.
static void script_run(const shell_io_t *io, const char *text) {
    start(io);
    ff_reset();
    ff_put("/x.sh", text);
    job_steps = 3;
    job_partial = false;
    job_ask_step = 0;
    type("sh x.sh\r");
    idle(60);
}

// The lines run in order, as typed; blank lines, comments, a first `#!`, spaces around, tabs
// and CRLF are fine; the prompt comes back once, after the last.
TEST(a_script_runs_its_lines_in_order) {
    script_run(&io_plain, "#!/sys/bin/sh\n# a comment\n\nsay one\n  say\ttwo  \r\n"
                          "   # indented comment\nsay 'three  3' | grep three\njob\nsay four");
    CHECK_OUT("sh x.sh\n<say one>\n<say two>\n<say three  3>\nstep 1\nstep 2\nstep 3\n"
              "<say four>\nsos> ");
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    shell_end(&sh);
}

// The first line that fails stops the script, naming it; `sh` itself fails (its notice says so).
TEST(a_script_stops_at_the_first_failed_line) {
    script_run(&io_plain, "say a\nfails\nsay b\n");
    CHECK_HAS("<say a>\nfails: no\nsh: x.sh:2: fails failed; stopped\nsos> ");
    CHECK_LACKS("<say b>");
    clear_out();
    type("sh x.sh &\r");
    idle(20);
    CHECK_HAS("[1] failed: sh x.sh\n");
    clear_out();
    ff_put("/x.sh", "say a\nnosuch thing\nsay b\n");    // passes the check here: the fake's
    type("sh x.sh\r");                                  // tables don't list it, but run_words
    idle(20);                                           // fails it as unknown at run time
    CHECK_HAS("nosuch: unknown command");
    CHECK_LACKS("<say b>");
    shell_end(&sh);
}

// #879: a chain refused before it starts (a command that asks, or one unknown at run time) is a
// failed line, as the same command alone is: the script stops there, and `&` ends "failed". (A
// script's `nosuch | rd` doesn't get that far: the script's check refuses it before it runs.)
TEST(a_chain_refused_before_it_starts_is_a_failed_line) {
    script_run(&io_plain, "say a\nask | rd\nsay b\n");
    CHECK_HAS("ask: not in a pipeline");
    CHECK_HAS("sh: x.sh:2: ask failed; stopped");
    CHECK_LACKS("<say b>");
    shell_end(&sh);
    static const char *const lines[] = {"ask | rd &\r", "nosuch | rd &\r"};
    static const char *const notices[] = {"[1] failed: ask | rd\n", "[1] failed: nosuch | rd\n"};
    for (size_t i = 0; i < 2; i++) {
        start(&io_plain);
        job_steps = 3;
        job_partial = false;
        job_ask_step = 0;
        type_n(lines[i], strlen(lines[i]));
        idle(5);
        CHECK_HAS(notices[i]);
        CHECK_LACKS("done");
        CHECK_EQ(bg_used(&sh), 0);
        shell_end(&sh);
    }
}

// The commands that ran, joined with '|', cut at the room.
static void what_ran(char *to, size_t size) {
    size_t n = 0;
    for (int i = 0; i < n_executed; i++) {
        if (i && n + 1 < size)
            to[n++] = '|';
        for (const char *p = executed[i]; *p && n + 1 < size; p++)
            to[n++] = *p;
    }
    to[n] = '\0';
}

// `line` typed: what ran, joined with '|', and the status it leaves.
static bool list_ran(const char *line, const char *ran, int status) {
    start(&io_plain);
    job_steps = 2;
    job_partial = false;
    job_ask_step = 0;
    n_executed = 0;
    feed(line);
    type("\r");
    idle(30);
    char got[400];
    what_ran(got, sizeof(got));
    const bool ok = !strcmp(got, ran) && sh.job.status == status && !sh.list && !sh.job.fn;
    if (!ok)
        fprintf(stderr, "  %s: ran %s, status %u\n", line, got, sh.job.status);
    shell_end(&sh);
    return ok && !heap_tag_used(HEAP_SHELL);
}

// A part whose end the person asked for by another key than Ctrl-C, or some keys after it: the rest doesn't run.
TEST(the_rest_is_dropped_on_demand) {
    for (int drop = 0; drop < 2; drop++) {
        start(&io_plain);
        type("raw; say b\r");
        type("\x1cz");
        if (drop)
            shell_drop_rest(&sh);
        n_executed = 0;
        type("\x11");
        shell_poll(&sh);
        CHECK_EQ(n_executed, !drop);
        shell_drop_rest(&sh);                   // no line is under way
    }
}

// ;, && and || at the prompt, as sh has them (docs/design/shell-operators.md).
TEST(a_list_runs_the_parts_sh_would) {
    static const struct { const char *line, *ran; int status; } t[] = {
        {"say a && say b", "say a|say b", 0},
        {"fails && say b", "fails", 1},
        {"fails || say b", "fails|say b", 0},
        {"say a || say b", "say a", 0},
        {"say a; say b;", "say a|say b", 0},
        {"fails; say b", "fails|say b", 0},
        {"say a;", "say a", 0},
        {"say a ||say b&&say c", "say a|say c", 0},
        {"fails && say b || say c", "fails|say c", 0},
        {"fails && say b && say c; say d", "fails|say d", 0},
        {"say a && fails || fails", "say a|fails|fails", 1},
        {"job && say b", "job|say b", 0},
        {"job;job;say c", "job|job|say c", 0},
        {"say 'a && b' && say \"c;\" \\; d", "say a && b|say c; ; d", 0},
        {"fails | wc && say b", "fails|say b", 0},              // a pipe's status is its last command's
        {"head -n 1 /gone && say b", "cat-files head /gone", 1},   // the filter's own file
        {"wc /a.txt /gone && say b", "cat-files wc /a.txt /gone", 1},
        {"wc /gone > /f && say b", "cat-files wc /gone", 1},
        {"wc /gone || say b", "cat-files wc /gone|say b", 0},
        {"wc /gone | wc && say b", "cat-files wc /gone|say b", 0},
        {"wc /a.txt && say b", "cat-files wc /a.txt|say b", 0},
        {"grep o /a.txt && say b", "cat-files grep /a.txt|say b", 0},       // a line, or none: failed
        {"grep zz /a.txt && say b", "cat-files grep /a.txt", 1},
        {"grep zz /a.txt || say b", "cat-files grep /a.txt|say b", 0},
        {"grep -v o /a.txt > /f && say b", "cat-files grep /a.txt|say b", 0},
        {"grep zz /a.txt > /f && say b", "cat-files grep /a.txt", 1},
        {"grep -q two /a.txt && say b", "cat-files grep /a.txt|say b", 0},
        {"grep -q zz /a.txt && say b", "cat-files grep /a.txt", 1},
        {"grep o /a.txt /gone && say b", "cat-files grep /a.txt /gone", 1},
        {"grep -q o /gone /a.txt && say b", "cat-files grep /gone /a.txt|say b", 0},
        {"grep -q zz /gone /a.txt && say b", "cat-files grep /gone /a.txt", 1},
        {"grep -x o /a.txt || say b", "", 2},
        {"say a | grep zz && say b", "say a", 1},
        {"say a | grep a && say b", "say a|say b", 0},
        {"say a | grep zz | wc && say b", "say a|say b", 0},    // wc's is the line's
        {"say a | grep zz | tee /f && say b", "say a|say b", 0},
        {"job | grep zz && say b", "job", 1},
        {"job | grep -q step && say b", "job|say b", 0},
        {"say a | grep zz | rd && say b", "rd|say a|say b", 0},
        {"fails > /f && say b", "fails", 1},                    // a > is none
        {"say a # b; say c", "say a", 0},
        {"say a;# b", "say a", 0},
        {"say a#b", "say a#b", 0},
        {"say a\\  # b", "say a ", 0},                         // an escaped space stays
        {"say a\\ && say b", "say a |say b", 0},
        {"say a\\\\  && say b", "say a\\|say b", 0},
        {"# say a", "", 0},
        // Wrong for SOS: what follows doesn't run, whatever the operator (decision 7).
        {"nosuch || say b", "", 127},
        {"nosuch; say b", "", 127},
        {"wrong || say b", "wrong", 2},
        {"wrong; say b", "wrong", 2},
        {"say a; nosuch x; say b", "say a", 127},
        // Nothing of a line that is wrong as a whole runs.
        {"say a &&", "", 2}, {"say a ;; say b", "", 2}, {"say a; say 'b", "", 2}, {"say a; (say b)", "", 2},
        {"say a || { say b; }", "", 2}, {"say a; if say b", "", 2}, {"fg; say b", "", 2},
        {"say (a)", "", 2}, {"say a; &", "", 2},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        CHECK(list_ran(t[i].line, t[i].ran, t[i].status));
}

// The line typed after others in the same session: what ran of it.
static bool then_ran(const char *before, const char *line, const char *ran) {
    start(&io_plain);
    job_steps = 2;
    job_partial = false;
    job_ask_step = 0;
    if (*before)
        feed(before);
    idle(30);
    n_executed = 0;
    feed(line);
    type("\r");
    idle(30);
    char got[400];
    what_ran(got, sizeof(got));
    const bool ok = !strcmp(got, ran) && !sh.list && !sh.job.fn;
    if (!ok)
        fprintf(stderr, "  %s, %s: ran %s\n%s\n", before, line, got, fake.out);
    shell_end(&sh);
    return ok && !heap_tag_used(HEAP_SHELL);
}

// $?: how the last command went, by the numbers `ssh board <command>` gives.
TEST(the_last_status) {
    static const struct { const char *before, *line, *ran; } t[] = {
        {"", "say $?", "say 0"},
        {"say a\r", "say $?", "say 0"},
        {"fails\r", "say $?", "say 1"},
        {"wrong\r", "say $?", "say 2"},
        {"nosuch\r", "say $?", "say 127"},
        {"say 'b\r", "say $?", "say 2"},                        // a line that is wrong as typed
        {"fails\rsay $?\r", "say $?", "say 0"},                 // say's own
        {"fails\r\r  \r", "say $?", "say 1"},                   // an empty line is no command
        {"fails\r# note\r", "say $?", "say 1"},                // nor is a comment
        {"job\r", "say $?", "say 0"}, {"job | grep zz\r", "say $?", "say 1"},
        {"fails | wc\r", "say $?", "say 0"},                    // of a pipe, the last one
        {"fails && say a\r", "say $?", "say 1"},                // the last that ran
        {"fails || say a\r", "say $?", "say 0"},
        {"say a && fails || fails\r", "say $?", "say 1"},
        {"fails; say a\r", "say $?", "say 0"},
        {"nosuch || say a\r", "say $?", "say 127"},
        {"", "fails; say $? $?; say $?", "fails|say 1 1|say 0"},
        {"", "fails || say $?", "fails|say 1"},
        {"", "say a && say $? || say b", "say a|say 0"},
        {"", "job && fails; say $?", "job|fails|say 1"},
        {"fails\r", "say '$?' \"$?\" \\$? \"\\$?\" x$?y", "say $? 1 $? $? x1y"},
        {"fails\r", "$?", "1"},                                 // the number is the command's name, as in sh
        {"fails\r", "say $? &", "say 1"},                       // in the background: as it was then
        {"fails\r", "say $? && fails || say $? &", "say 1|fails|say 1"},
        {"job &\r", "say $?", "say 0"},
        {"fails\r", "time say $?", "say 1"},
        {"job\r\x03", "say $?", "say 1"},     // told to stop
        {"ask\r\x03", "say $?", "say 1"},
        {"", "say $?>/f; say $?2>/f && say b", "say 0|say 02|say b"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        CHECK(then_ran(t[i].before, t[i].line, t[i].ran));
    start(&io_plain);
    job_steps = 50;
    type("job\r");
    type("\x1a");
    CHECK_HAS("[1] stopped: job");
    n_executed = 0;
    type("say $?\r");
    char at[100];
    what_ran(at, sizeof(at));
    CHECK(!strcmp(at, "say 1"));
    type("kill %1\r");
    idle(5);
    shell_end(&sh);
    // A script's is that of the line that stopped it.
    static const struct { const char *text, *ran; } x[] = {
        {"say a\n", "say 0"}, {"say a\nfails\n", "say 1"}, {"say a\nwrong\n", "say 2"}, {"-wrong\nsay a\n", "say 0"},
        {"-wrong\nask\n", "say 1"}, {"-wrong\n", "say 0"}, {"fails && say a\n", "say 1"}, {"say a; wrong || say b\n", "say 2"},
    };
    for (size_t i = 0; i < sizeof(x) / sizeof(x[0]); i++) {
        script_run(&io_plain, x[i].text);
        n_executed = 0;
        type("say $?\r");
        idle(5);
        char got[100];
        what_ran(got, sizeof(got));
        if (strcmp(got, x[i].ran))
            fprintf(stderr, "  %s: %s\n%s\n", x[i].text, got, fake.out);
        CHECK(!strcmp(got, x[i].ran));
        shell_end(&sh);
    }
    // watch's line, each time it runs.
    static const struct { const char *line, *ran; } w[] = {
        {"say $?", "say 0"}, {"fails || say $? && say $?", "fails|say 1|say 0"}, {"say '$?'", "say $?"}, {"say $?>/f", "say 0"},
    };
    for (size_t i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
        start(&io_plain);
        feed("fails\r");
        n_executed = 0;
        char *text, got[100];
        size_t len;
        bool failed;
        const char *why;
        CHECK_EQ(capture(w[i].line, 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
        heap_release(HEAP_EDIT, text);
        what_ran(got, sizeof(got));
        CHECK(!strcmp(got, w[i].ran));
        shell_end(&sh);
    }
    // A new session's own, whatever the last one's was.
    CHECK(then_ran("nosuch\r", "nosuch", ""));
    CHECK(then_ran("", "say $?", "say 0"));
    // The line has no room for the number: nothing of it runs.
    char line[SHELL_LINE_MAX + 1];
    memset(line, 'x', sizeof(line));
    memcpy(line, "say ", 4);
    memcpy(line + SHELL_LINE_MAX - 2, "$?", 3);
    CHECK(then_ran("nosuch\r", line, ""));
}

// `text` run as a script: what ran, joined with '|', and whether the script failed.
static bool script_ran(const char *text, const char *ran, bool failed) {
    n_executed = 0;
    job_partial = false;
    job_ask_step = 0;
    script_run(&io_plain, text);
    idle(30);
    char got[400];
    what_ran(got, sizeof(got));
    const bool ok = !strcmp(got, ran) && sh.job.failed == failed && !sh.job.fn;
    if (!ok)
        fprintf(stderr, "  %s  ran %s, failed %d\n  %s\n", text, got, sh.job.failed, fake.out);
    shell_end(&sh);
    return ok && !heap_tag_used(HEAP_SHELL);
}

// The same in a script's line, which stops at a failure before a ';' too (decision 3).
TEST(a_list_in_a_script) {
    static const struct { const char *text, *ran; bool failed; } t[] = {
        {"say a && say b\nsay c\n", "say a|say b|say c", false},
        {"fails && say b\nsay c\n", "fails", true},
        {"fails || say b\nsay c\n", "fails|say b|say c", false},
        {"say a || say b\nsay c\n", "say a|say c", false},
        {"say a; say b;\nsay c\n", "say a|say b|say c", false},
        {"fails; say b\nsay c\n", "fails", true},
        {"fails && say a; say b\n", "fails", true},
        {"fails || say a; say b\n", "fails|say a|say b", false},
        {"say a || fails; say b\n", "say a|say b", false},
        {"say a && fails || say b; say c\n", "say a|fails|say b|say c", false},
        {"-fails; say b\nsay c\n", "fails|say b|say c", false},   // the '-' is for all of them
        {"- say a && fails\nsay c\n", "say a|fails|say c", false},
        {"job && job; say b\nsay c\n", "job|job|say b|say c", false},
        {"fails | wc\nsay b\n", "fails", true},                   // any command of a pipe,
        {"fails | wc; say b\n", "fails", true},
        {"fails | wc && say b\n", "fails|say b", false},          // but not before && or ||
        {"fails | wc || say b\nsay c\n", "fails|say c", false},
        {"say a | grep zz || say none\nsay c\n", "say a|say none|say c", false},
        {"wrong || say b\nsay c\n", "wrong", true},               // decision 7
        {"-wrong || say b\nsay c\n", "wrong|say c", false},
        {"say a # b; say c\nsay d # e\n", "say a|say d", false},
        // $?: the script's own lines and parts.
        {"say $?\n", "say 0", false},
        {"-fails\nsay $?\nsay $?\n", "fails|say 1|say 0", false},
        {"- wrong\n\n# note\nsay \"$?\" '$?'\n", "wrong|say 2 $?", false},
        {"fails || say $?\nsay $?\n", "fails|say 1|say 0", false},
        {"say a | grep zz || say none$?\n", "say a|say none1", false},
        {"-job | grep zz\nsay $?\n", "job|say 1", false},
        {"say 'a;b' \\&\\& c\n", "say a;b && c", false},
        // Checked before the first line runs: every part.
        {"say a\nsay b && nosuch\n", "", true},
        {"say a\nsay b &&\n", "", true},
        {"say a\nsay b; more\n", "", true},
        {"say a\nsay b || { say c; }\n", "", true},
        {"say a\nsay b && time say c\n", "", true},
        {"say a\nsay b; say c &\n", "", true},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        CHECK(script_ran(t[i].text, t[i].ran, t[i].failed));
    script_run(&io_plain, "say a && fails > /f; say b\n");
    CHECK_HAS("sh: x.sh:1: fails failed; stopped\n");             // the part's name
    clear_out();
    type("sh x.sh &\r");
    idle(20);
    CHECK_HAS("[1] failed: sh x.sh\n");
    shell_end(&sh);
    script_run(&io_plain, "say a; wrong; say b\n");
    CHECK_HAS("not run: say b\n");
    shell_end(&sh);
    // Its output goes where the script's goes.
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", "say one; say two && say three\n");
    type("sh x.sh | wc\r");
    idle(20);
    CHECK_HAS("\n3 6 32\n");
    shell_end(&sh);
}

// Ctrl-C, `kill`, a question and the screen end a script inside a list, whatever its operator.
TEST(a_list_in_a_script_ends_with_it) {
    static const char *const ops[] = {"&&", "||", ";"};
    for (size_t i = 0; i < 3; i++) {
        char text[64];
        start(&io_plain);
        ff_reset();
        snprintf(text, sizeof(text), "-say a; job %s say b\nsay c\n", ops[i]);
        ff_put("/x.sh", text);
        job_steps = 1000;
        type("sh x.sh\r");
        idle(8);
        CHECK(job_calls > 0);
        type("\x03");
        idle(5);
        CHECK_HAS("sh: x.sh:1: stopped (Ctrl-C)\n");
        CHECK_LACKS("<say b>");
        CHECK_LACKS("<say c>");
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
        snprintf(text, sizeof(text), "-ask %s say b\nsay c\n", ops[i]);
        ff_put("/x.sh", text);
        clear_out();
        type("sh x.sh\r");
        idle(10);
        CHECK_HAS("sh: x.sh:1: ask asks a question; stopped\n");
        CHECK_LACKS("<say b>");
        snprintf(text, sizeof(text), "say a; raw %s say b\nsay c\n", ops[i]);
        ff_put("/x.sh", text);
        clear_out();
        type("sh x.sh\r");
        idle(10);
        CHECK_HAS("sh: x.sh:1: raw needs the screen; stopped\n");
        CHECK_LACKS("<say b>");
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    }
    for (int passes = 1; passes < 9; passes++) {        // wherever it is: between two parts too
        start(&io_plain);
        ff_reset();
        ff_put("/x.sh", "say a; say b; say c; say d; say e; say f; say g; say h\n");
        type("sh x.sh\r");
        idle(passes);
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    }
}

// A script stops at a `grep` that found nothing; `|| true` or a '-' in front allows it.
TEST(a_script_stops_at_a_grep_without_a_match) {
    script_run(&io_plain, "say a | grep zz\nsay b\n");
    CHECK_LACKS("<say b>");
    CHECK_HAS("x.sh:1");
    shell_end(&sh);
    script_run(&io_plain, "- say a | grep zz\nsay a | grep zz | wc\nsay a | grep a\nsay b\n");
    CHECK_HAS("<say b>");
    shell_end(&sh);
}

// One prompt at the end, no newline of the shell's between two parts, and the line once in the history.
TEST(a_list_is_one_line) {
    start(&io_plain);
    type("say a; say b && say c\r");
    idle(5);
    CHECK_HAS("<say a>\n<say b>\n<say c>\nsos> ");
    CHECK_EQ(count_in_out("sos> "), 1);
    CHECK(!strcmp(shell_last_command(&sh), "say a; say b && say c"));
    clear_out();
    type("wrong || say b; say c\r");
    idle(5);
    CHECK_HAS("not run: say b; say c\n");
    clear_out();
    type("nosuch && say b\r");                      // sh wouldn't run it either: nothing to say
    idle(5);
    CHECK_LACKS("not run");
    CHECK_EQ(count_in_out("sos> "), 1);
    shell_end(&sh);
}

// One part a pass, and what is typed or pasted behind the line comes after its last part, in order.
TEST(a_list_keeps_what_is_typed_behind_it) {
    start(&io_plain);
    n_executed = 0;
    feed("say a; say b; say c\rsay d; say e\rsay f\r");
    CHECK_EQ(n_executed, 1);
    CHECK(hurry_take());
    CHECK(shell_fg_busy(&sh));
    shell_poll(&sh);
    CHECK_EQ(n_executed, 2);
    feed("say g\r");
    idle(10);
    static const char *const want[] = {"say a", "say b", "say c", "say d", "say e", "say f", "say g"};
    CHECK_EQ(n_executed, 7);
    for (int i = 0; i < 7; i++)
        CHECK(!strcmp(executed[i], want[i]));
    shell_end(&sh);
}

// Ctrl-C ends the line: in a part's job, between two parts, at a question.
TEST(ctrl_c_ends_a_list) {
    start(&io_plain);
    job_steps = 100;
    type("job; say b\r");
    type("\x03");
    idle(5);
    CHECK_EQ(n_executed, 1);
    CHECK(!sh.list && !sh.job.fn);
    n_executed = 0;
    feed("say a; say b; say c\r");
    type("\x03say d\r");
    idle(5);
    CHECK(n_executed == 2 && !strcmp(executed[1], "say d"));
    CHECK_HAS("^C\n");
    n_executed = 0;
    type("ask || say b\r");
    CHECK(sh.ask.fn != NULL);
    type("\x03");
    idle(5);
    CHECK(n_executed == 1 && !sh.ask.fn && !sh.list);
    shell_end(&sh);
}

// ... in a program that reads its own keys too: if Ctrl-C was the last one it got, or, where Ctrl-C ends the program
// (`watch`), one of those it got at once.
TEST(ctrl_c_in_a_full_screen_part_ends_a_list) {
    static const struct { const char *keys; bool ends; int ran; } t[] = {
        {"\x03", false, 1}, {"\x03\x11", false, 2}, {"x\x11", false, 2}, {"\x03", true, 1}, {"\x03\x11", true, 1},
        {"x\x11", true, 2},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start(&io_plain);
        n_executed = 0;
        type("raw; say b\r");
        shell_raw_ctrl_c_first(&sh, t[i].ends);
        feed(t[i].keys);
        raw_quit = true;                            // the program ends on it
        idle(5);
        CHECK_EQ(n_executed, t[i].ran);
        CHECK(!sh.list && !sh.job.fn);
        shell_end(&sh);
    }
}

// Nobody answered: another shell took the question, or the connection went. The rest doesn't run.
TEST(a_question_taken_away_ends_a_list) {
    static const char *const lines[] = {"ask && say b\r", "ask || say b\r", "ask; say b\r"};
    for (size_t i = 0; i < 3; i++) {
        start(&io_plain);
        n_executed = 0;
        feed(lines[i]);
        CHECK(sh.ask.fn && shell_question_cancel(&sh, sh.ask.fn, "taken over"));
        idle(5);
        CHECK_EQ(n_executed, 1);
        CHECK(!sh.list);
        CHECK_EQ(count_in_out("sos> "), 1);
        shell_end(&sh);
    }
    for (size_t i = 0; i < 3; i++) {                // the input's end
        start(&io_plain);
        n_executed = 0;
        feed(lines[i]);
        CHECK(sh.ask.fn != NULL);
        shell_input_ended(&sh);
        idle(5);
        CHECK_EQ(n_executed, 1);
        CHECK(!sh.list && !sh.ask.fn);
        shell_end(&sh);
    }
    static const char *const sudos[] = {"sudo who && who\r", "sudo who || who\r", "sudo who; who\r"};
    for (size_t i = 0; i < 9; i++) {
        start_sudo(&io_sudo);
        feed(sudos[i % 3]);
        if (i >= 3)
            feed("right\r");                        // while the password is checked, ...
        for (int k = 0; i >= 6 && k < 50 && !sh.root_line; k++)
            shell_poll(&sh);                        // ... or right before the line starts
        shell_left(&sh);
        idle(10);
        CHECK_ACTED("");
        CHECK(!sh.list && !sh.root_line);
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    }
}

// Ctrl-Z stops the part and drops the rest, which the notice names.
TEST(ctrl_z_leaves_the_rest_of_a_list_out) {
    static const struct { const char *line, *says; } t[] = {
        {"job; say b && say c\r", "[1] stopped: job; not run: say b && say c\n"},
        {"job || say b\r", "[1] stopped: job; not run: say b\n"},
        {"say a; job\r", "[1] stopped: job\n"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start(&io_plain);
        job_steps = 100;
        feed(t[i].line);
        idle(2);
        int ran = n_executed;
        type("\x1a");
        idle(5);
        CHECK_HAS(t[i].says);
        CHECK_EQ(n_executed, ran);
        CHECK(!sh.list && !sh.job.fn);
        job_calls = 1000;
        type("fg\r");                               // the job alone goes on
        idle(5);
        CHECK_LACKS("<say b>");
        shell_end(&sh);
    }
}

// `line` typed, ending in an `&`: what ran, joined with '|', and what its notice says.
static bool background_ran(const char *line, const char *ran, const char *notice) {
    start(&io_plain);
    job_steps = 3;
    job_partial = false;
    job_ask_step = 0;
    n_executed = 0;
    feed(line);
    type("\r");
    idle(40);
    char got[400];
    what_ran(got, sizeof(got));
    const bool ok = !strcmp(got, ran) && strstr(fake.out, notice) && !sh.list && !sh.job.fn;
    if (!ok)
        fprintf(stderr, "  %s: ran %s\n%s\n", line, got, fake.out);
    shell_end(&sh);
    return ok && !heap_tag_used(HEAP_SHELL);
}

// `a && b &` is one job; `a; b &` puts only what follows the last ; into the background.
TEST(a_list_in_the_background) {
    static const struct { const char *line, *ran, *notice; } t[] = {
        {"say a && say b &", "say a|say b", "[1] done: say a && say b\n"},
        {"job && say b &", "job|say b", "[1] done: job && say b\n"},
        {"fails && say b &", "fails", "[1] failed: fails && say b\n"},
        {"fails || say b &", "fails|say b", "[1] done: fails || say b\n"},
        {"say a || say b &", "say a", "[1] done: say a || say b\n"},
        {"say a && fails &", "say a|fails", "[1] failed: say a && fails\n"},
        {"fails && say b || say c &", "fails|say c", "[1] done: fails && say b || say c\n"},
        {"say a; say b &", "say a|say b", "[1] done: say b\n"},
        {"fails; job && say b &", "fails|job|say b", "[1] done: job && say b\n"},
        {"fails && say a; say b || say c &", "fails|say b", "[1] done: say b || say c\n"},
        {"say a || say b; job & # why", "say a|job", "[1] done: job\n"},
        {"job | wc && say b &", "job|say b", "[1] done: job | wc && say b\n"},
        {"say a && ask && say b &", "say a|ask", "[1] stopped: say a && ask && say b (asks a question; 'fg %1')\n"},
        // Looked at before any of it runs, the part in front too.
        {"say a && nosuch &", "", "nosuch: unknown command"},
        {"say a; say b && nosuch &", "say a", "nosuch: unknown command"},
        {"say a && raw | more &", "", "more needs the screen"},
        {"say a && fg &", "", "fg runs only at the prompt"},
        {"time say a && say b &", "", "time isn't for a line of several parts"},
        {"say a && time say b &", "", "time isn't for a line of several parts"},
        {"say a && &", "", "& needs a command before it"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        CHECK(background_ran(t[i].line, t[i].ran, t[i].notice));
}

// It is stopped, brought back, ended and left as one job, and its `cd` is its own.
TEST(a_list_in_the_background_is_one_job) {
    start(&io_plain);
    job_steps = 1000;
    n_executed = 0;
    type("job && say b &\r");
    idle(3);
    type("jobs\r");
    CHECK_HAS("job && say b\n");
    clear_out();
    type("fg\r");
    idle(3);
    CHECK(sh.job.fn != NULL);
    type("\x1a");                               // the whole of it stops, and goes on later
    CHECK_HAS("[1] stopped: job && say b\n");
    CHECK_LACKS("not run");
    type("bg\r");
    idle(3);
    job_calls = 1000;
    idle(5);
    CHECK_HAS("[1] done: job && say b\n");
    CHECK_HAS("<say b>");
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    static const char *const ends[] = {"kill %1\r", "fg\r"};
    for (size_t i = 0; i < 2; i++) {
        clear_out();
        job_calls = 0;
        type("job || say b &\r");
        idle(3);
        feed(ends[i]);
        idle(2);
        if (i)
            type("\x03");
        idle(5);
        CHECK_LACKS("<say b>");
        CHECK_EQ(bg_used(&sh), 0);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    }
    type("job && say b &\r");                   // the session goes
    idle(3);
    shell_end(&sh);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    start(&io_plain);
    char was[SHELL_PATH_MAX];
    memcpy(was, sh.cwd, sizeof(was));
    type("chdir /sys && pwdx && say b &\r");
    idle(20);
    CHECK_HAS("[1] done: chdir /sys && pwdx && say b\n");
    const shell_t *owner = NULL;
    CHECK(!list_cwd_nth(0, &owner));                // ended: no directory of its is kept from rm -r
    job_steps = 1000;
    job_calls = 0;
    type("chdir /sys && job &\r");
    idle(4);
    const char *cwd = list_cwd_nth(0, &owner);
    CHECK(cwd && !strcmp(cwd, "/sys") && owner == &sh && !list_cwd_nth(1, &owner));
    type("kill %1\r");
    idle(4);
    CHECK(!list_cwd_nth(0, &owner));
    CHECK_HAS("/sys\n");
    CHECK(!strcmp(sh.cwd, was));
    shell_end(&sh);
}

// `sudo a && b &`: the password first, then a is root's and b isn't.
// A part in the background asks: the whole line waits for `fg`, and goes on with the answer. Each part keeps its own
// rights, whenever the answer comes and however the question ends.
typedef enum { YES, LATE_YES, CTRL_C, KILL, DROPPED, TAKEN, LEFT_NOW, LOGOUT, SHOWN_TAKEN, SHOWN_DROPPED, SHOWN_LEFT } bgq_t;

static const char *bgq_run(const char *line, bgq_t how) {
    start_sudo(&io_sudo);
    feed(line);
    if (sudo_rest(line))
        type("right\r");
    idle(10);
    const shell_bg_t *e = sh.jobs.tab[0];
    CHECK(e && e->state == SHELL_BG_STOPPED && e->ask.fn && !sh.ask.fn);
    if (!e)
        return "";
    const shell_answer_fn fn = shell_question_pending(&sh, fake_answer) ? fake_answer : deny_answer;
    CHECK(shell_question_pending(&sh, fn) && !shell_question_shown(&sh, fn) && !shell_question_arg(&sh, fn));
    CHECK(shell_question_is_root(&sh, fn) == (e->ask.elevated != 0));
    CHECK_HAS("asks a question; 'fg %1'");
    type("bg\r");                                   // it waits for `fg` only
    idle(3);
    CHECK_HAS("bg: [1] asks a question");
    type("yes\r");                                  // a line of the prompt's, no answer
    idle(3);
    CHECK(shell_question_pending(&sh, fn));
    if (how == LATE_YES)
        fake_now_us += 3600ull * 1000000;           // sudo's minute is long over
    if (how == YES || how == LATE_YES || how == CTRL_C || how >= SHOWN_TAKEN) {
        type("fg\r");
        idle(5);
        CHECK(sh.ask.fn && shell_question_shown(&sh, fn));
        CHECK(shell_question_arg(&sh, fn) == (fn == fake_answer ? fake_answer_arg : deny_answer_arg));
        type("\x1a");                               // Ctrl-Z does nothing at a question
        CHECK(sh.ask.fn && shell_question_shown(&sh, fn));
    }
    switch (how) {
    case YES:
    case LATE_YES:
        type("yes\r");
        break;
    case CTRL_C:
        type("\x03");
        break;
    case KILL:
        type("kill %1\r");
        break;
    case DROPPED:
    case SHOWN_DROPPED:
        shell_hide_input(&sh);
        shell_question_drop_by(&sh, fn, fn == fake_answer ? fake_answer_arg : deny_answer_arg);
        shell_show_input(&sh);
        break;
    case TAKEN:
    case SHOWN_TAKEN:
        CHECK(shell_question_cancel(&sh, fn, "root took over"));
        CHECK_HAS("root took over\n");
        break;
    case SHOWN_LEFT:
        shell_left(&sh);
        CHECK_HAS("sudo: ended: a root command may not ask");
        break;
    case LEFT_NOW:
        CHECK_EQ(shell_question_is_root(&sh, fn), sudo_rest(line) && !strstr(line, "sudo who"));
        if (shell_question_is_root(&sh, fn)) {
            shell_left(&sh);
        } else {                                    // the user's own waits until they are back
            shell_left(&sh);
            idle(5);
            CHECK(shell_question_pending(&sh, fn));
            type("fg\r");
            idle(5);
            type("yes\r");
        }
        break;
    case LOGOUT:
        shell_end(&sh);
        break;
    }
    if (how != LOGOUT) {
        idle(30);
        CHECK(!shell_question_pending(&sh, fn) && !sh.ask.fn && !sh.job.fn && !sh.job.elevated && !shell_is_root(&sh));
        CHECK_EQ(bg_used(&sh), 0);
        const shell_t *owner;
        CHECK(!list_cwd_nth(0, &owner));
        const size_t n = strlen(acted);
        type("who\r");                              // the prompt is the user's own
        idle(3);
        CHECK(!strcmp(acted + n, "u"));
        acted[n] = '\0';
        shell_end(&sh);
    }
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0u);
    return acted;
}

TEST(a_background_list_waits_for_an_answer) {
    static const struct { const char *line; bgq_t how; const char *acted; } t[] = {
        // Root's part asks: its answer acts as root, and the rest as the user.
        {"sudo ask && who &\r", YES, "ru"},         {"sudo ask && who &\r", LATE_YES, "ru"},
        {"sudo ask || who &\r", YES, "r"},
        // Nobody answers: the rest doesn't run, whether the part has failed by that or not.
        {"sudo ask && who &\r", CTRL_C, "r"},       {"sudo askdeny || who &\r", CTRL_C, ""},
        {"sudo ask && who &\r", KILL, "r"},         {"sudo askdeny || who &\r", KILL, ""},
        {"sudo ask && who &\r", TAKEN, "r"},        {"sudo askdeny || who &\r", TAKEN, ""},
        {"sudo ask && who &\r", SHOWN_TAKEN, "r"},  {"sudo askdeny || who &\r", SHOWN_TAKEN, ""},
        {"sudo ask && who &\r", LEFT_NOW, "r"},     {"sudo askdeny || who &\r", LEFT_NOW, ""},
        {"sudo ask && who &\r", SHOWN_LEFT, "r"},   {"sudo askdeny || who &\r", SHOWN_LEFT, ""},
        {"sudo ask && who &\r", LOGOUT, "r"},       {"sudo askdeny || who &\r", LOGOUT, ""},
        // Its owner was killed: the part has failed.
        {"sudo ask && who &\r", DROPPED, ""},       {"sudo ask || who &\r", DROPPED, "u"},
        {"sudo ask && who &\r", SHOWN_DROPPED, ""}, {"sudo ask || who &\r", SHOWN_DROPPED, "u"},
        // "no" is a failure.
        {"sudo askdeny && who &\r", YES, ""},       {"sudo askdeny || who &\r", YES, "u"},
        // The user's part, after root's and alone.
        {"sudo who && ask && who &\r", YES, "ruu"}, {"sudo who && ask && who &\r", LATE_YES, "ruu"},
        {"sudo who && ask && who &\r", CTRL_C, "ru"}, {"sudo who && askdeny || who &\r", LEFT_NOW, "ru"},
        {"who && ask && who &\r", YES, "uuu"},      {"who && ask || who &\r", YES, "uu"},
        {"who && ask &\r", YES, "uu"},              {"who && ask && who &\r", LOGOUT, "uu"},
        {"who && ask && who &\r", TAKEN, "uu"},     {"who && ask || who &\r", DROPPED, "uu"},
        {"who && ask > /f && who &\r", YES, "uuu"}, {"who && ask | grep x && who &\r", KILL, "uu"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        const char *got = bgq_run(t[i].line, t[i].how);
        if (strcmp(got, t[i].acted))
            fprintf(stderr, "  %.*s, %d: acted %s, not %s\n%s\n", (int)strcspn(t[i].line, "\r"), t[i].line, t[i].how, got,
                    t[i].acted, fake.out);
        CHECK(!strcmp(got, t[i].acted));
    }
}

// The line's own directory is there after the answer, the shell's stays; a second question waits as the first.
TEST(a_background_list_asks_twice_in_its_own_directory) {
    start(&io_plain);
    char was[SHELL_PATH_MAX];
    memcpy(was, sh.cwd, sizeof(was));
    type("chdir /sys && ask && ask && pwdx &\r");
    for (int i = 0; i < 2; i++) {
        idle(10);
        CHECK(!strcmp(sh.cwd, was));
        const shell_t *owner = NULL;
        const char *cwd = list_cwd_nth(0, &owner);
        CHECK(cwd && !strcmp(cwd, "/sys") && owner == &sh);
        if (!i)
            type("fg\r");
        idle(5);
        CHECK(sh.ask.fn != NULL);
        type("yes\r");
    }
    idle(10);
    CHECK_HAS("/sys\n");
    CHECK(!strcmp(sh.cwd, was) && !sh.job.fn);
    shell_end(&sh);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    // The part that runs is found as a job of its own is: the Lua prompt looks for its line so.
    static const char *const typed[] = {"job && who &\r", "who && job &\r"};
    for (int i = 0; i < 4; i++) {
        start(&io_plain);
        job_steps = 1000;
        feed(typed[i % 2]);
        idle(4);
        if (i > 1) {
            type("fg\r");
            idle(3);
        }
        CHECK(shell_job_is(&sh, fake_job, &job_arg_token));
        CHECK(!shell_job_is(&sh, fake_job, NULL));
        shell_end(&sh);
        CHECK(!shell_job_is(&sh, fake_job, &job_arg_token));
    }
    job_steps = 3;
    start_sudo(&io_sudo);                           // root's part still runs when its connection goes: it asks nobody
    job_steps = 5;
    type("sudo job && who &\r");
    type("right\r");
    idle(2);
    shell_left(&sh);
    for (int i = 0; i < SHELL_BG_MAX; i++)
        CHECK(!sh.jobs.tab[i] || !sh.jobs.tab[i]->job.elevated || sh.jobs.tab[i]->job.elevated == SHELL_ELEVATED_LEFT);
    idle(20);
    CHECK(!shell_any_elevated(&sh));
    job_steps = 3;
    shell_end(&sh);
}

TEST(sudo_in_a_background_list_is_its_first_parts) {
    start_sudo(&io_sudo);
    type("sudo who && who &\r");
    CHECK(sh.ask.fn != NULL);
    CHECK_ACTED("");
    type("right\r");
    idle(20);
    CHECK_ACTED("ru");
    CHECK_HAS("done: ");
    CHECK_ALICES();
    start_sudo(&io_sudo);
    type("sudo who && who &\r");
    type("wrong\r");
    idle(20);
    CHECK_ACTED("");
    CHECK_ALICES();
    start_sudo(&io_sudo);                           // only in front: a job can't be asked
    type("who && sudo who &\r");
    idle(20);
    CHECK(sh.ask.fn == NULL);
    CHECK_ACTED("");
    CHECK_HAS("sudo runs only at the prompt");
    start_sudo(&io_sudo);                           // no way round: a part that needs root
    type("who && admincmd &\r");
    idle(20);
    CHECK_ACTED("");
    CHECK_HAS("admincmd: needs root");
    start_sudo(&io_sudo);                           // said before the password is asked
    type("sudo who && admincmd &\r");
    CHECK(sh.ask.fn == NULL);
    CHECK_ACTED("");
    CHECK_HAS("admincmd: needs root");
    start_sudo(&io_sudo);                           // the first part is root's to look at: after it
    type("sudo nosuch && who &\r");
    CHECK(sh.ask.fn != NULL);
    type("right\r");
    idle(20);
    CHECK_ACTED("");
    CHECK_HAS("nosuch: unknown command");
    start_sudo(&io_sudo);                           // brought back in its second part, it can be stopped again
    job_steps = 1000;
    type("sudo who && job &\r");
    type("right\r");
    idle(8);
    type("fg\r");
    idle(3);
    CHECK(sh.job.fn != NULL && !sh.job.elevated);
    clear_out();
    type("\x1a");
    CHECK_HAS("stopped: sudo who && job");
    CHECK(!sh.job.fn);
    type("kill %1\r");
    idle(5);
    CHECK_EQ(bg_used(&sh), 0);
    shell_end(&sh);
    // `sudo watch 'a; b'`: the line watched is all root's.
    start_sudo(&io_sudo);
    sh.job.elevated = SHELL_ELEVATED;
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK_EQ(capture("who; who", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    heap_release(HEAP_EDIT, text);
    CHECK_ACTED("rr");
    sh.job.elevated = 0;
    shell_end(&sh);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
}

// watch runs a line of several parts, each time as a whole.
TEST(watch_captures_a_list) {
    static const struct { const char *line, *text; bool failed; } t[] = {
        {"say a; say b", "<say a>\n<say b>\n", false}, {"fails || say b", "fails: no\n<say b>\n", false},
        {"say a && fails", "<say a>\nfails: no\n", true}, {"fails; say b;", "fails: no\n<say b>\n", false},
        {"say x | grep x && say b", "<say x>\n<say b>\n", false},
    };
    start(&io_plain);
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        char *text;
        size_t len;
        bool failed;
        const char *why;
        CHECK_EQ(capture(t[i].line, 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
        if (len != strlen(t[i].text) || memcmp(text, t[i].text, len) || failed != t[i].failed)
            fprintf(stderr, "  %s: %.*s failed %d\n", t[i].line, (int)len, text, failed);
        CHECK(len == strlen(t[i].text) && !memcmp(text, t[i].text, len) && failed == t[i].failed);
        heap_release(HEAP_EDIT, text);
        CHECK(!sh.job.fn);
    }
    // More than a screen: the rest isn't run, and nothing has failed by that.
    static const char *const full[] = {"job; say x", "say 0123456789; job; say x", "job && fails", "job"};
    for (size_t i = 0; i < sizeof(full) / sizeof(full[0]); i++) {
        char *text;
        size_t len;
        bool failed;
        const char *why;
        job_steps = 100;
        CHECK_EQ(capture(full[i], 16, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
        CHECK(!failed);
        heap_release(HEAP_EDIT, text);
    }
    job_steps = 3;
    shell_end(&sh);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
}

// Ctrl-C in the pager stops the command that still runs: its file is told to be cut, and the rest of the line doesn't
// run, whatever key leaves the pager.
TEST(ctrl_c_in_the_pager_ends_the_line) {
    static const char *const lines[] = {"job | tee /f | more && say NEXT\r", "job | tee /f | more; say NEXT\r"};
    for (size_t i = 0; i < 2; i++) {
        start(&io_plain);
        job_steps = 100;
        feed(lines[i]);
        type("");
        type("");
        CHECK(gp.on);
        type("\x03");
        CHECK(gp.stopped && !tee_open_now);
        CHECK(strstr(gp.shown, "/f: incomplete, "));
        type("q");
        idle(5);
        CHECK(!gp.on);
        CHECK_LACKS("<say NEXT>");
        CHECK_LACKS("incomplete");                  // not over the pager's screen
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_EDIT), 0u);
    }
    for (tee_fail_t how = TEE_FULL; how <= TEE_NO_CLOSE; how++) {   // the file fails: said in the pager too
        start(&io_plain);
        job_steps = 100;
        tee_fails(how);
        feed("job | tee /f | more\r");
        for (int k = 0; k < 120; k++)
            idle(1);
        CHECK(gp.on);
        if (!strstr(gp.shown, tee_says[how]))
            fprintf(stderr, "  %d: ...%s\n", how, gp.shown + (strlen(gp.shown) > 80 ? strlen(gp.shown) - 80 : 0));
        CHECK(strstr(gp.shown, tee_says[how]));
        CHECK_LACKS("tee: ");
        type("q");
        shell_end(&sh);
    }
    tee_fails(TEE_OK);
    start(&io_plain);                               // left without it: the rest runs
    job_steps = 2;
    type("job | more && say NEXT\r");
    idle(4);
    type("q");
    idle(5);
    CHECK_HAS("<say NEXT>");
    job_steps = 3;
    shell_end(&sh);
}

// A stopped job's question goes with nobody's answer: its filters and its file are closed.
TEST(a_background_question_gone_closes_its_file) {
    static const char *const lines[] = {"askend > /f &\r", "askend | grep x &\r", "askend | tail | tee /f > /good &\r"};
    for (size_t i = 0; i < 6; i++) {
        start(&io_plain);
        feed(lines[i % 3]);
        idle(5);
        const shell_bg_t *e = sh.jobs.tab[0];
        CHECK(e && e->ask.fn);
        if (!e || !e->ask.fn)
            break;
        void *arg = e->ask.arg;
        if (i < 3) {
            CHECK(shell_question_cancel(&sh, e->ask.fn, "taken over"));
        } else {
            shell_question_drop_by(&sh, e->ask.fn, arg);
            free(arg);
        }
        CHECK(!tee_open_now);
        CHECK_EQ(heap_tag_used(HEAP_EDIT), 0u);
        type("\r");
        idle(3);
        CHECK(!sh.jobs.tab[0]);
        CHECK_HAS("failed");
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    }
}

// A program killed while it waits for a line: its owner takes the question back and says so. The part has failed.
TEST(a_question_dropped_by_its_owner_fails_its_part) {
    static const struct { const char *line, *acted; bool gone; } t[] = {
        {"ask && who\r", "", false}, {"ask || who\r", "u", false}, {"ask; who\r", "u", false}, {"askend && who\r", "", false},
        {"true && ask && who\r", "", false}, {"ask && who\r", "", true}, {"ask || who\r", "", true}, {"ask; who\r", "", true},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start_sudo(&io_sudo);
        feed(t[i].line);
        idle(3);
        CHECK(sh.ask.fn != NULL);
        feed("ha");                                 // half an answer
        void *arg = sh.ask.arg;
        clear_out();
        shell_hide_input(&sh);
        if (t[i].gone)                              // chat's, whose session has gone
            shell_question_drop(&sh, sh.ask.fn);
        else
            shell_question_drop_by(&sh, sh.ask.fn, arg);
        if (arg != fake_answer_arg)                 // askend's own
            free(arg);
        shell_eprintf(&sh, "lua: the script was stopped ('kill')\n");
        shell_show_input(&sh);
        CHECK_EQ(sh.job.status, SHELL_FAILED);
        idle(10);
        CHECK_ACTED(t[i].acted);
        CHECK(!sh.list && !sh.ask.fn);
        CHECK_EQ(count_in_out("sos> "), 1);
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    }
}

// A question works in any part. What was typed before a later part asks is no answer to it.
TEST(a_part_of_a_list_may_ask) {
    start(&io_plain);
    type("ask && say b\r");
    type("yes\r");
    idle(5);
    CHECK_HAS("answered <yes>\n<say b>\nsos> ");
    CHECK_EQ(count_in_out("sos> "), 1);
    clear_out();
    n_executed = 0;
    job_steps = 3;
    type("job; ask; say c\r");
    feed("y\r");                                    // while the job runs
    idle(6);
    CHECK(sh.ask.fn != NULL);
    CHECK_LACKS("answered");
    fake_now_us += 100000;
    type("no\r");
    idle(5);
    CHECK_HAS("answered <no>\n<say c>\n");
    clear_out();
    type("askdeny && say b\r");
    type("yes\r");
    idle(5);
    CHECK_LACKS("<say b>");
    type("askdeny || say c\r");
    type("yes\r");
    idle(5);
    CHECK_HAS("<say c>");
    shell_end(&sh);
}

// A comment behind `&`: that is still the line's last word.
TEST(a_comment_behind_the_ampersand) {
    start(&io_plain);
    job_steps = 100;
    type("job & # why\r");
    CHECK_HAS("[1]");
    CHECK_LACKS("only at the end");
    shell_end(&sh);
}

// `time` is its part's alone.
TEST(time_in_a_list_times_its_part) {
    start(&io_plain);
    type("time say a; say b\r");
    idle(5);
    CHECK_EQ(count_in_out("time: "), 1);
    char *said = strstr(fake.out, "time: ");
    CHECK(said && strstr(said, "<say b>") != NULL);
    shell_end(&sh);
}

// `sudo` is its part's alone, asks when that part starts, and a wrong password has failed.
TEST(sudo_in_a_list_is_its_parts) {
    start_sudo(&io_sudo);
    type("sudo who; who\r");
    CHECK(sh.ask.fn != NULL);
    type("right\r");
    idle(10);
    CHECK_ACTED("ru");
    CHECK_ALICES();
    start_sudo(&io_sudo);
    type("who && sudo who && who\r");
    idle(3);
    CHECK(sh.ask.fn != NULL);
    CHECK_ACTED("u");
    fake_now_us += 100000;
    type("right\r");
    idle(10);
    CHECK_ACTED("uru");
    static const struct { const char *line, *keys, *acted; } t[] = {
        {"sudo who && who\r", "wrong\r", ""}, {"sudo who || who\r", "wrong\r", "u"},
        {"sudo who || who\r", "\r", "u"}, {"sudo who; who\r", "\x03", ""},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start_sudo(&io_sudo);
        feed(t[i].line);
        CHECK(sh.ask.fn != NULL);
        feed(t[i].keys);
        idle(10);
        CHECK_ACTED(t[i].acted);
        CHECK(!sh.list);
        CHECK_ALICES();
    }
    // Ctrl-C while the password is checked, alone or with other keys read together with it.
    static const char *const stops[] = {"\x03", "\x03x", "\x03\r", "x\x03y", "\x03\x1b[A"};
    static const char *const typed[] = {"sudo who; who\r", "sudo who && who\r", "sudo who || who\r"};
    for (size_t i = 0; i < sizeof(stops) / sizeof(stops[0]) * 3; i++) {
        start_sudo(&io_sudo);
        feed(typed[i % 3]);
        feed("right\r");
        feed(stops[i / 3]);
        idle(10);
        CHECK_ACTED("");
        CHECK(!sh.list);
    }
    shell_end(&sh);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
}

// The file of a `>` is opened just before its command starts: that doesn't run if it can't be. A line
// that is wrong, or an unknown command, leaves the file as it was.
TEST(a_redirects_file_is_opened_before_its_command) {
    static const struct { const char *line; bool opens, ran; int status; } t[] = {
        {"say a > /f\r", true, true, 0},     {"say a > /f && say b\r", true, true, 0},
        {"say a > /f\r", false, false, 1},   {"say a > /f && say b\r", false, false, 1},
        {"say a >> /f\r", false, false, 1},  {"say a | wc > /f\r", false, false, 1},
        {"say a | rd > /f\r", false, false, 1}, {"job > /f\r", false, false, 1},
        {"nosuch > /f\r", true, false, 127}, {"say a > /f; say 'b\r", true, false, 2},
        {"say a | head x > /f\r", true, false, 2},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start(&io_plain);
        strcpy(tee_card, "PRECIOUS");
        tee_len = strlen(tee_card);
        tee_no_open = t[i].opens ? NULL : "in use";
        n_executed = 0;
        job_steps = 1;
        feed(t[i].line);
        idle(20);
        tee_no_open = NULL;
        bool ran = false;                           // beside `rd`, the reader, which starts first
        for (int k = 0; k < n_executed; k++)
            ran |= strcmp(executed[k], "rd") != 0;
        if (sh.job.status != t[i].status || ran != t[i].ran)
            fprintf(stderr, "  %s: status %u, ran %d\n", t[i].line, sh.job.status, n_executed);
        CHECK_EQ(sh.job.status, t[i].status);
        CHECK_EQ(ran, t[i].ran);
        CHECK_EQ(count_in_out("tee: /f: in use\n"), t[i].opens ? 0 : 1);
        CHECK_EQ(!strcmp(tee_card, "PRECIOUS"), !t[i].ran);
        CHECK(!tee_open_now && !sh.job.fn);
        shell_end(&sh);
        CHECK_EQ(heap_tag_used(HEAP_EDIT), 0u);
    }
    start(&io_plain);                               // `|| c` answers a file that can't be opened
    tee_no_open = "in use";
    type("say a > /f || say c\r");
    idle(3);
    tee_no_open = NULL;
    CHECK_LACKS("<say a>");
    CHECK_HAS("<say c>");
    shell_end(&sh);
}

// Tab after an operator completes as at the start of a line.
TEST(tab_completes_each_part_of_a_list) {
    static const struct { const char *typed, *line; } t[] = {
        {"say a && ti\t", "say a && timectl "}, {"say a;ti\t", "say a;timectl "}, {"nosuch x || ti\t", "nosuch x || timectl "},
        {"say 'a && ti\t", "say 'a && ti"},
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        start(&io_plain);
        feed(t[i].typed);
        CHECK(line_is(t[i].line));
        shell_end(&sh);
    }
}

// The end of the session takes the rest along: `logout` in the line, or the connection's end.
TEST(a_list_ends_with_its_session) {
    start(&io_plain);
    n_executed = 0;
    type("logout; say b\r");
    idle(5);
    CHECK_EQ(fake.logouts, 1);
    CHECK(!sh.list);
    CHECK_LACKS("<say b>");
    start(&io_plain);
    job_steps = 100;
    type("job; say b\r");
    shell_end(&sh);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
}

// --- 2>, 2>>, 2>&1 and /dev/null ---------------------------------------------------------------------

#define OUTS "out 1\nout 2\nout 3\n"
#define GOTS "got 6\ngot 6\ngot 6\nrd: 18 bytes\n"
#define MSGS "msg 1\nmsg 2\nmsg 3\n"
#define BOTHS "out 1\nmsg 1\nout 2\nmsg 2\nout 3\nmsg 3\n"

static void err_clean(void) {
    CHECK(!tee_open_now && !sh.job.pipe.err && !sh.job.pipe.err_file && !sh.job.pipe.pending);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0u);
}

TEST(messages_go_where_the_line_says) {
    static const struct { const char *line, *shown, *file; } t[] = {
        {"bothjob", BOTHS, ""},
        {"bothjob 2> f", OUTS, MSGS},
        {"bothjob 2>> f", OUTS, "was\n" MSGS},
        {"bothjob 2>/dev/null", OUTS, ""},
        {"bothjob 2>&1", BOTHS, ""},
        {"bothjob > f", MSGS, OUTS},
        {"bothjob > /dev/null", MSGS, ""},
        {"bothjob >> /dev/null 2>&1", "", ""},
        {"bothjob > f 2>&1", "", BOTHS},
        {"bothjob 2>&1 > f", MSGS, OUTS},               // the messages where the output went before
        {"bothjob > f 2>/dev/null", "", OUTS},
        {"bothjob 2>/dev/null > f", "", OUTS},
        {"bothjob > /good 2> f", "", MSGS},
        {"bothjob 2> f > /dev/null", "", MSGS},
        {"bothjob 2>&1 | grep 2", "out 2\nmsg 2\n", ""},
        {"bothjob 2>/dev/null | grep 2", "out 2\n", ""},
        {"bothjob 2> f | wc -l", "3\n", MSGS},
        {"bothjob | grep 2 2>/dev/null", "msg 1\nout 2\nmsg 2\nmsg 3\n", ""},  // grep's: it has none
        {"bothjob 2>&1 | grep 2 > f", "", "out 2\nmsg 2\n"},
        {"bothjob 2>&1 | rdecho", "got 12\ngot 12\ngot 12\nrd: 36 bytes\n", ""},    // what comes into the pipe
        {"bothjob 2> f | rdecho", GOTS, MSGS},
        {"bothjob 2>/dev/null | rdecho 2> f", GOTS, ""},
        {"both 2> f", "out 1\n", "msg 1\n"},
        {"both 2>&1 | wc -l", "2\n", ""},
        {"both 2> f; say b", "out 1\n<say b>\n", "msg 1\n"},     // of its own part only
        {"both 2>/dev/null && both", "out 1\nout 1\nmsg 1\n", ""},
        {"fails 2>/dev/null || say no", "<say no>\n", ""},
        {"grep one /gone /a 2>/dev/null", "/a:one\n", ""},     // a command, though it runs as a filter
        {"grep one /gone 2> f", "", "grep: /gone: no such file\n"},
        {"grep one /gone 2>&1", "grep: /gone: no such file\n", ""},        // not through its own filter
        {"grep one /gone /a > f 2>&1", "", "grep: /gone: no such file\n/a:one\n"},
        {"grep one /gone /a 2>&1 | grep such", "grep: /gone: no such file\n", ""},
        {"grep one /gone /a 2>&1 | rd", "rd: 33 bytes\n", ""},
        {"grep one /nocard 2>&1 | rd", "rd: 20 bytes\n", ""},
        {"grep one /nocard 2>&1", "no card in the slot\n", ""},
        {"wc -l /gone 2>&1", "wc: /gone: no such file\n0\n", ""},
        {"nosuch 2>/dev/null || say b", "nosuch: unknown command (try 'help')\nnot run: say b\n", ""}, // ends all: it is seen
        {"needadmin 2>/dev/null", "", ""},
        {"quiet 2> f", "", ""},                             // empty, but there
        {"fails > f 2>&1", "", "fails: no\n"},              // all of what there was: no "incomplete"
        {"fails 2>&1 | grep no > f", "", "fails: no\n"},
        {"fails 2>&1 | rd", "rd: 10 bytes\n", ""},          // it is read, though the first command failed at once
        {"srcno 2>&1 | rd", "rd: 15 bytes\n", ""},
        {"say '2>' \"2>&1\" /dev/null", "<say 2> 2>&1 /dev/null>\n", ""},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]) * 2; i++) {
        const unsigned k = i / 2;
        const bool script = i % 2;
        if (script && (strstr(t[k].line, "nosuch") || strstr(t[k].line, "bothjob > f") || strstr(t[k].line, "needadmin") || strstr(t[k].line, "/gone") || strstr(t[k].line, "/nocard") ||
                       (!strstr(t[k].line, "||") && (strstr(t[k].line, "fails") || strstr(t[k].line, "srcno")))))
            continue;                       // what the script says of a line that failed, or can't run
        tee_fails(TEE_OK);
        start_alice();
        tee_path[0] = '\0';
        memcpy(tee_card, "was\n", 5);
        tee_len = strstr(t[k].line, "2>>") ? 4 : 0;
        if (script) {
            ff_reset();
            ff_put("/x.sh", t[k].line);
            type("sh x.sh\r");
        } else {
            feed(t[k].line);
            type("\r");
        }
        idle(20);
        char want[400];
        snprintf(want, sizeof(want), "%s\n%s", script ? "sh x.sh" : t[k].line, t[k].shown);
        tee_card[tee_len] = '\0';
        const char *at = strstr(fake.out, want);
        const bool ok = at && !strncmp(at + strlen(want), "alice@", 6) && !strcmp(tee_card, t[k].file);
        if (!ok)
            fprintf(stderr, "  %s%s\n    file: %s\n    shown: %s\n", script ? "script: " : "", t[k].line, tee_card, fake.out);
        CHECK(ok);
        CHECK(!!tee_path[0] == (strstr(t[k].line, " f") != NULL));
        err_clean();
        shell_end(&sh);
    }
}

TEST(a_place_for_messages_is_checked_before_anything_runs) {
    static const struct { const char *line, *why; } t[] = {
        {"say a 2>", "usage: <command> 2> <path>"}, {"say a 2>> | grep x", "usage: <command> 2>> <path>"},
        {"say a 2> f g", "2>: one path"}, {"say a 2>&1 b", "2>&1: the command's words go before it"},
        {"say a 2> f 2>&1", "2>&1: one for the messages"}, {"say a 2>&1 2>&1", "2>&1: one for the messages"},
        {"say a > f 2> f", "the same file as the output's"}, {"say a 2>> /f > f", "the same file as the output's"},
        {"say a | grep x 2> f", "2>: grep has no messages to keep"}, {"say a | more 2> f", "2>: more has no messages"},
        {"say a > f 2>&1 | grep x", ">: only at the end"}, {"say a | more 2>/dev/null > f", "more: only at the end"},
        {"say a > f 2>&1 > g", ">: one in a line"}, {"say a 2>/dev/null b", "2>: one path"},
        {"fg 2>&1", "fg: alone on its line"},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        tee_fails(TEE_OK);
        start_alice();
        tee_path[0] = '\0';
        feed(t[i].line);
        type("\r");
        idle(5);
        if (!strstr(fake.out, t[i].why))
            fprintf(stderr, "  %s: %s\n", t[i].line, fake.out);
        CHECK_HAS(t[i].why);
        CHECK_LACKS("<say a>");
        CHECK(!tee_path[0]);
        err_clean();
        shell_end(&sh);
    }
}

// The file of `2>` fails: that and every message is on the terminal, the command goes on, the line has failed.
TEST(a_file_for_messages_that_fails) {
    for (tee_fail_t how = TEE_NO_OPEN; how <= TEE_NO_CLOSE; how++)
        for (int chain = 0; chain < 2; chain++) {
            start_alice();
            tee_fails(how);
            tee_full_at = how == TEE_FULL ? 7 : 0;
            feed(chain ? "bothjob 2> /f | rdecho || say failed\r" : "bothjob 2> /f || say failed\r");
            idle(20);
            const char *once = strstr(fake.out, tee_says[how]);
            CHECK(once && !strstr(once + 1, tee_says[how]));
            CHECK_HAS("<say failed>\n");
            CHECK(!strstr(fake.out, chain ? "rd: 18" : "out 3\n") == (how == TEE_NO_OPEN));    // it didn't start
            CHECK_LACKS("msg 1\n");
            CHECK(!strstr(fake.out, "msg 2\nout 3\nmsg 3\n") == (how != TEE_FULL || chain));
            CHECK(!strstr(fake.out, "msg 3\n") == (how != TEE_FULL));
            CHECK_LACKS("incomplete");
            tee_fails(TEE_OK);
            err_clean();
            shell_end(&sh);
        }
    // What is said of the output's file is seen, wherever the messages go.
    static const char *const lines[] = {"bothjob > f 2>&1\r", "bothjob > f 2>/dev/null\r"};
    for (int i = 0; i < 2; i++) {
        start_alice();
        tee_fails(TEE_FULL);
        tee_full_at = 7;
        feed(lines[i]);
        idle(20);
        CHECK_HAS("tee: f: card full\n");
        tee_fails(TEE_OK);
        err_clean();
        shell_end(&sh);
    }
}

// More than a pipe holds, all of it messages: said once, not into the pipe again.
TEST(messages_that_overflow_a_pipe) {
    start_alice();
    type("sayerr 40000 2>&1 | rd\r");
    idle(20);
    CHECK_HAS("sayerr: output over 32 KB for a pipe\n");
    err_clean();
    shell_end(&sh);
}

// A command that asks keeps the place of its messages; the question is on the terminal.
TEST(a_question_keeps_the_place_for_messages) {
    enum { ANSWERED, BY_CTRL_C, FG, STOPPED, KILLED, ENDED, PART, CASES };
    for (int how = 0; how < CASES; how++) {
        tee_fails(TEE_OK);
        start_alice();
        feed(how == FG || how == KILLED ? "bothask 2> f &\r" : how == PART ? "bothask 2> f && say b &\r" : "bothask 2> f\r");
        idle(5);
        CHECK(tee_open_now);
        if (how == FG || how == PART)
            type("fg\r");
        idle(2);
        if (how == KILLED)
            type("kill %1\r");
        else if (how == ENDED)
            shell_end(&sh);
        else {
            CHECK_HAS("Really? ");
            feed(how == BY_CTRL_C ? "\x03" : "y\r");
        }
        if (how == STOPPED) {
            shell_poll(&sh);
            type("\x1a");
            type("fg\r");
        }
        idle(20);
        tee_card[tee_len] = '\0';
        const bool all = how == ANSWERED || how == FG || how == STOPPED || how == PART;
        if (strncmp(tee_card, all ? MSGS : "msg 1\n", all ? 18 : 6))
            fprintf(stderr, "  %d: %s\n%s\n", how, tee_card, fake.out);
        CHECK(!strncmp(tee_card, all ? MSGS : "msg 1\n", all ? 18 : 6));
        CHECK_LACKS("msg 1\n");
        CHECK(!all || strstr(fake.out, "out 3\n"));
        CHECK(how != PART || strstr(fake.out, "<say b>\n"));
        err_clean();
        if (how != ENDED)
            shell_end(&sh);
        err_clean();
    }
}

// What the shell refuses before it starts: said on the terminal, and no file is touched, as for `>`.
TEST(a_refused_command_leaves_the_files_for_messages) {
    static const char *const lines[] = {
        "gated > f 2>&1\r", "gated 2> f\r", "gated 2>/dev/null\r", "gated 2>&1 > f\r", "gated > f 2>/dev/null\r",
        "gated 2> f | rd\r", "gated 2>&1 | rd > f\r",
    };
    for (unsigned i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        tee_fails(TEE_OK);
        start_alice();
        tee_path[0] = '\0';
        feed(lines[i]);
        idle(5);
        if (!strstr(fake.out, "gated: "))
            fprintf(stderr, "  %s\n%s\n", lines[i], fake.out);
        CHECK_HAS("gated: ");
        CHECK(!tee_path[0]);
        err_clean();
        shell_end(&sh);
    }
}

// Under watch: into its frame where they aren't sent elsewhere, never over it.
TEST(messages_of_a_watched_line) {
    static const struct { const char *line, *frame, *file; } t[] = {
        {"both 2>&1 > f", "msg 1\n", "out 1\n"}, {"both 2>/dev/null", "out 1\n", ""}, {"both 2> f", "out 1\n", "msg 1\n"},
        {"both 2>&1", "out 1\nmsg 1\n", ""}, {"both > /dev/null", "msg 1\n", ""},
        {"nosuch 2>/dev/null", "nosuch: unknown command (try 'help')\n", ""},
    };
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        tee_fails(TEE_OK);
        start_alice();
        tee_card[0] = '\0';
        clear_out();
        char *text;
        size_t len;
        bool failed;
        const char *why = NULL;
        CHECK_EQ(capture(t[i].line, 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
        CHECK(text && len == strlen(t[i].frame) && !memcmp(text, t[i].frame, len));
        heap_release(HEAP_EDIT, text);
        tee_card[tee_len] = '\0';
        CHECK(!strcmp(tee_card, t[i].file));
        CHECK_OUT("");
        err_clean();
        shell_end(&sh);
    }
}

// Ctrl-C and `kill` alike: what the command says as it ends goes where its messages go.
TEST(what_a_stopped_command_says_goes_with_its_messages) {
    for (int i = 0; i < 4; i++) {
        tee_fails(TEE_OK);
        start_alice();
        feed(i == 0 ? "gen 100000 2> f\r" : i == 1 ? "gen 100000 2> f &\r" : i == 2 ? "gen 100000 2>/dev/null\r"
                                                                                  : "gen 100000 2> f | grep zzz\r");
        idle(2);
        feed(i == 1 ? "kill %1\r" : "\x03");
        idle(2);
        tee_card[tee_len] = '\0';
        CHECK_LACKS("gen: stopped");
        CHECK(i == 2 || strstr(tee_card, "gen: stopped"));
        CHECK(!tee_open_now);
        shell_end(&sh);                     // with the output a background job held
        err_clean();
    }
}

// Not a command's messages: ^C, a job's notice, what others say, and the next line's.
TEST(what_the_shell_says_stays_on_the_terminal) {
    tee_fails(TEE_OK);
    start_alice();
    job_steps = 1000;
    type("job 2> f\r");
    idle(2);
    shell_hide_input(&sh);
    shell_eprintf(&sh, "MSG from outside\n");
    shell_show_input(&sh);
    type("\x1a");
    CHECK_HAS("stopped");
    type("fails\rfg\r");
    idle(2);
    type("\x03");
    idle(2);
    CHECK_HAS("MSG from outside\n");
    CHECK_HAS("fails: no\n");
    CHECK_HAS("^C\n");
    CHECK_EQ(tee_len, 0u);
    CHECK_LACKS("incomplete");
    err_clean();
    for (int i = 0; i < SHELL_BG_MAX; i++)  // no room for another: it can't be stopped
        type("job &\r");
    type("job 2>/dev/null\r");
    type("\x1a");
    CHECK_HAS("background jobs already");
    type("\x03");
    for (int i = 0; i < SHELL_BG_MAX; i++) {
        char kill[16];
        snprintf(kill, sizeof(kill), "kill %%%d\r", i + 1);
        feed(kill);
    }
    idle(5);
    type("bothask 2>/dev/null\r");         // a line that is too long for an answer
    for (int i = 0; i < SHELL_LINE_MAX + 10; i++)
        type("x");
    type("\r");
    CHECK_HAS("not used\n");
    type("\x03");
    err_clean();
    // The question is taken back while someone types: the line is over with it.
    type("bothask 2> f\rab");
    CHECK(shell_question_cancel(&sh, both_answer, "taken back"));
    CHECK_HAS("Enter goes on");
    err_clean();
    type("\r");
    type("raw 2> f\r");                    // a program with the screen keeps none
    CHECK(!tee_open_now);
    shell_end(&sh);
    job_steps = 3;
    err_clean();
}

// An operator of sh's that isn't here: nothing of the line runs, wherever it would (words.h).
TEST(a_line_with_an_operator_we_dont_have_runs_nothing) {
    start_alice();
    n_executed = 0;
    type("cp a b & cp c d\r");
    CHECK_HAS("& works only at the end of a line");
    type("cp a b 3>/dev/null\rcp < a\rcp a b; cp c d >&2\r");
    CHECK_EQ(n_executed, 0);
    type("cp 'a;b' 'c&&d'\r");
    CHECK(n_executed == 1 && !strcmp(executed[0], "cp a;b c&&d"));
    clear_out();
    type("rejoin say 'a;b' 'x<y' z\r");        // for watch and cron: quoted again
    CHECK_HAS("\n[say 'a;b' 'x<y' z]\n");
    char *text;
    size_t len;
    bool failed;
    const char *why = NULL;
    CHECK_EQ(capture("cp a b < c", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_GONE);
    CHECK(why && strstr(why, "< isn't supported"));
    script_run(&io_plain, "say a\nsay b && say c < d\n");  // before the script's first line
    CHECK_HAS("sh: x.sh:2: < isn't supported");
    CHECK_LACKS("<say a>");
    shell_end(&sh);
    start_sudo(&io_sudo);                       // before the password
    n_executed = 0;
    type("sudo cp a b 3> c\r");
    CHECK_HAS("the only number that goes before >");
    CHECK_LACKS("password");
    CHECK_EQ(n_executed, 0);
}

// A line starting with '-' may fail; the script goes on, and doesn't fail for it.
TEST(a_dash_line_may_fail) {
    script_run(&io_plain, "-fails\n  -  fails\nsay after\n");
    CHECK_HAS("fails: no\nfails: no\n<say after>\nsos> ");
    CHECK_LACKS("stopped");
    clear_out();
    type("sh x.sh &\r");
    idle(20);
    CHECK_HAS("[1] done: sh x.sh\n");
    shell_end(&sh);
}

// #756: a quoted or escaped '&' at the end of a script's line is a word, as at the prompt; an
// unquoted one is still refused. watch takes it the same way.
TEST(a_quoted_ampersand_is_a_word_in_a_script_and_under_watch) {
    char why[96];
    CHECK(shell_sub_check_as(false, "say '&'", why, sizeof(why)) == NULL);
    CHECK(shell_sub_check_as(false, "say \\&", why, sizeof(why)) == NULL);
    CHECK(shell_sub_check_as(false, "say \"&\"  ", why, sizeof(why)) == NULL);
    CHECK(shell_sub_check_as(false, "say a &", why, sizeof(why)) != NULL);
    CHECK(shell_sub_check_as(false, "say a &  ", why, sizeof(why)) != NULL);
    CHECK(shell_sub_check_as(false, "say a\\ &", why, sizeof(why)) != NULL);  // sh's operator
    CHECK(shell_sub_check_as(false, "kill 104", why, sizeof(why)) == NULL);             // cron's look
    CHECK(shell_sub_check_as(false, "kill '%1'", why, sizeof(why)) != NULL);
    script_run(&io_plain, "kill 104\n");
    CHECK_HAS("<kill 104>\n");
    shell_end(&sh);
    script_run(&io_plain, "say '&'\nsay \\&\n");
    CHECK_HAS("<say &>\n<say &>\n");
    shell_end(&sh);
    start(&io_plain);
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *w;
    CHECK_EQ(capture("say '&'", 4096, &text, &len, &failed, &w), SHELL_CAPTURE_DONE);
    CHECK(text && len == 8 && !memcmp(text, "<say &>\n", 8));
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(capture("say &", 4096, &text, &len, &failed, &w), SHELL_CAPTURE_GONE);
    CHECK(w && strstr(w, "'&'"));
    type("\x11");
    shell_end(&sh);
}

// The whole file is checked first: an error names its line and nothing runs, not even the
// lines before it. The check takes several passes for a long file, before any line runs.
TEST(a_script_is_checked_before_anything_runs) {
    static const struct {
        const char *text, *said;
    } bad[] = {
        {"say a\nsay 'b\n", "sh: x.sh:2: unmatched quote; nothing ran"},
        {"say a\nsay b &\n", "sh: x.sh:2: & runs a line in the background only at the prompt"},
        {"say a\n\nnope x\n", "sh: x.sh:3: nope: unknown command; nothing ran"},
        {"say a\nsay b | more\n", "sh: x.sh:2: more needs the screen: not in a script"},
        {"chat\n", "sh: x.sh:1: chat runs only at the prompt: not in a script"},
        {"jobs\n", "sh: x.sh:1: jobs runs only at the prompt"},
        {"kill %1\n", "sh: x.sh:1: kill %<n> runs only at the prompt: not in a script"},
        {"kill -9 %1\n", "sh: x.sh:1: kill %<n> runs only at the prompt: not in a script"},
        {"kill 12 %1\n", "sh: x.sh:1: kill %<n> runs only at the prompt: not in a script"},
        {"say a\n-\n", "sh: x.sh:2: nothing after -; nothing ran"},
        {"say a\nsay \x1b[2J\n", "sh: x.sh:2: a control character in the line; nothing ran"},
        {"| grep x\n", "sh: x.sh:1: no command before the first | or >"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        script_run(&io_plain, bad[i].text);
        CHECK_HAS(bad[i].said);
        CHECK_EQ(n_executed, 0);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
        shell_end(&sh);
    }
    char text[2048];                    // a line over 256 bytes, and one of 256 exactly
    snprintf(text, sizeof(text), "say a\nsay %.*s\nsay %.*s\n", 252, X100 X100 X100, 253,
             X100 X100 X100);
    script_run(&io_plain, text);
    CHECK_HAS("sh: x.sh:3: line over 256 bytes; nothing ran");
    CHECK_EQ(n_executed, 0);
    shell_end(&sh);
    static char big[SCRIPT_SIZE_MAX + 64];  // over 16 KB
    memset(big, '#', sizeof(big) - 1);
    for (size_t i = 64; i < sizeof(big) - 1; i += 64)
        big[i] = '\n';
    big[sizeof(big) - 1] = '\0';
    script_run(&io_plain, big);
    CHECK_HAS("sh: x.sh: over 16 KB: not run; nothing ran");
    shell_end(&sh);
    // A file of 4 GiB or more is said to be UINT32_MAX bytes (script_fs.c, #758), not
    // its size's low 32 bits (4 GiB + 100 would read as 100): refused too, before a line runs.
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", "say small\n");
    ffile_t *xsh = ff_find("/x.sh");
    CHECK(xsh);
    if (xsh)
        xsh->id.size = UINT32_MAX;
    type("sh x.sh\r");
    idle(60);
    CHECK_HAS("sh: x.sh: over 16 KB: not run; nothing ran");
    CHECK_EQ(n_executed, 0);
    shell_end(&sh);
    char many[4096] = "";                   // 60 lines: four passes of checking first
    for (int i = 0; i < 59; i++)
        strcat(many, "# nothing\n");
    strcat(many, "say last\n");
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", many);
    type("sh x.sh\r");
    idle(2);
    CHECK_EQ(n_executed, 0);
    CHECK(shell_job_running(&sh));
    idle(10);
    CHECK_HAS("<say last>");
    shell_end(&sh);
    start(&io_plain);                   // no such file, and the usage
    ff_reset();
    type("sh y.sh\r");
    idle(2);
    CHECK_HAS("sh: y.sh: no such file; nothing ran");
    type("sh\r");
    CHECK_HAS("usage: sh <file>");
    shell_end(&sh);
}

// Reviewer's point 1: every line has the rights of the shell that runs the script. On a shell
// that isn't the console, a console-only command or word is refused when the file is checked,
// with its line; a command that checks the rights itself refuses at run time and stops it.
TEST(a_script_has_the_rights_of_its_shell) {
    script_run(&io_noterm, "say a\nadmincmd x\n");
    CHECK_HAS("sh: x.sh:2: admincmd: needs root; nothing ran");
    CHECK_EQ(n_executed, 0);
    shell_end(&sh);
    script_run(&io_noterm, "say a\ntimectl sync sntp\n");
    CHECK_HAS("sh: x.sh:2: timectl sync sntp: needs root; nothing ran");
    shell_end(&sh);
    script_run(&io_user, "timectl sync\nneedadmin\nsay never\n"); // not flagged: refused by
    CHECK_HAS("<timectl sync>");                                     // the command itself
    CHECK_HAS("this needs root: log in as root (ssh root@<host>) or use the serial console\n"
              "sh: x.sh:2: needadmin failed; stopped");
    CHECK_LACKS("<say never>");
    shell_end(&sh);
    script_run(&io_admin, "admincmd x\ntimectl sync sntp\nneedadmin\n");  // the console: all run
    CHECK_HAS("<admincmd x>\n");
    CHECK_HAS("<timectl sync sntp>");
    CHECK_HAS("changed");
    CHECK_LACKS("sh: ");
    shell_end(&sh);
}

// Who the shell is (docs/design/users.md §6): the console is root, and over SSH a shell is its
// login's user. A root shell over SSH has root's rights (step 5) except what stays on the console
// (§8.2): what a script may run, what Tab offers, what the prompt shows and what the shell says
// it is follow the user for root's words and the channel for the console's.
static void start_as(const shell_io_t *io, uint16_t uid, const char *user) {
    start(io);
    shell_set_user(&sh, uid, user);
}

static void script_as(const shell_io_t *io, uint16_t uid, const char *user, const char *text) {
    start_as(io, uid, user);
    ff_reset();
    ff_put("/x.sh", text);
    job_steps = 3;
    job_partial = false;
    job_ask_step = 0;
    type("sh x.sh\r");
    idle(60);
}

TEST(a_shell_knows_its_user_and_where_it_is) {
    char p[SHELL_PROMPT_MAX];
    start(&io_admin);
    CHECK_EQ(sh.login_uid, SHELL_UID_ROOT);               // the console is root
    CHECK(!strcmp(sh.login_user, "root"));
    CHECK(shell_is_root(&sh) && shell_is_console(&sh));
    CHECK_EQ(shell_rights(&sh), SHELL_ROOT | SHELL_CONSOLE);
    CHECK(!strcmp(shell_prompt(&sh, p), "root@sos# "));
    shell_end(&sh);
    start(&io_noterm);                              // any other channel: nobody, until told
    CHECK_EQ(sh.login_uid, SHELL_UID_NOBODY);
    CHECK(sh.login_user[0] == '\0');
    CHECK(!shell_is_root(&sh) && !shell_is_console(&sh) && shell_rights(&sh) == 0);
    CHECK(!strcmp(shell_prompt(&sh, p), "sos> "));
    shell_end(&sh);
    start_as(&io_noterm, 0, "root");                // root over SSH: root, not the console
    CHECK(shell_is_root(&sh) && !shell_is_console(&sh));
    CHECK_EQ(shell_rights(&sh), SHELL_ROOT);
    CHECK(!strcmp(shell_prompt(&sh, p), "root@sos# "));
    shell_end(&sh);
    start_as(&io_noterm, 1000, "alice");            // an ordinary user over SSH
    CHECK(!shell_is_root(&sh) && !shell_is_console(&sh) && shell_rights(&sh) == 0);
    CHECK(!strcmp(shell_prompt(&sh, p), "alice@sos> "));
    shell_end(&sh);
    start_as(&io_admin, 1000, "alice");             // an ordinary user on the console's channel
    CHECK(!shell_is_root(&sh) && shell_is_console(&sh));
    CHECK_EQ(shell_rights(&sh), SHELL_CONSOLE);
    CHECK(!strcmp(shell_prompt(&sh, p), "alice@sos> "));
    shell_end(&sh);
    start_as(&io_noterm, 1000, "a-name-that-is-far-too-long-for-the-field");
    CHECK_EQ(strlen(sh.login_user), SHELL_USER_MAX);      // cut, terminated
    shell_end(&sh);
}

// The prompt on the wire: the user and the hostname, then `# ` for root on either channel and
// `> ` for everyone else. The line editor counts its columns, whatever its length.
TEST(the_prompt_names_the_user_and_the_host) {
    static const struct {
        const shell_io_t *io;
        uint16_t uid;
        const char *user, *host, *prompt;
    } cases[] = {
        {&io_admin, 0, "root", "sos", "root@sos# "},
        {&io_noterm, 0, "root", "sos", "root@sos# "},
        {&io_noterm, 1000, "alice", "sos", "alice@sos> "},
        {&io_admin, 1000, "alice", "Lab-2", "alice@Lab-2> "},
        {&io_noterm, SHELL_UID_NOBODY, "", "sos", "sos> "},
        {&io_noterm, 1000, "a234567890123456", "h2345678901234567890123456789012",
         "a234567890123456@h2345678901234567890123456789012> "},   // the longest of both
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        strcpy(stub_settings.hostname, cases[i].host);
        start_as(cases[i].io, cases[i].uid, cases[i].user);
        clear_out();
        type("\r");                                // an empty line: the prompt again
        char want[SHELL_PROMPT_MAX + 1];
        snprintf(want, sizeof(want), "\n%s", cases[i].prompt);
        CHECK_HAS(want);
        CHECK_EQ(sh.shown.prompt_cols, (unsigned)strlen(cases[i].prompt));
        shell_end(&sh);
    }
    strcpy(stub_settings.hostname, CONFIG_DEFAULT_HOSTNAME);
}

// A prompt wider than the terminal, idle after a command: erased whole around a log line or a
// message, and drawn once again (also when it ends exactly at the margin).
TEST(a_prompt_over_several_rows_is_erased_whole) {
    static const unsigned widths[] = {10, 13, 14, 20, 26, 27, 80};
    const char *want = "alice@a-longer-hostname> ";         // 25 columns; then 26: at a margin
    for (unsigned h = 0; h < 2; h++) {
        strcpy(stub_settings.hostname, h ? "a-longer-hostname2" : "a-longer-hostname");
        want = h ? "alice@a-longer-hostname2> " : want;
        for (unsigned i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
            start_as(&io_crlf, 1000, "alice");
            fake_cols = (int)widths[i];
            clear_out();
            type("\r");
            shell_hide_input(&sh);
            shell_show_input(&sh);
            vt_init(&vt_shell, widths[i]);
            vt_feed(&vt_shell, fake.out, fake.out_len);
            vt_init(&vt_ref, widths[i]);
            vt_feed(&vt_ref, "\r\n", 2);
            vt_feed(&vt_ref, want, strlen(want));
            CHECK(!vt_shell.broken && vt_same_screen(&vt_shell, &vt_ref));
            shell_end(&sh);
        }
    }
    strcpy(stub_settings.hostname, CONFIG_DEFAULT_HOSTNAME);
}

// `hostname set`, here or in another session: the next prompt has the new name, and a line typed
// at the old one is still edited at the old one's width.
TEST(a_new_hostname_is_in_the_next_prompt) {
    start_as(&io_plain, 1000, "alice");
    type("\rab");
    strcpy(stub_settings.hostname, "kitchen");
    clear_out();
    type("c");
    CHECK_EQ(sh.shown.prompt_cols, (unsigned)strlen("alice@sos> "));
    CHECK_OUT("c");
    type("\x15\r");
    CHECK_HAS("\nalice@kitchen> ");
    CHECK_EQ(sh.shown.prompt_cols, (unsigned)strlen("alice@kitchen> "));
    shell_end(&sh);
    strcpy(stub_settings.hostname, CONFIG_DEFAULT_HOSTNAME);
}

// The same script as each kind of shell. The channel's rights (the console's) and the user's
// (root's) are separate: root over SSH runs root's words and is refused the console's.
TEST(a_script_runs_what_the_users_rights_allow) {
    static const struct {
        const char *line, *root_refusal, *user_refusal;
    } gated[] = {
        {"admincmd x", NULL, "sh: x.sh:2: admincmd: needs root; nothing ran"},
        {"timectl sync sntp", NULL, "sh: x.sh:2: timectl sync sntp: needs root; nothing ran"},
        {"consolecmd x", "sh: x.sh:2: consolecmd: only on the serial console; nothing ran",
         "sh: x.sh:2: consolecmd: only on the serial console; nothing ran"},
    };
    for (unsigned i = 0; i < sizeof(gated) / sizeof(gated[0]); i++) {
        char text[96];
        snprintf(text, sizeof(text), "say a\n%s\n", gated[i].line);
        script_as(&io_noterm, 0, "root", text);             // root over SSH
        if (gated[i].root_refusal) {
            CHECK_HAS(gated[i].root_refusal);
            CHECK_EQ(n_executed, 0);
        } else {
            CHECK_LACKS("sh: ");
            CHECK_HAS(gated[i].line);
        }
        shell_end(&sh);
        script_as(&io_noterm, 1000, "alice", text);         // an ordinary user
        CHECK_HAS(gated[i].user_refusal);
        CHECK_EQ(n_executed, 0);
        shell_end(&sh);
        script_as(&io_admin, 0, "root", text);              // the console runs it
        CHECK_LACKS("only on the serial console");
        CHECK_LACKS("needs root");
        CHECK_HAS(gated[i].line);
        shell_end(&sh);
        script_as(&io_admin, 1000, "alice", text);          // a user on the console's channel
        if (!strncmp(gated[i].line, "consolecmd", 10)) {
            CHECK_LACKS("sh: ");
        } else {
            CHECK_HAS(gated[i].user_refusal);
        }
        shell_end(&sh);
    }
    // What a command checks itself at run time, with the helpers the real ones use.
    script_as(&io_noterm, 0, "root", "needadmin\nneedconsole\nsay never\n");
    CHECK_HAS("changed");
    CHECK_HAS("this works only on the serial console (not over SSH, root or not)");
    shell_end(&sh);
}

// The dispatch's own gate (shell_dispatch(), users.md §8): a command, or a subcommand word typed
// after it, flagged SHELL_ROOT or SHELL_CONSOLE is refused to a shell without that right before
// its body runs. A table of the three kinds of word, run as the three actors: the console, root
// over SSH and an ordinary user.
static const char *cant_save;
const char *settings_may_save(void) { return cant_save; }
static void dispatch_body(shell_t *s, int argc, char **argv) {
    shell_printf(s, "<ran");
    for (int i = 0; i < argc; i++)
        shell_printf(s, " %s", argv[i]);
    shell_printf(s, ">\n");
}
static const shell_word_t dispatch_sub[] = {
    {"read", NULL, 0}, {"change", NULL, SHELL_ROOT}, {"wipe", NULL, SHELL_CONSOLE},
    {"deep", (const shell_word_t[]){{"more", NULL, SHELL_ROOT}, {NULL, NULL, 0}}, 0},
    {"add", NULL, SHELL_ROOT | SHELL_SAVES},
    {NULL, NULL, 0}};
static const shell_cmd_t dispatch_cmds[] = {
    {"savec", NULL, dispatch_body, NULL, SHELL_SAVES},
    {"anyc", NULL, dispatch_body, dispatch_sub, 0},
    {"rootc", NULL, dispatch_body, NULL, SHELL_ROOT},
    {"consolec", NULL, dispatch_body, NULL, SHELL_CONSOLE},
    {NULL, NULL, NULL, NULL, 0}};
static const shell_cmd_t *const dispatch_tables[] = {dispatch_cmds, NULL};

// A word flagged SHELL_SAVES: refused with the reason while nothing can be saved, and only then;
// a shell without the right to it hears about that instead.
TEST(the_dispatch_refuses_what_could_not_be_saved) {
    static const struct {
        const char *line, *says;
    } rows[] = {{"anyc add bob", "anyc add: on trial"}, {"savec x", "savec: on trial"},
                {"anyc read", "<ran anyc read>"}, {"anyc change", "<ran anyc change>"}};
    for (unsigned i = 0; i < 2 * sizeof(rows) / sizeof(rows[0]); i++) {
        cant_save = i % 2 ? NULL : "on trial";
        start_as(&io_admin, 0, "root");
        clear_out();
        char text[48], *argv[8];
        snprintf(text, sizeof(text), "%s", rows[i / 2].line);
        int argc = 0;
        for (char *w = strtok(text, " "); w && argc < 7; w = strtok(NULL, " "))
            argv[argc++] = w;
        argv[argc] = NULL;
        CHECK(shell_dispatch(&sh, dispatch_tables, argc, argv));
        CHECK_HAS(cant_save ? rows[i / 2].says : "<ran");
        if (cant_save && i / 2 < 2)
            CHECK_LACKS("<ran");
        shell_end(&sh);
    }
    cant_save = "on trial";
    start_as(&io_noterm, 1000, "alice");
    clear_out();
    char a[] = "anyc", b[] = "add", *argv[] = {a, b, NULL};
    CHECK(shell_dispatch(&sh, dispatch_tables, 2, argv));
    CHECK_HAS("needs root");
    CHECK_LACKS("on trial");
    shell_end(&sh);
    cant_save = NULL;
}

TEST(the_dispatch_refuses_a_word_the_shell_has_no_right_to) {
    static const struct {
        const char *line;
        bool console, root_ssh, user;          // who runs it
    } rows[] = {
        {"anyc", true, true, true},         {"anyc read", true, true, true},
        {"anyc change", true, true, false}, {"anyc wipe", true, false, false},
        {"anyc deep more", true, true, false}, {"anyc deep", true, true, true},
        {"rootc", true, true, false},       {"rootc x y", true, true, false},
        {"consolec", true, false, false},
    };
    static const struct {
        const shell_io_t *io;
        uint16_t uid;
        const char *user;
    } actors[] = {{&io_admin, 0, "root"}, {&io_noterm, 0, "root"}, {&io_noterm, 1000, "alice"}};
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++)
        for (unsigned a = 0; a < 3; a++) {
            start_as(actors[a].io, actors[a].uid, actors[a].user);
            clear_out();
            char text[48], *argv[8];
            snprintf(text, sizeof(text), "%s", rows[i].line);
            int argc = 0;
            for (char *w = strtok(text, " "); w && argc < 7; w = strtok(NULL, " "))
                argv[argc++] = w;
            argv[argc] = NULL;
            CHECK(shell_dispatch(&sh, dispatch_tables, argc, argv));
            bool allowed = a == 0 ? rows[i].console : a == 1 ? rows[i].root_ssh : rows[i].user;
            char ran[64];
            snprintf(ran, sizeof(ran), "<ran %s", argv[0]);
            if (allowed) {
                CHECK_HAS(ran);
                CHECK_LACKS("needs root");
                CHECK_LACKS("only on the serial console");
            } else {
                CHECK_LACKS("<ran");
                CHECK_HAS(a == 2 && strstr(rows[i].line, "wipe") == NULL &&
                          strcmp(rows[i].line, "consolec")
                              ? "needs root: log in as root"
                              : "only on the serial console");
            }
            shell_end(&sh);
        }
    start_as(&io_admin, 0, "root");
    char nosuch[] = "nosuch", *none[] = {nosuch, NULL};
    CHECK(!shell_dispatch(&sh, dispatch_tables, 1, none));      // no such command: false
    shell_end(&sh);
}

TEST(tab_follows_the_users_rights_and_the_channels) {
    // setup is the console's (SHELL_CONSOLE): never offered over SSH, root or not.
    // `timectl sync sntp` is root's (SHELL_ROOT): offered to root on either channel, to nobody else.
    static const struct {
        const shell_io_t *io;
        uint16_t uid;
        const char *user;
        bool setup, sntp;
    } cases[] = {
        {&io_noterm, 0, "root", false, true},
        {&io_noterm, 1000, "alice", false, false},
        {&io_admin, 0, "root", true, true},
        {&io_admin, 1000, "alice", true, false},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        start_as(cases[i].io, cases[i].uid, cases[i].user);
        type("se\t");
        CHECK_EQ(line_is("setup "), cases[i].setup);
        shell_end(&sh);
        start_as(cases[i].io, cases[i].uid, cases[i].user);
        type("timectl sync \t");
        CHECK_EQ(line_is("timectl sync sntp "), cases[i].sntp);
        if (!cases[i].sntp)
            CHECK(line_is("timectl sync "));
        shell_end(&sh);
    }
}

// Each part of a file's identity stops a running script when it alone changes.
TEST(any_part_of_a_scripts_identity_stops_it) {
    for (int part = 0; part < 9; part++) {
        start(&io_noterm);
        ff_reset();
        ff_put("/x.sh", "job\nsay b\n");
        job_steps = 5;
        type("sh x.sh\r");
        idle(3);
        script_id_t *id = &ff_find("/x.sh")->id;
        switch (part) {
        case 1: id->card++; break;
        case 2: id->ino++; break;
        case 3: id->gen++; break;
        case 4: id->size++; break;
        case 5: id->mtime++; break;
        case 6: id->mtime_nsec++; break;
        case 7: id->owner++; break;
        case 8: id->mode++; break;
        }
        idle(10);
        if (part) {
            CHECK_HAS("the script changed while running");
            CHECK_LACKS("<say");
        } else {
            CHECK_LACKS("the script changed while running");
        }
        shell_end(&sh);
    }
}

// Reviewer's point 2: the file is read a line at a time (no file held between lines); a file
// saved again while it runs stops it, and a line changed at the same size and date is checked
// again before it runs: an unchecked line never runs.
TEST(a_script_changed_while_running_stops) {
    start(&io_noterm);
    ff_reset();
    ff_put("/x.sh", "job\nsay b\n");
    job_steps = 5;
    type("sh x.sh\r");
    idle(3);
    CHECK(job_calls >= 1 && job_calls < 5);     // the job runs: line 2 not read yet
    ff_put("/x.sh", "job\nsay c\n");            // saved again
    idle(10);
    CHECK_HAS("sh: x.sh: the script changed while running; stopped at line 2");
    CHECK_LACKS("<say");
    shell_end(&sh);
    start(&io_noterm);
    ff_reset();
    const char *checked = "job\nsay b\n", *swapped = "job\nsetup\n";
    CHECK_EQ(strlen(checked), strlen(swapped));
    ff_put("/x.sh", checked);
    type("sh x.sh\r");
    idle(3);
    ff_write("/x.sh", swapped, strlen(swapped), true);  // same identity, another line 2
    idle(10);
    CHECK_HAS("sh: x.sh:2: the script changed while running; stopped");
    CHECK_LACKS("<setup>");
    shell_end(&sh);
    start(&io_plain);                           // one read a line while running, none held
    ff_reset();
    ff_put("/x.sh", "say a\n# c\nsay b\n");
    type("sh x.sh\r");
    idle(10);
    CHECK_EQ(ff_reads, 4 + 4);                  // check: 3 lines and the end; run: the same
    CHECK(ff_read_sh == &sh);                   // read as the shell it runs in (files_cred())
    shell_end(&sh);
}

// Reviewer's point 3: scripts run scripts, four deep at most; one that runs itself stops there,
// and each level stops naming its line.
TEST(scripts_nest_four_deep_at_most) {
    start(&io_plain);
    ff_reset();
    ff_put("/a.sh", "say a\nsh b.sh\nsay a2\n");
    ff_put("/b.sh", "say b\nsh c.sh\n");
    ff_put("/c.sh", "say c\nsh d.sh\n");
    ff_put("/d.sh", "say d\n");
    type("sh a.sh\r");
    idle(80);
    CHECK_HAS("<say a>\n<say b>\n<say c>\n<say d>\n<say a2>\nsos> ");
    CHECK_LACKS("sh: ");
    clear_out();
    ff_put("/d.sh", "say d\nsh e.sh\n");        // a fifth
    ff_put("/e.sh", "say e\n");
    type("sh a.sh\r");
    idle(80);
    CHECK_HAS("sh: e.sh: scripts run scripts 4 deep at most\nsh: d.sh:2: sh failed; stopped\n"
              "sh: c.sh:2: sh failed; stopped\nsh: b.sh:2: sh failed; stopped\n"
              "sh: a.sh:2: sh failed; stopped\nsos> ");
    CHECK_LACKS("<say e>");
    CHECK_LACKS("<say a2>");
    clear_out();
    ff_put("/self.sh", "say again\nsh self.sh\n");
    type("sh self.sh\r");
    idle(80);
    CHECK_EQ(count_in_out("<say again>"), 4);
    CHECK_HAS("sh: self.sh: scripts run scripts 4 deep at most\n");
    CHECK_EQ(count_in_out("sh: self.sh:2: sh failed; stopped\n"), 4);
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    shell_end(&sh);
}

// Reviewer's point 4: Ctrl-C ends the running line's job, then the script, with the line; so
// does `kill` for `sh x &`, and the script's status is failed.
TEST(ctrl_c_and_kill_stop_a_script_at_its_line) {
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", "say a\n\njob\nsay b\n");
    job_steps = 1000;
    type("sh x.sh\r");
    idle(4);
    CHECK(job_calls > 0);
    type("\x03");
    CHECK_EQ(job_cancels, 1);
    CHECK_HAS("^C\nsh: x.sh:3: stopped (Ctrl-C)\nsos> ");
    CHECK_LACKS("<say b>");
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    clear_out();
    type("sh x.sh &\r");
    idle(6);
    CHECK(job_calls > 0);
    type("kill %1\r");
    idle(3);
    CHECK_EQ(job_cancels, 1);
    CHECK_HAS("[1] killed: sh x.sh\n");
    CHECK_HAS("sh: x.sh:3: stopped (killed)\n");
    CHECK_LACKS("<say b>");
    CHECK_EQ(bg_used(&sh), 0);
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    shell_end(&sh);
    start(&io_plain);                           // during the check: nothing ran
    ff_reset();
    char many[2048] = "";
    for (int i = 0; i < 60; i++)
        strcat(many, "say x\n");
    ff_put("/x.sh", many);
    type("sh x.sh\r");
    type("\x03");
    CHECK_HAS("sh: x.sh: stopped (Ctrl-C); nothing ran\n");
    CHECK_EQ(n_executed, 0);
    shell_end(&sh);
}

// A line that asks a question stops the script, in the foreground or the background: the
// question is dropped (its owner hears it cancelled) and what is typed meanwhile isn't its
// answer; a full-screen program the tables don't flag is stopped the same way.
TEST(a_question_or_the_screen_stops_a_script) {
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", "ask\nsay b\n");
    type("sh x.sh\ryes\r");                     // "yes" typed ahead: a command afterwards
    idle(10);
    CHECK_HAS("before the question\nanswered <(cancelled)>\n"
              "sh: x.sh:1: ask asks a question; stopped\nsos> yes\n<yes>\n");
    CHECK_LACKS("<say b>");
    CHECK(sh.ask.fn == NULL);
    clear_out();
    ff_put("/x.sh", "asksecret\nsay b\n");      // a password question: dropped the same way
    type("sh x.sh\r");
    idle(10);
    CHECK_HAS("answered <(cancelled)>\nsh: x.sh:1: asksecret asks a question; stopped\n");
    CHECK(sh.ask.fn == NULL && !sh.ask.secret);
    clear_out();
    ff_put("/x.sh", "ask\nsay b\n");
    type("sh x.sh &\r");
    idle(10);
    CHECK_HAS("[1] failed: sh x.sh\n");
    CHECK_HAS("sh: x.sh:1: ask asks a question; stopped\n");
    CHECK_LACKS("'fg %1'");                     // not stopped for fg: the script ended
    CHECK_EQ(bg_used(&sh), 0);
    clear_out();
    ff_put("/x.sh", "raw\nsay b\n");
    type("sh x.sh\r");
    idle(10);
    CHECK_EQ(raw_cancels, 1);
    CHECK_HAS("sh: x.sh:1: raw needs the screen; stopped\n");
    CHECK_LACKS("<say b>");
    CHECK(!shell_raw_mode(&sh));
    shell_end(&sh);
}

// Output goes where the script's goes: `> file`, `| grep`, `| more`; messages stay on the
// terminal (or the pager's text). A line has no terminal: no control sequences, output piped.
TEST(a_script_output_goes_where_sh_output_goes) {
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", "say one\nsay two | grep two\njob\nfails\n");
    job_steps = 2;
    type("sh x.sh > out.txt\r");
    idle(20);
    CHECK(!strcmp(tee_card, "<say one>\n<say two>\nstep 1\nstep 2\n"));
    CHECK_HAS("fails: no\nsh: x.sh:4: fails failed; stopped\n");
    CHECK_LACKS("<say");
    clear_out();
    ff_put("/x.sh", "say one\nsay two\njob\n");
    type("sh x.sh | grep two\r");
    idle(20);
    CHECK_HAS("<say two>\nsos> ");
    CHECK_LACKS("<say one>");
    CHECK_LACKS("step");
    clear_out();
    gp_reset();
    type("sh x.sh | more\r");                  // the pager starts on the first output
    idle(20);
    CHECK_EQ(gp.starts, 1);
    CHECK(gp.last == SHELL_FED_DONE);
    CHECK(!strcmp(gp.shown, "<say one>\n<say two>\nstep 1\nstep 2\n"));
    type("q");
    idle(2);
    clear_out();
    ff_put("/x.sh", "ctl\nprobe\n");
    piped_seen = -1;
    type("sh x.sh\r");
    idle(10);
    CHECK_OUT("sh x.sh\nx\nsos> ");             // no "\r\x1b[K"
    CHECK_EQ(piped_seen, 1);
    shell_end(&sh);
}

// A program's line whose output goes through: to where the program's goes, in a directory of its own, once for each line.
TEST(a_programs_line_goes_through) {
    const shell_t *owner;
    start(&io_plain);
    ff_reset();
    type("through say hello\r");
    idle(3);
    CHECK_HAS("through say hello\n<say hello>\nsos> ");
    clear_out();
    type("through -k 'chdir /docs; pwdx'\r");
    idle(5);
    CHECK_HAS("cwd /docs\n<say second>\n");
    CHECK(!strcmp(sh.cwd, "/"));                    // the shell hasn't moved
    clear_out();
    type("through -k 'chdir /docs'\r");            // ... nor the next line
    idle(5);
    CHECK_HAS("<say second>\n");
    // Steps, a pipe in the line, and one around it; a file.
    clear_out();
    job_steps = 2;
    type("through 'job; say a b | grep a'\r");
    idle(20);
    CHECK_HAS("step 1\nstep 2\n<say a b>\n");
    clear_out();
    type("through 'say a; say b' | grep b\r");
    idle(20);
    CHECK_HAS("<say b>\n");
    CHECK_LACKS("<say a>");
    clear_out();
    tee_card[0] = '\0';
    type("through 'say a; fails' > out.txt\r");       // its messages are the terminal's
    idle(20);
    CHECK(!strcmp(tee_card, "<say a>\n"));
    CHECK_HAS("fails: no\n");
    CHECK_HAS("through: failed\n");
    // A line goes by its last part; what can't run is refused before any of it does.
    clear_out();
    type("through 'fails; say on'\r");
    idle(5);
    CHECK_HAS("fails: no\n<say on>\nsos> ");
    static const struct { const char *line, *says; } bad[] = {
        {"say no; nosuch", "nosuch"}, {"say no; job &", "only at the prompt"}, {"say no; fg", "only at the prompt"}, {"say no; sudo who", "sudo"},
        {"ask", "through: asks"}, {"raw", "through: screen"}, {"through say no", "can't have a program run another"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); i++) {
        char line[96];
        snprintf(line, sizeof(line), "through '%s'\r", bad[i].line);
        clear_out();
        type_n(line, strlen(line));
        idle(10);
        CHECK_HAS(bad[i].says);
        CHECK_LACKS("<say no>");
        CHECK(!sh.ask.fn && !shell_raw_mode(&sh) && !shell_busy(&sh));
    }
    // From a script, and with a script that comes back to one.
    clear_out();
    ff_put("/x.sh", "through job\nthrough sh y.sh\nsay no\n");
    ff_put("/y.sh", "through say deep\n");
    type("sh x.sh\r");
    idle(40);
    CHECK_HAS("step 1\nstep 2\n");
    CHECK_HAS("can't have a program run another");
    CHECK_LACKS("<say no>");
    CHECK_LACKS("<say deep>");
    // Too deep: as scripts that run scripts.
    clear_out();
    ff_put("/d1.sh", "sh d2.sh\n");
    ff_put("/d2.sh", "sh d3.sh\n");
    ff_put("/d3.sh", "sh d4.sh\n");
    ff_put("/d4.sh", "through say deep\n");
    type("sh d1.sh\r");
    idle(40);
    CHECK_HAS("too many scripts running scripts");
    CHECK_LACKS("<say deep>");
    // Ctrl-C.
    clear_out();
    job_steps = 1000;
    type("through 'chdir /docs; job'\r");
    idle(10);
    CHECK(list_cwd_nth(0, &owner) && owner == &sh);
    type("\x03");
    idle(3);
    CHECK(list_cwd_nth(0, &owner) == NULL && !shell_busy(&sh) && !strcmp(sh.cwd, "/"));
    // In the background, while the prompt goes on; rm knows its directory, which is its own.
    clear_out();
    job_steps = 8;
    type("through 'chdir /docs; job' &\r");
    idle(3);
    const char *at = list_cwd_nth(0, &owner);
    CHECK(at && !strcmp(at, "/docs") && owner == &sh);
    type("pwdx\r");
    CHECK_HAS("cwd /\n");
    idle(40);
    CHECK(list_cwd_nth(0, &owner) == NULL);
    shell_end(&sh);
}

// Root at the serial console: a program's line has root's rights, and never that console's, in whatever shape.
TEST(a_line_that_goes_through_hasnt_the_consoles_rights) {
    start(&io_admin);
    ff_reset();
    ff_put("/s", "needconsole\n");
    static const char *const lines[] = {"needconsole", "quiet; needconsole", "fails || needconsole", "quiet; consolecmd", "sh /s",
                                        "needconsole | head 3"};
    for (size_t i = 0; i < sizeof(lines) / sizeof(*lines); i++) {
        char line[96];
        snprintf(line, sizeof(line), "through '%s'\r", lines[i]);
        clear_out();
        type_n(line, strlen(line));
        idle(10);
        CHECK_HAS("only on the serial console");
        CHECK_LACKS("<consolecmd>");
        CHECK(shell_is_console(&sh) && shell_rights(&sh) == (SHELL_ROOT | SHELL_CONSOLE));
    }
    clear_out();
    type("through 'needadmin; say root'\r");
    idle(5);
    CHECK_HAS("<say root>");
    CHECK_LACKS("needs root");
    shell_end(&sh);
}

// Within the minute that the password is remembered: no such line runs as root, asks, or begins the minute again. Under sudo it is root's.
TEST(a_line_that_goes_through_cant_sudo) {
    static const char *const card[] = {"/sudo", NULL};
    static const char *const lines[] = {"sudo who", "\\\"sudo\\\" who", "who; sudo who", "fails || sudo who", "who | sudo who", "sud* who", "sh /s"};
    start_remembered();
    ff_reset();
    ff_write("/s", "sudo who\n", 9, false);
    stub_glob_fs_set(card);
    const uint64_t until = sh.sudo_until_us;
    const int begun = sc_begun;
    CHECK(until);
    for (size_t i = 0; i < sizeof(lines) / sizeof(*lines); i++) {
        char line[96];
        snprintf(line, sizeof(line), "through \"%s\"\r", lines[i]);
        memset(acted, 0, sizeof(acted));
        fake_now_us += 1000;
        clear_out();
        type_n(line, strlen(line));
        idle(10);
        CHECK(!strchr(acted, 'r'));
        CHECK_LACKS("who: root");
        CHECK(!sh.root_line && !sh.ask.fn && !shell_any_elevated(&sh));
        CHECK(sh.sudo_until_us == until && sc_begun == begun);
    }
    stub_glob_fs_set(NULL);
    clear_out();
    type("sudo through who\r");
    idle(10);
    CHECK_HAS("who: root 0");
    CHECK_ALICES();
    shell_end(&sh);
}

// `watch 'through ...'`: what its line gives, and what is said of it, is the watching program's, and the screen hears nothing.
TEST(a_line_goes_through_inside_a_captured_one) {
    start(&io_plain);
    type("raw\r");
    clear_out();
    CHECK_EQ(program_line("through 'say in; fails'"), SHELL_CAPTURE_DONE);
    CHECK(strstr(pl_text, "<say in>\n") && strstr(pl_text, "fails: no\n") && strstr(pl_text, "through: failed\n"));
    CHECK_EQ(program_line("through 'say in | nofilter'"), SHELL_CAPTURE_DONE);
    CHECK(strstr(pl_text, "nofilter") && !strstr(pl_text, "<say in>"));
    CHECK_OUT("");
    type("\x11");
    shell_end(&sh);
}

// A script has its own working directory, the caller's to start with: its `cd` stays its own.
TEST(a_script_has_its_own_working_directory) {
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", "chdir /docs\npwdx\njob\npwdx\n");
    job_steps = 4;
    type("sh x.sh &\r");
    idle(2);
    type("pwdx\r");                             // the prompt's, while the script runs
    CHECK_HAS("cwd /\n");
    // ... and the script's is told to rm -r's check (#784), by script_cwd_nth().
    const shell_t *owner = NULL;
    const char *cwd = script_cwd_nth(0, &owner);
    CHECK(cwd && !strcmp(cwd, "/docs"));
    CHECK(owner == &sh);
    CHECK(script_cwd_nth(1, &owner) == NULL);
    idle(20);
    CHECK(script_cwd_nth(0, &owner) == NULL);   // it ended
    CHECK_HAS("cwd /docs\nstep 1\nstep 2\nstep 3\nstep 4\ncwd /docs\n");
    CHECK(!strcmp(sh.cwd, "/"));
    shell_end(&sh);
}

// A message from outside the line while a script's line runs (a log line, chat) goes to the
// terminal, not where the script's output goes, and draws no prompt in the middle of the script.
TEST(a_message_during_a_script_line_is_the_terminal_s) {
    start(&io_plain);
    ff_reset();
    ff_put("/x.sh", "msgjob\nmsgnow\nsay b\n");
    type("sh x.sh > out.txt\r");
    idle(10);
    CHECK_OUT("sh x.sh > out.txt\nMSG from outside\nMSG from outside\nsos> ");
    CHECK(!strcmp(tee_card, "own\nown\n<say b>\n"));
    clear_out();
    type("sh x.sh\r");
    idle(10);
    CHECK_OUT("sh x.sh\nMSG from outside\nown\nMSG from outside\nown\n<say b>\nsos> ");
    shell_end(&sh);
}

// A failed line leaves nothing behind for the next: a job started after it and sent to the
// background with Ctrl-Z ends "done" (the Reviewer's finding 1 on #740).
TEST(a_failed_line_does_not_fail_the_next_job) {
    start(&io_plain);
    type("fails\r");
    job_steps = 4;
    job_partial = false;
    job_ask_step = 0;
    type("job\r");
    type("\x1a");
    clear_out();
    type("bg\r");
    idle(20);
    CHECK_HAS("[1] done: job\n");
    CHECK_LACKS("failed");
    shell_end(&sh);
}

// A script's line that takes the big-job slot holds it as the script's own line (#685 with
// #719): a refusal names the script's job, through Ctrl-Z and `bg` too, and the slot is free once
// the line ends, or when the script is killed.
TEST(a_script_line_holding_the_big_job_slot_is_the_script_s) {
    start(&io_plain);
    ff_reset();
    ff_put("/b.sh", "bigj 20\nsay after\n");
    type("sh /b.sh &\r");
    idle(2);
    CHECK(bigjob_running() != NULL);
    clear_out();
    type("bigj 3\r");
    CHECK_HAS("busy: bigj is running in job 1\n");
    idle(30);
    CHECK_HAS("[1] done: sh /b.sh");
    CHECK(bigjob_running() == NULL);
    // In the foreground, stopped with Ctrl-Z and sent on with bg.
    type("sh /b.sh\r");
    idle(2);
    type("\x1a");
    CHECK(bigjob_running() != NULL);
    clear_out();
    type("bigj 3\r");
    CHECK_HAS("busy: bigj is running in job 1\n");
    type("bg\r");
    clear_out();
    type("bigj 3\r");
    CHECK_HAS("busy: bigj is running in job 1\n");
    idle(30);
    CHECK_HAS("after");
    CHECK(bigjob_running() == NULL);
    // Killed while its line holds the slot.
    type("sh /b.sh &\r");
    idle(2);
    CHECK(bigjob_running() != NULL);
    type("kill %1\r");
    idle(4);
    CHECK(bigjob_running() == NULL);
    clear_out();
    type("bigj 2\r");
    idle(4);
    CHECK_LACKS("busy");
    shell_end(&sh);
}

// --- time <line> (#1001) ----------------------------------------------------------------------

// The line runs as typed without the word, and when it ends, one line on stderr says how long
// it took: from the start to the prompt, a job's steps included.
TEST(time_reports_how_long_a_line_took) {
    start(&io_plain);
    fake_now_us = 5000000;
    type("time quiet\r");                      // no job: it ends at once
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "quiet"));
    CHECK_HAS("time: 0.000 s\ncpu:  0.000 s\nheap: 0 KB at most\nsos> ");
    clear_out();
    job_steps = 3;
    job_partial = false;
    type("time job\r");
    fake_now_us += 1234567;                     // the clock moves while it runs
    idle(5);
    CHECK_HAS("step 3\ntime: 1.234 s\ncpu:  0.000 s\nheap: 0 KB at most\nsos> ");
    CHECK_EQ(count_in_out("time: "), 1);
    clear_out();
    for (int i = 0; i < 5; i++) {               // the line of its program's memory, after the others
        job_steps = 3;
        type("time job\r");
        meter_memory(sh.job.meter, &(meter_memory_t){.name = "mail", .most = 1300001, .given = 4 << 20, .heap = i < 2 ? 1200000 : 0,
                                                     .blocks = i ? 0 : 1100000, .stack = i < 2 ? 9000 : 0, .at_least = i == 1,
                                                     .refused = i == 3 ? (5u << 20) + 1 : i == 4 ? UINT32_MAX : 0});
        idle(5);
    }
    CHECK_HAS("heap: 0 KB at most\nmem:  mail 1270 of 4096 KB at most (heap 1172, 1075 in use, stack 9)\nsos> ");
    CHECK_HAS("heap: 0 KB at most\nmem:  mail 1270 of 4096 KB at most (heap 1172, stack at least 9)\nsos> ");
    CHECK_HAS("heap: 0 KB at most\nmem:  mail 1270 of 4096 KB at most\nsos> ");
    CHECK_HAS("mem:  mail 1270 of 4096 KB at most, refused at 5121 KB\nsos> ");
    CHECK_HAS("mem:  mail 1270 of 4096 KB at most, refused more than a program can have\nsos> ");
    clear_out();
    fake_now_us += 75012000;
    type("time job\r");
    fake_now_us += 75012000;                    // past a minute: still seconds
    idle(5);
    CHECK_HAS("time: 75.012 s\n");
    shell_end(&sh);
}

// How it ended: failed, stopped by Ctrl-C; nothing for a line that didn't run.
TEST(time_says_how_the_line_ended) {
    start(&io_plain);
    type("time fails\r");
    CHECK_HAS("fails: no\ntime: 0.000 s (failed)\n");
    clear_out();
    job_steps = 100;
    type("time job\r");
    idle(2);
    fake_now_us += 2500000;
    type("\x03");
    CHECK_HAS("^C\n");
    CHECK_HAS("time: 2.500 s (stopped by Ctrl-C)\ncpu:  0.000 s\nheap: 0 KB at most\nsos> ");
    clear_out();
    type("time nosuch\r");                     // nothing ran: nothing timed
    CHECK_HAS("nosuch: unknown command");
    CHECK_LACKS("time: ");
    clear_out();
    type("time ask\r");                        // a question: the line ends with its answer
    CHECK_LACKS("time: ");
    fake_now_us += 1000;
    type("yes\r");
    CHECK_HAS("time: 0.001 s\n");
    clear_out();
    type("time ask\r");
    type("\x03");                               // Ctrl-C at its question
    CHECK_HAS("(stopped by Ctrl-C)");
    shell_end(&sh);
}

// The time line is the terminal's: not down a pipe, and with `| more` after the pager.
TEST(time_line_goes_to_the_terminal) {
    start(&io_plain);
    job_steps = 3;
    job_partial = false;
    type("time job | rdecho\r");
    idle(6);
    CHECK_HAS("time: 0.000 s\n");
    CHECK_EQ(count_in_out("time: "), 1);
    shell_end(&sh);
}

// `time` alone or quoted isn't the prefix: the command (its usage); `time time x` and a line
// with no command after it are refused. A word that only becomes "time" isn't the prefix either.
TEST(time_is_only_the_unquoted_first_word) {
    start(&io_plain);
    type("time\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "time"));
    CHECK_LACKS("time: ");
    start(&io_plain);
    type("'time' quiet\r");
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "time quiet"));      // the handler, with its argument
    CHECK_LACKS("time: ");
    start(&io_plain);
    type("\"time\" quiet\r");
    CHECK(!strcmp(executed[0], "time quiet"));
    CHECK_LACKS("time: ");
    start(&io_plain);
    type("ti\\me quiet\r");
    CHECK(!strcmp(executed[0], "time quiet"));
    CHECK_LACKS("time: ");
    start(&io_plain);
    type("time time quiet\r");
    CHECK_HAS("usage: time <command line>\n");
    CHECK_EQ(n_executed, 0);
    type("time | rdecho\r");
    CHECK_EQ(count_in_out("usage: time <command line>\n"), 2);
    CHECK_EQ(n_executed, 0);
    shell_end(&sh);
}

// The prefix never changes who may run what: the command sees the same words, so it refuses as
// it does bare, and the line failed. Then the one time line, which is true of it.
TEST(time_keeps_the_commands_rights) {
    start(&io_user);
    type("needadmin\r");
    CHECK_HAS("(ssh root@<host>) or use the serial console\nsos> ");
    clear_out();
    type("time needadmin\r");                  // the same command runs, and refuses
    CHECK_HAS("(ssh root@<host>) or use the serial console\ntime: 0.000 s "
              "(failed)\ncpu:  0.000 s\nheap: 0 KB at most\nsos> ");
    CHECK_EQ(count_in_out("serial console"), 1);
    CHECK_LACKS("changed\n" "time");
    shell_end(&sh);
    // A script checks the command that would run: `time` isn't one there.
    script_run(&io_noterm, "time admincmd x\n");
    CHECK_HAS("time works only at the prompt, not in a script");
    CHECK_EQ(n_executed, 0);
    shell_end(&sh);
    // The locked console refuses it as any line.
    start(&io_admin);
    no_tables = true;
    type("time quiet\r");
    CHECK_HAS("locked: time quiet\n");
    CHECK_EQ(n_executed, 0);
    CHECK_LACKS("time: ");
    shell_end(&sh);
}

// In the background the time goes with the job's notice; Ctrl-Z and fg keep one clock, the
// time stopped included.
TEST(time_through_background_and_ctrl_z) {
    start(&io_plain);
    job_steps = 4;
    job_partial = false;
    fake_now_us = 1000000;
    type("time job &\r");
    CHECK_HAS("[1] time job\n");
    CHECK_LACKS("time: ");
    fake_now_us += 3000000;
    idle(20);
    CHECK_HAS("[1] done: time job\ntime: 3.000 s\n");
    CHECK_EQ(count_in_out("time: "), 1);
    clear_out();
    job_steps = 100;
    type("time job\r");
    idle(2);
    type("\x1a");                              // Ctrl-Z
    CHECK_HAS("[1] stopped: time job\n");
    CHECK_LACKS("time: ");
    fake_now_us += 60000000;                    // a minute stopped
    clear_out();
    job_steps = 0;                              // ends at its next step
    type("fg\r");
    idle(5);
    CHECK_HAS("time: 60.000 s\n");
    CHECK_EQ(count_in_out("time: "), 1);
    clear_out();
    job_steps = 100;
    type("time job &\r");
    fake_now_us += 500000;
    type("kill %1\r");
    idle(5);
    CHECK_HAS("time: 0.500 s (killed)\n");
    shell_end(&sh);
}

// A dropped connection detaches the shell (ssh-detach.md): the line goes on timing there, and
// its time line is in what the next attach replays, once.
static const shell_io_t io_gone = {         // a detached SSH shell's channel
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .crlf = true,
    .columns = no_terminal, .detached = true,
};
TEST(time_goes_on_while_detached) {
    start(&io_crlf);
    job_steps = 100;
    job_partial = false;
    fake_now_us = 1000000;
    type("time job\r");
    idle(2);
    shell_rebind(&sh, &io_gone, &fake);         // the connection drops
    fake_now_us += 20000000;
    job_steps = 0;                              // ends at its next step, while detached
    idle(5);
    CHECK_HAS("time: 20.000 s\r\n");
    shell_rebind(&sh, &io_crlf, &fake);         // attached again
    shell_attached(&sh);
    idle(2);
    CHECK_EQ(count_in_out("time: "), 1);
    shell_end(&sh);
}

// The processor time (#1014) is what the line's own steps took: not the time between them, nor
// another line's. Every way a line can end gives its meter back.
TEST(time_counts_the_lines_own_steps) {
    start(&io_plain);
    job_steps = 3;
    job_partial = false;
    job_step_us = 20000;
    type("time job\r");
    fake_now_us += 1000000;                     // elsewhere on the board
    idle(5);
    CHECK_HAS("cpu:  0.060 s\nheap: 0 KB at most\nsos> ");          // three steps
    CHECK_EQ(meter_in_use(), 0);
    clear_out();
    type("job\r");                              // a line without `time`: as before
    idle(5);
    CHECK_LACKS("cpu: ");
    clear_out();
    type("time job | rdecho\r");                // a pipe: one figure for the line
    idle(8);
    CHECK_EQ(count_in_out("cpu:  0.060 s\n"), 1);
    clear_out();
    type("time job &\r");                       // with the notice; a line meanwhile isn't in it
    type("quiet\r");
    idle(20);
    CHECK_HAS("done: time job\ntime: ");
    CHECK_HAS("cpu:  0.060 s\n");
    CHECK_EQ(meter_in_use(), 0);
    clear_out();
    job_core1_ms = 950;
    type("time job\r");
    idle(5);
    CHECK_HAS("cpu:  0.060 s, core 1 0.950 s\n");
    clear_out();
    job_core1_ms = 9;                           // shorter than a sample: never "0.000"
    type("time job\r");
    idle(5);
    CHECK_HAS(", core 1 under 0.010 s\n");
    shell_end(&sh);
}

// The traffic lines (#1015) come after the processor time, in this order, only when there was any,
// in KB rounded up.
TEST(time_shows_the_lines_traffic) {
    start(&io_plain);
    job_steps = 3;
    job_partial = false;
    job_sectors = 1;
    type("time job\r");
    card_sectors += 1000;                       // somebody else's
    idle(5);
    CHECK_HAS("cpu:  0.000 s\ncard: 2 KB read, 2 KB written\nheap: 0 KB at most\nsos> ");
    clear_out();
    job_bytes = 1024;
    type("time job\r");
    idle(5);
    CHECK_HAS("cpu:  0.000 s\ncard: 2 KB read, 2 KB written\nnet:  3 KB in, 0 KB out\nheap: 0 KB at most\nsos> ");
    clear_out();
    job_sectors = 0;
    job_bytes = 1;
    type("time job\r");
    idle(5);
    CHECK_LACKS("card: ");
    CHECK_HAS("net:  1 KB in, 0 KB out\n");
    shell_end(&sh);
}

// The meter goes with the line (Ctrl-Z, fg, a dropped connection) and back to the table however
// the line ends: killed while it waits, its question taken, the notice never seen, the shell gone.
TEST(time_gives_its_meter_back) {
    start(&io_plain);
    job_partial = false;
    job_step_us = 10000;
    CHECK_EQ(meter_in_use(), 0);
    job_steps = 100;
    type("time job\r");
    idle(1);
    type("\x1a");
    CHECK_EQ(meter_in_use(), 1);                // stopped: it keeps its meter
    job_steps = 0;
    type("fg\r");
    idle(5);
    CHECK_HAS("cpu:  0.");
    CHECK_EQ(meter_in_use(), 0);
    static const char *const stopped[] = {"job\r", "time job\r", "ask &\r", "time ask &\r"};
    for (int i = 0; i < 4; i++) {               // `time fg`: its own meter goes as the job's comes
        job_steps = 100;
        feed(stopped[i]);
        feed(i < 2 ? "\x1a" : "");
        idle(3);
        job_steps = 0;
        type("time fg\r");
        feed(i < 2 ? "" : "yes\r");
        idle(5);
        CHECK_EQ(meter_in_use(), 0);
    }
    job_steps = 100;
    type("time job\r");
    type("\x03");
    CHECK_EQ(meter_in_use(), 0);
    type("time job\r");
    type("\x1a");
    type("kill %1\r");                          // killed while stopped
    idle(5);
    CHECK_EQ(meter_in_use(), 0);
    type("time nosuch\r");
    type("time nosuch &\r");
    idle(3);
    CHECK_EQ(meter_in_use(), 0);
    type("time ask\r");
    CHECK_EQ(meter_in_use(), 1);
    CHECK(shell_question_cancel(&sh, fake_answer, "console took over 'ask'"));
    CHECK_EQ(meter_in_use(), 0);
    type("time ask &\r");                       // its question waits in the entry, and is taken
    idle(3);
    CHECK_EQ(meter_in_use(), 1);
    CHECK(shell_question_cancel(&sh, fake_answer, "console took over 'ask'"));
    idle(5);
    CHECK_EQ(meter_in_use(), 0);
    type("time job\r");                         // the shell ends: in the foreground,
    shell_end(&sh);
    CHECK_EQ(meter_in_use(), 0);
    start(&io_plain);
    job_steps = 100;
    type("time job &\r");                       // in the background,
    shell_end(&sh);
    CHECK_EQ(meter_in_use(), 0);
    start(&io_plain);
    job_steps = 100;
    type("time job &\r");
    type("job\r");
    job_steps = 0;
    idle(1);                                    // over, its notice perhaps not shown,
    shell_end(&sh);
    CHECK_EQ(meter_in_use(), 0);
    start(&io_crlf);
    job_steps = 100;
    type("time job\r");
    shell_rebind(&sh, &io_gone, &fake);         // and detached, never attached again
    idle(2);
    CHECK_EQ(meter_in_use(), 1);
    shell_end(&sh);
    CHECK_EQ(meter_in_use(), 0);
}

// With every meter taken the line runs, and shows its elapsed time only.
TEST(time_without_a_meter) {
    start(&io_plain);
    meter_id_t held[METERS];
    for (int i = 0; i < METERS; i++)
        held[i] = meter_take();
    type("time quiet\r");
    CHECK_HAS("time: 0.000 s\nsos> ");
    for (int i = 0; i < METERS; i++)
        meter_drop(&held[i]);
    shell_end(&sh);
}

// The prefix goes before globbing (#970): the command after it expands its patterns as it does
// bare, the file form included.
TEST(time_keeps_the_commands_wildcards) {
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    type("time cat /logs/*/*.log\r");
    CHECK(!strcmp(executed[0], "cat /logs/old/y.log"));
    CHECK_HAS("time: 0.000 s\n");
    clear_out();
    type("time grep o *.log | wc\r");
    CHECK(!strcmp(executed[1], FILEFORM_CAT " grep B.log a.log"));
    CHECK_HAS("6 6 62\ntime: 0.000 s\ncpu:  0.000 s\nheap: 1 KB at most\nsos> ");
    shell_end(&sh);
}

// Tab after `time` completes a command, then that command's words.
TEST(time_tab_completes_the_command) {
    start(&io_plain);
    type("time hostn\t");
    CHECK(line_is("time hostname "));
    start(&io_plain);
    type("time timectl sy\t");
    CHECK(line_is("time timectl sync "));
    start(&io_plain);
    type("time time \t\t");                    // only once
    CHECK_LACKS("hostname");
    shell_end(&sh);
}

// --- a line that lost bytes is refused (#1067) ----------------------------------------------

// Over ssh -T (no terminal): the 700-byte mkdir that once ran cut (it made 22 directories and a
// "m") runs nothing, and no bell goes out.
TEST(an_over_long_line_runs_nothing_without_a_terminal) {
    char line[800];
    size_t len = (size_t)snprintf(line, sizeof(line), "mkdir");
    for (int i = 1; i <= 64; i++)
        len += (size_t)snprintf(line + len, sizeof(line) - len, " /t1053/m%02d", i);
    len += (size_t)snprintf(line + len, sizeof(line) - len, "\rquiet\r");
    start(&io_noterm);
    type_n(line, len);
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "quiet"));            // the next line runs
    CHECK_HAS("line over 256 bytes; not run\r\n");
    CHECK_LACKS("\a");
    shell_end(&sh);
}

// An answer that lost bytes isn't used: the question is cancelled as Ctrl-C would, never asked
// again (the next piped line would be taken for it), and nothing of it is shown.
TEST(an_over_long_answer_cancels_the_question) {
    char in[400];
    memset(in, 'k', 300);
    memcpy(in + 300, "\rquiet\r", 7);
    start(&io_noterm);
    type("asksecret\r");
    fake_answer_cancels = 0;
    type_n(in, 307);
    CHECK_HAS("answer over 256 bytes; not used\r\nanswered <(cancelled)>\r\n");
    CHECK_EQ(fake_answer_cancels, 1);
    CHECK_LACKS("kkkk");
    CHECK_EQ(n_executed, 2);
    CHECK(!strcmp(executed[1], "quiet"));            // a command, not an answer
    shell_end(&sh);
}

// Typed ahead while a job runs, `ahead` full: the rest is dropped, whole lines with it. When the
// job ends, the lines before the loss run, the loss is said once, the line open at the loss is
// refused whatever completes it, and the lines after it run.
TEST(input_lost_while_a_job_ran_is_said_and_its_line_refused) {
    char first[SHELL_LINE_MAX];
    memcpy(first, "ok1\r", 4);
    memset(first + 4, 'y', sizeof(first) - 4);       // the open line: its start
    start(&io_noterm);
    job_steps = 100;
    job_partial = false;
    type("job\r");
    type_n(first, sizeof(first));                    // fills `ahead` exactly
    feed("zz\rlost1\rlost2\r");                      // dropped: two whole lines among it
    job_steps = 0;
    idle(3);
    CHECK_HAS("input over 256 bytes while a job ran; some lost\r\n");
    CHECK_EQ(n_executed, 2);
    CHECK(!strcmp(executed[1], "ok1"));
    type("end\rok3\r");
    CHECK_HAS("line over 256 bytes; not run\r\n");
    CHECK_EQ(n_executed, 3);
    CHECK(!strcmp(executed[2], "ok3"));
    CHECK_LACKS("lost1");
    CHECK_EQ(count_in_out("some lost"), 1);
    shell_end(&sh);
}

// The loss falls just after a newline: the next line is the one refused, and only it.
TEST(input_lost_after_a_newline_refuses_only_the_next_line) {
    char first[SHELL_LINE_MAX];
    memcpy(first, "ok1\r", 4);
    memset(first + 4, 'p', sizeof(first) - 5);
    first[sizeof(first) - 1] = '\r';                 // a whole (unknown) command, then the loss
    start(&io_noterm);
    job_steps = 100;
    job_partial = false;
    type("job\r");
    type_n(first, sizeof(first));
    feed("lost\r");
    job_steps = 0;
    idle(3);
    CHECK_HAS("some lost");
    type("ok3\rok4\r");
    CHECK_EQ(count_in_out("not run"), 1);
    CHECK(!strcmp(executed[n_executed - 1], "ok4"));
    CHECK_LACKS("ok3: ");
    shell_end(&sh);
}

// The job drops what was typed ahead, a loss with it, and a little is typed after that: only this
// is left when the job ends, and nothing is said of the loss.
TEST(input_dropped_by_the_job_takes_its_loss_along) {
    char first[SHELL_LINE_MAX];
    memset(first, 'y', sizeof(first));
    start(&io_noterm);
    job_steps = 100;
    job_partial = false;
    type("job\r");
    type_n(first, sizeof(first));
    feed("zz\r");
    idle(1);
    job_drop_step = job_calls + 1;
    idle(1);
    job_drop_step = 0;
    CHECK_EQ(sh.ahead.len, 0);
    CHECK(!sh.ahead.lost);
    feed("o");
    idle(1);
    CHECK_EQ(sh.ahead.len, 1);
    job_steps = 0;
    idle(3);
    CHECK_LACKS("some lost");
    CHECK_LACKS("yyy");
    type("k3\r");
    CHECK_EQ(n_executed, 2);
    CHECK(!strcmp(executed[1], "ok3"));
    shell_end(&sh);
}

// A line before the loss starts another job: the loss waits with the rest, and is said when that
// job ends, not before.
TEST(input_lost_waits_for_a_job_started_before_it) {
    char first[SHELL_LINE_MAX];
    memcpy(first, "job\r", 4);
    memset(first + 4, 'y', sizeof(first) - 4);
    start(&io_noterm);
    job_steps = 100;
    job_partial = false;
    type("job\r");
    type_n(first, sizeof(first));
    feed("zz\r");
    job_steps = 1000;                                // the second one runs on
    job_calls = 1000;                                // the first ends at its next step
    idle(2);
    CHECK_EQ(n_executed, 2);                         // job, job
    CHECK_LACKS("some lost");
    job_steps = 0;
    idle(3);
    CHECK_HAS("input over 256 bytes while a job ran; some lost\r\n");
    type("end\rok3\r");
    CHECK_EQ(count_in_out("not run"), 1);
    CHECK(!strcmp(executed[n_executed - 1], "ok3"));
    shell_end(&sh);
}

// A line before the loss asks a question that takes nothing typed before it: the loss went with the rest, and the
// answer is whole.
TEST(input_lost_is_no_part_of_a_fresh_answer) {
    char first[SHELL_LINE_MAX];
    memcpy(first, "askfresh\r", 9);
    memset(first + 9, 'y', sizeof(first) - 9);
    start(&io_noterm);
    job_steps = 100;
    job_partial = false;
    type("job\r");
    type_n(first, sizeof(first));
    feed("zz\r");
    job_steps = 0;
    idle(3);
    CHECK(sh.ask.fn != NULL);
    fake_now_us += 100000;
    type("pw\r");
    CHECK_HAS("answered <pw>");
    CHECK_LACKS("not used");
    shell_end(&sh);
}

// At a terminal: Ctrl-U back to the start, or Ctrl-C, and the line is whole again.
TEST(an_emptied_line_is_whole_again) {
    char in[SHELL_LINE_MAX + 10];
    memset(in, 'x', sizeof(in));
    start(&io_plain);
    type_n(in, sizeof(in));
    type("\x15" "quiet\r");                          // Ctrl-U
    CHECK_EQ(n_executed, 1);
    type_n(in, sizeof(in));
    type("\x03" "quiet\r");
    CHECK_EQ(n_executed, 2);
    CHECK_LACKS("not run");
    shell_end(&sh);
}

#ifdef SOS_SHELL_PSRAM
// --- over a PSRAM pool (test_shell_line_psram; psram.md §7 phase 3, #1162) ---------------------
//
// Every case above runs again over a pool (those about SRAM's reserve fill it first). Then, for
// `| more`'s capture, watch's, a chain's ring and the glob list: that each lands in the pool (and
// grows there), that a full pool sends it to SRAM, counted as a fallback, and that a block the
// pool can't grow gives the message a full SRAM gives, without moving to SRAM.

static void fresh_pool(void) {
    psheap_reset_for_test();
    CHECK(psheap_init(region, POOL));
}

// 400 lines of 100 bytes: past the pager's 32 KB, so the capture grew from its first 2 KB.
TEST(the_capture_for_more_lands_and_grows_in_the_pool) {
    start(&io_plain);
    paged_calls = 0;
    size_t fb = heap_bulk_fallbacks();
    type("big | more\r");
    CHECK_EQ(paged_calls, 1);
    CHECK_EQ(paged_pool, HEAP_POOL_PSRAM);
    CHECK(paged_len > SHELL_PIPE_MAX);
    CHECK(strstr(paged_text, "[output cut here: the pager takes 32 KB at most]") != NULL);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(a_full_pool_sends_the_capture_for_more_to_sram) {
    start(&io_plain);
    fill_pool_but(0);
    paged_calls = 0;
    size_t fb = heap_bulk_fallbacks();
    type("big | more\r");
    CHECK_EQ(paged_calls, 1);
    CHECK_EQ(paged_pool, HEAP_POOL_SRAM);
    CHECK(strstr(paged_text, "[output cut here: the pager takes 32 KB at most]") != NULL);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    drain();
}

// Room in the pool for the first 2 KB, not for more: the text is cut with the note a full SRAM
// gives, and nothing moves to SRAM, which has plenty (psram.md §4.2).
TEST(a_capture_the_pool_cant_grow_is_cut_as_in_sram) {
    start(&io_plain);
    fill_pool_but(3 * 1024);
    paged_calls = 0;
    size_t fb = heap_bulk_fallbacks();
    type("big | more\r");
    CHECK_EQ(paged_calls, 1);
    CHECK_EQ(paged_pool, HEAP_POOL_PSRAM);
    CHECK(paged_len < 4096);
    CHECK(strstr(paged_text, "[out of memory: the output is cut here]") != NULL);
    CHECK(!strncmp(paged_text, "line   0:", 9));
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    drain();
}

// watch's capture: in the pool, or in SRAM when the pool is full.
TEST(the_watch_capture_lands_in_the_pool) {
    start(&io_plain);
    char *text;
    size_t len;
    bool failed;
    const char *why;
    size_t fb = heap_bulk_fallbacks();
    CHECK_EQ(capture("cmd x", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(len == 8 && !memcmp(text, "<cmd x>\n", 8));
    CHECK_EQ(heap_pool_of(text), HEAP_POOL_PSRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    heap_release(HEAP_EDIT, text);
    fill_pool_but(0);
    CHECK_EQ(capture("cmd x", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(len == 8 && !memcmp(text, "<cmd x>\n", 8));
    CHECK_EQ(heap_pool_of(text), HEAP_POOL_SRAM);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    drain();
}

// A chain's ring: sync writes 9,000 bytes at once, so the ring grows past its 4 KB, in the pool;
// only the chain's own state is in SRAM.
TEST(a_chain_ring_lands_and_grows_in_the_pool) {
    start(&io_plain);
    rd_len = 0;
    size_t fb = heap_bulk_fallbacks();
    type("sync 9000 | rd\r");
    CHECK(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM) >= 9000);
    run_out(50);
    CHECK_EQ(rd_len, 9000);
    CHECK(pattern_ok(rd_got, rd_len));
    CHECK_OUT("sync 9000 | rd\nrd: 9000 bytes\nsos> ");
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

TEST(a_full_pool_sends_a_chain_ring_to_sram) {
    start(&io_plain);
    fill_pool_but(0);
    rd_len = 0;
    size_t fb = heap_bulk_fallbacks();
    type("sync 9000 | rd\r");
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
    run_out(50);
    CHECK_EQ(rd_len, 9000);
    CHECK_OUT("sync 9000 | rd\nrd: 9000 bytes\nsos> ");
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    drain();
}

// Room for the ring, not for its growth: the writer fails as at the 32 KB limit, with the same
// message, and nothing moves to SRAM.
TEST(a_chain_ring_the_pool_cant_grow_fails_the_writer) {
    start(&io_plain);
    fill_pool_but(4096 + 2048);
    rd_len = 0;
    size_t fb = heap_bulk_fallbacks();
    type("sync 9000 | rd\r");
    run_out(50);
    CHECK_OUT("sync 9000 | rd\nsync: output over 32 KB for a pipe\nsos> ");
    CHECK_EQ(rd_len, 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    drain();
}

// The glob list: in the pool while the line's job runs; in SRAM when the pool is full.
TEST(the_glob_list_lands_in_the_pool) {
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    size_t fb = heap_bulk_fallbacks();
    job_steps = 1000;
    job_silent = 1000;
    type("jobg *.log\r");
    CHECK(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM) > 0);
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_SRAM), 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    shell_end(&sh);
    shell_forget(&sh);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    fill_pool_but(0);
    type("jobg *.log\r");
    CHECK_EQ(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_PSRAM), 0);
    CHECK(heap_tag_used_in(HEAP_EDIT, HEAP_POOL_SRAM) > 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb + 1);
    shell_end(&sh);
    shell_forget(&sh);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    job_steps = job_silent = 0;
    drain();
}

// Room in the pool for the first block, not to grow it: the message a full SRAM gives.
TEST(a_glob_list_the_pool_cant_grow_is_refused_as_in_sram) {
    static char names[256][64];
    static const char *card[257];
    card[0] = "/big/";
    for (int i = 1; i < 256; i++) {
        snprintf(names[i], sizeof(names[i]), "/big/%04d", i);
        card[i] = names[i];
    }
    card[256] = NULL;
    start(&io_plain);
    stub_glob_fs_set(card);
    fill_pool_but(2000);
    size_t fb = heap_bulk_fallbacks();
    type("cat /big/*\r");
    CHECK_OUT("cat /big/*\nnot enough free memory to expand /big/*\nsos> ");
    CHECK_EQ(n_executed, 0);
    CHECK_EQ(heap_bulk_fallbacks(), fb);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    drain();
}

#define OVER_THE_POOL fresh_pool();
#define POOL_CASES                                                                          \
    RUN(the_capture_for_more_lands_and_grows_in_the_pool);                                  \
    RUN(a_full_pool_sends_the_capture_for_more_to_sram);                                    \
    RUN(a_capture_the_pool_cant_grow_is_cut_as_in_sram);                                    \
    RUN(the_watch_capture_lands_in_the_pool);                                               \
    RUN(a_chain_ring_lands_and_grows_in_the_pool);                                          \
    RUN(a_full_pool_sends_a_chain_ring_to_sram);                                            \
    RUN(a_chain_ring_the_pool_cant_grow_fails_the_writer);                                  \
    RUN(the_glob_list_lands_in_the_pool);                                                   \
    RUN(a_glob_list_the_pool_cant_grow_is_refused_as_in_sram);
#else
#define OVER_THE_POOL
#define POOL_CASES
#endif

// --- running a script by its name (docs/design/run-by-name.md §3, §4) -------------------------

static void bn_as(const char *user, uint16_t uid, const char *cwd) {
    start(&io_plain);
    shell_set_user(&sh, uid, user);
    snprintf(sh.cwd, sizeof(sh.cwd), "%s", cwd);
}

TEST(words_in_quotes_reach_a_program_by_its_name) {
    bn_as("alice", 1000, "/home/alice");
    type("bn-kit a \"b c\" 'd  e' ''\r");
    CHECK_HAS("native-out\n");
    CHECK_LACKS("unknown command");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|a|b c|d  e|"));   // quoting survives: words
    CHECK_EQ(bn_looks, 1);
    CHECK(!strcmp(bn_word, "bn-kit") && bn_nwords == 4);
    CHECK_EQ(n_executed, 0);
}

TEST(a_native_program_runs_by_its_name_as_native_with_the_words) {
    bn_as("alice", 1000, "/home/alice");
    type("pn-prog -c \"b c\" '' x.c\r");               // its options are its own: after the path
    CHECK_HAS("native-out\n");
    CHECK_LACKS("unknown command");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/pn-prog|-c|b c||x.c"));
    CHECK(bn_named[0] && !sh.by_name);                  // files/maystart.h: for this one call
    type("native /var/bin/pn-prog\r");
    CHECK(bn_ran_n == 2 && !bn_named[1]);
    type("/var/bin/pn-prog\r");                         // its path as the first word is a name, too
    CHECK(bn_ran_n == 3 && bn_named[2] && !sh.by_name);
    type("bn-sh\r");
    CHECK(bn_ran_n == 4 && !bn_named[3]);
    bn_ran_n = 1;
    clear_out();
    type("say hi | pn-prog | grep rd\r");               // reads a pipe, with a filter after it
    idle(8);
    CHECK_EQ(bn_ran_n, 2);
    CHECK_HAS("rd: 9 bytes\n");
    CHECK(!piped_now());
    clear_out();
    type("pn-prog q > /out\r");
    CHECK(!strcmp(tee_card, "native-out\n"));
    type("pn-prog z &\r");
    idle(3);
    CHECK(!strcmp(bn_ran[3], "native|/var/bin/pn-prog|z"));
    clear_out();
    type("time pn-prog\r");
    CHECK_HAS("native-out\n");
    CHECK_HAS("time: ");
    CHECK_LACKS("(failed)");
    CHECK_EQ(bn_ran_n, 5);
    bn_tab = true;                                      // Tab: its name, then file names, after a `|` too
    clear_out();
    type("pn-p\t");
    CHECK(line_is("pn-prog "));
    type("\x15" "say hi | pn-p\t");
    CHECK(line_is("say hi | pn-prog "));
}

TEST(a_shell_script_runs_by_its_name_as_sh_and_takes_no_words) {
    bn_as("alice", 1000, "/home/alice");
    type("bn-sh\r");
    CHECK_HAS("sh-out\n");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "sh|/var/bin/bn-sh"));
    clear_out();
    type("bn-sh x\r");
    CHECK_HAS("bn-sh: a shell script takes no words\n");
    CHECK_EQ(bn_ran_n, 1);                              // nothing more ran
}

TEST(a_full_line_of_words_reaches_a_program_by_its_name) {
    bn_as("alice", 1000, "/home/alice");
    char line[128] = "tools/bn-x";
    for (int i = 1; i < SHELL_WORDS_MAX; i++)
        strcat(line, " w");
    strcat(line, "\r");
    type(line);                                         // and the runner's one before them
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strncmp(bn_ran[0], "native|/home/alice/tools/bn-x|w", 31));
    CHECK_EQ(strlen(bn_ran[0]), 29 + 2 * (SHELL_WORDS_MAX - 1));
}

TEST(another_interpreter_is_refused_with_its_line) {
    bn_as("alice", 1000, "/home/alice");
    type("bn-env a\r");
    CHECK_HAS("bn-env: unknown interpreter '/usr/bin/env lua'\n");
    CHECK_LACKS("unknown command");
    clear_out();
    type("bn-badopt\r");
    CHECK_HAS("bn-badopt: unknown interpreter '/sys/bin/lua -x'\n");
    CHECK_EQ(bn_ran_n, 0);
    CHECK(!piped_now());
}

TEST(a_user_looks_in_their_bin_then_var_bin_root_in_var_bin_only) {
    bn_as("alice", 1000, "/home/alice");
    type("bn-mine\r");                                  // alice's own, a program; /var/bin's is a shell script
    CHECK(!strcmp(bn_ran[0], "native|/home/alice/bin/bn-mine"));
    type("bn-bobs\r");                                  // bob's bin isn't searched
    CHECK_HAS("bn-bobs: unknown command (try 'help')\n");
    type("bn-dir\r");                                   // a directory is passed over
    CHECK(!strcmp(bn_ran[1], "native|/var/bin/bn-dir"));
    // Root's shell: /var/bin alone, and its own home isn't looked in.
    bn_as("root", 0, "/home/alice");
    type("bn-mine\r");
    CHECK(!strcmp(bn_ran[0], "sh|/var/bin/bn-mine"));
    type("bn-hid\r");
    CHECK_HAS("bn-hid: unknown command (try 'help')\n");
    // A shell with no user.
    bn_as("", SHELL_UID_NOBODY, "/");
    type("bn-mine\r");
    CHECK(!strcmp(bn_ran[0], "sh|/var/bin/bn-mine"));
    type("bn-hid\r");
    CHECK_HAS("bn-hid: unknown command (try 'help')\n");
}

TEST(a_word_with_a_slash_names_a_file_from_the_working_directory) {
    bn_as("alice", 1000, "/home/alice");
    type("./bn-here 1\r");
    CHECK(!strcmp(bn_ran[0], "native|/home/alice/bn-here|1"));
    clear_out();
    type("/var/bin/bn-sh\r");
    CHECK(!strcmp(bn_ran[1], "sh|/var/bin/bn-sh"));
    clear_out();
    type("./missing\r");
    CHECK_HAS("./missing: unknown command (try 'help')\n");
    // Not the working directory for a name.
    clear_out();
    type("bn-cwd\r");
    CHECK_HAS("bn-cwd: unknown command (try 'help')\n");
}

TEST(a_built_in_command_never_looks_for_a_file) {
    bn_as("alice", 1000, "/home/alice");
    type("ls\r");                                       // /home/alice/bin/ls exists: not asked
    CHECK_EQ(bn_looks, 0);
    CHECK_EQ(bn_touched, 0);
    CHECK_EQ(n_executed, 1);
    CHECK_EQ(bn_ran_n, 0);
}

TEST(a_word_that_is_no_name_leaves_the_card_alone) {
    bn_as("alice", 1000, "/home/alice");
    type("-x\r");
    CHECK_HAS("-x: unknown command (try 'help')\n");
    type(".hidden\r");
    CHECK_HAS(".hidden: unknown command (try 'help')\n");
    type("a:b\r");
    CHECK_HAS("a:b: unknown command (try 'help')\n");
    CHECK_EQ(bn_touched, 0);
}

TEST(no_card_is_an_unknown_command_as_before) {
    bn_as("alice", 1000, "/home/alice");
    bn_card = false;
    type("bn-kit\r");
    CHECK_OUT("bn-kit\nbn-kit: unknown command (try 'help')\nalice@sos> ");
    CHECK_EQ(bn_ran_n, 0);
    CHECK_EQ(bn_touched, 0);
    CHECK_EQ(n_executed, 0);
}

TEST(a_by_name_line_keeps_its_redirect_and_pipe_stages) {
    bn_as("alice", 1000, "/home/alice");
    type("bn-kit x > /out\r");
    CHECK(!strcmp(tee_card, "native-out\n"));
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|x"));
    CHECK(!tee_open_now && !piped_now());
    clear_out();
    type("bn-kit x | grep native\r");
    CHECK_HAS("native-out\n");
    CHECK(!piped_now());
    // Refused: no stage runs, no file is made.
    clear_out();
    tee_card[0] = '\0';
    tee_path[0] = '\0';
    type("bn-sh x > /out2\r");
    CHECK_HAS("bn-sh: a shell script takes no words\n");
    CHECK(!tee_open_now);
}

TEST(a_by_name_line_in_the_background_and_timed) {
    bn_as("alice", 1000, "/home/alice");
    type("bn-kit q &\r");
    idle(3);
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|q"));
    CHECK_LACKS("unknown command");
    clear_out();
    fake_now_us = 5000000;
    type("time bn-kit r\r");
    CHECK(!strcmp(bn_ran[1], "native|/var/bin/bn-kit|r"));
    CHECK_HAS("native-out\n");
    CHECK_HAS("time: ");
    CHECK_LACKS("unknown command");
    // A refusal is a line that failed: said, and timed as one.
    clear_out();
    type("time bn-env\r");
    CHECK_HAS("unknown interpreter");
    CHECK_HAS("(failed)");
    CHECK_EQ(bn_ran_n, 2);
}

// Every way in tells the command that it was a name, and no other line of the same script is told so.
TEST(a_program_by_its_name_is_told_so_every_way) {
    bn_as("alice", 1000, "/home/alice");
    ff_reset();
    ff_put("/x.sh", "pn-prog one\nnative /var/bin/pn-prog two\npn-prog three > /out\nnative /var/bin/pn-prog four\n");
    type("sh /x.sh\r");
    idle(40);
    CHECK_EQ(bn_ran_n, 4);
    CHECK(bn_named[0] && !bn_named[1] && bn_named[2] && !bn_named[3] && !sh.by_name);
    bn_ran_n = 0;
    type("pn-prog &\r");
    idle(8);
    type("native /var/bin/pn-prog &\r");
    idle(8);
    type("time pn-prog\r");
    idle(8);
    type("say hi | pn-prog\r");
    idle(8);
    type("say hi | native /var/bin/pn-prog\r");
    idle(8);
    CHECK_EQ(bn_ran_n, 5);
    CHECK(bn_named[0] && !bn_named[1] && bn_named[2] && bn_named[3] && !bn_named[4] && !sh.by_name);
}

TEST(a_by_name_command_starts_a_pipe_chain) {
    bn_as("alice", 1000, "/home/alice");
    type("bn-kit z | rdecho\r");
    idle(5);
    CHECK_LACKS("unknown command");
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|z"));
    clear_out();
    type("bn-nope | rdecho\r");
    CHECK_HAS("bn-nope: unknown command (try 'help')\n");
    CHECK(!piped_now());
    clear_out();
    type("bn-env | rdecho\r");                          // refused: nothing reads
    CHECK_HAS("bn-env: unknown interpreter");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!piped_now());
}

// §5: a program after a `|` reads the pipe; a shell script is refused as `sh` is.
TEST(a_program_after_a_pipe_reads_it_and_a_shell_script_is_refused) {
    bn_as("alice", 1000, "/home/alice");
    type("say hi | bn-kit a b\r");
    idle(8);
    CHECK_LACKS("unknown command");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|a|b"));
    CHECK_HAS("got 9\n");                                 // "<say hi>\n": what `say` wrote
    CHECK_HAS("rd: 9 bytes\n");
    CHECK(!piped_now());
    // A word with a '/' is the same.
    clear_out();
    type("say hi | ./bn-here\r");
    idle(8);
    CHECK_EQ(bn_ran_n, 2);
    CHECK(!strcmp(bn_ran[1], "native|/home/alice/bn-here"));
    CHECK_HAS("rd: 9 bytes\n");
    // In the middle of a line, with a filter after it.
    clear_out();
    type("say hi | bn-kit | grep rd\r");
    idle(8);
    CHECK_EQ(bn_ran_n, 3);
    CHECK_HAS("rd: 9 bytes\n");
    // A shell script doesn't read a pipe, and nothing starts, not even the producer.
    clear_out();
    int ran = n_executed;
    type("say hi | bn-sh\r");
    CHECK_HAS("bn-sh: doesn't read a pipe\n");
    CHECK_EQ(bn_ran_n, 3);
    CHECK_EQ(n_executed, ran);
    CHECK(!piped_now());
    clear_out();
    type("say hi | bn-sh x\r");
    CHECK_HAS("bn-sh: a shell script takes no words\n");
    clear_out();
    type("say hi | bn-env\r");
    CHECK_HAS("bn-env: unknown interpreter");
    // Unknown names keep today's message.
    clear_out();
    type("say hi | bn-nope\r");
    CHECK_HAS("bn-nope: not a filter");
    CHECK_EQ(bn_ran_n, 3);
    CHECK_EQ(n_executed, ran);
}

// Run `sh x.sh` for `text` as `user`, and the passes it takes (script_run(), with a user).
static bool bn_script_no_card;          // the next bn_script() has no card (start() resets it)
static const char *bn_script_cwd = "/"; // where it starts: the script's first working directory
static void bn_script(const char *user, uint16_t uid, const char *text) {
    start(&io_plain);
    bn_card = !bn_script_no_card;
    bn_script_no_card = false;
    shell_set_user(&sh, uid, user);
    snprintf(sh.cwd, sizeof(sh.cwd), "%s", bn_script_cwd);
    bool at_root = !strcmp(bn_script_cwd, "/");
    bn_script_cwd = "/";
    ff_reset();
    ff_put("/x.sh", text);
    job_steps = 3;
    job_partial = false;
    job_ask_step = 0;
    if (at_root)                                // messages name the file as typed
        type("sh x.sh\r");
    else
        type("sh /x.sh\r");
    idle(60);
}

// §5: a line of an sh script is looked up as the shell running the script, in its check and when it
// runs; a program takes words and may follow a `|`, a shell script neither.
TEST(a_script_line_may_name_a_script) {
    bn_script("alice", 1000, "say a\nbn-kit x \"y z\"\nbn-sh\n/home/alice/bn-here 1\nsay b | bn-kit\nsay c\n"
              "pn-prog -o x\nsay b | pn-prog\n");
    CHECK_LACKS("unknown command");
    CHECK_LACKS("nothing ran");
    CHECK_HAS("<say a>\n");
    CHECK_HAS("<say c>\n");
    CHECK_EQ(bn_ran_n, 6);
    CHECK(!strcmp(bn_ran[4], "native|/var/bin/pn-prog|-o|x"));      // its options are its own
    CHECK(!strcmp(bn_ran[5], "native|/var/bin/pn-prog"));
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|x|y z"));
    CHECK(!strcmp(bn_ran[1], "sh|/var/bin/bn-sh"));
    CHECK(!strcmp(bn_ran[2], "native|/home/alice/bn-here|1"));  // a word with a '/' names the file
    CHECK(!strcmp(bn_ran[3], "native|/var/bin/bn-kit"));
    CHECK_HAS("rd: 8 bytes\n");                           // "<say b>\n"
    shell_end(&sh);
}

TEST(a_script_check_refuses_what_a_name_may_not_do) {
    static const struct {
        const char *text, *said;
    } bad[] = {
        {"say a\nbn-sh x\n", "sh: x.sh:2: bn-sh: a shell script takes no words; nothing ran"},
        {"say a\nsay b | bn-sh\n", "sh: x.sh:2: bn-sh: doesn't read a pipe; nothing ran"},
        {"say a\nbn-env\n", "sh: x.sh:2: bn-env: unknown interpreter '/usr/bin/env lua'"},
        {"say a\nsay b | bn-env\n", "sh: x.sh:2: bn-env: unknown interpreter"},
        {"say a\nbn-nope\n", "sh: x.sh:2: bn-nope: unknown command; nothing ran"},
        {"say a\n./missing\n", "sh: x.sh:2: ./missing: unknown command; nothing ran"},
        {"say a\nbn-bobs\n", "sh: x.sh:2: bn-bobs: unknown command; nothing ran"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        bn_script("alice", 1000, bad[i].text);
        CHECK_HAS(bad[i].said);
        CHECK_LACKS("<say a>");                             // checked before anything runs
        CHECK_EQ(bn_ran_n, 0);
        shell_end(&sh);
    }
    // A name that is no filter after a `|` and no script is the parser's, as before.
    bn_script("alice", 1000, "say a | bn-nope\n");
    CHECK_HAS("bn-nope: not a filter");
    shell_end(&sh);
    // No card: a name is unknown to a script's check, as on a line.
    bn_script_no_card = true;
    bn_script("alice", 1000, "bn-kit\n");
    CHECK_HAS("sh: x.sh:1: bn-kit: unknown command; nothing ran");
    shell_end(&sh);
}

// A `cd` in a script moves where its relative paths lead, for the check as for the run: the first
// pass can't know after a `cd` and leaves such a word to the line's own check, in the directory it
// runs in. Before any `cd` the check looks it up from the directory the script starts in.
TEST(a_relative_path_in_a_script_follows_its_cd) {
    bn_script("alice", 1000, "cd /home/alice/tools\n./bn-x 1\n");
    CHECK_LACKS("unknown command");
    CHECK_LACKS("nothing ran");
    CHECK_LACKS("changed while running");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "native|/home/alice/tools/bn-x|1"));
    shell_end(&sh);
    // The script starts where the file is, and a `cd` leaves it: the word is not there any more.
    bn_script_cwd = "/home/alice/tools";
    bn_script("alice", 1000, "./bn-x 2\ncd /\n./bn-x 3\n");
    CHECK_HAS("sh: /x.sh:3: ./bn-x: unknown command; stopped\n");
    CHECK_LACKS("changed while running");
    CHECK_LACKS("nothing ran");
    CHECK_EQ(bn_ran_n, 1);                              // the first line ran
    CHECK(!strcmp(bn_ran[0], "native|/home/alice/tools/bn-x|2"));
    shell_end(&sh);
    // The same where the file isn't: the line's own refusal, said as the line starts.
    bn_script("alice", 1000, "say a\ncd /home/alice/tools\n./bn-nope\nsay b\n");
    CHECK_HAS("sh: x.sh:3: ./bn-nope: unknown command; stopped\n");
    CHECK_LACKS("changed while running");
    CHECK_LACKS("nothing ran");
    CHECK_HAS("<say a>\n");
    CHECK_LACKS("<say b>");
    CHECK_EQ(bn_ran_n, 0);
    shell_end(&sh);
    // No `cd` before it: still checked in the first pass, from where the script starts.
    bn_script("alice", 1000, "say a\n./bn-x\n");
    CHECK_HAS("sh: x.sh:2: ./bn-x: unknown command; nothing ran\n");
    CHECK_LACKS("<say a>");
    shell_end(&sh);
    bn_script_cwd = "/home/alice/tools";
    bn_script("alice", 1000, "./bn-x 4\n");
    CHECK_LACKS("unknown command");
    CHECK(!strcmp(bn_ran[0], "native|/home/alice/tools/bn-x|4"));
    shell_end(&sh);
    // The same behind a `cd` in its own line: it follows it, and is looked at when it starts.
    bn_script("alice", 1000, "cd /home/alice/tools && ./bn-x 5; say b\n");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "native|/home/alice/tools/bn-x|5"));
    CHECK_HAS("<say b>\n");
    shell_end(&sh);
    bn_script("alice", 1000, "say a; cd /home/alice/tools; ./bn-nope; say b\n");
    CHECK_HAS("./bn-nope: unknown command\nnot run: say b\nsh: x.sh:1: ./bn-nope failed; stopped\n");
    CHECK_HAS("<say a>\n");
    CHECK_LACKS("<say b>");
    CHECK_EQ(bn_ran_n, 0);
    shell_end(&sh);
    // A name that isn't there ends the line behind a `cd` as anywhere (decision 7), a '-' in front or not.
    static const char *const gone[] = {"cd /home/alice/tools && ./bn-nope || say b\n", "say a; cd / ; ./bn-nope; say b\n",
                                       "-cd /home/alice/tools && ./bn-nope || say b\n"};
    for (size_t i = 0; i < 3; i++) {
        bn_script("alice", 1000, gone[i]);
        CHECK_HAS("./bn-nope: unknown command\nnot run: say b\n");
        CHECK_LACKS("<say b>");
        shell_end(&sh);
    }
    // A path from the root, and a plain name, don't depend on the directory: checked in the first pass.
    bn_script("alice", 1000, "cd /home/alice/tools\n/var/bin/bn-nope\n");
    CHECK_HAS("sh: x.sh:2: /var/bin/bn-nope: unknown command; nothing ran\n");
    shell_end(&sh);
    bn_script("alice", 1000, "cd /home/alice/tools\nbn-nope\n");
    CHECK_HAS("sh: x.sh:2: bn-nope: unknown command; nothing ran\n");
    shell_end(&sh);
}

// What a script's check says of a name beside the other forms of a line.
TEST(a_script_line_with_a_name_and_a_pipe_a_background_or_time) {
    // As a first stage a shell script may start a pipe (as `sh f | grep x` does), not follow one.
    bn_script("alice", 1000, "bn-sh | grep sh\n");
    CHECK_LACKS("nothing ran");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "sh|/var/bin/bn-sh"));
    shell_end(&sh);
    bn_script("alice", 1000, "say a | bn-sh | grep x\n");
    CHECK_HAS("sh: x.sh:1: bn-sh: doesn't read a pipe; nothing ran\n");
    CHECK_EQ(bn_ran_n, 0);
    shell_end(&sh);
    // `&` and `time` are the prompt's, with a name as with any command.
    bn_script("alice", 1000, "bn-kit &\n");
    CHECK_HAS("sh: x.sh:1: & runs a line in the background only at the prompt");
    CHECK_EQ(bn_ran_n, 0);
    shell_end(&sh);
    bn_script("alice", 1000, "time bn-kit\n");
    CHECK_HAS("sh: x.sh:1: time works only at the prompt, not in a script");
    CHECK_EQ(bn_ran_n, 0);
    shell_end(&sh);
}

// Built-ins come first in a script too, and a script's own shell is the one looked up for (root's
// /var/bin alone, a user's bin first).
TEST(a_script_looks_names_up_as_its_shell) {
    bn_script("alice", 1000, "bn-mine\nls\n");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "native|/home/alice/bin/bn-mine"));
    CHECK_EQ(n_executed, 1);                                // `ls`: the fake's table
    shell_end(&sh);
    bn_script("root", 0, "bn-mine\n");
    CHECK_EQ(bn_ran_n, 1);
    CHECK(!strcmp(bn_ran[0], "sh|/var/bin/bn-mine"));
    shell_end(&sh);
    bn_script("root", 0, "bn-hid\n");                      // alice's, which root's lookup passes over
    CHECK_HAS("bn-hid: unknown command; nothing ran");
    shell_end(&sh);
}

// §5: the rights check alone (cron's) looks at no card.
TEST(a_check_of_rights_alone_looks_nothing_up) {
    start(&io_plain);
    char why[160];
    const char *bad = shell_sub_check_as(0, "bn-kit x", why, sizeof(why));
    CHECK(bad && strstr(bad, "bn-kit: unknown command"));
    bad = shell_sub_check_as(0, "say a | bn-kit", why, sizeof(why));
    CHECK(bad == NULL);                                     // as before: a filter parse says it
    CHECK_EQ(bn_looks, 0);
    CHECK_EQ(bn_touched, 0);
    // What cron looks at: the first word no table knows, from the first word or after a `|`.
    char word[64];
    CHECK(shell_line_unknown_words("bn-kit x", word, sizeof(word)) && !strcmp(word, "bn-kit"));
    CHECK(shell_line_unknown_words("./plot", word, sizeof(word)) && !strcmp(word, "./plot"));
    CHECK(shell_line_unknown_words("say a | bn-kit", word, sizeof(word)) && !strcmp(word, "bn-kit"));
    CHECK(shell_line_unknown_words("say a | grep x | ./y 1", word, sizeof(word)) &&
          !strcmp(word, "./y"));
    CHECK(!shell_line_unknown_words("say a", word, sizeof(word)));
    CHECK_EQ(shell_line_unknown_words("bn-kit a; say b | ./y && bn-kit", word, sizeof(word)), 3);
    CHECK(!strcmp(word, "bn-kit"));
    CHECK(!shell_line_unknown_words("/var/bin/x a | /var/bin/y; /var/bin/z", word, sizeof(word)));
    CHECK_EQ(shell_line_unknown_words("/var/bin/../x; /var/bin/a/b; /var/bin/; /var/binx; /var/bin/.x", word, sizeof(word)), 5);
    CHECK(!shell_line_unknown_words("say a | grep x | wc", word, sizeof(word)));
    CHECK(!shell_line_unknown_words("say a | rd", word, sizeof(word)));
    CHECK(!shell_line_unknown_words("", word, sizeof(word)));
    CHECK(!shell_line_unknown_words("say 'unclosed", word, sizeof(word)));
    CHECK_EQ(bn_looks, 0);
}

TEST(watch_captures_a_by_name_line) {
    bn_as("alice", 1000, "/home/alice");
    type("raw\r");
    clear_out();
    char *text;
    size_t len;
    bool failed;
    const char *why;
    CHECK_EQ(capture("bn-kit w", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(len == 11 && !memcmp(text, "native-out\n", 11) && !failed);
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|w"));
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(capture("bn-sh x", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(strstr(text, "bn-sh: a shell script takes no words") != NULL);
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(capture("bn-nope", 4096, &text, &len, &failed, &why), SHELL_CAPTURE_DONE);
    CHECK(strstr(text, "bn-nope: unknown command") != NULL);
    heap_release(HEAP_EDIT, text);
    CHECK_EQ(bn_ran_n, 1);
}

TEST(a_full_line_of_words_fits_the_rewrite) {
    bn_as("alice", 1000, "/home/alice");
    // SHELL_WORDS_MAX words in all: the name and 31 more. The rewrite adds one and keeps the NULL.
    char line[SHELL_LINE_MAX + 1] = "bn-kit";
    for (int i = 1; i < SHELL_WORDS_MAX; i++)
        snprintf(line + strlen(line), sizeof(line) - strlen(line), " w%d", i);
    strcat(line, "\r");
    type_n(line, strlen(line));
    CHECK_LACKS("too many words");
    CHECK_LACKS("unknown command");
    CHECK_EQ(bn_ran_n, 1);
    CHECK_EQ(bn_nwords, SHELL_WORDS_MAX - 1);
    char want[512] = "native|/var/bin/bn-kit";
    for (int i = 1; i < SHELL_WORDS_MAX; i++)
        snprintf(want + strlen(want), sizeof(want) - strlen(want), "|w%d", i);
    CHECK(!strcmp(bn_ran[0], want));
    // One word more is the line's own limit, as before.
    clear_out();
    strcpy(line, "bn-kit");
    for (int i = 1; i <= SHELL_WORDS_MAX; i++)
        snprintf(line + strlen(line), sizeof(line) - strlen(line), " w%d", i);
    strcat(line, "\r");
    type_n(line, strlen(line));
    CHECK_HAS("too many words");
    CHECK_EQ(bn_ran_n, 1);
}


// --- Tab and the scripts by name (docs/design/run-by-name.md §8) ------------------------------------

TEST(tab_completes_a_script_name_the_user_may_run) {
    bn_as("alice", 1000, "/");
    bn_tab = true;
    type("bn-s\t");
    CHECK(line_is("bn-sh "));                           // /var/bin/bn-sh, a shell script
    type("\x15" "bn-k\t");
    CHECK(line_is("bn-kit "));
    type("\x15" "bn-f\t");                              // bn-flat isn't marked to run: nothing
    CHECK(line_is("bn-f"));
    CHECK_HAS("\a");
    type("\x15" "bn-e\t");                              // another interpreter's: nothing
    CHECK(line_is("bn-e"));
    type("\x15" "bn-o\t");
    CHECK(line_is("bn-o"));
    type("\x15" "bn-b\t");                              // bob's: not in alice's bin
    CHECK(line_is("bn-b"));
}

TEST(tab_lists_the_scripts_users_bin_first_each_sorted_and_hides_the_second_of_a_name) {
    bn_as("alice", 1000, "/");
    bn_tab = true;
    type("bn-\t");
    CHECK_OUT("bn-\a");                                 // no more in common: the bell
    clear_out();
    type("\t");
    // alice's bin (hid, mine; dir is a directory there), then /var/bin's (dir, kit, sh); mine is
    // hidden by her own, flat isn't marked, env and opts name another interpreter.
    CHECK_OUT("\nbn-hid   bn-mine  bn-dir   bn-kit   bn-sh\nalice@sos> bn-");
    // Root's shell searches /var/bin alone.
    bn_as("root", SHELL_UID_ROOT, "/");
    bn_tab = true;
    type("bn-\t\t");
    CHECK_OUT("bn-\a\nbn-dir   bn-kit   bn-mine  bn-sh\nroot@sos# bn-");
}

TEST(tab_follows_the_gate_of_programs) {
    bn_as("alice", 1000, "/");
    bn_tab = true;
    bn_shut = true;                                   // the gate refuses alice
    type("bn-\t");
    CHECK(line_is("bn-sh "));                           // the one that is no program
    type("\x15" "bn-k\t");
    CHECK(line_is("bn-k"));
}

TEST(a_command_hides_a_script_of_its_name_in_tab) {
    bn_as("alice", 1000, "/");
    start(&io_plain);
    shell_set_user(&sh, 1000, "alice");
    type("l\t\t");                                      // ls, lid, log
    static char before[sizeof(fake.out)];
    memcpy(before, fake.out, sizeof(before));
    bn_as("alice", 1000, "/");
    bn_tab = true;                                      // /var/bin/ls and alice's ls are programs
    type("l\t\t");
    CHECK(strstr(before, "ls") && !strstr(before, "less"));
    const char *ls = strstr(fake.out, "ls");
    CHECK(ls && !strstr(ls + 1, "ls") && strstr(fake.out, "less"));     // once; `less` is a program, and is offered
}

TEST(tab_after_a_program_completes_file_names_and_after_a_shell_script_nothing) {
    bn_as("alice", 1000, "/");
    bn_tab = true;
    type("bn-kit re\t");
    CHECK(line_is("bn-kit readme.txt "));
    type("\x15" "bn-kit do\t");
    CHECK(line_is("bn-kit docs/"));
    type("\x15" "bn-sh re\t");                          // takes no words
    CHECK(line_is("bn-sh re"));
    type("\x15" "bn-nope re\t");
    CHECK(line_is("bn-nope re"));
    type("\x15" "bn-flat re\t");                        // a program's: its words are file names
    CHECK(line_is("bn-flat readme.txt "));
    type("\x15" "time bn-kit re\t");
    CHECK(line_is("time bn-kit readme.txt "));
}

TEST(tab_after_a_program_offers_what_its_file_says) {
    bn_as("alice", 1000, "/");
    bn_tab = bn_tabfiles = true;
    type("bn-kit \t\t");
    CHECK_HAS("\nget     key     list    web://\n");       // del is root's
    type("g\t");
    CHECK(line_is("bn-kit get "));
    type("al\t");                                       // a folder's names, without their ending
    CHECK(line_is("bn-kit get alpha "));
    type("\x15" "bn-kit get \t\t");                     // no directory, no other ending, none with a dot in front
    CHECK_HAS("\nalpha  beta   gamma\n");
    type("\x15" "bn-kit w\t");
    CHECK(line_is("bn-kit web://"));
    type("\x15" "bn-kit web:/\t");
    CHECK(line_is("bn-kit web://"));
    type("\x15" "bn-kit re\t");                         // file names only where the file says so
    CHECK(line_is("bn-kit re"));
    type("\x15" "bn-kit key re\t");
    CHECK(line_is("bn-kit key readme.txt "));
    type("re\t");
    CHECK(line_is("bn-kit key readme.txt readme.txt "));
    type("\x15" "bn-kit key -\t");
    CHECK(line_is("bn-kit key -f "));
    type("\x15" "time bn-kit ge\t");
    CHECK(line_is("time bn-kit get "));
    type("\x15" "say hi | bn-kit ge\t");
    CHECK(line_is("say hi | bn-kit get "));
    type("\x15" "bn-kit list wo\t");                    // her own folder
    CHECK(line_is("bn-kit list wo"));                   // ... and one cut short: nothing is added
    type("\t");
    CHECK_HAS("\nwork\n(more: too many names to list here)\n");
    type("\x15" "bn-kit both al\t");                    // in two folders: one name
    CHECK(line_is("bn-kit both alpha "));
    type("\x15" "bn-kit url s\t");
    CHECK(line_is("bn-kit url sp/"));
    type("my\\ f\t");                                   // a path behind what was a word
    CHECK(line_is("bn-kit url sp/my\\ file.txt "));
    clear_out();
    type("\x15" "bn-kit url sp\t\t\t");                 // the word itself: not mixed with that folder's names
    CHECK(line_is("bn-kit url sp/"));
    CHECK_LACKS("my file");
    type("\x15" "bn-kit many w\t");                     // the fifth folder isn't looked at
    CHECK(line_is("bn-kit many w"));
    type("\x15" "sudo bn-kit d\t");
    CHECK(line_is("sudo bn-kit del "));
    clear_out();
    type("\x15" "sudo bn-kit list wo\t\t");             // root's folder there, not hers
    CHECK_LACKS("\nwork");
    type("\x15" "/var/bin/bn-kit re\t");                // a path: file names
    CHECK(line_is("/var/bin/bn-kit readme.txt "));
    bn_as("root", SHELL_UID_ROOT, "/");
    bn_tab = bn_tabfiles = true;
    type("bn-kit d\t");
    CHECK(line_is("bn-kit del "));
    type("\x15" "bn-kit list wo\t\t");                  // alice's folder isn't root's
    CHECK_LACKS("work");
}

TEST(tab_after_a_pipe_offers_programs_and_their_files) {
    bn_as("alice", 1000, "/");
    bn_tab = true;
    type("say hi | bn-\t\t");
    CHECK_HAS("\nbn-hid   bn-mine  bn-dir   bn-kit\n");   // programs: not bn-sh
    CHECK(!strstr(fake.out, "bn-sh"));
    type("\x15" "say hi | bn-k\t");
    CHECK(line_is("say hi | bn-kit "));
    type("re\t");
    CHECK(line_is("say hi | bn-kit readme.txt "));
    type("\x15" "say hi | bn-s\t");                     // a shell script doesn't read a pipe
    CHECK(line_is("say hi | bn-s"));
    type("\x15" "say hi | gr\t");                       // stages as before
    CHECK(line_is("say hi | grep "));
}

TEST(tab_scripts_cost_nothing_with_no_card_or_after_a_non_command_word) {
    bn_as("alice", 1000, "/");
    bn_tab = true;
    bn_card = false;
    type("bn-\t");
    CHECK(line_is("bn-"));
    bn_card = true;
    bn_lists = 0;
    type("\x15" "bn-s\t");                              // Tab looks at 16 names at most
    CHECK_EQ(bn_limit, BYNAME_TAB_LIMIT);
    CHECK(bn_lists > 0);
    bn_lists = 0;
    type("\x15" "-\t" "\x15" ".\t" "\x15" "a b\t");  // no name starts so: the card isn't asked
    CHECK_EQ(bn_lists, 0);
    type("\x15" "ls bn-\t");                            // an argument: files, not scripts
    CHECK_EQ(bn_lists, 0);
    type("\x15" "bn-l\r");                              // a line run is no Tab
    CHECK_EQ(bn_lists, 0);
}

static const char *const glob_bin[] = {"/var/", "/var/bin/", "/var/bin/bn-kit", "/var/bin/bn-kix", "/var/bin/bn-sh", "/a.log",
                                       "/b.log", "/?", NULL};

// A command's own name: the first match is the command, the others its first words. A name that is a command as it
// stands is no pattern (`?`); what the other words are goes by the command that runs.
TEST(glob_a_commands_name) {
    static const char *const card[] = {"/cp", "/a.txt", "/b.txt", "/x", "/y", NULL};
    bn_as("alice", 1000, "/");
    stub_glob_fs_set(glob_bin);
    type("/var/bin/bn-kit* *.log\r");
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|a.log|b.log"));
    type("/var/bin/bn-ki* z\r");
    CHECK(!strcmp(bn_ran[1], "native|/var/bin/bn-kit|/var/bin/bn-kix|z"));
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
    clear_out();
    type("/var/bin/no*\r");
    CHECK_HAS("/var/bin/no*: unknown command");
    type("?\r");
    CHECK(n_executed && !strcmp(executed[n_executed - 1], "?"));
    stub_glob_fs_set(card);
    clear_out();
    type("c* *.txt\r");
    CHECK_HAS("ambiguous destination: *.txt");
    type("cat /x | gre? x\r");                  // not a file there: said, nothing runs
    CHECK_HAS("gre?");
}

// In a script the name is checked as the line starts, by the same rules as one that is typed there.
TEST(glob_a_commands_name_in_a_script) {
    static const char *const card[] = {"/var/", "/var/bin/", "/var/bin/bn-kit", "/admincmd", "/more", NULL};
    bn_as("alice", 1000, "/");
    stub_glob_fs_set(card);
    ff_reset();
    ff_put("/s", "/var/bin/bn-k* 1\nadmin*\nsay not-reached\n");
    type("sh /s\r");
    idle(20);
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/bn-kit|1"));
    CHECK_HAS("admincmd: needs root");
    CHECK(!strstr(fake.out, "not-reached"));
    clear_out();
    ff_put("/s", "mor? /x\nsay not-reached\n");
    type("sh /s\r");
    idle(20);
    CHECK_HAS("more needs the screen");
    CHECK(!strstr(fake.out, "not-reached"));
}

// The log has the line as typed; what the name came to is on a line of its own.
TEST(glob_a_commands_name_after_sudo) {
    static const char *const card[] = {"/who", NULL};
    start_sudo(&io_sudo);
    log_init(&log_hooks);
    log_set_history_level(SOS_LOG_DEBUG);
    stub_glob_fs_set(card);
    type("sudo wh*\r");
    type("right\r");
    idle(6);
    CHECK_EQ(logged("sudo: wh*"), 1);
    CHECK_EQ(logged("sudo: the pattern in that name gave who"), 1);
    type("sudo wh* && wh* &\r");                    // the first part of a background line too; the second isn't root's
    idle(12);
    CHECK_EQ(logged("sudo: the pattern in that name gave who"), 2);
    CHECK_ACTED("rru");
}

// With a later command's name a pattern the log has them all.
TEST(glob_a_later_commands_name_after_sudo) {
    static const char *const card[] = {"/rd", NULL};
    start_sudo(&io_sudo);
    log_init(&log_hooks);
    log_set_history_level(SOS_LOG_DEBUG);
    stub_glob_fs_set(card);
    type("sudo sync 5 | r?\r");
    type("right\r");
    idle(6);
    CHECK_EQ(logged("sudo: the pattern in that name gave sync | rd"), 1);
    shell_end(&sh);
    shell_forget(&sh);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// Jobs go on behind a locked console: a file command of theirs is one all the same.
TEST(glob_in_a_script_behind_a_locked_console) {
    static const char *const card[] = {"/a.bak", "/b.bak", NULL};
    start(&io_plain);
    stub_glob_fs_set(card);
    ff_put("/x.sh", "nap 100\nmv *.bak\n");
    type("sh x.sh &\r");
    no_tables = true;
    fake_now_us += 1000000;
    idle(20);
    no_tables = false;
    for (int i = 0; i < n_executed; i++)
        CHECK(strncmp(executed[i], "mv", 2));
    fake_now_us += 1000000;
    idle(20);
    type("fg\r");
    CHECK_HAS("ambiguous destination: *.bak\n");
    shell_end(&sh);
    shell_forget(&sh);
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// A command that gets its words as one text gets the names in it, up to the length of a line.
TEST(glob_words_of_a_command_that_takes_one_text) {
    static char names[60][16];
    static const char *card[61];
    start(&io_plain);
    stub_glob_fs_set(glob_logs);
    type("flat  a  *.log  'x  y' *.txt\r");
    CHECK_OUT("flat  a  *.log  'x  y' *.txt\n<a B.log a.log x  y c.txt>\nsos> ");
    for (int i = 0; i < 60; i++) {
        snprintf(names[i], sizeof(names[i]), "/n%06d", i);
        card[i] = names[i];
    }
    stub_glob_fs_set(card);
    clear_out();
    type("flat *\r");
    CHECK_HAS("too long for this command");
    CHECK(!strstr(fake.out, "<"));
    CHECK_EQ(heap_tag_used(HEAP_EDIT), 0);
}

// More words than a typed line can have.
TEST(glob_a_program_gets_every_name) {
    static char names[60][16];
    static const char *card[61];
    for (int i = 0; i < 60; i++) {
        snprintf(names[i], sizeof(names[i]), "/n%02d", i);
        card[i] = names[i];
    }
    bn_as("alice", 1000, "/");
    stub_glob_fs_set(card);
    type("bn-kit *\r");
    CHECK(strstr(bn_ran[0], "|n00|n01|") && strstr(bn_ran[0], "|n59"));
}

// --- one line without a terminal: `ssh board <command>` (docs/design/ssh-exec.md) --------------

static const shell_io_t io_exec = {
    .name = "ssh", .read = fake_read, .write = fake_write, .logout = fake_logout, .columns = no_terminal,
    .unattended = true, .plain = true,
};

// The status of `line`, run as a command given to ssh; 999: it hasn't ended.
static const shell_io_t *exec_io = &io_exec;
static unsigned exec_line(const char *line) {
    start(exec_io);
    fake.in = "";
    shell_exec(&sh, line);
    unsigned status;
    for (int i = 0; i < 1000; i++) {
        if (shell_exec_over(&sh, &status))
            return status;
        shell_poll(&sh);
    }
    return 999;
}

TEST(exec_prints_the_output_alone) {
    CHECK_EQ(exec_line("hello"), SHELL_OK);
    CHECK_OUT("<hello>\n");
    CHECK_EQ(exec_line(""), SHELL_OK);
    CHECK_OUT("");
    CHECK_EQ(exec_line("hostile"), SHELL_OK);       // every byte as it is
    CHECK_EQ(fake.out_len, sizeof(HOSTILE) - 1);
    CHECK(!memcmp(fake.out, HOSTILE, sizeof(HOSTILE) - 1));
    CHECK_EQ(exec_line("half"), SHELL_OK);
    CHECK_OUT("a\xc3");
    CHECK_EQ(exec_line("ctl"), SHELL_OK);           // no terminal to control
    CHECK_OUT("x\n");
    piped_seen = false;
    exec_line("probe");
    CHECK(piped_seen);
}

TEST(exec_gives_the_lines_status) {
    CHECK_EQ(exec_line("fails"), SHELL_FAILED);
    CHECK_OUT("fails: no\n");
    CHECK_EQ(exec_line("wrong"), SHELL_MISUSED);
    CHECK_EQ(exec_line("nosuch"), SHELL_NO_COMMAND);
    CHECK_EQ(exec_line("fails || hello"), SHELL_OK);
    CHECK_OUT("fails: no\n<hello>\n");
    CHECK_EQ(exec_line("hello && fails"), SHELL_FAILED);
    CHECK_EQ(exec_line("gen 300 ; hello"), SHELL_OK);   // a job first, then the rest
    CHECK(strstr(fake.out, "<hello>\n"));
}

TEST(exec_refuses_what_needs_a_terminal) {
    CHECK_EQ(exec_line("ask"), SHELL_FAILED);
    CHECK_OUT("before the question\nanswered <(cancelled)>\nneeds a terminal: use ssh -t\n");
    CHECK_EQ(exec_line("askagain ; hello"), SHELL_FAILED);     // the rest doesn't run
    CHECK(!strstr(fake.out, "<hello>"));
    CHECK_EQ(exec_line("asksecret"), SHELL_FAILED);
    CHECK_EQ(exec_line("askend"), SHELL_FAILED);
    CHECK_EQ(exec_line("raw"), SHELL_FAILED);
    CHECK_EQ(raw_cancels, 1);                       // it has freed what it held
    CHECK_EQ(exec_line("job &"), SHELL_MISUSED);
    CHECK(strstr(fake.out, "without &"));
    CHECK_EQ(exec_line("hello && job &"), SHELL_MISUSED);      // one job of several parts too: none of it runs
    CHECK_OUT("&: a background job would end with this connection: run it without &\n");
}

TEST(exec_adds_no_newline) {
    CHECK_EQ(exec_line("gen 7"), SHELL_OK);         // a job, as cat's
    CHECK_OUT("abcdefg");
    CHECK_EQ(exec_line("gen 3 ; gen 2"), SHELL_OK);
    CHECK_OUT("abcab");
}

// The same with messages apart, as sshd.c's channel for it has them.
static char apart[1024];
static size_t apart_len;
static void fake_write_err(void *ctx, const char *buf, int len) {
    (void)ctx;
    CHECK(apart_len + (size_t)len < sizeof(apart));
    memcpy(apart + apart_len, buf, (size_t)len);
    apart_len += (size_t)len;
    apart[apart_len] = '\0';
}
static const shell_io_t io_apart = {
    .name = "ssh", .read = fake_read, .write = fake_write, .write_err = fake_write_err, .logout = fake_logout,
    .columns = no_terminal, .unattended = true, .plain = true,
};
#define APART(line, status, out, err) do {  \
        apart_len = 0;                      \
        apart[0] = '\0';                    \
        exec_io = &io_apart;                \
        CHECK_EQ(exec_line(line), status);  \
        exec_io = &io_exec;                 \
        CHECK_OUT(out);                     \
        CHECK(!strcmp(apart, err));         \
    } while (0)

TEST(exec_has_messages_apart) {
    APART("hello", SHELL_OK, "<hello>\n", "");
    APART("fails", SHELL_FAILED, "", "fails: no\n");
    APART("fails || hello", SHELL_OK, "<hello>\n", "fails: no\n");
    APART("hello ; fails ; hello", SHELL_OK, "<hello>\n<hello>\n", "fails: no\n");
    APART("nosuch", SHELL_NO_COMMAND, "", "nosuch: unknown command (try 'help')\n");
    APART("ask", SHELL_FAILED, "before the question\nanswered <(cancelled)>\n", "needs a terminal: use ssh -t\n");
    APART("job &", SHELL_MISUSED, "", "&: a background job would end with this connection: run it without &\n");
    // A place given on the line comes first; what the shell says itself stays with the messages.
    APART("fails 2>&1", SHELL_FAILED, "fails: no\n", "");
    APART("fails 2>/dev/null", SHELL_FAILED, "", "");
    APART("both 2>&1 > /dev/null", SHELL_OK, "msg 1\n", "");
    APART("nosuch 2>&1", SHELL_NO_COMMAND, "", "nosuch: unknown command (try 'help')\n");
    APART("ask 2>/dev/null", SHELL_FAILED, "before the question\nanswered <(cancelled)>\n", "needs a terminal: use ssh -t\n");
    APART("hello", SHELL_OK, "<hello>\n", "");
}

// A full-screen program in a part of `a; b`: its line runs, without the console's rights, and the parts behind it still run.
TEST(a_programs_line_in_a_part_of_a_list) {
    start(&io_admin);
    type("quiet; raw; hello\r");
    idle(3);
    CHECK(shell_raw_mode(&sh));
    clear_out();
    CHECK_EQ(program_line("who"), SHELL_CAPTURE_DONE);
    CHECK(strstr(pl_text, "who: "));
    const shell_capture_t r = program_line("needconsole");
    CHECK(strstr(r == SHELL_CAPTURE_DONE ? pl_text : pl_why ? pl_why : "", "only on the serial console"));
    CHECK(shell_is_console(&sh));
    CHECK_OUT("");
    type("\x11");
    idle(3);
    CHECK_HAS("<hello>");
}

// What is said of a program's line beside its output goes to that program, on a channel with messages apart too.
TEST(a_programs_line_is_silent) {
    static const char *const lines[] = {"cmd | nofilter", "fails | nofilter", "cmd > "};
    start(&io_plain);
    type("raw\r");
    shell_io_t io = io_plain;
    for (int k = 0; k < 2; k++) {
        clear_out();
        apart_len = 0;
        for (size_t i = 0; i < sizeof(lines) / sizeof(*lines); i++) {
            CHECK_EQ(program_line(lines[i]), SHELL_CAPTURE_GONE);
            CHECK(pl_says[0] || pl_why);
        }
        CHECK_OUT("");
        CHECK_EQ(apart_len, 0);
        io.write_err = fake_write_err;
        shell_rebind(&sh, &io, sh.ctx);
    }
    shell_rebind(&sh, &io_plain, sh.ctx);
    type("\x11");
}

TEST(exec_logs_out) {
    exec_line("logout");
    CHECK_EQ(fake.logouts, 1);
    CHECK_EQ(sh.job.before, SHELL_OK);
    exec_line("fails ; logout");
    CHECK_EQ(fake.logouts, 1);
    CHECK_EQ(sh.job.before, SHELL_FAILED);          // what the session ends with
}

TEST(exec_passes_more_through) {
    CHECK_EQ(exec_line("gen 4000"), SHELL_OK);
    const size_t len = fake.out_len;
    CHECK(len >= 4000);
    CHECK_EQ(exec_line("gen 4000 | more"), SHELL_OK);
    CHECK_EQ(fake.out_len, len);                    // all of it, and no bar
}

TEST(exec_takes_one_line_of_a_lines_length) {
    static char line[SHELL_LINE_MAX + 2];
    memset(line, 'a', SHELL_LINE_MAX);
    CHECK_EQ(exec_line(line), SHELL_OK);
    line[SHELL_LINE_MAX] = 'a';
    CHECK_EQ(exec_line(line), SHELL_MISUSED);
    CHECK(strstr(fake.out, "too long"));
    CHECK_EQ(exec_line("hello\nhello"), SHELL_MISUSED);
    CHECK(strstr(fake.out, "more than one line"));
    CHECK_EQ(exec_line("hello\x1b"), SHELL_MISUSED);
    CHECK_EQ(n_executed, 0);
}

// --- the same at a terminal: `ssh -t board <command>` ------------------------------------------

// Runs `line`, with `keys` typed once it runs or asks. The status, or 999.
static unsigned tty_line(const char *line, const char *keys) {
    start(&io_crlf);
    fake.out_len = 0;
    memset(fake.out, 0, sizeof(fake.out));
    sh.one_line = true;
    shell_exec(&sh, line);
    fake.in = keys;
    fake.in_len = strlen(keys);
    fake.in_pos = 0;
    unsigned status;
    for (int i = 0; i < 1000; i++) {
        if (shell_exec_over(&sh, &status))
            return status;
        shell_poll(&sh);
    }
    return 999;
}

TEST(tty_shows_no_prompt) {
    CHECK_EQ(tty_line("hello", ""), SHELL_OK);
    CHECK(strstr(fake.out, "<hello>\r\n"));
    CHECK(!strstr(fake.out, "sos:"));
    CHECK_EQ(tty_line("gen 30 ; fails", ""), SHELL_FAILED);
    CHECK(!strstr(fake.out, "sos:"));
    CHECK_EQ(tty_line("nosuch", ""), SHELL_NO_COMMAND);
}

TEST(tty_answers_questions) {
    CHECK_EQ(tty_line("ask", "blue\r"), SHELL_OK);
    CHECK(strstr(fake.out, "answered <blue>"));
    CHECK_EQ(tty_line("ask ; hello", "blue\r"), SHELL_OK);
    CHECK(strstr(fake.out, "<hello>"));
    CHECK_EQ(tty_line("ask ; hello", "\x03"), SHELL_FAILED);     // though "ask" doesn't say so
    CHECK(strstr(fake.out, "answered <(cancelled)>"));
    CHECK(!strstr(fake.out, "<hello>"));
    CHECK_EQ(tty_line("ask ; hello", "\x04"), SHELL_FAILED);     // no logout with the question open
    CHECK(strstr(fake.out, "answered <(cancelled)>"));
    CHECK(!strstr(fake.out, "<hello>"));
}

TEST(tty_ctrl_c_between_parts_ends_the_line) {
    CHECK_EQ(tty_line("hello 1 ; hello 2 ; hello 3", "\x03"), SHELL_FAILED);
    CHECK(!strstr(fake.out, "hello 3"));
    CHECK_EQ(tty_line("fails ; hello 2", "\x03hello 4\r"), SHELL_FAILED);
    CHECK(!strstr(fake.out, "hello 2"));
    CHECK(!strstr(fake.out, "hello 4"));
}

// What is typed after the line, or ahead of its end, is no second line.
TEST(tty_runs_nothing_that_is_typed) {
    tty_line("ask", "blue\rhello\rhello\r");
    CHECK(strstr(fake.out, "answered <blue>"));
    CHECK(!strstr(fake.out, "<hello>"));
    // More than one read of it, cut anywhere.
    char keys[300];
    for (int pad = 0; pad < 70; pad++) {
        for (int k = 0; k < 2; k++) {
            snprintf(keys, sizeof(keys), "%s%.*s\rhello\rhello\rhello\rhello\rhello\rhello\r", k ? "\x03" : "blue\r",
                     pad, "hello hello hello hello hello hello hello hello hello hello hello hello");
            tty_line("ask", keys);
            CHECK(!strstr(fake.out, "<hello"));
            CHECK_EQ(n_executed, 1);
        }
    }
    tty_line("gen 4000", "hello\r");
    CHECK(!strstr(fake.out, "<hello>"));
    fake.in_pos = 0;                                // typed once more
    for (int i = 0; i < 5; i++)
        shell_poll(&sh);
    CHECK(!strstr(fake.out, "<hello>"));
}

TEST(tty_leaves_no_job_behind) {
    CHECK_EQ(tty_line("job &", ""), SHELL_MISUSED);
    CHECK_EQ(tty_line("job && job &", ""), SHELL_MISUSED);       // a line of several parts, as one job
    tty_line("job", "\x1a");
    CHECK(strstr(fake.out, "can't be stopped"));
    CHECK_EQ(tty_line("job", "\x03"), SHELL_FAILED);
    CHECK(!strstr(fake.out, "] stopped"));
    CHECK(strstr(fake.out, "^C"));
}

TEST(tty_gives_programs_the_screen) {
    CHECK_EQ(tty_line("raw", "ab\x11"), SHELL_OK);
    CHECK(!strstr(fake.out, "terminal"));
}

// The commands that are programs. In /var/bin here: less and man.
static const char *checked(const char *line) {
    static char why[120];
    const char *no = shell_sub_check(&sh, line, true, why, sizeof(why));
    return no ? no : "";
}
TEST(a_program_starts_by_its_name) {
    bn_card = true;
    bn_ran_n = 0;
    start(&io_plain);
    type("less a.txt\r");                               // not `more`
    type("echo a | less\r");
    idle(20);
    CHECK(!sh.job.chain);
    CHECK_EQ(bn_ran_n, 2);
    CHECK(!strcmp(bn_ran[0], "native|/var/bin/less|a.txt"));
    CHECK(!strcmp(bn_ran[1], "native|/var/bin/less"));
    CHECK(!strstr(fake.out, "unknown"));
    CHECK(shell_is_builtin("ls"));
    CHECK(!shell_is_builtin("less") && !shell_is_builtin("tar"));
    bn_card = false;
}
// One that isn't on the card is an unknown word like any other: nothing says what it once was, or where it comes from.
TEST(a_program_that_is_not_there_is_an_unknown_command) {
    bn_card = true;
    start(&io_plain);
    type("tar tf a.tar\r");
    CHECK_OUT("tar tf a.tar\ntar: unknown command (try 'help')\nsos> ");
    clear_out();
    type("echo a | tar t\r");
    CHECK_HAS("tar: not a filter");
    CHECK(!sh.job.chain);
    CHECK(!strcmp(checked("unzip a.zip"), "unzip: unknown command"));
    CHECK(!strcmp(checked("pkg list"), "pkg: unknown command"));
#if SOS_HAVE_NATIVE
    CHECK(!strcmp(checked("less a"), ""));              // a script may start it, as any program
#endif
    bn_card = false;
    CHECK(!strcmp(checked("less a"), "less: unknown command"));
    bn_card = true;
    char unknown[16];
    CHECK_EQ(shell_line_unknown_words("edit a; echo a | edit x", unknown, sizeof(unknown)), 2);
    CHECK(!strcmp(unknown, "edit"));
    CHECK(!strcmp(checked("more a"), "more needs the screen: not in a script"));
    bn_card = false;                                    // and with no card
    clear_out();
    type("less a\r");
    CHECK_HAS("less: unknown command (try 'help')\n");
}
// A Lua script by its name is refused with words of its own; `lua` as a command is an unknown word.
TEST(a_lua_script_is_refused_and_says_so) {
    bn_as("alice", 1000, "/home/alice");
    type("lua /x.lua\r");
    CHECK_HAS("\nlua: unknown command (try 'help')\n");
    type("tools/bn-opts a b\r");
    CHECK_HAS("tools/bn-opts: a Lua script, and this image has no Lua\n");
    clear_out();
    type("echo a | lua /x.lua\r");
    CHECK_HAS("lua: not a filter");
    type("echo a | tools/bn-opts\r");
    CHECK_HAS("tools/bn-opts: a Lua script, and this image has no Lua\n");
    bn_card = false;
}
#if !SOS_HAVE_NATIVE
TEST_MAIN(RUN(a_program_that_is_not_there_is_an_unknown_command);)
#else
TEST_MAIN(
    OVER_THE_POOL
    RUN(output_over_the_limit_ends_in_a_newline_and_is_logged);
    RUN(editing_moves_and_inserts);
    RUN(editing_deletes_and_kills);
    RUN(editing_on_a_wrapped_line);
    RUN(width_change_redraws_the_line);
    RUN(a_string_answer_is_not_typed);
    RUN(tab_completes_at_the_cursor);
    RUN(history_then_edit_in_the_middle);
    RUN(secret_prompt_ignores_editing_keys);
    RUN(output_mid_edit_puts_the_cursor_back);
    RUN(paste_in_the_middle_is_one_redraw);
    RUN(no_terminal_long_line_echoes_as_before);
    RUN(no_terminal_sends_no_escapes);
    RUN(kill_buffer_is_wiped);
    RUN(console_asks_its_width_once_when_needed);
    RUN(ctrl_l_clears_and_draws_the_line_again);
    RUN(ctrl_l_several_in_a_batch_clear_once);
    RUN(ctrl_l_at_a_question_and_a_secret_prompt);
    RUN(ctrl_l_t_r_do_nothing_without_a_terminal);
    RUN(console_ctrl_l_asks_its_width_and_draws_once_answered);
    RUN(console_ctrl_l_without_an_answer_keeps_the_last_width);
    RUN(console_width_wait_is_a_time_not_passes);
    RUN(console_ctrl_l_wait_ends_early_for_enter);
    RUN(ctrl_t_through_the_shell);
    RUN(ctrl_r_finds_newest_first_then_older);
    RUN(ctrl_r_twice_reuses_the_last_query);
    RUN(ctrl_r_matches_the_last_occurrence_in_an_entry);
    RUN(ctrl_g_puts_back_the_line_typed_before);
    RUN(ctrl_c_in_a_search_discards_the_line);
    RUN(other_keys_end_the_search_and_act);
    RUN(a_search_that_never_matched_leaves_the_typed_line_and_no_copy);
    RUN(up_and_down_after_a_search_go_on_from_the_match);
    RUN(ctrl_r_wide_query_on_a_wrapped_line);
    RUN(a_wide_character_wraps_inside_a_prompt);
    RUN(ctrl_r_long_failing_query_on_an_empty_line);
    RUN(ctrl_r_query_never_starts_with_a_mark);
    RUN(ctrl_r_on_an_entry_that_starts_with_a_mark);
    RUN(a_mark_after_a_leading_space_stays_out_of_the_history);
    RUN(ctrl_r_pasted_query_is_one_redraw);
    RUN(ctrl_r_only_at_the_command_prompt);
    RUN(ctrl_r_last_query_wiped_with_the_history);
    RUN(output_mid_search_draws_the_search_prompt_again);
    RUN(utf8_characters_are_taken);
    RUN(utf8_byte_at_a_time);
    RUN(backspace_removes_a_whole_utf8_character);
    RUN(broken_utf8_is_dropped);
    RUN(utf8_character_must_fit_the_line);
    RUN(init_prints_greeting_and_prompt);
    RUN(command_is_echoed_and_executed);
    RUN(rm_of_the_longest_temporary_can_be_typed);
    RUN(line_endings);
    RUN(crlf_split_across_reads_counts_once);
    RUN(empty_lines_prompt_without_executing);
    RUN(lf_then_cr_is_two_lines);
    RUN(spaces_are_trimmed);
    RUN(backspace_and_delete_edit_the_line);
    RUN(backspace_on_empty_line_does_nothing);
    RUN(ctrl_c_discards_the_line);
    RUN(ctrl_d_on_empty_line_logs_out);
    RUN(no_line_runs_after_a_logout);
    RUN(ctrl_d_with_text_is_ignored);
    RUN(ctrl_d_on_console_explains);
    RUN(logout_uses_channel);
    RUN(line_length_is_limited);
    RUN(an_over_long_line_runs_nothing_without_a_terminal);
    RUN(an_over_long_answer_cancels_the_question);
    RUN(input_lost_while_a_job_ran_is_said_and_its_line_refused);
    RUN(input_lost_after_a_newline_refuses_only_the_next_line);
    RUN(input_dropped_by_the_job_takes_its_loss_along);
    RUN(input_lost_waits_for_a_job_started_before_it);
    RUN(input_lost_is_no_part_of_a_fresh_answer);
    RUN(an_emptied_line_is_whole_again);
    RUN(control_and_high_bytes_are_ignored);
    RUN(byte_at_a_time_matches_bulk);
    RUN(arrow_keys_are_ignored_without_a_terminal);
    RUN(csi_sequences_with_parameters_are_ignored);
    RUN(ss3_sequences_are_ignored);
    RUN(alt_key_is_ignored);
    RUN(escape_sequence_split_across_reads);
    RUN(control_character_cancels_escape);
    RUN(state_is_reset_by_init);
    RUN(answer_goes_to_callback_not_command);
    RUN(a_question_the_job_printed);
    RUN(secret_answer_is_not_echoed);
    RUN(empty_answer_is_passed);
    RUN(ctrl_c_cancels_question);
    RUN(a_question_taken_over_is_cancelled_as_ctrl_c_does);
    RUN(a_question_taken_over_leaves_a_search_and_hides_the_typed_line);
    RUN(a_stopped_jobs_question_taken_over_leaves_the_running_line_alone);
    RUN(a_timed_line_whose_question_is_taken_prints_no_timing_line);
    RUN(ctrl_d_ends_input_for_eof_question);
    RUN(ctrl_d_on_plain_question_still_logs_out);
    RUN(input_ended_answers_an_eof_question);
    RUN(input_ended_cancels_a_plain_question);
    RUN(cancelled_question_gives_commands_back);
    RUN(questions_chain);
    RUN(init_clears_pending_question);
    RUN(hide_and_redraw_input);
    RUN(redraw_hides_secret_text);
    RUN(crlf_channel_translates_newlines);
    RUN(plain_channel_leaves_newlines);
    RUN(printf_truncates_long_output);
    RUN(pipe_to_more_pages_a_commands_output);
    RUN(a_foreground_job_waits_while_its_output_is_still_going_out);
    RUN(pipe_to_more_pages_a_job_as_it_runs);
    RUN(pipe_to_more_q_cancels_the_job_quietly);
    RUN(pipe_to_more_ctrl_c_stops_the_job_and_pages_on);
    RUN(pipe_to_more_is_dropped_by_ctrl_c);
    RUN(pipe_to_more_cuts_at_the_limit);
    RUN(pipe_to_more_with_nothing_says_so);
    RUN(pipe_to_more_lets_a_question_through);
    RUN(pipe_to_more_leaves_a_full_screen_program_alone);
    RUN(a_full_raw_pass_keeps_the_keys_after_it_for_the_next);
    RUN(a_full_raw_pass_holds_typeahead_and_escape_sequences_whole);
    RUN(keys_behind_a_line_that_waits_reach_its_program);
    RUN(keys_held_for_an_ended_program_go_with_it);
    RUN(a_raw_pass_ends_after_100_ms_of_keys);
    RUN(a_raw_step_can_hold_the_keys_for_a_pass);
    RUN(ctrl_c_overtakes_the_keys_that_wait);
    RUN(the_rest_of_a_paste_is_not_for_the_prompt);
    RUN(a_paste_with_pauses);
    RUN(who_types_after_the_program_is_heard);
    RUN(another_end_key_overtakes_the_keys_that_wait);
    RUN(ctrl_c_overtakes_work_that_holds_the_keys);
    RUN(ctrl_c_waits_its_turn_in_other_programs);
    RUN(a_raw_pass_does_not_end_inside_a_sequence);
    RUN(pipe_to_more_drops_input_typed_during_the_job);
    RUN(pipe_to_more_lets_a_jobs_question_through);
    RUN(pipe_to_more_on_a_locked_console_runs_plain);
    RUN(pipe_to_more_holds_the_screen_for_messages);
    RUN(pipe_to_more_under_the_pager_sizes_output_by_its_sink);
    RUN(pipe_to_more_pages_at_the_end_if_the_pager_cant_start);
    RUN(pipe_to_more_with_filters_pages_as_it_runs);
    RUN(pipe_to_tee_writes_the_file_and_shows_the_output);
    RUN(pipe_to_tee_then_more_pages_what_it_wrote);
    RUN(pipe_to_tee_then_more_full_capture_drains_into_the_file);
    RUN(pipe_to_tee_then_more_q_drains_into_the_file);
    RUN(chain_q_drains_into_an_earlier_file);
    RUN(pipe_to_tee_refused_runs_nothing);
    RUN(pipe_to_tee_write_error_ends_the_job_once);
    RUN(a_file_that_cant_be_written_fails_the_line);
    RUN(the_other_file_of_a_line_whose_file_cant_be_written);
    RUN(a_line_that_cant_start_has_failed);
    RUN(a_captured_line_whose_file_cant_be_written);
    RUN(pipe_to_tee_cancelled_by_ctrl_c_leaves_the_partial_file);
    RUN(pipe_to_more_on_a_command_that_ends_the_session);
    RUN(pipe_to_more_ends_with_the_session);
    RUN(pipe_to_grep_streams_to_the_terminal);
    RUN(pipe_to_head_ends_the_job_quietly);
    RUN(pipe_to_more_ends_a_job_at_the_limit);
    RUN(pipe_grep_then_more_keeps_every_match);
    RUN(pipe_not_a_stage_is_an_error);
    RUN(quotes_keep_spaces_and_unquoted_words_are_single_spaced);
    RUN(a_line_that_does_not_split_runs_nothing);
    RUN(redirect_writes_the_output_to_a_file_and_nothing_to_the_terminal);
    RUN(unknown_command_is_said_on_the_terminal_and_runs_no_stage);
    RUN(words_in_quotes_reach_a_program_by_its_name);
    RUN(a_native_program_runs_by_its_name_as_native_with_the_words);
    RUN(a_shell_script_runs_by_its_name_as_sh_and_takes_no_words);
    RUN(a_full_line_of_words_reaches_a_program_by_its_name);
    RUN(a_lua_script_is_refused_and_says_so);
    RUN(another_interpreter_is_refused_with_its_line);
    RUN(a_user_looks_in_their_bin_then_var_bin_root_in_var_bin_only);
    RUN(a_word_with_a_slash_names_a_file_from_the_working_directory);
    RUN(a_built_in_command_never_looks_for_a_file);
    RUN(a_word_that_is_no_name_leaves_the_card_alone);
    RUN(no_card_is_an_unknown_command_as_before);
    RUN(a_by_name_line_keeps_its_redirect_and_pipe_stages);
    RUN(a_by_name_line_in_the_background_and_timed);
    RUN(a_program_by_its_name_is_told_so_every_way);
    RUN(a_by_name_command_starts_a_pipe_chain);
    RUN(a_program_after_a_pipe_reads_it_and_a_shell_script_is_refused);
    RUN(a_script_line_may_name_a_script);
    RUN(a_script_check_refuses_what_a_name_may_not_do);
    RUN(a_script_looks_names_up_as_its_shell);
    RUN(a_relative_path_in_a_script_follows_its_cd);
    RUN(a_script_line_with_a_name_and_a_pipe_a_background_or_time);
    RUN(a_check_of_rights_alone_looks_nothing_up);
    RUN(watch_captures_a_by_name_line);
    RUN(tab_completes_a_script_name_the_user_may_run);
    RUN(tab_lists_the_scripts_users_bin_first_each_sorted_and_hides_the_second_of_a_name);
    RUN(tab_follows_the_gate_of_programs);
    RUN(a_command_hides_a_script_of_its_name_in_tab);
    RUN(tab_after_a_program_completes_file_names_and_after_a_shell_script_nothing);
    RUN(tab_after_a_program_offers_what_its_file_says);
    RUN(tab_after_a_pipe_offers_programs_and_their_files);
    RUN(tab_scripts_cost_nothing_with_no_card_or_after_a_non_command_word);
    RUN(a_full_line_of_words_fits_the_rewrite);
    RUN(redirect_refused_runs_nothing);
    RUN(redirect_target_longer_than_a_typed_path_is_refused);
    RUN(lines_against_the_grammar_run_nothing);
    RUN(pipe_stage_that_does_not_parse_runs_nothing);
    RUN(pipe_ctrl_c_drops_what_tail_holds);
    RUN(capture_runs_a_line_under_a_full_screen_job);
    RUN(capture_keeps_the_commands_messages);
    RUN(a_line_typed_wrong_is_told_from_one_that_failed);
    RUN(capture_refuses_what_cant_be_watched);
    RUN(script_line_keeps_its_stages_while_the_foreground_asks);
    RUN(script_line_writes_its_file_while_the_foreground_asks);
    RUN(capture_refuses_job_control_and_lists_jobs);
    RUN(capture_tells_a_dropped_question);
    RUN(capture_survives_background_steps);
    RUN(capture_ctrl_z_is_the_full_screen_jobs_key);
    RUN(capture_call_a_c_entry_that_prints_and_ends);
    RUN(capture_call_a_c_entry_that_starts_a_job);
    RUN(capture_hands_over_to_the_job_a_step_starts);
    RUN(capture_refuses_a_raw_job_or_a_question_started_from_a_step);
    RUN(capture_cancel_in_every_state);
    RUN(capture_refuses_a_question_or_a_raw_job_from_a_later_job_too);
    RUN(capture_cancel_that_starts_a_job_ends_it_too);
    RUN(capture_refuses_a_raw_job_from_the_third_job);
    RUN(capture_failure_is_the_captures_not_the_hosts);
    RUN(shell_captured_for_view_tells_the_captures_apart);
    RUN(capture_call_full_block_ends_the_job_and_the_one_after);
    RUN(capture_while_one_runs_is_refused);
    RUN(full_screen_job_gets_ctrl_z_and_shift_keys);
    RUN(filters_with_a_file_run_cat_through_them);
    RUN(filters_with_several_files_mark_each_file);
    RUN(glob_expands_before_the_file_form);
    RUN(glob_line_past_the_typed_word_limit_still_rewrites);
    RUN(glob_words_that_name_one_file);
    RUN(glob_destination_names_one_file);
    RUN(glob_option_and_count_names_get_dot_slash);
    RUN(glob_no_match_and_mixed_quotes);
    RUN(glob_in_every_bare_word);
    RUN(glob_a_pattern_with_a_dash_is_no_option);
    RUN(glob_other_words_stay_as_typed);
    RUN(glob_a_commands_name);
    RUN(glob_a_commands_name_in_a_script);
    RUN(glob_a_commands_name_after_sudo);
    RUN(glob_a_later_commands_name_after_sudo);
    RUN(glob_in_a_script_behind_a_locked_console);
    RUN(glob_words_of_a_command_that_takes_one_text);
    RUN(glob_a_program_gets_every_name);
    RUN(glob_limits_refuse_the_line);
    RUN(glob_in_script_and_capture_lines);
    RUN(glob_block_lives_with_the_line);
    RUN(glob_read_errors_refuse_the_line);
    RUN(glob_refused_changes_never_start);
    RUN(glob_counts_what_the_walk_reads);
    RUN(glob_partial_paths_are_not_words);
    RUN(args_line_quotes_what_was_quoted);
    RUN(grep_keeps_its_file_name_past_the_job);
    RUN(pipe_with_a_filter_lets_a_question_and_raw_mode_through);
    RUN(pipe_messages_from_outside_skip_the_filters);
    RUN(pipe_with_a_filter_ends_with_the_session);
    RUN(job_runs_in_steps_then_prompts);
    RUN(job_ends_output_with_newline_before_prompt);
    RUN(input_during_job_runs_afterwards);
    RUN(ctrl_c_cancels_job);
    RUN(piped_commands_run_in_order);
    RUN(busy_while_job_or_type_ahead);
    RUN(a_line_typed_during_a_job_that_ends_is_due_at_once);
    RUN(full_type_ahead_leaves_input_unread);
    RUN(shell_end_cancels_job);
    RUN(init_resets_job_and_cwd);
    RUN(redraw_during_job_keeps_output);
    RUN(write_space);
    RUN(a_need_above_what_the_output_offers_is_met);
    RUN(chain_passes_the_bytes_exactly_and_paces_the_writer);
    RUN(chain_with_room_to_spare_sleeps_between_passes);
    RUN(chain_reader_draining_a_short_ring_hurries);
    RUN(chain_with_a_stuck_reader_does_not_hurry);
    RUN(wait_until_holds_a_foreground_job_until_its_time);
    RUN(ctrl_c_ends_a_wait_and_typeahead_does_not);
    RUN(ready_beats_a_wait);
    RUN(event_wait_ends_on_its_class_or_its_deadline);
    RUN(waiting_background_jobs_take_no_turns);
    RUN(kill_ends_a_waiting_background_job);
    RUN(a_line_waits_only_while_every_command_waits);
    RUN(a_scripts_line_waits_as_the_script);
    RUN(a_key_ends_a_raw_jobs_wait);
    RUN(a_waiting_line_with_a_file_still_ticks);
    RUN(a_jobs_next_step_is_the_loops_due_time);
    RUN(a_job_short_of_room_waits_for_its_channels_room_wake);
    RUN(a_job_short_of_room_without_a_room_wake_waits_a_short_time);
    RUN(chain_takes_a_command_that_is_not_a_job);
    RUN(chain_ring_over_32_kb_is_a_failure);
    RUN(chain_messages_skip_the_pipe);
    RUN(chain_writer_failure_reaches_the_reader);
    RUN(chain_goes_on_beside_a_screen);
    RUN(chain_screen_that_ends_first_stops_the_writer_quietly);
    RUN(chain_screen_that_ends_first_leaves_a_whole_file);
    RUN(chain_screen_that_is_stopped_cuts_the_file);
    RUN(chain_messages_wait_for_the_screen_to_go);
    RUN(chain_with_a_screen_is_ended_whole);
    RUN(chain_screen_twice);
    RUN(chain_reader_ending_early_stops_the_writer_quietly);
    RUN(chain_reader_ending_early_drains_into_a_file_before_it);
    RUN(chain_head_at_the_end_drains_into_an_earlier_file);
    RUN(chain_refused_producer_stops_the_reader_quietly);
    RUN(chain_refusals_stay_out_of_the_file);
    RUN(chain_refused_reader_runs_nothing);
    RUN(chain_only_readers_follow_a_pipe);
    RUN(chain_last_command_feeds_the_filters);
    RUN(chain_ctrl_c_stops_every_command);
    RUN(chain_pages_with_more);
    RUN(failed_line_says_its_file_is_incomplete);
    RUN(a_failed_command_with_its_output_whole);
    RUN(a_failure_before_an_output_that_is_whole);
    RUN(a_failed_command_with_its_output_whole_before_a_reader);
    RUN(a_failed_line_of_a_script_and_the_scripts_file);
    RUN(head_after_tee_drains_into_the_file);
    RUN(a_failure_does_not_linger_into_the_next_line);
    RUN(write_space_into_a_file_and_the_ticks);
    RUN(raw_write_translates_newlines);
    RUN(raw_job_gets_every_key);
    RUN(bytes_job_reads_what_is_typed_as_it_is);
    RUN(raw_enter_is_cr);
    RUN(raw_job_ends_with_its_step);
    RUN(raw_job_gets_rest_of_command_read);
    RUN(hurry_is_cleared_by_taking_it);
    RUN(a_job_with_items_ready_hurries_until_its_last_step);
    RUN(a_waiting_job_hurries_only_for_its_first_step);
    RUN(raw_input_is_bounded_per_pass);
    RUN(shell_end_cancels_raw_job);
    RUN(raw_mode_and_redraw);
    RUN(plain_job_after_raw_job_still_stashes);
    RUN(up_recalls_previous_commands);
    RUN(up_stops_at_the_oldest);
    RUN(down_goes_forward_then_back_to_the_draft);
    RUN(up_and_down_with_no_history_do_nothing);
    RUN(history_keeps_commands_trimmed_and_skips_repeats);
    RUN(an_edited_recalled_line_is_a_new_command);
    RUN(ctrl_c_after_up_starts_again_from_the_newest);
    RUN(answers_are_not_in_the_history);
    RUN(history_is_per_session_and_wiped);
    RUN(oldest_commands_make_room);
    RUN(shell_end_wipes_the_history);
    RUN(keys_that_change_nothing_keep_the_recall);
    RUN(cancelling_a_secret_question_wipes_the_half_typed_answer);
    RUN(history_on_a_crlf_channel);
    RUN(tab_completes_a_unique_command_and_adds_a_space);
    RUN(tab_completes_from_both_tables);
    RUN(tab_extends_to_what_the_matches_share);
    RUN(tab_rings_then_lists_when_it_cant_extend);
    RUN(tab_another_key_in_between_starts_over);
    RUN(tab_on_an_empty_line_lists_the_commands);
    RUN(tab_list_wraps_rows_on_a_crlf_channel);
    RUN(tab_completes_subcommands);
    RUN(tab_completes_pipeline_stages_and_their_options);
    RUN(tab_lists_subcommands_without_hidden_ones);
    RUN(tab_admin_words_only_on_an_admin_channel);
    RUN(tab_nothing_after_unknown_words_or_free_text);
    RUN(tab_spaces_before_and_between_words);
    RUN(tab_does_not_overflow_the_line);
    RUN(tab_does_nothing_in_a_question);
    RUN(tab_does_nothing_without_tables);
    RUN(tab_completion_after_up_is_a_new_command);
    RUN(tab_completes_a_file_name);
    RUN(tab_completes_a_directory_with_a_slash_then_inside_it);
    RUN(tab_lists_names_with_a_slash_after_directories);
    RUN(tab_offers_only_directories_where_one_is_wanted);
    RUN(tab_completes_every_path_argument);
    RUN(tab_paths_relative_to_the_working_directory_and_absolute);
    RUN(tab_skips_names_it_cannot_type_or_show);
    RUN(tab_skips_names_that_look_like_something_else);
    RUN(tab_file_names_match_by_their_bytes);
    RUN(tab_commands_stay_case_sensitive);
    RUN(tab_completes_the_file_after_echo_redirect);
    RUN(tab_spells_a_name_that_means_itself);
    RUN(tab_echo_text_is_free);
    RUN(tab_offers_no_file_for_2_to_1);
    RUN(tab_a_word_that_ends_with_nothing);
    RUN(tab_values_from_a_function);
    RUN(tab_completes_a_question_from_its_completer);
    RUN(tab_question_answers_hold_spaces);
    RUN(tab_question_list_still_growing);
    RUN(output_piped_is_true_only_while_a_line_has_stages);
    RUN(tab_never_completes_a_secret_question);
    RUN(tab_question_completes_the_last_word_when_asked_to);
    RUN(tab_question_word_of_given_characters);
    RUN(tab_question_completer_ends_with_the_question);
    RUN(tab_utf8_names);
    RUN(tab_in_a_directory_cut_short);
    RUN(tab_completes_tee_and_its_paths);
    RUN(tab_no_card_or_no_such_directory);
    RUN(tab_words_and_file_names_together);
    RUN(tab_completes_inside_an_open_quote_and_leaves_it_open);
    RUN(tab_escapes_what_the_shell_would_split);
    RUN(tab_escapes_patterns_brackets_and_comments);
    RUN(tab_lists_names_with_spaces);
    RUN(tab_redirect_and_pipe_only_when_unquoted);
    RUN(tab_matches_earlier_words_de_quoted);
    RUN(tab_completion_keeps_the_quoting);
    RUN(terminal_shows_controls_and_hidden_characters_as_dots);
    RUN(terminal_filter_runs_before_crlf);
    RUN(redirect_and_tee_keep_the_bytes);
    RUN(terminal_joins_a_character_split_between_writes);
    RUN(term_ctl_passes_unfiltered_and_not_into_a_pipe);
    RUN(clear_sends_home_clear_and_scrollback_on_a_terminal);
    RUN(clear_sends_nothing_without_a_terminal);
    RUN(clear_sends_nothing_into_a_file_or_a_pipe);
    RUN(clear_refuses_arguments);
    RUN(rebind_drops_half_a_character_held_for_the_old_terminal);
    RUN(line_refuses_characters_the_terminal_would_not_show);
    RUN(ctrl_c_after_a_full_typeahead_cancels_the_job);
    RUN(a_paste_of_lines_runs_a_few_a_pass);
    RUN(what_is_dropped_is_read_to_its_end_in_a_slow_pass);
    RUN(what_is_dropped_may_come_in_over_several_passes);
    RUN(what_is_dropped_goes_on_after_the_rest_of_one_read);
    RUN(what_is_dropped_ends_with_the_clients_input);
    RUN(slow_lines_run_one_a_pass);
    RUN(slow_tabs_run_one_a_pass);
    RUN(a_pass_that_ends_keeps_the_meaning_of_what_follows);
    RUN(a_line_waits_for_the_output_before_it);
    RUN(ctrl_c_drops_a_line_that_waits);
    RUN(ctrl_c_ends_a_command_whose_output_is_stuck);
    RUN(a_pass_ends_before_or_after_a_string_answer_not_in_it);
    RUN(history_keys_need_a_terminal);
    RUN(question_history_recalls_its_answers);
    RUN(question_history_drops_the_oldest_and_skips_eof_and_ctrl_c);
    RUN(question_without_history_and_secret_question_get_none);
    RUN(question_history_needs_a_terminal);
    RUN(a_secret_question_refused_in_a_chain_leaves_echo_on);
    RUN(a_question_refused_in_a_chain_hears_cancel);
    RUN(a_question_refused_in_a_chain_leaves_the_lines_file_alone);
    RUN(shells_are_listed_until_forgotten);
    RUN(the_end_of_a_session_wipes_what_was_typed);
    RUN(a_background_job_is_held_until_its_notice);
    RUN(only_a_last_unquoted_word_and_sends_to_the_background);
    RUN(full_screen_programs_are_refused_with_and);
    RUN(a_background_question_stops_and_fg_poses_it);
    RUN(a_background_job_that_printed_its_question);
    RUN(a_background_full_screen_program_stops_until_fg);
    RUN(a_root_line_leaves_nothing_to_the_next);
    RUN(a_root_question_is_roots_and_the_shell_is_not);
    RUN(root_and_the_login_side_by_side);
    RUN(a_stopped_root_job_stays_roots);
    RUN(a_question_cancelled_beside_a_line_of_the_other_user);
    RUN(a_root_scripts_lines_are_roots);
    RUN(a_root_capture_is_roots);
    RUN(a_root_line_is_not_in_the_history);
    RUN(home_in_every_bare_word);
    RUN(home_before_the_patterns);
    RUN(home_none_refuses_the_line);
    RUN(home_mounts_only_for_a_path);
    RUN(home_keeps_the_lines_limit);
    RUN(home_stays_in_a_line_kept_for_later);
    RUN(home_with_sudo_and_in_a_script);
    RUN(the_last_status);
    RUN(the_rest_is_dropped_on_demand);
    RUN(a_list_runs_the_parts_sh_would);
    RUN(a_list_in_a_script);
    RUN(a_list_in_a_script_ends_with_it);
    RUN(a_script_stops_at_a_grep_without_a_match);
    RUN(a_list_is_one_line);
    RUN(a_list_keeps_what_is_typed_behind_it);
    RUN(ctrl_c_ends_a_list);
    RUN(ctrl_c_in_a_full_screen_part_ends_a_list);
    RUN(a_question_taken_away_ends_a_list);
    RUN(ctrl_z_leaves_the_rest_of_a_list_out);
    RUN(a_list_in_the_background);
    RUN(a_list_in_the_background_is_one_job);
    RUN(a_background_list_waits_for_an_answer);
    RUN(a_background_list_asks_twice_in_its_own_directory);
    RUN(sudo_in_a_background_list_is_its_first_parts);
    RUN(watch_captures_a_list);
    RUN(ctrl_c_in_the_pager_ends_the_line);
    RUN(a_background_question_gone_closes_its_file);
    RUN(a_question_dropped_by_its_owner_fails_its_part);
    RUN(a_refused_command_leaves_the_file);
    RUN(a_part_of_a_list_may_ask);
    RUN(a_comment_behind_the_ampersand);
    RUN(time_in_a_list_times_its_part);
    RUN(sudo_in_a_list_is_its_parts);
    RUN(a_redirects_file_is_opened_before_its_command);
    RUN(tab_completes_each_part_of_a_list);
    RUN(a_list_ends_with_its_session);
    RUN(a_line_with_an_operator_we_dont_have_runs_nothing);
    RUN(home_tab);
    RUN(sudo_runs_one_line_after_the_password);
    RUN(sudo_without_the_right_password_runs_nothing);
    RUN(sudo_is_refused_before_it_asks);
    RUN(what_came_with_the_sudo_line_is_not_its_answer);
    RUN(tab_after_sudo_offers_roots_words);
    RUN(a_notice_does_not_take_the_place_of_the_sudo_line);
    RUN(a_paste_cut_by_the_output_budget_is_not_the_answer);
    RUN(sudo_in_a_root_shell_asks_nothing);
    RUN(sudo_asks_nothing_for_a_minute_from_the_last_line);
    RUN(each_way_the_remembered_password_is_forgotten);
    RUN(only_a_right_answer_is_remembered);
    RUN(nothing_else_has_the_remembered_password);
    RUN(a_paste_within_the_minute_runs);
    RUN(a_remembered_password_waits_for_nobody);
    RUN(a_programs_line_hasnt_the_consoles_rights);
    RUN(a_programs_line_cant_sudo);
    RUN(a_programs_line_has_its_jobs_rights);
    RUN(a_programs_line_refuses_what_watch_does);
    RUN(a_programs_line_is_silent);
    RUN(a_programs_line_in_a_part_of_a_list);
    RUN(sudo_k_says_nothing_and_a_root_shell_takes_it);
    RUN(needs_root_names_sudo_where_it_works);
    RUN(a_dropped_connection_ends_what_a_root_line_could_be_told);
    RUN(killing_a_stopped_job_cancels_its_question);
    RUN(ctrl_z_stops_the_foreground_job_bg_and_fg_resume_it);
    RUN(one_question_at_a_time_over_the_real_shell_list);
    RUN(a_users_question_goes_by_its_age);
    RUN(a_full_table_of_shells_leaves_the_last_one_out_of_the_list);
    RUN(ctrl_z_at_the_cap_leaves_the_job_running);
    RUN(fg_of_a_job_that_asked_as_it_ended_closes_its_line);
    RUN(the_big_job_slot_follows_its_job_through_stop_and_resume);
    RUN(a_stopped_big_job_keeps_the_slot_from_the_next_line);
    RUN(a_big_job_brought_forward_and_back_keeps_its_owner);
    RUN(a_background_big_job_refused_by_the_foreground_says_so);
    RUN(a_line_knows_its_jobs_number);
    RUN(bg_refuses_a_line_ending_in_more);
    RUN(ctrl_c_during_fg_replay_cancels_the_job);
    RUN(ctrl_z_with_a_question_marks_it_asking);
    RUN(foreground_only_commands_refuse_and_and_ctrl_z);
    RUN(a_prompt_is_as_wide_as_it_is_drawn);
    RUN(questions_and_jobs_are_found_in_background_entries);
    RUN(questions_are_told_apart_by_their_argument);
    RUN(a_stopped_jobs_question_is_taken_over_too);
    RUN(ctrl_z_at_a_secret_question_wipes_what_was_typed);
    RUN(the_caps_count_running_and_unshown_jobs);
    RUN(a_full_ring_pauses_its_job_until_shown);
    RUN(a_job_waiting_for_more_room_than_is_left_is_paused);
    RUN(a_job_that_ignores_the_room_is_not_paused);
    RUN(held_output_stops_at_16_kb_on_the_board);
    RUN(a_shell_can_always_run_one_background_job_with_output);
    RUN(a_shell_can_always_start_one_background_job);
    RUN(a_background_job_holds_memory_only_while_it_is_there);
    RUN(no_memory_for_a_background_job);
    RUN(background_jobs_end_while_one_is_shown);
    RUN(ctrl_c_on_a_done_notice_keeps_the_rest);
    RUN(held_output_fits_the_room_with_its_line_ends);
    RUN(kill_stops_a_background_job);
    RUN(the_session_end_cancels_background_jobs_the_lock_does_not);
    RUN(a_background_step_has_its_own_owner_and_no_terminal);
    RUN(a_background_line_keeps_its_stages);
    RUN(a_question_open_at_session_end_is_cancelled);
    RUN(a_question_open_when_the_console_locks_is_cancelled);
    RUN(a_question_asking_again_at_session_end_is_dropped);
    RUN(a_question_asked_on_the_way_out_ends_cleanly);
    RUN(ctrl_c_at_the_prompt_leaves_background_jobs);
    RUN(a_background_redirect_and_chain);
    RUN(logout_with_background_jobs_asks_twice);
    RUN(output_is_held_only_for_a_background_jobs_own_output);
    RUN(attach_with_background_jobs_asks_twice);
    RUN(a_script_runs_its_lines_in_order);
    RUN(a_script_stops_at_the_first_failed_line);
    RUN(a_chain_refused_before_it_starts_is_a_failed_line);
    RUN(a_dash_line_may_fail);
    RUN(a_script_is_checked_before_anything_runs);
    RUN(a_quoted_ampersand_is_a_word_in_a_script_and_under_watch);
    RUN(a_script_has_the_rights_of_its_shell);
    RUN(a_shell_knows_its_user_and_where_it_is);
    RUN(the_prompt_names_the_user_and_the_host);
    RUN(a_new_hostname_is_in_the_next_prompt);
    RUN(a_prompt_over_several_rows_is_erased_whole);
    RUN(a_script_runs_what_the_users_rights_allow);
    RUN(tab_follows_the_users_rights_and_the_channels);
    RUN(the_dispatch_refuses_a_word_the_shell_has_no_right_to);
    RUN(the_dispatch_refuses_what_could_not_be_saved);
    RUN(any_part_of_a_scripts_identity_stops_it);
    RUN(a_script_changed_while_running_stops);
    RUN(scripts_nest_four_deep_at_most);
    RUN(ctrl_c_and_kill_stop_a_script_at_its_line);
    RUN(a_question_or_the_screen_stops_a_script);
    RUN(a_script_output_goes_where_sh_output_goes);
    RUN(a_programs_line_goes_through);
    RUN(a_line_that_goes_through_hasnt_the_consoles_rights);
    RUN(a_line_that_goes_through_cant_sudo);
    RUN(a_line_goes_through_inside_a_captured_one);
    RUN(a_script_has_its_own_working_directory);
    RUN(a_message_during_a_script_line_is_the_terminal_s);
    RUN(a_failed_line_does_not_fail_the_next_job);
    RUN(a_script_line_holding_the_big_job_slot_is_the_script_s);
    RUN(time_reports_how_long_a_line_took);
    RUN(time_says_how_the_line_ended);
    RUN(time_line_goes_to_the_terminal);
    RUN(time_is_only_the_unquoted_first_word);
    RUN(time_keeps_the_commands_rights);
    RUN(time_through_background_and_ctrl_z);
    RUN(time_goes_on_while_detached);
    RUN(time_counts_the_lines_own_steps);
    RUN(time_shows_the_lines_traffic);
    RUN(time_gives_its_meter_back);
    RUN(time_without_a_meter);
    RUN(time_keeps_the_commands_wildcards);
    RUN(time_tab_completes_the_command);
    RUN(messages_go_where_the_line_says);
    RUN(a_place_for_messages_is_checked_before_anything_runs);
    RUN(a_file_for_messages_that_fails);
    RUN(messages_that_overflow_a_pipe);
    RUN(a_question_keeps_the_place_for_messages);
    RUN(a_refused_command_leaves_the_files_for_messages);
    RUN(messages_of_a_watched_line);
    RUN(what_a_stopped_command_says_goes_with_its_messages);
    RUN(what_the_shell_says_stays_on_the_terminal);
    RUN(exec_prints_the_output_alone);
    RUN(exec_gives_the_lines_status);
    RUN(exec_refuses_what_needs_a_terminal);
    RUN(exec_adds_no_newline);
    RUN(exec_has_messages_apart);
    RUN(exec_logs_out);
    RUN(exec_passes_more_through);
    RUN(exec_takes_one_line_of_a_lines_length);
    RUN(tty_shows_no_prompt);
    RUN(tty_answers_questions);
    RUN(tty_ctrl_c_between_parts_ends_the_line);
    RUN(tty_runs_nothing_that_is_typed);
    RUN(tty_leaves_no_job_behind);
    RUN(tty_gives_programs_the_screen);
    RUN(a_program_starts_by_its_name);
    RUN(a_program_that_is_not_there_is_an_unknown_command);
    POOL_CASES
)
#endif
