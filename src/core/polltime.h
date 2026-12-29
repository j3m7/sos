// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Main-loop time per section (test builds only, SOS_TEST_COMMANDS): where a pass of the loop in
// main.c spends its work time, poll by poll, to see what idle polls cost and which poll makes the
// long passes that `load` reports only as a maximum. The loop names each section as it starts it
// (polltime_mark()); a section ends where the next one starts, or at the pass's end. Kept per
// section since the last reset: passes it ran in, total and longest time, and how many of its
// runs took 1 ms or more; with it, the longest pass whole, section by section, so a spike shows
// which polls made it; and the sleep between passes. Pure C, no floats, host tested
// (tests/test_polltime.c); the board's instance is `sos_polltime`, used from the main loop only.
#ifndef SOS_POLLTIME_H
#define SOS_POLLTIME_H
#include <stdbool.h>
#include <stdint.h>

#define POLLTIME_SECTIONS 32            // distinct section names; later ones go to "other"
#define POLLTIME_SLOW_US  1000u         // a section's run this long or longer counts as slow

typedef struct {
    const char *name;                   // a string literal: kept, never copied
    uint32_t runs;                      // passes the section ran in
    uint32_t slow;                      // of them, runs of POLLTIME_SLOW_US or more
    uint32_t max_us;                    // its longest run
    uint64_t total_us;
} polltime_section_t;

// The card's own time (polltime_card()): the calls into the card's driver, timed apart from the
// file system above it, so a long pass shows whether one call waited or many added up.
typedef struct {
    uint32_t calls;
    uint32_t max_us;                    // the longest call
    uint64_t total_us;
} polltime_card_t;

// The calls of a program on core 1 (docs/design/two-programs.md §4), by kind. A look is one try at serving one: that
// is what holds the loop. A call that has to wait takes several, in as many passes.
#define POLLTIME_CALLS 40               // kinds; later ones go to "other"
typedef struct {
    const char *name;                   // as a section's
    uint32_t looks;
    uint32_t answered;                  // looks that ended with the answer
    uint32_t slow;                      // looks of POLLTIME_SLOW_US or more
    uint32_t max_us;                    // the longest look
    uint64_t total_us;
} polltime_call_t;

typedef struct {
    polltime_section_t sec[POLLTIME_SECTIONS];
    unsigned count;                     // sections named so far
    // Since the last reset.
    uint64_t since_us;                  // when it was reset
    uint32_t passes;
    uint64_t work_us;                   // the passes' total work time
    uint32_t max_pass_us;               // the longest pass, and its sections' times
    uint32_t worst_us[POLLTIME_SECTIONS];
    uint64_t worst_at_us;               // when the longest pass ended
    polltime_card_t card, worst_card;   // every pass's card calls, and the longest pass's
    uint32_t sleeps;                    // gaps between a pass's end and the next one's start
    uint64_t sleep_us;
    uint32_t sleep_max_us;
    polltime_call_t call[POLLTIME_CALLS];
    unsigned calls;                     // kinds named so far
    // The pass in progress.
    bool in_pass;
    int cur;                            // the section running, -1 before the first mark
    uint64_t pass_begin_us, mark_us, prev_end_us;
    uint32_t pass_us[POLLTIME_SECTIONS];
    polltime_card_t pass_card;
    uint32_t marked;                    // bit i: section i was marked in this pass
} polltime_t;

extern polltime_t sos_polltime;

// Clears every count; section names are kept (their order stays the loop's).
void polltime_reset(polltime_t *p, uint64_t now_us);
// At the top of a pass. The time since the previous pass's end counts as sleep.
void polltime_pass_begin(polltime_t *p, uint64_t now_us);
// The section `name` starts now; the one running ends. `name` must be a string literal (or
// live as long as `p`). Outside a pass it is ignored.
void polltime_mark(polltime_t *p, const char *name, uint64_t now_us);
// A call into the card's driver took `us`, inside the section running. Outside a pass (the boot)
// it is ignored. Core 0 only.
void polltime_card(polltime_t *p, uint64_t us);
// A look at a program's call of the kind `name` took `us`; `answered`: it has its answer. `name` as in polltime_mark().
void polltime_call(polltime_t *p, const char *name, uint64_t us, bool answered);
// The pass's work ends now (just before the sleep).
void polltime_pass_end(polltime_t *p, uint64_t now_us);

#endif
