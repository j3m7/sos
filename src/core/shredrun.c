// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See shredrun.h.

#include "core/shredrun.h"

#include <stdio.h>
#include <string.h>

#include "core/secureburn.h"
#include "core/shredlock.h"

static bool erase(const shredrun_ops_t *ops, shred_area_t area) {
    return ops->erase(ops->ctx, area) || ops->erase(ops->ctx, area);    // once more, if it didn't take
}

bool shredrun_sectors(const shredrun_sectors_t *ops, uint32_t from, uint32_t end, uint32_t sector) {
    bool all = true;
    for (uint32_t at = from; at < end; at += sector) {
        ops->alive();
        if (!ops->blank(at) && !ops->erase(at))
            all = false;
    }
    return all;
}

static bool shred_allowed(unsigned row, uint32_t old, uint32_t bits) {
    (void)old;
    return shredotp_allowed(row, bits, SECURE_LOCK1_ROW(0));
}

bool shredrun_burn_allowed(unsigned row, uint32_t old, uint32_t bits) {
    return secure_allowed(SECURE_ROOT, 0, row, old, bits);
}

bool shredrun_begin(const shredrun_ops_t *ops, const uint8_t rec[SHREDREC_LEN]) {
    if (!ops->record(ops->ctx, rec))
        return false;
    for (unsigned a = 0; a < SHRED_UPDATE; a++)
        (void)erase(ops, (shred_area_t)a);
    ops->card_headers(ops->ctx);
    return true;
}

static roototp_find_t find(const shredrun_ops_t *ops) {
    unsigned i;
    return roototp_find(&ops->root->reader, &i);
}

// Will the next start have a root secret, or a place for one? As rootsource.c decides it.
static bool usable_secret(const shredrun_ops_t *ops) {
    const roototp_reader_t *r = &ops->root->reader;
    uint8_t s[ROOTOTP_SECRET_LEN] = { 0 };
    unsigned i;
    roototp_find_t found = roototp_find(r, &i);
    bool there = found == ROOTOTP_FOUND, read_ok = there && roototp_read(r, i, s);
    bool ok = roototp_choose(found, read_ok, there && roototp_locks_ok(r, i, NULL),
                             ops->console_only(ops->ctx)) != ROOTSRC_NONE;
    for (volatile uint8_t *v = s; v < s + sizeof(s); v++)
        *v = 0;
    return ok;
}

// A page that goes wrong is overwritten, and the next one tried: without a secret the board is
// locked out, so there is nothing to keep the pages for.
static bool new_secret(const shredrun_ops_t *ops, shred_report_t *report, bool *in_the_way) {
    *in_the_way = false;
    for (unsigned n = 0; n < ROOTOTP_PAGES; n++) {
        rootburn_report_t rep;
        ops->fence(ops->ctx, shredrun_burn_allowed);
        rootburn_run(ops->root, false, &rep);
        if (rep.result == ROOTBURN_OK || rep.result == ROOTBURN_RELOCKED || rep.result == ROOTBURN_HAS_SECRET)
            return true;
        *in_the_way = rep.result == ROOTBURN_EARLIER_LOCK;
        report->no_random = rep.result == ROOTBURN_RANDOM;
        if (rep.nothing_landed || !rep.wrote)
            return false;
        shredotp_report_t again;
        ops->fence(ops->ctx, shred_allowed);
        shredotp_run(ops->root, &again);
    }
    return false;
}

void shredrun_finish(const shredrun_ops_t *ops, unsigned flags, shred_report_t *rep) {
    memset(rep, 0, sizeof(*rep));
    rep->flags = flags;

    ops->say("settings, keys and history... ");
    for (unsigned a = 0; a < SHRED_UPDATE; a++)
        if (!erase(ops, (shred_area_t)a))
            rep->areas_failed |= 1u << a;
    ops->say(rep->areas_failed ? "FAILED\n" : "done\n");

    ops->say("root secret in OTP... ");
    ops->fence(ops->ctx, shred_allowed);
    shredotp_run(ops->root, &rep->otp);
    ops->say(rep->otp.secret_left ? "STILL THERE\n" : rep->otp.failed ? "FAILED in part\n" : "done\n");

    ops->say("memory... ");
    ops->memory(ops->ctx);
    ops->say("done\n");

    ops->say(flags & SHRED_FULL ? "card, every sector: hours... " : "card... ");
    rep->card = ops->card(ops->ctx, flags & SHRED_FULL);
    ops->say(rep->card == SHRED_CARD_DONE ? "done\n" : rep->card == SHRED_CARD_NONE ? "NO CARD ANSWERED\n"
             : rep->card == SHRED_CARD_LEFT ? "erased, but SOME OF IT STILL HOLDS DATA\n" : "FAILED\n");

    if (!erase(ops, SHRED_UPDATE))
        rep->areas_failed |= 1u << SHRED_UPDATE;
    if (!erase(ops, SHRED_HISTORY))     // each start wrote to it
        rep->areas_failed |= 1u << SHRED_HISTORY;

    if (flags & SHRED_LOCK) {
        ops->say("this board, for good... ");
        ops->fence(ops->ctx, shredlock_allowed);
        rep->lock_failed = shredlock_run(ops->otp);
        ops->say(rep->lock_failed ? "FAILED\n" : "done\n");
        return;
    }
    // Last: once it is there, all else is done, and the record no longer fits.
    if (ops->console_only(ops->ctx) && !rep->otp.secret_left && find(ops) != ROOTOTP_FOUND) {
        ops->say("a new root secret... ");
        bool in_the_way;                // an earlier page that can't be locked: no start changes that
        rep->new_secret = new_secret(ops, rep, &in_the_way);
        rep->locked_out = !rep->new_secret;
        rep->again = rep->locked_out && !in_the_way && find(ops) == ROOTOTP_NONE_YET;
        ops->say(rep->new_secret ? "done\n" : rep->again ? "FAILED\n"
                 : "FAILED: this board's console stays locked\n");
    }
    rep->no_keys = !usable_secret(ops);
}

void shredrun_waiting(char out[SHREDRUN_WAITING_MAX], const shred_report_t *rep, const char *check) {
    snprintf(out, SHREDRUN_WAITING_MAX, "The data is gone. This board waits for a new root secret, and can't be used until it "
             "has one.\n%s%s.", check ? "A self-check that new keys need has failed: " : rep->no_random
             ? "The chip gave no good random numbers for it" : "A write to the chip didn't take", check ? check : "");
}

const char *shredrun_ending(const shred_report_t *rep) {
    if (rep->no_keys && rep->otp.secret_left)
        return "NOT ALL DONE: the old root secret couldn't be overwritten in full, and the board can't use what\n"
               "is left of it, nor get a new one. It can't be used again: its console stays locked. If what it\n"
               "kept matters, destroy the chip, and the card too if that failed above.\n";
    if (rep->no_keys)
        return "Done, but without a root secret this board can't be used again.\n";
    return "Done. Restarting: run `setup` to use the board again.\n";
}
