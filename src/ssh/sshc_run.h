// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An outgoing SSH connection for a command (docs/design/ssh-client.md §4 to §6): what `ssh`, `scp`
// and `sftp` share. It opens the connection as a shell job, settles the host's key against the
// user's known hosts, logs in, asking what has to be asked, and then calls the command's own work once a pass.
// One connection at a time on the board. Main loop only.

#ifndef SOS_SSHC_RUN_H
#define SOS_SSHC_RUN_H

#include <stdbool.h>

#include "shell/shell.h"
#include "ssh/sshc.h"

// A connection nobody uses ends after this, so that it doesn't keep the board's only one: at a prompt
// or a question (sshc_run_poll()), and an interactive session in a detached shell (sshc_shell.c).
#define SSHC_IDLE_MIN 30
#define SSHC_IDLE_US  (SSHC_IDLE_MIN * 60000000ull)

// The command's step, once logged in, each pass: true to be called again. It says itself what
// ended it, shell_job_failed() included; the connection's own end is its to see too (sshc_poll()
// has been called in this pass, its answer is `state`: READY, CLOSED or FAILED).
typedef bool (*sshc_work_fn)(shell_t *sh, sshc_t *c, sshc_state_t state, void *arg);

typedef struct {
    const char *cmd;                    // the command's name, for its messages: a literal
    sshc_target_t to;                   // its user "": the shell's own
    sshc_what_t what;
    char command[SSHC_COMMAND_MAX + 1]; // SSHC_EXEC
    sshc_work_fn work;
    // Set: once logged in the job has the terminal (shell_run_bytes(), whose key() this is).
    void (*key)(shell_t *sh, int key, void *arg);
    // Set: the connection was ended from outside (sshc_run_end()) while the job worked; the terminal is
    // made ready for a line that says so. work() isn't called any more, done() is next.
    void (*ended)(shell_t *sh, void *arg);
    // Once, however it ended, after the last work(): free `arg`. Also when sshc_run() fails.
    void (*done)(void *arg);
    void *arg;
} sshc_start_t;

// Start it (*s is copied). False after saying why not, the command failed.
bool sshc_run(shell_t *sh, const sshc_start_t *s);

// From work(): show a prompt and end this pass (work() then returns true). The connection waits,
// with nothing taken from it, until a line is typed: `line` gets it, without its newline, or NULL
// for Ctrl-D, and true goes on with work(). Ctrl-C ends it all. `prompt` is a literal.
typedef bool (*sshc_line_fn)(shell_t *sh, char *text, void *arg);
void sshc_run_ask(shell_t *sh, const char *prompt, sshc_line_fn line);

// Is someone there to answer? Not in a pipeline, a script, `watch` or cron.
bool sshc_run_can_ask(shell_t *sh);
// The terminal's size as its channel knows it; false: it doesn't, 80 x 24 then.
bool sshc_run_size(shell_t *sh, unsigned *cols, unsigned *rows);
// How many bytes of output there is room for, or of error output, which goes to the terminal whatever
// the line's output does.
size_t sshc_run_room(shell_t *sh, bool err);

// Wait for the network, and for the connection's own deadline: for a work step about to return true.
void sshc_run_wait(shell_t *sh, const sshc_t *c);

// Once a pass: ends the connection whose prompt or question nobody has answered or typed at for
// SSHC_IDLE_US, and the one sshc_run_end() was called for.
void sshc_run_poll(void);
// From work(): says, and logs, that it ends for having been idle; the command has failed.
void sshc_run_idle(shell_t *sh);

// `ssh -O exit`: ends the board's connection, for its user and root, and says what it did, or why not.
// sshc_run_poll() closes it, in the same pass or the next, whether or not its job can go on.
void sshc_run_end(shell_t *sh);
// For `ssh`: a line on the connection, if there is one. Where to is told to its user and root only.
void sshc_run_show(shell_t *sh);

#endif
