// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What is kept of a card's failures, for finding out later what happened: the first failure of the
// last run of them, whole, and which of a run's failed writes go into the log.
//
// A card that stops answering fails every call from then on. Only the first one says where and at
// what it stopped, and the lines of the rest push it out of the log kept in memory; the log files
// are no help, being on that card. So the first is kept here until another run begins (`sd info`),
// and of a run's writes only the first few are logged, then one line for the others.
//
// Pure C, host tested (tests/test_sdfail.c). Written, like the counters (files/sdstat.h, which holds
// the record), only by the core that has the card.

#ifndef SOS_SDFAIL_H
#define SOS_SDFAIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// "the card is ...": sdcard_erase_stuck().
#define SDCARD_ERASE_STUCK_WORDS "still busy with an erase: power the board off and on"

typedef enum {
    SDFAIL_READ,
    SDFAIL_WRITE,
    SDFAIL_SYNC,                // the end of the writes before it: the sectors aren't known
    SDFAIL_ERASE,
} sdfail_op_t;

typedef struct {
    uint32_t in_a_row;          // failures of this run so far, this one the first; 0: none since boot
    bool over;                  // the run has ended: the next failure begins another
    sdfail_op_t op;
    int code;                   // the driver's (SD_BLOCK_DEVICE_ERROR_...)
    uint32_t sector, count;
    uint32_t khz;               // the bus's clock at the time
    uint64_t at_us;             // uptime
    uint64_t written;           // sectors written since the card was started
    const char *who;            // the card job that had the card ("sd format"), or NULL; a constant
} sdfail_t;

// A failure: `now` (its in_a_row and over aren't read) is kept if it begins a run, counted if not.
void sdfail_note(sdfail_t *first, const sdfail_t *now);

// A read or a write that worked. It ends a run, but a read doesn't end one that began otherwise: a
// card can go on reading and take no more writes. sdcard.c ends one too when a mount worked, or a card
// job has the card, started; and lets no write end one in a format.
void sdfail_worked(sdfail_t *first, sdfail_op_t op);

// The driver's code in words: "the card didn't answer". Never NULL.
const char *sdfail_words(int code);

// "writing 8 sectors at 234636848: the card didn't answer (128)"
void sdfail_what(const sdfail_t *f, char *out, size_t cap);
// "the first of 66 failures, 8 min ago (uptime 1569 s), in sd format, at 36.3 MHz, 1790 MB written
// since the card was started"
void sdfail_when(const sdfail_t *f, uint64_t now_us, char *out, size_t cap);
// The end of a card job's own words: "the card didn't answer at sector 234636848, 1790 MB written,
// at 36.3 MHz"
void sdfail_ended(const sdfail_t *f, char *out, size_t cap);

// The failed writes of a run that are logged one by one.
#define SDFAIL_WRITES_SAID 4
typedef struct {
    uint32_t said, held;        // logged, and not
    uint32_t from, to;          // the lowest and the highest sector of those not logged
} sdfail_writes_t;

// Whether this failed write is to be logged; if not, it is counted.
bool sdfail_write_said(sdfail_writes_t *w, uint32_t sector, uint32_t count);

#endif
