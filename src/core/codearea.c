// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/codearea.h"

#include <string.h>

#include "core/config.h"
#include "core/utf8cut.h"

#define MARK        0x63534f53u             // "SOSc"
#define FORMAT      1u
#define SERIALS     0x80000000u             // no board writes so many: a number from here on is made up
#define ERASE_COST  (CODEAREA_DAY_MS / CODEAREA_SECTORS)
#define FULL        ((uint64_t)ERASE_COST * CODEAREA_SECTORS)
#define LOOKS       16u                     // sectors looked at in one step while the area is emptied

// A copy's first page. It is written last.
typedef struct {
    uint32_t mark, format, serial, code, at, zero;
    uint64_t file_len;
    uint8_t hash[CODEAREA_HASH];
    char name[CODEAREA_NAME + 1];
    uint32_t sum;                           // of all before it
} header_t;
_Static_assert(sizeof(header_t) == CODEAREA_PAGE, "a page");
_Static_assert(CODEAREA_COPIES < 255, "owner[] has a byte for each");
_Static_assert(CODEAREA_BYTES % CODEAREA_UNIT == 0 && CODEAREA_UNIT % CODEAREA_SECTOR == 0, "whole ones");

// --- the flash -------------------------------------------------------------------------------------

static void spend(codearea_t *a) {
    a->credit -= a->credit < ERASE_COST ? a->credit : ERASE_COST;
    a->erased = a->now;
    a->erases++;
}

// Where a header may be, its mark is overwritten with zeros first, which takes no erase: so an erase that is
// cut in the middle can't leave a header that looks right beside code that isn't.
static bool erase(codearea_t *a, uint32_t at) {
    if (at % CODEAREA_SECTOR || at >= CODEAREA_BYTES)
        return false;
    uint32_t mark;
    a->flash->read(a->flash->ctx, at, (uint8_t *)&mark, sizeof(mark));
    if (at % CODEAREA_UNIT == 0 && mark == MARK) {
        memset(a->buf, 0xff, CODEAREA_PAGE);
        memset(a->buf, 0, sizeof(mark));
        a->flash->program(a->flash->ctx, at, a->buf, CODEAREA_PAGE);
    }
    spend(a);
    uint32_t unit = at / CODEAREA_UNIT;
    a->behind = (unit + 1) % CODEAREA_UNITS;
    if (a->worn[unit] < UINT16_MAX)
        a->worn[unit]++;
    return a->flash->erase(a->flash->ctx, at);
}

static void get(const codearea_t *a, uint32_t at, void *to, uint32_t n) {
    a->flash->read(a->flash->ctx, at, to, n);
}

// And read it back.
static bool program(codearea_t *a, uint32_t at, const uint8_t *from, uint32_t n) {
    if (at % CODEAREA_PAGE || n % CODEAREA_PAGE || at > CODEAREA_BYTES || n > CODEAREA_BYTES - at ||
        !a->flash->program(a->flash->ctx, at, from, n))
        return false;
    for (uint32_t i = 0; i < n; i += 64) {
        uint8_t is[64];
        get(a, at + i, is, sizeof(is));
        if (memcmp(is, from + i, sizeof(is)))
            return false;
    }
    return true;
}

static bool blank(const codearea_t *a, uint32_t at) {
    for (uint32_t i = 0; i < CODEAREA_SECTOR; i += 64) {
        uint32_t is[16];
        get(a, at + i, is, sizeof(is));
        for (unsigned w = 0; w < 16; w++)
            if (is[w] != UINT32_MAX)
                return false;
    }
    return true;
}

// --- headers --------------------------------------------------------------------------------------

static uint32_t units_of(uint32_t at, uint32_t code) {
    return (at + code + CODEAREA_UNIT - 1) / CODEAREA_UNIT;
}

// Can a copy be like this? Then it has units_of() from 1 to CODEAREA_UNITS, and no sum here overflows.
static bool possible(uint64_t file_len, uint32_t at, uint32_t code) {
    return at >= CODEAREA_PAGE && at < CODEAREA_UNIT + CODEAREA_PAGE && at % CODEAREA_BORDER == 0 &&
           code && code <= CODEAREA_BYTES && code <= file_len && units_of(at, code) <= CODEAREA_UNITS;
}

static uint32_t sum(const header_t *h) {
    return config_crc32(h, offsetof(header_t, sum));
}

// Is there a header at the start of this unit that can be one?
static bool header(const codearea_t *a, uint32_t unit, header_t *h) {
    get(a, unit * CODEAREA_UNIT, h, sizeof(*h));
    return h->mark == MARK && h->format == FORMAT && h->sum == sum(h) && h->serial < SERIALS &&
           possible(h->file_len, h->at, h->code) && units_of(h->at, h->code) <= CODEAREA_UNITS - unit &&
           h->name[0] && !h->name[CODEAREA_NAME];
}

// --- the list -------------------------------------------------------------------------------------

static codearea_copy_t *add(codearea_t *a, uint32_t unit, const header_t *h) {
    for (unsigned i = 0; i < CODEAREA_COPIES; i++) {
        codearea_copy_t *c = &a->copy[i];
        if (c->state != CODEAREA_FREE)
            continue;
        *c = (codearea_copy_t){.state = CODEAREA_GOOD, .unit = (uint16_t)unit,
                               .units = (uint16_t)units_of(h->at, h->code), .at = h->at, .code = h->code,
                               .serial = h->serial, .file_len = h->file_len};
        memcpy(c->hash, h->hash, sizeof(c->hash));
        memset(a->owner + unit, (int)i + 1, c->units);
        return c;
    }
    return NULL;
}

static void drop(codearea_t *a, codearea_copy_t *c) {
    memset(a->owner + c->unit, 0, c->units);
    *c = (codearea_copy_t){0};
}

void codearea_scan(codearea_t *a, const codearea_flash_t *flash, uint64_t now_ms) {
    *a = (codearea_t){.flash = flash, .now = now_ms, .credit = FULL, .serial = 1, .known = CODEAREA_UNITS};
    a->erased = now_ms >= CODEAREA_PACE_MS ? now_ms - CODEAREA_PACE_MS : 0;
    uint32_t newest = 0;
    for (uint32_t u = 0; u < CODEAREA_UNITS;) {
        header_t h;
        if (!header(a, u, &h)) {
            u++;
            continue;
        }
        const codearea_copy_t *c = add(a, u, &h);
        if (!c) {
            a->known = u;
            break;
        }
        u += c->units;
        if (h.serial >= newest) {
            newest = h.serial;
            a->behind = u % CODEAREA_UNITS;
        }
    }
    a->serial = newest + 1 < SERIALS ? newest + 1 : SERIALS - 1;
}

static bool in_job(const codearea_t *a, const codearea_copy_t *c) {
    return (a->job == CODEAREA_HEADERS || a->job == CODEAREA_ERASE || a->job == CODEAREA_PROGRAM ||
            a->job == CODEAREA_HEADER) && c->unit < a->start + a->units && a->start < (uint32_t)c->unit + c->units;
}

codearea_copy_t *codearea_find(codearea_t *a, uint64_t file_len, uint32_t at, uint32_t code, const uint8_t *hash) {
    codearea_copy_t *best = NULL;
    for (unsigned i = 0; i < CODEAREA_COPIES; i++) {
        codearea_copy_t *c = &a->copy[i];
        if (c->state == CODEAREA_GOOD && c->file_len == file_len && c->at == at && c->code == code &&
            (!hash || !memcmp(c->hash, hash, sizeof(c->hash))) && (!best || c->serial > best->serial) && !in_job(a, c))
            best = c;
    }
    return best;
}

void codearea_use(codearea_t *a, codearea_copy_t *c) {
    c->users++;
    c->last = ++a->uses;
}

void codearea_unuse(codearea_t *a, codearea_copy_t *c) {
    if (c->users)
        c->users--;
    c->last = ++a->uses;
}

void codearea_damaged(codearea_t *a, codearea_copy_t *c) {
    (void)a;
    if (c->state == CODEAREA_GOOD)
        c->state = CODEAREA_DAMAGED;
}

const codearea_copy_t *codearea_list(const codearea_t *a, unsigned i) {
    for (unsigned k = 0; k < CODEAREA_COPIES; k++)
        if (a->copy[k].state != CODEAREA_FREE && !i--)
            return &a->copy[k];
    return NULL;
}

void codearea_name(const codearea_t *a, const codearea_copy_t *c, char name[CODEAREA_NAME + 1]) {
    header_t h;
    bool is = header(a, c->unit, &h);
    memcpy(name, h.name, sizeof(h.name));
    name[is ? CODEAREA_NAME : 0] = '\0';
}

// --- places ---------------------------------------------------------------------------------------

static bool may_go(const codearea_copy_t *c) {
    return !c->users && (c->state == CODEAREA_GOOD || c->state == CODEAREA_DAMAGED);
}

// The higher, the more it is worth: used since the boot, by when; else by when it was written.
static uint64_t worth(const codearea_copy_t *c) {
    return c->state == CODEAREA_DAMAGED ? 0 : (uint64_t)c->last << 32 | c->serial;
}

unsigned codearea_goes(const codearea_t *a, const codearea_copy_t *c) {
    unsigned n = 1;
    if (!may_go(c))
        return 0;
    for (const codearea_copy_t *o = a->copy; o < a->copy + CODEAREA_COPIES; o++)
        n += may_go(o) && (worth(o) < worth(c) || (worth(o) == worth(c) && o < c));
    return n;
}

// A place for the job: one that hasn't had more than its turns of erases; of these a free one, the next behind
// the last erase; else where the copy worth most of those that have to go is worth least. In the part that wasn't looked at only its very start will do, as a copy that
// begins before the place and that nobody knows of would hide the new one.
static bool place(codearea_t *a) {
    uint32_t n = a->units, best = CODEAREA_UNITS;
    uint64_t least = UINT64_MAX;
    uint32_t turns = UINT32_MAX;
    for (uint32_t k = 0; k < CODEAREA_UNITS; k++) {
        uint32_t s = (a->behind + k) % CODEAREA_UNITS;
        if (s > a->known || s + n > CODEAREA_UNITS || (k && s && a->owner[s] && a->owner[s] == a->owner[s - 1]))
            continue;
        uint64_t most = 0;
        uint32_t worn = 0;
        bool can = true;
        for (uint32_t u = s; u < s + n; u++)
            worn = a->worn[u] / CODEAREA_TURN > worn ? a->worn[u] / CODEAREA_TURN : worn;
        if (worn > turns)
            continue;
        for (uint32_t u = s; can && u < s + n; u++) {
            if (!a->owner[u])
                continue;
            const codearea_copy_t *c = &a->copy[a->owner[u] - 1];
            uint64_t w = worth(c) + 1;      // above nothing at all
            can = may_go(c);
            most = w > most ? w : most;
            u = (uint32_t)c->unit + c->units - 1;
        }
        if (can && (worn < turns || most < least)) {
            turns = worn;
            least = most;
            best = s;
            if (!most && !worn)
                break;
        }
    }
    a->start = best;
    return best < CODEAREA_UNITS;
}

// Its header goes, and with it the copy. False: it is there still.
static bool erase_header(codearea_t *a, uint32_t unit) {
    header_t h;
    erase(a, unit * CODEAREA_UNIT);
    return !header(a, unit, &h);
}

static void evict(codearea_t *a, codearea_copy_t *c) {
    if (erase_header(a, c->unit))
        drop(a, c);
    else
        c->state = CODEAREA_STUCK;
}

// --- writing --------------------------------------------------------------------------------------

static void tick(codearea_t *a, uint64_t now_ms) {
    if (now_ms > a->now) {
        a->credit = now_ms - a->now < FULL - a->credit ? a->credit + (now_ms - a->now) : FULL;
        a->now = now_ms;
    }
}

uint32_t codearea_budget(const codearea_t *a, uint64_t now_ms) {
    uint64_t more = now_ms > a->now ? now_ms - a->now : 0;
    return (uint32_t)((more < FULL - a->credit ? a->credit + more : FULL) / ERASE_COST);
}

uint64_t codearea_wait(codearea_t *a, uint64_t now_ms, const codearea_new_t *what) {
    tick(a, now_ms);
    // Its own sectors, and a header for each unit, as if the smallest copies lay there, and for one that begins before it.
    uint64_t units = units_of(what->at, what->code), need = (units * (CODEAREA_UNIT / CODEAREA_SECTOR + 1) + 1) * ERASE_COST;
    need = need < FULL ? need : FULL;
    return need > a->credit ? need - a->credit : 0;
}

bool codearea_write(codearea_t *a, const codearea_new_t *what) {
    if (a->job != CODEAREA_NO_JOB || a->emptying || codearea_off(a) ||
        !what->name[0] || !possible(what->file_len, what->at, what->code) ||
        codearea_find(a, what->file_len, what->at, what->code, what->hash))
        return false;
    a->what = *what;
    a->units = units_of(what->at, what->code);
    a->job = CODEAREA_PLACE;
    return true;
}

void codearea_give_up(codearea_t *a) {
    a->job = CODEAREA_NO_JOB;
}

// A sector didn't take what was written: again from the start, behind it.
static void failed(codearea_t *a) {
    a->failures++;
    a->job = codearea_off(a) ? CODEAREA_NO_JOB : CODEAREA_PLACE;
}

// One header that the new copy's place touches, or that is one too many for the list. False: there is none left.
// All of them go before the first byte is written: an old one that outlived a power cut would hide the new copy.
static bool clear_header(codearea_t *a) {
    unsigned used = 0;
    codearea_copy_t *last = NULL;
    for (unsigned i = 0; i < CODEAREA_COPIES; i++) {
        codearea_copy_t *c = &a->copy[i];
        if (c->state == CODEAREA_FREE)
            continue;
        used++;
        if (in_job(a, c)) {
            evict(a, c);
            if (c->state == CODEAREA_STUCK)
                failed(a);
            else
                a->went++;
            return true;
        }
        if (may_go(c) && (!last || worth(c) < worth(last)))
            last = c;
    }
    for (uint32_t u = a->start; u < a->start + a->units; u++) {
        header_t h;
        if (header(a, u, &h)) {             // not in the list
            if (!erase_header(a, u))
                failed(a);
            return true;
        }
    }
    if (used < CODEAREA_COPIES)
        return false;
    if (last) {
        evict(a, last);
        a->went += last->state != CODEAREA_STUCK;
    } else {
        a->job = CODEAREA_NO_JOB;           // all of them are in use
    }
    return true;
}

static uint32_t filled(const codearea_new_t *w) {
    return (w->code + CODEAREA_BORDER - 1) & ~(CODEAREA_BORDER - 1);
}

static uint32_t sectors(const codearea_new_t *w) {
    return (w->at + filled(w) + CODEAREA_SECTOR - 1) / CODEAREA_SECTOR;
}

// What is in sector `s` of the new copy: 0xff where there is no code.
static void fill(const codearea_new_t *w, uint32_t s, uint8_t *buf) {
    uint32_t lo = s * CODEAREA_SECTOR, hi = lo + CODEAREA_SECTOR, end = w->at + w->code, zeros = w->at + filled(w);
    memset(buf, 0xff, CODEAREA_SECTOR);
    uint32_t from = lo > w->at ? lo : w->at, to = hi < end ? hi : end;
    if (from < to)
        w->source(w->ctx, from - w->at, buf + (from - lo), to - from);
    from = lo > end ? lo : end;
    to = hi < zeros ? hi : zeros;
    if (from < to)
        memset(buf + (from - lo), 0, to - from);
}

static void finish(codearea_t *a, uint8_t *buf) {
    const codearea_new_t *w = &a->what;
    header_t h = {.mark = MARK, .format = FORMAT, .serial = a->serial, .code = w->code, .at = w->at,
                  .file_len = w->file_len};
    memcpy(h.hash, w->hash, sizeof(h.hash));
    utf8_copy(h.name, sizeof(h.name), w->name);
    h.sum = sum(&h);
    memcpy(buf, &h, sizeof(h));             // the source of a program has to be in SRAM
    if (!program(a, a->start * CODEAREA_UNIT, buf, sizeof(h))) {
        failed(a);
        return;
    }
    a->serial += a->serial + 1 < SERIALS;
    a->made++;
    codearea_copy_t *c = add(a, a->start, &h);
    if (c)
        c->last = ++a->uses;                // somebody has just launched it
    a->job = CODEAREA_NO_JOB;
}

static void job_step(codearea_t *a, uint8_t *buf) {
    uint32_t at = a->start * CODEAREA_UNIT + a->sector * CODEAREA_SECTOR;
    switch (a->job) {
    case CODEAREA_NO_JOB:
        break;
    case CODEAREA_PLACE:
        a->job = place(a) ? CODEAREA_HEADERS : CODEAREA_NO_JOB;
        a->sector = 0;
        break;
    case CODEAREA_HEADERS:
        if (!clear_header(a)) {
            a->job = CODEAREA_ERASE;
            if (a->known < a->start + a->units)
                a->known = a->start + a->units;
        }
        break;
    case CODEAREA_ERASE:
        if (erase(a, at))
            a->job = CODEAREA_PROGRAM;
        else
            failed(a);
        break;
    case CODEAREA_PROGRAM:
        fill(&a->what, a->sector, buf);
        if (!program(a, at, buf, CODEAREA_SECTOR))
            failed(a);
        else
            a->job = ++a->sector < sectors(&a->what) ? CODEAREA_ERASE : CODEAREA_HEADER;
        break;
    case CODEAREA_HEADER:
        finish(a, buf);
        break;
    }
}

// --- erasing --------------------------------------------------------------------------------------

void codearea_empty(codearea_t *a) {
    codearea_give_up(a);
    for (unsigned i = 0; i < CODEAREA_COPIES; i++)
        if (a->copy[i].state == CODEAREA_GOOD || a->copy[i].state == CODEAREA_DAMAGED)
            a->copy[i].state = CODEAREA_LEAVING;
    a->emptying = true;
    a->swept = 0;
    a->left = false;
}

// A sector of a copy that is leaving: its header first, so that no boot finds it any more.
static void wipe(codearea_t *a, codearea_copy_t *c) {
    if (!c->wiped) {
        if (!erase_header(a, c->unit)) {
            c->state = CODEAREA_STUCK;
            return;
        }
    } else {
        uint32_t at = c->unit * CODEAREA_UNIT + c->wiped * CODEAREA_SECTOR;
        erase(a, at);
        a->left |= !blank(a, at);
    }
    c->wiped++;
}

static codearea_copy_t *leaving(codearea_t *a, bool whole) {
    for (unsigned i = 0; i < CODEAREA_COPIES; i++) {
        codearea_copy_t *c = &a->copy[i];
        if (c->state == CODEAREA_LEAVING && !c->users && (!whole || !c->wiped))
            return c;
    }
    return NULL;
}

static void empty_step(codearea_t *a) {
    // The headers first, also of a copy whose last program has just ended.
    codearea_copy_t *c = leaving(a, true);
    if (c) {
        uint32_t from = c->unit * (CODEAREA_UNIT / CODEAREA_SECTOR);
        if (a->swept > from)
            a->swept = from;
        wipe(a, c);
        return;
    }
    // Then by what is in the flash and not by the list: also what never got its header. A copy in use stays whole.
    for (unsigned looks = 0; looks < LOOKS && a->swept < CODEAREA_SECTORS; looks++) {
        uint32_t s = a->swept++;
        uint8_t o = a->owner[s * CODEAREA_SECTOR / CODEAREA_UNIT];
        if ((o && a->copy[o - 1].state == CODEAREA_LEAVING && !a->copy[o - 1].wiped) || blank(a, s * CODEAREA_SECTOR))
            continue;
        erase(a, s * CODEAREA_SECTOR);
        a->left |= !blank(a, s * CODEAREA_SECTOR);
        return;
    }
    if (a->swept < CODEAREA_SECTORS)
        return;
    for (unsigned i = 0; i < CODEAREA_COPIES; i++) {
        header_t h;
        c = &a->copy[i];
        if ((c->state == CODEAREA_LEAVING && c->wiped) || (c->state == CODEAREA_STUCK && !header(a, c->unit, &h)))
            drop(a, c);
    }
    a->known = CODEAREA_UNITS;
    a->emptying = false;
}

// --- a step ---------------------------------------------------------------------------------------

static codearea_copy_t *damaged(codearea_t *a) {
    for (unsigned i = 0; i < CODEAREA_COPIES; i++)
        if (!a->copy[i].users && a->copy[i].state == CODEAREA_DAMAGED)
            return &a->copy[i];
    return NULL;
}

void codearea_rest(codearea_t *a, bool resting) {
    a->resting = resting;
}

bool codearea_step(codearea_t *a, uint64_t now_ms, uint8_t buf[CODEAREA_SECTOR], uint64_t *due_ms) {
    tick(a, now_ms);
    *due_ms = a->now;
    a->buf = buf;
    if (a->emptying) {
        empty_step(a);
        return true;
    }
    if (a->resting)
        return false;
    // What root wants gone, without waiting for the budget; then the job; what is damaged goes before its erases.
    codearea_copy_t *gone = leaving(a, false), *bad = damaged(a);
    bool erases = a->job == CODEAREA_HEADERS || a->job == CODEAREA_ERASE;
    if (!gone && !bad && a->job == CODEAREA_NO_JOB)
        return false;
    if (gone || erases || a->job == CODEAREA_NO_JOB) {
        uint64_t due = a->erased + CODEAREA_PACE_MS;
        if (!gone && a->credit < ERASE_COST && a->now + (ERASE_COST - a->credit) > due)
            due = a->now + (ERASE_COST - a->credit);
        if (a->now < due) {
            *due_ms = due;
            return true;
        }
        if (gone) {
            wipe(a, gone);
            if (gone->wiped >= gone->units * (CODEAREA_UNIT / CODEAREA_SECTOR))
                drop(a, gone);
            return true;
        }
        if (bad) {
            evict(a, bad);
            return true;
        }
    }
    job_step(a, buf);
    return true;
}
