// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `shred`: the steps, in their order (docs/security/shred.md §4). EVERYTHING HERE DESTROYS, AND NONE OF IT CAN BE
// UNDONE.
//
// What opens the most goes first. shredrun_begin() runs in the running system, in about half a second;
// then the board restarts, and shredrun_finish() does all of it, from the first erase on, each time a
// start finds a record that counts (core/shredrec.h). So every step can be done twice.
//
// A step that fails doesn't stop the others: what can be destroyed is.
//
// No hardware in this file: unit tested on the host, with the power cut at every write.

#ifndef SOS_SHREDRUN_H
#define SOS_SHREDRUN_H

#include <stdbool.h>
#include <stdint.h>

#include "core/keyburn.h"
#include "core/rootburn.h"
#include "core/shredotp.h"
#include "core/shredrec.h"

// Flash, each area whole. In the order they go.
typedef enum {
    SHRED_ROOT,                         // the root secret of an open board
    SHRED_IDENTITY,                     // owner secret, console password, SSH host key: both copies
    SHRED_SYSTEM, SHRED_NETWORK,        // both copies
    SHRED_FAILCOUNT, SHRED_HISTORY,
    SHRED_UPDATE,                       // what an update keeps beside its slots, and the copies of programs' code (Plus 2 W)
    SHRED_AREAS,
} shred_area_t;

typedef enum {
    SHRED_CARD_NONE,                    // none answered
    SHRED_CARD_DONE,
    SHRED_CARD_LEFT,                    // it answered, and some of it still holds something
    SHRED_CARD_FAILED,
} shred_card_t;

typedef struct {
    unsigned flags;                     // what was asked for
    unsigned areas_failed;              // a bit each
    shredotp_report_t otp;
    shred_card_t card;
    bool new_secret;                    // one was needed and is there
    bool locked_out;                    // one was needed and couldn't be written
    bool again;                         // but a page is left for it: the next start tries again
    bool no_random;                     // with `again`: random numbers were missing, not a write
    bool no_keys;                       // no start after this one has a root secret
    const char *lock_failed;            // `lock`: what didn't take
} shred_report_t;

typedef struct {
    void *ctx;
    bool (*record)(void *ctx, const uint8_t rec[SHREDREC_LEN]);     // into its sector, and read back
    bool (*erase)(void *ctx, shred_area_t area);                    // and seen to be empty
    void (*card_headers)(void *ctx);    // at once: the key forgotten, both headers overwritten
    shred_card_t (*card)(void *ctx, bool full);
    void (*memory)(void *ctx);          // PSRAM and unused SRAM
    const rootburn_ops_t *root;
    const keyburn_ops_t *otp;
    // Before OTP writes: which of them may happen from now on.
    void (*fence)(void *ctx, bool (*allowed)(unsigned row, uint32_t old, uint32_t bits));
    bool (*console_only)(void *ctx);    // such a board takes its root secret from OTP or not at all
    void (*say)(const char *text);
} shredrun_ops_t;

// Steps 1 to 3. False if the record couldn't be written: then nothing was destroyed.
bool shredrun_begin(const shredrun_ops_t *ops, const uint8_t rec[SHREDREC_LEN]);

// Steps 4 to 9. The caller then replaces the record with the report, or, for `lock` with no lock_failed,
// erases the whole flash. With lock_failed or `again` it leaves the record: the next start does all
// of it once more.
void shredrun_finish(const shredrun_ops_t *ops, unsigned flags, shred_report_t *report);

// What the console says, again and again, when `again` is set. `check`: the self-check that allows no
// new keys (health_gate()), or NULL.
#define SHREDRUN_WAITING_MAX 200u
void shredrun_waiting(char out[SHREDRUN_WAITING_MAX], const shred_report_t *report, const char *check);

// The last words on the console before the restart, for a `shred` without `lock` or `again`.
const char *shredrun_ending(const shred_report_t *report);

// Every sector from `from` up to `end` that isn't blank, by what is in the flash: so a run that was cut goes on where there is
// something left. False if one still holds something; the others are erased all the same. `alive` once for each: the watchdog.
typedef struct {
    bool (*blank)(uint32_t at);
    bool (*erase)(uint32_t at);                                     // and seen to be empty
    void (*alive)(void);
} shredrun_sectors_t;
bool shredrun_sectors(const shredrun_sectors_t *ops, uint32_t from, uint32_t end, uint32_t sector);

// The writes that a new root secret needs.
bool shredrun_burn_allowed(unsigned row, uint32_t old, uint32_t bits);

#endif
