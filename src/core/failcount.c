// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See failcount.h.

#include "core/failcount.h"

#include <string.h>

#define ATTEMPTS_OFFSET (1 * FAILCOUNT_PAGE)
#define CLEARED_OFFSET  (ATTEMPTS_OFFSET + FAILCOUNT_TRACK_BYTES)
#define SUDO_ATTEMPTS_OFFSET (CLEARED_OFFSET + FAILCOUNT_TRACK_BYTES)
#define SUDO_CLEARED_OFFSET  (SUDO_ATTEMPTS_OFFSET + FAILCOUNT_SUDO_TRACK_BYTES)
_Static_assert(SUDO_CLEARED_OFFSET + FAILCOUNT_SUDO_TRACK_BYTES <= FAILCOUNT_SECTOR, "the tracks fit");

static const uint8_t marker[8] = { 'S', 'O', 'S', 'F', 'A', 'I', 'L', '1' };

static const failcount_store_t *st;
static bool have_marker;

// The two counts in the sector, each of two tracks.
typedef struct {
    size_t attempts_at, cleared_at;     // where its tracks start
    size_t bytes;                       // how long each is
    unsigned attempts, cleared;         // bits cleared in each, as last read or written
    unsigned extra;                     // counted in RAM only: flash couldn't take them
} count_t;
enum { CONSOLE, SUDO, COUNTS };
static count_t counts[COUNTS] = {
    [CONSOLE] = { ATTEMPTS_OFFSET, CLEARED_OFFSET, FAILCOUNT_TRACK_BYTES, 0, 0, 0 },
    [SUDO] = { SUDO_ATTEMPTS_OFFSET, SUDO_CLEARED_OFFSET, FAILCOUNT_SUDO_TRACK_BYTES, 0, 0, 0 },
};

// A track's count: its leading cleared bits, lowest bit of the first byte first. Bits are
// cleared in that order, so anything after the first set bit isn't part of the count.
static unsigned track_count(const uint8_t *track, size_t bytes) {
    unsigned n = 0;
    for (size_t i = 0; i < bytes; i++) {
        uint8_t b = track[i];
        if (b == 0) {
            n += 8;
            continue;
        }
        while (!(b & 1u)) {
            n++;
            b >>= 1;
        }
        break;
    }
    return n;
}

static void load(void) {
    const uint8_t *s = st->read(st->ctx);
    have_marker = s && memcmp(s, marker, sizeof(marker)) == 0;     // no sector: nothing stored
    for (count_t *c = counts; c < counts + COUNTS; c++) {
        c->attempts = have_marker ? track_count(s + c->attempts_at, c->bytes) : 0;
        c->cleared = have_marker ? track_count(s + c->cleared_at, c->bytes) : 0;
        if (c->cleared > c->attempts)   // can't happen by our writes: don't make it a negative
            c->cleared = c->attempts;
    }
}

// Clear bits [from, to) of the track at `offset`, a page at a time. A page is programmed with
// all ones except the bits to clear, which leaves every other bit as it is.
static bool clear_bits(size_t offset, unsigned from, unsigned to) {
    while (from < to) {
        size_t byte = offset + from / 8, page = byte / FAILCOUNT_PAGE;
        uint8_t buf[FAILCOUNT_PAGE];
        memset(buf, 0xff, sizeof(buf));
        unsigned page_end_bit = (unsigned)(((page + 1) * FAILCOUNT_PAGE - offset) * 8);
        unsigned stop = to < page_end_bit ? to : page_end_bit;
        for (unsigned bit = from; bit < stop; bit++)
            buf[offset + bit / 8 - page * FAILCOUNT_PAGE] &= (uint8_t)~(1u << (bit % 8));
        if (!st->program(st->ctx, (unsigned)page, buf))
            return false;
        // The flash call reports nothing, so a write that didn't take would go unnoticed:
        // read the bits back. Every bit that was to be cleared must now read 0.
        const uint8_t *now = st->read(st->ctx);
        if (!now)
            return false;
        now += page * FAILCOUNT_PAGE;
        for (unsigned i = 0; i < FAILCOUNT_PAGE; i++)
            if (now[i] & (uint8_t)~buf[i])
                return false;
        from = stop;
    }
    return true;
}

// Erase and start the sector again holding carry[] outstanding attempts of each count. If power
// is lost between the erase and the writes the counts are lost with it; that window opens once in
// a track's capacity of checks, or when the sector held something else.
static bool restart(const unsigned carry[COUNTS]) {
    uint8_t buf[FAILCOUNT_PAGE];
    if (!st->erase(st->ctx))
        return false;
    have_marker = false;
    for (count_t *c = counts; c < counts + COUNTS; c++)
        c->attempts = c->cleared = 0;
    const uint8_t *s = st->read(st->ctx);
    if (!s)
        return false;
    for (size_t i = 0; i < FAILCOUNT_SECTOR; i++)
        if (s[i] != 0xff)               // an erase that didn't take: the tracks can't be trusted
            return false;
    memset(buf, 0xff, sizeof(buf));
    memcpy(buf, marker, sizeof(marker));
    if (!st->program(st->ctx, 0, buf) || !(s = st->read(st->ctx)) ||
        memcmp(s, marker, sizeof(marker)))
        return false;
    have_marker = true;
    for (unsigned i = 0; i < COUNTS; i++) {
        if (!clear_bits(counts[i].attempts_at, 0, carry[i]))
            return false;
        counts[i].attempts = carry[i];
    }
    return true;
}

void failcount_init(const failcount_store_t *store) {
    st = store;
    for (count_t *c = counts; c < counts + COUNTS; c++)
        c->extra = 0;
    load();
}

static unsigned outstanding(const count_t *c) {
    return c->attempts - c->cleared + c->extra;
}

static unsigned capped(unsigned n) {
    return n > FAILCOUNT_CARRY_MAX ? FAILCOUNT_CARRY_MAX : n;
}

// Clear the next n bits of a count's attempts track.
static bool add(count_t *c, unsigned n) {
    if (!clear_bits(c->attempts_at, c->attempts, c->attempts + n))
        return false;
    c->attempts += n;
    return true;
}

static bool attempt(count_t *c) {
    unsigned want[COUNTS], carry[COUNTS];
    for (unsigned i = 0; i < COUNTS; i++) {
        want[i] = outstanding(&counts[i]);
        carry[i] = capped(want[i]);     // if the sector starts over: what only RAM held too
    }
    const unsigned me = (unsigned)(c - counts);
    want[me]++;
    bool ok = true, restarted = false;
    if (!have_marker) {
        ok = restart(carry);
    } else if (c->attempts + c->extra >= c->bytes * 8u) {
        ok = restart(carry);
        restarted = true;
    } else {
        // What only RAM holds, as earlier writes failed, goes into flash with this one: a reboot
        // must not give it back. The other count's too, if it takes it.
        count_t *other = &counts[!me];
        if (other->extra && other->attempts + other->extra <= other->bytes * 8u &&
            !add(other, other->extra))
            load();
        ok = add(c, c->extra);
    }
    if (ok && add(c, 1)) {
        if (restarted)
            for (unsigned i = 0; i < COUNTS; i++)   // the cap applied: these are the counts now
                want[i] = counts[i].attempts - counts[i].cleared;
    } else {
        ok = false;
        load();                         // whatever flash holds now is what a reboot will see
    }
    // Whatever flash did, neither count in RAM goes down here: what flash holds short of `want`
    // (a restart that failed after its erase lost the carry) is made up in RAM.
    for (unsigned i = 0; i < COUNTS; i++) {
        unsigned flash_count = counts[i].attempts - counts[i].cleared;
        counts[i].extra = want[i] > flash_count ? want[i] - flash_count : 0;
    }
    return ok;
}

static bool clear(count_t *c) {
    c->extra = 0;
    if (!have_marker || c->cleared == c->attempts)
        return true;
    if (!clear_bits(c->cleared_at, c->cleared, c->attempts)) {
        load();                         // whatever did get written is what a reboot will see
        return false;
    }
    c->cleared = c->attempts;
    return true;
}

unsigned failcount_get(void) { return outstanding(&counts[CONSOLE]); }
bool failcount_attempt(void) { return attempt(&counts[CONSOLE]); }
bool failcount_clear(void) { return clear(&counts[CONSOLE]); }

unsigned failcount_sudo_get(void) { return outstanding(&counts[SUDO]); }
bool failcount_sudo_attempt(void) { return attempt(&counts[SUDO]); }
bool failcount_sudo_clear(void) { return clear(&counts[SUDO]); }

// Does a track have cleared bits past its count? Bits are cleared lowest first, so after the
// count every bit must still be set.
static bool track_stray(const uint8_t *track, size_t bytes, unsigned count) {
    for (unsigned bit = count; bit < bytes * 8u; bit++)
        if (!(track[bit / 8] & (1u << (bit % 8))))
            return true;
    return false;
}

void failcount_inspect(const uint8_t *sector, failcount_info_t *out) {
    memset(out, 0, sizeof(*out));
    if (!sector) {
        out->state = FAILCOUNT_SECTOR_NONE;
        return;
    }
    if (memcmp(sector, marker, sizeof(marker)) != 0) {
        out->state = FAILCOUNT_SECTOR_ERASED;
        for (size_t i = 0; i < FAILCOUNT_SECTOR; i++)
            if (sector[i] != 0xff) {
                out->state = FAILCOUNT_SECTOR_OTHER;
                break;
            }
        return;
    }
    out->state = FAILCOUNT_SECTOR_MARKED;
    for (unsigned i = 0; i < COUNTS; i++) {
        const uint8_t *at = sector + counts[i].attempts_at, *cl = sector + counts[i].cleared_at;
        size_t bytes = counts[i].bytes;
        unsigned attempts = track_count(at, bytes), cleared = track_count(cl, bytes);
        *(i == SUDO ? &out->sudo_attempts : &out->attempts) = attempts;
        *(i == SUDO ? &out->sudo_cleared : &out->cleared) = cleared;
        *(i == SUDO ? &out->sudo_bad : &out->stray) = track_stray(at, bytes, attempts) ||
                                                      track_stray(cl, bytes, cleared);
        if (i == SUDO)
            out->sudo_bad |= cleared > attempts;
        else
            out->cleared_over = cleared > attempts;
    }
}
