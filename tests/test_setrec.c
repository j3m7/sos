// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/setrec.c, a settings record in two copies, really sealed (core/seal.c): power cuts at
// every byte of every erase and write, damage at every byte, sectors that stay bad, records from
// provisioning, another key and newer firmware.

#include "test.h"

#include "core/config_priv.h"
#include "core/setrec.h"
#include "core/seal.h"

static uint8_t flash[2][SETREC_SECTOR], before[2][SETREC_SECTOR];
static size_t budget;               // bytes erased or programmed until the power goes
static bool backwards;              // an erase that is cut has reached the end of the sector only
static int stuck;                   // a copy whose sector takes no write, or -1
static int blank;                   // a copy whose sector can be erased only, or -1
static unsigned writes, torn;        // torn: this write (the first is 1) stops half way

static const uint8_t *copy_read(void *ctx, unsigned copy) {
    (void)ctx;
    return flash[copy];
}

static bool copy_write(void *ctx, unsigned copy, const void *data, size_t len) {
    (void)ctx;
    writes++;
    if ((int)copy == stuck)
        return false;
    if (writes == torn)
        len /= 2;
    size_t n = budget < SETREC_SECTOR ? budget : SETREC_SECTOR;
    memset(flash[copy] + (backwards ? SETREC_SECTOR - n : 0), 0xff, n);
    budget -= n;
    if ((int)copy == blank)
        return false;
    n = budget < len ? budget : len;
    if (n)
        memcpy(flash[copy], data, n);
    budget -= n;
    return true;                    // it can't know: the reader checks
}

static bool counting_random(void *ctx, uint8_t *out, size_t len) {
    static uint8_t n;
    (void)ctx;
    memset(out, ++n, len);
    return true;
}

static seal_ctx_t seal;
static sealer_t sealer;

static bool was_tried(void *ctx) {
    (void)ctx;
    return seal.tried;
}

static setrec_store_t store = {copy_read, copy_write, was_tried, NULL, &sealer, 2, false};
static uint8_t work[SETREC_SECTOR], got[SETREC_MAX];
static size_t got_len;
static setrec_info_t info;
static const setrec_save_t how = {1000, "v0.3.0-12-gabcdef", false};
static const setrec_save_t replace = {1000, "v0.3.0", true};

#define POWER_ON ((size_t)1 << 30)

static void setup(void) {
    memset(flash, 0xff, sizeof(flash));
    memset(&seal, 0, sizeof(seal));
    memset(seal.key, 0x42, sizeof(seal.key));
    seal.have_key = true;
    seal.random = counting_random;
    sealer = seal_sealer(&seal);
    budget = POWER_ON;
    backwards = false;
    stuck = blank = -1;
    writes = torn = 0;
    store.id = 2;
    store.plain = false;
}

// A list of one field that says which state it is: n bytes of `state`.
static size_t make(uint8_t *list, uint8_t state, size_t n) {
    static uint8_t value[SETREC_MAX];
    size_t len = 0;
    memset(value, state, n);
    CHECK(setrec_add(list, &len, SETREC_MAX, 7, value, n));
    return len;
}

static setrec_saved_t save(uint8_t state, const setrec_save_t *with) {
    static uint8_t list[SETREC_MAX];
    size_t len = make(list, state, 20u + state);
    return setrec_save(&store, list, len, with, work);
}

static setrec_status_t load(void) {
    return setrec_load(&store, got, &got_len, &info);
}

// The state that counts: what save() was given; 0 never saved, -1 damaged, -2 anything else.
static int state(void) {
    switch (load()) {
    case SETREC_OK:
        break;
    case SETREC_NEVER:
        return 0;
    case SETREC_DAMAGED:
        return -1;
    default:
        return -2;
    }
    if (got_len < 5 || got[0] != 7 || got_len != 4u + 20u + got[4])
        return -2;
    for (size_t i = 4; i < got_len; i++)
        if (got[i] != got[4])
            return -2;
    return got[4];
}

static void fix_crc(uint8_t *copy) {
    size_t n = copy[SETREC_OFF_LEN] | (size_t)copy[SETREC_OFF_LEN + 1] << 8;
    uint32_t crc = config_crc_update(config_crc_update(0, copy, SETREC_OFF_CRC),
                                     copy + SETREC_HEADER, n);
    for (unsigned i = 0; i < 4; i++)
        copy[SETREC_OFF_CRC + i] = (uint8_t)(crc >> (8 * i));
}

// What tools/provision.sh writes: unsealed, into copy 0.
static void provision(uint8_t what) {
    static uint8_t list[SETREC_MAX], out[SETREC_SECTOR];
    size_t len = make(list, what, 20u + what);
    size_t n = setrec_plain(store.id, list, len, &how, out);
    CHECK_EQ(n, SETREC_HEADER + len);
    memset(flash[0], 0xff, SETREC_SECTOR);
    memcpy(flash[0], out, n);
}

#define RECORD_LEN(state) (SETREC_HEADER + 4u + 20u + (state) + SEALER_OVERHEAD)

static void do_save(void) { save(9, &how); }
static void do_replace(void) { save(9, &replace); }
static void do_erase(void) { setrec_erase(&store); }
static void do_repair(void) { setrec_repair(&store, work); }

// Is this cut worth trying? Every one that ends in a record's bytes or beside them, and in the rest
// of an erase, where every byte is like the next, each 61st. A sector's worth of budget is an
// erase, what an op writes after it is short.
static bool worth(size_t at, size_t written) {
    size_t in = at % (SETREC_SECTOR + written);
    return in < 200 || in > SETREC_SECTOR - 200 || in % 61 == 0;
}

// Cut the power all along what `op` erases and writes (written: the length of a record it writes),
// from the flash as it is. Afterwards the state must be one of a, b; and it must stay so when the
// repair after the cut is itself cut. Leaves the flash with the whole op done.
static void cut_everywhere(void (*op)(void), int a, int b) {
    size_t written = op == do_erase ? 0 : op == do_repair ? RECORD_LEN(5) : RECORD_LEN(9);
    memcpy(before, flash, sizeof(flash));
    budget = POWER_ON;
    op();
    int end = state();
    size_t total = POWER_ON - budget;
    CHECK(total >= SETREC_SECTOR);
    for (unsigned way = 0; way < 2; way++) {
        bool saw_b = false;
        backwards = way == 1;
        for (size_t at = 0; at <= total; at++) {
            if (!worth(at, written))
                continue;
            memcpy(flash, before, sizeof(flash));
            budget = at;
            op();
            budget = POWER_ON;
            int now = state();
            // (An erase can be done before the power goes, as far as anyone can tell.)
            if (op == do_erase && now == end)
                continue;
            if (now != a && now != b) {
                printf("  cut at %zu of %zu: state %d\n", at, total, now);
                CHECK(now == a || now == b);
                return;
            }
            // Once the new state is there, a later cut doesn't take it away again.
            CHECK(!saw_b || now == b);
            saw_b = now == b && a != b;
            if (now <= 0 || info.copy[info.use] != SETREC_COPY_GOOD)
                continue;
            static const size_t cuts[] = {1, 100, SETREC_SECTOR - 1, SETREC_SECTOR,
                                          SETREC_SECTOR + 40, POWER_ON};
            budget = cuts[at % 6];
            setrec_repair(&store, work);
            budget = POWER_ON;
            CHECK_EQ(state(), now);
            CHECK(setrec_repair(&store, work));
            CHECK_EQ(state(), now);
            CHECK(!info.unequal && !memcmp(flash[0], flash[1], SETREC_SECTOR));
        }
    }
    backwards = false;
    memcpy(flash, before, sizeof(flash));
    op();
}

TEST(two_identical_copies) {
    setup();
    CHECK_EQ(state(), 0);
    CHECK(!setrec_repair(&store, work));
    CHECK_EQ(save(5, &how), SETREC_SAVED);
    CHECK_EQ(writes, 2);
    CHECK(!memcmp(flash[0], flash[1], SETREC_SECTOR));
    CHECK_EQ(state(), 5);
    CHECK_EQ(info.seq, 1);
    CHECK(!info.unequal);
    CHECK(setrec_repair(&store, work));
    CHECK_EQ(writes, 2);                            // nothing to do, nothing written
    CHECK_EQ(save(6, &how), SETREC_SAVED);
    CHECK_EQ(state(), 6);
    CHECK_EQ(info.seq, 2);
    CHECK(!memcmp(flash[0] + SETREC_OFF_WRITER, "v0.3.0-12-", SETREC_WRITER_LEN));
    CHECK_EQ(flash[0][SETREC_OFF_TIME] | flash[0][SETREC_OFF_TIME + 1] << 8, 1000);
}

TEST(the_empty_and_the_longest_list) {
    setup();
    CHECK_EQ(setrec_save(&store, NULL, 0, &how, work), SETREC_SAVED);
    CHECK_EQ(load(), SETREC_OK);
    CHECK_EQ(got_len, 0);
    static uint8_t list[SETREC_MAX];
    size_t len = make(list, 3, SETREC_MAX - 4);
    CHECK_EQ(len, SETREC_MAX);
    CHECK_EQ(setrec_save(&store, list, len, &how, work), SETREC_SAVED);
    CHECK_EQ(load(), SETREC_OK);
    CHECK(got_len == SETREC_MAX && !memcmp(got, list, len));
    CHECK_EQ(setrec_save(&store, list, SETREC_MAX + 1, &how, work), SETREC_REFUSED);
    CHECK_EQ(setrec_save(&store, list, len - 1, &how, work), SETREC_REFUSED);
}

TEST(power_cuts_in_saves) {
    setup();
    cut_everywhere(do_save, 0, 9);                  // the first one
    setup();
    save(5, &how);
    cut_everywhere(do_save, 5, 9);
    // From two copies that differ, either way round, the oldest state (4) never comes back.
    for (unsigned newer = 0; newer < 2; newer++) {
        setup();
        save(4, &how);
        memcpy(before, flash, sizeof(flash));
        save(5, &how);
        memcpy(flash[1 - newer], before[1 - newer], SETREC_SECTOR);
        CHECK_EQ(state(), 5);
        CHECK(info.unequal && info.use == (int)newer);
        cut_everywhere(do_save, 5, 9);
    }
    // One copy damaged: the good one is written last.
    for (unsigned bad = 0; bad < 2; bad++) {
        setup();
        save(5, &how);
        flash[bad][50] ^= 1;
        cut_everywhere(do_save, 5, 9);
    }
}

TEST(power_cuts_in_repair_and_erase) {
    for (unsigned bad = 0; bad < 2; bad++) {
        setup();
        save(4, &how);
        memcpy(before, flash, sizeof(flash));
        save(5, &how);
        memcpy(flash[bad], before[bad], SETREC_SECTOR);
        uint8_t unequal[2][SETREC_SECTOR];
        memcpy(unequal, flash, sizeof(flash));
        cut_everywhere(do_repair, 5, 5);
        // Erasing two copies that differ: the older state doesn't come back either.
        memcpy(flash, unequal, sizeof(flash));
        cut_everywhere(do_erase, 5, bad ? 0 : -1);
        CHECK_EQ(state(), 0);
    }
    setup();
    save(5, &how);
    cut_everywhere(do_erase, 5, 0);
    CHECK_EQ(state(), 0);
    CHECK(setrec_erase(&store));
}

TEST(damage_at_every_byte) {
    setup();
    save(5, &how);
    memcpy(before, flash, sizeof(flash));
    size_t len = RECORD_LEN(5);
    for (size_t i = 0; i < len; i++)
        for (unsigned bad = 0; bad < 3; bad++) {
            memcpy(flash, before, sizeof(flash));
            for (unsigned c = 0; c < 2; c++)
                if (bad == 2 || bad == c)
                    flash[c][i] ^= (uint8_t)(1u << (i % 8));
            CHECK_EQ(state(), bad == 2 ? -1 : 5);
            if (bad == 2) {
                CHECK_EQ(save(6, &how), SETREC_REFUSED);
                CHECK(!setrec_repair(&store, work));
            } else {
                CHECK_EQ(info.copy[bad], SETREC_COPY_DAMAGED);
                CHECK(info.unequal);
                CHECK(setrec_repair(&store, work));
                CHECK(!memcmp(flash, before, sizeof(flash)));
            }
        }
    // Both bad: replaced only on purpose, and a cut leaves it damaged, never "never saved".
    CHECK_EQ(state(), -1);
    cut_everywhere(do_replace, -1, 9);
    CHECK_EQ(state(), 9);
    // Copy 0 whole but not to be opened, copy 1 erased: the same.
    setup();
    save(5, &how);
    memset(flash[1], 0xff, SETREC_SECTOR);
    flash[0][60] ^= 1;
    fix_crc(flash[0]);
    CHECK_EQ(state(), -1);
    CHECK_EQ(info.copy[0], SETREC_COPY_UNOPENED);
    cut_everywhere(do_replace, -1, 9);
    // One bad and the other erased is damage or not by which it is.
    memset(flash[0], 0xff, SETREC_SECTOR);
    flash[1][40] ^= 1;
    CHECK_EQ(state(), -1);
}

TEST(a_sector_that_stays_bad) {
    for (int bad = 0; bad < 2; bad++) {
        setup();
        save(5, &how);
        stuck = bad;
        setrec_saved_t r = save(6, &how);
        CHECK_EQ(r, bad == 0 ? SETREC_NOT_SAVED : SETREC_SAVED_ONE);
        CHECK_EQ(state(), bad == 0 ? 5 : 6);
        CHECK_EQ(info.unequal, bad == 1);
        // From here the only good copy isn't touched any more.
        flash[bad][60] ^= 1;
        memcpy(before, flash, sizeof(flash));
        CHECK_EQ(save(7, &how), SETREC_NOT_SAVED);
        CHECK(!setrec_repair(&store, work));
        CHECK(!memcmp(flash, before, sizeof(flash)));
        CHECK(!setrec_erase(&store));
        CHECK_EQ(state(), bad == 0 ? 0 : -1);
    }
    // One that erases and takes nothing.
    setup();
    blank = 1;
    CHECK_EQ(save(5, &how), SETREC_SAVED_ONE);
    CHECK_EQ(state(), 5);
    CHECK_EQ(info.copy[1], SETREC_COPY_EMPTY);
    CHECK_EQ(save(6, &how), SETREC_NOT_SAVED);
    CHECK_EQ(state(), 5);
    // A write that fails once, and says it worked: two copies of the state before again.
    setup();
    save(5, &how);
    torn = writes + 1;
    CHECK_EQ(save(6, &how), SETREC_NOT_SAVED);
    CHECK_EQ(state(), 5);
    CHECK(!info.unequal);
    CHECK_EQ(save(6, &how), SETREC_SAVED);
    // The power goes in the first write.
    setup();
    save(5, &how);
    memcpy(before, flash, sizeof(flash));
    budget = SETREC_SECTOR + 10;
    CHECK_EQ(save(6, &how), SETREC_NOT_SAVED);
    budget = POWER_ON;
    CHECK_EQ(state(), 5);
}

TEST(sealing_fails) {
    setup();
    save(5, &how);
    memcpy(before, flash, sizeof(flash));
    seal.random = NULL;
    CHECK_EQ(save(6, &how), SETREC_NOT_SEALED);
    CHECK(!memcmp(flash, before, sizeof(flash)));
}

// A longer list in the older copy leaves nothing behind the newer one.
TEST(nothing_is_left_in_the_buffer) {
    setup();
    save(90, &how);
    memcpy(before, flash, sizeof(flash));
    save(5, &how);
    memcpy(flash[0], before[0], SETREC_SECTOR);
    memset(got, 0xee, sizeof(got));
    CHECK_EQ(state(), 5);
    for (size_t i = got_len; i < sizeof(got); i++)
        CHECK(got[i] == 0);
    save(5, &how);
    memset(work, 0xee, sizeof(work));
    setrec_inspect(&store, work);
    for (size_t i = 0; i < SETREC_MAX; i++)
        CHECK(work[i] == 0);
}

TEST(provisioning) {
    setup();
    provision(5);
    CHECK_EQ(state(), -1);                          // a console-only board doesn't take it
    store.plain = true;
    CHECK_EQ(state(), 5);
    CHECK_EQ(info.copy[0], SETREC_COPY_PLAIN);
    CHECK(!info.unequal);
    CHECK(!setrec_repair(&store, work));            // never copied
    cut_everywhere(do_save, 5, 9);
    CHECK_EQ(info.copy[0], SETREC_COPY_GOOD);
    // An erase that is cut doesn't leave what a cut save had sealed beside it.
    setup();
    store.plain = true;
    save(9, &how);
    provision(5);
    cut_everywhere(do_erase, 5, -1);
    CHECK_EQ(state(), 0);
    // It counts before a sealed copy with a higher number.
    save(6, &how);
    provision(5);
    CHECK_EQ(state(), 5);
    // One that can't be written over goes on counting: not saved.
    stuck = 0;
    CHECK_EQ(save(6, &how), SETREC_NOT_SAVED);
    CHECK_EQ(state(), 5);
    stuck = 1;
    CHECK_EQ(save(6, &how), SETREC_NOT_SAVED);
    CHECK_EQ(state(), 5);
}

// The old list is opened in `work`: a shorter new one must not leave its end there.
TEST(the_buffer_holds_no_secret) {
    setup();
    CHECK_EQ(save(100, &how), SETREC_SAVED);
    memset(work, 0, sizeof(work));
    CHECK_EQ(save(1, &how), SETREC_SAVED);
    unsigned left = 0;
    for (size_t i = RECORD_LEN(1); i < sizeof(work); i++)
        left += work[i] != 0;
    CHECK_EQ(left, 0);
}

TEST(an_unsealed_record) {
    static uint8_t list[SETREC_MAX + 1], out[SETREC_SECTOR];
    setup();
    store.plain = true;
    memset(flash[0], 0xff, SETREC_SECTOR);
    // The longest and the empty list, and what the header says.
    size_t len = make(list, 3, SETREC_MAX - 4);
    CHECK_EQ(setrec_plain(store.id, list, len, &how, out), SETREC_HEADER + SETREC_MAX);
    memcpy(flash[0], out, SETREC_SECTOR);
    CHECK_EQ(load(), SETREC_OK);
    CHECK_EQ(got_len, len);
    CHECK_MEM(got, list, len);
    CHECK_EQ(info.seq, 1);
    CHECK_EQ(out[SETREC_OFF_FLAGS], 0);
    CHECK_EQ(out[SETREC_OFF_TIME] | out[SETREC_OFF_TIME + 1] << 8, 1000);
    CHECK_MEM(out + SETREC_OFF_WRITER, how.writer, SETREC_WRITER_LEN);      // cut short, no NUL
    CHECK_EQ(setrec_plain(store.id, NULL, 0, &how, out), SETREC_HEADER);
    memcpy(flash[0], out, SETREC_SECTOR);
    CHECK_EQ(load(), SETREC_OK);
    CHECK_EQ(got_len, 0);
    // Refused, with nothing in the buffer.
    memset(out, 0xee, sizeof(out));
    CHECK_EQ(setrec_plain(store.id, list, SETREC_MAX + 1, &how, out), 0);
    CHECK_EQ(setrec_plain(store.id, list, 3, &how, out), 0);
    for (size_t i = 0; i < sizeof(out); i++)
        CHECK(out[i] == 0);
}

TEST(other_keys_records_and_firmware) {
    setup();
    save(5, &how);
    memcpy(before, flash, sizeof(flash));
    seal.key[0] ^= 1;                               // another owner's
    CHECK_EQ(load(), SETREC_DAMAGED);
    CHECK_EQ(info.copy[0], SETREC_COPY_UNOPENED);
    CHECK_EQ(save(6, &how), SETREC_REFUSED);
    seal.have_key = false;                          // it can't be known
    CHECK_EQ(load(), SETREC_UNTRIED);
    CHECK_EQ(save(6, &replace), SETREC_REFUSED);
    CHECK(!setrec_repair(&store, work));
    CHECK(!memcmp(flash, before, sizeof(flash)));
    seal.have_key = true;
    seal.key[0] ^= 1;
    CHECK_EQ(state(), 5);

    store.id = 3;                                   // copied from another record's place
    CHECK_EQ(load(), SETREC_DAMAGED);
    flash[0][SETREC_OFF_ID] = 3;
    fix_crc(flash[0]);
    CHECK_EQ(load(), SETREC_DAMAGED);               // the seal covers the header
    CHECK_EQ(info.copy[0], SETREC_COPY_UNOPENED);

    // A newer format in one copy is enough, and only an erase removes it.
    for (unsigned i = 0; i < 2; i++) {
        setup();
        save(5, &how);
        flash[i][SETREC_OFF_FORMAT] = SETREC_FORMAT + 1;
        fix_crc(flash[i]);
        memcpy(before, flash, sizeof(flash));
        CHECK_EQ(load(), SETREC_NEWER);
        CHECK_EQ(save(6, &replace), SETREC_REFUSED);
        CHECK(!setrec_repair(&store, work));
        CHECK(!memcmp(flash, before, sizeof(flash)));
        CHECK(setrec_erase(&store));
        CHECK_EQ(state(), 0);
    }
}

// The bytes are the format: a change here breaks every board.
TEST(the_header_is_fixed) {
    setup();
    provision(1);
    static const uint8_t want[] = {'S', 'O', 'S', 'R', 1, 2, 0, 0, 1, 0, 0, 0, 25, 0};
    CHECK(!memcmp(flash[0], want, sizeof(want)));
    store.plain = true;
    save(1, &replace);
    static const uint8_t sealed[] = {'S', 'O', 'S', 'R', 1, 2, 1, 0, 2, 0, 0, 0, 25 + 28, 0,
                                     0xe8, 3, 0, 0, 'v', '0', '.', '3', '.', '0', 0, 0, 0, 0};
    CHECK(!memcmp(flash[0], sealed, sizeof(sealed)));
    CHECK_EQ(SETREC_MAX, 4036);
}

TEST(lists) {
    uint8_t list[20];
    size_t len = 0, pos = 0;
    CHECK(setrec_add(list, &len, sizeof(list), 1, "abc", 3));
    CHECK(setrec_add(list, &len, sizeof(list), 2 | SETREC_TAG_OPTIONAL, NULL, 0));
    CHECK(!setrec_add(list, &len, sizeof(list), 3, "123456", 6));
    CHECK(!setrec_add(list, &len, sizeof(list), 0, "1", 1));
    CHECK(setrec_add(list, &len, sizeof(list), 3, "12345", 5));
    CHECK_EQ(len, sizeof(list));
    CHECK(!setrec_add(list, &len, sizeof(list), 4, NULL, 0));
    CHECK(setrec_list_ok(list, len));
    setrec_field_t f;
    CHECK(setrec_next(list, len, &pos, &f) && f.tag == 1 && f.len == 3);
    CHECK(!memcmp(f.value, "abc", 3));
    CHECK(setrec_next(list, len, &pos, &f) && f.tag == 0x8002 && f.len == 0);
    CHECK(setrec_next(list, len, &pos, &f) && f.tag == 3 && f.len == 5);
    CHECK(!setrec_next(list, len, &pos, &f));
    for (size_t n = 1; n < len; n++)
        CHECK_EQ(setrec_list_ok(list, n), n == 7 || n == 11);
}

TEST_MAIN(RUN(two_identical_copies); RUN(the_empty_and_the_longest_list); RUN(power_cuts_in_saves);
          RUN(power_cuts_in_repair_and_erase); RUN(damage_at_every_byte);
          RUN(a_sector_that_stays_bad); RUN(sealing_fails);
          RUN(nothing_is_left_in_the_buffer); RUN(provisioning); RUN(the_buffer_holds_no_secret); RUN(an_unsealed_record);
          RUN(other_keys_records_and_firmware); RUN(the_header_is_fixed); RUN(lists);)
