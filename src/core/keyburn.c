// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See keyburn.h.

#include "core/keyburn.h"

#include <string.h>

#include "core/statecheck.h"

#define UNREADABLE 0xffffffffu
#define ROW_BITS   0xffffffu

typedef struct {
    bootkey_otp_t otp;                  // as the boot ROM sees it: corrected and voted
    uint32_t any, all;                  // flag bits that at least one copy has, and that all have
} view_t;

static uint16_t half(const uint8_t *hash, unsigned k) {
    return (uint16_t)(hash[2 * k] | hash[2 * k + 1] << 8);
}

static bool look(const keyburn_ops_t *ops, view_t *v) {
    memset(v, 0, sizeof(*v));
    uint32_t flags[KEYBURN_FLAGS_COPIES];
    v->all = UNREADABLE;
    for (unsigned i = 0; i < KEYBURN_FLAGS_COPIES; i++) {
        flags[i] = ops->raw(ops->ctx, KEYBURN_FLAGS_ROW + i);
        if (flags[i] == UNREADABLE)
            return false;
        v->any |= flags[i];
        v->all &= flags[i];
    }
    uint32_t voted = bootkey_vote(flags, KEYBURN_FLAGS_COPIES, 2);
    v->otp.valid = voted & 0xfu;
    v->otp.invalid = voted >> 8 & 0xfu;
    for (unsigned s = 0; s < BOOTKEY_SLOTS; s++) {
        uint16_t rows[BOOTKEY_SLOT_ROWS];
        for (unsigned k = 0; k < BOOTKEY_SLOT_ROWS; k++) {
            if (ops->raw(ops->ctx, KEYBURN_KEY_ROW(s, k)) == UNREADABLE)
                return false;
            rows[k] = ops->ecc(ops->ctx, KEYBURN_KEY_ROW(s, k));
        }
        bootkey_slot_hash(rows, v->otp.slot[s]);
    }
    return true;
}

// How many of a row's bits are wrong for this value: 0, it is exactly right. In either form the chip
// takes: as it is, or inverted with the top two bits set (its repair of a bit that was set from the
// factory). The corrected data alone won't do: with two wrong check bits it can still read right,
// and the boot ROM doesn't start a board with such a row in a valid key.
static unsigned wrong_bits(const keyburn_ops_t *ops, unsigned row, uint16_t value) {
    uint32_t raw = ops->raw(ops->ctx, row);
    if (raw == UNREADABLE)
        return 24;
    if (raw >> 22 == 3u)
        raw ^= ROW_BITS;
    return (unsigned)__builtin_popcount(raw ^ statecheck_otp_ecc(value));
}

// The bits a row can still be brought to for this value, in one form or the other; 0xffffffff if in
// neither, as a bit is set that neither has.
static uint32_t row_target(uint32_t raw, uint16_t value) {
    uint32_t want = statecheck_otp_ecc(value);
    return raw == UNREADABLE ? UNREADABLE : !(raw & ~want) ? want : !(raw & want) ? want ^ ROW_BITS : UNREADABLE;
}

static bool slot_within(const keyburn_ops_t *ops, unsigned slot, const uint8_t *hash, unsigned wrong) {
    for (unsigned k = 0; k < BOOTKEY_SLOT_ROWS; k++)
        if (wrong_bits(ops, KEYBURN_KEY_ROW(slot, k), half(hash, k)) > wrong)
            return false;
    return true;
}

// Could the slot still become this hash? The bits it has already, 0 for a blank one, or -1.
static int slot_fits(const keyburn_ops_t *ops, unsigned slot, const uint8_t *hash) {
    int bits = 0;
    for (unsigned k = 0; k < BOOTKEY_SLOT_ROWS; k++) {
        uint32_t raw = ops->raw(ops->ctx, KEYBURN_KEY_ROW(slot, k));
        if (row_target(raw, half(hash, k)) == UNREADABLE)
            return -1;
        bits += __builtin_popcount(raw);
    }
    return bits;
}

static void tick(const keyburn_ops_t *ops) {
    if (ops->tick)
        ops->tick(ops->ctx);
}

keyburn_result_t keyburn_add_check(const keyburn_ops_t *ops, const uint8_t hash[BOOTKEY_HASH_LEN],
                                   unsigned *slot) {
    view_t v;
    if (!look(ops, &v))
        return KEYBURN_UNREADABLE;
    int at;
    switch (bootkey_compare(&v.otp, hash, &at)) {
    case BOOTKEY_MATCH:
        *slot = (unsigned)at;           // cut short between the copies: finish them
        return v.all & KEYBURN_VALID(*slot) ? KEYBURN_THERE : KEYBURN_OK;
    case BOOTKEY_MATCH_INVALIDATED:
        *slot = (unsigned)at;
        return KEYBURN_REVOKED;
    default:
        break;
    }
    // The slot that has most of this key: an interrupted add's, else the first blank one. A slot with a
    // mark isn't used, in a single copy too, unless it is an add's own: those come last.
    int best = -1;
    for (unsigned s = 0; s < BOOTKEY_SLOTS; s++) {
        if ((v.any & KEYBURN_INVALID(s)) || ((unsigned)v.otp.valid >> s & 1u) ||
            ((v.any & KEYBURN_VALID(s)) && !slot_within(ops, s, hash, 0)))
            continue;
        int bits = slot_fits(ops, s, hash);
        if (bits > best) {
            best = bits;
            *slot = s;
        }
    }
    return best < 0 ? KEYBURN_FULL : KEYBURN_OK;
}

// Set one mark in every copy that lacks it. True if the boot ROM then sees it.
static bool mark(const keyburn_ops_t *ops, uint32_t bit) {
    unsigned have = 0;
    for (unsigned i = 0; i < KEYBURN_FLAGS_COPIES; i++) {
        unsigned row = KEYBURN_FLAGS_ROW + i;
        uint32_t raw = ops->raw(ops->ctx, row);
        if (raw != UNREADABLE && !(raw & bit)) {
            tick(ops);
            (void)ops->write_raw(ops->ctx, row, raw | bit);
            raw = ops->raw(ops->ctx, row);
        }
        have += raw != UNREADABLE && (raw & bit);
    }
    return have >= 2;
}

// One row of the hash. A few tries: a bit that didn't take the first time gets another go.
static bool put_row(const keyburn_ops_t *ops, unsigned row, uint16_t value) {
    for (unsigned go = 0; go < 4 && wrong_bits(ops, row, value); go++) {
        uint32_t raw = ops->raw(ops->ctx, row), to = row_target(raw, value);
        if (to == UNREADABLE)
            return false;
        tick(ops);
        if (raw == 0)
            (void)ops->write_ecc(ops->ctx, row, value);
        else
            (void)ops->write_raw(ops->ctx, row, to);
    }
    return !wrong_bits(ops, row, value);
}

keyburn_result_t keyburn_add(const keyburn_ops_t *ops, const uint8_t hash[BOOTKEY_HASH_LEN],
                             unsigned *slot) {
    keyburn_result_t r = keyburn_add_check(ops, hash, slot);
    if (r != KEYBURN_OK)
        return r;
    unsigned s = *slot;
    view_t v;
    if (!look(ops, &v))
        return KEYBURN_UNREADABLE;
    // Trusted already, with a copy of the mark missing: only that. Its rows are left alone, and it is
    // never marked invalid here: firmware may depend on it.
    if (bootkey_slot_usable(&v.otp, s))
        return mark(ops, KEYBURN_VALID(s)) ? KEYBURN_OK : KEYBURN_WRITE;
    for (unsigned k = 0; k < BOOTKEY_SLOT_ROWS; k++) {
        unsigned row = KEYBURN_KEY_ROW(s, k);
        if (put_row(ops, row, half(hash, k)))
            continue;
        if (ops->raw(ops->ctx, row) == 0 || ops->raw(ops->ctx, row) == UNREADABLE)
            return KEYBURN_WRITE;       // nothing took at all
        (void)mark(ops, KEYBURN_INVALID(s));    // a bit too many, or one that never takes
        return KEYBURN_SPENT;
    }
    // All of it again, every bit, before it counts.
    if (!slot_within(ops, s, hash, 0))
        return KEYBURN_WRITE;
    return mark(ops, KEYBURN_VALID(s)) ? KEYBURN_OK : KEYBURN_WRITE;
}

keyburn_result_t keyburn_revoke_check(const keyburn_ops_t *ops, unsigned slot,
                                      const uint8_t running[BOOTKEY_HASH_LEN]) {
    if (slot >= BOOTKEY_SLOTS)
        return KEYBURN_NO_SLOT;
    view_t v;
    if (!look(ops, &v))
        return KEYBURN_UNREADABLE;
    if (bootkey_slot_blank(&v.otp, slot) && !(v.any & (KEYBURN_VALID(slot) | KEYBURN_INVALID(slot))))
        return KEYBURN_BLANK;
    bool left = false;
    for (unsigned s = 0; s < BOOTKEY_SLOTS; s++)
        left |= s != slot && bootkey_slot_usable(&v.otp, s) &&
                slot_within(ops, s, running, 1);    // one wrong bit in a row is put right
    if (!left)
        return KEYBURN_IN_USE;
    if (v.all & KEYBURN_INVALID(slot))  // else some copy lacks it: finish them
        return KEYBURN_REVOKED;
    return KEYBURN_OK;
}

keyburn_result_t keyburn_revoke(const keyburn_ops_t *ops, unsigned slot,
                                const uint8_t running[BOOTKEY_HASH_LEN]) {
    keyburn_result_t r = keyburn_revoke_check(ops, slot, running);
    if (r != KEYBURN_OK)
        return r;
    return mark(ops, KEYBURN_INVALID(slot)) ? KEYBURN_OK : KEYBURN_WRITE;
}

bool keyburn_trusts(const keyburn_ops_t *ops, const uint8_t hash[BOOTKEY_HASH_LEN]) {
    view_t v;
    if (!look(ops, &v))
        return false;
    for (unsigned s = 0; s < BOOTKEY_SLOTS; s++)
        if (bootkey_slot_usable(&v.otp, s) && slot_within(ops, s, hash, 0))
            return true;
    return false;
}

keyburn_result_t keyburn_strangers(const keyburn_ops_t *ops, const uint8_t a[BOOTKEY_HASH_LEN],
                                   const uint8_t *b) {
    view_t v;
    if (!look(ops, &v))
        return KEYBURN_UNREADABLE;
    for (unsigned s = 0; s < BOOTKEY_SLOTS; s++)
        if ((v.any & KEYBURN_VALID(s)) && !((unsigned)v.otp.invalid >> s & 1u) &&
            !slot_within(ops, s, a, 0) && !(b && slot_within(ops, s, b, 0)))
            return KEYBURN_FULL;
    return KEYBURN_OK;
}

const char *keyburn_text(keyburn_result_t r) {
    switch (r) {
    case KEYBURN_OK:         return "done";
    case KEYBURN_UNREADABLE: return "the boot key slots can't be read";
    case KEYBURN_THERE:      return "this board trusts that key already";
    case KEYBURN_REVOKED:    return "that key was revoked on this board, for good";
    case KEYBURN_FULL:       return "no blank slot is left: a board has four, ever";
    case KEYBURN_NO_SLOT:    return "the slots are 0 to 3";
    case KEYBURN_BLANK:      return "that slot holds no key";
    case KEYBURN_IN_USE:     return "the running firmware needs that key: start firmware signed with another "
                                    "trusted key first";
    case KEYBURN_WRITE:      return "a write didn't take; nothing is spoiled, and it can be run again";
    case KEYBURN_SPENT:      return "the slot didn't take the key and is spent; the others are as they were";
    }
    return "?";
}

bool keyburn_allowed(const keyburn_job_t *job, unsigned row, uint32_t old, uint32_t bits) {
    if (job->slot >= BOOTKEY_SLOTS)
        return false;
    if (row >= KEYBURN_FLAGS_ROW && row < KEYBURN_FLAGS_ROW + KEYBURN_FLAGS_COPIES) {
        uint32_t may = KEYBURN_INVALID(job->slot) | (job->add ? KEYBURN_VALID(job->slot) : 0);
        return old != UNREADABLE && !(bits & ~old & ~may);
    }
    return job->add && row >= KEYBURN_KEY_ROW(job->slot, 0) &&
           row < KEYBURN_KEY_ROW(job->slot, BOOTKEY_SLOT_ROWS);
}
