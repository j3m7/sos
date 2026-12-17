// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `sd scan`'s reading and judging (docs/design/card-jobs.md §6), apart from the card and the
// card job's frame so that the host tests drive it against a fake card. Pure C: no SDK, no heap.
//
// The scan reads SCAN_BLOCK sectors at a time. A read that fails (after the driver's own
// retries) is read again one sector at a time, so the report names the bad sectors themselves.
// Each problem is one of:
//
//   failed   a sector unreadable after the driver's retries
//   retried  a read that worked only after the driver retried (its error counters went up), or
//            a block that failed but whose sectors then all read alone
//   slow     a full block read, not retried, that took over SCAN_SLOW_X times the median of
//            those so far (judged once SCAN_MEDIAN_MIN of them have been timed)
//
// Next problems of the same kind on adjacent sectors make one range; a range is reported (one
// line, through `line`) once it is closed: by a problem elsewhere, another kind, or the scan's
// end (scan_finish()). Lines stop after SCAN_LINES_MAX ranges, with one line to say so; the
// counts go on. After SCAN_GIVE_UP failed reads in a row the card is taken to have stopped
// answering, and scan_block() says so (gave_up) instead of reading on. A stop asked (`stop`) is
// seen before every read, so a failed block's slow sector-by-sector reads end at the next one.
// `next` is where to go on from after either: the first sector not yet judged.

#ifndef SOS_FILES_SCAN_H
#define SOS_FILES_SCAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCAN_SECTOR 512
#define SCAN_BLOCK 64                   // sectors a read: 32 KB
#define SCAN_SLOW_X 10
#define SCAN_MEDIAN_MIN 16
#define SCAN_GIVE_UP 8
#define SCAN_LINES_MAX 256
#define SCAN_LINE_MAX 120               // a report line, with its terminating zero
#define SCAN_BUCKETS 128                // the read times' histogram: quarter octaves of µs

typedef enum { SCAN_FAILED, SCAN_RETRIED, SCAN_SLOW } scan_kind_t;

typedef struct {
    // The caller's, set before the first block.
    // Read n sectors from lba into buf: true when the read worked.
    bool (*read)(void *ctx, uint64_t lba, uint32_t n, uint8_t *buf);
    // The driver's retried errors so far: any count that only goes up (sdstat's crc, cmd, write
    // and timeout since boot, on the board).
    uint32_t (*retries)(void *ctx);
    uint64_t (*now_us)(void *ctx);
    // A report line, without its newline.
    void (*line)(void *ctx, const char *text);
    // True when a stop was asked (NULL: never).
    bool (*stop)(void *ctx);
    void *ctx;
    uint8_t *buf;                       // SCAN_BLOCK * SCAN_SECTOR bytes
    // The card's size in sectors (0: not known). A read of several sectors never takes in the
    // last one: on some cards it fails, and the driver then can't read until the card is
    // started again (dev-3's SDU1, 2026-12-14), so the last sector is read alone. The driver
    // now splits such a read itself (lib/sdcard/SOS-CHANGES.md, #1293); this keeps the scan's
    // own reads clear of it whatever driver it runs on.
    uint64_t card_sectors;

    // The scan's own.
    uint64_t failed, retried, slow;     // sectors in each kind of range
    uint32_t ranges;                    // ranges closed, listed or not
    uint32_t in_row;                    // failed reads in a row
    bool gave_up;
    bool stopped;                       // `stop` said so
    uint64_t next;                      // the first sector not yet judged
    bool open;                          // a range is open: below
    scan_kind_t open_kind;
    uint64_t open_start;
    uint32_t open_count;
    uint32_t open_extra;                // retried: retries; slow: the slowest read's ms
    uint32_t open_median_ms;            // slow: the median when it was judged
    uint32_t timed;                     // full block reads timed
    uint32_t hist[SCAN_BUCKETS];
} scan_t;

// Ready `s` for a scan: zeroes the scan's own fields, keeps the caller's.
void scan_start(scan_t *s);

// Scan `n` sectors (1 to SCAN_BLOCK) from `lba`. False when the scan should stop: the card
// stopped answering (s->gave_up) or a stop was asked (s->stopped). Problems close and report
// ranges as they come. Every read calls `read`, so a caller that beats a heartbeat there beats
// through a failed block's slow sector-by-sector reads too.
bool scan_block(scan_t *s, uint64_t lba, uint32_t n);

// The scan's end, finished or stopped: reports the open range, if any.
void scan_finish(scan_t *s);

// The median of the full block reads timed so far, in µs (the low end of its quarter octave); 0
// before any.
uint32_t scan_median_us(const scan_t *s);

#endif
