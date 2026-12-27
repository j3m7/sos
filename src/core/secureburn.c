// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See secureburn.h.

#include "core/secureburn.h"

#include <string.h>

#include "core/consoleonly.h"

#define UNREADABLE 0xffffffffu

// A flag stored several times over: `count` of the copies must have it for it to count here. The
// chip needs 3 of CRIT1's eight; more are asked for, as copies are there to be lost.
typedef struct { unsigned row, copies, count; uint32_t bit; } flag_t;
static const flag_t scratch = { 0x48, 3, 2, 1u << 16 };     // BOOT_FLAGS0.DISABLE_WATCHDOG_SCRATCH
static const flag_t debug = { 0x40, 8, 6, 1u << 2 };        // CRIT1.DEBUG_DISABLE
static const flag_t boot = { 0x40, 8, 6, 1u << 0 };         // CRIT1.SECURE_BOOT_ENABLE

// Boot loader read-only, in each of the lock word's three copies. The firmware's own lock stays
// open: that is what lets key mode write and `picotool` not.
#define BL_READ_ONLY 0x101010u
static const uint8_t locked[] = { 1, 2, 3, 62 };            // 62 last: it closes the words of the others

static uint32_t raw(const secure_ops_t *ops, unsigned row) {
    return ops->otp.raw(ops->otp.ctx, row);
}

static void write_raw(const secure_ops_t *ops, unsigned row, uint32_t bits) {
    if (ops->otp.tick)
        ops->otp.tick(ops->otp.ctx);
    (void)ops->otp.write_raw(ops->otp.ctx, row, bits);
}

static secure_state_t flag_state(const secure_ops_t *ops, const flag_t *f) {
    bool all = true;
    for (unsigned i = 0; i < f->copies; i++) {
        uint32_t v = raw(ops, f->row + i);
        if (v == UNREADABLE)
            return SECURE_IN_THE_WAY;
        all = all && (v & f->bit);
    }
    return all ? SECURE_DONE : SECURE_TODO;
}

static bool flag_set(const secure_ops_t *ops, const flag_t *f) {
    unsigned have = 0;
    for (unsigned i = 0; i < f->copies; i++) {
        uint32_t v = raw(ops, f->row + i);
        if (v == UNREADABLE)
            continue;
        if (!(v & f->bit))
            write_raw(ops, f->row + i, v | f->bit);
        v = raw(ops, f->row + i);
        have += v != UNREADABLE && (v & f->bit);
    }
    return have >= f->count;
}

// Two of three count; a copy with another bit set can't be put right.
static secure_state_t marker_state(const secure_ops_t *ops) {
    unsigned good = 0, open = 0;
    for (unsigned i = 0; i < CONSOLEONLY_COPIES; i++) {
        uint32_t v = raw(ops, CONSOLEONLY_ROW + i);
        if (v == CONSOLEONLY_PATTERN)
            good++;
        else if (v != UNREADABLE && !(v & ~CONSOLEONLY_PATTERN))
            open++;
    }
    return good + open < 2 ? SECURE_IN_THE_WAY : open ? SECURE_TODO : SECURE_DONE;
}

static bool marker_set(const secure_ops_t *ops) {
    unsigned good = 0;
    for (unsigned i = 0; i < CONSOLEONLY_COPIES; i++) {
        unsigned row = CONSOLEONLY_ROW + i;
        uint32_t v = raw(ops, row);
        if (v != CONSOLEONLY_PATTERN && v != UNREADABLE && !(v & ~CONSOLEONLY_PATTERN))
            write_raw(ops, row, CONSOLEONLY_PATTERN);
        good += raw(ops, row) == CONSOLEONLY_PATTERN;
    }
    return good >= 2;
}

static secure_state_t locks_state(const secure_ops_t *ops) {
    secure_state_t st = SECURE_DONE;
    for (unsigned i = 0; i < sizeof(locked); i++) {
        uint32_t v = raw(ops, SECURE_LOCK1_ROW(locked[i]));
        if (v == UNREADABLE)
            return SECURE_IN_THE_WAY;
        if ((v & BL_READ_ONLY) != BL_READ_ONLY)
            st = SECURE_TODO;
    }
    return st;
}

static bool locks_set(const secure_ops_t *ops) {
    for (unsigned i = 0; i < sizeof(locked); i++) {
        unsigned row = SECURE_LOCK1_ROW(locked[i]);
        uint32_t v = raw(ops, row);
        if (v == UNREADABLE)
            return false;
        if ((v & BL_READ_ONLY) == BL_READ_ONLY)
            continue;
        write_raw(ops, row, v | BL_READ_ONLY);
        v = raw(ops, row);
        if (v == UNREADABLE || (v & BL_READ_ONLY) != BL_READ_ONLY)
            return false;               // and lock word 62 isn't reached: it can be run again
    }
    return true;
}

static secure_state_t key_state(const secure_ops_t *ops, const uint8_t *hash) {
    unsigned slot;
    keyburn_result_t r = keyburn_add_check(&ops->otp, hash, &slot);
    return r == KEYBURN_THERE ? SECURE_DONE : r == KEYBURN_OK ? SECURE_TODO : SECURE_IN_THE_WAY;
}

secure_state_t secure_state(const secure_ops_t *ops, const secure_job_t *job, secure_step_t step) {
    if (job->on_already && step <= SECURE_SPARE)
        return SECURE_NOT_HERE;
    switch (step) {
    case SECURE_ROOT:
        return ops->root_ok(ops->otp.ctx) ? SECURE_DONE
             : ops->root_can(ops->otp.ctx) ? SECURE_TODO : SECURE_IN_THE_WAY;
    case SECURE_KEY:     return key_state(ops, job->key);
    case SECURE_SPARE:   return job->has_spare ? key_state(ops, job->spare) : SECURE_NOT_HERE;
    case SECURE_SCRATCH: return job->has_update ? SECURE_NOT_HERE : flag_state(ops, &scratch);
    case SECURE_MARKER:  return marker_state(ops);
    case SECURE_DEBUG:   return flag_state(ops, &debug);
    case SECURE_LOCKS:   return locks_state(ops);
    case SECURE_BOOT:    return flag_state(ops, &boot);
    case SECURE_STEPS:   break;
    }
    return SECURE_IN_THE_WAY;
}

bool secure_missing(const secure_ops_t *ops, const secure_job_t *job) {
    for (unsigned s = 0; s < SECURE_STEPS; s++) {
        secure_state_t st = secure_state(ops, job, (secure_step_t)s);
        if (st == SECURE_TODO || st == SECURE_IN_THE_WAY)
            return true;
    }
    return false;
}

const char *secure_refused(const secure_ops_t *ops, const secure_job_t *job) {
    static char way[96];
    // On an open board, a key someone else put there would be trusted from now on.
    if (!job->on_already) {
        keyburn_result_t r = keyburn_strangers(&ops->otp, job->key, job->has_spare ? job->spare : NULL);
        if (r == KEYBURN_UNREADABLE)
            return keyburn_text(r);
        if (r != KEYBURN_OK)
            return "a slot is marked valid and holds a key that is neither this firmware's nor the spare "
                   "given (`bootkey` lists them)";
    }
    for (unsigned s = 0; s < SECURE_STEPS; s++)
        if (secure_state(ops, job, (secure_step_t)s) == SECURE_IN_THE_WAY) {
            strcpy(way, "something is in the way of this step: ");
            strncat(way, secure_step_text((secure_step_t)s), sizeof(way) - strlen(way) - 1);
            return way;
        }
    if (job->on_already && !ops->root_ok(ops->otp.ctx))
        return "this board has no root secret in OTP that works";
    if (!keyburn_trusts(&ops->otp, job->key) && job->on_already)
        return "the running firmware's key isn't in a valid slot";
    if (!ops->image_ok(ops->otp.ctx, job->key))
        return "the running firmware's signature doesn't verify";
    return NULL;
}

static const char *add_key(const secure_ops_t *ops, secure_step_t step, const uint8_t *hash) {
    for (unsigned go = 0; go < BOOTKEY_SLOTS; go++) {   // a slot that goes wrong is spent: the next
        unsigned slot;
        keyburn_result_t r = keyburn_add_check(&ops->otp, hash, &slot);
        if (r == KEYBURN_OK) {
            ops->step(ops->otp.ctx, step, slot);
            r = keyburn_add(&ops->otp, hash, &slot);
        }
        if (r == KEYBURN_OK || r == KEYBURN_THERE)
            return NULL;
        if (r != KEYBURN_SPENT)
            return keyburn_text(r);
    }
    return keyburn_text(KEYBURN_FULL);
}

static const char *root(const secure_ops_t *ops) {
    rootburn_report_t rep;
    rootburn_run(ops->root, false, &rep);
    if (rep.result != ROOTBURN_OK && rep.result != ROOTBURN_RELOCKED && rep.result != ROOTBURN_HAS_SECRET)
        return rootburn_result_text(rep.result);
    return ops->root_ok(ops->otp.ctx) ? NULL : "the root secret doesn't read back";
}

// Once more, everything a board with secure boot on needs to start.
static const char *turn_on(const secure_ops_t *ops, const secure_job_t *job) {
    if (!keyburn_trusts(&ops->otp, job->key))
        return "the running firmware's key isn't whole in a valid slot";
    if (keyburn_strangers(&ops->otp, job->key, job->has_spare ? job->spare : NULL) != KEYBURN_OK &&
        !job->on_already)
        return "a valid slot holds another key";
    if (!ops->image_ok(ops->otp.ctx, job->key))
        return "the running firmware's signature doesn't verify";
    ops->step(ops->otp.ctx, SECURE_BOOT, 0);
    return flag_set(ops, &boot) ? NULL : "a write didn't take";
}

const char *secure_run(const secure_ops_t *ops, const secure_job_t *job, secure_step_t *at) {
    *at = SECURE_ROOT;
    const char *why = secure_refused(ops, job);
    if (why)
        return why;
    for (unsigned s = 0; s < SECURE_STEPS; s++) {
        *at = (secure_step_t)s;
        secure_state_t st = secure_state(ops, job, *at);
        if (st == SECURE_DONE || st == SECURE_NOT_HERE)
            continue;
        ops->say(secure_step_text(*at));
        ops->say("... ");
        ops->step(ops->otp.ctx, *at, BOOTKEY_SLOTS);    // no slot yet
        bool ok = true;
        why = NULL;
        switch (*at) {
        case SECURE_ROOT:    why = root(ops); break;
        case SECURE_KEY:     why = add_key(ops, *at, job->key); break;
        case SECURE_SPARE:   why = add_key(ops, *at, job->spare); break;
        case SECURE_SCRATCH: ok = flag_set(ops, &scratch); break;
        case SECURE_MARKER:  // a board with it and no root secret would have no keys at all
            ok = ops->root_ok(ops->otp.ctx) && marker_set(ops);
            break;
        case SECURE_DEBUG:   ok = flag_set(ops, &debug); break;
        case SECURE_LOCKS:   ok = locks_set(ops); break;
        case SECURE_BOOT:    why = turn_on(ops, job); break;
        case SECURE_STEPS:   break;
        }
        if (!ok)
            why = "a write didn't take";
        if (why) {
            ops->say("STOPPED\n");
            return why;
        }
        ops->say("done\n");
    }
    return NULL;
}

const char *secure_step_text(secure_step_t step) {
    switch (step) {
    case SECURE_ROOT:    return "a root secret in OTP";
    case SECURE_KEY:     return "this firmware's key trusted";
    case SECURE_SPARE:   return "the spare key trusted";
    case SECURE_SCRATCH: return "no boot loader on command";
    case SECURE_MARKER:  return "settings from the console only";
    case SECURE_DEBUG:   return "debug port off";
    case SECURE_LOCKS:   return "OTP closed to the boot loader";
    case SECURE_BOOT:    return "secure boot on";
    case SECURE_STEPS:   break;
    }
    return "?";
}

static bool in(unsigned row, unsigned first, unsigned count) {
    return row >= first && row < first + count;
}

bool secure_allowed(secure_step_t step, unsigned slot, unsigned row, uint32_t old, uint32_t bits) {
    if (old == UNREADABLE)
        return false;
    uint32_t more = bits & ~old;
    switch (step) {
    case SECURE_ROOT:
        if (in(row, ROOTOTP_ROW(0, 0), ROOTOTP_PAGES * ROOTOTP_PAGE_ROWS))
            return true;
        for (unsigned i = 0; i < ROOTOTP_PAGES; i++)
            if (row == SECURE_LOCK1_ROW(ROOTOTP_FIRST_PAGE + i))
                return !(more & ~ROOTBURN_LOCK_WORD);
        return false;
    case SECURE_KEY:
    case SECURE_SPARE: {
        keyburn_job_t add = { .add = true, .slot = slot };
        return keyburn_allowed(&add, row, old, bits);
    }
    case SECURE_SCRATCH: return in(row, scratch.row, scratch.copies) && !(more & ~scratch.bit);
    case SECURE_MARKER:  return in(row, CONSOLEONLY_ROW, CONSOLEONLY_COPIES) && !(more & ~CONSOLEONLY_PATTERN);
    case SECURE_DEBUG:   return in(row, debug.row, debug.copies) && !(more & ~debug.bit);
    case SECURE_BOOT:    return in(row, boot.row, boot.copies) && !(more & ~boot.bit);
    case SECURE_LOCKS:
        for (unsigned i = 0; i < sizeof(locked); i++)
            if (row == SECURE_LOCK1_ROW(locked[i]))
                return !(more & ~BL_READ_ONLY);
        return false;
    case SECURE_STEPS:   break;
    }
    return false;
}
