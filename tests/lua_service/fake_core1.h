// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Core 1 as core 0 sees it, for a host program with the real src/script/script_host.c: the runner's calls
// (core/core1.h) with a task that never runs, and what the task writes. This is the only place outside
// src/ that writes the shared state (script/script_bridge.h), so a test says what core 1 does, not where.

#ifndef SOS_FAKE_CORE1_H
#define SOS_FAKE_CORE1_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "script/script_bridge.h"

// What lies right behind the script's error text, as text "\1\2\3\4": printed only by who reads past it.
#define FAKE_CORE1_PAST_ERROR 0x04030201u

// Where the next bytes core 1 writes come from: false when there are none left.
typedef bool (*fake_core1_source_fn)(uint8_t *out, size_t n);
void fake_core1_reset(fake_core1_source_fn source);

// The scripts at once (SCRIPT_RUNS of script/script_run.h). All that follows is about one of them: the last one
// started, or the one said here.
void fake_core1_who(unsigned i);
unsigned fake_core1_current(void);
extern unsigned fake_core1_starts;      // since the program began
// Its line in `ps` (false: there is none), `kill`, whether core 0 says it is at its prompt, and what it was started with (NULL: none).
struct core1_row;
bool fake_core1_row(struct core1_row *r);
void fake_core1_kill(void);
bool fake_core1_at_prompt(void);
const script_job_t *fake_core1_job(void);
void fake_core1_uses(uint32_t now, uint32_t most);      // the script says so of its memory
script_told_t *fake_core1_told(void);

// The task is there and its memory with it: what follows does something only then.
bool fake_core1_alive(void);

// Ask for something: the next request number, and a request of `type` with hostile fields.
void fake_core1_request(uint8_t type);
// A request with the fields a script gives it, its number one more than the last; then the last number
// again, as if it hadn't been asked.
void fake_core1_ask(uint8_t type, const char *path, uint32_t offset, uint32_t arg, const void *data, uint32_t len);
void fake_core1_unask(void);
// A call on the files a script keeps open, as io, os and lfs make them: mostly on files that are there and
// numbers that are open.
void fake_core1_files(void);
// No request of any script waits, and none is written by a scribble at a barrier.
bool fake_core1_quiet(void);
// The runner says that the script isn't in its wait for a line (script_run_not_in_line()).
extern bool fake_core1_not_waiting;
// How often core 0 has said that there is something new (core1_place_news()). Always 0 in the Pico 2 W's form.
extern unsigned fake_core1_news;
// The stop as the main loop asks it (core1_places_stop(), core1_stop()) or takes it back, and whether it is asked.
void fake_core1_stop(bool on);
bool fake_core1_stopping(void);
// The same with a number that repeats, jumps or goes back.
void fake_core1_request_number(uint32_t seq);
// An HTTP request as script_http_pack() makes it, some bytes of it changed.
void fake_core1_http(void);
// Write output as sos_lua_write() does, or set the ring's index to anything.
void fake_core1_print(size_t n);
void fake_core1_out_head(uint32_t head);
// The prompt's line, or its Tab, is done; hostile leftovers.
void fake_core1_line_done(void);
// Any bytes anywhere in what the two cores share: core 1's statics, the payload, the ring.
void fake_core1_scribble(void);
// What an earlier script left all over core 1's statics for scripts: core1_start() checks that none is there.
void fake_core1_leave_garbage(void);
// From now on, one such write at every `every`th barrier core 0 passes (0: none).
void fake_core1_scribble_at_barriers(unsigned every);

// The board was reset: no request waits any more, whatever core 1 was at.
void fake_core1_forget_request(void);

// The task ends: by itself, with hostile leftovers, or cut off as core1.c does it.
void fake_core1_end(void);
void fake_core1_fail(const char *error);     // by itself, with this error
void fake_core1_cut(const char *why);

#endif
