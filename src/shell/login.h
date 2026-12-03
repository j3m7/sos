// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The console's lock (issue #64): the serial console asks for the console password before it
// takes any command, like a login. Until then nothing is shown: no greeting with the firmware
// version, no log lines, no messages from other sessions.
//
// - Locked: the shell has a pending question, "Password: ", not echoed. A right answer opens
//   the console; a wrong one asks again, after a delay that grows with each wrong answer since
//   the last right one (the slow password check is the real limit; the delay only adds to it).
//   The delay comes before the question, as Linux's FAIL_DELAY (#667): "next try in <n> s",
//   then "Password: " once it has passed, and the answer is checked at once. The wait and the
//   check run as one shell job in raw input mode, in slices, so the main loop keeps turning and
//   whatever is typed meanwhile is thrown away, never echoed or taken as the next answer; Ctrl-C
//   doesn't end the wait.
// - The count of wrong answers can be kept across reboots (the three hooks at the end of
//   login_hooks_t; core/failcount.h on the board). An answer is counted BEFORE its check starts
//   and the count is cleared after a right one, so a check cut short by a reset, or by Ctrl-C,
//   counts as a wrong answer, and a board that was reset starts with the delay it had earned.
// - The gate: login_gate() is called for every command line of the console before it runs, and
//   refuses while locked, whatever state the shell's question is in. The lock doesn't depend on
//   the question staying pending.
// - No password set (a new board, or a configuration from before console passwords): the
//   console is open, and login_start() hands over to `first_use`, which starts setup with the
//   password as its first step.
// - No usable root secret: no password can be checked, and the console must not be open for
//   that reason. It stays locked and takes only the commands that deal with it
//   (login_hooks_t.rescue_allowed).
// - `logout` on the console locks it again. So does the console itself (login_poll): when the
//   USB connection to the terminal drops (and stays down for LOGIN_DISCONNECT_MS, so a glitch
//   around a port being reopened doesn't lock a fresh login), and after a time with nothing
//   typed. Whoever plugs in
//   next, or walks up later, finds a locked console, and text typed but not entered is thrown
//   away. A command that was still running (a long extraction, the editor) or asking a question
//   goes on behind the lock, its output held, and shows again after the next login (the hold
//   hooks, #701). It is ended instead (telling the command "the console locked") when it is
//   asking for a password, when it is a password check itself, or when there's no memory to
//   hold it. `logout` ends nothing: it runs only when no command does.
//
// Depends only on shell.h and its hooks, so it's unit tested on the host with the real shell
// line editor. SSH sessions are not involved: they log in with their keys.

#ifndef SOS_LOGIN_H
#define SOS_LOGIN_H

#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

#define LOGIN_PASSWORD_MAX 64           // longer answers are wrong without being checked
#define LOGIN_DISCONNECT_MS 1000        // a terminal gone this long locks the console

enum { LOGIN_MORE, LOGIN_RIGHT, LOGIN_WRONG };

typedef struct {
    uint64_t (*now_ms)(void);
    // Is a console password set?
    bool (*has_password)(void);
    // Start checking a password (it isn't kept: the caller wipes it). False if it can't start.
    bool (*check_begin)(const char *password);
    // A bounded amount of the check: LOGIN_MORE until it's decided.
    int (*check_step)(void);
    // Drop a check that was started (the user pressed Ctrl-C).
    void (*check_abort)(void);
    // NULL when the board has its keys. Otherwise why not, in a sentence: the console then
    // stays locked whatever else is true.
    const char *(*no_keys)(void);
    // With no keys: may this command line run anyway (the ones that put it right)?
    bool (*rescue_allowed)(const char *cmd);
    // The console was just opened with the password: greet.
    void (*opened)(shell_t *sh);
    // The console is open because no password is set: start setting one.
    void (*first_use)(shell_t *sh);
    // A wrong answer was given (`failures` since the last right one, this one included): for
    // the log. May be NULL.
    void (*failed)(unsigned failures);
    // The console locked, by itself or by a logout (`why`: a few words): for the log. May be
    // NULL.
    void (*auto_locked)(const char *why);
    // The count kept across reboots. All three may be NULL: the count then starts at zero at
    // every boot.
    // - At boot: answers counted and not followed by a right one.
    unsigned (*kept_failures)(void);
    // - An answer is about to be checked (or was refused unchecked): count it, durably, now.
    void (*count_attempt)(void);
    // - The answer was right: the count is zero again.
    void (*clear_count)(void);
    // Optional (#701): when the console locks itself while a command runs or asks a question,
    // `hold` moves the console's shell aside with its command (shell/console_hold.h) and returns
    // another shell on the console's channel to ask for the password; NULL if it can't, and the
    // command is ended. After the right password, given on that shell, `resume` brings the
    // console's shell back, with what its command printed meanwhile.
    shell_t *(*hold)(shell_t *console);
    void (*resume)(shell_t *console);
} login_hooks_t;

// At boot, on the console's shell, bound but with nothing printed yet (shell_bind): lock it
// and ask for the password, or open it if none is set.
void login_start(shell_t *console, const login_hooks_t *hooks);

// Is the console locked? (While it is: no log lines, no messages from other sessions.)
bool login_locked(void);

// Lock the console again and ask for the password (`logout` on the console). Says so instead
// if no password is set.
void login_lock(shell_t *console);

// Something was typed on the console (any byte): restarts the idle time.
void login_activity(void);

// From the main loop. `connected`: a terminal is connected (USB: the host has the port open; a
// channel that can't tell says true). Locks an open console that has a password when
// `connected` goes from true to false, or when nothing was typed for `idle_limit_ms` (0: no
// idle lock).
void login_poll(shell_t *console, bool connected, uint32_t idle_limit_ms);

// The USB device was configured again or unconfigured (a host enumerated it: the cable moved to
// another host, or the same one reset it): an open console locks at once, with no
// LOGIN_DISCONNECT_MS grace, which only a terminal closing and reopening the port needs.
void login_link_reset(shell_t *console);

// For every command line of the console, before it runs: true if it must not run (locked).
// Not for other shells.
bool login_gate(shell_t *console, const char *cmd);

// A console password was just set at the open console. Wrong answers counted before that were
// against an earlier password, or against none: the count and the wait they earned start
// again, here and in what is kept across reboots (the clear_count hook).
void login_password_set(void);

// The current password, given at the open console to a command that needs it (`passwd`): checked
// as a login answer is, with the same count (kept across reboots) and the check in slices as a
// job. `answer` is wiped. A right one calls `then`; a wrong one says "wrong password" and returns
// to the prompt; Ctrl-C during the check drops it (counted, with its delay, as at the login).
// There is no prompt to hold back here, so an answer given before the delay a wrong one earned
// has passed is refused at once, neither checked nor counted: "too soon after a wrong password:
// try again in <n> s" (#667).
void login_check_password(shell_t *sh, char *answer, void (*then)(shell_t *sh));

// Wrong answers since the last right one, as counted now (for reporting and tests).
unsigned login_failures(void);

#endif
