// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The console's lock (see login.h).

#include "shell/login.h"

#include <string.h>

#include "core/loopwake.h"

static const login_hooks_t *hooks;
static bool locked = true;              // locked until login_start() decides otherwise
static unsigned failures;               // answers counted since the last right one
static uint64_t not_before;             // no check starts before this time (ms)
static char pending[LOGIN_PASSWORD_MAX + 1];    // the answer, from typed until its check starts
static bool have_pending, checking;
// The answer being checked is the current password for a command at the open console
// (login_check_password()): this runs after a right one; a wrong one goes back to the prompt.
static void (*then_fn)(shell_t *sh);
static uint64_t last_activity;          // when something was last typed (ms)
static bool was_connected;
static bool dropping;                   // the terminal went away and hasn't come back yet ...
static uint64_t drop_since;             // ... since this time (ms)
static shell_t *console_sh;             // the console's shell
static shell_t *asker;                  // the shell that asks for the password: the console's,
                                        // or while a command is held, the hook's (#701)

static void wipe(void *p, size_t len) {
    volatile char *v = p;
    while (len--)
        *v++ = 0;
}

// After the nth wrong answer in a row: 1 s, 2 s, 4 s ... up to 30 s. With the hooks for it the
// count is kept across reboots, so a reset doesn't shorten the wait. Whoever can rewrite the
// flash can still reset a count kept there; every check costs its slow derivation regardless.
static uint32_t delay_ms(unsigned n) {
    if (n == 0)
        return 0;
    return n > 5 ? 30000 : 1000u << (n - 1);
}

static void on_password(shell_t *sh, char *answer, void *arg);

// An answer is counted when its check starts, not when it turns out wrong: if the board is
// reset in between, the count already has it.
static void count_attempt(void) {
    failures++;
    if (hooks->count_attempt)
        hooks->count_attempt();
}

// The wait and the check run as one job in raw input mode (shell_run_raw), so that nothing typed
// meanwhile is echoed or kept: keys go to on_key(), which drops them, and Ctrl-C is a key there,
// not the end of the job (#667). Its phases:
// - waiting: a wrong answer earned a delay; "Password: " is held back until not_before, then
//   what was typed is discarded and the question asked. The next answer is checked at once.
// - an answer in `pending`: counted, then its check started;
// - checking: the check in slices, until it's decided.
static bool waiting;
static bool done;                       // a command's check that Ctrl-C dropped: end the job

// Whole seconds left of the wait, rounded up.
static unsigned secs_left(void) {
    uint64_t now = hooks->now_ms();
    return now < not_before ? (unsigned)((not_before - now + 999) / 1000) : 0;
}

static void ask_now(shell_t *sh) {
    shell_ask(sh, "Password: ", true, on_password, NULL);
}

// In the job: hold the prompt back until not_before (said, so a long wait doesn't look hung).
static void start_wait(shell_t *sh) {
    waiting = true;
    shell_printf(sh, "next try in %u s\n", secs_left());
}

// A wrong answer, in the job. False when the job ends (a command's check goes back to the
// prompt), true when it goes on to wait before asking again.
static bool wrong(shell_t *sh) {
    not_before = hooks->now_ms() + delay_ms(failures);
    if (hooks->failed)
        hooks->failed(failures);
    shell_printf(sh, "wrong password\n");
    if (then_fn) {
        then_fn = NULL;
        return false;
    }
    start_wait(sh);
    return true;
}

// Keys while the job runs: all dropped. Ctrl-C during a check drops the check, and the answer
// stays counted and earns its delay, like a wrong one: interrupting every check would otherwise
// be a way round the count. Ctrl-C during the wait doesn't shorten it.
static void on_key(shell_t *sh, int key, void *arg) {
    (void)arg;
    if (key != 0x03 || !checking)
        return;
    hooks->check_abort();
    checking = false;
    not_before = hooks->now_ms() + delay_ms(failures);
    shell_printf(sh, "^C\n");
    if (then_fn) {                      // a command's check: back to the prompt
        then_fn = NULL;
        done = true;
    } else {
        start_wait(sh);
    }
}

static bool login_job(shell_t *sh, void *arg, bool cancel) {
    (void)arg;
    if (cancel) {                       // the session ended, or the console locked itself
        if (checking) {
            hooks->check_abort();       // counted, and its delay earned, as for Ctrl-C
            not_before = hooks->now_ms() + delay_ms(failures);
        }
        checking = waiting = done = have_pending = false;
        wipe(pending, sizeof(pending));
        if (then_fn)
            then_fn = NULL;
        else if (hooks->now_ms() >= not_before)
            ask_now(sh);
        // else not yet: a cancelled job can't start the wait itself (the shell clears its job
        // after the cancel), so login_poll() asks, holding the question back, once no job runs
        return false;
    }
    if (done) {
        done = false;
        return false;
    }
    if (waiting) {
        uint64_t now = hooks->now_ms();
        if (now < not_before) {
            shell_job_wait_until(sh, shell_now_us() + (not_before - now) * 1000u);
            return true;
        }
        waiting = false;
        shell_discard_input(sh);        // typed during the wait: never an answer
        ask_now(sh);
        return false;
    }
    if (!checking) {
        count_attempt();
        bool started = have_pending && hooks->check_begin(pending);
        have_pending = false;
        wipe(pending, sizeof(pending));
        if (!started)
            return wrong(sh);
        checking = true;
        shell_job_ready(sh);
        return true;
    }
    int r = hooks->check_step();
    if (r == LOGIN_MORE) {
        shell_job_ready(sh);            // the hash's next rounds
        return true;
    }
    checking = false;
    if (r != LOGIN_RIGHT)
        return wrong(sh);
    failures = 0;
    not_before = 0;
    if (hooks->clear_count)
        hooks->clear_count();
    if (then_fn) {                      // a command's check: it goes on
        void (*then)(shell_t *) = then_fn;
        then_fn = NULL;
        then(sh);
        return false;
    }
    locked = false;
    last_activity = hooks->now_ms();
    shell_clear_history(sh);            // nothing typed while locked is offered by Up
    hooks->opened(sh);
    if (sh != console_sh && hooks->resume)  // the console's shell was held: back, with its output
        hooks->resume(console_sh);
    asker = console_sh;
    return false;
}

static void run_job(shell_t *sh) {
    done = false;
    shell_run_raw(sh, login_job, on_key, NULL);
}

// Ask for the password, or (outside the job: at boot, `logout`, the gate) hold the question back
// in the job until the delay a wrong answer earned has passed.
static void ask(shell_t *sh) {
    if (hooks->now_ms() >= not_before) {
        ask_now(sh);
        return;
    }
    start_wait(sh);
    run_job(sh);
}

static void on_password(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    if (!locked)
        return;
    if (!answer || !*answer) {          // Ctrl-C or an empty line: just ask again
        ask(sh);
        return;
    }
    size_t n = strlen(answer);
    if (hooks->now_ms() < not_before) { // never asked before then; if it was: not an answer
        wipe(answer, n);
        ask(sh);
        return;
    }
    have_pending = n <= LOGIN_PASSWORD_MAX;     // too long to be a password: wrong, unchecked
    if (have_pending)
        memcpy(pending, answer, n + 1);
    wipe(answer, n);
    run_job(sh);
}

void login_start(shell_t *console, const login_hooks_t *h) {
    hooks = h;
    console_sh = asker = console;
    // What was counted before this boot still counts, and so does the wait it earned: the first
    // prompt waits for it.
    failures = hooks->kept_failures ? hooks->kept_failures() : 0;
    not_before = hooks->now_ms() + delay_ms(failures);
    have_pending = checking = waiting = done = false;
    last_activity = hooks->now_ms();
    was_connected = false;
    dropping = false;
    const char *why = hooks->no_keys();
    if (why) {
        locked = true;
        shell_printf(console, "\nThe console is locked: %s\n", why);
        shell_show_input(console);
        return;
    }
    if (hooks->has_password()) {
        locked = true;
        shell_printf(console, "\n");
        ask(console);
        shell_show_input(console);
        return;
    }
    locked = false;
    hooks->first_use(console);
    shell_show_input(console);
}

// A command's check (`passwd`): there is no prompt to hold back, so an answer within the delay
// is refused at once, neither checked nor counted, with the time left.
void login_check_password(shell_t *sh, char *answer, void (*then)(shell_t *sh)) {
    size_t n = strlen(answer);
    if (!hooks || locked || checking || waiting || then_fn || !then) {
        wipe(answer, n);
        shell_printf(sh, "wrong password\n");
        return;
    }
    if (hooks->now_ms() < not_before) {
        wipe(answer, n);
        shell_printf(sh, "too soon after a wrong password: try again in %u s\n", secs_left());
        return;
    }
    have_pending = n > 0 && n <= LOGIN_PASSWORD_MAX;    // empty or too long: wrong, unchecked
    if (have_pending)
        memcpy(pending, answer, n + 1);
    wipe(answer, n);
    then_fn = then;
    run_job(sh);
}

bool login_locked(void) {
    return locked;
}

void login_password_set(void) {
    failures = 0;
    not_before = 0;
    if (hooks && hooks->clear_count)
        hooks->clear_count();
}

unsigned login_failures(void) {
    return failures;
}

void login_lock(shell_t *console) {
    // Locked, with the console's command held: nothing to do. Not reached on the board (the held
    // channel's own logout does nothing, shell/console_hold.c); kept for a caller that isn't.
    if (locked && asker != console)
        return;
    if (hooks->no_keys()) {
        if (!locked && hooks->auto_locked)
            hooks->auto_locked("logout");
        locked = true;
        return;
    }
    if (!hooks->has_password()) {
        shell_printf(console, "no console password is set, so the console can't be locked "
                              "(`passwd` sets one)\n");
        return;
    }
    if (!locked) {
        // Ctrl-D at an open question (shell_core.c): its owner hears NULL and frees what it holds,
        // as at the idle lock, and the last line's copy goes with it (#731, #814; #880). ask()
        // below would otherwise replace the question unheard.
        if (console->ask.fn)
            shell_end_foreground_because(console, "the console locked");
        shell_printf(console, "console locked\n");
        if (hooks->auto_locked)         // the log says how each session ended, this way too
            hooks->auto_locked("logout");
    }
    locked = true;
    shell_clear_history(console);       // the next person to log in doesn't see these commands
    ask(console);
}

bool shell_locked(const shell_t *sh) {
    return locked && sh == console_sh;
}

void login_activity(void) {
    if (hooks)
        last_activity = hooks->now_ms();
}

// A command running or asking at the console when it locks itself goes on behind the lock,
// unless it is about a password: a secret question (`passwd`'s), or the check of one.
static bool holdable(const shell_t *console) {
    if (!hooks->hold || then_fn || (console->ask.fn && console->ask.secret))
        return false;
    return console->job.fn || console->ask.fn;
}

// The console locks itself: hold what is running (or end it), throw away what was typed, ask.
static void auto_lock(shell_t *console, const char *why) {
    bool tried = holdable(console);
    shell_t *held = tried ? hooks->hold(console) : NULL;
    if (!held)
        shell_end_foreground_because(console, "the console locked");  // background jobs go on
    shell_discard_input(console);
    locked = true;
    asker = held ? held : console;
    if (hooks->auto_locked)
        hooks->auto_locked(why);
    if (held) {
        shell_printf(held, "console locked (%s): the command goes on, and what it prints is "
                           "shown after the next login\n", why);
    } else {
        shell_hide_input(console);
        shell_printf(console, tried ? "console locked (%s): no memory to keep the command "
                                      "running, so it was stopped\n"
                                    : "console locked (%s)\n", why);
    }
    ask(asker);
    shell_show_input(asker);
}

// A drop locks the console only once it has lasted LOGIN_DISCONNECT_MS: the USB line state can
// read "disconnected" for a moment around a host closing and reopening the port, and a single
// reading used to lock a login made just then (#153), so the next line typed was taken as a
// password. Drops while locked don't count.
void login_poll(shell_t *console, bool connected, uint32_t idle_limit_ms) {
    bool dropped = was_connected && !connected;
    was_connected = connected;
    // The question is put back whenever it's gone with nothing running (a job cancelled within
    // the delay, or a question dropped some other way): a locked console never shows sos>.
    if (hooks && locked && !hooks->no_keys() && hooks->has_password() &&
        !shell_job_running(asker) && !asker->ask.fn) {
        shell_hide_input(asker);        // a prompt the shell drew meanwhile: not on a locked console
        ask(asker);
        shell_show_input(asker);
    }
    if (!hooks || locked || !hooks->has_password() || hooks->no_keys()) {
        dropping = false;
        return;
    }
    uint64_t now = hooks->now_ms();
    if (connected) {
        dropping = false;
    } else if (dropped) {
        dropping = true;
        drop_since = now;
    }
    if (dropping && now - drop_since >= LOGIN_DISCONNECT_MS) {
        dropping = false;
        auto_lock(console, "the terminal was disconnected");
    } else if (idle_limit_ms && now - last_activity >= idle_limit_ms) {
        auto_lock(console, "idle");
    } else {                            // the loop's next pass by then
        uint64_t us = shell_now_us();
        if (dropping)
            loop_due(us + (drop_since + LOGIN_DISCONNECT_MS - now) * 1000u);
        if (idle_limit_ms)
            loop_due(us + (last_activity + idle_limit_ms - now) * 1000u);
    }
}

void login_link_reset(shell_t *console) {
    if (!hooks || locked || !hooks->has_password() || hooks->no_keys())
        return;
    dropping = false;
    auto_lock(console, "the USB connection was reset");
}

bool login_gate(shell_t *console, const char *cmd) {
    if (!locked)
        return false;
    const char *why = hooks->no_keys();
    if (why) {
        if (hooks->rescue_allowed(cmd))
            return false;
        shell_printf(console, "The console is locked: %s\n", why);
        return true;
    }
    // A command line reached the shell while locked (the question was dropped somehow): it
    // doesn't run, and the question is put back.
    ask(console);
    return true;
}
