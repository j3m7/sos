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
    // Once, however it ended, after the last work(): free `arg`. Also when sshc_run() fails.
    void (*done)(void *arg);
    void *arg;
} sshc_start_t;

// Start it (*s is copied). False after saying why not, the command failed.
bool sshc_run(shell_t *sh, const sshc_start_t *s);

// Wait for the network, and for the connection's own deadline: for a work step about to return true.
void sshc_run_wait(shell_t *sh, const sshc_t *c);

#endif
