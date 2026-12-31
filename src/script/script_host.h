// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Lua scripts, run on core 1 (src/lua/lua_core1.c), as seen from core 0: the `lua` command and the
// main-loop hook that answers the script's requests.

#ifndef SOS_SCRIPT_HOST_H
#define SOS_SCRIPT_HOST_H

#include "script/script_lang.h"
#include "script/script_opts.h"
#include "shell/shell.h"

// A language's command (`lua`: lua/lua_lang.h): with a file or code (`lua <file>`, `lua -e <code>`), run
// a script on core 1 as a job of this shell; alone, an interactive prompt; with `-b <file>`, in the
// background (output to the log). The file is one word; the code is the words after its option,
// joined with single spaces (words_join()).
void script_host_command(shell_t *sh, int argc, char **argv, const script_lang_t *l);

// Answer the running script's requests, log a background script's output, and start
// /var/lua/autorun.lua a few seconds after boot. main_loop: called from the main loop itself, where HTTPS
// requests are served too; shell jobs pass false.
void script_host_poll(bool main_loop);

// A script by where it runs (script_run.h), for script_run.c; NULL: there is none, and nothing happens.
struct script_run;
struct core1_row;
struct script_run *script_host_one(void);       // the first that runs: the only one on the Pico 2 W
// It was ended from outside.
void script_host_cut(struct script_run *r, const char *why);
// Its line in `ps`, and its end by `kill`: whom each is for is shell/ps_cmd.c's to decide.
bool script_host_row(struct script_run *r, struct core1_row *line);
void script_host_kill(struct script_run *r);
// Its owner's shell has the prompt's question open, so it is where a line is waited for as far as core 0 itself knows.
bool script_host_at_prompt(struct script_run *r);

// A script runs with its arena in the PSRAM pool: the psram-march check then keeps nothing free for
// one, since the arena is already out of the pool (docs/design/lua-arena.md §5.1).
bool script_host_in_psram(void);
// A background script for cron (#673): `path` started as `lua -b` starts one, its log lines tagged
// with `tag` ("cron 3") instead of the path, with the task's `-p`, `-s` and `-m` (`opts`, script_opts.h).
// `uid` and `name` are the entry's user (docs/design/permissions.md §8.1): an ordinary user's task
// runs with that user's credential, starts in their home, is theirs for `kill` and `ps`,
// and may not call sos.reboot or sos.dmesg; root's (uid 0) is "nobody"'s, as the boot script.
// NULL with *handle set, or why it can't start (no place, not enough memory, -p on a
// board without PSRAM). Its state by handle until another one that took its place has ended: running,
// then how it ended. script_host_bg_stop() asks it to stop, as `kill` does; it ends at the next
// script_host_poll() passes.
typedef enum { SCRIPT_BG_RUNNING, SCRIPT_BG_OK, SCRIPT_BG_FAILED, SCRIPT_BG_STOPPED } script_bg_state_t;
const char *script_host_start_bg(const script_lang_t *l, const char *path, const char *tag,
                                 const script_opts_t *opts, uint16_t uid, const char *name, uint32_t *handle);
script_bg_state_t script_host_bg_state(uint32_t handle);
void script_host_bg_stop(uint32_t handle);

// A script (or the prompt) is running or ending.
bool script_host_running(void);
bool script_host_runs(const script_lang_t *l);      // one of that language
// The most the running script, or the last one, has used of its own stack, and its size; 0: it has none of its own.
size_t script_host_stack_peak(size_t *size);
// The most the last script's float conversions held of their reserve (lua/lua_fp.h); 0: not known.
size_t script_host_float_peak(void);

// The working directory the i-th running script resolves its relative paths against (start_job()
// copied it from the starting shell's), or NULL if there is none; *sh is the shell that started it,
// NULL for `lua -b` and cron's. For rm -r's check (#881): the shell may have moved on.
const char *script_host_cwd(unsigned i, const shell_t **sh);

// `sh` is about to be freed (an SSH session's shell, after shell_end()): forget it if it started
// a running script, and end the Lua prompt there, as script_host_poll() would on its next pass.
// shell_end() has already cancelled a script running as its job.
void script_host_forget(shell_t *sh);

// `user del` (docs/design/permissions.md §8): stop the running scripts that `uid` started, as
// `kill` does (a `lua -b` script outlives its shell). True if one was asked to stop. Root's
// and "nobody"'s scripts are never stopped this way.
bool script_host_stop_user(uint16_t uid);

// Whether `uid` started a running script (`group leave` says so, groups.md §6: a change of groups
// counts at a script's next start, and what runs keeps running). False for root and "nobody".
bool script_host_user_running(uint16_t uid);

#endif
