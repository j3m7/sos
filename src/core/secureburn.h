// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `secure`: an open board becomes a secured one (docs/security/keys-on-the-board.md §5). The steps,
// in the order that keeps every interruption safe. EVERY WRITE HERE IS PERMANENT.
//
//   root     the root secret (core/rootburn.h)
//   key      the hash of the running firmware's key, in a slot, marked valid (core/keyburn.h)
//   spare    the same for a second key, if one was given
//   scratch  no restart into the boot loader on command; not in firmware with `update`, which needs it
//   marker   settings from the console only (core/consoleonly.h)
//   debug    the debug port off
//   locks    pages 1, 2 and 3, and the lock words, read-only for the USB boot loader
//   boot     secure boot on: last, so that until then a mistake leaves a board that starts
//
// Each looks at what is there first: complete, it is passed over; begun, it is completed. So a run cut
// short is run again. On a board with secure boot on already, root, key and spare are left alone.
//
// No hardware in this file. Unit tested on the host against a model of OTP.

#ifndef SOS_SECUREBURN_H
#define SOS_SECUREBURN_H

#include <stdbool.h>
#include <stdint.h>

#include "core/bootkey.h"
#include "core/keyburn.h"
#include "core/rootburn.h"

typedef enum {
    SECURE_ROOT, SECURE_KEY, SECURE_SPARE, SECURE_SCRATCH, SECURE_MARKER, SECURE_DEBUG, SECURE_LOCKS,
    SECURE_BOOT, SECURE_STEPS,
} secure_step_t;

typedef enum {
    SECURE_DONE,
    SECURE_TODO,                        // not begun, or not complete
    SECURE_NOT_HERE,                    // not a step for this board, firmware or run
    SECURE_IN_THE_WAY,                  // what is there can't become what it must be
} secure_state_t;

typedef struct {
    bool on_already;                    // secure boot is on: only what is missing
    bool has_update;                    // this firmware has `update`
    uint8_t key[BOOTKEY_HASH_LEN];      // of the running firmware
    bool has_spare;
    uint8_t spare[BOOTKEY_HASH_LEN];
} secure_job_t;

typedef struct {
    keyburn_ops_t otp;
    const rootburn_ops_t *root;         // only for a run
    // Is there a root secret in OTP that works, with its pages locked against the boot loader?
    bool (*root_ok)(void *ctx);
    // Could one still be written? Asked only if there is none.
    bool (*root_can)(void *ctx);
    // Does the running image verify, hash and signature, and is it signed with this key?
    bool (*image_ok)(void *ctx, const uint8_t key[BOOTKEY_HASH_LEN]);
    // Before a step's writes: what it may write from now on (secure_allowed).
    void (*step)(void *ctx, secure_step_t step, unsigned slot);
    void (*say)(const char *text);      // progress
} secure_ops_t;

secure_state_t secure_state(const secure_ops_t *ops, const secure_job_t *job, secure_step_t step);

// Why it can't be run at all as things are, changing nothing, or NULL.
const char *secure_refused(const secure_ops_t *ops, const secure_job_t *job);

// Is anything left to do?
bool secure_missing(const secure_ops_t *ops, const secure_job_t *job);

// Do it. NULL if all of it is done, else what stopped it; *at is the step.
const char *secure_run(const secure_ops_t *ops, const secure_job_t *job, secure_step_t *at);

const char *secure_step_text(secure_step_t step);

// A second fence, for the code that programs OTP: may this step write these bits? `old` is what the row
// holds and `bits` what it would hold, both raw. `slot`: for the two keys.
bool secure_allowed(secure_step_t step, unsigned slot, unsigned row, uint32_t old, uint32_t bits);

// The raw row of a page's lock word that says who may write it (PAGEn_LOCK1).
#define SECURE_LOCK1_ROW(page) (0xf81u + 2u * (page))

#endif
