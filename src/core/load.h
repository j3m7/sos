// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// CPU load accounting (#655). Core 0 runs the main loop, which ends a pass with loop_sleep()
// (core/loopwake.h): up to 100 ms, ended early by a wake, skipped when work is ready. Its load is
// the share of wall time outside that sleep, so a pass that skips it counts as busy throughout.
// Core 1 runs one task at a time (a Lua script for one) and is sampled every 10 ms while it does:
// busy when the task isn't waiting for core 0, output, a line or a sleep. Both are
// kept as exponentially weighted averages over 1, 5 and 15 minutes, updated once a second, and
// the passes' work time is kept as an average and a maximum per minute: the longest pass is
// what makes SSH lag or trips the watchdog, whatever the average says. Pure C, no floats, host
// tested (tests/test_load.c); the board's instance is `sos_load`, used from the main loop only.
#ifndef SOS_LOAD_H
#define SOS_LOAD_H
#include <stdbool.h>
#include <stdint.h>

#define LOAD_AVERAGES 3                 // 1, 5 and 15 minutes

typedef struct {
    uint32_t passes;
    uint64_t work_us;                   // sum of the passes' work time
    uint32_t max_us;                    // the longest pass's work time
    uint32_t peer_passes;               // passes only an SSH peer not logged in woke (load_pass_peer)
} load_minute_t;

typedef struct {
    // Averages in Q16: 65536 = 100 %. [0] 1 min, [1] 5 min, [2] 15 min.
    uint32_t core0[LOAD_AVERAGES];
    uint32_t core1[LOAD_AVERAGES];
    load_minute_t cur, last;            // the minute in progress and the last complete one
    uint32_t seconds;                   // whole seconds folded into the averages since init
    // Accounting in progress.
    uint64_t pass_begin_us;             // the current pass's start
    bool in_pass;                       // between load_pass_begin() and load_pass_end()
    uint64_t prev_end_us;               // the previous pass's end: the pass's wall time for core 1
    uint64_t second_start_us, minute_start_us;
    uint64_t busy_us, core1_us;         // this second's core 0 work and core 1 busy wall time
} load_t;

extern load_t sos_load;

void load_init(load_t *l, uint64_t now_us);
// At the top of a pass, before any work.
void load_pass_begin(load_t *l, uint64_t now_us);
// After load_pass_begin(): only an SSH connection that hasn't logged in woke this pass
// (WAKE_SSH_PRE, core/loopwake.h). health's load check warns when they drive the loop.
void load_pass_peer(load_t *l);
// Just before the pass's sleep. `core1_busy`: core 1 runs a script and isn't waiting (sampled
// now, weighed by this pass's wall time). The board passes false and gives core 1's time with
// load_core1_add(), sampled on a timer of its own: passes are too far apart to weigh by.
void load_pass_end(load_t *l, uint64_t now_us, bool core1_busy);
// Before load_pass_end(): core 1 was busy for `us` since the last call (its own sampling).
void load_core1_add(load_t *l, uint32_t us);

// A Q16 average as a whole percentage, rounded.
unsigned load_percent(uint32_t q16);
// The last complete minute's average pass work time in microseconds (0 with no passes).
uint32_t load_minute_avg_us(const load_minute_t *m);

#endif
