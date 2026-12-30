// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See shredotp.h.

#include "core/shredotp.h"

#include <stdint.h>
#include <string.h>

#define ALL        0xffffffu
#define UNREADABLE 0xffffffffu
#define THREE(b)   ((b) | (b) << 8 | (b) << 16)
#define LOCK_WORD  THREE(SHREDOTP_LOCK_BYTE)
#define LOCK_FIRST THREE(SHREDOTP_LOCK_BYTE & ~3u)      // all but what stops Secure code, this one

static bool set_row(const rootburn_ops_t *ops, unsigned row) {
    const roototp_reader_t *r = &ops->reader;
    if (r->raw(r->ctx, row) == ALL)
        return true;
    if (ops->tick)
        ops->tick(ops->ctx);
    return ops->write_raw(ops->ctx, row, ALL) && r->raw(r->ctx, row) == ALL;
}

static void lock(const rootburn_ops_t *ops, unsigned page) {
    const roototp_reader_t *r = &ops->reader;
    uint32_t have = r->lock1(r->ctx, page);
    if (have == UNREADABLE || (have & LOCK_WORD) == LOCK_WORD)
        return;
    if (ops->tick)
        ops->tick(ops->ctx);
    // Secure code last: a page that it can't write takes no more lock bits either, and one that the
    // bootloader could still write is in the way of a new secret (rootburn.c).
    if ((have & LOCK_FIRST) != LOCK_FIRST) {
        (void)ops->write_lock1(ops->ctx, page, (have | LOCK_FIRST) & ALL);
        have = r->lock1(r->ctx, page);
        if (have == UNREADABLE || (have & LOCK_FIRST) != LOCK_FIRST)
            return;                     // still writable: the next run tries again
    }
    // Nothing is lost if it doesn't take: there is nothing left to read or to write.
    (void)ops->write_lock1(ops->ctx, page, (have | LOCK_WORD) & ALL);
}

static bool overwrite(const rootburn_ops_t *ops, unsigned index) {
    bool ok = set_row(ops, ROOTOTP_ROW(index, ROOTOTP_MARKER_ROW));
    for (unsigned row = 0; row < ROOTOTP_PAGE_ROWS; row++)
        if (roototp_used_row(row) && !set_row(ops, ROOTOTP_ROW(index, row)))
            ok = false;
    return ok;
}

void shredotp_run(const rootburn_ops_t *ops, shredotp_report_t *rep) {
    const roototp_reader_t *r = &ops->reader;
    memset(rep, 0, sizeof(*rep));
    // From the last page down. The secret is in the last one written, so it goes first, and a cut
    // anywhere after that leaves a page behind it that says so (shredrec.c, otp_says_so()).
    for (unsigned i = ROOTOTP_PAGES; i-- > 0;) {
        unsigned page = ROOTOTP_FIRST_PAGE + i, bit = 1u << i;
        roototp_page_t was = roototp_page(r, i);
        bool written = false;           // roototp_page() calls a blank page that is locked "spent"
        bool all_set = true;            // not only the marker, which is what makes it shredded
        for (unsigned row = 0; row < ROOTOTP_PAGE_ROWS; row++) {
            uint32_t v = r->raw(r->ctx, ROOTOTP_ROW(i, row));
            written = written || v != 0;
            all_set = all_set && (!roototp_used_row(row) || v == ALL);
        }
        if (!written)
            continue;
        if (was == ROOTOTP_UNREADABLE) {
            rep->failed |= bit;
        } else if (all_set) {
            rep->shredded |= bit;
            lock(ops, page);
        } else if (!roototp_secure_can_write(r->lock1(r->ctx, page))) {
            rep->kept |= bit;
        } else if (!overwrite(ops, i)) {
            rep->failed |= bit;         // left writable: the next run tries the rest again
        } else {
            rep->shredded |= bit;
            lock(ops, page);
        }
        roototp_page_t now = roototp_page(r, i);
        if (now == ROOTOTP_COMPLETE || now == ROOTOTP_UNREADABLE)
            rep->secret_left = true;
    }
}

bool shredotp_allowed(unsigned row, unsigned bits, unsigned lock1_row0) {
    for (unsigned i = 0; i < ROOTOTP_PAGES; i++) {
        if (row == lock1_row0 + 2 * (ROOTOTP_FIRST_PAGE + i))
            return (bits & LOCK_FIRST) == LOCK_FIRST;
        if (row / ROOTOTP_PAGE_ROWS == ROOTOTP_FIRST_PAGE + i)
            return roototp_used_row(row % ROOTOTP_PAGE_ROWS) && bits == ALL;
    }
    return false;
}
