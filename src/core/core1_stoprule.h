// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// When a task that was asked to stop is cut off (docs/design/lua-arena.md §5.7): once it has shown no
// progress for its kind's patience, and in any case CORE1_STOP_TOTAL_S after the stop. A pure function
// of what core 0 sees of the task at each pass of its loop, tested on the host.
//
// - A beat is progress: the patience starts again.
// - One wait that goes on, the same at two looks, doesn't count against the patience: it ends by itself
//   on a stop, and core 0 may be what is slow. A new wait is no progress.
// - Waiting for a line at a prompt is where a stopped prompt belongs: both clocks start again. The
//   task's word for it isn't enough: core 0 must have that prompt open itself (`prompt`). The
//   heartbeat is memory the task writes, so a task that only says it waits for a line is one that
//   runs (docs/design/script-box.md §3), and nothing else it writes holds back the total.
// - Time core 0 didn't look (a long card or flash operation) counts as CORE1_STOP_LOOK_US at most.

#ifndef SOS_CORE1_STOPRULE_H
#define SOS_CORE1_STOPRULE_H

#include <stdbool.h>
#include <stdint.h>

#define CORE1_STOP_TOTAL_S 60
#define CORE1_STOP_LOOK_US 500000u

typedef struct {
    bool asked;                         // a stop is asked, and the task runs and may be cut off
    uint8_t waiting;                    // CORE1_WAIT_* (core/core1.h), the task's word
    bool prompt;                        // core 0 has the task's prompt open: its own knowledge
    uint32_t waits;                     // changes with each new wait
    uint32_t beats;
    uint64_t now_us;
} core1_stop_look_t;

typedef struct {                        // zero: no stop is asked
    core1_stop_look_t last;
    uint64_t still_us, total_us;
} core1_stop_t;

typedef enum { CORE1_STOP_GOES_ON, CORE1_STOP_IGNORED, CORE1_STOP_TOO_LONG } core1_stop_verdict_t;

core1_stop_verdict_t core1_stop_judge(core1_stop_t *s, const core1_stop_look_t *look,
                                      unsigned patience_s);

// Core 1 was rung for, to leave its program at once (core/core1_box.h), and the program is still not over: has it
// had its time? Then something is wrong with core 1's own code, and only a reset helps. It takes microseconds, but a
// flash write may have paused core 1 between two looks, so each counts CORE1_RING_LOOK_US at most.
#define CORE1_RING_US      100000u
#define CORE1_RING_LOOK_US 20000u

typedef struct {                        // zero: not rung
    uint64_t last_us;                   // the look before
    uint32_t waited_us;
} core1_ring_t;

bool core1_ring_late(core1_ring_t *r, uint64_t now_us);

#endif
