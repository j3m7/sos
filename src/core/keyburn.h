// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Adding and revoking a boot key in one-time-programmable (OTP) memory: the steps, in the order
// that keeps every interruption safe. EVERY WRITE HERE IS PERMANENT
// (docs/security/keys-on-the-board.md §6 and §7).
//
// - Add: the key's hash goes into a blank slot, a row at a time, each read back; the whole slot is
//   read again; only then is it marked valid. The boot ROM ignores a slot that isn't. Cut short, the
//   same key can be added again: a slot that holds a part of its hash and nothing else is
//   finished. Every bit must be right, not only what error correction makes of them. A slot that
//   ends up with something else in it is marked invalid, and is spent.
// - Revoke: the slot is marked invalid. Refused if the key of the running firmware would then be in no
//   usable slot: the board would never start again.
//
// Who may ask for either, and the signatures for an add, is not decided here (core/keyadd.h,
// core/keyops_board.c).
//
// No hardware in this file: OTP comes through keyburn_ops_t. Unit tested on the host against a
// model of OTP in which bits can be set and never cleared.

#ifndef SOS_KEYBURN_H
#define SOS_KEYBURN_H

#include <stdbool.h>
#include <stdint.h>

#include "core/bootkey.h"

#define KEYBURN_FLAGS_ROW    0x4bu      // BOOT_FLAGS1, three copies, two of which count
#define KEYBURN_FLAGS_COPIES 3u
#define KEYBURN_VALID(slot)   (1u << (slot))
#define KEYBURN_INVALID(slot) (1u << (8u + (slot)))
#define KEYBURN_KEY_ROW(slot, k) (0x80u + (slot) * BOOTKEY_SLOT_ROWS + (k))

typedef struct {
    void *ctx;
    uint32_t (*raw)(void *ctx, unsigned row);   // 24 bits; 0xffffffff: can't be read
    uint16_t (*ecc)(void *ctx, unsigned row);   // the corrected data
    // Program a row: with error correction, or its raw bits to `bits`, which includes what is set
    // already. Whether it worked is told by reading back, not by the answer.
    bool (*write_ecc)(void *ctx, unsigned row, uint16_t value);
    bool (*write_raw)(void *ctx, unsigned row, uint32_t bits);
    void (*tick)(void *ctx);            // before every write: feed the watchdog. May be NULL
} keyburn_ops_t;

typedef enum {
    KEYBURN_OK,                 // done, or for a check: it can be done
    KEYBURN_UNREADABLE,         // the slots or their marks can't be read
    KEYBURN_THERE,              // add: the key is in a usable slot already
    KEYBURN_REVOKED,            // add: it is in a slot that was revoked; revoke: it was already
    KEYBURN_FULL,               // add: no blank slot is left
    KEYBURN_NO_SLOT,            // revoke: no such slot
    KEYBURN_BLANK,              // revoke: the slot holds no key
    KEYBURN_IN_USE,             // revoke: the running firmware's key would have no usable slot
    KEYBURN_WRITE,              // a write didn't take. Nothing is spoiled: it can be run again
    KEYBURN_SPENT,              // add: the slot ended up with something else: it is marked invalid
} keyburn_result_t;

// Which slot an add of this hash would use, changing nothing.
keyburn_result_t keyburn_add_check(const keyburn_ops_t *ops, const uint8_t hash[BOOTKEY_HASH_LEN],
                                   unsigned *slot);
keyburn_result_t keyburn_add(const keyburn_ops_t *ops, const uint8_t hash[BOOTKEY_HASH_LEN],
                             unsigned *slot);

// `running`: the hash of the key the running firmware is signed with.
keyburn_result_t keyburn_revoke_check(const keyburn_ops_t *ops, unsigned slot,
                                      const uint8_t running[BOOTKEY_HASH_LEN]);
keyburn_result_t keyburn_revoke(const keyburn_ops_t *ops, unsigned slot,
                                const uint8_t running[BOOTKEY_HASH_LEN]);

// Is this key in a usable slot, every bit of its rows right?
bool keyburn_trusts(const keyburn_ops_t *ops, const uint8_t hash[BOOTKEY_HASH_LEN]);

// Is a slot marked valid, in any copy, and not revoked, that doesn't hold exactly `a` or `b` (b may be
// NULL)? KEYBURN_OK: none. KEYBURN_FULL: there is one. Or KEYBURN_UNREADABLE.
keyburn_result_t keyburn_strangers(const keyburn_ops_t *ops, const uint8_t a[BOOTKEY_HASH_LEN],
                                   const uint8_t *b);

// A sentence for the result, without a newline.
const char *keyburn_text(keyburn_result_t r);

// A second fence, for the code that programs OTP: may the job write these rows and bits? `old` is what the
// row holds and `bits` what it would hold, both raw; for a key's row, which only an add may
// write, they aren't looked at.
typedef struct {
    bool add;                           // else a revoke
    unsigned slot;
} keyburn_job_t;
bool keyburn_allowed(const keyburn_job_t *job, unsigned row, uint32_t old, uint32_t bits);

#endif
