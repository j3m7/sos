// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/login.c: the console's lock, with the real shell line editor
// (shell_core.c) on a fake channel and a fake password check.

#include <stdint.h>
#include <string.h>

#include "shell/complete.h"
#include "shell/console_hold.h"
#include "shell/keys.h"
#include "shell/login.h"
#include "shell/words.h"
#include <stdlib.h>

#include "core/heaptag.h"
#include "test.h"
#include "script_fake_fs.h"

// --- fake console channel --------------------------------------------------------------------------

static char in[1024], out[65536];
static size_t in_len, in_pos, out_len;

static int f_read(void *ctx, char *buf, int len) {
    (void)ctx;
    size_t n = in_len - in_pos;
    if (n > (size_t)len)
        n = (size_t)len;
    memcpy(buf, in + in_pos, n);
    in_pos += n;
    return (int)n;
}

static void f_write(void *ctx, const char *buf, int len) {
    (void)ctx;
    CHECK(out_len + (size_t)len < sizeof(out));
    memcpy(out + out_len, buf, (size_t)len);
    out_len += (size_t)len;
    out[out_len] = '\0';
}

static shell_t sh;
static void f_logout(void *ctx) { (void)ctx; login_lock(&sh); }

static const shell_io_t console_io = {
    .name = "console", .read = f_read, .write = f_write, .logout = f_logout, .console = true,
};

// --- fake password check ----------------------------------------------------------------------------

static uint64_t now;
static const char *password;            // NULL: none set
static const char *no_keys_why;
static int begins, steps, aborts, opens, first_uses;
static int steps_needed;                // slices a check takes
static bool begin_fails;
static char checked[LOGIN_PASSWORD_MAX + 1];
static int steps_left;
static const char *begun_with;          // the buffer check_begin was given (to see it wiped)

static uint64_t h_now(void) { return now; }
// The shell's clock is the same fake one (a held password wait is a job wait on it).
uint64_t shell_now_us(void) { return now * 1000; }
static bool h_has(void) { return password != NULL; }
static bool h_begin(const char *pw) {
    begins++;
    if (begin_fails)
        return false;
    begun_with = pw;
    strcpy(checked, pw);
    steps_left = steps_needed;
    return true;
}
static int h_step(void) {
    steps++;
    if (--steps_left > 0)
        return LOGIN_MORE;
    return password && !strcmp(checked, password) ? LOGIN_RIGHT : LOGIN_WRONG;
}
static void h_abort(void) { aborts++; }
static const char *h_no_keys(void) { return no_keys_why; }
static bool h_rescue(const char *cmd) {
    return !strcmp(cmd, "rootsecret") || !strcmp(cmd, "rootsecret forget") || !strcmp(cmd, "reboot");
}
static void h_opened(shell_t *s) { opens++; shell_greet(s); }
static void h_first(shell_t *s) { first_uses++; shell_printf(s, "set a password first\n"); }
static unsigned failed_calls, failed_last;
static void h_failed(unsigned n) { failed_calls++; failed_last = n; }
static int auto_locks;
static bool connected;            // what main.c would pass to login_poll()
static uint32_t idle_limit;
static char auto_why[64];
static void h_auto(const char *why) { auto_locks++; snprintf(auto_why, sizeof(auto_why), "%s", why); }

static const login_hooks_t hooks = {
    h_now, h_has, h_begin, h_step, h_abort, h_no_keys, h_rescue, h_opened, h_first, h_failed, h_auto,
    NULL, NULL, NULL,                   // no count kept across reboots
    NULL, NULL,                         // no hold: a lock ends a running command
};

// With the hold (#701): a lock keeps a running command, as on the board.
static const login_hooks_t hooks_hold = {
    h_now, h_has, h_begin, h_step, h_abort, h_no_keys, h_rescue, h_opened, h_first, h_failed, h_auto,
    NULL, NULL, NULL, console_hold, console_resume,
};

// heaptag.c's heap_alloc_reserved() asks this (core/heap.c's on the board).
static size_t heap_free_now = 1u << 30;
#include "core/heap.h"
size_t heap_free(void) { return heap_free_now; }

// The directory tables' side of a reclaim (files/dirtable.c; weak in core/heaptag.c): they give
// back `tables_hold` bytes (#1088).
void dirtable_reclaim(void);
static size_t tables_hold;
static unsigned reclaims;
void dirtable_reclaim(void) {
    reclaims++;
    heap_free_now += tables_hold;
    tables_hold = 0;
}

// The count kept across reboots: `kept` stands for what is in flash. boot_kept() starts the
// console again without touching it, as a reset would.
static unsigned kept, kept_at_begin;
static int count_calls, clear_calls;
static unsigned h_kept(void) { return kept; }
static void h_count(void) { count_calls++; kept++; }
static void h_clear(void) { clear_calls++; kept = 0; }
static bool h_begin_kept(const char *pw) {
    kept_at_begin = kept;               // what a reset during this check would leave behind
    return h_begin(pw);
}
static const login_hooks_t hooks_kept = {
    h_now, h_has, h_begin_kept, h_step, h_abort, h_no_keys, h_rescue, h_opened, h_first, h_failed,
    h_auto, h_kept, h_count, h_clear, NULL, NULL,
};

// --- fake command module ----------------------------------------------------------------------------

static char executed[16][SHELL_LINE_MAX + 1];
static int n_executed;

// "job": a command that runs until cancelled.
static int job_cancels;
static char stop_reason[32];
static bool endless_job(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        job_cancels++;
        snprintf(stop_reason, sizeof(stop_reason), "%s", shell_stop_reason(s));
    }
    return !cancel;
}

// "talk": TALK_LINES numbered lines of 50 bytes, one a pass, each only when there's room for it
// (as tar's names with v, or ls): then "talk done".
#define TALK_LINES 400
static int talk_next;
static bool talk_job(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        job_cancels++;
        return false;
    }
    if (talk_next == TALK_LINES) {
        shell_printf(s, "talk done\n");
        return false;
    }
    if (shell_write_space(s) < 64)
        return true;                    // wait for room
    shell_printf(s, "talk line %03d ......................................\n", talk_next++);
    return true;
}

// "short": ends by itself 400 ms after it starts, saying so.
static uint64_t short_until;
static bool short_job(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        job_cancels++;
        return false;
    }
    if (now < short_until)
        return true;
    shell_printf(s, "short done\n");
    return false;
}

// "chatter": 100 bytes a pass whatever the room, until cancelled.
static int chatter_n;
static bool chatter_job(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        job_cancels++;
        return false;
    }
    shell_printf(s, "chatter %05d ...........................................................................\n",
                 chatter_n++);
    return true;
}

// "fs": a full-screen program (raw mode): records the keys it gets, and the room it sees.
static int fs_keys[8], fs_n;
static int fs_room_min = 1 << 30;
static void fs_key(shell_t *s, int key, void *arg) {
    (void)s; (void)arg;
    if (fs_n < 8)
        fs_keys[fs_n++] = key;
}
static bool fs_job(shell_t *s, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {
        job_cancels++;
        return false;
    }
    int room = shell_write_space(s);
    if (room < fs_room_min)
        fs_room_min = room;
    return true;
}

// "ask": a question that isn't secret.
static int ask_answers;
static char ask_last[32];
static void on_ask(shell_t *s, char *answer, void *arg) {
    (void)s; (void)arg;
    ask_answers++;
    snprintf(ask_last, sizeof(ask_last), "%s", answer ? answer : "(none)");
}

static const shell_cmd_t commands[] = {
    {"job", NULL, NULL, NULL, 0}, {"logout", NULL, NULL, NULL, SHELL_SCREEN},   // as shell.c
    {"talk", NULL, NULL, NULL, 0},
    {"chatter", NULL, NULL, NULL, 0}, {"short", NULL, NULL, NULL, 0}, {"fs", NULL, NULL, NULL, 0}, {"ask", NULL, NULL, NULL, 0},
    {"sink", NULL, NULL, NULL, SHELL_STDIN},            // sink: reads a pipe until cancelled
    {"sh", NULL, NULL, NULL, SHELL_HIDDEN},
    {"fgx", NULL, NULL, NULL, SHELL_SCREEN | SHELL_HIDDEN},     // stands for fg and jobs
    {"say", NULL, NULL, NULL, SHELL_HIDDEN},
    {"passwd", NULL, NULL, NULL, SHELL_ROOT | SHELL_HIDDEN},
    {0}};
static const shell_cmd_t *const tables[] = {commands, NULL};

const shell_cmd_t *const *shell_command_tables(const shell_t *s) {   // as shell.c does
    return s->io->console && login_locked() ? NULL : tables;
}

const shell_cmd_t *const *shell_all_tables(void) {      // as shell.c does: whatever the lock
    return tables;
}

complete_dir_t shell_list_dir(shell_t *s, const char *dir, complete_entry_fn fn, void *arg) {
    (void)s; (void)dir; (void)fn; (void)arg;
    return COMPLETE_DIR_NONE;
}

void shell_page(shell_t *shell, const char *name, char *text, size_t len) {
    (void)shell; (void)name; (void)len;
    heap_release(HEAP_EDIT, text);          // not under test here
}

bool shell_page_growing(shell_t *s, const char *name, char *text, size_t len) {
    (void)s; (void)name; (void)text; (void)len;
    return false;                           // not under test here: paged when the job ends
}

// The lock was checked by run_line() (shell_core.c) on the raw line before it got here.
// "passwd": asks for the current password and checks it through login_check_password(), as
// shell.c's does; a right one gets to "New password" (#544).
static int passwd_rights;
static void passwd_right(shell_t *s) {
    passwd_rights++;
    shell_printf(s, "New password: ");
}
static void on_passwd_current(shell_t *s, char *answer, void *arg) {
    (void)arg;
    if (answer)
        login_check_password(s, answer, passwd_right);
}

bool shell_execute(shell_t *s, int argc, char **argv) {
    char cmd[SHELL_LINE_MAX + 2];
    if (!strcmp(argv[0], "sh")) {           // the real command (src/shell/script.c), on ff_fs
        script_command(s, argc, argv, &ff_fs);
        return true;
    }
    const char *args = words_join(argc, argv);
    snprintf(cmd, sizeof(cmd), args ? "%s %s" : "%s", argv[0], args);
    if (!strcmp(cmd, "job") || !strcmp(cmd, "sink")) {
        shell_run_job(s, endless_job, NULL);
        return true;
    }
    if (!strcmp(cmd, "talk")) {
        talk_next = 0;
        shell_run_job(s, talk_job, NULL);
        return true;
    }
    if (!strcmp(cmd, "short")) {
        short_until = now + 400;
        shell_run_job(s, short_job, NULL);
        return true;
    }
    if (!strcmp(cmd, "chatter")) {
        chatter_n = 0;
        shell_run_job(s, chatter_job, NULL);
        return true;
    }
    if (!strcmp(cmd, "fs")) {
        fs_n = 0;
        fs_room_min = 1 << 30;
        shell_run_raw(s, fs_job, fs_key, NULL);
        return true;
    }
    if (!strcmp(cmd, "ask")) {
        ask_answers = 0;
        shell_ask(s, "Continue? ", false, on_ask, NULL);
        return true;
    }
    if (!strcmp(cmd, "passwd")) {
        shell_ask(s, "Current console password: ", true, on_passwd_current, NULL);
        return true;
    }
    if (n_executed < 16)
        strcpy(executed[n_executed], cmd);
    n_executed++;
    if (!strcmp(cmd, "logout"))
        shell_logout(s);
    else
        shell_printf(s, "ran %s\n", cmd);
    return true;
}

// --- helpers -----------------------------------------------------------------------------------------

static void boot(const char *pw) {
    memset(&sh, 0, sizeof(sh));
    in_len = in_pos = out_len = 0;
    out[0] = '\0';
    now = 1000;
    password = pw;
    no_keys_why = NULL;
    begins = steps = aborts = opens = first_uses = n_executed = 0;
    failed_calls = failed_last = 0;
    auto_locks = 0;
    connected = true;
    idle_limit = 0;
    job_cancels = 0;
    stop_reason[0] = '\0';
    heap_free_now = 1u << 30;
    steps_needed = 3;
    begin_fails = false;
    shell_bind(&sh, &console_io, NULL);
    login_start(&sh, &hooks);
}

static void boot_kept(const char *pw) {
    boot(pw);
    count_calls = clear_calls = 0;
    begins = steps = aborts = opens = first_uses = 0;   // boot() started the console once already
    shell_bind(&sh, &console_io, NULL);
    out_len = 0;
    out[0] = '\0';
    login_start(&sh, &hooks_kept);
}

static void type(const char *text) {
    size_t n = strlen(text);
    CHECK(in_len + n < sizeof(in));
    memcpy(in + in_len, text, n);
    in_len += n;
}

// Run the main loop for a while (each pass 5 ms, as on the device): the shell, then the
// console's own lock, as main.c does.
static void run_ms(unsigned ms) {
    for (unsigned t = 0; t < ms; t += 5) {
        size_t before = in_pos;
        shell_poll(&sh);
        console_hold_poll();            // as main.c: the password shell while a command is held
        if (in_pos != before)
            login_activity();
        login_poll(&sh, connected, idle_limit);
        now += 5;
    }
}

static bool shown(const char *text) {
    return strstr(out, text) != NULL;
}

static void clear_out(void) {
    out_len = 0;
    out[0] = '\0';
}

// A question is up (the login's, or passwd's) and nothing runs: what is typed now is an answer.
static bool asking(void) {
    return sh.ask.fn != NULL && !shell_job_running(&sh);
}

// --- tests -------------------------------------------------------------------------------------------

// A locked console shows a password prompt and nothing else: no greeting, no version.
TEST(locked_console_shows_only_the_prompt) {
    boot("open sesame");
    CHECK(login_locked());
    CHECK(!strcmp(out, "\nPassword: "));
    CHECK(!shown("SOS"));
}

TEST(right_password_opens_and_greets) {
    boot("open sesame");
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK_EQ(opens, 1);
    CHECK_EQ(begins, 1);
    CHECK_EQ(steps, 3);                         // the check ran in slices
    CHECK(shown("Type 'help'"));
    CHECK(!shown("open sesame"));               // not echoed
    CHECK(!shown("wrong"));
    // Commands run from here on.
    type("uptime\r");
    run_ms(20);
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "uptime"));
}

TEST(nothing_runs_while_locked) {
    boot("open sesame");
    type("help\rconfig\rkey list\r");
    run_ms(8000);
    CHECK(login_locked());
    CHECK_EQ(n_executed, 0);                    // the first was a (wrong) password; the rest,
    CHECK(!shown("ran "));                      // typed during its check and wait, were
    CHECK(!shown("SOS"));                       // thrown away (#667)
    CHECK(!shown("config"));
    CHECK_EQ(login_failures(), 1);
    CHECK_EQ(failed_calls, 1);                  // reported for the log
    CHECK_EQ(failed_last, 1);
    CHECK(asking());
}

// Run until the board asks (at most `limit_ms`), then type an answer and let its check finish.
// Returns how long the question took to come, from now (#667: the wait comes before the prompt).
static unsigned answer_and_wait(const char *text, unsigned limit_ms) {
    unsigned waited = 0;
    while (!asking() && waited < limit_ms) {
        run_ms(5);
        waited += 5;
    }
    type(text);
    run_ms(50);                                 // let the check finish
    return waited;
}

TEST(wrong_password_asks_again_after_a_growing_delay) {
    boot("open sesame");
    CHECK(answer_and_wait("guess one\r", 5000) < 50);       // the first is checked at once
    CHECK(login_locked());
    CHECK(shown("wrong password\nnext try in 1 s\n"));
    CHECK_EQ(login_failures(), 1);

    // After a failure the next question comes after 1 s, then 2 s, then 4 s. (Each wait is
    // measured from 50 ms after the failure.)
    unsigned w = answer_and_wait("guess two\r", 5000);
    CHECK(w >= 900 && w <= 1000);
    CHECK_EQ(login_failures(), 2);
    w = answer_and_wait("guess three\r", 5000);
    CHECK(w >= 1900 && w <= 2000);
    CHECK_EQ(login_failures(), 3);

    // The right password can't be given before the delay is over either, and then opens.
    w = answer_and_wait("open sesame\r", 10000);
    CHECK(w >= 3900 && w <= 4000);
    CHECK(!login_locked());
    CHECK_EQ(login_failures(), 0);              // a good login clears the count
}

TEST(delay_is_capped) {
    boot("open sesame");
    static const unsigned want[] = { 0, 1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000 };
    for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        unsigned w = answer_and_wait("nope nope\r", 60000);
        CHECK(w + 100 >= want[i] && w <= want[i] + 50);
    }
    CHECK_EQ(login_failures(), 9);
    unsigned w = answer_and_wait("open sesame\r", 60000);
    CHECK(w >= 29900 && w <= 30050);
    CHECK(!login_locked());
}

// Ctrl-C at the prompt, an empty line, and Ctrl-D don't count as attempts and don't open.
TEST(ctrl_c_empty_and_ctrl_d_just_ask_again) {
    boot("open sesame");
    type("\x03");
    type("\r");
    type("abc\x03");
    type("\x04");
    run_ms(50);
    CHECK(login_locked());
    CHECK_EQ(begins, 0);
    CHECK_EQ(login_failures(), 0);
    CHECK_EQ(n_executed, 0);
    clear_out();
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
}

// Ctrl-C while a check runs drops it, and the answer stays counted with the delay it earns:
// interrupting checks is no way round the count. Ctrl-C during the wait doesn't skip the wait.
TEST(ctrl_c_during_the_check_or_the_delay) {
    boot("open sesame");
    steps_needed = 50;
    type("open sesame\r");
    run_ms(20);                                 // the check is under way
    CHECK_EQ(begins, 1);
    type("\x03");
    run_ms(20);
    CHECK_EQ(aborts, 1);
    CHECK(login_locked());
    CHECK_EQ(login_failures(), 1);              // counted when its check started

    CHECK(shown("^C\nnext try in 1 s\n"));      // it earned the wait

    steps_needed = 3;
    int before = begins;
    run_ms(200);                                // waiting out the 1 s delay
    type("\x03");                               // Ctrl-C doesn't end the wait
    run_ms(20);
    type("open sesame\r");                      // nor does typing ahead
    run_ms(300);
    CHECK_EQ(begins, before);
    CHECK(!asking());
    CHECK(login_locked());
    unsigned w = answer_and_wait("open sesame\r", 2000);
    CHECK(w >= 400 && w <= 500);                // the rest of the 1 s
    CHECK(!login_locked());
    CHECK_EQ(begins, before + 1);               // only the answer typed after the question
}

// #667: after a wrong answer "Password: " comes only once the delay is over, and the next answer
// is checked at once. What is typed meanwhile is neither echoed nor kept.
TEST(the_prompt_waits_and_typing_ahead_is_discarded) {
    boot("open sesame");
    answer_and_wait("guess\r", 100);
    clear_out();
    run_ms(500);
    CHECK(!shown("Password: "));                // held back
    type("open sesame\r");                      // typed during the wait
    run_ms(450);
    CHECK(!shown("Password: "));
    CHECK(!shown("open sesame"));               // not echoed
    run_ms(100);
    CHECK(shown("Password: "));                 // the wait is over
    CHECK(login_locked());                      // what was typed wasn't taken
    CHECK_EQ(begins, 1);
    CHECK_EQ(login_failures(), 1);
    int steps_before = steps;
    type("open sesame\r");
    run_ms(15);                                 // the line, the start, a slice: at once
    CHECK_EQ(begins, 2);
    CHECK(steps > steps_before);
    run_ms(50);
    CHECK(!login_locked());
}

// The typed password is wiped from the line buffer and from the pending copy once checked.
TEST(password_is_wiped_after_use) {
    boot("open sesame");
    type("hunter2 hunter2\r");
    run_ms(100);
    CHECK(strstr(sh.line, "hunter2") == NULL);
    CHECK_EQ(begun_with[0], '\0');              // login.c's pending copy
    for (size_t i = 0; i + 7 <= sizeof(sh.line); i++)
        CHECK(memcmp(sh.line + i, "hunter2", 7) != 0);
}

TEST(overlong_answer_is_wrong_without_a_check) {
    boot("open sesame");
    char longpw[LOGIN_PASSWORD_MAX + 12];
    memset(longpw, 'a', sizeof(longpw));
    longpw[sizeof(longpw) - 2] = '\r';
    longpw[sizeof(longpw) - 1] = '\0';
    type(longpw);
    run_ms(100);
    CHECK_EQ(begins, 0);
    CHECK_EQ(login_failures(), 1);
    CHECK(login_locked());
}

TEST(check_that_cannot_start_counts_as_wrong) {
    boot("open sesame");
    begin_fails = true;
    type("open sesame\r");
    run_ms(100);
    CHECK(login_locked());
    CHECK_EQ(login_failures(), 1);
}

// No password set: the console is open, and the first-use hook runs (it starts setup).
TEST(no_password_opens_into_first_use) {
    boot(NULL);
    CHECK(!login_locked());
    CHECK_EQ(first_uses, 1);
    CHECK_EQ(opens, 0);
    CHECK(shown("set a password first"));
    type("uptime\r");
    run_ms(20);
    CHECK_EQ(n_executed, 1);
}

TEST(logout_locks_the_console_again) {
    boot("open sesame");
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    clear_out();
    type("logout\r");
    run_ms(20);
    CHECK(login_locked());
    CHECK(shown("console locked"));
    CHECK(shown("Password: "));
    CHECK_EQ(auto_locks, 1);                    // the log says how the session ended
    CHECK(!strcmp(auto_why, "logout"));
    type("uptime\r");
    run_ms(100);
    CHECK_EQ(n_executed, 1);                    // only the logout ran
    answer_and_wait("open sesame\r", 1500);
    CHECK(!login_locked());
    // Ctrl-D on an empty line is a logout too.
    type("\x04");
    run_ms(20);
    CHECK(login_locked());
    CHECK_EQ(auto_locks, 2);
}

// Locking wipes the command history, so whoever logs in next can't press Up to see it.
TEST(locking_wipes_the_command_history) {
    boot("open sesame");
    type("open sesame\r");
    run_ms(100);
    type("key list\r");
    run_ms(20);
    CHECK(sh.hist.len > 0);
    type("logout\r");                           // `logout`
    run_ms(20);
    CHECK(login_locked());
    CHECK_EQ(sh.hist.len, 0);
    type("open sesame\r");
    run_ms(1500);
    CHECK(!login_locked());
    type("\x1b[A");                             // Up: nothing to recall
    run_ms(20);
    CHECK_EQ(sh.le.len, 0);
    type("uptime\r");
    run_ms(20);
    CHECK(sh.hist.len > 0);
    connected = false;                           // the terminal goes away
    run_ms(LOGIN_DISCONNECT_MS + 10);
    CHECK(login_locked());
    CHECK_EQ(sh.hist.len, 0);
}

TEST(logout_without_a_password_does_not_lock) {
    boot(NULL);
    type("logout\r");
    run_ms(20);
    CHECK(!login_locked());
    CHECK(shown("no console password is set"));
}

// Lines refused by the gate while locked (the question dropped) aren't offered by Up after login.
TEST(lines_typed_while_locked_are_not_in_the_history) {
    boot("open sesame");
    shell_cancel_question(&sh);                 // as if some code dropped it
    type("a password guess\r");
    run_ms(20);
    CHECK_EQ(n_executed, 0);
    CHECK(login_locked());
    type("open sesame\r");                      // the gate asked again
    run_ms(1500);
    CHECK(!login_locked());
    CHECK_EQ(sh.hist.len, 0);
    type("\x1b[A");
    run_ms(20);
    CHECK_EQ(sh.le.len, 0);
}

// The gate refuses a command line even if the password question isn't pending any more.
TEST(gate_holds_without_the_question) {
    boot("open sesame");
    shell_cancel_question(&sh);                 // as if some code dropped it
    type("config\r");
    run_ms(20);
    CHECK_EQ(n_executed, 0);
    CHECK(login_locked());
    type("open sesame\r");                      // the question is back
    run_ms(100);
    CHECK(!login_locked());
}

// No usable root secret: locked whatever the configuration says, with only the rescue commands.
TEST(no_keys_locks_with_rescue_commands_only) {
    memset(&sh, 0, sizeof(sh));
    in_len = in_pos = out_len = 0;
    now = 1000;
    password = NULL;                            // even with no password set
    no_keys_why = "the root secret can't be used";
    begins = opens = first_uses = n_executed = 0;
    shell_bind(&sh, &console_io, NULL);
    login_start(&sh, &hooks);
    CHECK(login_locked());
    CHECK_EQ(first_uses, 0);
    CHECK(shown("The console is locked: the root secret can't be used"));
    CHECK(!shown("Type 'help'"));

    type("config\rsetup\rkey add x\r");
    run_ms(50);
    CHECK_EQ(n_executed, 0);
    type("rootsecret\r");
    run_ms(20);
    CHECK_EQ(n_executed, 1);
    CHECK(!strcmp(executed[0], "rootsecret"));
    type("rootsecret forget\rreboot\r");
    run_ms(20);
    CHECK_EQ(n_executed, 3);
    type("rootsecret forget now\r");            // not exactly a rescue command
    run_ms(20);
    CHECK_EQ(n_executed, 3);
    // The lock comes before the line is split into words: a line that wouldn't split gets the
    // refusal, never a message about its quotes; quoting doesn't make a rescue command.
    clear_out();
    type("don't\r");
    run_ms(20);
    CHECK(shown("The console is locked: the root secret can't be used"));
    CHECK(!shown("unmatched quote"));
    type("'rootsecret' | wc\r");
    run_ms(20);
    CHECK_EQ(n_executed, 3);
    type("rootsecret  forget\r");              // the raw line, as before quoting
    run_ms(20);
    CHECK_EQ(n_executed, 3);
    CHECK(login_locked());
    CHECK_EQ(begins, 0);
    type("logout\r");
    run_ms(20);
    CHECK(login_locked());
}

// Tab offers nothing before the password, and echoes nothing there; a question some code dropped
// is put back before anything typed is shown.
TEST(tab_completes_nothing_while_locked) {
    boot("open sesame");
    clear_out();
    type("jo\t\t");
    run_ms(20);
    CHECK(!strcmp(out, ""));
    type("\x03");                               // drop "jo"
    run_ms(20);
    shell_cancel_question(&sh);                 // as if some code dropped it
    clear_out();
    run_ms(20);
    CHECK(shown("Password: "));
    clear_out();
    type("jo\t\t");
    run_ms(20);
    CHECK(!strcmp(out, ""));
    type("\x03");
    run_ms(20);
    CHECK(login_locked());
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    clear_out();
    type("jo\t");                               // open: Tab works
    run_ms(20);
    CHECK(!strcmp(out, "job "));
}

// --- the console locking itself ----------------------------------------------------------------------

static void open_console(void) {
    boot("open sesame");
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    clear_out();
}

// --- a command held behind the lock (#701) ---------------------------------------------------------

static void open_console_hold(void) {
    boot("open sesame");
    console_hold_init(&sh, &console_io, NULL);
    login_start(&sh, &hooks_hold);      // as boot(), with the hold
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    clear_out();
}

static int count_of(const char *text) {
    int n = 0;
    for (const char *p = out; (p = strstr(p, text)) != NULL; p += strlen(text))
        n++;
    return n;
}

static unsigned shells_now(void) {
    unsigned n = 0;
    while (shell_nth(n))
        n++;
    return n;
}

// The console locks itself while a command runs: the command goes on, nothing it prints shows
// while locked, keys at the password prompt (Ctrl-C too) don't reach it, and after the login
// what it printed is shown, then its own end and one prompt.
TEST(a_running_command_goes_on_behind_the_lock) {
    open_console_hold();
    type("talk\r");
    idle_limit = 1000;
    run_ms(1100);                               // ~200 lines, then the lock
    CHECK(login_locked());
    CHECK(shell_job_running(&sh));
    CHECK(console_held());
    CHECK_EQ(shells_now(), 2u);                 // the password shell is one of the shells
    CHECK(shown("console locked (idle): the command goes on, and what it prints is shown after "
                "the next login\n"));
    CHECK(shown("Password: "));
    int before = talk_next;
    clear_out();
    type("\x03");                               // Ctrl-C at the password prompt: not the job's
    run_ms(500);
    CHECK_EQ(job_cancels, 0);
    CHECK(talk_next > before);                  // still printing, into the hold
    CHECK(!shown("talk line"));
    CHECK(shown("Password: "));
    idle_limit = 0;
    type("open sesame\r");
    run_ms(5000);                               // the rest, paced by the terminal again
    CHECK(!login_locked());
    CHECK(!console_held());
    CHECK_EQ(shells_now(), 1u);                 // the password shell is gone
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    CHECK(shown("SOS"));                        // the greeting, before what was held
    CHECK(strstr(out, "SOS") < strstr(out, "talk line"));
    CHECK(shown("talk done\n"));
    CHECK_EQ(count_of("sos> "), 1);
    CHECK(!shown("bytes not shown"));
    CHECK_EQ(job_cancels, 0);
}

// Whether `text` is anywhere in the console's shell_t.
static bool in_shell(const char *text) {
    const char *b = (const char *)&sh;
    size_t n = strlen(text);
    for (size_t i = 0; i + n <= sizeof(sh); i++)
        if (!memcmp(b + i, text, n))
            return true;
    return false;
}

// The last line typed is kept nowhere in the shell once the console locks itself, nor after the
// next login.
TEST(the_last_line_is_not_kept_past_the_lock) {
    open_console_hold();
    type("say xq-last-line-words\r");
    run_ms(20);
    CHECK(in_shell("xq-last-line-words"));      // in the history, while open
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    idle_limit = 0;
    CHECK(!in_shell("xq-last-line-words"));
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK(!in_shell("xq-last-line-words"));
}

// A line refused while locked is kept nowhere in the shell either.
TEST(a_refused_line_is_not_kept) {
    open_console_hold();
    type("logout\r");
    run_ms(20);
    CHECK(login_locked());
    shell_cancel_question(&sh);                 // a prompt with no question: the gate's case
    type("say xq-refused-words\r");
    run_ms(20);
    CHECK(login_locked());
    CHECK(!in_shell("xq-refused-words"));
}

// A job that waits for room pauses when the hold is full and loses nothing: every line shows,
// once, in order, and no "not shown" note.
TEST(a_paced_command_pauses_when_the_hold_is_full) {
    open_console_hold();
    type("talk\r");
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    idle_limit = 0;
    int at_lock = talk_next;
    run_ms(10000);                              // long enough for all of it, if it didn't pause
    CHECK(talk_next < TALK_LINES);              // paused: the hold is full
    CHECK(talk_next - at_lock < CONSOLE_HOLD_BUF / 50 + 2);
    clear_out();
    type("open sesame\r");
    run_ms(5000);
    CHECK(shown("talk done\n"));
    CHECK(!shown("bytes not shown"));
    const char *p = out;
    for (int i = at_lock + 1; i < TALK_LINES; i++) {   // from the lock on, each line once, in order
        char line[24];
        snprintf(line, sizeof(line), "talk line %03d ", i);
        const char *q = strstr(p, line);
        CHECK(q != NULL);
        if (!q)
            break;
        CHECK(strstr(q + 1, line) == NULL);
        p = q;
    }
}

// Output that doesn't wait for room overflows the hold: the oldest goes, and the login shows
// how much, then the rest from a whole line.
TEST(output_that_does_not_wait_is_cut_and_said) {
    open_console_hold();
    type("chatter\r");
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    idle_limit = 0;
    clear_out();
    run_ms(1000);                               // 200 passes of 100 bytes: 20 KB into 4 KB
    CHECK(!shown("chatter"));                   // nothing of it while locked
    clear_out();
    type("open sesame\r");
    run_ms(100);
    CHECK(shown("bytes not shown ...]\n"));
    const char *note = strstr(out, "bytes not shown ...]\n");
    CHECK(note && !strncmp(note + strlen("bytes not shown ...]\n"), "chatter ", 8));
    type("\x03");
    run_ms(20);
    CHECK_EQ(job_cancels, 1);
}

// A question left open (not a password) waits behind the lock, and is asked again after it.
TEST(an_open_question_waits_behind_the_lock) {
    open_console_hold();
    type("ask\r");
    run_ms(20);
    CHECK(shown("Continue? "));
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    idle_limit = 0;
    type("yes\r");                             // at "Password: ": a wrong password, not the answer
    run_ms(100);
    CHECK_EQ(ask_answers, 0);
    run_ms(1100);                               // the delay the wrong one earned
    CHECK(!strstr(strstr(out, "console locked"), "Continue? "));    // not asked while locked
    clear_out();
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK(shown("Continue? "));                 // drawn again
    CHECK_EQ(ask_answers, 0);
    type("y\r");
    run_ms(20);
    CHECK_EQ(ask_answers, 1);
    CHECK(!strcmp(ask_last, "y"));
}

// A password question isn't held: `passwd`'s is dropped, as before.
TEST(a_password_question_is_not_held) {
    open_console_hold();
    type("passwd\r");
    run_ms(20);
    CHECK(shown("Current console password: "));
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    CHECK(!console_held());
    CHECK(shown("console locked (idle)\n"));
    idle_limit = 0;
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK(sh.ask.fn == NULL);
}

// Without the memory to hold it the command is ended, told why, and the console says so.
TEST(no_memory_to_hold_ends_the_command_and_says_so) {
    open_console_hold();
    type("job\r");
    run_ms(20);
    heap_free_now = 0;
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    CHECK(!console_held());
    CHECK_EQ(job_cancels, 1);
    CHECK(!strcmp(stop_reason, "the console locked"));
    CHECK(shown("console locked (idle): no memory to keep the command running, so it was "
                "stopped\n"));
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    CHECK_EQ(shells_now(), 1u);
    heap_free_now = 1u << 30;
    idle_limit = 0;
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
}

// A full-screen program draws nothing while held (no room), and redraws after the login.
TEST(a_full_screen_program_waits_and_redraws) {
    open_console_hold();
    type("fs\r");
    run_ms(20);
    clear_out();
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    // The alternate screen is left before anything else, so the page doesn't stay on the locked
    // screen, nor the note and the question get drawn inside it.
    CHECK(!strncmp(out, "\x1b[?25h\x1b[?7h\x1b[?1049l", 19));
    CHECK(strstr(out, "\x1b[?1049l") < strstr(out, "console locked"));
    idle_limit = 0;
    fs_room_min = 1 << 30;
    run_ms(100);
    CHECK_EQ(fs_room_min, 0);
    type("q\x03");                             // at the password prompt: not the program's keys
    run_ms(100);
    CHECK_EQ(fs_n, 0);
    run_ms(1100);
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK_EQ(fs_n, 1);
    CHECK_EQ(fs_keys[0], KEY_ATTACHED);
    CHECK_EQ(job_cancels, 0);
    shell_end(&sh);                             // Ctrl-C is a key in raw mode: end it directly
}

// The terminal unplugged while a command runs: held the same way.
// The hold's memory refused while the directory tables have it: they give it back and the
// command is held, not ended (#1088).
TEST(a_hold_short_of_memory_asks_the_directory_tables) {
    open_console_hold();
    type("job\r");
    run_ms(20);
    heap_free_now = 0;
    tables_hold = 1u << 30;
    reclaims = 0;
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    CHECK(console_held());
    CHECK_EQ(job_cancels, 0);
    CHECK_EQ(reclaims, 1);
    idle_limit = 0;
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK(shell_job_running(&sh));
    type("\x03");
    run_ms(20);
    CHECK_EQ(job_cancels, 1);
}

TEST(a_disconnect_holds_the_command_too) {
    open_console_hold();
    type("job\r");
    run_ms(20);
    connected = false;
    run_ms(LOGIN_DISCONNECT_MS + 10);
    CHECK(login_locked());
    CHECK(console_held());
    CHECK(strstr(auto_why, "disconnected") != NULL);
    connected = true;
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK(shell_job_running(&sh));
    CHECK_EQ(job_cancels, 0);
    type("\x03");
    run_ms(20);
    CHECK_EQ(job_cancels, 1);
    CHECK(!strcmp(stop_reason, "Ctrl-C"));
}

// A command that ends while held: its last words and the prompt were held, and show after the
// login, with the prompt drawn as the last line; the next command runs.
TEST(a_command_that_ends_while_held) {
    open_console_hold();
    type("short\r");
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    idle_limit = 0;
    run_ms(500);                                // it ends behind the lock
    CHECK(!shell_job_running(&sh));
    CHECK(!shown("short done"));
    clear_out();
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK(shown("short done\n"));
    CHECK(strstr(out, "SOS") < strstr(out, "short done"));
    size_t n = strlen(out);
    CHECK(n >= 5 && !strcmp(out + n - 5, "sos> "));    // the prompt, last
    clear_out();
    type("echo hi\r");
    run_ms(20);
    CHECK(shown("ran echo hi"));
}

// A line typed ahead while the command ran never runs: thrown away at the lock.
TEST(typed_ahead_lines_never_run) {
    open_console_hold();
    type("job\r");
    run_ms(20);
    type("echo typed ahead\r");                // waits for the job to end
    run_ms(20);
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    idle_limit = 0;
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    type("\x03");
    run_ms(50);
    CHECK_EQ(job_cancels, 1);
    CHECK(!shown("ran echo typed ahead"));
    CHECK_EQ(n_executed, 0);
}

// Held, back, held again: each time with a fresh password shell, freed after.
TEST(a_second_hold) {
    open_console_hold();
    type("job\r");
    run_ms(20);
    for (int round = 0; round < 2; round++) {
        idle_limit = 100;
        run_ms(150);
        CHECK(login_locked());
        CHECK(console_held());
        CHECK_EQ(shells_now(), 2u);
        idle_limit = 0;
        type("open sesame\r");
        run_ms(100);
        CHECK(!login_locked());
        CHECK(!console_held());
        CHECK_EQ(shells_now(), 1u);
        CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);
    }
    CHECK_EQ(job_cancels, 0);
    type("\x03");
    run_ms(20);
    CHECK_EQ(job_cancels, 1);
}

// The password shell is the login's: a wrong answer earns its delay, and an answer typed
// within it is thrown away, as on a console with nothing held; the command goes on.
TEST(wrong_and_early_answers_on_the_password_shell) {
    open_console_hold();
    type("job\r");
    run_ms(20);
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    idle_limit = 0;
    clear_out();
    type("guess\r");
    run_ms(100);
    CHECK(shown("wrong password\n"));
    CHECK(shown("next try in 1 s\n"));
    CHECK_EQ(login_failures(), 1u);
    type("open sesame\r");                     // within the delay: thrown away
    run_ms(1100);
    CHECK(login_locked());
    CHECK_EQ(begins, 2);                        // open_console_hold's login, and the guess
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
    CHECK_EQ(job_cancels, 0);
    CHECK(shell_job_running(&sh));
    type("\x03");
    run_ms(20);
}

TEST(disconnecting_the_terminal_locks) {
    open_console();
    run_ms(1000);
    CHECK(!login_locked());                     // connected and no idle limit: stays open
    connected = false;
    run_ms(LOGIN_DISCONNECT_MS - 10);
    CHECK(!login_locked());                     // not yet: it may be a glitch (#153)
    run_ms(20);
    CHECK(login_locked());
    CHECK_EQ(auto_locks, 1);
    CHECK(strstr(auto_why, "disconnected") != NULL);
    // The next terminal finds the password prompt, and commands don't run.
    connected = true;
    type("config\r");
    run_ms(100);
    CHECK_EQ(n_executed, 0);
    answer_and_wait("open sesame\r", 1500);
    CHECK(!login_locked());
    CHECK_EQ(auto_locks, 1);                    // reconnecting doesn't lock again
}

// The USB device configured again (another host, or the same one resetting it): an open console
// locks at once, even if the new host already holds the port open; a locked one stays as it is.
TEST(a_new_usb_configuration_locks_at_once) {
    open_console();
    connected = false;                          // the cable moves to another host...
    run_ms(100);
    connected = true;                           // ...which opens the port within the grace
    login_link_reset(&sh);
    CHECK(login_locked());
    CHECK_EQ(auto_locks, 1);
    CHECK(strstr(auto_why, "USB connection was reset") != NULL);
    run_ms(20);
    CHECK(shown("Password: "));
    type("config\r");
    run_ms(100);
    CHECK_EQ(n_executed, 0);
    login_link_reset(&sh);                      // already locked: nothing more
    CHECK_EQ(auto_locks, 1);
    answer_and_wait("open sesame\r", 1500);
    CHECK(!login_locked());
}

TEST(a_new_usb_configuration_without_a_password_does_nothing) {
    boot(NULL);
    run_ms(20);
    CHECK(!login_locked());
    login_link_reset(&sh);
    CHECK(!login_locked());
    CHECK_EQ(auto_locks, 0);
}

// The line state can read "disconnected" for a moment around a host reopening the port (#153):
// a drop that ends within LOGIN_DISCONNECT_MS, even right after a login, doesn't lock, and the
// next one is timed afresh.
TEST(a_short_drop_does_not_lock) {
    open_console();
    connected = false;                          // a glitch just after the login
    run_ms(20);
    connected = true;
    run_ms(2000);
    CHECK(!login_locked());
    CHECK_EQ(auto_locks, 0);
    for (int i = 0; i < 5; i++) {               // several, each shorter than the limit
        connected = false;
        run_ms(LOGIN_DISCONNECT_MS - 100);
        connected = true;
        run_ms(50);
    }
    CHECK(!login_locked());
    type("config\r");                           // the line runs as a command, not a password
    run_ms(100);
    CHECK_EQ(n_executed, 1);
    connected = false;                          // a real unplug still locks
    run_ms(LOGIN_DISCONNECT_MS + 10);
    CHECK(login_locked());
    CHECK_EQ(auto_locks, 1);
}

// A drop while locked doesn't count, so a login made while the terminal still reads
// disconnected (a password typed on the UART) isn't locked by it.
TEST(a_drop_while_locked_does_not_lock_the_next_login) {
    open_console();
    type("logout\r");
    run_ms(100);
    CHECK(login_locked());
    connected = false;
    run_ms(100);
    type("open sesame\r");
    run_ms(1500);
    CHECK(!login_locked());
    run_ms(3 * LOGIN_DISCONNECT_MS);
    CHECK(!login_locked());
}

TEST(idle_console_locks) {
    open_console();
    idle_limit = 60000;
    run_ms(59000);
    CHECK(!login_locked());
    run_ms(1500);
    CHECK(login_locked());
    CHECK(!strcmp(auto_why, "idle"));
    CHECK(shown("console locked (idle)"));
    CHECK(shown("Password: "));
}

TEST(typing_restarts_the_idle_time) {
    open_console();
    idle_limit = 60000;
    for (int i = 0; i < 5; i++) {
        run_ms(50000);
        type("x");                              // not even a whole command
    }
    CHECK(!login_locked());
    run_ms(61000);
    CHECK(login_locked());
}

// What was typed and not entered doesn't become part of the next person's first answer, and a
// running command is ended.
TEST(auto_lock_discards_input_and_ends_a_job) {
    open_console();
    type("key add ssh-ed25519 AAAA");           // half a command line
    run_ms(20);
    connected = false;
    run_ms(LOGIN_DISCONNECT_MS + 10);
    CHECK(login_locked());
    CHECK_EQ(sh.le.len, 0);
    for (size_t i = 0; i < sizeof(sh.line); i++)
        CHECK_EQ(sh.line[i], 0);
    for (size_t i = 0; i < sizeof(sh.le.text); i++)
        CHECK_EQ(sh.le.text[i], 0);
    connected = true;
    type("open sesame\r");
    run_ms(200);
    CHECK(!login_locked());                     // the password alone was the answer

    type("job\r");
    run_ms(20);
    CHECK(shell_job_running(&sh));
    idle_limit = 1000;
    run_ms(1200);
    CHECK(login_locked());
    CHECK_EQ(job_cancels, 1);
    CHECK(!shell_job_running(&sh));
    idle_limit = 0;
    type("open sesame\r");
    run_ms(200);
    CHECK(!login_locked());
}

// Background jobs (docs/design/jobs.md §3.7) go on behind the lock: the auto-lock ends only the
// foreground; a job that finishes meanwhile shows its notice after the login, never before.
TEST(background_jobs_go_on_behind_the_lock) {
    open_console();
    type("job &\r");                            // endless
    run_ms(20);
    connected = false;                          // the auto-lock: only the foreground ends
    run_ms(LOGIN_DISCONNECT_MS + 10);
    CHECK(login_locked());
    CHECK_EQ(job_cancels, 0);
    CHECK_EQ(sh.jobs.tab[0].state, SHELL_BG_RUNNING);
    connected = true;
    type("open sesame\r");
    run_ms(300);
    CHECK(!login_locked());
    type("short &\rlogout\r");                 // ends after 400 ms; logout locks at once
    run_ms(20);
    CHECK_EQ(sh.jobs.tab[1].state, SHELL_BG_RUNNING);
    CHECK(shell_locked(&sh));
    clear_out();
    run_ms(600);
    CHECK_EQ(job_cancels, 0);
    CHECK_EQ(sh.jobs.tab[0].state, SHELL_BG_RUNNING);
    CHECK_EQ(sh.jobs.tab[1].state, SHELL_BG_DONE);
    CHECK(!shown("[2]"));                       // nothing shown behind the lock
    connected = true;
    type("open sesame\r");
    run_ms(300);
    CHECK(!login_locked());
    CHECK(shown("[2] done: short"));
    shell_end(&sh);
    CHECK_EQ(job_cancels, 1);                   // the session's end ends the endless one
}

// A pending question (say, the middle of `setup`) is cancelled too (its callback hears NULL, so it
// frees what it holds, #731): its answer would otherwise be taken from the next person.
static int answers, cancels;
static void on_answer(shell_t *s, char *answer, void *arg) {
    (void)s;
    (void)arg;
    if (answer)
        answers++;
    else
        cancels++;
}

TEST(auto_lock_drops_a_pending_question) {
    open_console();
    answers = cancels = 0;
    shell_ask(&sh, "Wi-Fi network: ", false, on_answer, NULL);
    connected = false;
    run_ms(LOGIN_DISCONNECT_MS + 10);
    connected = true;
    type("open sesame\r");
    run_ms(200);
    CHECK_EQ(answers, 0);                       // never the password typed after
    CHECK_EQ(cancels, 1);
    CHECK(!login_locked());
}

// #880: Ctrl-D on an empty line at an open question that doesn't take end of input is a logout,
// which locks the console: the question's callback hears NULL first, as at the idle lock, and the
// last command line's copy is wiped. The next login's password is never taken as its answer.
TEST(ctrl_d_at_a_question_drops_it_before_the_lock) {
    open_console();
    answers = cancels = 0;
    snprintf(sh.job.pipe.name, sizeof(sh.job.pipe.name), "ask secret-arg-on-the-line");
    shell_ask(&sh, "Continue? ", false, on_answer, NULL);
    type("\x04");
    run_ms(50);
    CHECK(shown("console locked\n"));
    CHECK(login_locked());
    CHECK_EQ(cancels, 1);
    CHECK_EQ(answers, 0);
    CHECK(sh.job.pipe.name[0] == '\0');
    answer_and_wait("open sesame\r", 100);
    CHECK(!login_locked());
    CHECK_EQ(answers, 0);
    CHECK_EQ(cancels, 1);
    CHECK(sh.job.pipe.name[0] == '\0');
}

// Nothing to lock with: no password set. And a locked console isn't locked again.
TEST(no_auto_lock_without_a_password_or_when_locked) {
    boot(NULL);
    idle_limit = 1000;
    run_ms(3000);
    connected = false;
    run_ms(10);
    CHECK(!login_locked());
    CHECK_EQ(auto_locks, 0);
    boot("open sesame");
    idle_limit = 1000;
    clear_out();
    run_ms(5000);
    connected = false;
    run_ms(10);
    CHECK(login_locked());
    CHECK_EQ(auto_locks, 0);
    CHECK(!shown("console locked"));
}

// --- the count kept across reboots -------------------------------------------------------------------

// An answer is counted, durably, before its check begins.
TEST(kept_count_is_written_before_the_check) {
    kept = 0;
    boot_kept("open sesame");
    CHECK_EQ(login_failures(), 0);
    type("wrong one\r");
    run_ms(100);
    CHECK_EQ(begins, 1);
    CHECK_EQ(kept_at_begin, 1);                 // already there when the check started
    CHECK_EQ(kept, 1);
    CHECK_EQ(login_failures(), 1);
    CHECK_EQ(count_calls, 1);                   // once per answer, not again when it is wrong
}

// The reason for it: a reset while the check runs (the power pulled before "wrong password")
// leaves the answer counted, and the next boot starts with the wait it earned.
TEST(reset_during_a_check_counts_and_delays) {
    kept = 0;
    boot_kept("open sesame");
    steps_needed = 50;
    type("guess 1\r");
    run_ms(20);                                 // under way, undecided
    CHECK_EQ(begins, 1);
    boot_kept("open sesame");                   // reset
    CHECK_EQ(login_failures(), 1);
    CHECK(!strcmp(out, "\nnext try in 1 s\n")); // the first prompt waits (#667)
    type("open sesame\r");                      // typed ahead: discarded
    run_ms(900);
    CHECK_EQ(begins, 0);                        // the 1 s wait holds across the reset
    CHECK(!shown("Password: "));
    CHECK(login_locked());
    unsigned w = answer_and_wait("open sesame\r", 500);
    CHECK(w >= 50 && w <= 150);
    CHECK(!login_locked());
    CHECK_EQ(kept, 0);                          // a right answer clears what was kept
    CHECK_EQ(clear_calls, 1);
}

// Wrong answers, then a reset: the delays carry on from where they were, they don't start over.
TEST(reset_does_not_restart_the_delays) {
    kept = 0;
    boot_kept("open sesame");
    answer_and_wait("a\r", 100);
    answer_and_wait("b\r", 1200);
    answer_and_wait("c\r", 2200);
    CHECK_EQ(login_failures(), 3);
    CHECK_EQ(kept, 3);
    boot_kept("open sesame");                   // reset
    CHECK_EQ(login_failures(), 3);
    unsigned w = answer_and_wait("d\r", 5000);
    CHECK(w >= 3950 && w <= 4010);              // 4 s, the third failure's delay, from boot
    CHECK_EQ(begins, 1);
    CHECK_EQ(kept, 4);
    CHECK_EQ(login_failures(), 4);
    w = answer_and_wait("open sesame\r", 9000);
    CHECK(w >= 7900 && w <= 8000);              // 8 s after the fourth
    CHECK(!login_locked());
    CHECK_EQ(kept, 0);
    boot_kept("open sesame");                   // and a reset after a right answer starts clean
    CHECK_EQ(login_failures(), 0);
    type("open sesame\r");
    run_ms(100);
    CHECK(!login_locked());
}

// A kept count far beyond the cap waits the capped time, no longer.
TEST(kept_count_delay_is_capped) {
    kept = 5000;
    boot_kept("open sesame");
    CHECK(!strcmp(out, "\nnext try in 30 s\n"));
    unsigned w = answer_and_wait("open sesame\r", 40000);
    CHECK(w >= 29950 && w <= 30010);
    CHECK(!login_locked());
    CHECK_EQ(kept, 0);
}

// Ctrl-C during a check: counted and kept. An answer too long to be a password, and a check
// that can't start: counted and kept too.
TEST(kept_count_includes_interrupted_and_unchecked_answers) {
    kept = 0;
    boot_kept("open sesame");
    steps_needed = 50;
    type("guess\r");
    run_ms(20);
    type("\x03");
    run_ms(20);
    CHECK_EQ(kept, 1);
    steps_needed = 3;
    char longpw[LOGIN_PASSWORD_MAX + 3];
    memset(longpw, 'x', LOGIN_PASSWORD_MAX + 1);
    longpw[LOGIN_PASSWORD_MAX + 1] = '\r';
    longpw[LOGIN_PASSWORD_MAX + 2] = '\0';
    answer_and_wait(longpw, 1200);
    CHECK_EQ(kept, 2);
    begin_fails = true;
    answer_and_wait("anything\r", 2200);
    CHECK_EQ(kept, 3);
    CHECK_EQ(login_failures(), 3);
}

// Waiting, Ctrl-C during the wait, an empty line and Ctrl-D count nothing: no check started.
TEST(kept_count_ignores_what_never_reached_a_check) {
    kept = 2;
    boot_kept("open sesame");
    type("\r");
    type("\x03");
    type("\x04");
    run_ms(100);
    type("guess\r");
    run_ms(500);                                // inside the 2 s wait
    type("\x03");
    run_ms(50);
    CHECK_EQ(kept, 2);
    CHECK_EQ(count_calls, 0);
    CHECK_EQ(begins, 0);
}

// No password set: the console opens without a check, and a kept count changes nothing.
TEST(kept_count_without_a_password) {
    kept = 4;
    boot_kept(NULL);
    CHECK(!login_locked());
    CHECK_EQ(first_uses, 1);
    CHECK_EQ(kept, 4);
}

// A board that boots with a kept count and no password (the configuration was erased, say):
// the console is open, a password is set, the console is locked. The old count must not make
// the first wrong answer against the new password wait as if it were the fifth.
TEST(setting_a_password_starts_the_count_again) {
    kept = 4;
    boot_kept(NULL);                            // no password: open, 4 wrong answers kept
    CHECK(!login_locked());
    CHECK_EQ(login_failures(), 4);
    password = "new password";                  // `passwd` at the open console
    login_password_set();
    CHECK_EQ(login_failures(), 0);
    CHECK_EQ(kept, 0);                          // and in what is kept across reboots
    CHECK_EQ(clear_calls, 1);
    type("logout\r");
    run_ms(50);
    CHECK(login_locked());
    type("wrong\r");
    run_ms(100);
    CHECK_EQ(login_failures(), 1);
    unsigned w = answer_and_wait("new password\r", 2000);
    CHECK(w >= 900 && w <= 950);                // the first wrong answer's 1 s, no more
    CHECK(!login_locked());
    // Without a kept count (the hooks absent) it is harmless.
    boot("pw");
    login_password_set();
    CHECK_EQ(login_failures(), 0);
}

// --- passwd's current password (#544) ---------------------------------------------------------

// Log in, then run passwd: the prompt for the current password is up.
static void open_and_passwd(void) {
    answer_and_wait("open sesame\r", 5000);
    CHECK(!login_locked());
    passwd_rights = 0;
    clear_out();
    type("passwd\r");
    run_ms(10);
    CHECK(shown("Current console password: "));
}

// A command's current-password check is a login answer: counted before the check, checked in
// slices; the right one clears the count and goes on. There is no prompt to hold back (#667), so
// an answer within the delay a wrong one earned is refused at once, unchecked and uncounted,
// with the time left.
TEST(passwd_checks_the_current_password_as_a_login) {
    boot_kept("open sesame");
    open_and_passwd();
    CHECK_EQ(answer_and_wait("guess one\r", 5000) < 50, true);    // the first at once
    CHECK(shown("wrong password\n"));
    CHECK(!shown("next try"));                  // back to the command prompt, not a wait
    CHECK_EQ(login_failures(), 1u);
    CHECK_EQ(kept, 1u);                         // counted durably, as a login answer is
    CHECK_EQ(failed_last, 1u);
    CHECK(!login_locked());                     // a command's check doesn't lock the console
    CHECK(!shown("Password: "));                // nor asks the login question
    CHECK(!shell_job_running(&sh));

    clear_out();
    type("passwd\r");
    run_ms(10);
    int before = begins;
    answer_and_wait("open sesame\r", 100);      // 0.1 s after: too soon
    CHECK(shown("too soon after a wrong password: try again in 1 s\n"));
    CHECK_EQ(begins, before);                   // not checked
    CHECK_EQ(login_failures(), 1u);             // nor counted
    CHECK_EQ(passwd_rights, 0);

    run_ms(1000);
    type("passwd\r");
    run_ms(10);
    answer_and_wait("guess two\r", 100);        // the delay is over: checked at once
    CHECK_EQ(begins, before + 1);
    CHECK_EQ(login_failures(), 2u);
    clear_out();
    type("passwd\r");
    run_ms(1000);                               // 2 s now
    answer_and_wait("open sesame\r", 100);
    CHECK(shown("try again in 1 s\n"));
    CHECK(steps > 0);                           // the checks ran as a job, in slices
    run_ms(1000);
    type("passwd\r");
    run_ms(10);
    answer_and_wait("open sesame\r", 100);
    CHECK_EQ(passwd_rights, 1);
    CHECK(shown("New password: "));
    CHECK_EQ(login_failures(), 0u);
    CHECK_EQ(kept, 0u);
}

// Ctrl-C during the current password's check: dropped and counted, with its delay; back at the
// prompt, the console open.
TEST(passwd_ctrl_c_during_the_check) {
    boot("open sesame");
    open_and_passwd();
    steps_needed = 50;
    type("open sesame\r");
    run_ms(20);                                 // under way
    CHECK_EQ(begins, 2);
    type("\x03");
    run_ms(50);
    CHECK_EQ(aborts, 1);
    CHECK(!login_locked());
    CHECK_EQ(passwd_rights, 0);
    CHECK_EQ(login_failures(), 1u);
    CHECK(!shell_job_running(&sh));
    clear_out();
    type("job\x03");                           // the prompt takes commands again
    run_ms(20);
    CHECK(shown("job"));
    steps_needed = 3;
    clear_out();
    type("passwd\r");
    run_ms(10);
    answer_and_wait("open sesame\r", 100);
    CHECK(shown("too soon after a wrong password"));     // its 1 s holds
}

// A delay that ends past 2^32 ms (49.7 days of uptime) still ends: the clock is 64 bits (#544).
TEST(a_delay_across_the_32_bit_ms_wrap_ends) {
    boot("open sesame");
    now = (1ull << 32) - 100;
    for (int i = 0; i < 6; i++)
        answer_and_wait("nope nope\r", 60000);  // the delay is 30 s from here on
    CHECK(now > (1ull << 32));
    unsigned w = answer_and_wait("open sesame\r", 60000);
    CHECK(w >= 29900 && w <= 30050);
    CHECK(!login_locked());
}

// --- the question held back after a lock within the delay (#667 review) -------------------------

// Open the console, then give passwd one wrong current password: a 1 s delay runs, the console
// still open.
static void open_with_a_delay(void) {
    boot("open sesame");
    open_and_passwd();
    answer_and_wait("guess\r", 100);
    CHECK(shown("wrong password\n"));
    CHECK(!login_locked());
    clear_out();
}

// No "sos> " on a locked console, "next try" said once, and "Password: " only after the delay.
static void check_held_back(unsigned waited_ms) {
    CHECK(login_locked());
    CHECK(!shown("sos> "));
    CHECK(!shown("Password: "));
    const char *n = strstr(out, "next try in 1 s\n");
    CHECK(n != NULL);
    CHECK(n == NULL || strstr(n + 1, "next try") == NULL);
    run_ms(1000 - waited_ms - 100);
    CHECK(!shown("Password: "));
    run_ms(200);
    CHECK(shown("Password: "));
    CHECK(!shown("sos> "));
    answer_and_wait("open sesame\r", 100);
    CHECK(!login_locked());
}

TEST(logout_within_the_delay_holds_the_question) {
    open_with_a_delay();
    type("logout\r");
    run_ms(50);
    CHECK(shown("console locked\n"));
    check_held_back(50);
}

// Ctrl-D at sos> is a logout: the rest of what was typed goes to the login's job, and no prompt.
TEST(ctrl_d_within_the_delay_holds_the_question) {
    open_with_a_delay();
    type("\x04" "open sesame\r");               // and a password in the same chunk
    run_ms(50);
    CHECK(shown("console locked\n"));
    CHECK(!shown("open sesame"));
    check_held_back(50);
    CHECK_EQ(begins, 3);                        // the login, the passwd guess, the last answer
}

// `logout` in a line with other commands is refused before it does anything: the console stays
// open, at either end of the line.
TEST(logout_in_a_pipeline_is_refused) {
    open_with_a_delay();
    type("logout | sink\r");
    run_ms(50);
    CHECK(shown("logout: not in a pipeline"));
    CHECK(!login_locked());
    CHECK(!shown("console locked"));
    clear_out();
    type("say x | logout\r");
    run_ms(50);
    CHECK(shown("logout: doesn't read a pipe"));
    CHECK(!login_locked());
    clear_out();
    type("logout | head 1\r");
    run_ms(50);
    CHECK(shown("logout: not in a pipeline"));
    CHECK(!login_locked());
    clear_out();
    type("logout\r");                           // alone it still locks
    run_ms(50);
    CHECK(shown("console locked\n"));
    CHECK(login_locked());
}

// #887: `logout &` is refused before it starts, because `logout` runs only in the foreground
// (SHELL_SCREEN, as shell.c registers it): the login never asks from a background entry. Nothing
// is left in the background, also within a wrong answer's delay, and `logout` alone still locks.
static int bg_count_of(const shell_t *s) {
    int n = 0;
    for (int i = 0; i < SHELL_BG_MAX; i++)
        n += s->jobs.tab[i].state != SHELL_BG_FREE;
    return n;
}

TEST(logout_in_the_background_is_refused) {
    open_console();
    type("logout &\r");
    run_ms(200);
    CHECK(shown("&: logout runs only in the foreground"));
    CHECK(!login_locked());
    CHECK(!shown("console locked"));
    CHECK_EQ(bg_count_of(&sh), 0);
    shell_end(&sh);
    open_with_a_delay();
    type("logout &\r");
    run_ms(200);
    CHECK(shown("&: logout runs only in the foreground"));
    CHECK(!login_locked());
    CHECK_EQ(bg_count_of(&sh), 0);
    clear_out();
    type("logout\r");
    run_ms(50);
    CHECK(shown("console locked\n"));
    CHECK(login_locked());
}

// The table above stands for shell.c's: `logout`'s flags there (read from the source) are the
// ones it has here, so the test above sees the board's refusal (#887 came from a gap here).
static const struct {
    const char *name;
    unsigned flag;
} flag_names[] = {
    {"SHELL_ROOT", SHELL_ROOT}, {"SHELL_CONSOLE", SHELL_CONSOLE}, {"SHELL_HIDDEN", SHELL_HIDDEN},
    {"SHELL_PATH", SHELL_PATH},
    {"SHELL_DIR", SHELL_DIR}, {"SHELL_STDIN", SHELL_STDIN}, {"SHELL_NOSPACE", SHELL_NOSPACE},
    {"SHELL_VALUES", SHELL_VALUES}, {"SHELL_SCREEN", SHELL_SCREEN},
};

TEST(logout_has_shell_c_flags) {
    FILE *f = fopen(SHELL_C, "r");
    CHECK(f != NULL);
    if (!f)
        return;
    char line[512];
    bool found = false;
    unsigned want = 0;
    while (!found && fgets(line, sizeof(line), f)) {
        const char *at = strstr(line, "{\"logout\",");
        if (!at)
            continue;
        found = true;
        const char *end = strchr(at, '}');
        for (const char *p = at; end && (p = strstr(p, "SHELL_")) && p < end;) {
            size_t n = strspn(p, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_");
            bool known = false;
            for (size_t i = 0; i < sizeof(flag_names) / sizeof(flag_names[0]); i++)
                if (strlen(flag_names[i].name) == n && !strncmp(p, flag_names[i].name, n)) {
                    want |= flag_names[i].flag;
                    known = true;
                }
            CHECK(known);                       // a flag this test doesn't know yet: add it
            p += n;
        }
    }
    fclose(f);
    CHECK(found);
    unsigned have = 0;
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++)
        if (commands[i].name && !strcmp(commands[i].name, "logout"))
            have = commands[i].flags;
    CHECK_EQ(have, want);
    CHECK(want & SHELL_SCREEN);
}

// The question gone from a locked console with nothing running: put back at the next poll, and
// what is typed meanwhile is never shown.
TEST(a_dropped_question_is_put_back) {
    open_with_a_delay();
    run_ms(1100);                               // past the delay
    type("logout\r");
    run_ms(50);
    CHECK(shown("Password: "));
    shell_cancel_question(&sh);
    clear_out();
    run_ms(50);
    CHECK(shown("Password: "));
    CHECK(!shown("sos> "));
    type("open sesame\r");
    run_ms(100);
    CHECK(!shown("open sesame"));
    CHECK(!login_locked());
}

// The console locking itself (idle) within the delay: the question waits too.
TEST(auto_lock_within_the_delay_holds_the_question) {
    open_with_a_delay();
    idle_limit = 200;
    run_ms(250);
    CHECK_EQ(auto_locks, 1);
    CHECK(shown("console locked (idle)\n"));
    idle_limit = 0;
    check_held_back(250);
}

// The gate within the delay: a line reaching the shell while locked asks again, held back.
TEST(gate_within_the_delay_holds_the_question) {
    open_with_a_delay();
    type("logout\r");
    run_ms(1100);                               // the delay ends: the question is up
    CHECK(shown("Password: "));
    answer_and_wait("guess two\r", 100);        // wrong: 2 s
    run_ms(2100);
    shell_cancel_question(&sh);                 // the question gone somehow (as gate_holds_...)
    clear_out();
    answer_and_wait("guess two\r", 100);        // would be wrong; just a line at the gate now
    CHECK_EQ(n_executed, 1);                    // only the logout ever ran
    CHECK(login_locked());
    CHECK(shown("Password: "));                 // no delay left: asked at once
}

// Raw mode wipes what it read: a right password with a secret typed after it in the same chunk.
TEST(raw_mode_wipes_typed_ahead_secrets) {
    boot("open sesame");
    type("open sesame\rNEWSECRETPW\r");
    run_ms(200);
    CHECK(!login_locked());
    const char *p = (const char *)&sh;
    for (size_t i = 0; i + 11 <= sizeof(sh); i++)
        CHECK(memcmp(p + i, "NEWSECRETPW", 11) != 0);
    CHECK_EQ(n_executed, 0);                    // dropped with the check (accepted, #667)
}

// --- a script behind the lock (#685) -----------------------------------------------------------

// A script is a job: it goes on behind the lock, its output held. A line that asks a question
// there stops it as anywhere ("asks a question"): it doesn't wait for the login, and what is
// typed at the lock's password prompt is never its answer.
TEST(a_script_question_behind_the_lock_stops_it) {
    open_console_hold();
    ff_reset();
    ff_put("/x.sh", "short\nask\njob\n");
    type("sh x.sh\r");
    idle_limit = 100;
    run_ms(150);                                // the lock, while `short` runs
    CHECK(login_locked());
    CHECK(console_held());
    idle_limit = 0;
    type("yes\r");                              // at "Password: ": a wrong password
    run_ms(1500);                               // short ends, ask asks: the script stops
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(ask_answers, 1);                   // told it was cancelled, never "yes"
    CHECK(!strcmp(ask_last, "(none)"));
    CHECK(!shown("short done"));                // held, not shown while locked
    CHECK(!shown("asks a question"));
    clear_out();
    type("open sesame\r");
    run_ms(200);
    CHECK(!login_locked());
    CHECK(shown("short done\nsh: x.sh:2: ask asks a question; stopped\n"));
    CHECK(!shown("Continue? "));
    CHECK_EQ(job_cancels, 0);                   // `job` (line 3) never started
    CHECK(sh.ask.fn == NULL);
}

// A `passwd` line behind the lock: its secret question ends the script at once. No password
// check runs for it, and the password typed at the lock's prompt goes to the login, not to it.
TEST(a_script_passwd_behind_the_lock_ends_it) {
    open_console_hold();
    ff_reset();
    ff_put("/x.sh", "short\npasswd\njob\n");
    passwd_rights = 0;
    type("sh x.sh\r");
    idle_limit = 100;
    run_ms(150);
    CHECK(login_locked());
    CHECK(console_held());
    idle_limit = 0;
    int begins_before = begins;
    run_ms(1000);                               // short ends, passwd asks: the script stops
    CHECK(!shell_job_running(&sh));
    CHECK(sh.ask.fn == NULL && !sh.ask.secret);
    CHECK_EQ(begins, begins_before);            // no password check began
    clear_out();
    type("open sesame\r");                      // the login's, and only the login's
    run_ms(200);
    CHECK(!login_locked());
    CHECK_EQ(begins, begins_before + 1);
    CHECK_EQ(passwd_rights, 0);                 // never reached "New password"
    CHECK(shown("sh: x.sh:2: passwd asks a question; stopped\n"));
    CHECK(!shown("Current console password: "));
    CHECK(!shown("New password"));
    CHECK_EQ(job_cancels, 0);
    CHECK(sh.ask.fn == NULL);
}

// A script checked behind the lock is checked as anywhere (the Reviewer's probes L and F on
// #740): a nested script started there, and a check that the lock came in the middle of, refuse
// a full-screen-only line, and it never runs.
TEST(a_script_checked_behind_the_lock_is_checked_fully) {
    open_console_hold();
    ff_reset();
    ff_put("/a.sh", "short\nsh b.sh\n");
    ff_put("/b.sh", "say b\nfgx\n");
    n_executed = 0;
    type("sh a.sh\r");
    idle_limit = 100;
    run_ms(150);                                // locked while `short` runs
    CHECK(login_locked());
    idle_limit = 0;
    run_ms(1000);                               // b.sh is started and checked behind the lock
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(n_executed, 0);                    // neither `say b` nor `fgx`
    clear_out();
    type("open sesame\r");
    run_ms(200);
    CHECK(shown("sh: b.sh:2: fgx runs only at the prompt: not in a script; nothing ran\n"));
    CHECK(shown("sh: a.sh:2: sh failed; stopped\n"));
    CHECK_EQ(heap_tag_used(HEAP_SHELL), 0u);

    static char text[8192];                     // 600 comments: the check spans ~38 passes
    text[0] = '\0';
    for (int i = 0; i < 600; i++)
        strcat(text, "# comment\n");
    strcat(text, "fgx\n");
    ff_put("/c.sh", text);
    n_executed = 0;
    type("sh c.sh\r");
    idle_limit = 100;
    run_ms(150);                                // the lock comes during the check
    CHECK(login_locked());
    CHECK(shell_job_running(&sh));
    idle_limit = 0;
    run_ms(1000);
    CHECK(!shell_job_running(&sh));
    CHECK_EQ(n_executed, 0);
    clear_out();
    type("open sesame\r");
    run_ms(200);
    CHECK(shown("sh: c.sh:601: fgx runs only at the prompt: not in a script; nothing ran\n"));
}

// A script line of two commands (`a | b`, b reading the pipe) runs behind the lock as anywhere:
// in a held foreground script and in a background one after `logout` (#759).
TEST(a_script_chain_behind_the_lock_runs) {
    open_console_hold();
    ff_reset();
    ff_put("/x.sh", "short\nsay x | sink\nsay after\n");
    n_executed = 0;
    type("sh x.sh\r");
    idle_limit = 100;
    run_ms(150);                                // the lock, while `short` runs
    CHECK(login_locked());
    CHECK(console_held());
    idle_limit = 0;
    run_ms(1500);                               // short ends; line 2 starts (sink is endless)
    CHECK(shell_job_running(&sh));
    CHECK(n_executed >= 1 && !strcmp(executed[0], "say x"));
    clear_out();
    type("open sesame\r");
    run_ms(300);
    CHECK(!login_locked());
    CHECK(shown("short done"));
    CHECK(!shown("not a filter"));
    CHECK(!shown("stopped"));
    shell_end(&sh);                             // ends the endless sink
    run_ms(20);
}

TEST(a_background_script_chain_behind_logout_runs) {
    open_console();
    ff_reset();
    ff_put("/x.sh", "short\nsay x | sink\nsay after\n");
    n_executed = 0;
    type("sh x.sh &\rlogout\r");
    run_ms(1500);
    CHECK(login_locked());
    CHECK_EQ(sh.jobs.tab[0].state, SHELL_BG_RUNNING);  // line 2's endless sink was started
    CHECK(n_executed == 2 && !strcmp(executed[0], "logout") && !strcmp(executed[1], "say x"));
    clear_out();
    type("open sesame\r");
    run_ms(300);
    CHECK(!login_locked());
    CHECK(!shown("not a filter"));
    CHECK(!shown("failed"));
    shell_end(&sh);
}

// A background chain checks its own entry's question: one the foreground has open meanwhile
// isn't the chain's.
TEST(a_background_chain_checks_its_own_question) {
    open_console();
    ff_reset();
    ff_put("/x.sh", "short\nsay x | sink\n");
    n_executed = 0;
    type("sh x.sh &\rask\r");
    run_ms(1500);                               // short ends; line 2 starts behind the question
    CHECK_EQ(sh.jobs.tab[0].state, SHELL_BG_RUNNING);
    CHECK(sh.ask.fn == on_ask);
    CHECK_EQ(ask_answers, 0);
    CHECK(!shown("not in a pipeline"));
    type("yes\r");
    run_ms(20);
    CHECK_EQ(ask_answers, 1);
    CHECK(!strcmp(ask_last, "yes"));
    shell_end(&sh);
}

TEST_MAIN(
    RUN(locked_console_shows_only_the_prompt);
    RUN(right_password_opens_and_greets);
    RUN(nothing_runs_while_locked);
    RUN(wrong_password_asks_again_after_a_growing_delay);
    RUN(delay_is_capped);
    RUN(ctrl_c_empty_and_ctrl_d_just_ask_again);
    RUN(ctrl_c_during_the_check_or_the_delay);
    RUN(the_prompt_waits_and_typing_ahead_is_discarded);
    RUN(logout_within_the_delay_holds_the_question);
    RUN(ctrl_d_within_the_delay_holds_the_question);
    RUN(logout_in_a_pipeline_is_refused);
    RUN(logout_in_the_background_is_refused);
    RUN(logout_has_shell_c_flags);
    RUN(a_dropped_question_is_put_back);
    RUN(auto_lock_within_the_delay_holds_the_question);
    RUN(gate_within_the_delay_holds_the_question);
    RUN(raw_mode_wipes_typed_ahead_secrets);
    RUN(password_is_wiped_after_use);
    RUN(overlong_answer_is_wrong_without_a_check);
    RUN(check_that_cannot_start_counts_as_wrong);
    RUN(no_password_opens_into_first_use);
    RUN(logout_locks_the_console_again);
    RUN(locking_wipes_the_command_history);
    RUN(lines_typed_while_locked_are_not_in_the_history);
    RUN(logout_without_a_password_does_not_lock);
    RUN(gate_holds_without_the_question);
    RUN(no_keys_locks_with_rescue_commands_only);
    RUN(tab_completes_nothing_while_locked);
    RUN(disconnecting_the_terminal_locks);
    RUN(a_short_drop_does_not_lock);
    RUN(a_new_usb_configuration_locks_at_once);
    RUN(a_new_usb_configuration_without_a_password_does_nothing);
    RUN(a_drop_while_locked_does_not_lock_the_next_login);
    RUN(idle_console_locks);
    RUN(typing_restarts_the_idle_time);
    RUN(auto_lock_discards_input_and_ends_a_job);
    RUN(background_jobs_go_on_behind_the_lock);
    RUN(auto_lock_drops_a_pending_question);
    RUN(ctrl_d_at_a_question_drops_it_before_the_lock);
    RUN(no_auto_lock_without_a_password_or_when_locked);
    RUN(kept_count_is_written_before_the_check);
    RUN(reset_during_a_check_counts_and_delays);
    RUN(reset_does_not_restart_the_delays);
    RUN(kept_count_delay_is_capped);
    RUN(kept_count_includes_interrupted_and_unchecked_answers);
    RUN(kept_count_ignores_what_never_reached_a_check);
    RUN(kept_count_without_a_password);
    RUN(setting_a_password_starts_the_count_again);
    RUN(passwd_checks_the_current_password_as_a_login);
    RUN(passwd_ctrl_c_during_the_check);
    RUN(a_delay_across_the_32_bit_ms_wrap_ends);
    RUN(a_running_command_goes_on_behind_the_lock);
    RUN(the_last_line_is_not_kept_past_the_lock);
    RUN(a_refused_line_is_not_kept);
    RUN(a_paced_command_pauses_when_the_hold_is_full);
    RUN(output_that_does_not_wait_is_cut_and_said);
    RUN(an_open_question_waits_behind_the_lock);
    RUN(a_password_question_is_not_held);
    RUN(no_memory_to_hold_ends_the_command_and_says_so);
    RUN(a_full_screen_program_waits_and_redraws);
    RUN(a_hold_short_of_memory_asks_the_directory_tables);
    RUN(a_disconnect_holds_the_command_too);
    RUN(a_command_that_ends_while_held);
    RUN(typed_ahead_lines_never_run);
    RUN(a_second_hold);
    RUN(wrong_and_early_answers_on_the_password_shell);
    RUN(a_script_question_behind_the_lock_stops_it);
    RUN(a_script_passwd_behind_the_lock_ends_it);
    RUN(a_script_checked_behind_the_lock_is_checked_fully);
    RUN(a_script_chain_behind_the_lock_runs);
    RUN(a_background_script_chain_behind_logout_runs);
    RUN(a_background_chain_checks_its_own_question);
)
