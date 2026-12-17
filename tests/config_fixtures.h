// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The configuration record fixtures in tests/data/config/ (tools/make-config-fixtures.py): one
// record for each payload length a release has written, plain and sealed. This header loads
// one into a slot image and checks a loaded configuration against the values the generator
// wrote (keep the two in step). docs/design/config-format.md §3.5, #351 stage 0.
//
// Needs CONFIG_FIXTURES_DIR (tests/data/config) and test.h. Header-only: tests/test_config.c
// uses the plain records, tests/test_seal.c the sealed ones.

#ifndef SOS_CONFIG_FIXTURES_H
#define SOS_CONFIG_FIXTURES_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/config.h"
#include "core/config_priv.h"
#include "test.h"

// The raw layout firmware up to schema 10 stored (formats 1/2, and format 3 schema 10). SOS no
// longer reads it (stage 5 of #351); the tests keep this frozen copy to build such records and
// check that they are refused.
#define CONFIG_RAW_SSID_MAX 32
#define CONFIG_RAW_USER_MAX 32
// A trusted key as that layout held it, before keys were listed for users.
typedef struct {
    uint16_t len;
    uint8_t blob[CONFIG_KEY_BLOB_MAX];
    char comment[CONFIG_KEY_COMMENT_MAX + 1];
} config_raw_key_t;
_Static_assert(sizeof(config_raw_key_t) == 172, "schema 10's key entry is frozen");

typedef struct {
    char wifi_ssid[CONFIG_RAW_SSID_MAX + 1];
    char wifi_password[CONFIG_PASSWORD_MAX + 1];
    char hostname[CONFIG_HOSTNAME_MAX + 1];
    char ssh_user[CONFIG_RAW_USER_MAX + 1];         // retired (schema 12): read, never used
    uint8_t key_count;
    config_raw_key_t keys[CONFIG_MAX_KEYS];
    uint16_t ntp_sync_hours;
    char ntp_server[CONFIG_NTP_SERVER_MAX + 1];
    uint8_t certs_hash[CONFIG_CERTS_HASH_LEN];
    uint8_t wifi_powersave;
    int8_t rtc_offset;                              // a former padding byte
    char wifi_country[4];
    uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN];
    uint32_t console_iterations;
    uint8_t console_salt[CONFIG_CONSOLE_SALT_LEN];
    uint8_t console_verifier[CONFIG_CONSOLE_VERIFIER_LEN];
    char console_password[CONFIG_CONSOLE_PW_MAX + 1];
    uint8_t glitch_detector;                        // a former padding byte
    int16_t temp_offset;                            // two former padding bytes
    config_wifi_net_t wifi_extra[CONFIG_WIFI_EXTRA];
    uint16_t log_rotate_days;
    uint16_t log_rotate_minute;
    char tz_name[CONFIG_TZ_NAME_MAX + 1];
    char tz_rule[CONFIG_TZ_RULE_MAX + 1];
} config_raw_t;

#define CONFIG_RAW_LENGTH sizeof(config_raw_t)
_Static_assert(sizeof(config_raw_t) == 2292, "schema 10 is frozen");
_Static_assert(offsetof(config_raw_t, ntp_sync_hours) == 1540 &&
               offsetof(config_raw_t, certs_hash) == 1606 &&
               offsetof(config_raw_t, wifi_powersave) == 1638 &&
               offsetof(config_raw_t, wifi_country) == 1640 &&
               offsetof(config_raw_t, owner_secret) == 1644 &&
               offsetof(config_raw_t, console_iterations) == 1676 &&
               offsetof(config_raw_t, glitch_detector) == 1793 &&
               offsetof(config_raw_t, temp_offset) == 1794 &&
               offsetof(config_raw_t, wifi_extra) == 1796 &&
               offsetof(config_raw_t, log_rotate_days) == 2184 &&
               offsetof(config_raw_t, tz_name) == 2188,
               "the raw layout is frozen (the legacy lengths end at these fields)");
_Static_assert(CONFIG_RAW_SSID_MAX == CONFIG_SSID_MAX, "a network's SSID kept its size");


// The payload lengths, oldest first, as the files are numbered (v01 ... v10).
static const uint16_t fixture_lengths[] = {
    1540, 1606, 1638, 1640, 1644, 1676, 1796, 2184, 2188, 2292,
};
#define FIXTURE_COUNT (sizeof(fixture_lengths) / sizeof(fixture_lengths[0]))

// Fill `slot` (CONFIG_SLOT_SIZE bytes) with the fixture file `name` (a legacy record of
// `length` configuration bytes) at its start and erased flash (0xff) after it. False if the
// file is missing or isn't that record's size.
static bool fixture_load_file(const char *name, uint16_t length, bool sealed, uint8_t *slot) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", CONFIG_FIXTURES_DIR, name);
    memset(slot, 0xff, CONFIG_SLOT_SIZE);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "missing fixture %s\n", path);
        return false;
    }
    size_t n = fread(slot, 1, CONFIG_SLOT_SIZE, f);
    bool more = fgetc(f) != EOF;
    fclose(f);
    size_t want = 16 + (size_t)length + (sealed ? 28 : 0);
    if (more || n != want) {
        fprintf(stderr, "fixture %s: %zu bytes, expected %zu\n", path, n, want);
        return false;
    }
    return true;
}

// A format 3 fixture (f3-*.bin) into `slot`, erased flash after it. Its length, or 0 if the
// file is missing or too big.
static size_t fixture_load_f3(const char *name, uint8_t *slot) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", CONFIG_FIXTURES_DIR, name);
    memset(slot, 0xff, CONFIG_SLOT_SIZE);
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "missing fixture %s\n", path);
        return 0;
    }
    size_t n = fread(slot, 1, CONFIG_SLOT_SIZE, f);
    bool more = fgetc(f) != EOF;
    fclose(f);
    return more ? 0 : n;
}

// A schema 11 payload without the fields of one tag (stage 3 retired tag 4, the SSH user name):
// the same bytes otherwise, in the same order. Its length.
static size_t fixture_tlv_without(const uint8_t *in, size_t len, uint16_t tag, uint8_t *out) {
    size_t n = 0;
    for (size_t at = 0; at + 4 <= len;) {
        uint16_t t = (uint16_t)(in[at] | in[at + 1] << 8);
        size_t l = (size_t)(in[at + 2] | in[at + 3] << 8);
        if (t != tag) {
            memcpy(out + n, in + at, 4 + l);
            n += 4 + l;
        }
        at += 4 + l;
    }
    return n;
}

// Fixture `index` (0-based: v01 ... v10), plain or sealed, as fixture_load_file().
static bool fixture_load(unsigned index, bool sealed, uint8_t *slot) {
    char name[64];
    snprintf(name, sizeof(name), "%s-v%02u-%u.bin", sealed ? "sealed" : "plain", index + 1,
             (unsigned)fixture_lengths[index]);
    return fixture_load_file(name, fixture_lengths[index], sealed, slot);
}

// Does a record of `length` bytes hold all of the field at [offset, offset + size)?
static bool fixture_has(uint16_t length, size_t offset, size_t size) {
    return length >= offset + size;
}
#define FIXTURE_HAS(length, field) \
    fixture_has(length, offsetof(config_raw_t, field), sizeof(((config_raw_t *)0)->field))

static void fixture_check_bytes(const uint8_t *p, size_t len, uint8_t first, bool present) {
    for (size_t i = 0; i < len; i++)
        CHECK_EQ(p[i], present ? (uint8_t)(first + i) : 0);
}

static bool fixture_zero(const void *p, size_t len) {
    const uint8_t *b = p;
    for (size_t i = 0; i < len; i++)
        if (b[i])
            return false;
    return true;
}

// The two keys the generator sets, the first parsed from its line (by index, 0 or 1).
static void fixture_key(unsigned index, config_key_t *k) {
    if (index == 0)
        CHECK(config_key_parse("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0F"
                               "yWLOgTLqQt+x alice@laptop", k) == NULL);
    else
        CHECK(config_key_parse("ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYA"
                               "AABBBBJYwefdIfYjG5Vfsih2eq16zeCC4jakEGQKVYqHlpaPeH1gxQ8yWgi4r8BeoggJ"
                               "ql5W6m/HevYH2MLYXoo94v8= bob@desk", k) == NULL);
}

// The schema 13 fixtures' users and keys (tools/make-config-fixtures.py): alice (1000) and bob
// (1001), next uid 1002; the first key listed for root and alice, the second for bob.
static void fixture_check_users13(const sos_config_t *c) {
    CHECK_EQ(c->user_count, 2);
    CHECK_EQ(c->users[0].uid, 1000);
    CHECK(!strcmp(c->users[0].name, "alice"));
    CHECK_EQ(c->users[1].uid, 1001);
    CHECK(!strcmp(c->users[1].name, "bob"));
    CHECK(fixture_zero(&c->users[2], sizeof(c->users) - 2 * sizeof(c->users[0])));
    CHECK_EQ(c->next_uid, 1002);
    CHECK_EQ(c->key_count, 2);
    config_key_t k;
    for (unsigned i = 0; i < 2; i++) {
        fixture_key(i, &k);
        CHECK_EQ(c->keys[i].len, k.len);
        CHECK_MEM(c->keys[i].blob, k.blob, k.len);
        CHECK(!strcmp(c->keys[i].comment, k.comment));
    }
    CHECK_EQ(c->keys[0].uid_count, 2);
    CHECK_EQ(c->keys[0].uids[0], 0);
    CHECK_EQ(c->keys[0].uids[1], 1000);
    CHECK_EQ(c->keys[1].uid_count, 1);
    CHECK_EQ(c->keys[1].uids[0], 1001);
    CHECK(fixture_zero(&c->keys[2], sizeof(c->keys) - 2 * sizeof(c->keys[0])));
}

// Every fixture but the schema 13 one predates users, or is a newer firmware's with the old
// keys (tag 5): those keys had no users, so they are gone (docs/design/users.md §4.4).
static void fixture_check_keyless(const sos_config_t *c) {
    CHECK_EQ(c->key_count, 0);
    CHECK(fixture_zero(c->keys, sizeof(c->keys)));
    CHECK_EQ(c->user_count, 0);
    CHECK(fixture_zero(c->users, sizeof(c->users)));
    CHECK_EQ(c->next_uid, 0);
}

// The configuration fixture (length, sealed) loads to: every field the record holds as the
// generator set it, every later field at its default; sealed-only fields only in a sealed
// record, console_password only in a plain one. Not the users and keys (above).
static void fixture_check_config(const sos_config_t *c, uint16_t length, bool sealed) {
    CHECK(!strcmp(c->wifi[0].ssid, "fixture-net"));
    CHECK(!strcmp(c->wifi[0].password, "correct horse"));
    CHECK(!strcmp(c->hostname, "fixture"));
    bool has = FIXTURE_HAS(length, ntp_sync_hours);
    CHECK_EQ(c->ntp_sync_hours, has ? 24 : 0);
    has = FIXTURE_HAS(length, ntp_server);
    CHECK(!strcmp(c->ntp_server, has ? "nts.example.org" : ""));
    fixture_check_bytes(c->certs_hash, sizeof(c->certs_hash), 0x40,
                        FIXTURE_HAS(length, certs_hash));
    CHECK_EQ(c->wifi_powersave, FIXTURE_HAS(length, wifi_powersave) ? 1 : 0);
    CHECK_EQ(c->rtc_offset, FIXTURE_HAS(length, rtc_offset) ? -5 : 0);
    CHECK(!strcmp(c->wifi_country, FIXTURE_HAS(length, wifi_country) ? "ES" : ""));

    has = sealed && FIXTURE_HAS(length, owner_secret);
    fixture_check_bytes(c->owner_secret, sizeof(c->owner_secret), 0x80, has);
    has = sealed && FIXTURE_HAS(length, console_verifier);
    CHECK_EQ(c->console_iterations, has ? 5000 : 0);
    fixture_check_bytes(c->console_salt, sizeof(c->console_salt), 0xc0, has);
    fixture_check_bytes(c->console_verifier, sizeof(c->console_verifier), 0xd0, has);
    has = !sealed && FIXTURE_HAS(length, console_password);
    CHECK(!strcmp(c->console_password, has ? "provision-pw" : ""));

    CHECK_EQ(c->glitch_detector, FIXTURE_HAS(length, glitch_detector) ? 6 : 0);
    CHECK_EQ(c->temp_offset, FIXTURE_HAS(length, temp_offset) ? -23 : 0);

    has = FIXTURE_HAS(length, wifi_extra);
    CHECK_EQ(config_wifi_count(c), has ? 3 : 1);
    CHECK(!strcmp(c->wifi[1].ssid, has ? "second-net" : ""));
    CHECK(!strcmp(c->wifi[1].password, ""));
    CHECK(!strcmp(c->wifi[2].ssid, has ? "third-net" : ""));
    CHECK(!strcmp(c->wifi[2].password, has ? "another passphrase" : ""));
    CHECK(fixture_zero(&c->wifi[3], 2 * sizeof(c->wifi[1])));

    has = FIXTURE_HAS(length, log_rotate_minute);
    CHECK_EQ(c->log_rotate_days, has ? 3 : 0);
    CHECK_EQ(c->log_rotate_minute, has ? 90 : 0);
    has = FIXTURE_HAS(length, tz_rule);
    CHECK(!strcmp(c->tz_name, has ? "Europe/Madrid" : ""));
    CHECK(!strcmp(c->tz_rule, has ? "CET-1CEST,M3.5.0,M10.5.0/3" : ""));
}

#endif
