// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/config.c built as -DSOS_TEST_CONFIG_SCHEMA_BUMP=ON test images build it (#372): it
// reads and writes schema 14 / min_schema 14, so normal images keep its records as a newer
// firmware's (tests/test_config.c covers that side with made-up schema 14 records). Kept as its
// own suite so the option can't rot unnoticed.

#include <string.h>

#include "core/config.h"
#include "core/config_priv.h"
#include "test.h"

static uint8_t slots[2][CONFIG_SLOT_SIZE];

static const uint8_t *rd(void *ctx, unsigned slot) {
    (void)ctx;
    return slots[slot];
}

static bool wr(void *ctx, unsigned slot, const void *data, size_t len) {
    (void)ctx;
    memset(slots[slot], 0xff, CONFIG_SLOT_SIZE);
    memcpy(slots[slot], data, len);
    return true;
}

static const config_store_t store = { rd, wr, NULL, NULL, false, NULL, NULL };

static uint16_t rd16(unsigned slot, size_t at) {
    uint16_t v;
    memcpy(&v, slots[slot] + at, 2);
    return v;
}

static void sample(sos_config_t *c) {
    config_defaults(c);
    strcpy(c->wifi[0].ssid, "HomeNet");
    strcpy(c->wifi[0].password, "correct horse");
    strcpy(c->hostname, "pico");
}

// A record as a normal image writes it: the same fields, format 3 header with this schema and
// min_schema (offsets as in tests/test_config.c). Schema 12 is the last one before users (its
// keys, tag 5, are not written here); 13 is what a normal image writes now.
static void put_record(unsigned slot, const sos_config_t *c, uint32_t seq, uint16_t schema,
                       uint16_t min) {
    static uint8_t rec[CONFIG_SLOT_SIZE];
    memset(rec, 0xff, sizeof(rec));
    size_t len = config_tlv_encode(c, false, rec + 36, sizeof(rec) - 36);
    CHECK(len != SIZE_MAX);
    uint32_t magic = 0x43534f53u, stored = (uint32_t)len, crc;
    uint16_t format = 3, flags = 0;
    memcpy(rec, &magic, 4);
    memcpy(rec + 4, &format, 2);
    memcpy(rec + 6, &flags, 2);
    memcpy(rec + 8, &seq, 4);
    memcpy(rec + 12, &schema, 2);
    memcpy(rec + 14, &min, 2);
    memcpy(rec + 16, &stored, 4);
    memset(rec + 20, 0, 12);
    crc = config_crc_update(config_crc_update(0, rec, 32), rec + 36, len);
    memcpy(rec + 32, &crc, 4);
    memcpy(slots[slot], rec, sizeof(rec));
}

TEST(bump_writes_schema_14) {
    CHECK_EQ(CONFIG_SCHEMA, 14);
    CHECK_EQ(CONFIG_SCHEMA_MIN_WRITE, 14);
    sos_config_t a, b;
    memset(slots, 0xff, sizeof(slots));
    sample(&a);
    CHECK(config_save(&store, &a));
    CHECK_EQ(rd16(0, 12), 14);                      // schema
    CHECK_EQ(rd16(0, 14), 14);                      // min_schema: normal images can't use it
    CHECK(config_load(&store, &b, NULL));           // its own records: loaded
    CHECK(!strcmp(b.wifi[0].ssid, "HomeNet"));
    CHECK(!config_needs_upgrade(&store));
}

// A normal image's schema 13 record (users and keys) loads (the 13 -> 14 step changes nothing),
// needs saving again, and is then written as 14: two saves put both slots in the guard state for
// normal images. Its users and keys come through.
TEST(bump_migrates_a_normal_record) {
    sos_config_t a, b;
    memset(slots, 0xff, sizeof(slots));
    sample(&a);
    CHECK(config_user_add(&a, "alice", NULL) == NULL);
    put_record(0, &a, 5, 13, 13);
    config_slot_info_t info;
    config_slot_info(&store, 0, &info);
    CHECK_EQ(info.kind, CONFIG_SLOT_PLAIN);
    CHECK(config_needs_upgrade(&store));
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.hostname, "pico"));
    CHECK_EQ(b.user_count, 1);
    CHECK(config_save(&store, &b));                 // slot 1
    CHECK(config_save(&store, &b));                 // slot 0
    CHECK_EQ(rd16(0, 12), 14);
    CHECK_EQ(rd16(1, 12), 14);
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.users[0].name, "alice"));
}

// A schema 12 record goes through both steps: the 12 -> 13 one (no keys, nothing else) and this
// image's.
TEST(bump_migrates_schema_12) {
    sos_config_t a, b;
    memset(slots, 0xff, sizeof(slots));
    sample(&a);
    put_record(0, &a, 5, 12, 11);
    CHECK(config_needs_upgrade(&store));
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "HomeNet"));
    CHECK_EQ(b.key_count, 0);
}

TEST_MAIN(
    RUN(bump_writes_schema_14);
    RUN(bump_migrates_a_normal_record);
    RUN(bump_migrates_schema_12);
)
