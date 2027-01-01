// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/codearea.c: the copies of programs' code in flash. A flash of the test's own, which loses power at
// any step, has sectors that don't take, and holds headers somebody made by hand.

#include "core/codearea.h"

#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#include "test.h"

#include "core/config.h"

#define U CODEAREA_UNIT
#define S CODEAREA_SECTOR
#define AT 4032u

static uint8_t flash[CODEAREA_BYTES], saved[CODEAREA_BYTES];
static uint32_t wear[CODEAREA_SECTORS];
static jmp_buf power;
static long ops, cut = -1;
static int kind;                            // of cut, in the two tests that go through all of them
static long step;
static bool over;
static int torn;                            // 1: every third byte is erased, 2: all but the first page
static uint32_t bad = UINT32_MAX;           // this sector doesn't take what is programmed,
static uint32_t stuck = UINT32_MAX;         // this one isn't erased
static bool locked;                         // and isn't programmed either
static bool last_byte;
static codearea_t a;
static uint8_t buf[S];
static uint64_t now = 1000000;

static bool f_erase(void *c, uint32_t at) {
    (void)c;
    CHECK(at % S == 0 && at < CODEAREA_BYTES);
    if (cut >= 0 && ops == cut) {
        if (torn == 2)
            memset(flash + at + CODEAREA_PAGE, 0xff, S - CODEAREA_PAGE);
        else if (torn)
            for (uint32_t i = 0; i < S; i += 3)
                flash[at + i] = 0xff;
        longjmp(power, 1);
    }
    ops++;
    wear[at / S]++;
    if (at / S != stuck)
        memset(flash + at, 0xff, S);
    return true;
}

static bool f_program(void *c, uint32_t at, const uint8_t *from, uint32_t n) {
    (void)c;
    CHECK(at % CODEAREA_PAGE == 0 && n % CODEAREA_PAGE == 0 && at + n <= CODEAREA_BYTES);
    CHECK(from >= buf && from + n <= buf + S);      // in SRAM
    bool dies = cut >= 0 && ops == cut;
    for (uint32_t i = 0; i < n && (!dies || (torn && i < n / 2 + 40)) && !(locked && at / S == stuck); i++)
        flash[at + i] &= from[i];
    if (dies)
        longjmp(power, 1);
    ops++;
    if (last_byte)
        flash[at + n - 1] ^= 1;
    if (at / S == bad)
        flash[at + n / 2] ^= 1;
    return true;
}

static void f_read(void *c, uint32_t at, uint8_t *to, uint32_t n) {
    (void)c;
    CHECK(at + n <= CODEAREA_BYTES);
    memcpy(to, flash + at, n);
}

static const codearea_flash_t chip = {f_erase, f_program, f_read, NULL};

// A program `id`: its code is a piece of this, which begins elsewhere for each.
static uint32_t ids[4096];
static uint8_t noise[CODEAREA_BYTES + sizeof(ids) / sizeof(ids[0]) * 64];
static const uint8_t *code_of(uint32_t id) { return noise + id * 61; }
static void source(void *ctx, uint32_t from, uint8_t *to, uint32_t n) {
    memcpy(to, code_of(*(const uint32_t *)ctx) + from, n);
}

static codearea_new_t prog(uint32_t id, uint32_t code) {
    if (!noise[1])
        for (uint32_t i = 0, x = 1; i < sizeof(noise); i++) {
            x = x * 1664525u + 1013904223u;
            noise[i] = (uint8_t)(x >> 24 | 1);      // never 0: that is what fills up the code's end
        }
    ids[id] = id;
    codearea_new_t w = {.file_len = code + 1000, .at = AT, .code = code, .name = "prog", .source = source,
                        .ctx = &ids[id]};
    memset(w.hash, 0x5a, sizeof(w.hash));
    memcpy(w.hash, &id, sizeof(id));
    return w;
}
static uint32_t in_units(uint32_t units) { return units * U - AT; }

static void boot(void) {
    codearea_scan(&a, &chip, now);
}
static void fresh(void) {
    memset(flash, 0xff, sizeof(flash));
    memset(wear, 0, sizeof(wear));
    bad = stuck = UINT32_MAX;
    locked = false;
    cut = -1;
    boot();
}

// Until there is nothing more to do; `most` erases at most.
static void run(long most) {
    uint64_t due;
    uint32_t from = a.erases;
    while (a.erases - from < (uint32_t)most && codearea_step(&a, now, buf, &due))
        if (due > now)
            now = due;
}
static codearea_copy_t *found(const codearea_new_t *w) {
    return codearea_find(&a, w->file_len, w->at, w->code, w->hash);
}
static codearea_copy_t *put(uint32_t id, uint32_t code) {
    codearea_new_t w = prog(id, code);
    if (!codearea_write(&a, &w))
        return NULL;
    run(1000000);
    return found(&w);
}

static bool whole(const codearea_copy_t *c) {
    uint32_t id, at = codearea_code(c), end = (c->code + 31) & ~31u;
    memcpy(&id, c->hash, sizeof(id));
    for (uint32_t i = c->code; i < end; i++)
        if (flash[at + i])
            return false;
    return !memcmp(flash + at, code_of(id), c->code);
}

static bool is_blank(uint32_t from, uint32_t to) {
    return flash[from] == 0xff && !memcmp(flash + from, flash + from + 1, to - from - 1);
}
static unsigned listed(void) {
    unsigned n = 0;
    while (codearea_list(&a, n))
        n++;
    return n;
}

// The list is right in itself, and everything in it is whole.
static unsigned sound(void) {
    static uint8_t is[CODEAREA_UNITS];
    memset(is, 0, sizeof(is));
    unsigned n = 0;
    const codearea_copy_t *c;
    for (; (c = codearea_list(&a, n)); n++) {
        CHECK(c->units && c->unit + c->units <= CODEAREA_UNITS);
        for (unsigned u = c->unit; u < (unsigned)c->unit + c->units; u++) {
            CHECK(!is[u]);
            is[u] = (uint8_t)(c - a.copy + 1);
        }
        CHECK(c->state != CODEAREA_GOOD || whole(c));
    }
    CHECK(!memcmp(is, a.owner, sizeof(is)));
    return n;
}

TEST(one_copy) {
    fresh();
    CHECK_EQ(sound(), 0);
    codearea_new_t w = prog(1, 289 * 1024 + 5);
    w.name = "mail";
    CHECK(!found(&w) && codearea_write(&a, &w) && codearea_writing(&a) && !codearea_write(&a, &w));
    uint64_t from = now;
    run(1000000);
    CHECK(!codearea_writing(&a) && !codearea_write(&a, &w));        // there is one
    CHECK_EQ((now - from) / 1000, 73);                      // a second a sector, and the first at once
    codearea_copy_t *c = found(&w);
    CHECK(c && whole(c) && codearea_code(c) % 8192 == AT && c->users == 0);
    CHECK(codearea_find(&a, w.file_len, w.at, w.code, NULL) == c);
    CHECK(!codearea_find(&a, w.file_len + 1, w.at, w.code, NULL) && !codearea_find(&a, w.file_len, w.at, w.code + 1, NULL) &&
          !codearea_find(&a, w.file_len, w.at + 32, w.code, NULL));
    char name[CODEAREA_NAME + 1];
    codearea_name(&a, c, name);
    CHECK(!strcmp(name, "mail"));
    boot();
    CHECK(sound() == 1 && found(&w));
    w.hash[31] ^= 1;
    CHECK(!found(&w));
}

TEST(sizes_and_places) {
    static const uint32_t code[] = {1, 31, 32, 33, 64, 65, 4160, 4161, 8192 - AT, 8193 - AT, 16384 - AT, 100001};
    static const uint32_t at[] = {256, 4032, 4096, 8160, 8192, 8192 + 224};
    fresh();
    uint32_t id = 10;
    for (unsigned i = 0; i < sizeof(code) / sizeof(code[0]); i++)
        for (unsigned k = 0; k < sizeof(at) / sizeof(at[0]); k++, id++) {
            codearea_new_t w = prog(id, code[i]);
            w.at = at[k];
            CHECK(codearea_write(&a, &w));
            run(1000000);
            CHECK(found(&w) && whole(found(&w)) && codearea_code(found(&w)) % U == at[k] % U);
        }
    CHECK_EQ(sound(), id - 10);
    boot();
    CHECK_EQ(sound(), id - 10);
    codearea_new_t w = prog(5, 100);
    static const uint32_t no[] = {0, 32, 224, 4033, 8192 + 256, UINT32_MAX - 31};
    for (unsigned i = 0; i < sizeof(no) / sizeof(no[0]); i++) {
        w.at = no[i];
        CHECK(!codearea_write(&a, &w));
    }
    w = prog(5, 0);
    CHECK(!codearea_write(&a, &w));
    w = prog(5, CODEAREA_BYTES - AT + 1);
    CHECK(!codearea_write(&a, &w));
    w = prog(5, UINT32_MAX - 100);
    CHECK(!codearea_write(&a, &w));
    w = prog(5, 100);
    w.file_len = 99;
    CHECK(!codearea_write(&a, &w));
    w = prog(5, 100);
    w.name = "";
    CHECK(!codearea_write(&a, &w));
    fresh();
    CHECK(put(5, CODEAREA_BYTES - AT) && sound() == 1);             // all of it
}

TEST(names) {
    fresh();
    char longest[300], name[CODEAREA_NAME + 1];
    memset(longest, 'x', sizeof(longest));
    memcpy(longest + CODEAREA_NAME - 1, "\xc3\xa9", 2);             // the cut is inside this one
    longest[299] = '\0';
    codearea_new_t w = prog(1, 100);
    w.name = longest;
    CHECK(codearea_write(&a, &w));
    run(1000);
    codearea_name(&a, found(&w), name);
    CHECK_EQ(strlen(name), CODEAREA_NAME - 1);
    boot();
    CHECK(found(&w));
}

// Full of copies of 3, 5, 7 ... units, the oldest first, none used.
static uint32_t fill_up(void) {
    fresh();
    uint32_t id = 100, left = CODEAREA_UNITS;
    while (left) {
        uint32_t n = 3 + id % 5 * 2;
        n = n < left ? n : left;
        CHECK(put(id++, in_units(n)));
        left -= n;
    }
    CHECK_EQ(sound(), id - 100);
    return id;
}

// The power goes at every step of writing a copy over old ones, which it touches in part.
TEST(power_cut_while_writing) {
    uint32_t old = fill_up();
    memcpy(saved, flash, sizeof(flash));
    for (uint32_t units = 1; units <= 12; units += units < 4 ? 1 : 4) {
        codearea_new_t w = prog(50, in_units(units));
        for (kind = 0; kind < 3; kind++) {
            over = false;
            for (step = 0; !over; step++) {
                memcpy(flash, saved, sizeof(flash));
                cut = -1;
                boot();
                // The place begins in the middle of a copy too.
                a.behind = units % 3 * 2;
                CHECK(codearea_write(&a, &w));
                ops = 0;
                cut = step;
                torn = kind;
                if (!setjmp(power)) {
                    run(1000000);
                    over = true;
                }
                cut = -1;
                boot();
                unsigned n = sound();
                CHECK(n >= old - 100 - units - 1);
                CHECK(!over || found(&w));
                // And what is written after that is found at the boot after.
                CHECK((found(&w) || codearea_write(&a, &w)));
                run(1000000);
                boot();
                sound();
                CHECK(found(&w));
            }
        }
    }
}

TEST(power_cut_while_emptying) {
    fresh();
    for (uint32_t id = 1; id < 6; id++)
        put(id, in_units(id));
    codearea_new_t w = prog(9, in_units(3));
    codearea_write(&a, &w);
    run(4);                                                         // one without a header as well
    memcpy(saved, flash, sizeof(flash));
    for (kind = 0; kind < 3; kind++) {
        over = false;
        for (step = 0; !over; step++) {
            memcpy(flash, saved, sizeof(flash));
            boot();
            codearea_empty(&a);
            ops = 0;
            cut = step;
            torn = kind;
            if (!setjmp(power)) {
                run(1000000);
                over = true;
            }
            cut = -1;
            boot();
            unsigned n = sound();
            CHECK(n <= 5 && (step < 10 || !n));                        // the headers first
            codearea_empty(&a);
            run(1000000);
            CHECK(is_blank(0, CODEAREA_BYTES));
        }
    }
}

TEST(the_least_used_goes) {
    uint32_t end = fill_up();
    codearea_new_t w = prog(100, in_units(3)), v = prog(101, in_units(5)), x = prog(102, in_units(7));
    codearea_copy_t *first = found(&w);
    CHECK(first && first->units == 3 && found(&v) && found(&x));
    boot();                                                         // none used since
    a.behind = 400;
    codearea_use(&a, found(&w));
    codearea_unuse(&a, found(&w));
    CHECK(put(1, in_units(5)));                                     // the oldest that wasn't used: 101
    CHECK(found(&w) && !found(&v) && found(&x));
    CHECK_EQ(sound(), end - 100);
    // One in use is never touched, whatever it takes.
    codearea_copy_t *keep = found(&x);
    codearea_use(&a, keep);
    uint32_t lo = keep->unit * U, n = keep->units * U;
    static uint8_t was[32 * U];
    memcpy(was, flash + lo, n);
    for (uint32_t id = 1000; id < 1200; id++)
        CHECK(put(id, in_units(1 + id % 9)));
    CHECK(!memcmp(was, flash + lo, n) && found(&x) == keep);
    sound();
    CHECK(!put(2, CODEAREA_BYTES - AT) && !codearea_writing(&a));   // no room beside it: given up
    codearea_unuse(&a, keep);
    CHECK(put(2, CODEAREA_BYTES - AT) && sound() == 1);
}

// Who goes first is who was said to, where nothing else counts: copies of one size, and no sector at the end of its turns. What is in use
// or can't go has no number; a damaged one is the first. And what was made and went is counted, and the budget told.
TEST(the_order_they_go_in) {
    fresh();
    const uint32_t units = 48, n = CODEAREA_UNITS / units;
    CHECK(!a.made && !a.went && codearea_budget(&a, now) == CODEAREA_SECTORS);
    for (uint32_t id = 1; id <= n; id++)
        CHECK(put(id, in_units(units)));
    CHECK(a.made == n && !a.went);
    codearea_copy_t *c[32];
    for (uint32_t id = 1; id <= n; id++) {
        codearea_new_t w = prog(id, in_units(units));
        c[id] = found(&w);
        CHECK(c[id] && codearea_goes(&a, c[id]) == id);
    }
    codearea_use(&a, c[1]);
    CHECK(!codearea_goes(&a, c[1]) && codearea_goes(&a, c[2]) == 1);
    codearea_unuse(&a, c[1]);
    CHECK(codearea_goes(&a, c[1]) == n && codearea_goes(&a, c[2]) == 1);
    codearea_use(&a, c[5]);
    codearea_damaged(&a, c[5]);
    codearea_unuse(&a, c[5]);
    CHECK(codearea_goes(&a, c[5]) == 1 && codearea_goes(&a, c[2]) == 2);
    c[5]->state = CODEAREA_STUCK;
    CHECK(!codearea_goes(&a, c[5]) && codearea_goes(&a, c[2]) == 1);
    c[5]->state = CODEAREA_GOOD;
    for (uint32_t k = 0; k < 3; k++) {
        codearea_copy_t *first = NULL;
        for (uint32_t i = 1; i <= n; i++)
            first = codearea_goes(&a, c[i]) == 1 ? c[i] : first;
        CHECK(first != NULL);
        uint16_t unit = first ? first->unit : 0;
        CHECK(put(100 + k, in_units(units)) && a.went == k + 1 && a.made == n + k + 1);
        codearea_new_t w = prog(100 + k, in_units(units));
        CHECK(found(&w)->unit == unit);
    }
    a.credit = 0;
    a.now = now;
    CHECK(codearea_budget(&a, now) == 0 && codearea_budget(&a, now - 1) == 0);
    CHECK(codearea_budget(&a, now + CODEAREA_DAY_MS / CODEAREA_SECTORS * 7) == 7);
    CHECK_EQ(codearea_budget(&a, now + 3ull * CODEAREA_DAY_MS), CODEAREA_SECTORS);
    CHECK(a.credit == 0);
}

// Between choosing its place and writing it no launch takes a copy that is about to go.
TEST(none_is_taken_that_goes) {
    fill_up();
    codearea_new_t w = prog(1, in_units(20));
    CHECK(codearea_write(&a, &w));
    uint64_t due;
    codearea_step(&a, now, buf, &due);                              // the place
    CHECK_EQ(a.job, CODEAREA_HEADERS);
    unsigned gone = 0;
    for (uint32_t id = 100; id < 400; id++)
        for (uint32_t n = 3; n <= 11; n += 2) {
            codearea_new_t v = prog(id, in_units(n));
            codearea_copy_t *c = found(&v);
            if (c) {
                CHECK(c->unit >= a.start + 20 || c->unit + c->units <= a.start);
                gone++;
            }
        }
    unsigned all = 0;
    while (codearea_list(&a, all))
        all++;
    CHECK(gone < all && gone > all - 8);
    codearea_give_up(&a);                                           // before anything was erased: all are back
    for (unsigned i = 0; i < all; i++) {
        const codearea_copy_t *c = codearea_list(&a, i);
        CHECK(codearea_find(&a, c->file_len, c->at, c->code, c->hash) == c);
    }
}

// Memory gets short again and again while one small program is copied.
TEST(wear_is_even) {
    fresh();
    put(1, in_units(9));
    memset(wear, 0, sizeof(wear));
    codearea_new_t w = prog(2, in_units(2));
    uint32_t from = a.erases;
    while (a.erases - from < 3 * CODEAREA_SECTORS) {
        CHECK(codearea_write(&a, &w));
        run(1 + (long)(a.erases % 3));
        codearea_give_up(&a);
    }
    uint32_t most = 0;
    for (uint32_t s = 0; s < CODEAREA_SECTORS; s++)
        most = wear[s] > most ? wear[s] : most;
    CHECK(most <= CODEAREA_TURN);                                   // 3 if every sector had its turn
    CHECK(sound() <= 1);
    // And so with copies that are finished, one after the other.
    fresh();
    for (uint32_t id = 10; a.erases < 4 * CODEAREA_SECTORS; id++)
        CHECK(put(id, in_units(1 + id % 13)));
    most = 0;
    uint32_t least = UINT32_MAX;
    for (uint32_t s = 0; s < CODEAREA_SECTORS; s++) {
        most = wear[s] > most ? wear[s] : most;
        if (s < CODEAREA_SECTORS - 26 && wear[s] < least)           // the last few are left out at times: too short
            least = wear[s];
    }
    CHECK(most <= 8 && least >= 3);
}

// The same while the area is full: the hole that the first try leaves isn't taken for ever.
TEST(wear_is_even_when_full) {
    for (uint32_t units = 1; units <= 41; units += 20) {
        fresh();
        for (uint32_t id = 100, u = 0; u + 16 <= CODEAREA_UNITS; id++, u += 16)
            CHECK(put(id, in_units(16)));
        codearea_copy_t *keep = a.copy;
        codearea_use(&a, keep);
        memset(wear, 0, sizeof(wear));
        codearea_new_t w = prog(2, in_units(units));
        uint32_t from = a.erases;
        while (a.erases - from < 6 * CODEAREA_SECTORS) {
            CHECK(codearea_write(&a, &w));
            run(1);
            codearea_give_up(&a);
        }
        uint32_t most = 0;
        for (uint32_t s = 0; s < CODEAREA_SECTORS; s++)
            most = wear[s] > most ? wear[s] : most;
        CHECK(whole(keep) && found(&w) == NULL);
        // Only the first sector of each place is erased by this, so a fair share is 12 for those of small ones.
        CHECK(units > 1 || most <= 12 + CODEAREA_TURN);
        CHECK(most <= 6 * 2 * units + 2 * CODEAREA_TURN);
        boot();
        sound();
    }
}

// The place of a job for `units`, when the next one behind the last erase is `behind`.
static uint32_t place_of(uint32_t behind, uint32_t units) {
    codearea_new_t w = prog(9, in_units(units));
    uint64_t due;
    a.behind = behind;
    CHECK(codearea_write(&a, &w));
    codearea_step(&a, now, buf, &due);
    uint32_t at = a.start;
    codearea_give_up(&a);
    return at;
}

TEST(turns_come_first) {
    fresh();
    CHECK_EQ(place_of(3, 4), 3);
    a.worn[5] = CODEAREA_TURN - 1;
    CHECK_EQ(place_of(3, 4), 3);
    a.worn[5] = CODEAREA_TURN;                                      // any unit of the place counts
    CHECK_EQ(place_of(3, 4), 6);
    a.worn[6] = CODEAREA_TURN;
    CHECK_EQ(place_of(6, 1), 7);
    // A free place that has had its turn, or one where a copy has to go: that one, but never one in use.
    fresh();
    codearea_copy_t *c = put(1, in_units(300)), *d = put(2, in_units(300));
    for (uint32_t u = 600; u < CODEAREA_UNITS; u++)
        a.worn[u] = CODEAREA_TURN;
    codearea_use(&a, d);
    CHECK_EQ(place_of(600, 100), 0);
    codearea_use(&a, c);
    CHECK_EQ(place_of(600, 100), 600);
}

// Which place is next, and which number, goes on over a boot; and what is used counts.
TEST(goes_on_after_a_boot) {
    fresh();
    put(1, in_units(3));
    put(2, in_units(4));
    uint32_t serial = a.serial;
    boot();
    CHECK(a.behind == 7 && a.serial == serial && serial == 3);
    codearea_copy_t *c = put(3, in_units(2));
    CHECK(c && c->unit == 7 && c->last);                            // just launched
    uint32_t was = c->last;
    codearea_use(&a, c);
    CHECK(c->last > was);
    was = c->last;
    codearea_unuse(&a, c);
    CHECK(c->last > was && !c->users);
    // One that is damaged goes before all others.
    fill_up();
    c = &a.copy[40];
    a.behind = 0;
    codearea_use(&a, c);
    codearea_damaged(&a, c);
    codearea_unuse(&a, c);
    uint32_t unit = c->unit;
    codearea_new_t w = prog(1, c->code);
    CHECK(codearea_write(&a, &w));
    uint64_t due;
    codearea_step(&a, now, buf, &due);                              // the job's place, or the damaged one's erase
    run(1000000);
    CHECK(found(&w) && found(&w)->unit == unit);
}

TEST(the_budget) {
    fresh();
    uint64_t from = now, due;
    for (uint32_t id = 10; a.erases < CODEAREA_SECTORS; id++) {
        codearea_new_t w = prog(id, in_units(4));
        codearea_write(&a, &w);
        run(8);
    }
    // At a second each. What came in meanwhile is there too: 1,536 s are 27 more.
    CHECK((now - from) / 1000 >= CODEAREA_SECTORS - 1 && (now - from) / 1000 < CODEAREA_SECTORS + 10);
    from = now;
    uint32_t n = a.erases;
    while (now - from < CODEAREA_DAY_MS) {
        codearea_new_t w = prog(20 + a.erases % 4000, in_units(4));
        if (!codearea_writing(&a))
            codearea_write(&a, &w);
        codearea_step(&a, now, buf, &due);
        if (due > now)
            now = due;
    }
    CHECK(a.erases - n <= CODEAREA_SECTORS + 30 && a.erases - n >= CODEAREA_SECTORS - 1);
    // A copy found damaged waits for it too, and is taken by nobody until then.
    codearea_copy_t *c = a.copy;
    codearea_give_up(&a);
    CHECK(c->state == CODEAREA_GOOD);
    codearea_use(&a, c);
    codearea_damaged(&a, c);
    CHECK(!codearea_find(&a, c->file_len, c->at, c->code, c->hash));
    CHECK(!codearea_step(&a, now, buf, &due));                      // in use still
    a.credit = 0;
    codearea_unuse(&a, c);
    CHECK(codearea_step(&a, now, buf, &due) && due > now + 50000 && c->state == CODEAREA_DAMAGED);
    now = due;
    CHECK(codearea_step(&a, now, buf, &due) && c->state == CODEAREA_FREE);
    now += 30 * (uint64_t)CODEAREA_DAY_MS;                          // it doesn't add up
    codearea_step(&a, now, buf, &due);
    CHECK_EQ(a.credit / (CODEAREA_DAY_MS / CODEAREA_SECTORS), CODEAREA_SECTORS);
}

TEST(sectors_that_do_not_take) {
    fresh();
    bad = 5;                                                        // the third unit's second
    codearea_copy_t *c = put(1, in_units(4));
    CHECK(c && whole(c) && c->unit == 3 && a.failures == 1);        // behind it
    boot();
    CHECK_EQ(sound(), 1);
    fresh();
    bad = 0;                                                        // the code there or the header
    c = put(1, in_units(1));
    CHECK(c && whole(c) && c->unit == 1);
    fresh();                                                        // the last byte of a sector
    codearea_new_t z = prog(1, in_units(1));
    CHECK(codearea_write(&a, &z));
    uint64_t at;
    while (a.job != CODEAREA_HEADER && codearea_step(&a, now, buf, &at)) {
        now = at;
        last_byte = a.sector == 1;
    }
    last_byte = false;
    CHECK(a.failures == 3 && codearea_off(&a) && !found(&z));
    // Everywhere: three times, and no more until the boot.
    fresh();
    codearea_new_t w = prog(1, in_units(2));
    CHECK(codearea_write(&a, &w));
    uint64_t due;
    for (int i = 0; i < 100 && codearea_step(&a, now, buf, &due); i++) {
        bad = a.start * 2 + a.sector;
        now = due;
    }
    CHECK(!codearea_writing(&a) && a.failures == 3 && a.erases == 3 && !codearea_write(&a, &w));
    bad = UINT32_MAX;
    boot();
    CHECK(codearea_write(&a, &w));
    // A sector that can't be erased: the zeros over its mark are enough, and the new copy goes elsewhere.
    fresh();
    c = put(1, in_units(300));
    CHECK(c && put(2, in_units(300)));
    w = prog(1, in_units(300));
    stuck = c->unit * 2;
    c = put(3, in_units(500));
    CHECK(c && whole(c) && c->unit > stuck / 2 && !found(&w) && a.failures);
    boot();
    CHECK(!found(&w));
    sound();
    // One that can't be programmed either: nobody takes that copy.
    fresh();
    locked = true;
    c = put(1, in_units(300));
    CHECK(c && put(2, in_units(300)));
    w = prog(1, in_units(300));
    stuck = c->unit * 2;
    CHECK(!put(3, in_units(500)) && !found(&w) && a.failures);      // there is no other place
    CHECK(put(4, in_units(168)));
    sound();
    char name[CODEAREA_NAME + 1];
    codearea_empty(&a);
    run(1000000);
    CHECK(listed() == 1 && codearea_list(&a, 0)->state == CODEAREA_STUCK);      // it is there still
    codearea_name(&a, codearea_list(&a, 0), name);
    CHECK(!strcmp(name, "prog"));
    stuck = UINT32_MAX;
    codearea_empty(&a);
    run(1000000);
    CHECK_EQ(listed(), 0);
}

static void by_hand(uint32_t unit, uint32_t serial, uint32_t code, uint32_t at, uint64_t file_len, uint8_t hash,
                    const char *name, bool right_sum) {
    uint8_t h[256] = {0};
    uint32_t v[6] = {0x63534f53u, 1, serial, code, at, 0};
    memcpy(h, v, 24);
    memcpy(h + 24, &file_len, 8);
    memset(h + 32, hash, 32);
    strncpy((char *)h + 64, name, 188);
    uint32_t sum = config_crc32(h, 252) ^ !right_sum;
    memcpy(h + 252, &sum, 4);
    memcpy(flash + unit * U, h, 256);
}

TEST(headers_made_by_hand) {
    static const struct { uint32_t unit, serial, code, at; uint64_t file_len; const char *name; bool sum, ok; } is[] = {
        {0, 1, 100, AT, 200, "x", true, true},
        {0, 1, 100, AT, 200, "x", false, false},
        {0, 1, 100, AT, 200, "", true, false},
        {0, 1, 0, AT, 200, "x", true, false},
        {0, 1, 201, AT, 200, "x", true, false},
        {0, 1, 100, 0, 200, "x", true, false},
        {0, 1, 100, AT + 1, 200, "x", true, false},
        {0, 1, 100, 0xffffffe0, 200, "x", true, false},
        {0, 1, 0xffffffff, AT, UINT64_MAX, "x", true, false},
        {0, 1, 0xfffff040, AT, UINT64_MAX, "x", true, false},       // the sum would begin again at 0
        {0, 1, CODEAREA_BYTES - AT, AT, UINT64_MAX, "x", true, true},
        {1, 1, CODEAREA_BYTES - AT, AT, UINT64_MAX, "x", true, false},
        {CODEAREA_UNITS - 1, 1, U - AT, AT, 20000, "x", true, true},
        {CODEAREA_UNITS - 1, 1, U - AT + 1, AT, 20000, "x", true, false},
        {0, 0x80000000, 100, AT, 200, "x", true, false},
        {0, 0x7fffffff, 100, AT, 200, "x", true, true},
    };
    for (unsigned i = 0; i < sizeof(is) / sizeof(is[0]); i++) {
        fresh();
        by_hand(is[i].unit, is[i].serial, is[i].code, is[i].at, is[i].file_len, 7, is[i].name, is[i].sum);
        boot();
        CHECK_EQ(listed(), is[i].ok);
        codearea_new_t w = prog(3, in_units(2));
        CHECK(codearea_write(&a, &w));                              // and a real one is still written and found
        run(1000000);
        CHECK(found(&w) && whole(found(&w)));
        boot();
        CHECK(found(&w) && whole(found(&w)));
    }
    // A name without an end.
    for (int i = 0; i < 2; i++) {                                   // another mark, another format
        fresh();
        by_hand(0, 1, 100, AT, 200, 7, "x", true);
        flash[i * 4] ^= 2;
        uint32_t right = config_crc32(flash, 252);
        memcpy(flash + 252, &right, 4);
        boot();
        CHECK_EQ(listed(), 0);
    }
    fresh();
    by_hand(0, 1, 100, AT, 200, 7, "x", true);
    memset(flash + 64, 'y', 188);
    uint32_t sum = config_crc32(flash, 252);
    memcpy(flash + 252, &sum, 4);
    boot();
    CHECK_EQ(listed(), 0);
    // One that covers a real one hides it, and is only a copy that isn't right. Two of one file: the later.
    fresh();
    codearea_new_t w = prog(3, in_units(2));
    by_hand(0, 5, w.code, AT, w.file_len, 7, "x", true);
    by_hand(1, 6, w.code, AT, w.file_len, 7, "inside", true);
    by_hand(4, 9, w.code, AT, w.file_len, 7, "x", true);
    by_hand(6, 8, w.code, AT, w.file_len, 7, "x", true);
    boot();
    CHECK_EQ(listed(), 3);
    CHECK_EQ(codearea_find(&a, w.file_len, AT, w.code, NULL)->unit, 4);
    CHECK(!found(&w) && put(3, in_units(2)));                       // its own isn't kept from being written
}

// More headers than the list has lines: what comes behind is taken bit by bit, and nothing there can hide a copy.
TEST(more_than_the_list_holds) {
    for (uint32_t units = 1; units <= 5; units += 2) {
        fresh();
        for (uint32_t u = 0; u + units <= CODEAREA_UNITS; u += units)
            by_hand(u, 1 + u, in_units(units), AT, 1000000, (uint8_t)u, "x", true);
        boot();
        CHECK(listed() == CODEAREA_COPIES && a.known == CODEAREA_COPIES * units);
        memcpy(saved, flash, sizeof(flash));
        codearea_empty(&a);                                         // what isn't in the list goes too
        run(1000000);
        CHECK(a.known == CODEAREA_UNITS && !listed() && is_blank(0, CODEAREA_BYTES));
        memcpy(flash, saved, sizeof(flash));
        boot();
        // Not behind the start of that part: a copy that nobody knows of could begin before the place. And no
        // header is left where the new one goes, before its first byte is written.
        codearea_new_t n = prog(9, in_units(7));
        a.behind = a.known + 2;
        uint64_t due;
        CHECK(codearea_write(&a, &n));
        while (a.job != CODEAREA_ERASE && codearea_step(&a, now, buf, &due))
            now = due;
        CHECK(a.start == CODEAREA_COPIES * units && a.known == a.start + a.units);
        for (uint32_t u = a.start; u < a.start + a.units; u++)
            CHECK(flash[u * U] == 0xff);
        run(1000000);
        boot();
        CHECK(found(&n) || a.known <= CODEAREA_COPIES * units);     // in its place, or behind what the list holds
        for (uint32_t id = 10; id < 300; id++) {
            codearea_new_t w = prog(id, in_units(1 + id % 4));
            CHECK(codearea_write(&a, &w));
            run(1000000);
            CHECK(found(&w) && whole(found(&w)) && listed() <= CODEAREA_COPIES);
            if (id % 7 == 0) {
                boot();
                CHECK(found(&w) && whole(found(&w)));
            }
        }
        codearea_empty(&a);
        run(1000000);
        CHECK_EQ(a.known, CODEAREA_UNITS);
        boot();
        CHECK_EQ(listed(), 0);
    }
    // All of the list in use: nothing is written, and nothing breaks.
    fresh();
    for (uint32_t u = 0; u < CODEAREA_COPIES; u++)
        by_hand(u, 1 + u, 100, AT, 1000, (uint8_t)u, "x", true);
    boot();
    for (unsigned i = 0; i < CODEAREA_COPIES; i++)
        codearea_use(&a, &a.copy[i]);
    CHECK(!put(1, 100) && !codearea_writing(&a));
    codearea_unuse(&a, &a.copy[77]);
    CHECK(put(1, 100) && listed() == CODEAREA_COPIES);
}

// No copy whose header a boot would find is there in part.
static void header_is_right(void) {
    for (unsigned i = 0; i < listed(); i++) {
        const codearea_copy_t *c = codearea_list(&a, i);
        char name[CODEAREA_NAME + 1];
        codearea_name(&a, c, name);
        CHECK(!name[0] || (whole(c) && !strcmp(name, "prog")));
    }
}

TEST(emptying) {
    fresh();
    codearea_copy_t *c = put(1, in_units(4)), *d = put(2, in_units(6));
    put(3, in_units(2));
    codearea_new_t w = prog(1, in_units(4)), v = prog(4, in_units(8));
    codearea_use(&a, c);
    codearea_use(&a, c);
    CHECK(codearea_write(&a, &v));
    run(3);
    a.credit = 0;                                                   // it doesn't wait for the budget
    codearea_rest(&a, true);
    uint64_t from = now;
    codearea_empty(&a);
    CHECK(codearea_emptying(&a) && !codearea_writing(&a) && !found(&w) && !codearea_write(&a, &v));
    run(1000000);
    CHECK(!codearea_emptying(&a) && now == from);
    CHECK(listed() == 1 && whole(c) && c->state == CODEAREA_LEAVING && d->state == CODEAREA_FREE);
    CHECK(is_blank(4 * U, CODEAREA_BYTES));
    codearea_rest(&a, false);
    codearea_unuse(&a, c);
    run(1000000);
    CHECK(whole(c));                                                // one is using it still
    CHECK(put(1, in_units(4)) != c && found(&w));                   // it is copied again meanwhile, elsewhere
    codearea_unuse(&a, c);
    from = now;
    run(1);
    CHECK(flash[0] == 0xff);                                        // the header first
    run(1000000);
    CHECK(c->state == CODEAREA_FREE && now - from <= 8000 && now - from >= 7000 && listed() == 1);
    CHECK(is_blank(0, 4 * U));
    sound();
}

// A copy goes after the emptying is over, as its program ran until then, and one of its sectors doesn't take.
TEST(a_late_one_that_stays_in_part) {
    for (int k = 0; k < 2; k++) {
        fresh();
        codearea_copy_t *c = put(1, in_units(3));
        codearea_use(&a, c);
        codearea_empty(&a);
        run(1000000);
        CHECK(!codearea_emptying(&a) && !codearea_left(&a) && whole(c));
        stuck = k ? c->unit * 2u + 3u : UINT32_MAX;
        codearea_unuse(&a, c);
        run(1000000);
        CHECK(codearea_left(&a) == (k != 0) && is_blank(0, CODEAREA_BYTES) == (k == 0));
        stuck = UINT32_MAX;
        codearea_empty(&a);
        run(1000000);
        CHECK(!codearea_left(&a) && is_blank(0, CODEAREA_BYTES));
    }
}

// How long a copy waits for the budget: until that covers its sectors, and a header for each unit and one before it.
TEST(the_wait_for_the_budget) {
    fresh();
    const uint64_t each = CODEAREA_DAY_MS / CODEAREA_SECTORS;
    for (uint32_t units = 1; units < 600; units += units < 5 ? 1 : 37) {
        codearea_new_t w = prog(1, in_units(units));
        uint64_t need = (3 * units + 1) * each;
        need = need < each * CODEAREA_SECTORS ? need : each * CODEAREA_SECTORS;
        a.credit = 0;
        CHECK(codearea_wait(&a, now, &w) == need);
        now += need - 1;
        CHECK(codearea_wait(&a, now, &w) == 1);
        now++;
        CHECK(codearea_wait(&a, now, &w) == 0 && a.credit == need);
    }
}

// The program ends at any moment while the area is emptied, and the power goes at any moment after that.
TEST(it_ends_while_emptying) {
    fresh();
    put(1, in_units(3));
    put(2, in_units(10));
    put(3, in_units(2));
    memcpy(saved, flash, sizeof(flash));
    for (unsigned k = 0; k < 130; k++) {
        memcpy(flash, saved, sizeof(flash));
        boot();
        codearea_new_t w = prog(2, in_units(10));
        codearea_copy_t *c = found(&w);
        uint64_t due;
        codearea_use(&a, c);
        codearea_rest(&a, true);
        codearea_empty(&a);
        for (unsigned i = 0; i < k; i++)
            codearea_step(&a, now, buf, &due);
        CHECK(whole(c));
        bool was = codearea_emptying(&a);
        codearea_unuse(&a, c);
        while (codearea_step(&a, now, buf, &due)) {
            header_is_right();
            now = due;
        }
        CHECK(!was || (!listed() && is_blank(0, CODEAREA_BYTES)));  // all in one go
        boot();
        CHECK(sound() == !was);
    }
}

// A damaged copy waits for the budget. What root wants gone doesn't wait for that one, and neither does a program of flash.
TEST(who_waits) {
    fresh();
    codearea_copy_t *c = put(1, in_units(2)), *d = put(2, in_units(2));
    codearea_use(&a, d);
    codearea_empty(&a);
    run(1000000);
    c = put(3, in_units(2));
    codearea_new_t w = prog(4, in_units(2));
    CHECK(codearea_write(&a, &w));
    run(1);
    CHECK_EQ(a.job, CODEAREA_PROGRAM);
    codearea_use(&a, c);
    codearea_damaged(&a, c);
    codearea_unuse(&a, c);
    a.credit = 0;
    uint64_t due;
    CHECK(codearea_step(&a, now, buf, &due) && a.job == CODEAREA_ERASE && c->state == CODEAREA_DAMAGED);
    codearea_unuse(&a, d);
    a.credit = 0;
    uint64_t from = now;
    while (d->state != CODEAREA_FREE && codearea_step(&a, now, buf, &due))
        now = due;
    CHECK(now - from <= 4000 && c->state == CODEAREA_DAMAGED);
    codearea_rest(&a, true);
    now += CODEAREA_DAY_MS;
    CHECK(!codearea_step(&a, now, buf, &due) && c->state == CODEAREA_DAMAGED);
    codearea_rest(&a, false);
    run(1000000);
    CHECK(c->state != CODEAREA_DAMAGED && found(&w));
    // With a budget, what is damaged goes before the job's next erase.
    fresh();
    c = put(1, in_units(2));
    w = prog(2, in_units(2));
    CHECK(codearea_write(&a, &w));
    for (int i = 0; i < 100 && a.job != CODEAREA_ERASE && codearea_step(&a, now, buf, &due); i++)
        now = due;
    codearea_damaged(&a, c);
    now += 10000;
    CHECK(codearea_step(&a, now, buf, &due) && c->state == CODEAREA_FREE && a.job == CODEAREA_ERASE);
    run(1000000);
    CHECK(found(&w));
}

TEST(it_rests) {
    fresh();
    codearea_new_t w = prog(1, in_units(4));
    CHECK(codearea_write(&a, &w));
    run(3);
    codearea_rest(&a, true);
    long is = ops;
    run(100);
    now += 100000;
    run(100);
    CHECK(ops == is && codearea_writing(&a));
    codearea_rest(&a, false);
    run(1000000);
    CHECK(found(&w) && sound() == 1);
}

// Anything in any order, with boots and power cuts in between: what is found is whole, and what is in use stays.
TEST(anything) {
    fresh();
    srand(1);
    codearea_copy_t *held[8] = {0};
    for (int i = 0; i < 20000; i++) {
        codearea_new_t w = prog(1 + (uint32_t)rand() % 60, 0);
        w.code = in_units(1 + *w.hash % 40);
        w.file_len = w.code + 1000;
        int k = rand() % 8, what = rand() % 100;
        codearea_copy_t *c = found(&w);
        if (what < 30 && !held[k] && c) {
            codearea_use(&a, held[k] = c);
        } else if (what < 55 && held[k]) {
            CHECK(whole(held[k]));
            if (what < 32)
                codearea_damaged(&a, held[k]);
            codearea_unuse(&a, held[k]);
            held[k] = NULL;
        } else if (what < 80) {
            if (codearea_write(&a, &w) && what < 60) {
                run(rand() % 60);
                codearea_give_up(&a);
            }
        } else if (what == 80 && rand() % 4 == 0) {
            codearea_empty(&a);
        } else if (what == 81) {
            torn = rand() % 3;
            ops = 0;
            cut = rand() % 50;
            if (!setjmp(power))
                run(60);
            cut = -1;
            memset(held, 0, sizeof(held));
            boot();
            sound();
        } else {
            run(rand() % 100);
        }
        if (i % 50 == 0)
            sound();
    }
}

TEST_MAIN(RUN(one_copy); RUN(sizes_and_places); RUN(names); RUN(power_cut_while_writing); RUN(power_cut_while_emptying);
          RUN(the_least_used_goes); RUN(the_order_they_go_in); RUN(none_is_taken_that_goes); RUN(wear_is_even); RUN(wear_is_even_when_full);
          RUN(turns_come_first); RUN(goes_on_after_a_boot); RUN(the_budget);
          RUN(sectors_that_do_not_take); RUN(headers_made_by_hand); RUN(more_than_the_list_holds); RUN(emptying);
          RUN(it_ends_while_emptying); RUN(a_late_one_that_stays_in_part);
          RUN(the_wait_for_the_budget); RUN(who_waits);
          RUN(it_rests); RUN(anything);)
