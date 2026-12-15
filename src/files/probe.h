// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd probe`'s writing, reading and judging (docs/design/card-jobs.md §7), apart from the card
// and the card job's frame so that the host tests drive it against a fake card. Pure C: no SDK,
// no heap.
//
// A counterfeit card reports more sectors than it has. Writes past its real size land on earlier
// sectors (it wraps) or go nowhere. The probe writes every sample its own pattern (the run id
// and the sector number, the rest derived from them) in pass 1, then reads every sample back in
// pass 2 and judges it:
//
//   good         its own pattern
//   overwritten  another sample's pattern: what was written there landed here
//   lost         anything else: what was written didn't stay
//   failed       unreadable after the driver's retries
//
// The samples: sector 0, every power of two, every multiple of the spread's step, and the last
// sector, in ascending order: minutes. The step is the least power of two that keeps the spread
// to PROBE_SPREAD sectors at most (2,049 to 4,096 of them), so a card that wraps at a power of
// two of at least the step brings two samples together, one wrap apart, and its size comes out
// exact. One that wraps at another size brings fewer together, or none: its size comes out as a
// whole number of wraps, too big (probe_rough()), or it passes; `full` finds it and its size.
// With `full`, every sector of the card, in PROBE_BLOCK-sector reads and writes (hours). The
// card's last sector is written and read alone, as `sd scan` reads it (files/scan.h).
//
// Problems on consecutive samples of one kind make one range, reported (through `line`) when it
// closes; lines stop after PROBE_LINES_MAX ranges, with one line to say so, and the counts go on.
// After PROBE_GIVE_UP failed reads or writes in a row the card is taken to have stopped answering
// (gave_up); a stop asked (`stop`) is seen before every write and read (stopped).

#ifndef SOS_FILES_PROBE_H
#define SOS_FILES_PROBE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PROBE_SECTOR 512
#define PROBE_BLOCK 64                  // `full`: sectors a read or write
#define PROBE_SPREAD 4096               // samples spread evenly over the card
#define PROBE_GIVE_UP 8
#define PROBE_LINES_MAX 256
#define PROBE_LINE_MAX 160              // a report line, with its terminating zero

typedef enum { PROBE_GOOD, PROBE_OVERWRITTEN, PROBE_LOST, PROBE_FAILED } probe_kind_t;

typedef struct {
    // The caller's, set before probe_start().
    bool (*write)(void *ctx, uint64_t lba, uint32_t n, const uint8_t *buf);
    bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf);
    bool (*sync)(void *ctx);            // what was written is on the card
    bool (*stop)(void *ctx);            // a stop was asked (NULL: never)
    void (*line)(void *ctx, const char *text);      // a report line, without its newline
    // After every write or read: the pass (1 writing, 2 reading) and the samples it has done.
    void (*progress)(void *ctx, uint32_t pass, uint64_t done);
    void *ctx;
    uint8_t *buf;                       // PROBE_BLOCK * PROBE_SECTOR bytes
    uint64_t sectors;                   // the card's
    bool full;                          // every sector, not the samples
    uint64_t run;                       // this run's id: random, so no earlier run's data passes

    // The probe's own.
    uint64_t samples;                   // sectors written and read back: probe_start() counts
    uint64_t good, overwritten, lost, failed;
    // Where it ended: 0 both passes done; else the pass it stopped in, after `at` samples.
    uint32_t pass;
    uint64_t at;
    bool stopped, gave_up;
    uint32_t in_row;                    // failed reads or writes in a row
    uint64_t fail_from;                 // ...the sector the run of them started at
    // The card's real size as the problems show it, in sectors (probe_smaller()).
    uint64_t wrap;                      // the gcd of the distances overwritten samples' data came
    uint64_t first_bad;                 // the lowest lost or failed sample (UINT64_MAX: none)
    uint64_t good_after_bad;            // good samples above first_bad
    uint32_t ranges;                    // ranges closed, listed or not
    bool open;                          // a range is open: below
    probe_kind_t open_kind;
    uint64_t open_first, open_last;     // its first and last sample
    uint64_t open_count;
    uint64_t open_from_first, open_from_last;   // overwritten: whose data they hold
} probe_t;

// Ready `p` to run: zeroes the probe's own fields, keeps the caller's, counts the samples.
void probe_start(probe_t *p);

// Both passes, as far as they go: true when both finished (whatever they found), false when
// stopped (p->stopped) or the card stopped answering (p->gave_up, from sector p->fail_from on);
// p->pass and p->at say where.
bool probe_run(probe_t *p);

// The card's real size in sectors when the problems say it is smaller than it says: overwritten
// samples (it wraps: the gcd of their distances, a whole number of wraps), or every sample from
// the first lost or failed one on bad (writes past its end go nowhere). 0 when they don't say
// so: no problems, or scattered ones.
uint64_t probe_smaller(const probe_t *p);
// probe_smaller()'s size is a wrap's gcd that isn't a power of two: at most the real size, maybe
// several wraps (a card that wraps at an odd size, or a stray overwritten sector).
bool probe_rough(const probe_t *p);

// The pattern of sector `lba` in run `run`, and how `buf` compares with it: PROBE_GOOD, or
// PROBE_OVERWRITTEN with *from the sector whose pattern it holds, or PROBE_LOST. For the tests.
void probe_fill(uint8_t *buf, uint64_t run, uint64_t lba);
probe_kind_t probe_judge(const uint8_t *buf, uint64_t run, uint64_t lba, uint64_t sectors,
                         uint64_t *from);

#endif
