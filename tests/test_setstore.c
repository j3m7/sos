// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/setstore.c: a settings record through its table, really sealed, in flash in memory. The
// record's own cases (power cuts, bad sectors) are in test_setrec.c, the table's in test_settab.c.

#include "test.h"

#include "core/seal.h"
#include "core/setrecords.h"
#include "core/setstore.h"

static uint8_t flash[2][SETREC_SECTOR], buf[SETREC_SECTOR], list[SETREC_MAX];
static size_t len;
static bool have_random;
static int bad = -1;                 // a copy that takes no write
static sos_config_t cfg, got;

static const uint8_t *copy_read(void *ctx, unsigned copy) {
    (void)ctx;
    return flash[copy];
}

static bool copy_write(void *ctx, unsigned copy, const void *data, size_t n) {
    (void)ctx;
    if ((int)copy == bad)
        return false;
    memset(flash[copy], 0xff, SETREC_SECTOR);
    if (n)
        memcpy(flash[copy], data, n);
    return true;
}

static bool counting_random(void *ctx, uint8_t *out, size_t n) {
    static uint8_t next;
    (void)ctx;
    memset(out, ++next, n);
    return have_random;
}

static seal_ctx_t seal;
static sealer_t sealer;

static bool was_tried(void *ctx) {
    (void)ctx;
    return seal.tried;
}

static const setrec_store_t store = {copy_read, copy_write, was_tried, NULL, &sealer,
                                     SETREC_SYSTEM, true};
static const setrec_save_t how = {1000, "v0.3.0", false}, replace = {1000, "v0.3.0", true};
static setstore_t s;

// A restart: nothing is remembered.
static setrec_status_t boot(bool *plain) {
    s = (setstore_t)SETSTORE(&store, &settings_system_table);
    memset(buf, 0xee, sizeof(buf));
    setrec_status_t r = setstore_load(&s, &got, plain, buf);
    for (size_t i = 0; i < sizeof(buf); i++)
        CHECK(buf[i] == 0);
    if (r != SETREC_OK)
        for (size_t i = 0; i < sizeof(got); i++)
            CHECK(((uint8_t *)&got)[i] == 0);
    return r;
}

static setrec_saved_t save(const setrec_save_t *with) {
    setrec_saved_t r = setstore_save(&s, &cfg, with, buf);
    for (size_t i = 0; i < sizeof(buf) && r != SETREC_REFUSED; i++)
        CHECK(buf[i] == 0);
    return r;
}

static void setup(void) {
    bad = -1;
    memset(flash, 0xff, sizeof(flash));
    memset(&seal, 0, sizeof(seal));
    memset(seal.key, 0x42, sizeof(seal.key));
    seal.have_key = have_random = true;
    seal.random = counting_random;
    sealer = seal_sealer(&seal);
    memset(&cfg, 0, sizeof(cfg));
    memcpy(cfg.hostname, "board", 5);
    memcpy(cfg.wifi[0].ssid, "home", 4);
    memcpy(cfg.wifi[0].password, "a passphrase", 12);
}

// What another firmware wrote: `list` as it is, sealed.
static void stored(void) {
    CHECK_EQ(setrec_save(&store, list, len, &replace, buf), SETREC_SAVED);
}

static void add(uint16_t tag, const void *v, size_t n) {
    CHECK(setrec_add(list, &len, sizeof(list), tag, v, n));
}

static bool in_flash(const char *text) {
    size_t n = strlen(text);
    for (size_t i = 0; i + n <= sizeof(flash); i++)
        if (!memcmp((const uint8_t *)flash + i, text, n))
            return true;
    return false;
}

TEST(saved_and_loaded) {
    setup();
    s = (setstore_t)SETSTORE(&store, &settings_system_table);
    CHECK_EQ(save(&replace), SETREC_REFUSED);           // not before it is known what is there
    CHECK_EQ(boot(NULL), SETREC_NEVER);
    CHECK_EQ(save(&how), SETREC_SAVED);
    bool plain = true;
    CHECK_EQ(boot(&plain), SETREC_OK);
    CHECK(!plain && !memcmp(&got, &cfg, sizeof(cfg)));
    CHECK(!in_flash("a passphrase") && !in_flash("board"));
    // Much shorter than the one before: nothing of that is left behind it.
    memset(&cfg, 0, sizeof(cfg));
    CHECK_EQ(save(&how), SETREC_SAVED);
    CHECK_EQ(boot(NULL), SETREC_OK);
    CHECK(!memcmp(&got, &cfg, sizeof(cfg)) && !in_flash("a passphrase"));
    CHECK(setstore_erase(&s) && s.status == SETREC_NEVER);
    CHECK_EQ(boot(NULL), SETREC_NEVER);
}

TEST(a_provisioned_record) {
    setup();
    memcpy(cfg.console_password, "secret words", 12);
    CHECK(settab_encode(&settings_system_table, &cfg, false, list, sizeof(list), &len));
    CHECK(setrec_plain(SETREC_SYSTEM, list, len, &how, flash[0]) > 0);
    CHECK(in_flash("secret words"));
    bool plain = false;
    CHECK_EQ(boot(&plain), SETREC_OK);
    CHECK(plain && !memcmp(&got, &cfg, sizeof(cfg)));
    CHECK_EQ(save(&how), SETREC_SAVED);
    CHECK(!in_flash("secret words") && !in_flash("a passphrase"));
    CHECK_EQ(boot(&plain), SETREC_OK);
    memset(cfg.console_password, 0, sizeof(cfg.console_password));
    CHECK(!plain && !memcmp(&got, &cfg, sizeof(cfg)));  // the password isn't in the sealed one
}

TEST(harmless_fields_stay) {
    setup();
    len = 0;
    add(100 | SETREC_TAG_OPTIONAL, "from later", 10);
    add(9, "old", 3);
    stored();
    for (unsigned i = 0; i < 3; i++) {
        CHECK_EQ(boot(NULL), SETREC_OK);
        CHECK_EQ(save(&how), SETREC_SAVED);
    }
    setrec_field_t f;
    size_t pos = 0, n = 0;
    CHECK_EQ(setrec_load(&store, list, &len, NULL), SETREC_OK);
    while (setrec_next(list, len, &pos, &f))
        if (f.tag & SETREC_TAG_OPTIONAL) {
            n++;
            CHECK(f.tag == (100 | SETREC_TAG_OPTIONAL) && f.len == 10 &&
                  !memcmp(f.value, "from later", 10));
        }
    CHECK_EQ(n, 1);
}

// Whole records whose contents this firmware can't take.
TEST(newer_or_damaged_inside) {
    setup();
    len = 0;
    add(100 | SETREC_TAG_OPTIONAL, "from later", 10);
    add(200, "new", 3);
    stored();
    static uint8_t was[2][SETREC_SECTOR];
    memcpy(was, flash, sizeof(was));
    CHECK_EQ(boot(NULL), SETREC_NEWER);
    CHECK_EQ(s.tag, 200);
    CHECK_EQ(save(&how), SETREC_REFUSED);
    CHECK_EQ(save(&replace), SETREC_REFUSED);           // only an erase ends it
    CHECK(!memcmp(was, flash, sizeof(was)));

    len = 0;
    add(100 | SETREC_TAG_OPTIONAL, "from later", 10);
    add(8, "xx", 2);
    memset(flash, 0xff, sizeof(flash));
    stored();
    memcpy(was, flash, sizeof(was));
    CHECK_EQ(boot(NULL), SETREC_DAMAGED);
    CHECK_EQ(s.tag, 8);
    CHECK_EQ(save(&how), SETREC_REFUSED);
    CHECK(!memcmp(was, flash, sizeof(was)));
    CHECK_EQ(save(&replace), SETREC_SAVED);
    CHECK_EQ(setrec_load(&store, list, &len, NULL), SETREC_OK);
    size_t pos = 0;
    setrec_field_t f;
    while (setrec_next(list, len, &pos, &f))
        CHECK(!(f.tag & SETREC_TAG_OPTIONAL));          // nothing of a damaged one is kept
    CHECK_EQ(boot(NULL), SETREC_OK);
    CHECK(!memcmp(&got, &cfg, sizeof(cfg)));
}

TEST(nothing_is_written) {
    setup();
    CHECK_EQ(boot(NULL), SETREC_NEVER);
    CHECK_EQ(save(&how), SETREC_SAVED);
    static uint8_t was[2][SETREC_SECTOR];
    memcpy(was, flash, sizeof(was));
    cfg.sd_clock = 7;                                   // out of its bounds
    CHECK_EQ(save(&how), SETREC_REFUSED);
    cfg.sd_clock = 0;
    have_random = false;                                // it can't be sealed
    CHECK_EQ(save(&how), SETREC_NOT_SEALED);
    CHECK_EQ(s.status, SETREC_OK);
    seal.have_key = false;                              // it can't be opened
    CHECK_EQ(boot(NULL), SETREC_UNTRIED);
    CHECK_EQ(save(&replace), SETREC_REFUSED);
    CHECK(!memcmp(was, flash, sizeof(was)));
}

TEST(a_sector_goes_bad) {
    for (int copy = 0; copy < 2; copy++) {
        setup();
        CHECK_EQ(boot(NULL), SETREC_NEVER);
        CHECK_EQ(save(&how), SETREC_SAVED);
        CHECK(!s.stuck && !s.info.unequal && setstore_repair(&s, buf));
        flash[copy][40] ^= 1;
        setrec_info_t now;
        CHECK_EQ(setstore_check(&s, &now, buf), SETREC_OK);     // seen at once, nothing changed here
        CHECK(now.unequal && now.copy[copy] == SETREC_COPY_DAMAGED && !s.info.unequal);
        CHECK_EQ(boot(NULL), SETREC_OK);
        CHECK(s.info.unequal);
        bad = copy;
        CHECK(!setstore_repair(&s, buf) && s.stuck);
        static uint8_t good[SETREC_SECTOR];
        memcpy(good, flash[1 - copy], sizeof(good));
        cfg.log_rotate_days = 3;
        CHECK_EQ(save(&how), SETREC_NOT_SAVED);                 // the only good copy isn't touched
        CHECK(s.stuck && !memcmp(good, flash[1 - copy], sizeof(good)));
        bad = -1;
        CHECK_EQ(save(&how), SETREC_SAVED);                     // it was the supply, say
        CHECK(!s.stuck && !s.info.unequal);
        CHECK_EQ(boot(NULL), SETREC_OK);
        CHECK(got.log_rotate_days == 3);

        flash[copy][40] ^= 1;
        CHECK_EQ(boot(NULL), SETREC_OK);
        CHECK(setstore_repair(&s, buf) && !s.stuck && !s.info.unequal);
        CHECK(!memcmp(flash[0], flash[1], SETREC_SECTOR));
        flash[0][40] ^= 1;
        flash[1][40] ^= 1;
        CHECK_EQ(setstore_check(&s, NULL, buf), SETREC_DAMAGED);
        CHECK_EQ(s.status, SETREC_OK);
    }
    setup();
    CHECK_EQ(boot(NULL), SETREC_NEVER);
    bad = 1;                                                    // the copy written second
    CHECK_EQ(save(&how), SETREC_SAVED_ONE);
    CHECK(!s.stuck && s.info.unequal);
    CHECK(!setstore_erase(&s) || flash[1][0] == 0xff);
    // Sealing that fails says nothing about a sector.
    setup();
    CHECK_EQ(boot(NULL), SETREC_NEVER);
    CHECK_EQ(save(&how), SETREC_SAVED);
    have_random = false;
    CHECK_EQ(save(&how), SETREC_NOT_SEALED);
    CHECK(!s.stuck);
}

// An erase that failed left an unsealed copy whole: not gone, though this build takes none of those.
TEST(an_unsealed_copy_is_whole_everywhere) {
    setrec_store_t none = store;
    none.plain = false;
    for (unsigned c = 0; c < 2; c++) {
        setup();
        CHECK(settab_encode(&settings_system_table, &cfg, false, list, sizeof(list), &len));
        CHECK(setrec_plain(SETREC_SYSTEM, list, len, &how, flash[c]) > 0);
        setstore_t one = SETSTORE(&none, &settings_system_table);
        CHECK_EQ(setstore_load(&one, &got, NULL, buf), SETREC_DAMAGED);
        CHECK(!setstore_gone(&one, buf) && one.status == SETREC_DAMAGED);
        flash[c][0] ^= 1;
        CHECK(setstore_gone(&one, buf));
    }
}

TEST_MAIN(RUN(an_unsealed_copy_is_whole_everywhere); RUN(saved_and_loaded); RUN(a_provisioned_record); RUN(harmless_fields_stay);
          RUN(newer_or_damaged_inside); RUN(nothing_is_written);
          RUN(a_sector_goes_bad);)
