// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What lies outside the Lua service (src/script/script_host.c), stood in for: one shell with its job, its
// question and its full screen; HTTP; the network; the clock and the log. A program drives it: it
// steps the shell, answers its questions, and asks what is still held once a script has ended.

#ifndef SOS_SERVICE_STUBS_H
#define SOS_SERVICE_STUBS_H

#include "core/meter.h"
#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

extern meter_memory_t stub_used_most;      // what the last script said for `time`
extern shell_t stub_sh;
extern bool stub_piped_in, stub_piped_out;
extern unsigned stub_line;             // the number of the shell's line: a job of `&` has another than what follows it
extern bool stub_failed_whole;          // ... from shell_job_failed_whole()
extern bool stub_failed;                // shell_job_failed() was called
extern uint8_t stub_http_step;          // what an HTTP request does next
extern int stub_room;                   // shell_write_space()
extern uint32_t stub_card;              // the card's number: another one is a changed card

// Called for a reboot, and doesn't return.
extern void (*stub_reboot)(void);
extern const char *stub_no_restart;     // why a restart is refused; NULL: it isn't

// The stand-ins as at boot, but for the clock, which never goes back. (The service keeps a few
// statics of its own from one script to the next, as on the board: when it last synced, say.) It starts past
// SCRIPT_REBOOT_MIN_S.
void stub_reset(void);
extern unsigned stub_logged;                    // lines, whatever their level
extern char stub_change[256];                    // the last recorded change, and who of (shell_log_change_as())
extern unsigned stub_changes;
void stub_user_deleted(uint16_t uid);           // its record is nobody's from now on (files_cred_removed())
extern char stub_log_end[400];                  // the end of them
extern bool stub_runner;                        // the shell is the schedule's runner
extern const char *stub_refuses;                // cron_refuses(): the path root's schedule doesn't run
void stub_pass_us(uint64_t us);

// The shell's job, or its full screen, one step on. False when there is none.
bool stub_shell_job(void);              // the shell has a job
bool stub_shell_step(void);
// Ctrl-C at the job or the screen.
void stub_shell_cancel(void);
bool stub_shell_question(void);
// NULL: Ctrl-C.
void stub_shell_answer(char *answer);
void stub_shell_tab(void);
void stub_screen_key(int key);
void stub_screen_size(int rows, int cols);
// The session ends, as shell_end() and its channel do it.
void stub_shell_gone(void);

// Held by the service: HTTP requests, questions, jobs. 0 once a script is over and its shell idle.
int stub_held(void);

// Time syncs started.
extern unsigned stub_syncs;
// The network: requests started, one under way, and with stub_net_waits one that isn't answered.
extern bool stub_net_waits;
extern unsigned stub_net_starts, stub_http_starts;
unsigned stub_net_busy(void);           // so many scripts have one under way
extern bool stub_http_root;                    // the last one is root's
int stub_http_open(void);
bool stub_http_connecting(void);
extern char stub_asked[SHELL_LINE_MAX + 1];     // the last question's prompt

#endif
