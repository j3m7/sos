// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/core/config.c: A/B record storage, validation, key parsing and the key list.

#include <stdint.h>

#include "core/config.h"
#include "core/pins.h"
#include "core/config_priv.h"
#include "config_fixtures.h"
#include "test.h"

// Public keys generated with ssh-keygen for these tests (no private parts anywhere).
#define ED25519_LINE "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0FyWLOgTLqQt+x alice@laptop"
#define ECDSA_LINE   "ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBBJYwefdIfYjG5Vfsih2eq16zeCC4jakEGQKVYqHlpaPeH1gxQ8yWgi4r8BeoggJql5W6m/HevYH2MLYXoo94v8= bob@desk"
#define RSA_LINE     "ssh-rsa AAAAB3NzaC1yc2EAAAADAQABAAABAQDV rsa@x"

// --- fake flash: two sectors, erase sets 0xff ---------------------------------------------------

typedef struct {
    uint8_t slot[2][CONFIG_SLOT_SIZE];
    int writes;
    bool fail;              // write() reports failure without touching flash
    size_t tear_after;      // if non-zero, the next write stops after this many bytes (power cut)
    int cut_after;          // if non-zero, writes after this many fail: the power is gone
} fake_flash_t;

static const uint8_t *flash_read(void *ctx, unsigned slot) {
    return ((fake_flash_t *)ctx)->slot[slot];
}

static bool flash_write(void *ctx, unsigned slot, const void *data, size_t len) {
    fake_flash_t *f = ctx;
    CHECK(slot < 2 && len <= CONFIG_SLOT_SIZE);
    if (f->fail || (f->cut_after && f->writes >= f->cut_after))
        return false;
    f->writes++;
    memset(f->slot[slot], 0xff, CONFIG_SLOT_SIZE);
    if (f->tear_after) {
        memcpy(f->slot[slot], data, f->tear_after < len ? f->tear_after : len);
        f->tear_after = 0;
        return true;                            // the writer never learns it was cut short
    }
    memcpy(f->slot[slot], data, len);
    return true;
}

static fake_flash_t flash;
static config_store_t store = { flash_read, flash_write, &flash, NULL, false, NULL, NULL };

static void blank_flash(void) {
    memset(&flash, 0, sizeof(flash));
    memset(flash.slot, 0xff, sizeof(flash.slot));
}

// Record layouts (docs/design/config-format.md), written out here so the tests check them:
//   format 3 (what config_save writes): magic(4) format(2)=3 flags(2) seq(4) schema(2)
//     min_schema(2) payload_len(4) writer(8) saved_at(4) crc(4), payload at 36; the CRC covers
//     the header up to crc (32 bytes, also a sealed payload's associated data) and payload_len
//     bytes.
//   legacy (older firmware, config_legacy.c): magic(4) version(2)=1|2 length(2) seq(4) crc(4),
//     payload at 16; the CRC covers 12 header bytes and `length` bytes (+ the seal's overhead).
// The sequence number is at offset 8 in both.
#define F3_HEADER 36
#define F3_AAD 32
#define LEGACY_HEADER 16

static uint16_t rd16(unsigned slot, size_t at) {
    uint16_t v;
    memcpy(&v, flash.slot[slot] + at, 2);
    return v;
}
static uint32_t rd32(unsigned slot, size_t at) {
    uint32_t v;
    memcpy(&v, flash.slot[slot] + at, 4);
    return v;
}

// Recompute the CRC of the record in `slot` after a test patched it, in either format.
static void fix_crc(unsigned slot) {
    static uint8_t crc_input[CONFIG_SLOT_SIZE];
    uint8_t *r = flash.slot[slot];
    if (rd16(slot, 4) == 3) {
        uint32_t stored = rd32(slot, 16);
        CHECK(F3_HEADER + (size_t)stored <= CONFIG_SLOT_SIZE);
        memcpy(crc_input, r, F3_AAD);
        memcpy(crc_input + F3_AAD, r + F3_HEADER, stored);
        uint32_t crc = config_crc32(crc_input, F3_AAD + (size_t)stored);
        memcpy(r + F3_AAD, &crc, 4);
        return;
    }
    size_t stored = (size_t)rd16(slot, 6) + (rd16(slot, 4) == 2 ? (size_t)SEALER_OVERHEAD : 0);
    CHECK(LEGACY_HEADER + stored <= CONFIG_SLOT_SIZE);
    memcpy(crc_input, r, 12);
    memcpy(crc_input + 12, r + LEGACY_HEADER, stored);
    uint32_t crc = config_crc32(crc_input, 12 + stored);
    memcpy(r + 12, &crc, 4);
}


// The configuration in the format 3 record config_save() just wrote in `slot` (through `st`),
// decoded as it is stored: no range checks, no repairs.
static void decode_saved(const config_store_t *st, unsigned slot, sos_config_t *c) {
    static uint8_t plain[CONFIG_SLOT_SIZE];
    uint8_t *r = flash.slot[slot];
    CHECK(rd16(slot, 4) == 3);
    bool sealed = rd16(slot, 6) & 1;
    uint32_t stored = rd32(slot, 16);
    const uint8_t *payload = r + F3_HEADER;
    size_t len = stored;
    if (sealed) {
        CHECK(st->sealer->open(st->sealer->ctx, r, F3_AAD, r + F3_HEADER, stored, plain));
        payload = plain;
        len = stored - SEALER_OVERHEAD;
    }
    memset(c, 0, sizeof(*c));
    unsigned repaired = 0;
    CHECK(rd16(slot, 12) >= 11);                    // what config_save() writes: fields
    CHECK_EQ(config_tlv_decode(payload, len, sealed, c, &repaired, NULL), CONFIG_TLV_OK);
}

// Write *c into `slot` as a raw record: legacy (format 1/2, `length` bytes) or format 3 schema
// 10 (stage 1: length 2292), plain or sealed through st's sealer, with sequence number seq and
// erased flash after it. The bytes are taken as they are (nothing stripped), so a test can put
// what a record shouldn't carry in one.
// The raw layout of a configuration (config_from_raw's inverse, for building old records): the
// first network and the others back in their old places, the retired user name "admin".
static void raw_from_cfg(const sos_config_t *c, config_raw_t *r) {
    memset(r, 0, sizeof(*r));
    memcpy(r->wifi_ssid, c->wifi[0].ssid, sizeof(r->wifi_ssid));
    memcpy(r->wifi_password, c->wifi[0].password, sizeof(r->wifi_password));
    memcpy(r->wifi_extra, &c->wifi[1], sizeof(r->wifi_extra));
    memcpy(r->hostname, c->hostname, sizeof(r->hostname));
    strcpy(r->ssh_user, "admin");
    r->key_count = c->key_count;
    for (unsigned i = 0; i < CONFIG_MAX_KEYS; i++) {
        r->keys[i].len = c->keys[i].len;
        memcpy(r->keys[i].blob, c->keys[i].blob, sizeof(r->keys[i].blob));
        memcpy(r->keys[i].comment, c->keys[i].comment, sizeof(r->keys[i].comment));
    }
    r->ntp_sync_hours = c->ntp_sync_hours;
    memcpy(r->ntp_server, c->ntp_server, sizeof(r->ntp_server));
    memcpy(r->certs_hash, c->certs_hash, sizeof(r->certs_hash));
    r->wifi_powersave = c->wifi_powersave;
    r->rtc_offset = c->rtc_offset;
    memcpy(r->wifi_country, c->wifi_country, sizeof(r->wifi_country));
    memcpy(r->owner_secret, c->owner_secret, sizeof(r->owner_secret));
    r->console_iterations = c->console_iterations;
    memcpy(r->console_salt, c->console_salt, sizeof(r->console_salt));
    memcpy(r->console_verifier, c->console_verifier, sizeof(r->console_verifier));
    memcpy(r->console_password, c->console_password, sizeof(r->console_password));
    r->glitch_detector = c->glitch_detector;
    r->temp_offset = c->temp_offset;
    r->log_rotate_days = c->log_rotate_days;
    r->log_rotate_minute = c->log_rotate_minute;
    memcpy(r->tz_name, c->tz_name, sizeof(r->tz_name));
    memcpy(r->tz_rule, c->tz_rule, sizeof(r->tz_rule));
}

static void put_raw(const config_store_t *st, unsigned slot, const sos_config_t *cfg, bool legacy,
                    uint16_t length, bool sealed, uint32_t seq) {
    static uint8_t rec[CONFIG_SLOT_SIZE];
    static config_raw_t raw;
    raw_from_cfg(cfg, &raw);
    const config_raw_t *c = &raw;
    memset(rec, 0xff, sizeof(rec));
    uint32_t magic = 0x43534f53u;
    memcpy(rec, &magic, 4);
    memcpy(rec + 8, &seq, 4);
    size_t hlen = legacy ? LEGACY_HEADER : F3_HEADER, aad = legacy ? 12 : F3_AAD;
    if (legacy) {
        uint16_t version = sealed ? 2 : 1;
        memcpy(rec + 4, &version, 2);
        memcpy(rec + 6, &length, 2);
    } else {
        uint16_t format = 3, flags = sealed ? 1 : 0, schema = 10;
        uint32_t stored = (uint32_t)length + (sealed ? SEALER_OVERHEAD : 0);
        memcpy(rec + 4, &format, 2);
        memcpy(rec + 6, &flags, 2);
        memcpy(rec + 12, &schema, 2);
        memcpy(rec + 14, &schema, 2);
        memcpy(rec + 16, &stored, 4);
        memset(rec + 20, 0, 12);                // writer, saved_at
    }
    if (sealed)
        CHECK(st->sealer->seal(st->sealer->ctx, rec, aad, (const uint8_t *)c, length, rec + hlen));
    else
        memcpy(rec + hlen, c, length);
    memcpy(flash.slot[slot], rec, sizeof(rec));
    fix_crc(slot);
}

// Turn the record config_save() just wrote in `slot` into the legacy record older firmware
// would have written: the first `length` bytes of the same configuration, the same sequence
// number, sealed again if it was sealed.
static void to_legacy(const config_store_t *st, unsigned slot, uint16_t length) {
    static sos_config_t c;
    decode_saved(st, slot, &c);
    put_raw(st, slot, &c, true, length, rd16(slot, 6) & 1, rd32(slot, 8));
}

// ... or into the record stage 1 firmware would have written: format 3, schema 10, the raw
// struct. Its contents are checked as a whole (config_contents_valid), as legacy ones are.
// Make the record config_save() just wrote in `slot` a schema 11 one (as stage 2 firmware wrote
// it): the same fields (stage 2 wrote tag 4 too, which is ignored), schema 11 / min_schema 11.
// A sealed record's header is its associated data, so it is sealed again.
static void as_schema11(const config_store_t *st, unsigned slot) {
    static uint8_t plain[CONFIG_SLOT_SIZE];
    uint8_t *r = flash.slot[slot];
    bool sealed = rd16(slot, 6) & 1;
    uint32_t stored = rd32(slot, 16);
    size_t len = sealed ? stored - SEALER_OVERHEAD : stored;
    if (sealed)
        CHECK(st->sealer->open(st->sealer->ctx, r, F3_AAD, r + F3_HEADER, stored, plain));
    uint16_t eleven = 11;
    memcpy(r + 12, &eleven, 2);
    memcpy(r + 14, &eleven, 2);
    if (sealed)
        CHECK(st->sealer->seal(st->sealer->ctx, r, F3_AAD, plain, len, r + F3_HEADER));
    fix_crc(slot);
}

static void to_schema10(const config_store_t *st, unsigned slot) {
    static sos_config_t c;
    decode_saved(st, slot, &c);
    put_raw(st, slot, &c, false, 2292, rd16(slot, 6) & 1, rd32(slot, 8));
}

// Payload length of records saved by the first release (before ntp_sync_hours existed).
#define V1_LENGTH 1540
// ...and by the second (before certs_hash existed).
#define V2_LENGTH 1606
// ...and by the third (before wifi_powersave existed).
#define V3_LENGTH 1638
// ...and by the fourth (before wifi_country existed).
#define V4_LENGTH 1640

// Add a key listed for root alone: what most of these tests need a trusted key to be.
static const char *key_add_root(sos_config_t *c, config_key_t *k) {
    k->uid_count = 1;
    k->uids[0] = CONFIG_UID_ROOT;
    return config_key_add(c, k);
}

static void sample(sos_config_t *c, const char *ssid) {
    config_defaults(c);
    strcpy(c->wifi[0].ssid, ssid);
    strcpy(c->wifi[0].password, "correct horse");
    strcpy(c->hostname, "pico");
    config_key_t k;
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    CHECK(key_add_root(c, &k) == NULL);
}

// --- storage ------------------------------------------------------------------------------------

TEST(blank_flash_loads_defaults) {
    sos_config_t c;
    blank_flash();
    memset(&c, 0x55, sizeof(c));
    CHECK(!config_load(&store, &c, NULL));
    CHECK(!strcmp(c.hostname, "sos"));
    CHECK_EQ(c.wifi[0].ssid[0], 0);
    CHECK_EQ(c.key_count, 0);
}

TEST(save_and_load_round_trip) {
    sos_config_t a, b;
    uint32_t seq = 0;
    blank_flash();
    sample(&a, "home");
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, &seq));
    CHECK_MEM(&b, &a, sizeof(a));
    CHECK_EQ(seq, 1);
}

// A record written without setup or mkconfig (anyone with USB access can) may hold values they
// refuse. Those fields load as their defaults, the rest as stored.
TEST(invalid_hostname_loads_as_default) {
    static const char *const bad[] = {
        "", "-pico", "pico-", "pi co", "pico.local", "pico_1", "\xc3\xa9",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        sos_config_t a, b;
        unsigned repaired = 99;
        blank_flash();
        sample(&a, "home");
        strcpy(a.hostname, bad[i]);
        CHECK(config_save(&store, &a));
        CHECK(config_load_repaired(&store, &b, NULL, &repaired));
        CHECK(!strcmp(b.hostname, "sos"));
        CHECK_EQ(repaired, CONFIG_REPAIRED_HOSTNAME);
        // Nothing else changed.
        CHECK(!strcmp(b.wifi[0].ssid, "home"));
        CHECK(!strcmp(b.wifi[0].password, "correct horse"));
        CHECK_EQ(b.key_count, 1);
        CHECK(!config_check_hostname(b.hostname));
    }
}

// Loading repairs the copy in RAM only: nothing is written to flash until something saves.
TEST(repair_is_not_written_back_by_load) {
    sos_config_t a, b;
    static uint8_t before[2][CONFIG_SLOT_SIZE];
    blank_flash();
    sample(&a, "home");
    a.hostname[0] = '\0';
    CHECK(config_save(&store, &a));
    memcpy(before, flash.slot, sizeof(before));
    int writes = flash.writes;
    unsigned repaired = 0;
    CHECK(config_load_repaired(&store, &b, NULL, &repaired));
    CHECK(repaired != 0);
    CHECK(config_load(&store, &b, NULL));
    CHECK_EQ(flash.writes, writes);                 // the store's write() was never called
    CHECK_MEM(flash.slot, before, sizeof(before));  // and flash is as it was
    CHECK(!strcmp(b.hostname, "sos"));
    // The next save is what persists it.
    CHECK(config_save(&store, &b));
    CHECK(config_load_repaired(&store, &b, NULL, &repaired));
    CHECK_EQ(repaired, 0);
}

TEST(hostname_at_the_limit_loads_as_stored) {
    sos_config_t a, b;
    unsigned repaired = 99;
    blank_flash();
    sample(&a, "home");
    memset(a.hostname, 'h', CONFIG_HOSTNAME_MAX);
    a.hostname[CONFIG_HOSTNAME_MAX] = '\0';
    CHECK(config_save(&store, &a));
    CHECK(config_load_repaired(&store, &b, NULL, &repaired));
    CHECK_EQ(repaired, 0);
    CHECK_MEM(&b, &a, sizeof(a));
}

TEST(valid_fields_are_not_reported_repaired) {
    sos_config_t a, b;
    unsigned repaired = 99;
    blank_flash();
    sample(&a, "home");
    CHECK(config_save(&store, &a));
    CHECK(config_load_repaired(&store, &b, NULL, &repaired));
    CHECK_EQ(repaired, 0);
    CHECK_MEM(&b, &a, sizeof(a));
    CHECK(config_load_repaired(&store, &b, NULL, NULL));        // *repaired is optional
}

// The all-zero configuration (the fuzzer's seed): empty hostname and SSID. It loads, with the
// hostname as its default; empty is valid for the Wi-Fi SSID, so that stays empty.
TEST(all_zero_record_loads_with_defaults) {
    sos_config_t a, b;
    unsigned repaired = 99;
    blank_flash();
    memset(&a, 0, sizeof(a));
    CHECK(config_save(&store, &a));
    CHECK(config_load_repaired(&store, &b, NULL, &repaired));
    CHECK(!strcmp(b.hostname, "sos"));
    CHECK_EQ(repaired, CONFIG_REPAIRED_HOSTNAME);
    CHECK_EQ(b.wifi[0].ssid[0], 0);
    CHECK_EQ(b.wifi[0].password[0], 0);
    CHECK_EQ(b.key_count, 0);
}


TEST(saves_alternate_slots) {
    sos_config_t a, b;
    uint32_t seq;
    blank_flash();
    sample(&a, "one");
    CHECK(config_save(&store, &a));             // seq 1 -> slot 0
    strcpy(a.wifi[0].ssid, "two");
    CHECK(config_save(&store, &a));             // seq 2 -> slot 1
    strcpy(a.wifi[0].ssid, "three");
    CHECK(config_save(&store, &a));             // seq 3 -> slot 0
    CHECK(config_load(&store, &b, &seq));
    CHECK(!strcmp(b.wifi[0].ssid, "three"));
    CHECK_EQ(seq, 3);
    CHECK_EQ(flash.writes, 3);
    CHECK(flash.slot[1][0] != 0xff);            // slot 1 still holds "two"
}

TEST(torn_write_keeps_previous_version) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "good");
    CHECK(config_save(&store, &a));
    strcpy(a.wifi[0].ssid, "interrupted");
    flash.tear_after = 100;                     // power cut mid-write
    CHECK(!config_save(&store, &a));            // read-back check notices
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "good"));
    strcpy(a.wifi[0].ssid, "retry");               // next save overwrites the torn slot again
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "retry"));
}

TEST(failed_write_keeps_previous_version) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "kept");
    CHECK(config_save(&store, &a));
    strcpy(a.wifi[0].ssid, "lost");
    flash.fail = true;
    CHECK(!config_save(&store, &a));
    flash.fail = false;
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "kept"));
}

TEST(corrupt_newest_record_falls_back) {
    sos_config_t a, b;
    uint32_t seq;
    blank_flash();
    sample(&a, "older");
    CHECK(config_save(&store, &a));             // slot 0, seq 1
    strcpy(a.wifi[0].ssid, "newer");
    CHECK(config_save(&store, &a));             // slot 1, seq 2
    flash.slot[1][F3_HEADER + 10] ^= 0x01;      // one flipped bit in the payload
    CHECK(config_load(&store, &b, &seq));
    CHECK(!strcmp(b.wifi[0].ssid, "older"));
    CHECK_EQ(seq, 1);
}

TEST(both_corrupt_loads_defaults) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    CHECK(config_save(&store, &a));
    CHECK(config_save(&store, &a));
    flash.slot[0][20] ^= 0xff;
    flash.slot[1][20] ^= 0xff;
    CHECK(!config_load(&store, &b, NULL));
    CHECK(!strcmp(b.hostname, "sos"));
}

TEST(out_of_range_contents_rejected_even_with_valid_crc) {
    // A record whose CRC matches but whose key count is impossible must not be trusted.
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    a.key_count = CONFIG_MAX_KEYS + 1;
    CHECK(!config_save(&store, &a));            // written, but doesn't validate on read-back
    CHECK(!config_load(&store, &b, NULL));
    sample(&a, "x");
    memset(a.hostname, 'h', sizeof(a.hostname));   // unterminated string
    CHECK(!config_save(&store, &a));
    CHECK(!config_load(&store, &b, NULL));
}


TEST(new_fields_round_trip) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    CHECK_EQ(a.ntp_sync_hours, 0);              // default: off
    a.ntp_sync_hours = 24;
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK_EQ(b.ntp_sync_hours, 24);
    CHECK_EQ(b.ntp_server[0], 0);               // default: the build-time server

    strcpy(a.ntp_server, "time.example.org");
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.ntp_server, "time.example.org"));

    // Out-of-range values don't validate on read-back.
    sample(&a, "x");
    a.ntp_sync_hours = CONFIG_NTP_SYNC_HOURS_MAX + 1;
    CHECK(!config_save(&store, &a));
    sample(&a, "x");
    strcpy(a.ntp_server, "bad server");
    CHECK(!config_save(&store, &a));
    sample(&a, "x");
    memset(a.ntp_server, 'n', sizeof(a.ntp_server));   // unterminated
    CHECK(!config_save(&store, &a));
}







// #610: static resolvers and a static address.
TEST(ipv4_parse) {
    uint8_t a[4];
    CHECK(config_parse_ipv4("192.168.1.5", a) && a[0] == 192 && a[1] == 168 && a[2] == 1 &&
          a[3] == 5);
    CHECK(config_parse_ipv4("0.0.0.0", a));
    CHECK(config_parse_ipv4("255.255.255.255", a) && a[3] == 255);
    CHECK(!config_parse_ipv4("256.1.1.1", a));
    CHECK(!config_parse_ipv4("1.2.3", a));
    CHECK(!config_parse_ipv4("1.2.3.4.5", a));
    CHECK(!config_parse_ipv4("1.2.3.4 ", a));
    CHECK(!config_parse_ipv4("1..2.3", a));
    CHECK(!config_parse_ipv4("01234.1.1.1", a));
    CHECK(!config_parse_ipv4("a.b.c.d", a));
    CHECK(!config_parse_ipv4("", a));
}

TEST(dns_servers_checked) {
    uint8_t s[CONFIG_DNS_SERVERS][4] = {{0}};
    CHECK(config_check_dns_servers(s) == NULL);                 // none: DHCP's
    memcpy(s[0], (uint8_t[]){9, 9, 9, 9}, 4);
    CHECK(config_check_dns_servers(s) == NULL);
    memcpy(s[1], (uint8_t[]){149, 112, 112, 112}, 4);
    CHECK(config_check_dns_servers(s) == NULL);
    memset(s[0], 0, 4);
    CHECK(config_check_dns_servers(s) != NULL);                 // second without the first
    memcpy(s[0], (uint8_t[]){127, 0, 0, 1}, 4);
    CHECK(config_check_dns_servers(s) != NULL);
    memcpy(s[0], (uint8_t[]){224, 0, 0, 251}, 4);
    CHECK(config_check_dns_servers(s) != NULL);
    memcpy(s[0], (uint8_t[]){0, 1, 2, 3}, 4);
    CHECK(config_check_dns_servers(s) != NULL);
}

TEST(static_ip_checked) {
    const uint8_t zero[4] = {0}, a[4] = {192, 168, 1, 50}, gw[4] = {192, 168, 1, 1};
    CHECK(config_check_static_ip(zero, 0, zero) == NULL);       // DHCP
    CHECK(config_check_static_ip(a, 24, gw) == NULL);
    CHECK(config_check_static_ip(a, 0, gw) != NULL);            // half-set
    CHECK(config_check_static_ip(a, 7, gw) != NULL);
    CHECK(config_check_static_ip(a, 31, gw) != NULL);
    CHECK(config_check_static_ip((uint8_t[]){192, 168, 1, 0}, 24, gw) != NULL);    // network
    CHECK(config_check_static_ip((uint8_t[]){192, 168, 1, 255}, 24, gw) != NULL);  // broadcast
    CHECK(config_check_static_ip(a, 24, (uint8_t[]){192, 168, 2, 1}) != NULL);    // outside
    CHECK(config_check_static_ip(a, 24, a) != NULL);                               // itself
    CHECK(config_check_static_ip(a, 24, zero) != NULL);
    CHECK(config_check_static_ip((uint8_t[]){127, 0, 0, 5}, 8, (uint8_t[]){127, 0, 0, 1}) != NULL);
    CHECK(config_check_static_ip((uint8_t[]){10, 1, 2, 3}, 8, (uint8_t[]){10, 0, 0, 1}) == NULL);
}

TEST(static_network_round_trips) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK_EQ(b.ip_prefix, 0);                                   // default: DHCP
    CHECK_EQ(b.dns_servers[0][0], 0);
    memcpy(a.dns_servers[0], (uint8_t[]){9, 9, 9, 9}, 4);
    memcpy(a.dns_servers[1], (uint8_t[]){149, 112, 112, 112}, 4);
    memcpy(a.ip_addr, (uint8_t[]){192, 168, 1, 50}, 4);
    a.ip_prefix = 24;
    memcpy(a.ip_gateway, (uint8_t[]){192, 168, 1, 1}, 4);
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK(!memcmp(b.dns_servers, a.dns_servers, sizeof(a.dns_servers)));
    CHECK(!memcmp(b.ip_addr, a.ip_addr, 4) && b.ip_prefix == 24 && !memcmp(b.ip_gateway,
                                                                           a.ip_gateway, 4));
    // `cron off` (#673): kept across a save and a load; on by default.
    CHECK_EQ(b.cron_off, 0);
    a.cron_off = 1;
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK_EQ(b.cron_off, 1);
    a.cron_off = 0;
    // `httpd on` (docs/design/httpd.md §8): the same, and off by default.
    CHECK_EQ(b.httpd_on, 0);
    a.httpd_on = 1;
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK(b.httpd_on == 1 && b.cron_off == 0);
    a.httpd_on = 0;
    // Invalid values aren't saved.
    a.ip_prefix = 31;
    CHECK(!config_save(&store, &a));
    a.ip_prefix = 24;
    memcpy(a.dns_servers[0], (uint8_t[]){127, 0, 0, 1}, 4);
    CHECK(!config_save(&store, &a));
}

TEST(wifi_country_checked) {
    CHECK(config_check_country("") == NULL);
    CHECK(config_check_country("US") == NULL);
    CHECK(config_check_country("us") != NULL);
    CHECK(config_check_country("U") != NULL);
    CHECK(config_check_country("USA") != NULL);
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    memcpy(a.wifi_country, "u1", 3);
    CHECK(!config_save(&store, &a));            // doesn't read back as valid
    CHECK(!config_load(&store, &b, NULL));
}

TEST(wifi_powersave_out_of_range_rejected) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    a.wifi_powersave = 2;
    CHECK(!config_save(&store, &a));            // doesn't read back as valid
    CHECK(!config_load(&store, &b, NULL));
}

TEST(sequence_wraps_around) {
    // Make slot 0 hold a valid record with seq 0xfffffffe, then save twice: the second save
    // wraps to 0, which must still count as newer than 0xffffffff.
    // Record layout: header magic(4) version(2) length(2) seq(4) crc(4), payload at offset 16;
    // the CRC covers the header up to crc and then the payload.
    sos_config_t a, b;
    uint32_t seq, big = 0xfffffffeu;
    blank_flash();
    sample(&a, "start");
    CHECK(config_save(&store, &a));
    memcpy(flash.slot[0] + 8, &big, 4);
    fix_crc(0);
    CHECK(config_load(&store, &b, &seq));
    CHECK_EQ(seq, 0xfffffffeu);
    strcpy(a.wifi[0].ssid, "max");
    CHECK(config_save(&store, &a));             // slot 1, seq 0xffffffff
    strcpy(a.wifi[0].ssid, "wrapped");
    CHECK(config_save(&store, &a));             // slot 0, seq 0
    CHECK(config_load(&store, &b, &seq));
    CHECK_EQ(seq, 0);
    CHECK(!strcmp(b.wifi[0].ssid, "wrapped"));
}

TEST(erase_resets_to_defaults) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    CHECK(config_save(&store, &a));
    CHECK(config_save(&store, &a));
    CHECK(config_erase(&store));
    CHECK(!config_load(&store, &b, NULL));
    CHECK_EQ(b.key_count, 0);
    CHECK(config_save(&store, &a));             // usable again afterwards, starting at seq 1
    uint32_t seq;
    CHECK(config_load(&store, &b, &seq));
    CHECK_EQ(seq, 1);
}

// --- validation ---------------------------------------------------------------------------------

TEST(ssid_rules) {
    CHECK(config_check_ssid("home") == NULL);
    CHECK(config_check_ssid("12345678901234567890123456789012") == NULL);    // 32
    CHECK(config_check_ssid("123456789012345678901234567890123") != NULL);   // 33
    CHECK(config_check_ssid("") != NULL);
}

TEST(password_rules) {
    CHECK(config_check_password("") == NULL);                  // open network
    CHECK(config_check_password("12345678") == NULL);
    CHECK(config_check_password("1234567") != NULL);           // too short for WPA2
    char p[65];
    memset(p, 'p', 63); p[63] = '\0';
    CHECK(config_check_password(p) == NULL);
    p[63] = 'p'; p[64] = '\0';
    CHECK(config_check_password(p) != NULL);                   // 64
    CHECK(config_check_password("abcdefg\x01") != NULL);       // control character
}

TEST(hostname_rules) {
    CHECK(config_check_hostname("sos") == NULL);
    CHECK(config_check_hostname("pico-2w") == NULL);
    CHECK(config_check_hostname("-pico") != NULL);
    CHECK(config_check_hostname("pico-") != NULL);
    CHECK(config_check_hostname("pi co") != NULL);
    CHECK(config_check_hostname("pico.local") != NULL);
    CHECK(config_check_hostname("") != NULL);
}

TEST(ntp_server_rules) {
    CHECK(config_check_ntp_server("pool.ntp.org") == NULL);
    CHECK(config_check_ntp_server("time-a.example") == NULL);
    CHECK(config_check_ntp_server("192.168.1.1") == NULL);
    CHECK(config_check_ntp_server("ntp") == NULL);
    CHECK(config_check_ntp_server("") != NULL);
    CHECK(config_check_ntp_server(".pool.ntp.org") != NULL);
    CHECK(config_check_ntp_server("pool.ntp.org.") != NULL);
    CHECK(config_check_ntp_server("pool..ntp.org") != NULL);
    CHECK(config_check_ntp_server("pool ntp.org") != NULL);
    CHECK(config_check_ntp_server("pool.ntp.org:123") != NULL);
    char longest[CONFIG_NTP_SERVER_MAX + 2];
    memset(longest, 'a', CONFIG_NTP_SERVER_MAX);
    longest[CONFIG_NTP_SERVER_MAX] = '\0';
    CHECK(config_check_ntp_server(longest) == NULL);
    longest[CONFIG_NTP_SERVER_MAX] = 'a';
    longest[CONFIG_NTP_SERVER_MAX + 1] = '\0';
    CHECK(config_check_ntp_server(longest) != NULL);
}

// --- base64 -------------------------------------------------------------------------------------

TEST(base64_known_values) {
    uint8_t out[16];
    CHECK_EQ(config_base64_decode("", 0, out, sizeof(out)), 0);
    CHECK_EQ(config_base64_decode("Zg==", 4, out, sizeof(out)), 1);
    CHECK_MEM(out, "f", 1);
    CHECK_EQ(config_base64_decode("Zm8=", 4, out, sizeof(out)), 2);
    CHECK_MEM(out, "fo", 2);
    CHECK_EQ(config_base64_decode("Zm9vYmFy", 8, out, sizeof(out)), 6);
    CHECK_MEM(out, "foobar", 6);
    CHECK_EQ(config_base64_decode("+/+/", 4, out, sizeof(out)), 3);
    CHECK_MEM(out, "\xfb\xff\xbf", 3);
}

TEST(base64_rejects_malformed) {
    uint8_t out[16];
    CHECK_EQ(config_base64_decode("Zm9", 3, out, sizeof(out)), -1);         // not a multiple of 4
    CHECK_EQ(config_base64_decode("Zm9v!mFy", 8, out, sizeof(out)), -1);    // bad character
    CHECK_EQ(config_base64_decode("Zg==Zm9v", 8, out, sizeof(out)), -1);    // padding mid-way
    CHECK_EQ(config_base64_decode("Z===", 4, out, sizeof(out)), -1);        // too much padding
    CHECK_EQ(config_base64_decode("Zm=v", 4, out, sizeof(out)), -1);        // data after '='
    CHECK_EQ(config_base64_decode("Zm9vYmFy", 8, out, 5), -1);              // doesn't fit
}

// --- keys ---------------------------------------------------------------------------------------

TEST(parse_ed25519) {
    config_key_t k;
    char type[32];
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    CHECK_EQ(k.len, 51);
    CHECK(!strcmp(k.comment, "alice@laptop"));
    CHECK(!strcmp(config_key_type(&k, type, sizeof(type)), "ssh-ed25519"));
}

TEST(parse_ecdsa) {
    config_key_t k;
    char type[32];
    CHECK(config_key_parse(ECDSA_LINE, &k) == NULL);
    CHECK_EQ(k.len, 104);
    CHECK(!strcmp(k.comment, "bob@desk"));
    CHECK(!strcmp(config_key_type(&k, type, sizeof(type)), "ecdsa-sha2-nistp256"));
}

TEST(parse_without_comment_and_with_extra_spaces) {
    config_key_t k;
    CHECK(config_key_parse("  ssh-ed25519   AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0FyWLOgTLqQt+x  ", &k) == NULL);
    CHECK_EQ(k.len, 51);
    CHECK_EQ(k.comment[0], 0);
    CHECK(config_key_parse(ED25519_LINE "\r\n", &k) == NULL);
    CHECK(!strcmp(k.comment, "alice@laptop"));
}

// Minimal base64 encoder, to build crafted key lines.
static void b64_encode(const uint8_t *in, size_t n, char *out) {
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
        *out++ = a[v >> 18 & 63];
        *out++ = a[v >> 12 & 63];
        *out++ = i + 1 < n ? a[v >> 6 & 63] : '=';
        *out++ = i + 2 < n ? a[v & 63] : '=';
    }
    *out = '\0';
}

TEST(parse_rejects_mismatched_embedded_type) {
    // A blob of exactly the ed25519 length whose embedded type name differs ("ssh-ed25518").
    config_key_t k;
    char line[200] = "ssh-ed25519 ";
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    k.blob[4 + 10] = '8';
    b64_encode(k.blob, k.len, line + strlen(line));
    CHECK(config_key_parse(line, &k) != NULL);
}

TEST(long_comment_is_truncated) {
    config_key_t k;
    CHECK(config_key_parse(ED25519_LINE " with a very long description that goes on and on", &k) == NULL);
    CHECK_EQ(strlen(k.comment), CONFIG_KEY_COMMENT_MAX);
}

TEST(parse_rejects_bad_keys) {
    config_key_t k;
    CHECK(config_key_parse(RSA_LINE, &k) != NULL);                          // unsupported type
    CHECK(config_key_parse("ssh-ed25519", &k) != NULL);                     // no key data
    CHECK(config_key_parse("", &k) != NULL);
    CHECK(config_key_parse("ssh-ed25519 not*base64 x", &k) != NULL);
    // Type in front doesn't match the type inside the blob.
    CHECK(config_key_parse("ecdsa-sha2-nistp256 AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0FyWLOgTLqQt+x", &k) != NULL);
    // Valid base64 of the right type, truncated: wrong length.
    CHECK(config_key_parse("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIJK3YOM3IDvlmN1xnYQm8HBTPfNlEa0F", &k) != NULL);
    CHECK_EQ(k.len, 0);                                                     // left cleared
}

TEST(key_list_add_find_remove) {
    sos_config_t c;
    config_key_t ed, ec;
    config_defaults(&c);
    CHECK(config_key_parse(ED25519_LINE, &ed) == NULL);
    CHECK(config_key_parse(ECDSA_LINE, &ec) == NULL);
    CHECK_EQ(ed.uid_count, 0);                                              // the parser lists no one
    CHECK(config_key_add(&c, &ed) != NULL);                                 // a key needs a user
    CHECK(key_add_root(&c, &ed) == NULL);
    CHECK(key_add_root(&c, &ec) == NULL);
    CHECK(key_add_root(&c, &ed) == NULL);                                   // again: nothing changes
    CHECK_EQ(c.key_count, 2);
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK(config_key_find(&c, ed.blob, ed.len));
    CHECK(config_key_find(&c, ec.blob, ec.len));
    CHECK(!config_key_find(&c, ed.blob, ed.len - 1));                       // prefix isn't a match
    CHECK_EQ(config_key_index(&c, ec.blob, ec.len), 1);
    CHECK_EQ(config_key_index(&c, ed.blob, ed.len - 1), -1);
    CHECK(config_key_remove(&c, 0));
    CHECK_EQ(c.key_count, 1);
    CHECK(!config_key_find(&c, ed.blob, ed.len));
    CHECK(!strcmp(c.keys[0].comment, "bob@desk"));                          // order kept
    CHECK(!config_key_remove(&c, 1));                                       // out of range
    CHECK(config_key_remove(&c, 0));
    CHECK_EQ(c.key_count, 0);
}

TEST(remove_keeps_order) {
    sos_config_t c;
    config_key_t k;
    config_defaults(&c);
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    for (int i = 0; i < 3; i++) {
        k.blob[k.len - 1] = (uint8_t)i;
        k.comment[0] = (char)('a' + i);
        k.comment[1] = '\0';
        CHECK(key_add_root(&c, &k) == NULL);
    }
    CHECK(config_key_remove(&c, 0));
    CHECK_EQ(c.key_count, 2);
    CHECK(!strcmp(c.keys[0].comment, "b"));
    CHECK(!strcmp(c.keys[1].comment, "c"));
}

TEST(key_list_capacity) {
    sos_config_t c;
    config_key_t k;
    config_defaults(&c);
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    for (int i = 0; i < CONFIG_MAX_KEYS; i++) {
        k.blob[k.len - 1] = (uint8_t)i;                                     // distinct keys
        CHECK(key_add_root(&c, &k) == NULL);
    }
    k.blob[k.len - 1] = 0xee;
    CHECK(key_add_root(&c, &k) != NULL);                                    // full
    CHECK_EQ(c.key_count, CONFIG_MAX_KEYS);
    // A key already there still gains users when the list is full.
    uint16_t uid;
    CHECK(config_user_add(&c, "alice", &uid) == NULL);
    k.blob[k.len - 1] = 3;
    k.uids[0] = uid;
    CHECK(config_key_add(&c, &k) == NULL);
    CHECK_EQ(c.key_count, CONFIG_MAX_KEYS);
    CHECK_EQ(c.keys[3].uid_count, 2);
}

// --- users (docs/design/users.md §4.1) -----------------------------------------------------------

TEST(user_names_follow_the_rule) {
    static const char *const good[] = {
        "a", "alice", "jmartinez", "a1", "a_b", "a-b", "x0123456789abcde",     // 16 characters
        "sshd", "ssh1a", "ssh_1", "consolex", "cro", "lu", "rooter", "r",
        "sk-bob", "sk", "ecdsa", "ecdsa-sha2",              // not how a key type starts
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++)
        CHECK(config_check_username(good[i]) == NULL);
    static const char *const bad[] = {
        "", "root", "console", "cron", "lua", "ssh", "ssh0", "ssh1", "ssh12", "ssh007",
        "ssh-", "ssh-ed25519", "ssh-x", "ecdsa-sha2-x", "ecdsa-sha2-", "sk-ssh-x", "sk-ecdsa-x", "Alice", "ALICE", "1abc", "_a", "-a", "a b", "a.b", "a@b",
        "a+b", "x0123456789abcdef",                                            // 17 characters
        "\xc3\xa9", "al\xc3\xad" "ce", "a\tb", "a/b",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(config_check_username(bad[i]) != NULL);
}

TEST(user_add_gives_stable_uids) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t uid = 0;
    CHECK_EQ(config_next_uid(&c), 1000);
    CHECK(config_user_add(&c, "alice", &uid) == NULL);
    CHECK_EQ(uid, 1000);
    CHECK(config_user_add(&c, "bob", &uid) == NULL);
    CHECK_EQ(uid, 1001);
    CHECK_EQ(c.user_count, 2);
    CHECK_EQ(config_user_find(&c, "alice"), 1000);
    CHECK_EQ(config_user_find(&c, "bob"), 1001);
    CHECK_EQ(config_user_find(&c, "root"), 0);
    CHECK_EQ(config_user_find(&c, "carol"), -1);
    CHECK(!strcmp(config_user_name(&c, 0), "root"));
    CHECK(!strcmp(config_user_name(&c, 1001), "bob"));
    CHECK(config_user_name(&c, 1002) == NULL);
    CHECK(config_user_add(&c, "alice", NULL) != NULL);                      // taken
    CHECK(config_user_add(&c, "root", NULL) != NULL);
    CHECK(config_user_add(&c, "Carol", NULL) != NULL);
    CHECK_EQ(c.user_count, 2);
    CHECK_EQ(config_next_uid(&c), 1002);
}

// A removed user's uid is not given again: the next user gets a new one.
TEST(user_uid_is_never_reused) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t uid;
    CHECK(config_user_add(&c, "alice", &uid) == NULL);
    CHECK(config_user_add(&c, "bob", &uid) == NULL);
    CHECK_EQ(uid, 1001);
    CHECK(config_user_remove(&c, "bob", NULL) == NULL);                     // the newest one
    CHECK(config_user_add(&c, "carol", &uid) == NULL);
    CHECK_EQ(uid, 1002);
    CHECK(config_user_remove(&c, "alice", NULL) == NULL);
    CHECK(config_user_remove(&c, "carol", NULL) == NULL);
    CHECK_EQ(c.user_count, 0);
    CHECK(config_user_add(&c, "alice", &uid) == NULL);                      // the name may come back
    CHECK_EQ(uid, 1003);                                                    // the uid does not
    // It holds through a save and a load.
    blank_flash();
    CHECK(config_save(&store, &c));
    sos_config_t b;
    CHECK(config_load(&store, &b, NULL));
    CHECK(config_user_add(&b, "bob", &uid) == NULL);
    CHECK_EQ(uid, 1004);
    CHECK_EQ(config_next_uid(&b), 1005);
}

TEST(user_limits) {
    sos_config_t c;
    config_defaults(&c);
    char name[8];
    for (unsigned i = 0; i < CONFIG_MAX_USERS; i++) {
        snprintf(name, sizeof(name), "user%u", i);
        CHECK(config_user_add(&c, name, NULL) == NULL);
    }
    CHECK_EQ(c.user_count, 7);
    const char *err = config_user_add(&c, "eighth", NULL);
    CHECK(err && strstr(err, "full"));
    CHECK_EQ(c.user_count, 7);
    CHECK_EQ(config_next_uid(&c), 1007);                                    // a refusal gives nothing out
    // The last uids: 65533 is the last one given out; then none are left.
    config_defaults(&c);
    c.next_uid = CONFIG_UID_LAST;
    uint16_t uid;
    CHECK(config_user_add(&c, "late", &uid) == NULL);
    CHECK_EQ(uid, CONFIG_UID_LAST);
    CHECK_EQ(config_next_uid(&c), 0);
    err = config_user_add(&c, "later", NULL);
    CHECK(err && strstr(err, "no ids are left"));
    CHECK_EQ(c.user_count, 1);
}

// A key can be listed for several users (decision 3), and a key already trusted gains users
// instead of being stored twice.
TEST(key_listed_for_two_users) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t alice, bob;
    CHECK(config_user_add(&c, "alice", &alice) == NULL);
    CHECK(config_user_add(&c, "bob", &bob) == NULL);
    config_key_t k, again;
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    again = k;
    k.uid_count = 2;
    k.uids[0] = CONFIG_UID_ROOT;
    k.uids[1] = alice;
    CHECK(config_key_add(&c, &k) == NULL);
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.keys[0].uid_count, 2);
    CHECK(config_key_listed(&c, k.blob, k.len, 0));
    CHECK(config_key_listed(&c, k.blob, k.len, alice));
    CHECK(!config_key_listed(&c, k.blob, k.len, bob));
    CHECK(!config_key_listed(&c, k.blob, k.len - 1, 0));
    CHECK(config_key_find(&c, k.blob, k.len));
    // The same key again, for bob and alice: one key, with bob added once; its comment stays.
    again.uid_count = 2;
    again.uids[0] = bob;
    again.uids[1] = alice;
    strcpy(again.comment, "another label");
    CHECK(config_key_add(&c, &again) == NULL);
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.keys[0].uid_count, 3);
    CHECK(!strcmp(c.keys[0].comment, "alice@laptop"));
    CHECK(config_key_listed(&c, k.blob, k.len, bob));
    CHECK_EQ(config_user_key_count(&c, 0), 1);
    CHECK_EQ(config_user_key_count(&c, bob), 1);
    // The same user twice in one call is listed once.
    config_key_t ec;
    CHECK(config_key_parse(ECDSA_LINE, &ec) == NULL);
    ec.uid_count = 3;
    ec.uids[0] = ec.uids[1] = alice;
    ec.uids[2] = CONFIG_UID_ROOT;
    CHECK(config_key_add(&c, &ec) == NULL);
    CHECK_EQ(c.keys[1].uid_count, 2);
    CHECK_EQ(c.keys[1].uids[0], alice);
    CHECK_EQ(c.keys[1].uids[1], 0);
    // A user that doesn't exist, and no user at all, are refused: nothing changes.
    config_key_t third = k;
    third.blob[third.len - 1] ^= 1;
    third.uid_count = 1;
    third.uids[0] = 4242;
    CHECK(config_key_add(&c, &third) != NULL);
    third.uid_count = 0;
    CHECK(config_key_add(&c, &third) != NULL);
    third.uid_count = 2;
    third.uids[0] = 0;
    third.uids[1] = 4242;
    CHECK(config_key_add(&c, &third) != NULL);
    CHECK_EQ(c.key_count, 2);
    // An unknown user is refused for a key already there as well.
    again.uid_count = 1;
    again.uids[0] = 4242;
    CHECK(config_key_add(&c, &again) != NULL);
    CHECK_EQ(c.keys[0].uid_count, 3);
}

TEST(key_remove_user_removes_the_key_with_its_last) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t alice;
    CHECK(config_user_add(&c, "alice", &alice) == NULL);
    config_key_t k;
    CHECK(config_key_parse(ED25519_LINE, &k) == NULL);
    k.uid_count = 2;
    k.uids[0] = CONFIG_UID_ROOT;
    k.uids[1] = alice;
    CHECK(config_key_add(&c, &k) == NULL);
    bool gone = true;
    CHECK(!config_key_remove_user(&c, 0, 4242, &gone));                     // not listed for them
    CHECK(!gone);
    CHECK(!config_key_remove_user(&c, 1, alice, &gone));                    // no such key
    CHECK(config_key_remove_user(&c, 0, CONFIG_UID_ROOT, &gone));
    CHECK(!gone);
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK_EQ(c.keys[0].uids[0], alice);
    CHECK_EQ(c.keys[0].uids[1], 0);                                         // no stale entry
    CHECK(!config_key_listed(&c, k.blob, k.len, 0));
    CHECK(config_key_listed(&c, k.blob, k.len, alice));
    CHECK(config_key_remove_user(&c, 0, alice, &gone));
    CHECK(gone);
    CHECK_EQ(c.key_count, 0);
    CHECK(!config_key_find(&c, k.blob, k.len));
    CHECK(fixture_zero(&c.keys[0], sizeof(c.keys[0])));
}

// Removing a user takes them off every key, and removes the keys they were the only user of;
// a key shared with someone else stays, listed for the other.
TEST(user_remove_with_a_shared_key) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t alice, bob;
    CHECK(config_user_add(&c, "alice", &alice) == NULL);
    CHECK(config_user_add(&c, "bob", &bob) == NULL);
    config_key_t k1, k2, k3;
    CHECK(config_key_parse(ED25519_LINE, &k1) == NULL);
    CHECK(config_key_parse(ECDSA_LINE, &k2) == NULL);
    k3 = k1;
    k3.blob[k3.len - 1] ^= 1;
    strcpy(k3.comment, "third");
    k1.uid_count = 2;                       // root and alice
    k1.uids[0] = 0;
    k1.uids[1] = alice;
    k2.uid_count = 1;                       // alice alone
    k2.uids[0] = alice;
    k3.uid_count = 2;                       // bob and alice
    k3.uids[0] = bob;
    k3.uids[1] = alice;
    CHECK(config_key_add(&c, &k1) == NULL);
    CHECK(config_key_add(&c, &k2) == NULL);
    CHECK(config_key_add(&c, &k3) == NULL);
    CHECK_EQ(config_user_key_count(&c, alice), 3);
    unsigned keys_removed = 99;
    CHECK(config_user_remove(&c, "alice", &keys_removed) == NULL);
    CHECK_EQ(keys_removed, 1);                                              // k2 only
    CHECK_EQ(c.user_count, 1);
    CHECK_EQ(c.key_count, 2);
    CHECK(config_key_listed(&c, k1.blob, k1.len, 0));                       // root's, as it was
    CHECK(!config_key_listed(&c, k1.blob, k1.len, alice));
    CHECK(!config_key_find(&c, k2.blob, k2.len));
    CHECK(config_key_listed(&c, k3.blob, k3.len, bob));
    CHECK(!strcmp(c.keys[1].comment, "third"));                             // the order kept
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK_EQ(c.keys[1].uid_count, 1);
    CHECK(fixture_zero(&c.keys[2], sizeof(c.keys[2])));
    CHECK(fixture_zero(&c.users[1], sizeof(c.users[1])));
    // Root can't be removed, and an unknown name isn't a user.
    CHECK(config_user_remove(&c, "root", &keys_removed) != NULL);
    CHECK_EQ(keys_removed, 0);
    CHECK(config_user_remove(&c, "carol", NULL) != NULL);
    CHECK_EQ(c.key_count, 2);
}

TEST(crc32_known_value) {
    CHECK_EQ(config_crc32("123456789", 9), 0xcbf43926u);                    // standard check value
}

// --- sealed records ---------------------------------------------------------------------------------
//
// config.c seals through sealer_t and knows no cryptography, so these tests use a fake sealer
// that keeps the rules a real one has: the blob is 28 bytes longer than the data, the data
// isn't readable in it, and it opens only with the same key, the same associated data and
// unchanged bytes. The real AES-256-GCM sealer is tested with config.c in test_seal.c.

typedef struct {
    uint8_t key;
    uint8_t next_nonce;
    bool fail;
    int seals, opens;
} fake_sealer_t;

static uint8_t fake_sum(const fake_sealer_t *f, const uint8_t *aad, size_t aad_len,
                        const uint8_t *plain, size_t len, uint8_t nonce) {
    uint32_t h = 2166136261u ^ f->key ^ ((uint32_t)nonce << 8);
    for (size_t i = 0; i < aad_len; i++)
        h = (h ^ aad[i]) * 16777619u;
    for (size_t i = 0; i < len; i++)
        h = (h ^ plain[i]) * 16777619u;
    return (uint8_t)(h ^ (h >> 8) ^ (h >> 16) ^ (h >> 24));
}

static bool fake_seal(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                      size_t len, uint8_t *out) {
    fake_sealer_t *f = ctx;
    f->seals++;
    if (f->fail) {
        memset(out, 0, len + SEALER_OVERHEAD);
        return false;
    }
    uint8_t nonce = f->next_nonce++;
    memset(out, nonce, SEALER_NONCE_LEN);
    for (size_t i = 0; i < len; i++)
        out[SEALER_NONCE_LEN + i] = plain[i] ^ (uint8_t)(f->key + nonce + i);
    memset(out + SEALER_NONCE_LEN + len, fake_sum(f, aad, aad_len, plain, len, nonce),
           SEALER_TAG_LEN);
    return true;
}

static bool fake_open(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *sealed,
                      size_t sealed_len, uint8_t *plain) {
    fake_sealer_t *f = ctx;
    f->opens++;
    size_t len = sealed_len - SEALER_OVERHEAD;
    uint8_t nonce = sealed[0];
    for (size_t i = 0; i < len; i++)
        plain[i] = sealed[SEALER_NONCE_LEN + i] ^ (uint8_t)(f->key + nonce + i);
    uint8_t sum = fake_sum(f, aad, aad_len, plain, len, nonce);
    bool ok = !f->fail;
    for (size_t i = 0; i < SEALER_NONCE_LEN; i++)
        ok = ok && sealed[i] == nonce;
    for (size_t i = 0; i < SEALER_TAG_LEN; i++)
        ok = ok && sealed[SEALER_NONCE_LEN + len + i] == sum;
    if (!ok)
        memset(plain, 0, len);
    return ok;
}

static fake_sealer_t fake = { .key = 0x5a };
static const sealer_t fake_sealer = { fake_seal, fake_open, &fake };
// The device's store on an open board, and on a secured one.
static config_store_t sealed_store = { flash_read, flash_write, &flash, &fake_sealer, false, NULL, NULL };
static config_store_t secured_store = { flash_read, flash_write, &flash, &fake_sealer, true, NULL, NULL };

static void sealed_start(void) {
    blank_flash();
    memset(&fake, 0, sizeof(fake));
    fake.key = 0x5a;
    fake.next_nonce = 1;
}

// 1 for a plain record, 2 for a sealed one, in either format (the legacy header's version, or
// format 3's sealed flag + 1).
static uint16_t slot_version(unsigned slot) {
    uint16_t v = rd16(slot, 4);
    return v == 3 ? (uint16_t)((rd16(slot, 6) & 1) + 1) : v;
}

static uint32_t slot_seq(unsigned slot) {
    uint32_t v;
    memcpy(&v, flash.slot[slot] + 8, 4);
    return v;
}

static bool slot_contains(unsigned slot, const char *text) {
    size_t n = strlen(text);
    for (size_t i = 0; i + n <= CONFIG_SLOT_SIZE; i++)
        if (!memcmp(flash.slot[slot] + i, text, n))
            return true;
    return false;
}

// A slot after config.c blanked it: a zeroed header and the rest erased.
static bool slot_is_blanked(unsigned slot) {
    for (size_t i = 0; i < CONFIG_SLOT_SIZE; i++)
        if (flash.slot[slot][i] != (i < 16 ? 0 : 0xff))
            return false;
    return true;
}

// Recompute the CRC of a sealed record after a test patched it (either format: fix_crc).
static void fix_sealed_crc(unsigned slot) {
    fix_crc(slot);
}

TEST(sealed_save_and_load_round_trip) {
    sos_config_t a, b;
    uint32_t seq = 0;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK(config_save(&sealed_store, &a));
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_SEALED);
    CHECK(config_load(&sealed_store, &b, &seq));
    CHECK_EQ(seq, 1);
    CHECK_MEM(&a, &b, sizeof(a));
    CHECK(!config_sealed_unopened(&sealed_store));
}

// The stored layout: the same 16-byte header with version 2 and the configuration's length,
// then length + 28 bytes; nothing of the configuration readable.
TEST(sealed_record_layout) {
    sos_config_t a;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK(config_save(&sealed_store, &a));
    static const uint8_t magic[4] = { 'S', 'O', 'S', 'C' };
    CHECK_MEM(flash.slot[0], magic, 4);
    CHECK_EQ(rd16(0, 4), 3);                                // format 3
    CHECK_EQ(rd16(0, 6), 1);                                // flags: sealed
    CHECK_EQ(slot_seq(0), 1);
    CHECK_EQ(rd16(0, 12), CONFIG_SCHEMA);                   // schema
    CHECK_EQ(rd16(0, 14), CONFIG_SCHEMA_MIN_WRITE);         // min_schema
    static uint8_t fields[CONFIG_SLOT_SIZE];
    size_t len = config_tlv_encode(&a, true, fields, sizeof(fields));
    CHECK_EQ(rd32(0, 16), len + SEALER_OVERHEAD);           // payload_len: the fields, sealed
    for (size_t i = F3_HEADER + len + SEALER_OVERHEAD; i < CONFIG_SLOT_SIZE; i++)
        CHECK_EQ(flash.slot[0][i], 0xff);
    CHECK(!slot_contains(0, "HomeNet"));
    CHECK(!slot_contains(0, "correct horse"));
    CHECK(!slot_contains(0, "alice@laptop"));
}

TEST(sealed_saves_alternate_slots_with_fresh_nonces) {
    sos_config_t a, b;
    uint32_t seq = 0;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK(config_save(&sealed_store, &a));          // seq 1 -> slot 0
    CHECK(config_save(&sealed_store, &a));          // seq 2 -> slot 1
    CHECK(flash.slot[0][F3_HEADER] != flash.slot[1][F3_HEADER]);  // a new seal (nonce)
    strcpy(a.hostname, "third");
    CHECK(config_save(&sealed_store, &a));          // seq 3 -> slot 0
    CHECK(config_load(&sealed_store, &b, &seq));
    CHECK_EQ(seq, 3);
    CHECK(!strcmp(b.hostname, "third"));
}

TEST(sealed_torn_write_keeps_previous_version) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "first");
    CHECK(config_save(&sealed_store, &a));
    strcpy(a.wifi[0].ssid, "second");
    flash.tear_after = F3_HEADER + 40;          // inside the payload
    CHECK(!config_save(&sealed_store, &a));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "first"));
}

TEST(save_fails_when_sealing_fails) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "first");
    CHECK(config_save(&sealed_store, &a));
    int writes = flash.writes;
    strcpy(a.wifi[0].ssid, "second");
    fake.fail = true;                               // no key, or no random numbers
    CHECK(!config_save(&sealed_store, &a));
    CHECK_EQ(flash.writes, writes);                 // nothing was written, sealed or plain
    fake.fail = false;
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "first"));
}

// Any change to a sealed record makes it no record: the payload, the tag, or a header field
// (even with the CRC put right, as someone rewriting the flash would).
TEST(changed_sealed_record_does_not_load) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK(config_save(&sealed_store, &a));
    static uint8_t good[CONFIG_SLOT_SIZE];
    memcpy(good, flash.slot[0], sizeof(good));
    size_t tag = F3_HEADER + rd32(0, 16) - SEALER_TAG_LEN;

    flash.slot[0][F3_HEADER + SEALER_NONCE_LEN + 40] ^= 1;  // a ciphertext bit
    CHECK(!config_load(&sealed_store, &b, NULL));           // the CRC notices
    fix_sealed_crc(0);
    CHECK(!config_load(&sealed_store, &b, NULL));           // and so does the seal
    CHECK(config_sealed_unopened(&sealed_store));

    memcpy(flash.slot[0], good, sizeof(good));
    flash.slot[0][tag] ^= 1;                                // the tag
    fix_sealed_crc(0);
    CHECK(!config_load(&sealed_store, &b, NULL));

    memcpy(flash.slot[0], good, sizeof(good));
    flash.slot[0][F3_HEADER] ^= 1;                          // the nonce
    fix_sealed_crc(0);
    CHECK(!config_load(&sealed_store, &b, NULL));

    memcpy(flash.slot[0], good, sizeof(good));
    uint32_t seq = 99;                                      // the sequence number
    memcpy(flash.slot[0] + 8, &seq, 4);
    fix_sealed_crc(0);
    CHECK(!config_load(&sealed_store, &b, NULL));
    CHECK(config_sealed_unopened(&sealed_store));

    memcpy(flash.slot[0], good, sizeof(good));              // unchanged: loads again
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_MEM(&a, &b, sizeof(a));
}

// An old sealed record can't be made the newest by giving it a higher sequence number.
TEST(sealed_rollback_by_sequence_number_fails) {
    sos_config_t a, b;
    uint32_t seq = 0;
    sealed_start();
    sample(&a, "old");
    CHECK(config_save(&sealed_store, &a));          // slot 0, seq 1
    strcpy(a.wifi[0].ssid, "new");
    CHECK(config_save(&sealed_store, &a));          // slot 1, seq 2
    uint32_t forged = 7;
    memcpy(flash.slot[0] + 8, &forged, 4);
    fix_sealed_crc(0);
    CHECK(config_load(&sealed_store, &b, &seq));
    CHECK_EQ(seq, 2);
    CHECK(!strcmp(b.wifi[0].ssid, "new"));
}

TEST(sealed_under_another_key_does_not_load) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK(config_save(&sealed_store, &a));
    fake.key = 0x11;                                // another root secret
    memset(&b, 0x55, sizeof(b));
    CHECK(!config_load(&sealed_store, &b, NULL));
    CHECK(!strcmp(b.hostname, "sos"));              // defaults
    CHECK_EQ(b.key_count, 0);
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_NONE);
    CHECK(config_sealed_unopened(&sealed_store));   // and it says why
    static uint8_t before[2][CONFIG_SLOT_SIZE];
    memcpy(before, flash.slot, sizeof(before));
    CHECK(config_scrub_plain(&sealed_store));       // nothing is erased on its own
    CHECK_MEM(flash.slot, before, sizeof(before));
}

TEST(sealed_contents_out_of_range_rejected) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    a.key_count = CONFIG_MAX_KEYS + 1;
    CHECK(!config_save(&sealed_store, &a));         // sealed fine, but doesn't validate
    CHECK(!config_load(&sealed_store, &b, NULL));
}

// A store without a sealer (the provisioning tool) saves plain and can't use sealed records.
TEST(store_without_sealer_ignores_sealed_records) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK(config_save(&sealed_store, &a));
    CHECK(!config_load(&store, &b, NULL));
    CHECK_EQ(config_stored(&store), CONFIG_STORED_NONE);
    CHECK(config_save(&store, &a));
    CHECK_EQ(slot_version(0), 1);
    CHECK(config_scrub_plain(&store));              // and never erases anything
    CHECK_EQ(slot_version(0), 1);
}

// --- plain records on a board that seals --------------------------------------------------------------

// A plain record, as older firmware saved it or the provisioning tool wrote it: slot 0, seq 1.
static void plain_record(const char *ssid) {
    sos_config_t a;
    sample(&a, ssid);
    memset(a.certs_hash, 0xa7, sizeof(a.certs_hash));     // roots_file's pin
    CHECK(config_save(&store, &a));
}

// Upgrade and provisioning: the plain record loads, the next save stores it sealed, and the
// plain copy is erased so the Wi-Fi password isn't left readable.
TEST(plain_record_loads_then_is_sealed_and_erased) {
    sos_config_t a, b;
    uint32_t seq = 0;
    sealed_start();
    plain_record("HomeNet");
    CHECK(slot_contains(0, "correct horse"));
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_PLAIN);
    CHECK(config_load(&sealed_store, &a, &seq));
    CHECK_EQ(seq, 1);
    CHECK(!strcmp(a.wifi[0].ssid, "HomeNet"));

    CHECK(config_save(&sealed_store, &a));
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_SEALED);
    CHECK_EQ(slot_version(1), 2);
    CHECK_EQ(slot_seq(1), 2);
    CHECK(slot_is_blanked(0));
    CHECK(!slot_contains(0, "correct horse"));
    CHECK(!slot_contains(1, "correct horse"));
    CHECK(config_load(&sealed_store, &b, &seq));
    CHECK_EQ(seq, 2);
    CHECK_EQ(b.certs_hash[0], 0xa7);        // an approval made by provisioning is sealed too
    CHECK_EQ(b.certs_hash[CONFIG_CERTS_HASH_LEN - 1], 0xa7);
    CHECK_MEM(&a, &b, sizeof(a));
    CHECK(config_scrub_plain(&sealed_store));
}


// The sealed record is written but blanking the plain one fails (#561): the plain record would
// win at the next boot, without what the save added (an owner secret, say): the save fails.
TEST(plain_record_left_by_a_failed_blank_fails_the_save) {
    sos_config_t a;
    uint32_t seq = 0;
    sealed_start();
    plain_record("HomeNet");
    CHECK(config_load(&sealed_store, &a, &seq));
    flash.cut_after = flash.writes + 1;             // the sealed write lands, the blank doesn't
    CHECK(!config_save(&sealed_store, &a));
    CHECK(slot_contains(0, "correct horse"));       // the plain record is still there
    flash.cut_after = 0;
    CHECK(config_save(&sealed_store, &a));          // a later save that blanks it is fine
    CHECK(!slot_contains(0, "correct horse") && !slot_contains(1, "correct horse"));
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_SEALED);
}

// Power is lost after the sealed record is written and before the plain one is erased. The
// plain record is still the current one at the next boot (same contents), so the board seals
// it again, above both sequence numbers, and this time erases it.
TEST(an_interrupted_sealing_is_done_again) {
    sos_config_t a, b;
    uint32_t seq = 0;
    sealed_start();
    plain_record("HomeNet");
    CHECK(config_load(&sealed_store, &a, NULL));
    static uint8_t plain[CONFIG_SLOT_SIZE];
    memcpy(plain, flash.slot[0], sizeof(plain));
    CHECK(config_save(&sealed_store, &a));          // sealed in slot 1, seq 2
    memcpy(flash.slot[0], plain, sizeof(plain));    // as if the erase never happened

    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_PLAIN);
    CHECK(!config_scrub_plain(&sealed_store));      // the scrub leaves the current record alone
    CHECK(slot_contains(0, "correct horse"));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_MEM(&a, &b, sizeof(a));
    CHECK(config_save(&sealed_store, &b));          // what settings_init() does next
    CHECK(slot_is_blanked(0));
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_SEALED);
    CHECK(config_load(&sealed_store, &b, &seq));
    CHECK_EQ(seq, 3);
    CHECK_MEM(&a, &b, sizeof(a));
    CHECK(config_scrub_plain(&sealed_store));
}

// Downgrade, set the board up again under the older firmware, upgrade. The older firmware
// can't read the sealed record, so its save is a plain record numbered 1, in slot 0, next to a
// sealed record with a higher number. The configuration just set up must win, not the old
// sealed one, and must not be erased as a leftover.
TEST(plain_record_saved_after_a_downgrade_wins) {
    sos_config_t a, b;
    uint32_t seq = 0;
    sealed_start();
    plain_record("Before");
    CHECK(config_load(&sealed_store, &a, NULL));
    CHECK(config_save(&sealed_store, &a));          // upgrade: sealed in slot 1, seq 2
    strcpy(a.hostname, "saved-twice");
    CHECK(config_save(&sealed_store, &a));          // slot 0, seq 3
    CHECK(config_save(&sealed_store, &a));          // slot 1, seq 4
    CHECK_EQ(slot_version(1), 2);
    CHECK_EQ(slot_seq(1), 4);

    // The older firmware: it sees no record it knows, and saves to slot 0 with number 1.
    CHECK(!config_load(&store, &b, NULL));
    sample(&b, "AfterDowngrade");
    CHECK(config_save(&store, &b));
    CHECK_EQ(slot_version(0), 1);
    CHECK_EQ(slot_seq(0), 1);

    // Upgrade again.
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_PLAIN);
    CHECK(config_load(&sealed_store, &a, &seq));
    CHECK(!strcmp(a.wifi[0].ssid, "AfterDowngrade"));
    CHECK(!config_scrub_plain(&sealed_store));      // not a leftover: it's the configuration
    CHECK(config_load(&sealed_store, &a, NULL));
    CHECK(!strcmp(a.wifi[0].ssid, "AfterDowngrade"));
    CHECK(config_save(&sealed_store, &a));          // sealed, numbered above both records
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_SEALED);
    CHECK(config_load(&sealed_store, &b, &seq));
    CHECK_EQ(seq, 5);
    CHECK(!strcmp(b.wifi[0].ssid, "AfterDowngrade"));
    CHECK(slot_is_blanked(0));
    CHECK(!slot_contains(0, "AfterDowngrade") || slot_version(0) == 2);
    CHECK(config_scrub_plain(&sealed_store));
}

// The same flash on a secured board: the plain record doesn't exist for it.
TEST(secured_board_ignores_a_plain_record_saved_after_a_downgrade) {
    sos_config_t a, b;
    uint32_t seq = 0;
    sealed_start();
    sample(&a, "Sealed");
    CHECK(config_save(&secured_store, &a));         // slot 0, seq 1
    CHECK(config_save(&secured_store, &a));         // slot 1, seq 2
    static uint8_t keep[CONFIG_SLOT_SIZE];
    memcpy(keep, flash.slot[1], sizeof(keep));
    blank_flash();
    plain_record("Planted");                        // slot 0, plain, seq 1
    memcpy(flash.slot[1], keep, sizeof(keep));
    CHECK(config_load(&secured_store, &b, &seq));
    CHECK_EQ(seq, 2);
    CHECK(!strcmp(b.wifi[0].ssid, "Sealed"));
    CHECK(config_scrub_plain(&secured_store));      // and the planted record is erased
    CHECK(slot_is_blanked(0));
}

// The only copy of the configuration is never erased: a plain record with no sealed one.
TEST(scrub_keeps_a_plain_record_that_is_the_only_copy) {
    sos_config_t a;
    sealed_start();
    plain_record("HomeNet");
    CHECK(!config_scrub_plain(&sealed_store));      // "a plain record is still there"
    CHECK(config_load(&sealed_store, &a, NULL));
    CHECK(!strcmp(a.wifi[0].ssid, "HomeNet"));
    // Nor when the other slot holds a sealed record that doesn't open.
    CHECK(config_save(&sealed_store, &a));          // slot 1 sealed, slot 0 blanked
    plain_record("Other");                          // a plain record again, in slot 0, seq 3
    fake.key = 0x11;
    CHECK(!config_scrub_plain(&sealed_store));
    CHECK(config_load(&sealed_store, &a, NULL));
    CHECK(!strcmp(a.wifi[0].ssid, "Other"));
}

TEST(failed_erase_of_the_plain_copy_is_reported) {
    sos_config_t a;
    sealed_start();
    plain_record("HomeNet");
    CHECK(config_load(&sealed_store, &a, NULL));
    static uint8_t plain[CONFIG_SLOT_SIZE];
    memcpy(plain, flash.slot[0], sizeof(plain));
    CHECK(config_save(&sealed_store, &a));
    memcpy(flash.slot[0], plain, sizeof(plain));
    flash.slot[0][F3_AAD] ^= 1;                     // a leftover that no longer loads (CRC)
    flash.fail = true;
    CHECK(!config_scrub_plain(&sealed_store));
    flash.fail = false;
    CHECK(config_scrub_plain(&sealed_store));
    CHECK(slot_is_blanked(0));
}

// A damaged plain record next to the sealed configuration is erased too: it may still hold the
// password.
TEST(scrub_erases_a_damaged_plain_record) {
    sos_config_t a;
    sealed_start();
    plain_record("HomeNet");
    CHECK(config_load(&sealed_store, &a, NULL));
    static uint8_t plain[CONFIG_SLOT_SIZE];
    memcpy(plain, flash.slot[0], sizeof(plain));
    CHECK(config_save(&sealed_store, &a));
    memcpy(flash.slot[0], plain, sizeof(plain));
    flash.slot[0][F3_AAD] ^= 1;                     // its CRC no longer matches
    CHECK(slot_contains(0, "correct horse"));
    CHECK(config_scrub_plain(&sealed_store));
    CHECK(slot_is_blanked(0));
}

// --- a secured board: plain records don't exist --------------------------------------------------------

TEST(secured_board_does_not_load_a_plain_record) {
    sos_config_t a;
    sealed_start();
    plain_record("Planted");
    memset(&a, 0x55, sizeof(a));
    CHECK(!config_load(&secured_store, &a, NULL));
    CHECK(!strcmp(a.hostname, "sos"));
    CHECK_EQ(a.key_count, 0);
    CHECK_EQ(config_stored(&secured_store), CONFIG_STORED_NONE);
}

// A planted plain record with a high sequence number must not hide the sealed configuration.
TEST(secured_board_plain_record_cannot_hide_the_sealed_one) {
    sos_config_t a, b;
    uint32_t seq = 0;
    sealed_start();
    sample(&a, "Real");
    CHECK(config_save(&secured_store, &a));         // slot 0, seq 1, sealed
    // The attacker writes a plain record into slot 1 with a much higher sequence number.
    static uint8_t keep[CONFIG_SLOT_SIZE];
    memcpy(keep, flash.slot[0], sizeof(keep));
    blank_flash();
    plain_record("Planted");                        // slot 0, plain
    memcpy(flash.slot[1], flash.slot[0], CONFIG_SLOT_SIZE);
    uint32_t high = 1000;
    memcpy(flash.slot[1] + 8, &high, 4);
    fix_crc(1);
    memcpy(flash.slot[0], keep, sizeof(keep));

    CHECK_EQ(config_stored(&secured_store), CONFIG_STORED_SEALED);
    CHECK(config_load(&secured_store, &b, &seq));
    CHECK_EQ(seq, 1);
    CHECK(!strcmp(b.wifi[0].ssid, "Real"));
    // The next save takes the sealed record's number, not the planted one's, and the planted
    // record is erased.
    CHECK(config_save(&secured_store, &b));
    CHECK(config_load(&secured_store, &b, &seq));
    CHECK_EQ(seq, 2);
    CHECK(!strcmp(b.wifi[0].ssid, "Real"));
    CHECK(!slot_contains(0, "Planted") && !slot_contains(1, "Planted"));
    // On an open board the same flash would load the planted record: that's what "open" means.
    memcpy(flash.slot[0], keep, sizeof(keep));
    blank_flash();
}

// A sealed record that doesn't open never makes a secured board fall back to a plain one.
TEST(secured_board_no_fallback_to_plain_when_sealed_fails) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "Real");
    CHECK(config_save(&secured_store, &a));         // slot 0 sealed
    static uint8_t keep[CONFIG_SLOT_SIZE];
    memcpy(keep, flash.slot[0], sizeof(keep));
    blank_flash();
    plain_record("Planted");
    memcpy(flash.slot[1], flash.slot[0], CONFIG_SLOT_SIZE);
    memcpy(flash.slot[0], keep, sizeof(keep));
    flash.slot[0][F3_HEADER + SEALER_NONCE_LEN + 5] ^= 1;   // the sealed record is damaged
    fix_sealed_crc(0);
    CHECK(!config_load(&secured_store, &b, NULL));
    CHECK(!strcmp(b.hostname, "sos"));
    CHECK(config_sealed_unopened(&secured_store));
}

// --- the owner secret ------------------------------------------------------------------------------

static void set_owner(sos_config_t *c, uint8_t first) {
    for (unsigned i = 0; i < sizeof(c->owner_secret); i++)
        c->owner_secret[i] = (uint8_t)(first ^ (i * 37));
}

static bool owner_is_zero(const sos_config_t *c) {
    for (unsigned i = 0; i < sizeof(c->owner_secret); i++)
        if (c->owner_secret[i])
            return false;
    return true;
}

// Is the owner secret (first, first+1, ...) readable anywhere in the fake flash?
static bool flash_has_owner(uint8_t first) {
    uint8_t want[CONFIG_OWNER_SECRET_LEN];
    for (unsigned i = 0; i < sizeof(want); i++)
        want[i] = (uint8_t)(first ^ (i * 37));
    for (unsigned slot = 0; slot < 2; slot++)
        for (size_t i = 0; i + sizeof(want) <= CONFIG_SLOT_SIZE; i++)
            if (!memcmp(flash.slot[slot] + i, want, sizeof(want)))
                return true;
    return false;
}

// Released layouts: the owner secret is the last field, after everything saved before it.
TEST(owner_secret_is_appended) {
    CHECK_EQ(offsetof(config_raw_t, owner_secret), 1644);
    CHECK_EQ(offsetof(config_raw_t, console_iterations), 1644 + CONFIG_OWNER_SECRET_LEN);
}

TEST(owner_secret_round_trips_sealed) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    set_owner(&a, 0xc0);
    CHECK(config_save(&sealed_store, &a));
    CHECK(!flash_has_owner(0xc0));                  // not readable in the sealed record
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_MEM(a.owner_secret, b.owner_secret, sizeof(a.owner_secret));
}

// A plain save never writes it, even if the configuration in memory has one.
TEST(plain_save_never_writes_the_owner_secret) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "HomeNet");
    set_owner(&a, 0xc0);
    CHECK(config_save(&store, &a));
    CHECK(!flash_has_owner(0xc0));
    CHECK(config_load(&store, &b, NULL));
    CHECK(owner_is_zero(&b));
    CHECK(!strcmp(b.wifi[0].ssid, "HomeNet"));         // the rest is there
}

// A plain record that does hold bytes there (someone built one by hand) loads without them: an
// owner secret can't be planted, or carried over, in a plain record.
TEST(plain_record_cannot_carry_an_owner_secret) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK(config_save(&store, &a));                 // plain, slot 0
    for (unsigned i = 0; i < CONFIG_OWNER_SECRET_LEN; i++)
        flash.slot[0][F3_HEADER + offsetof(config_raw_t, owner_secret) + i] = (uint8_t)(0xc0 ^ (i * 37));
    fix_crc(0);
    CHECK(flash_has_owner(0xc0));
    CHECK(config_load(&store, &b, NULL));           // the provisioning tool's view
    CHECK(owner_is_zero(&b));
    CHECK(config_load(&sealed_store, &b, NULL));    // the board's view
    CHECK(owner_is_zero(&b));
    CHECK(!strcmp(b.wifi[0].ssid, "HomeNet"));
    // The board gives it a new owner and seals it; the planted bytes are erased with the slot.
    set_owner(&b, 0x30);
    CHECK(config_save(&sealed_store, &b));
    CHECK(!flash_has_owner(0xc0));
    CHECK(config_load(&sealed_store, &a, NULL));
    CHECK_EQ(a.owner_secret[0], 0x30);
}


// --- the console password ----------------------------------------------------------------------------

static void set_verifier(sos_config_t *c) {
    c->console_iterations = 4000;
    memset(c->console_salt, 0xa1, sizeof(c->console_salt));
    memset(c->console_verifier, 0xb2, sizeof(c->console_verifier));
}

static bool has_verifier(const sos_config_t *c) {
    return c->console_iterations != 0 || c->console_salt[0] != 0 || c->console_verifier[0] != 0;
}

TEST(console_password_fields_are_appended) {
    CHECK_EQ(offsetof(config_raw_t, console_iterations), 1676);
    CHECK_EQ(offsetof(config_raw_t, console_salt), 1680);
    CHECK_EQ(offsetof(config_raw_t, console_verifier), 1696);
    CHECK_EQ(offsetof(config_raw_t, console_password), 1728);
    CHECK_EQ(offsetof(config_raw_t, wifi_extra), 1796);
}

TEST(console_password_checks) {
    CHECK(config_check_console_password("12345678") == NULL);
    CHECK(config_check_console_password("correct horse battery staple!") == NULL);
    CHECK(config_check_console_password("1234567") != NULL);                // too short
    CHECK(config_check_console_password("") != NULL);
    char longest[CONFIG_CONSOLE_PW_MAX + 2];
    memset(longest, 'a', sizeof(longest));
    longest[CONFIG_CONSOLE_PW_MAX] = '\0';
    CHECK(config_check_console_password(longest) == NULL);
    longest[CONFIG_CONSOLE_PW_MAX] = 'a';
    longest[CONFIG_CONSOLE_PW_MAX + 1] = '\0';
    CHECK(config_check_console_password(longest) != NULL);
    CHECK(config_check_console_password("tab\tinside") != NULL);            // not printable
    CHECK(config_check_console_password("caf\xc3\xa9 au lait") != NULL);    // not ASCII
}

// The verifier lives only in sealed records; the password to set only in plain ones.
TEST(verifier_round_trips_sealed_and_the_password_is_not_stored) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    set_verifier(&a);
    strcpy(a.console_password, "open sesame 123");      // still in memory when saving
    CHECK(config_save(&sealed_store, &a));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_EQ(b.console_iterations, 4000);
    CHECK_MEM(b.console_salt, a.console_salt, sizeof(a.console_salt));
    CHECK_MEM(b.console_verifier, a.console_verifier, sizeof(a.console_verifier));
    CHECK_EQ(b.console_password[0], '\0');              // never stored sealed
    // Not there under the seal either: opened by hand, the fields don't hold it.
    static uint8_t by_hand[CONFIG_SLOT_SIZE];
    uint32_t stored = rd32(0, 16);
    CHECK(fake_open(&fake, flash.slot[0], F3_AAD, flash.slot[0] + F3_HEADER, stored, by_hand));
    const char *pw = "open sesame 123";
    for (size_t i = 0; i + strlen(pw) <= stored - SEALER_OVERHEAD; i++)
        CHECK(memcmp(by_hand + i, pw, strlen(pw)) != 0);
}

TEST(plain_record_carries_the_password_but_never_a_verifier) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    set_verifier(&a);
    strcpy(a.console_password, "open sesame 123");
    CHECK(config_save(&store, &a));                     // the provisioning tool's save
    CHECK(config_load(&store, &b, NULL));
    CHECK(!has_verifier(&b));                           // not written
    CHECK(!strcmp(b.console_password, "open sesame 123"));
    // Planted verifier bytes in a plain record are dropped on load.
    uint32_t it = 4000;
    memcpy(flash.slot[0] + F3_HEADER + offsetof(config_raw_t, console_iterations), &it, 4);
    memset(flash.slot[0] + F3_HEADER + offsetof(config_raw_t, console_verifier), 0xb2, 32);
    fix_crc(0);
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK(!has_verifier(&b));
    CHECK(!strcmp(b.console_password, "open sesame 123"));
    // Sealing it (after the board has made the verifier) leaves no password in flash.
    set_verifier(&b);
    CHECK(config_save(&sealed_store, &b));
    CHECK(!slot_contains(0, "open sesame") && !slot_contains(1, "open sesame"));
}

TEST(bad_console_password_fields_are_rejected) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "HomeNet");
    strcpy(a.console_password, "short");                // a plain record with a bad password
    CHECK(!config_save(&store, &a));
    CHECK(!config_load(&store, &b, NULL));
    sealed_start();
    sample(&a, "HomeNet");
    set_verifier(&a);
    a.console_iterations = 5;                           // a count no verifier is made with
    CHECK(!config_save(&sealed_store, &a));
    a.console_iterations = CONFIG_CONSOLE_ITERATIONS_MAX + 1;
    CHECK(!config_save(&sealed_store, &a));
    a.console_iterations = CONFIG_CONSOLE_ITERATIONS_MIN;
    CHECK(config_save(&sealed_store, &a));
}


// --- the glitch detector setting ---------------------------------------------------------------------

// It takes a byte that was padding: the record's size doesn't change, records saved before
// load as "not chosen" (the default: armed at the highest sensitivity), and a value out of
// range is that too, not an invalid record.
TEST(glitch_detector_setting) {
    sos_config_t a, b;
    CHECK_EQ(offsetof(config_raw_t, glitch_detector), 1793);
    CHECK_EQ(offsetof(config_raw_t, wifi_extra), 1796);     // the length of those records
    sealed_start();
    sample(&a, "HomeNet");
    CHECK_EQ(a.glitch_detector, CONFIG_GLITCH_DETECTOR_DEFAULT);
    CHECK_EQ(config_glitch_mode(CONFIG_GLITCH_DETECTOR_DEFAULT), 4);    // armed, sensitivity 3
    CHECK_EQ(config_glitch_mode(CONFIG_GLITCH_DETECTOR_OFF), 0);
    for (unsigned v = 1; v <= 8; v++)
        CHECK_EQ(config_glitch_mode(v), v);
    CHECK_EQ(config_glitch_mode(200), 4);
    for (unsigned v = 0; v <= CONFIG_GLITCH_DETECTOR_MAX; v++) {
        a.glitch_detector = (uint8_t)v;
        CHECK(config_save(&sealed_store, &a));
        CHECK(config_load(&sealed_store, &b, NULL));
        CHECK_EQ(b.glitch_detector, v);
    }
    a.glitch_detector = CONFIG_GLITCH_DETECTOR_MAX + 1; // can only be a leftover
    CHECK(config_save(&sealed_store, &a));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_EQ(b.glitch_detector, CONFIG_GLITCH_DETECTOR_DEFAULT);
    CHECK(!strcmp(b.wifi[0].ssid, "HomeNet"));
    blank_flash();                                      // a plain record carries it too
    a.glitch_detector = 2;
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK_EQ(b.glitch_detector, 2);
}

// --- the chip temperature's calibration ----------------------------------------------------------

// It round-trips, sealed and plain; a value out of range loads as uncalibrated.
TEST(temp_offset_setting) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK_EQ(a.temp_offset, 0);
    const int16_t values[] = {0, 18, -18, CONFIG_TEMP_OFFSET_MAX, -CONFIG_TEMP_OFFSET_MAX};
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        a.temp_offset = values[i];
        CHECK(config_save(&sealed_store, &a));
        CHECK(config_load(&sealed_store, &b, NULL));
        CHECK_EQ(b.temp_offset, values[i]);
    }
    a.temp_offset = CONFIG_TEMP_OFFSET_MAX + 1;         // can only be a leftover
    CHECK(config_save(&sealed_store, &a));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_EQ(b.temp_offset, 0);
    a.temp_offset = -32768;
    CHECK(config_save(&sealed_store, &a));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_EQ(b.temp_offset, 0);
    CHECK(!strcmp(b.wifi[0].ssid, "HomeNet"));
    blank_flash();                                      // a plain record carries it too
    a.temp_offset = -7;
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK_EQ(b.temp_offset, -7);
}

// --- saved Wi-Fi networks ----------------------------------------------------------------------------

static void check_net(const sos_config_t *c, unsigned i, const char *ssid, const char *password) {
    config_wifi_net_t n;
    CHECK(config_wifi_get(c, i, &n));
    CHECK(!strcmp(n.ssid, ssid));
    CHECK(!strcmp(n.password, password));
}


TEST(wifi_list_add_remove_prefer) {
    sos_config_t c;
    config_defaults(&c);
    CHECK_EQ(config_wifi_count(&c), 0);
    config_wifi_net_t n;
    CHECK(!config_wifi_get(&c, 0, &n));
    CHECK(config_wifi_add(&c, "home", "correct horse") == NULL);    // first: into wifi_ssid
    CHECK(!strcmp(c.wifi[0].ssid, "home"));
    CHECK(config_wifi_add(&c, "phone", "") == NULL);                // open network
    CHECK(config_wifi_add(&c, "work", "battery staple") == NULL);
    CHECK_EQ(config_wifi_count(&c), 3);
    check_net(&c, 1, "phone", "");
    check_net(&c, 2, "work", "battery staple");
    CHECK_EQ(config_wifi_find(&c, "work"), 2);
    CHECK_EQ(config_wifi_find(&c, "nope"), -1);
    CHECK(config_wifi_add(&c, "work", "") != NULL);                 // already saved
    CHECK(config_wifi_add(&c, "", "") != NULL);
    CHECK(config_wifi_add(&c, "x", "short") != NULL);
    CHECK_EQ(config_wifi_count(&c), 3);

    CHECK(config_wifi_prefer(&c, 2));                               // work, home, phone
    check_net(&c, 0, "work", "battery staple");
    check_net(&c, 1, "home", "correct horse");
    check_net(&c, 2, "phone", "");
    CHECK(!config_wifi_prefer(&c, 3));

    CHECK(config_wifi_remove(&c, 0));                               // home, phone
    CHECK_EQ(config_wifi_count(&c), 2);
    check_net(&c, 0, "home", "correct horse");
    check_net(&c, 1, "phone", "");
    CHECK_EQ(c.wifi[2].ssid[0], 0);                           // nothing left behind
    CHECK(!config_wifi_remove(&c, 2));
    CHECK(config_wifi_remove(&c, 1));
    CHECK(config_wifi_remove(&c, 0));
    CHECK_EQ(config_wifi_count(&c), 0);
    CHECK_EQ(c.wifi[0].ssid[0], 0);
    CHECK_EQ(c.wifi[0].password[0], 0);
}

TEST(wifi_list_capacity) {
    sos_config_t c;
    config_defaults(&c);
    char name[8];
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        snprintf(name, sizeof(name), "net%u", i);
        CHECK(config_wifi_add(&c, name, "") == NULL);
    }
    CHECK_EQ(config_wifi_count(&c), CONFIG_WIFI_NETS);
    CHECK(config_wifi_add(&c, "one more", "") != NULL);
    CHECK(config_wifi_prefer(&c, CONFIG_WIFI_NETS - 1));
    check_net(&c, 0, "net4", "");
    check_net(&c, CONFIG_WIFI_NETS - 1, "net3", "");
}

TEST(wifi_set_first_replaces_and_drops_a_duplicate) {
    sos_config_t c;
    config_defaults(&c);
    CHECK(config_wifi_set_first(&c, "home", "") == NULL);           // as the only one
    CHECK_EQ(config_wifi_count(&c), 1);
    CHECK(config_wifi_add(&c, "phone", "") == NULL);
    CHECK(config_wifi_add(&c, "work", "") == NULL);
    CHECK(config_wifi_set_first(&c, "cafe", "espresso!") == NULL);  // home is replaced
    CHECK_EQ(config_wifi_count(&c), 3);
    check_net(&c, 0, "cafe", "espresso!");
    CHECK(config_wifi_set_first(&c, "work", "new password") == NULL);   // moves up, once
    CHECK_EQ(config_wifi_count(&c), 2);
    check_net(&c, 0, "work", "new password");
    check_net(&c, 1, "phone", "");
    CHECK(config_wifi_set_first(&c, "x", "short") != NULL);
    check_net(&c, 0, "work", "new password");
}

TEST(wifi_networks_round_trip_sealed_and_plain) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "HomeNet");
    CHECK(config_wifi_add(&a, "Hotspot", "hotspot pass") == NULL);
    CHECK(config_save(&sealed_store, &a));
    CHECK(!slot_contains(0, "hotspot pass") && !slot_contains(1, "hotspot pass"));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_EQ(config_wifi_count(&b), 2);
    check_net(&b, 1, "Hotspot", "hotspot pass");
    blank_flash();
    CHECK(config_save(&store, &a));                         // the provisioning tool's save
    CHECK(config_load(&store, &b, NULL));
    check_net(&b, 1, "Hotspot", "hotspot pass");
}




// An unterminated name or rule can't be saved. (What the rule says isn't checked here: one that
// doesn't parse shows UTC.)
TEST(unterminated_time_zone_is_rejected) {
    sos_config_t a;
    blank_flash();
    sample(&a, "HomeNet");
    memset(a.tz_name, 'x', sizeof(a.tz_name));
    CHECK(!config_save(&store, &a));
    sample(&a, "HomeNet");
    memset(a.tz_rule, 'x', sizeof(a.tz_rule));
    CHECK(!config_save(&store, &a));
    sample(&a, "HomeNet");
    memset(a.tz_name, 'x', sizeof(a.tz_name) - 1);
    memset(a.tz_rule, 'x', sizeof(a.tz_rule) - 1);
    CHECK(config_save(&store, &a));
}

TEST(bad_log_rotation_is_rejected) {
    sos_config_t a;
    blank_flash();
    sample(&a, "HomeNet");
    a.log_rotate_days = CONFIG_LOG_ROTATE_DAYS_MAX;
    a.log_rotate_minute = CONFIG_LOG_ROTATE_MINUTE_MAX;
    CHECK(config_save(&store, &a));
    a.log_rotate_days = CONFIG_LOG_ROTATE_DAYS_MAX + 1;
    CHECK(!config_save(&store, &a));
    a.log_rotate_days = 1;
    a.log_rotate_minute = CONFIG_LOG_ROTATE_MINUTE_MAX + 1;
    CHECK(!config_save(&store, &a));
}

// Contents a record can't have: an entry after an unused one, entries without a first
// network, a password without a network, an invalid passphrase, an unterminated string.
TEST(bad_wifi_extra_is_rejected) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "HomeNet");
    strcpy(a.wifi[2].ssid, "gap");
    CHECK(!config_save(&store, &a));
    sample(&a, "");
    strcpy(a.wifi[1].ssid, "orphan");
    CHECK(!config_save(&store, &a));
    sample(&a, "HomeNet");
    strcpy(a.wifi[1].password, "no network here");
    CHECK(!config_save(&store, &a));
    sample(&a, "HomeNet");
    strcpy(a.wifi[1].ssid, "x");
    strcpy(a.wifi[1].password, "short");
    CHECK(!config_save(&store, &a));
    sample(&a, "HomeNet");
    memset(a.wifi[1].ssid, 'n', sizeof(a.wifi[1].ssid));
    CHECK(!config_save(&store, &a));
    sample(&a, "HomeNet");
    CHECK(config_wifi_add(&a, "fine", "") == NULL);
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
}


// --- config_slot_info: what the `config` health check reads -------------------------------------

static config_slot_kind_t kind_of(const config_store_t *st, unsigned slot) {
    config_slot_info_t i;
    config_slot_info(st, slot, &i);
    return i.kind;
}

TEST(slot_info_empty_and_blanked) {
    sealed_start();
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_EMPTY);
    CHECK(config_erase(&sealed_store));             // zeroed headers
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_EMPTY);
    CHECK_EQ(kind_of(&sealed_store, 1), CONFIG_SLOT_EMPTY);
    config_slot_info_t info[2];
    config_slot_info(&sealed_store, 0, &info[0]);
    config_slot_info(&sealed_store, 1, &info[1]);
    CHECK_EQ(config_in_use(info), -1);
    flash.slot[1][3] = 0x12;                        // neither erased nor blank, no magic
    CHECK_EQ(kind_of(&sealed_store, 1), CONFIG_SLOT_JUNK);
}

TEST(slot_info_sealed_pair_and_damage) {
    sos_config_t a;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&sealed_store, &a));          // slot 0, seq 1
    CHECK(config_save(&sealed_store, &a));          // slot 1, seq 2
    config_slot_info_t info[2];
    config_slot_info(&sealed_store, 0, &info[0]);
    config_slot_info(&sealed_store, 1, &info[1]);
    CHECK_EQ(info[0].kind, CONFIG_SLOT_SEALED);
    CHECK_EQ(info[1].kind, CONFIG_SLOT_SEALED);
    CHECK_EQ(info[0].seq, 1);
    CHECK_EQ(info[1].seq, 2);
    CHECK_EQ(info[1].format, 3);
    CHECK_EQ(info[1].length, rd32(1, 16));          // the stored bytes
    CHECK_EQ(config_in_use(info), 1);
    // A flipped payload byte in the older slot: its CRC.
    flash.slot[0][100] ^= 1;
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_BAD_CRC);
    flash.slot[0][100] ^= 1;
    // With its CRC made right again, the seal refuses it.
    flash.slot[0][100] ^= 1;
    fix_sealed_crc(0);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_UNOPENED);
    // An unknown format, or unknown flags.
    uint16_t v = 7;
    memcpy(flash.slot[0] + 4, &v, 2);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_BAD_HEADER);
    v = 1234;                                       // unknown flags (CRC right)
    memcpy(flash.slot[1] + 6, &v, 2);
    fix_crc(1);
    CHECK_EQ(kind_of(&sealed_store, 1), CONFIG_SLOT_BAD_HEADER);
}

TEST(slot_info_under_another_key_does_not_open) {
    sos_config_t a;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&sealed_store, &a));
    fake.key = 0x33;
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_UNOPENED);
    // And a store with no sealer can't open it either.
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_UNOPENED);
}

TEST(slot_info_out_of_bounds_contents) {
    sos_config_t a;
    blank_flash();
    sample(&a, "Net");
    CHECK(config_save(&store, &a));                 // plain, slot 0
    flash.slot[0][F3_HEADER + 2] = 0xff;            // the first field's length: past the end
    flash.slot[0][F3_HEADER + 3] = 0xff;
    fix_crc(0);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_INVALID);
}

TEST(slot_info_plain_refused_and_in_use_rules) {
    sos_config_t a;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&sealed_store, &a));          // sealed, slot 0, seq 1
    CHECK(config_save(&sealed_store, &a));          // sealed, slot 1, seq 2
    CHECK(config_save(&sealed_store, &a));          // sealed, slot 0, seq 3
    // Older firmware after a downgrade writes plain to slot 1 with seq 1 (it sees nothing).
    plain_record("Downgrade");
    config_slot_info_t info[2];
    config_slot_info(&sealed_store, 0, &info[0]);
    config_slot_info(&sealed_store, 1, &info[1]);
    CHECK_EQ(info[0].kind, CONFIG_SLOT_PLAIN);
    // plain_record() writes slot 0; whichever slot, the plain one is in use.
    CHECK_EQ(config_in_use(info), 0);
    // The same flash on a store that refuses plain: refused, and the sealed one is in use.
    config_slot_info(&secured_store, 0, &info[0]);
    config_slot_info(&secured_store, 1, &info[1]);
    CHECK_EQ(info[0].kind, CONFIG_SLOT_REFUSED);
    CHECK_EQ(info[1].kind, CONFIG_SLOT_SEALED);
    CHECK_EQ(config_in_use(info), 1);
    // Agrees with what loading takes.
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_PLAIN);
    CHECK_EQ(config_stored(&secured_store), CONFIG_STORED_SEALED);
}

TEST(slot_info_in_use_wraps_around) {
    config_slot_info_t info[2] = {
        {.kind = CONFIG_SLOT_SEALED, .seq = 0xffffffffu}, {.kind = CONFIG_SLOT_SEALED, .seq = 1},
    };
    CHECK_EQ(config_in_use(info), 1);
    info[1].kind = CONFIG_SLOT_BAD_CRC;
    CHECK_EQ(config_in_use(info), 0);
    CHECK(!strcmp(config_slot_kind_name(CONFIG_SLOT_BAD_CRC), "bad CRC"));
}

// --- format 3 header and the downgrade guard (docs/design/config-format.md §3) ----------------

static uint32_t fixed_now(void) {
    return 1764400000u;                         // 2025-11-29, any set clock
}

// The header carries the schema, the writer and the time; config_slot_info reports them.
TEST(format3_header_metadata) {
    sos_config_t a;
    config_store_t st = sealed_store;
    st.writer = "0123456789ab";                 // longer than the field: cut to 8
    st.now = fixed_now;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&st, &a));
    CHECK_MEM(flash.slot[0] + 20, "01234567", 8);
    CHECK_EQ(rd32(0, 28), fixed_now());
    config_slot_info_t info;
    config_slot_info(&st, 0, &info);
    CHECK_EQ(info.kind, CONFIG_SLOT_SEALED);
    CHECK_EQ(info.format, 3);
    CHECK(info.sealed);
    CHECK_EQ(info.schema, CONFIG_SCHEMA);
    CHECK_EQ(info.min_schema, CONFIG_SCHEMA_MIN_WRITE);
    CHECK(!strcmp(info.writer, "01234567"));
    CHECK_EQ(info.saved_at, fixed_now());
    // The writer and the time are associated data: changing them (CRC put right) breaks the seal.
    flash.slot[0][20] ^= 1;
    fix_crc(0);
    CHECK_EQ(kind_of(&st, 0), CONFIG_SLOT_UNOPENED);
    // No writer, no clock: zeroes.
    blank_flash();
    CHECK(config_save(&store, &a));
    config_slot_info(&store, 0, &info);
    CHECK_EQ(info.kind, CONFIG_SLOT_PLAIN);
    CHECK(!info.sealed);
    CHECK_EQ(info.writer[0], 0);
    CHECK_EQ(info.saved_at, 0);
}

// Headers that no format 3 writer makes are not records.
TEST(format3_bad_headers) {
    sos_config_t a;
    blank_flash();
    sample(&a, "Net");
    CHECK(config_save(&store, &a));
    static uint8_t good[CONFIG_SLOT_SIZE];
    memcpy(good, flash.slot[0], sizeof(good));
    struct { size_t at; uint16_t v; } bad16[] = {
        {6, 2},                                 // an unknown flag
        {12, 9},                                // schema 9: never written as format 3
        {12, 10},                               // schema 10 (stage 1's raw struct): no longer read
        {14, 0},                                // min_schema 0
        {14, CONFIG_SCHEMA + 1},                // min_schema above the schema
    };
    for (size_t i = 0; i < sizeof(bad16) / sizeof(bad16[0]); i++) {
        memcpy(flash.slot[0], good, sizeof(good));
        memcpy(flash.slot[0] + bad16[i].at, &bad16[i].v, 2);
        fix_crc(0);
        CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_BAD_HEADER);
    }
    uint32_t bad32[] = { CONFIG_SLOT_SIZE - F3_HEADER + 1, 0xffffffffu };
    for (size_t i = 0; i < sizeof(bad32) / sizeof(bad32[0]); i++) {
        memcpy(flash.slot[0], good, sizeof(good));
        memcpy(flash.slot[0] + 16, &bad32[i], 4);       // payload_len
        CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_BAD_HEADER);
    }
    memcpy(flash.slot[0], good, sizeof(good));
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_PLAIN);
}

// Make the format 3 record in `slot` look as newer firmware would write it: schema and
// min_schema as given, `extra` more payload bytes, sealed again if it was sealed.
static void make_newer(const config_store_t *st, unsigned slot, uint16_t schema,
                       uint16_t min_schema, size_t extra) {
    static uint8_t plain[CONFIG_SLOT_SIZE];
    uint8_t *r = flash.slot[slot];
    bool sealed = rd16(slot, 6) & 1;
    uint32_t stored = rd32(slot, 16);
    size_t len = sealed ? stored - SEALER_OVERHEAD : stored;
    memset(plain, 0x5a, sizeof(plain));                 // the newer fields
    if (sealed)
        CHECK(st->sealer->open(st->sealer->ctx, r, F3_AAD, r + F3_HEADER, stored, plain));
    else
        memcpy(plain, r + F3_HEADER, len);
    len += extra;
    uint32_t now_stored = (uint32_t)(len + (sealed ? SEALER_OVERHEAD : 0));
    CHECK(F3_HEADER + now_stored <= CONFIG_SLOT_SIZE);
    memcpy(r + 12, &schema, 2);
    memcpy(r + 14, &min_schema, 2);
    memcpy(r + 16, &now_stored, 4);
    memset(r + F3_HEADER, 0xff, CONFIG_SLOT_SIZE - F3_HEADER);
    if (sealed)
        CHECK(st->sealer->seal(st->sealer->ctx, r, F3_AAD, plain, len, r + F3_HEADER));
    else
        memcpy(r + F3_HEADER, plain, len);
    fix_crc(slot);
}

// A record from newer firmware is kept: not loaded, never written over, and the next save goes
// to the other slot, numbered above it (§3.3).
TEST(newer_record_is_kept_and_saves_go_elsewhere) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "newer");
    CHECK(config_save(&store, &a));                 // slot 0, seq 1
    CHECK(config_save(&store, &a));                 // slot 1, seq 2
    make_newer(&store, 0, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 40);
    uint32_t big = 50;
    memcpy(flash.slot[0] + 8, &big, 4);
    fix_crc(0);
    memset(flash.slot[1], 0xff, CONFIG_SLOT_SIZE);  // only the newer record
    static uint8_t newer[CONFIG_SLOT_SIZE];
    memcpy(newer, flash.slot[0], sizeof(newer));
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_NEWER);
    CHECK(!config_load(&store, &b, NULL));
    CHECK(!strcmp(b.hostname, "sos"));
    config_slot_info_t info;
    CHECK(config_newer_present(&store, &info));
    CHECK_EQ(info.schema, CONFIG_SCHEMA + 1);
    CHECK_EQ(info.seq, 50);
    CHECK(!config_needs_upgrade(&store));           // nothing loaded, nothing to upgrade
    // A save (setup on this firmware) goes to slot 1, numbered above the newer record.
    sample(&a, "older fw");
    CHECK(config_save(&store, &a));
    CHECK_MEM(flash.slot[0], newer, sizeof(newer));
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "older fw"));
    CHECK_EQ(slot_seq(1), 51);
    // The next save replaces the record in use (slot 1) in place: the newer one stays.
    strcpy(a.wifi[0].ssid, "again");
    CHECK(config_save(&store, &a));
    CHECK_MEM(flash.slot[0], newer, sizeof(newer));
    CHECK_EQ(slot_seq(1), 52);
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "again"));
    // Only config_erase (`config reset`) removes it.
    CHECK(config_erase(&store));
    CHECK(!config_newer_present(&store, NULL));
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_EMPTY);
}

// A newer schema loads when its min_schema is at most this firmware's (stage 2, §3.3); above
// it, the record is kept and not loaded.
TEST(newer_schema_loads_by_min_schema) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    CHECK(config_save(&store, &a));
    static uint8_t saved[CONFIG_SLOT_SIZE];
    memcpy(saved, flash.slot[0], sizeof(saved));
    make_newer(&store, 0, CONFIG_SCHEMA + 3, CONFIG_SCHEMA, 0);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_PLAIN);
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "x"));
    CHECK_EQ(b.carry_schema, CONFIG_SCHEMA + 3);
    CHECK_EQ(b.carry_min_schema, CONFIG_SCHEMA);
    memcpy(flash.slot[0], saved, sizeof(saved));
    make_newer(&store, 0, CONFIG_SCHEMA + 3, CONFIG_SCHEMA + 1, 0);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_NEWER);
}

// With both slots holding newer records, saves are refused and nothing is written.
TEST(both_slots_newer_refuses_saves) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    CHECK(config_save(&store, &a));
    CHECK(config_save(&store, &a));
    make_newer(&store, 0, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 0);
    make_newer(&store, 1, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 0);
    static uint8_t before[2][CONFIG_SLOT_SIZE];
    memcpy(before, flash.slot, sizeof(before));
    int writes = flash.writes;
    CHECK(!config_save(&store, &a));
    CHECK_EQ(flash.writes, writes);
    CHECK_MEM(flash.slot, before, sizeof(before));
    CHECK(!config_load(&store, &b, NULL));
}

// The rollback of §3.4: older firmware flashed after an upgrade finds the newer record and the
// one it wrote itself, loads its own, and saves over that one only.
TEST(downgrade_after_upgrade_loads_the_older_record) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "before upgrade");
    CHECK(config_save(&store, &a));                 // slot 0, seq 1: this firmware's
    strcpy(a.wifi[0].ssid, "after upgrade");
    CHECK(config_save(&store, &a));                 // slot 1, seq 2: as the newer firmware's
    make_newer(&store, 1, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 8);
    static uint8_t newer[CONFIG_SLOT_SIZE];
    memcpy(newer, flash.slot[1], sizeof(newer));
    CHECK(config_load(&store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "before upgrade"));
    strcpy(b.wifi[0].ssid, "changed on older");
    CHECK(config_save(&store, &b));                 // slot 0 again, in place
    CHECK_MEM(flash.slot[1], newer, sizeof(newer));
    CHECK_EQ(slot_seq(0), 3);                       // above the newer record's 2
    CHECK(config_load(&store, &a, NULL));
    CHECK(!strcmp(a.wifi[0].ssid, "changed on older"));
}

// A sealed record from newer firmware is kept only if it opens: one that doesn't is UNOPENED,
// as before format 3.
TEST(sealed_newer_record_must_open) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&sealed_store, &a));
    make_newer(&sealed_store, 0, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 300);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
    CHECK(!config_load(&sealed_store, &b, NULL));
    flash.slot[0][F3_HEADER + SEALER_NONCE_LEN + 3] ^= 1;
    fix_crc(0);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_UNOPENED);
    CHECK(!config_newer_present(&sealed_store, NULL));
}

// A plain newer record: refused on a secured board (no plain record is ever honoured there),
// kept on an open one, and not erased by the scrub or by a sealed save beside it.
TEST(plain_newer_record_and_the_scrub) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&store, &a));                 // plain, slot 0 (provisioning, newer tool)
    make_newer(&store, 0, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 0);
    CHECK_EQ(kind_of(&secured_store, 0), CONFIG_SLOT_REFUSED);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
    static uint8_t newer[CONFIG_SLOT_SIZE];
    memcpy(newer, flash.slot[0], sizeof(newer));
    CHECK(config_save(&sealed_store, &a));          // sealed, slot 1
    CHECK_MEM(flash.slot[0], newer, sizeof(newer));
    CHECK(config_scrub_plain(&sealed_store));
    CHECK_MEM(flash.slot[0], newer, sizeof(newer));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "Net"));
}


// Reviewer's case on #358: a legacy record kept for rollback beside a newer firmware's record
// (a later image migrated it into the other slot), then this firmware flashed back. The record
// loads, but isn't saved again at boot: that save would go in place, over the only copy older
// images can read (config_needs_upgrade is settings_init's D3 decision).
TEST(older_schema_beside_newer_is_not_resaved) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "older");
    CHECK(config_save(&sealed_store, &a));          // slot 0
    as_schema11(&sealed_store, 0);
    strcpy(a.wifi[0].ssid, "migrated");
    CHECK(config_save(&sealed_store, &a));          // slot 1: the later image's save
    make_newer(&sealed_store, 1, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 16);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_SEALED);
    CHECK_EQ(kind_of(&sealed_store, 1), CONFIG_SLOT_NEWER);
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK(!strcmp(b.wifi[0].ssid, "older"));
    CHECK(!config_needs_upgrade(&sealed_store));
    // Without the newer record beside it, the same schema 11 record is saved again.
    blank_flash();
    sample(&a, "older");
    CHECK(config_save(&sealed_store, &a));
    as_schema11(&sealed_store, 0);
    CHECK(config_needs_upgrade(&sealed_store));
}

// A newer record may use a flag this firmware doesn't know: still kept (§3.3). On this
// firmware's own schema an unknown flag is a bad header (format3_bad_headers).
TEST(newer_record_with_unknown_flag_is_kept) {
    sos_config_t a;
    blank_flash();
    sample(&a, "x");
    CHECK(config_save(&store, &a));
    make_newer(&store, 0, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 0);
    uint16_t flags = 0x4;
    memcpy(flash.slot[0] + 6, &flags, 2);
    fix_crc(0);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_NEWER);
    CHECK(config_save(&store, &a));                 // goes to slot 1
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_NEWER);
}

// A plain record in use (provisioning, or older firmware) beside a sealed newer one: sealing it
// goes in place, and the newer record survives, the post-seal erase included (it isn't plain).
TEST(plain_sealed_in_place_beside_sealed_newer) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&sealed_store, &a));          // sealed, slot 0
    static uint8_t sealed_rec[CONFIG_SLOT_SIZE];
    memcpy(sealed_rec, flash.slot[0], sizeof(sealed_rec));
    memset(flash.slot[0], 0xff, CONFIG_SLOT_SIZE);
    strcpy(a.wifi[0].ssid, "provisioned");
    CHECK(config_save(&store, &a));                 // plain, slot 0 ...
    memcpy(flash.slot[1], flash.slot[0], CONFIG_SLOT_SIZE);     // ... moved to slot 1
    memcpy(flash.slot[0], sealed_rec, sizeof(sealed_rec));
    make_newer(&sealed_store, 0, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 64);
    static uint8_t newer[CONFIG_SLOT_SIZE];
    memcpy(newer, flash.slot[0], sizeof(newer));
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
    CHECK_EQ(config_stored(&sealed_store), CONFIG_STORED_PLAIN);
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK(config_save(&sealed_store, &b));          // sealed, in place in slot 1
    CHECK_MEM(flash.slot[0], newer, sizeof(newer));
    CHECK_EQ(slot_version(1), 2);
    CHECK(!slot_contains(1, "correct horse"));
    CHECK(config_scrub_plain(&sealed_store));
    CHECK_MEM(flash.slot[0], newer, sizeof(newer));
    CHECK(config_load(&sealed_store, &a, NULL));
    CHECK(!strcmp(a.wifi[0].ssid, "provisioned"));
}

// A slot blanked by firmware before format 3 (16 zero bytes, then erased flash) reads as empty,
// as it does after config_erase today.
TEST(legacy_blanked_slot_is_empty) {
    blank_flash();
    memset(flash.slot[0], 0, 16);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_EMPTY);
    CHECK(config_erase(&store));
    CHECK(slot_is_blanked(0) && slot_is_blanked(1));
    CHECK_EQ(kind_of(&store, 1), CONFIG_SLOT_EMPTY);
}

// --- schema 11: tag-length-value (docs/design/config-format.md §4.1, #351 stage 2) -------------

// The tag table: ids unique and in 14 bits; every bytes field says whether it holds key
// material, and every one that does may only be stored sealed (a secret field added without
// CONFIG_TAG_SECRET would be written plain on open boards).
TEST(tlv_table_rules) {
    for (size_t i = 0; i < config_tlv_field_count; i++) {
        const config_tlv_field_t *f = &config_tlv_fields[i];
        CHECK(CONFIG_TAG_ID(f->tag) != 0);
        CHECK(!((f->tag & CONFIG_TAG_SECRET) && (f->tag & CONFIG_TAG_PROVISION)));
        for (size_t j = 0; j < i; j++)
            CHECK(CONFIG_TAG_ID(config_tlv_fields[j].tag) != CONFIG_TAG_ID(f->tag));
        // Every bytes field says whether it holds key material; a field of any kind that does
        // (a future string secret such as a mail password, design §4) may only be sealed.
        if (f->kind == CONFIG_TLV_BYTES)
            CHECK(f->key_material == CONFIG_TLV_KM_NO || f->key_material == CONFIG_TLV_KM_YES);
        CHECK(f->key_material <= CONFIG_TLV_KM_YES);
        if (f->key_material == CONFIG_TLV_KM_YES)
            CHECK(f->tag & CONFIG_TAG_SECRET);
        CHECK(f->offset + f->size <= offsetof(sos_config_t, carry_schema));
    }
    // The fields the plain/sealed rules name (config.h) carry the right flags.
    static const struct { size_t offset; uint16_t flag; } rules[] = {
        {offsetof(sos_config_t, owner_secret), CONFIG_TAG_SECRET},
        {offsetof(sos_config_t, console_iterations), CONFIG_TAG_SECRET},
        {offsetof(sos_config_t, console_salt), CONFIG_TAG_SECRET},
        {offsetof(sos_config_t, console_verifier), CONFIG_TAG_SECRET},
        {offsetof(sos_config_t, console_password), CONFIG_TAG_PROVISION},
    };
    for (size_t r = 0; r < sizeof(rules) / sizeof(rules[0]); r++) {
        bool found = false;
        for (size_t i = 0; i < config_tlv_field_count; i++)
            if (config_tlv_fields[i].offset == rules[r].offset) {
                found = true;
                CHECK(config_tlv_fields[i].tag & rules[r].flag);
            }
        CHECK(found);
    }
    // Every byte of the configuration belongs to a field in the table (padding aside): a new
    // field without an entry would be silently dropped by every save.
    // (key_count is the keys' count, not a field of its own.)
    static uint8_t covered[offsetof(sos_config_t, carry_schema)];
    memset(covered, 0, sizeof(covered));
    for (size_t i = 0; i < config_tlv_field_count; i++)
        memset(covered + config_tlv_fields[i].offset, 1, config_tlv_fields[i].size);
    // key_count, and the padding the compiler puts after it before keys[].
    memset(covered + offsetof(sos_config_t, key_count), 1,
           offsetof(sos_config_t, keys) - offsetof(sos_config_t, key_count));
    // user_count, and the padding before users[] and after next_uid.
    memset(covered + offsetof(sos_config_t, user_count), 1,
           offsetof(sos_config_t, users) - offsetof(sos_config_t, user_count));
    // group_count, and the padding before groups[] and after it.
    memset(covered + offsetof(sos_config_t, group_count), 1,
           offsetof(sos_config_t, groups) - offsetof(sos_config_t, group_count));
    // The padding the compiler may put between owner_secret and console_iterations (a u32).
    size_t owner_end = offsetof(sos_config_t, owner_secret) + sizeof(((sos_config_t *)0)->owner_secret);
    memset(covered + owner_end, 1, offsetof(sos_config_t, console_iterations) - owner_end);
    // The padding between the last field (sd_card_detect, one byte) and carry_schema.
    size_t last_end = offsetof(sos_config_t, sd_card_detect) + 1;
    memset(covered + last_end, 1, offsetof(sos_config_t, carry_schema) - last_end);
    unsigned uncovered = 0;
    for (size_t i = 0; i < sizeof(covered); i++)
        if (!covered[i])
            uncovered++;
    CHECK_EQ(uncovered, 0);
}

// The longest payload fits a slot, sealed, with the header.
TEST(tlv_worst_case_fits) {
    CHECK(config_tlv_worst_case() <= CONFIG_SLOT_SIZE - F3_HEADER - SEALER_OVERHEAD);
    CHECK_EQ(config_tlv_worst_case(), CONFIG_TLV_WORST_CASE);  // the compile-time check's sum
}

// A configuration with every field at its longest and every list full.
static void fill_everything(sos_config_t *c) {
    config_defaults(c);
    memset(c->wifi[0].ssid, 'S', CONFIG_SSID_MAX);
    memset(c->wifi[0].password, 'p', CONFIG_PASSWORD_MAX);
    memset(c->hostname, 0, sizeof(c->hostname));
    memset(c->hostname, 'h', CONFIG_HOSTNAME_MAX);
    for (unsigned i = 0; i < CONFIG_MAX_KEYS; i++) {
        c->keys[i].len = CONFIG_KEY_BLOB_MAX;
        memset(c->keys[i].blob, (int)(0x10 + i), CONFIG_KEY_BLOB_MAX);
        memset(c->keys[i].comment, (int)('a' + i), CONFIG_KEY_COMMENT_MAX);
    }
    c->key_count = CONFIG_MAX_KEYS;
    // Seven users with names of the longest length, every key listed for all of them and root.
    for (unsigned i = 0; i < CONFIG_MAX_USERS; i++) {
        char name[CONFIG_USER_NAME_MAX + 1];
        memset(name, (int)('a' + i), CONFIG_USER_NAME_MAX);
        name[CONFIG_USER_NAME_MAX] = 0;
        CHECK(config_user_add(c, name, NULL) == NULL);
    }
    for (unsigned i = 0; i < CONFIG_MAX_KEYS; i++) {
        c->keys[i].uid_count = CONFIG_KEY_USERS_MAX;
        for (unsigned j = 0; j < CONFIG_KEY_USERS_MAX; j++)
            c->keys[i].uids[j] = j ? c->users[j - 1].uid : CONFIG_UID_ROOT;
    }
    // Eight groups with names of the longest length and every user in each.
    for (unsigned i = 0; i < CONFIG_MAX_GROUPS; i++) {
        char name[CONFIG_GROUP_NAME_MAX + 1];
        memset(name, (int)('h' + i), CONFIG_GROUP_NAME_MAX);
        name[CONFIG_GROUP_NAME_MAX] = 0;
        CHECK(config_group_add(c, name, NULL) == NULL);
        for (unsigned j = 0; j < CONFIG_GROUP_MEMBERS_MAX; j++)
            c->groups[i].members[c->groups[i].member_count++] = c->users[j].uid;
    }
    c->ntp_sync_hours = CONFIG_NTP_SYNC_HOURS_MAX;
    memset(c->ntp_server, 'n', CONFIG_NTP_SERVER_MAX);
    memset(c->certs_hash, 0xc5, sizeof(c->certs_hash));
    c->wifi_powersave = 1;
    c->rtc_offset = CONFIG_RTC_OFFSET_MIN;
    strcpy(c->wifi_country, "ES");
    memset(c->owner_secret, 0x0e, sizeof(c->owner_secret));
    c->console_iterations = CONFIG_CONSOLE_ITERATIONS_MAX;
    memset(c->console_salt, 0x5a, sizeof(c->console_salt));
    memset(c->console_verifier, 0x7e, sizeof(c->console_verifier));
    memset(c->console_password, 'w', CONFIG_CONSOLE_PW_MAX);
    c->glitch_detector = CONFIG_GLITCH_DETECTOR_MAX;
    c->temp_offset = -CONFIG_TEMP_OFFSET_MAX;
    for (unsigned i = 0; i < CONFIG_WIFI_EXTRA; i++) {
        memset(c->wifi[1 + i].ssid, (int)('A' + i), CONFIG_SSID_MAX);
        memset(c->wifi[1 + i].password, (int)('q' + i), CONFIG_PASSWORD_MAX);
    }
    c->log_rotate_days = CONFIG_LOG_ROTATE_DAYS_MAX;
    c->log_rotate_minute = CONFIG_LOG_ROTATE_MINUTE_MAX;
    memset(c->tz_name, 'z', CONFIG_TZ_NAME_MAX);
    memset(c->tz_rule, 'r', CONFIG_TZ_RULE_MAX);
    c->httpd_on = 1;
}

// Every field round-trips; a plain record leaves out the owner secret and the verifier, a
// sealed one the console password (the rules config.h states, now the tags' flags).
TEST(tlv_round_trip_everything) {
    static sos_config_t a, b, want;
    sealed_start();
    fill_everything(&a);
    CHECK(config_save(&sealed_store, &a));
    CHECK(rd32(0, 16) <= config_tlv_worst_case() + SEALER_OVERHEAD);
    CHECK(config_load(&sealed_store, &b, NULL));
    want = a;
    memset(want.console_password, 0, sizeof(want.console_password));
    CHECK_MEM(&b, &want, sizeof(b));

    blank_flash();
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    want = a;
    config_strip_plain(&want);
    CHECK_MEM(&b, &want, sizeof(b));
    CHECK(!slot_contains(0, "\x0e\x0e\x0e\x0e"));   // the owner secret isn't in the record
}

// A format 3 record of `schema`/`min_schema` around a payload given as bytes, plain or sealed
// (through st's sealer), sequence number seq.
static void put_tlv(const config_store_t *st, unsigned slot, const uint8_t *payload, size_t len,
                    uint16_t schema, uint16_t min_schema, uint32_t seq) {
    static uint8_t rec[CONFIG_SLOT_SIZE];
    bool sealed = st->sealer != NULL;
    memset(rec, 0xff, sizeof(rec));
    uint32_t magic = 0x43534f53u, stored = (uint32_t)len + (sealed ? SEALER_OVERHEAD : 0);
    uint16_t format = 3, flags = sealed ? 1 : 0;
    memcpy(rec, &magic, 4);
    memcpy(rec + 4, &format, 2);
    memcpy(rec + 6, &flags, 2);
    memcpy(rec + 8, &seq, 4);
    memcpy(rec + 12, &schema, 2);
    memcpy(rec + 14, &min_schema, 2);
    memcpy(rec + 16, &stored, 4);
    memset(rec + 20, 0, 12);
    if (sealed)
        CHECK(st->sealer->seal(st->sealer->ctx, rec, F3_AAD, payload, len, rec + F3_HEADER));
    else
        memcpy(rec + F3_HEADER, payload, len);
    memcpy(flash.slot[slot], rec, sizeof(rec));
    fix_crc(slot);
}

// Payload builder for the tests below.
typedef struct {
    uint8_t b[CONFIG_SLOT_SIZE];
    size_t n;
} tlv_buf_t;

static void tlv_add(tlv_buf_t *t, uint16_t tag, const void *v, size_t len) {
    CHECK(t->n + 4 + len <= sizeof(t->b));
    t->b[t->n++] = (uint8_t)tag;
    t->b[t->n++] = (uint8_t)(tag >> 8);
    t->b[t->n++] = (uint8_t)len;
    t->b[t->n++] = (uint8_t)(len >> 8);
    memcpy(t->b + t->n, v, len);
    t->n += len;
}

static void tlv_str(tlv_buf_t *t, uint16_t tag, const char *s) {
    tlv_add(t, tag, s, strlen(s));
}

// The minimum of a usable record: a network and a hostname.
static void tlv_base(tlv_buf_t *t) {
    t->n = 0;
    tlv_str(t, 1, "HomeNet");
    tlv_str(t, 2, "correct horse");
    tlv_str(t, 3, "pico");
    tlv_str(t, 4, "admin");
}

static unsigned load_tlv(const config_store_t *st, const tlv_buf_t *t, sos_config_t *c,
                         bool *loaded) {
    put_tlv(st, 0, t->b, t->n, 11, 11, 1);
    memset(flash.slot[1], 0xff, CONFIG_SLOT_SIZE);
    unsigned repaired = 99;
    *loaded = config_load_repaired(st, c, NULL, &repaired);
    return repaired;
}

// A value out of its bounds, or of the wrong size, loads as the default and is reported; the
// rest of the record loads (design D6).
TEST(tlv_field_repair) {
    static const struct { uint16_t tag; uint8_t v[4]; size_t len; } bad[] = {
        {6, {0x10, 0x27}, 2},           // ntp_sync_hours 10000
        {6, {24}, 1},                   // ntp_sync_hours, one byte
        {9, {2}, 1},                    // wifi_powersave 2
        {10, {100}, 1},                 // rtc_offset 100
        {11, {'u', 's'}, 2},            // country, not capitals
        {17, {10}, 1},                  // glitch_detector 10
        {18, {0xe8, 0x03}, 2},          // temp_offset 1000
        {20, {0x00, 0x04}, 2},          // log_rotate_days 1024
        {21, {0xa0, 0x05}, 2},          // log_rotate_minute 1440
        {24, {31}, 1},                  // sd_card_detect 31 (GPIO30: no such pin)
        {24, {18}, 1},                  // sd_card_detect 18: GPIO17, the SD card's CS
        {24, {6}, 1},                   // sd_card_detect 6: GPIO5, the RTC's I2C
        {7, {'a', '.', '.', 'b'}, 4},   // ntp_server with an empty label
        {7, {'a', 0, 'b'}, 3},          // a NUL inside a string
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        static tlv_buf_t t;
        sos_config_t c;
        bool loaded;
        blank_flash();
        tlv_base(&t);
        tlv_add(&t, bad[i].tag, bad[i].v, bad[i].len);
        CHECK_EQ(load_tlv(&store, &t, &c, &loaded), CONFIG_REPAIRED_FIELDS);
        CHECK(loaded);
        CHECK(!strcmp(c.wifi[0].ssid, "HomeNet"));
        CHECK(!strcmp(c.hostname, "pico"));
        CHECK_EQ(c.ntp_sync_hours, 0);
        CHECK_EQ(c.wifi_powersave, 0);
        CHECK_EQ(c.rtc_offset, 0);
        CHECK_EQ(c.wifi_country[0], 0);
        CHECK_EQ(c.glitch_detector, 0);
        CHECK_EQ(c.temp_offset, 0);
        CHECK_EQ(c.ntp_server[0], 0);
        CHECK_EQ(c.sd_card_detect, 0);
    }
    // A string longer than its field, a key entry that doesn't parse, a network beside no
    // first network: each dropped, the rest kept.
    static tlv_buf_t t;
    sos_config_t c;
    bool loaded;
    blank_flash();
    tlv_base(&t);
    char longhost[CONFIG_HOSTNAME_MAX + 2];
    memset(longhost, 'h', sizeof(longhost) - 1);
    longhost[sizeof(longhost) - 1] = 0;
    t.n = 0;
    tlv_str(&t, 1, "HomeNet");
    tlv_str(&t, 3, longhost);
    tlv_str(&t, 4, "admin");
    uint8_t key_bad[] = { 200, 1, 2, 3 };       // blob length past the value
    tlv_add(&t, 36, key_bad, sizeof(key_bad));
    uint8_t key_ok[] = { 3, 1, 2, 3, 2, 'c', 'm', 0, 0 };     // blob, comment, listed for root
    tlv_add(&t, 36, key_ok, sizeof(key_ok));
    CHECK_EQ(load_tlv(&store, &t, &c, &loaded), CONFIG_REPAIRED_FIELDS | CONFIG_REPAIRED_HOSTNAME);
    CHECK(loaded);
    CHECK(!strcmp(c.hostname, "sos"));
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.keys[0].len, 3);
    CHECK(!strcmp(c.keys[0].comment, "cm"));
    t.n = 0;
    tlv_str(&t, 4, "admin");
    uint8_t net[] = { 4, 'n', 'e', 't', '2', 'p', 'a', 's', 's', 'w', 'o', 'r', 'd' };
    tlv_add(&t, 19, net, sizeof(net));          // no wifi_ssid (nor a hostname)
    CHECK_EQ(load_tlv(&store, &t, &c, &loaded), CONFIG_REPAIRED_FIELDS | CONFIG_REPAIRED_HOSTNAME);
    CHECK_EQ(config_wifi_count(&c), 0);
    // A record that is fine reports nothing.
    tlv_base(&t);
    tlv_add(&t, 19, net, sizeof(net));
    CHECK_EQ(load_tlv(&store, &t, &c, &loaded), 0);
    CHECK_EQ(config_wifi_count(&c), 2);
}

// A malformed list makes the whole record no record.
TEST(tlv_bad_structure) {
    static tlv_buf_t t;
    sos_config_t c;
    bool loaded;
    const uint8_t one = 1;
    // A length past the end.
    blank_flash();
    tlv_base(&t);
    t.b[t.n++] = 9;
    t.b[t.n++] = 0;
    t.b[t.n++] = 5;
    t.b[t.n++] = 0;
    t.b[t.n++] = 1;
    load_tlv(&store, &t, &c, &loaded);
    CHECK(!loaded);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_INVALID);
    // Three bytes left over: not even a tag and a length.
    tlv_base(&t);
    t.b[t.n++] = 1;
    t.b[t.n++] = 0;
    t.b[t.n++] = 0;
    load_tlv(&store, &t, &c, &loaded);
    CHECK(!loaded);
    // A field twice.
    tlv_base(&t);
    tlv_str(&t, 3, "again");
    load_tlv(&store, &t, &c, &loaded);
    CHECK(!loaded);
    // A known field under other flags (the owner secret without CONFIG_TAG_SECRET).
    tlv_base(&t);
    uint8_t secret[32] = { 1 };
    tlv_add(&t, 12, secret, sizeof(secret));
    load_tlv(&store, &t, &c, &loaded);
    CHECK(!loaded);
    // More keys, or more networks, than there is room for.
    tlv_base(&t);
    uint8_t key[] = { 1, 7 };
    for (unsigned i = 0; i <= CONFIG_MAX_KEYS; i++)
        tlv_add(&t, 5, key, sizeof(key));
    load_tlv(&store, &t, &c, &loaded);
    CHECK(!loaded);
    tlv_base(&t);
    uint8_t net[] = { 1, 'n' };
    for (unsigned i = 0; i <= CONFIG_WIFI_EXTRA; i++)
        tlv_add(&t, 19, net, sizeof(net));
    load_tlv(&store, &t, &c, &loaded);
    CHECK(!loaded);
    // Empty is fine: all defaults.
    t.n = 0;
    load_tlv(&store, &t, &c, &loaded);
    CHECK(loaded);
    CHECK(!strcmp(c.hostname, "sos"));
    (void)one;
}

// A plain record holding a sealed-only field, or a sealed one holding the provisioning
// password: the field is dropped, the rest loads.
TEST(tlv_fields_of_the_wrong_kind_are_dropped) {
    static tlv_buf_t t;
    sos_config_t c;
    bool loaded;
    uint8_t secret[32];
    memset(secret, 0x42, sizeof(secret));
    blank_flash();
    tlv_base(&t);
    tlv_add(&t, 12 | CONFIG_TAG_SECRET, secret, sizeof(secret));
    uint8_t it[4] = { 0xa0, 0x0f, 0, 0 };
    tlv_add(&t, 13 | CONFIG_TAG_SECRET, it, sizeof(it));
    load_tlv(&store, &t, &c, &loaded);
    CHECK(loaded);
    CHECK(owner_is_zero(&c));
    CHECK_EQ(c.console_iterations, 0);
    sealed_start();
    tlv_base(&t);
    tlv_str(&t, 16 | CONFIG_TAG_PROVISION, "open sesame 123");
    tlv_add(&t, 12 | CONFIG_TAG_SECRET, secret, sizeof(secret));
    load_tlv(&sealed_store, &t, &c, &loaded);
    CHECK(loaded);
    CHECK_EQ(c.console_password[0], 0);
    CHECK_EQ(c.owner_secret[0], 0x42);
}

// Fields a newer schema added are carried through load and save (D5), under the same
// plain/sealed rules, and the record keeps the newer schema.
TEST(tlv_unknown_fields_are_carried) {
    static tlv_buf_t t;
    sos_config_t c, d;
    sealed_start();
    tlv_base(&t);
    tlv_str(&t, 300, "a newer setting");
    tlv_str(&t, 301 | CONFIG_TAG_SECRET, "a newer secret");
    tlv_str(&t, 302 | CONFIG_TAG_PROVISION, "provision me");
    put_tlv(&sealed_store, 0, t.b, t.n, 14, 11, 5);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_SEALED);
    CHECK(config_load(&sealed_store, &c, NULL));
    CHECK_EQ(c.carry_schema, 14);
    CHECK_EQ(c.carry_min_schema, 11);
    CHECK(c.carry_len > 0);
    // Saved sealed: the newer firmware's fields come back, the provisioning one doesn't.
    strcpy(c.hostname, "changed");
    CHECK(config_save(&sealed_store, &c));          // slot 1
    CHECK_EQ(rd16(1, 12), 14);
    CHECK_EQ(rd16(1, 14), CONFIG_SCHEMA_MIN_WRITE);        // its fields and this firmware's: 13
    CHECK(config_load(&sealed_store, &d, NULL));
    CHECK(!strcmp(d.hostname, "changed"));
    CHECK_EQ(d.carry_len, c.carry_len);
    CHECK_MEM(d.carry, c.carry, c.carry_len);
    static uint8_t opened[CONFIG_SLOT_SIZE];
    uint32_t stored = rd32(1, 16);
    CHECK(fake_open(&fake, flash.slot[1], F3_AAD, flash.slot[1] + F3_HEADER, stored, opened));
    bool setting = false, secret = false, provision = false;
    for (size_t i = 0; i + 12 <= stored - SEALER_OVERHEAD; i++) {
        setting = setting || !memcmp(opened + i, "a newer setting", 15);
        secret = secret || !memcmp(opened + i, "a newer secret", 14);
        provision = provision || !memcmp(opened + i, "provision me", 12);
    }
    CHECK(setting && secret && !provision);
    // Saved plain (the provisioning tool's store): the secret one is left out.
    blank_flash();
    CHECK(config_save(&store, &d));
    CHECK(slot_contains(0, "a newer setting"));
    CHECK(!slot_contains(0, "a newer secret"));
    CHECK_EQ(rd16(0, 12), 14);
}

// The card-detect pin (#191, tag 24): stored plus one, so a 0 means "not wired"; saved and
// loaded, sealed and plain; absent means off. Older firmware carries the tag as an unknown field
// (tlv_unknown_fields_are_carried), so no schema bump.
TEST(tlv_sd_card_detect) {
    static tlv_buf_t t;
    sos_config_t c;
    bool loaded;
    blank_flash();
    tlv_base(&t);
    CHECK_EQ(load_tlv(&store, &t, &c, &loaded), 0);
    CHECK(loaded);
    CHECK_EQ(c.sd_card_detect, 0);                  // absent: off
    for (unsigned v = 3; v <= CONFIG_SD_CARD_DETECT_MAX; v += 13) {      // GPIO2, GPIO15
        uint8_t b = (uint8_t)v;
        blank_flash();
        tlv_base(&t);
        tlv_add(&t, 24, &b, 1);
        CHECK_EQ(load_tlv(&store, &t, &c, &loaded), 0);
        CHECK(loaded && c.sd_card_detect == v);
        sos_config_t d;
        sealed_start();
        CHECK(config_save(&sealed_store, &c));
        CHECK(config_load(&sealed_store, &d, NULL));
        CHECK_EQ(d.sd_card_detect, v);
    }
    blank_flash();
    sos_config_t e;
    config_defaults(&e);
    e.sd_card_detect = CONFIG_SD_CARD_DETECT_MAX + 1;   // out of bounds: not saved
    CHECK(!config_save(&store, &e));
    e.sd_card_detect = 17 + 1;                          // GPIO17, SPI0's CS: not saved
    CHECK(!config_save(&store, &e));
    // The reserved pins (#445 review): every board's UART0, I2C0, SPI0 and CYW43 pins.
    static const unsigned owned[] = {0, 1, 4, 5, 16, 17, 18, 19, 23, 24, 25, 29};
    for (size_t i = 0; i < sizeof(owned) / sizeof(owned[0]); i++) {
        CHECK(pins_reserved(owned[i]) != NULL);
        CHECK(!config_sd_card_detect_ok(owned[i] + 1));
    }
    CHECK(pins_reserved(15) == NULL && config_sd_card_detect_ok(16));
    CHECK(pins_reserved(2) == NULL && config_sd_card_detect_ok(3));
    CHECK(config_sd_card_detect_ok(0));
}

// Write grouping's four settings (#1324, tags 30 to 33): 0 or absent means the board's default;
// saved and loaded, sealed and plain; a value out of its range isn't saved, and one found in a
// record goes back to unset alone. Older firmware carries the tags as unknown fields, so no
// schema bump.
TEST(tlv_ext4_group) {
    static tlv_buf_t t;
    sos_config_t c, d;
    bool loaded;
    blank_flash();
    tlv_base(&t);
    CHECK_EQ(load_tlv(&store, &t, &c, &loaded), 0);
    CHECK(loaded);
    CHECK(!c.ext4_group_mode && !c.ext4_group_kb && !c.ext4_group_ms && !c.ext4_group_blocks);
    // Each range's two ends, through a plain record and a sealed save.
    static const struct {
        uint8_t mode, blocks;
        uint16_t kb, ms;
    } ok[] = {
        {CONFIG_EXT4_GROUP_OFF, CONFIG_EXT4_GROUP_BLOCKS_MIN, CONFIG_EXT4_GROUP_KB_MIN,
         CONFIG_EXT4_GROUP_MS_MIN},
        {CONFIG_EXT4_GROUP_SYNC, CONFIG_EXT4_GROUP_BLOCKS_MAX, CONFIG_EXT4_GROUP_KB_MAX,
         CONFIG_EXT4_GROUP_MS_MAX},
        {CONFIG_EXT4_GROUP_CLOSE, 0, 1024, 0},                  // some set, some not
    };
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        uint8_t kb[2] = {(uint8_t)ok[i].kb, (uint8_t)(ok[i].kb >> 8)};
        uint8_t ms[2] = {(uint8_t)ok[i].ms, (uint8_t)(ok[i].ms >> 8)};
        blank_flash();
        tlv_base(&t);
        tlv_add(&t, 30, &ok[i].mode, 1);
        tlv_add(&t, 31, kb, 2);
        tlv_add(&t, 32, ms, 2);
        tlv_add(&t, 33, &ok[i].blocks, 1);
        CHECK_EQ(load_tlv(&store, &t, &c, &loaded), 0);
        CHECK(loaded && c.ext4_group_mode == ok[i].mode && c.ext4_group_kb == ok[i].kb &&
              c.ext4_group_ms == ok[i].ms && c.ext4_group_blocks == ok[i].blocks);
        sealed_start();
        CHECK(config_save(&sealed_store, &c));
        CHECK(config_load(&sealed_store, &d, NULL));
        CHECK(d.ext4_group_mode == ok[i].mode && d.ext4_group_kb == ok[i].kb &&
              d.ext4_group_ms == ok[i].ms && d.ext4_group_blocks == ok[i].blocks);
    }
    // Out of range: not saved.
    blank_flash();
    sos_config_t e;
    config_defaults(&e);
    CHECK(config_ext4_group_ok(&e));
    e.ext4_group_mode = CONFIG_EXT4_GROUP_MODE_MAX + 1;
    CHECK(!config_save(&store, &e));
    e.ext4_group_mode = 0;
    e.ext4_group_kb = CONFIG_EXT4_GROUP_KB_MIN - 1;
    CHECK(!config_save(&store, &e));
    e.ext4_group_kb = CONFIG_EXT4_GROUP_KB_MAX + 1;
    CHECK(!config_save(&store, &e));
    e.ext4_group_kb = 0;
    e.ext4_group_ms = CONFIG_EXT4_GROUP_MS_MIN - 1;
    CHECK(!config_save(&store, &e));
    e.ext4_group_ms = CONFIG_EXT4_GROUP_MS_MAX + 1;
    CHECK(!config_save(&store, &e));
    e.ext4_group_ms = 0;
    e.ext4_group_blocks = CONFIG_EXT4_GROUP_BLOCKS_MIN - 1;
    CHECK(!config_save(&store, &e));
    e.ext4_group_blocks = CONFIG_EXT4_GROUP_BLOCKS_MAX + 1;
    CHECK(!config_save(&store, &e));
    e.ext4_group_blocks = 0;
    CHECK(config_save(&store, &e));
    // Out of range in a record: that field alone goes back to unset, and the load says so.
    uint8_t bad_blocks = CONFIG_EXT4_GROUP_BLOCKS_MAX + 1, mode = CONFIG_EXT4_GROUP_CLOSE;
    uint8_t kb[2] = {0x00, 0x02};                               // 512
    blank_flash();
    tlv_base(&t);
    tlv_add(&t, 30, &mode, 1);
    tlv_add(&t, 31, kb, 2);
    tlv_add(&t, 33, &bad_blocks, 1);
    CHECK_EQ(load_tlv(&store, &t, &c, &loaded), CONFIG_REPAIRED_FIELDS);
    CHECK(loaded);
    CHECK_EQ(c.ext4_group_blocks, 0);
    CHECK_EQ(c.ext4_group_mode, CONFIG_EXT4_GROUP_CLOSE);
    CHECK_EQ(c.ext4_group_kb, 512);
}

// The SD card's clock (tag 39, tenths of a MHz): absent means the default; its range's ends load
// and save; one outside it isn't saved, and in a record goes back to unset alone.
TEST(tlv_sd_clock) {
    static tlv_buf_t t;
    sos_config_t c, d;
    bool loaded;
    blank_flash();
    tlv_base(&t);
    CHECK_EQ(load_tlv(&store, &t, &c, &loaded), 0);
    CHECK(loaded && c.sd_clock == 0);
    static const uint16_t ok[] = {CONFIG_SD_CLOCK_MIN, 375, CONFIG_SD_CLOCK_MAX};
    for (size_t i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
        uint8_t v[2] = {(uint8_t)ok[i], (uint8_t)(ok[i] >> 8)};
        blank_flash();
        tlv_base(&t);
        tlv_add(&t, 39, v, 2);
        CHECK_EQ(load_tlv(&store, &t, &c, &loaded), 0);
        CHECK(loaded && c.sd_clock == ok[i]);
        sealed_start();
        CHECK(config_save(&sealed_store, &c));
        CHECK(config_load(&sealed_store, &d, NULL));
        CHECK_EQ(d.sd_clock, ok[i]);
    }
    static const uint16_t bad[] = {1, CONFIG_SD_CLOCK_MIN - 1, CONFIG_SD_CLOCK_MAX + 1, 65535};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        blank_flash();
        config_defaults(&c);
        c.sd_clock = bad[i];
        CHECK(!config_save(&store, &c));
        uint8_t v[2] = {(uint8_t)bad[i], (uint8_t)(bad[i] >> 8)}, mode = CONFIG_EXT4_GROUP_CLOSE;
        blank_flash();
        tlv_base(&t);
        tlv_add(&t, 30, &mode, 1);
        tlv_add(&t, 39, v, 2);
        CHECK_EQ(load_tlv(&store, &t, &c, &loaded), CONFIG_REPAIRED_FIELDS);
        CHECK(loaded && c.sd_clock == 0 && c.ext4_group_mode == CONFIG_EXT4_GROUP_CLOSE);
    }
}

// The other clocks (tags 40 to 42, a byte each): the same, and none takes the others with it.
TEST(tlv_other_clocks) {
    static tlv_buf_t t;
    sos_config_t c, d;
    bool loaded;
    static const struct {
        uint8_t sys, psram, wifi;
        bool sys_ok, psram_ok, wifi_ok;
    } v[] = {
        {0x01, CONFIG_PSRAM_CLOCK_MIN, CONFIG_WIFI_CLOCK_MIN, true, true, true},
        {0x22, CONFIG_PSRAM_CLOCK_MAX, CONFIG_WIFI_CLOCK_MAX, true, true, true},
        {0x03, 75, 25, false, true, true},                      // no such clock
        {0x32, 75, 25, false, true, true},                      // no such state
        {0x10, 75, 25, false, true, true},                      // the default with a state
        {0x12, CONFIG_PSRAM_CLOCK_MAX + 1, 25, true, false, true},
        {0x12, 75, CONFIG_WIFI_CLOCK_MAX + 1, true, true, false},
        {0xff, 1, 1, false, false, false},
    };
    for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        bool all = v[i].sys_ok && v[i].psram_ok && v[i].wifi_ok;
        blank_flash();
        tlv_base(&t);
        tlv_add(&t, 40, &v[i].sys, 1);
        tlv_add(&t, 41, &v[i].psram, 1);
        tlv_add(&t, 42, &v[i].wifi, 1);
        CHECK_EQ(load_tlv(&store, &t, &c, &loaded), all ? 0 : CONFIG_REPAIRED_FIELDS);
        CHECK(loaded);
        CHECK_EQ(c.sys_clock, v[i].sys_ok ? v[i].sys : 0);
        CHECK_EQ(c.psram_clock, v[i].psram_ok ? v[i].psram : 0);
        CHECK_EQ(c.wifi_clock, v[i].wifi_ok ? v[i].wifi : 0);
        blank_flash();
        config_defaults(&d);
        d.sys_clock = v[i].sys;
        d.psram_clock = v[i].psram;
        d.wifi_clock = v[i].wifi;
        CHECK_EQ(config_save(&store, &d), all);
    }
}

// Newer firmware's fields that don't fit in carry[] can't be written back: the record is kept
// and not used. In a record of this firmware's own schema they make it invalid.
TEST(tlv_carry_overflow) {
    static tlv_buf_t t;
    static uint8_t big[CONFIG_CARRY_MAX];
    memset(big, 'x', sizeof(big));
    blank_flash();
    tlv_base(&t);
    tlv_add(&t, 400, big, sizeof(big) - 4);         // exactly fills carry[]
    put_tlv(&store, 0, t.b, t.n, 14, 11, 1);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_PLAIN);
    tlv_add(&t, 401, big, 1);
    put_tlv(&store, 0, t.b, t.n, 14, 11, 1);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_NEWER);
    put_tlv(&store, 0, t.b, t.n, 11, 11, 1);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_INVALID);
}

// A newer firmware's record this firmware can't take exactly as it is (Reviewer, #366): more
// keys than it has room for, a known string longer than its field, a value outside its range.
// Each is kept (NEWER, never written over), not repaired or called invalid. The same flaw in a
// record of this firmware's own schema makes it invalid.
TEST(tlv_newer_record_not_taken_exactly_is_kept) {
    static tlv_buf_t t;
    uint8_t key[] = { 1, 7, 0, 0, 0 };              // a key: blob {7}, no comment, root
    char longhost[CONFIG_HOSTNAME_MAX + 9];
    memset(longhost, 'h', sizeof(longhost) - 1);
    longhost[sizeof(longhost) - 1] = 0;
    uint8_t glitch = 12;
    for (int c = 0; c < 3; c++) {
        tlv_base(&t);
        if (c == 0)
            for (unsigned i = 0; i <= CONFIG_MAX_KEYS; i++)
                tlv_add(&t, 36, key, sizeof(key));
        if (c == 1) {
            t.n = 0;
            tlv_str(&t, 1, "HomeNet");
            tlv_str(&t, 3, longhost);
            tlv_str(&t, 4, "admin");
        }
        if (c == 2)
            tlv_add(&t, 17, &glitch, 1);
        blank_flash();
        sos_config_t a, b;
        sample(&a, "older");
        CHECK(config_save(&store, &a));             // slot 0, seq 1: an older record
        put_tlv(&store, 1, t.b, t.n, 14, 11, 2);    // slot 1: the newer firmware's
        static uint8_t newer[CONFIG_SLOT_SIZE];
        memcpy(newer, flash.slot[1], sizeof(newer));
        CHECK_EQ(kind_of(&store, 1), CONFIG_SLOT_NEWER);
        CHECK(config_load(&store, &b, NULL));       // the older one, as after a downgrade
        CHECK(!strcmp(b.wifi[0].ssid, "older"));
        CHECK(config_save(&store, &b));             // in place: the newer one stays
        CHECK_MEM(flash.slot[1], newer, sizeof(newer));
        put_tlv(&store, 1, t.b, t.n, 11, 11, 3);    // the same in this firmware's schema
        CHECK_EQ(kind_of(&store, 1), c == 0 ? CONFIG_SLOT_INVALID : CONFIG_SLOT_PLAIN);
    }
}

// An absent field is the default, not a repair (Reviewer, #366): a newer record that leaves a
// field out (here the retired SSH user name, tag 4) loads, with nothing reported repaired. (In
// stage 2 the user name's load-time default applied after the record was taken; stage 3 has no
// user name.) The proof that stage 2 firmware reads stage 3's records is golden_f3_plain_records
// and golden_f3_sealed_records: stage 3's payload equals the stage 2 golden payload, which
// stage 2's decoder is tested against byte for byte, less tag 4.
TEST(tlv_newer_record_missing_a_field_loads) {
    static tlv_buf_t t;
    t.n = 0;
    tlv_str(&t, 1, "HomeNet");
    tlv_str(&t, 2, "correct horse");
    tlv_str(&t, 3, "pico");                         // no tag 4
    blank_flash();
    put_tlv(&store, 0, t.b, t.n, 14, 11, 1);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_PLAIN);
    sos_config_t c;
    unsigned repaired = 99;
    CHECK(config_load_repaired(&store, &c, NULL, &repaired));
    CHECK_EQ(repaired, 0);                          // no user name to default
    CHECK(!strcmp(c.wifi[0].ssid, "HomeNet"));
    CHECK_EQ(c.carry_schema, 14);
}

// The console verifier's three fields come together or not at all: a record where they don't
// agree is refused (kept, if it is a newer firmware's), never repaired into an unlocked or a
// locked-out console. A save of such a configuration is refused too.
TEST(tlv_verifier_fields_come_together) {
    static tlv_buf_t t;
    uint8_t salt[16], verifier[32];
    memset(salt, 0xa1, sizeof(salt));
    memset(verifier, 0xb2, sizeof(verifier));
    static const uint8_t it_ok[4] = { 0xa0, 0x0f, 0, 0 }, it_low[4] = { 10, 0, 0, 0 };
    sos_config_t c;
    bool loaded;
    sealed_start();
    // All three: a password is set.
    tlv_base(&t);
    tlv_add(&t, 13 | CONFIG_TAG_SECRET, it_ok, 4);
    tlv_add(&t, 14 | CONFIG_TAG_SECRET, salt, sizeof(salt));
    tlv_add(&t, 15 | CONFIG_TAG_SECRET, verifier, sizeof(verifier));
    load_tlv(&sealed_store, &t, &c, &loaded);
    CHECK(loaded);
    CHECK_EQ(c.console_iterations, 4000);
    // Each incomplete or out-of-range combination: refused.
    static const struct { bool it, salt, ver; const uint8_t *iv; } bad[] = {
        {false, true, true, NULL},          // no iterations: would unlock
        {true, false, true, it_ok},         // no salt: would lock out
        {true, true, false, it_ok},         // no verifier
        {true, false, false, it_ok},        // iterations alone
        {false, true, false, NULL},         // a salt alone
        {true, true, true, it_low},         // iterations out of range
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        tlv_base(&t);
        if (bad[i].it)
            tlv_add(&t, 13 | CONFIG_TAG_SECRET, bad[i].iv, 4);
        if (bad[i].salt)
            tlv_add(&t, 14 | CONFIG_TAG_SECRET, salt, sizeof(salt));
        if (bad[i].ver)
            tlv_add(&t, 15 | CONFIG_TAG_SECRET, verifier, sizeof(verifier));
        load_tlv(&sealed_store, &t, &c, &loaded);
        CHECK(!loaded);
        CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_INVALID);
        put_tlv(&sealed_store, 0, t.b, t.n, 14, 11, 1);
        CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
    }
    // A salt of the wrong size is dropped by the decoder: then the three don't agree either.
    tlv_base(&t);
    tlv_add(&t, 13 | CONFIG_TAG_SECRET, it_ok, 4);
    tlv_add(&t, 14 | CONFIG_TAG_SECRET, salt, 8);
    tlv_add(&t, 15 | CONFIG_TAG_SECRET, verifier, sizeof(verifier));
    load_tlv(&sealed_store, &t, &c, &loaded);
    CHECK(!loaded);
    // And a save of a configuration whose three don't agree writes nothing.
    sos_config_t a;
    sample(&a, "x");
    a.console_iterations = 4000;                    // no salt, no verifier
    int writes = flash.writes;
    CHECK(!config_save(&sealed_store, &a));
    CHECK_EQ(flash.writes, writes);
}

// The retired SSH user name (tag 4, schema 12): read and ignored, never carried, never written.
// Stage 2 firmware writes it back when it saves a schema 12 record (Reviewer, #366); this
// firmware drops it again at its next save.
TEST(retired_ssh_user_is_ignored) {
    static tlv_buf_t t;
    tlv_base(&t);                                   // includes tag 4 "admin", once
    blank_flash();
    put_tlv(&store, 0, t.b, t.n, 12, 11, 1);
    sos_config_t c;
    unsigned repaired = 99;
    CHECK(config_load_repaired(&store, &c, NULL, &repaired));
    CHECK_EQ(repaired, 0);
    CHECK_EQ(c.carry_len, 0);
    CHECK(!strcmp(c.wifi[0].ssid, "HomeNet"));
    CHECK(config_save(&store, &c));
    CHECK(!slot_contains(1, "admin"));
    // Twice is still a malformed list, retired or not.
    tlv_str(&t, 4, "admin");
    put_tlv(&store, 0, t.b, t.n, 12, 11, 1);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_INVALID);
}

// A first-network password without a first network (Reviewer, #370): older formats allowed it,
// config_save() refuses it. Loading drops the stray password, so the record loads AND saves
// again (otherwise every save, the boot-time re-save included, would fail).
TEST(stray_first_password_is_dropped_on_load) {
    sos_config_t a, b;
    blank_flash();
    sample(&a, "x");
    memset(a.wifi[0].ssid, 0, sizeof(a.wifi[0].ssid));
    CHECK(!config_save(&store, &a));                // refused as it stands
    // A field record holding it: tag 2 without tag 1.
    static tlv_buf_t t;
    t.n = 0;
    tlv_str(&t, 2, "correct horse");
    tlv_str(&t, 3, "pico");
    blank_flash();
    put_tlv(&store, 0, t.b, t.n, 12, 11, 1);
    unsigned repaired = 99;
    CHECK(config_load_repaired(&store, &b, NULL, &repaired));
    CHECK_EQ(repaired, CONFIG_REPAIRED_FIELDS);
    CHECK_EQ(b.wifi[0].password[0], 0);
    CHECK(config_save(&store, &b));
}

// Stage 1's records (format 3, schema 10, the raw struct) load, need saving again, and are
// then written as schema 11 with min_schema 11.
TEST(raw_records_are_refused) {
    sos_config_t a, b;
    // Format 3 schema 10 (stage 1's raw struct) and legacy formats 1/2: not read since stage 5
    // of #351. Each is a bad header: not loaded (defaults), not written by a load, never in use.
    for (int kind = 0; kind < 3; kind++) {
        sealed_start();
        sample(&a, "raw");
        CHECK(config_save(&sealed_store, &a));
        if (kind == 0)
            to_schema10(&sealed_store, 0);
        else
            to_legacy(&sealed_store, 0, kind == 1 ? 1540 : 2292);
        static uint8_t before[CONFIG_SLOT_SIZE];
        memcpy(before, flash.slot[0], sizeof(before));
        CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_BAD_HEADER);
        CHECK(!config_load(&sealed_store, &b, NULL));
        CHECK(!strcmp(b.hostname, "sos"));
        CHECK(!config_needs_upgrade(&sealed_store));
        CHECK_MEM(flash.slot[0], before, sizeof(before));
        // A save beside it works (slot 1), and is what loads.
        CHECK(config_save(&sealed_store, &a));
        CHECK(config_load(&sealed_store, &b, NULL));
        CHECK(!strcmp(b.wifi[0].ssid, "raw"));
    }
    // A legacy PLAIN record beside the sealed configuration is still erased (it may hold the
    // Wi-Fi password), by the scrub and by the next sealed save.
    static uint8_t legacy_plain[CONFIG_SLOT_SIZE];
    sealed_start();
    sample(&a, "scrubbed");
    CHECK(config_save(&store, &a));                 // plain, slot 0 ...
    to_legacy(&store, 0, 2292);
    memcpy(legacy_plain, flash.slot[0], sizeof(legacy_plain));
    memcpy(flash.slot[1], legacy_plain, sizeof(legacy_plain));      // ... moved to slot 1
    memset(flash.slot[0], 0xff, CONFIG_SLOT_SIZE);
    CHECK(slot_contains(1, "correct horse"));
    CHECK(config_save(&sealed_store, &a));          // sealed, slot 0
    CHECK(slot_is_blanked(1));
    memcpy(flash.slot[1], legacy_plain, sizeof(legacy_plain));
    CHECK(config_scrub_plain(&sealed_store));
    CHECK(slot_is_blanked(1));
}

// A save refuses contents out of bounds before writing anything (D6 repairs only what was
// stored).
TEST(save_refuses_out_of_range_contents) {
    sos_config_t a;
    blank_flash();
    sample(&a, "x");
    a.ntp_sync_hours = CONFIG_NTP_SYNC_HOURS_MAX + 1;
    int writes = flash.writes;
    CHECK(!config_save(&store, &a));
    CHECK_EQ(flash.writes, writes);
}

// --- golden fixtures (tests/data/config, tools/make-config-fixtures.py) ------------------------

// Every plain record firmware before format 3 could have written (and the junk-padding one): no
// longer read since stage 5 of #351 (design §6.1). Each is a bad header, with its header's
// format, length and sequence number reported; nothing of it loads, the defaults do, and a load
// writes nothing. A secured board's store sees it the same way.
TEST(golden_legacy_records_refused) {
    config_store_t refusing = store;
    refusing.refuse_plain = true;
    for (unsigned i = 0; i <= FIXTURE_COUNT; i++) {
        blank_flash();
        if (i < FIXTURE_COUNT)
            CHECK(fixture_load(i, false, flash.slot[0]));
        else
            CHECK(fixture_load_file("plain-v08-2184-junkpad.bin", 2184, false, flash.slot[0]));
        static uint8_t before[CONFIG_SLOT_SIZE];
        memcpy(before, flash.slot[0], sizeof(before));
        config_slot_info_t info;
        config_slot_info(&store, 0, &info);
        CHECK_EQ(info.kind, CONFIG_SLOT_BAD_HEADER);
        CHECK_EQ(info.format, 1);
        CHECK_EQ(info.length, i < FIXTURE_COUNT ? fixture_lengths[i] : 2184);
        CHECK_EQ(info.seq, i < FIXTURE_COUNT ? i + 1 : 8);
        CHECK_EQ(kind_of(&refusing, 0), CONFIG_SLOT_BAD_HEADER);
        sos_config_t c;
        CHECK(!config_load(&store, &c, NULL));
        CHECK(!strcmp(c.hostname, CONFIG_DEFAULT_HOSTNAME));
        CHECK_EQ(c.wifi[0].ssid[0], 0);
        CHECK_MEM(flash.slot[0], before, sizeof(before));
    }
    // Beside a sealed configuration one is erased (it holds the Wi-Fi password): by the save
    // after sealing, and by the scrub.
    sealed_start();
    CHECK(fixture_load(9, false, flash.slot[1]));
    sos_config_t a;
    sample(&a, "Net");
    CHECK(config_save(&sealed_store, &a));          // slot 0 (neither slot holds a record)
    CHECK(slot_is_blanked(1));
    CHECK(fixture_load(9, false, flash.slot[1]));
    CHECK(config_scrub_plain(&sealed_store));
    CHECK(slot_is_blanked(1));
}

// The format 3 fixtures (written by tools/make-config-fixtures.py from the design note's
// layouts, not from this code): stage 1's schema 10 is no longer read (stage 5: a bad header);
// stage 2's schema 11 loads field by field, and this encoder writes exactly the schema 11
// payload the generator did, less the retired tag 4.
TEST(golden_f3_plain_records) {
    blank_flash();
    CHECK(fixture_load_f3("f3-s10-plain.bin", flash.slot[0]) > 36);
    CHECK_EQ(kind_of(&store, 0), CONFIG_SLOT_BAD_HEADER);
    static const char *const names[] = { NULL, "f3-s11-plain.bin" };
    for (size_t i = 1; i < 2; i++) {
        blank_flash();
        CHECK(fixture_load_f3(names[i], flash.slot[0]) > 36);
        config_slot_info_t info;
        config_slot_info(&store, 0, &info);
        CHECK_EQ(info.kind, CONFIG_SLOT_PLAIN);
        CHECK_EQ(info.schema, 10 + i);
        CHECK(!strcmp(info.writer, "fixture"));
        CHECK_EQ(info.saved_at, 1764400000u);
        static sos_config_t c;
        uint32_t seq = 0;
        unsigned repaired = 99;
        CHECK(config_load_repaired(&store, &c, &seq, &repaired));
        CHECK_EQ(seq, 20 + i);
        CHECK_EQ(repaired, 0);
        fixture_check_config(&c, 2292, false);
        fixture_check_keyless(&c);                  // its two keys had no users: dropped
        CHECK(config_needs_upgrade(&store));        // older than schema 13
        static uint8_t mine[CONFIG_SLOT_SIZE], want[CONFIG_SLOT_SIZE], tmp[CONFIG_SLOT_SIZE];
        size_t len = config_tlv_encode(&c, false, mine, sizeof(mine));
        if (i == 1) {
            // This encoder writes the schema 11 fields exactly, less the retired SSH user name
            // (tag 4) and the keys (tag 5, retired in schema 13).
            size_t tlen = fixture_tlv_without(flash.slot[0] + F3_HEADER, rd32(0, 16), 4, tmp);
            size_t wlen = fixture_tlv_without(tmp, tlen, 5, want);
            CHECK(wlen < tlen);
            CHECK_EQ(len, wlen);
            CHECK_MEM(mine, want, len);
        }
    }
}

// Schema 12 (min 11), as the release before users wrote it: every setting loads, and the two
// trusted keys (tag 5) are dropped and counted: nothing says whom they were for (§4.4).
TEST(golden_f3_schema12_loses_its_keys_only) {
    blank_flash();
    CHECK(fixture_load_f3("f3-s12-plain.bin", flash.slot[0]) > 36);
    config_slot_info_t info;
    config_slot_info(&store, 0, &info);
    CHECK_EQ(info.kind, CONFIG_SLOT_PLAIN);
    CHECK_EQ(info.schema, 12);
    CHECK_EQ(info.min_schema, 11);
    static sos_config_t c;
    config_dropped_t d;
    CHECK(config_load_dropped(&store, &c, NULL, &d));
    CHECK_EQ(d.old_keys, 2);
    CHECK_EQ(d.repaired, 0);                        // not a repair: the record is fine
    CHECK_EQ(d.bad_users + d.bad_keys + d.bad_key_users, 0);
    fixture_check_config(&c, 2292, false);          // every other setting, as the generator set it
    fixture_check_keyless(&c);
    CHECK(config_needs_upgrade(&store));
    // Saved again (the boot does): a record of this schema, with no tag 5 and nothing to drop.
    CHECK(config_save(&store, &c));                 // slot 1
    CHECK_EQ(rd16(1, 12), CONFIG_SCHEMA);
    CHECK_EQ(rd16(1, 14), CONFIG_SCHEMA_MIN_WRITE);
    static sos_config_t again;
    CHECK(config_load_dropped(&store, &again, NULL, &d));
    CHECK_EQ(d.old_keys, 0);
    fixture_check_config(&again, 2292, false);
    CHECK_EQ(again.key_count, 0);
}

// Schema 13 (min 13), the users and keys of §4.3 written by the generator from the design
// note: loads as it says, and this encoder writes the same payload byte for byte.
TEST(golden_f3_schema13_plain_record) {
    blank_flash();
    CHECK(fixture_load_f3("f3-s13-plain.bin", flash.slot[0]) > 36);
    config_slot_info_t info;
    config_slot_info(&store, 0, &info);
    CHECK_EQ(info.kind, CONFIG_SLOT_PLAIN);
    CHECK_EQ(info.schema, 13);
    CHECK_EQ(info.min_schema, 13);
    static sos_config_t c;
    config_dropped_t d;
    CHECK(config_load_dropped(&store, &c, NULL, &d));
    CHECK_EQ(d.repaired, 0);
    CHECK_EQ(d.old_keys + d.bad_users + d.bad_keys + d.bad_key_users, 0);
    fixture_check_config(&c, 2292, false);
    fixture_check_users13(&c);
    CHECK(!config_needs_upgrade(&store));
    CHECK(config_key_listed(&c, c.keys[0].blob, c.keys[0].len, 1000));
    CHECK(!config_key_listed(&c, c.keys[1].blob, c.keys[1].len, 1000));
    static uint8_t mine[CONFIG_SLOT_SIZE];
    size_t len = config_tlv_encode(&c, false, mine, sizeof(mine));
    CHECK_EQ(len, rd32(0, 16));
    CHECK_MEM(mine, flash.slot[0] + F3_HEADER, len);
}

// Schema 14 with min_schema 11: loads, and the newer firmware's fields are carried: the plain
// one and the provisioning one in a plain record (the secret one was dropped), written back
// with the record's own schema. (Its old keys, tag 5, are dropped as in any record.)
TEST(golden_f3_newer_plain_record_is_carried) {
    blank_flash();
    CHECK(fixture_load_f3("f3-s14-plain.bin", flash.slot[0]) > 36);
    static sos_config_t c;
    CHECK(config_load(&store, &c, NULL));
    fixture_check_config(&c, 2292, false);
    fixture_check_keyless(&c);
    CHECK_EQ(c.carry_schema, 14);
    CHECK_EQ(c.carry_min_schema, 11);
    CHECK(config_save(&store, &c));                 // slot 1
    CHECK_EQ(rd16(1, 12), 14);
    CHECK_EQ(rd16(1, 14), CONFIG_SCHEMA_MIN_WRITE);        // this firmware's fields are in it
    CHECK(slot_contains(1, "a newer setting"));
    CHECK(slot_contains(1, "provision me"));
    CHECK(!slot_contains(1, "a newer secret"));
}


// --- users and keys in the record (docs/design/users.md §4.3) -----------------------------------

// A user entry (tag 34: uid, name), and a key entry (tag 36: blob length, blob, comment length,
// comment, the uids), built by hand so that a test can break either.
static void tlv_user(tlv_buf_t *t, uint16_t uid, const char *name) {
    uint8_t v[2 + 64];
    size_t n = strlen(name);
    CHECK(n <= 64);
    v[0] = (uint8_t)uid;
    v[1] = (uint8_t)(uid >> 8);
    memcpy(v + 2, name, n);
    tlv_add(t, 34, v, 2 + n);
}

static void tlv_ukey(tlv_buf_t *t, unsigned blob_byte, const char *comment, const uint16_t *uids,
                     unsigned n) {
    uint8_t v[1 + 8 + 1 + 40 + 2 * 12];
    size_t at = 0, cl = strlen(comment);
    v[at++] = 8;
    memset(v + at, (int)blob_byte, 8);
    at += 8;
    v[at++] = (uint8_t)cl;
    memcpy(v + at, comment, cl);
    at += cl;
    CHECK(n <= 12);
    for (unsigned i = 0; i < n; i++) {
        v[at++] = (uint8_t)uids[i];
        v[at++] = (uint8_t)(uids[i] >> 8);
    }
    tlv_add(t, 36, v, at);
}

static void tlv_next_uid(tlv_buf_t *t, uint16_t v) {
    tlv_add(t, 35, &v, 2);
}

// A schema 13 record of these fields in slot 0 of `st`, loaded as the board would.
static bool load13(const config_store_t *st, const tlv_buf_t *t, sos_config_t *c,
                   config_dropped_t *d) {
    put_tlv(st, 0, t->b, t->n, 13, 13, 1);
    memset(flash.slot[1], 0xff, CONFIG_SLOT_SIZE);
    return config_load_dropped(st, c, NULL, d);
}

// The record: users, the next uid and keys with their uids round trip, sealed and plain, and
// the payload is the bytes of §4.3.
TEST(users_and_keys_round_trip) {
    static sos_config_t a, b;
    sealed_start();
    sample(&a, "home");
    memset(a.keys, 0, sizeof(a.keys));
    a.key_count = 0;
    uint16_t alice, bob;
    CHECK(config_user_add(&a, "alice", &alice) == NULL);
    CHECK(config_user_add(&a, "bob", &bob) == NULL);
    CHECK(config_user_add(&a, "carol", NULL) == NULL);
    CHECK(config_user_remove(&a, "carol", NULL) == NULL);   // the uid 1002 stays used up
    config_key_t ed, ec;
    CHECK(config_key_parse(ED25519_LINE, &ed) == NULL);
    CHECK(config_key_parse(ECDSA_LINE, &ec) == NULL);
    ed.uid_count = 3;
    ed.uids[0] = alice;
    ed.uids[1] = CONFIG_UID_ROOT;
    ed.uids[2] = bob;
    CHECK(config_key_add(&a, &ed) == NULL);
    ec.uid_count = 1;
    ec.uids[0] = bob;
    CHECK(config_key_add(&a, &ec) == NULL);

    CHECK(config_save(&sealed_store, &a));
    CHECK_EQ(rd16(0, 12), 13);
    CHECK_EQ(rd16(0, 14), 13);
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_MEM(&b, &a, sizeof(a));
    CHECK_EQ(b.keys[0].uids[0], alice);                     // each key's order of users kept
    CHECK_EQ(b.keys[0].uids[1], 0);
    CHECK_EQ(b.keys[0].uids[2], bob);
    CHECK_EQ(config_next_uid(&b), 1003);

    blank_flash();
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK_MEM(&b, &a, sizeof(a));

    // The bytes: tag 34 (uid, name) for each user, tag 35 the next uid, tag 36 for each key
    // (blob length, blob, comment length, comment, uids), after the fields before them.
    static uint8_t enc[CONFIG_SLOT_SIZE];
    size_t len = config_tlv_encode(&a, false, enc, sizeof(enc));
    static const uint8_t users[] = {
        34, 0, 7, 0, 0xe8, 0x03, 'a', 'l', 'i', 'c', 'e',
        34, 0, 5, 0, 0xe9, 0x03, 'b', 'o', 'b',
        35, 0, 2, 0, 0xeb, 0x03,
    };
    CHECK(len > sizeof(users) + 100);
    size_t at = len;
    // The two keys come last; find the users before them.
    bool found = false;
    for (size_t i = 0; i + sizeof(users) <= len; i++)
        found = found || !memcmp(enc + i, users, sizeof(users));
    CHECK(found);
    CHECK(enc[at - 1] == 0x03 && enc[at - 2] == 0xe9);      // the last key's only uid: bob
    // tag 5 is never written.
    for (size_t i = 0; i + 4 <= len;) {
        uint16_t tag = (uint16_t)(enc[i] | enc[i + 1] << 8);
        CHECK(tag != 5 && tag != 4);
        i += 4 + (size_t)(enc[i + 2] | enc[i + 3] << 8);
    }
}

// A configuration with no users writes none of tags 34 and 35 and keeps nothing for them.
TEST(no_users_writes_no_user_fields) {
    static sos_config_t a, b;
    blank_flash();
    config_defaults(&a);
    strcpy(a.wifi[0].ssid, "x");
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK_EQ(b.user_count, 0);
    CHECK_EQ(b.next_uid, 0);
    CHECK_EQ(config_next_uid(&b), 1000);
    static uint8_t enc[CONFIG_SLOT_SIZE];
    size_t len = config_tlv_encode(&a, false, enc, sizeof(enc));
    for (size_t i = 0; i + 4 <= len;) {
        uint16_t tag = (uint16_t)(enc[i] | enc[i + 1] << 8);
        CHECK(tag < 34);
        i += 4 + (size_t)(enc[i + 2] | enc[i + 3] << 8);
    }
}

// Each bad user entry is dropped by itself: the record loads, with a flag for the repair and a
// count; what else it holds (the network, the owner secret) is as stored.
TEST(users_bad_entries_are_dropped_one_by_one) {
    static const struct { uint16_t uid; const char *name; } bad[] = {
        {1005, "Alice"}, {1005, "root"}, {1005, "console"}, {1005, "cron"}, {1005, "lua"},
        {1005, "ssh1"}, {1005, "ssh12"}, {1005, "ssh-ed25519"}, {1005, "1abc"}, {1005, "a b"},
        {1005, "a.b"}, {1005, "x0123456789abcdef"},         // 17 characters
        {999, "low"}, {0, "zero"}, {65534, "nobody"}, {65535, "max"},
        {1005, "nobody"},                                    // what `ls -l` shows for 65534
        {1005, "Nobody"},
        {1005, ""},                                          // no name at all
    };
    static tlv_buf_t t;
    uint8_t owner[32];
    memset(owner, 0x77, sizeof(owner));
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        sealed_start();
        tlv_base(&t);
        tlv_add(&t, 12 | CONFIG_TAG_SECRET, owner, sizeof(owner));
        tlv_user(&t, 1000, "alice");
        tlv_user(&t, bad[i].uid, bad[i].name);
        tlv_user(&t, 1001, "bob");
        tlv_next_uid(&t, 1006);
        static sos_config_t c;
        config_dropped_t d;
        CHECK(load13(&sealed_store, &t, &c, &d));
        CHECK_EQ(d.bad_users, 1);
        CHECK_EQ(d.repaired, CONFIG_REPAIRED_FIELDS);
        CHECK_EQ(c.user_count, 2);                          // the other two, in their order
        CHECK_EQ(c.users[0].uid, 1000);
        CHECK(!strcmp(c.users[0].name, "alice"));
        CHECK_EQ(c.users[1].uid, 1001);
        CHECK(!strcmp(c.users[1].name, "bob"));
        CHECK(fixture_zero(&c.users[2], sizeof(c.users) - 2 * sizeof(c.users[0])));
        CHECK_EQ(c.next_uid, 1006);
        CHECK(!strcmp(c.wifi[0].ssid, "HomeNet"));          // not the whole record
        CHECK_EQ(c.owner_secret[0], 0x77);
    }
    // The same uid twice, the same name twice: the second one goes.
    sealed_start();
    tlv_base(&t);
    tlv_user(&t, 1000, "alice");
    tlv_user(&t, 1000, "bob");
    tlv_user(&t, 1001, "alice");
    tlv_user(&t, 1002, "carol");
    tlv_next_uid(&t, 1003);
    static sos_config_t c;
    config_dropped_t d;
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_users, 2);
    CHECK_EQ(c.user_count, 2);
    CHECK(!strcmp(c.users[0].name, "alice"));
    CHECK(!strcmp(c.users[1].name, "carol"));
    CHECK_EQ(c.users[1].uid, 1002);
    // Malformed entries (no name, a NUL in the name, an odd size) go the same way.
    tlv_base(&t);
    tlv_add(&t, 34, "\xe8", 1);
    tlv_add(&t, 34, "\xe8\x03", 2);
    tlv_add(&t, 34, "\xe8\x03" "a\0b", 5);
    tlv_user(&t, 1001, "ok");
    tlv_next_uid(&t, 1002);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_users, 3);
    CHECK_EQ(c.user_count, 1);
    CHECK(!strcmp(c.users[0].name, "ok"));
    CHECK_EQ(d.repaired, CONFIG_REPAIRED_FIELDS);
    // A dropped entry's uid isn't given out again: with the record's next uid lost, the next
    // one goes above it all the same.
    tlv_base(&t);
    tlv_user(&t, 1000, "alice");
    tlv_user(&t, 1004, "Bad");
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_users, 1);
    CHECK_EQ(c.user_count, 1);
    CHECK_EQ(c.next_uid, 1005);
    uint16_t uid = 0;
    CHECK(config_user_add(&c, "bob", &uid) == NULL);
    CHECK_EQ(uid, 1005);
}

// A key's uids that no user has are dropped from it (root's 0 is always a user's), and a key
// left with none goes; a key with no uid at all, a malformed one, or one already there goes.
TEST(users_bad_key_entries_are_dropped_one_by_one) {
    static tlv_buf_t t;
    static sos_config_t c;
    config_dropped_t d;
    sealed_start();
    tlv_base(&t);
    tlv_user(&t, 1000, "alice");
    tlv_next_uid(&t, 1001);
    const uint16_t ok[] = { 0, 1000 }, ghost[] = { 0, 1234, 1000 }, only_ghost[] = { 1234 },
                   twice[] = { 1000, 1000, 0 }, none[] = { 0 }, nine[] = { 0, 1000, 1, 2, 3, 4, 5, 6, 7 };
    tlv_ukey(&t, 1, "fine", ok, 2);
    tlv_ukey(&t, 2, "ghost", ghost, 3);                     // 1234 is no user: dropped from it
    tlv_ukey(&t, 3, "gone", only_ghost, 1);                 // nobody left: the key goes
    tlv_ukey(&t, 4, "twice", twice, 3);                     // alice twice: once
    tlv_ukey(&t, 1, "again", ok, 2);                        // the blob of the first: goes
    tlv_ukey(&t, 5, "no users", none, 0);                   // not one uid: malformed
    tlv_ukey(&t, 6, "nine", nine, 9);                       // more than a key can list: malformed
    tlv_ukey(&t, 7, "root", none, 1);                       // root alone is a user
    tlv_add(&t, 36, "\x08", 1);                             // a length and nothing else
    tlv_add(&t, 36, "\x08\x01\x01\x01\x01\x01\x01\x01\x01\x00\x00", 11);    // a uid of one byte
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.repaired, CONFIG_REPAIRED_FIELDS);
    CHECK_EQ(d.bad_key_users, 3);                           // 1234 twice, and the repeated 1000
    CHECK_EQ(d.bad_keys, 6);                                // "gone", "again", the 4 malformed
    CHECK_EQ(c.key_count, 4);
    CHECK(!strcmp(c.keys[0].comment, "fine"));
    CHECK_EQ(c.keys[0].uid_count, 2);
    CHECK(!strcmp(c.keys[1].comment, "ghost"));
    CHECK_EQ(c.keys[1].uid_count, 2);
    CHECK_EQ(c.keys[1].uids[0], 0);
    CHECK_EQ(c.keys[1].uids[1], 1000);
    CHECK_EQ(c.keys[1].uids[2], 0);                         // nothing stale after them
    CHECK(!strcmp(c.keys[2].comment, "twice"));
    CHECK_EQ(c.keys[2].uid_count, 2);
    CHECK_EQ(c.keys[2].uids[0], 1000);
    CHECK_EQ(c.keys[2].uids[1], 0);
    CHECK(!strcmp(c.keys[3].comment, "root"));
    CHECK_EQ(c.keys[3].uid_count, 1);
    CHECK(fixture_zero(&c.keys[4], sizeof(c.keys) - 4 * sizeof(c.keys[0])));
    // What loaded is what a save accepts, and reads back the same.
    CHECK(config_save(&sealed_store, &c));
    static sos_config_t back;
    CHECK(config_load_dropped(&sealed_store, &back, NULL, &d));
    CHECK_EQ(d.repaired, 0);
    CHECK_MEM(&back, &c, sizeof(c));
}

// A user dropped for a bad name takes its uid off the keys: a key listed for it alone goes.
TEST(a_dropped_user_leaves_its_keys) {
    static tlv_buf_t t;
    static sos_config_t c;
    config_dropped_t d;
    sealed_start();
    tlv_base(&t);
    tlv_user(&t, 1000, "BAD");
    tlv_user(&t, 1001, "bob");
    tlv_next_uid(&t, 1002);
    const uint16_t alone[] = { 1000 }, both[] = { 1000, 1001 };
    tlv_ukey(&t, 1, "alone", alone, 1);
    tlv_ukey(&t, 2, "both", both, 2);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_users, 1);
    CHECK_EQ(d.bad_keys, 1);
    CHECK_EQ(d.bad_key_users, 2);       // 1000 off "alone" and off "both"
    CHECK_EQ(c.key_count, 1);
    CHECK(!strcmp(c.keys[0].comment, "both"));
    CHECK_EQ(c.keys[0].uid_count, 1);
    CHECK_EQ(c.keys[0].uids[0], 1001);
}

// The next uid: missing, or not above every uid, is brought up; below 1000 or above 65534 is
// brought in range. A uid is never given out twice even then.
TEST(users_next_uid_is_repaired) {
    static tlv_buf_t t;
    static sos_config_t c;
    config_dropped_t d;
    static const struct { int stored; unsigned users; unsigned want; bool repaired; } cases[] = {
        {-1, 0, 0, false},                  // no users, nothing stored: the default
        {1000, 0, 1000, false},             // users all gone, the number kept
        {1500, 0, 1500, false},
        {-1, 2, 1002, true},                // users and no next uid
        {1001, 2, 1002, true},              // not above the last uid
        {1002, 2, 1002, false},
        {2000, 2, 2000, false},             // above is fine: uids given out and removed
        {5, 0, 0, true},                    // below the first uid
        {5, 2, 1002, true},
        {65534, 0, 65534, false},           // none left
        {65535, 0, 65534, true},            // not a uid anybody can follow
        {65535, 2, 65534, true},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sealed_start();
        tlv_base(&t);
        if (cases[i].users)
            tlv_user(&t, 1000, "alice");
        if (cases[i].users > 1)
            tlv_user(&t, 1001, "bob");
        if (cases[i].stored >= 0)
            tlv_next_uid(&t, (uint16_t)cases[i].stored);
        CHECK(load13(&sealed_store, &t, &c, &d));
        CHECK_EQ(c.next_uid, cases[i].want);
        CHECK_EQ(d.repaired != 0, cases[i].repaired);
        CHECK_EQ(c.user_count, cases[i].users);
    }
}

// More users or keys than there is room for is a malformed list: the record is refused (kept,
// when it is a newer firmware's). The limits themselves (7 users, 8 keys) are fine.
TEST(users_and_keys_past_their_limits) {
    static tlv_buf_t t;
    static sos_config_t c;
    config_dropped_t d;
    char name[8];
    const uint16_t root[] = { 0 };
    sealed_start();
    tlv_base(&t);
    for (unsigned i = 0; i < CONFIG_MAX_USERS; i++) {
        snprintf(name, sizeof(name), "u%u", i);
        tlv_user(&t, (uint16_t)(1000 + i), name);
    }
    tlv_next_uid(&t, 1007);
    for (unsigned i = 0; i < CONFIG_MAX_KEYS; i++)
        tlv_ukey(&t, i + 1, "k", root, 1);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(c.user_count, CONFIG_MAX_USERS);
    CHECK_EQ(c.key_count, CONFIG_MAX_KEYS);
    CHECK_EQ(d.repaired, 0);
    // An eighth user.
    tlv_user(&t, 1007, "u7");
    put_tlv(&sealed_store, 0, t.b, t.n, 13, 13, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_INVALID);
    put_tlv(&sealed_store, 0, t.b, t.n, 14, 13, 1);         // the same from newer firmware
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
    // A ninth key.
    tlv_base(&t);
    tlv_next_uid(&t, 1000);
    for (unsigned i = 0; i <= CONFIG_MAX_KEYS; i++)
        tlv_ukey(&t, i + 1, "k", root, 1);
    put_tlv(&sealed_store, 0, t.b, t.n, 13, 13, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_INVALID);
    put_tlv(&sealed_store, 0, t.b, t.n, 14, 13, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
    // A newer firmware's record with a bad user entry isn't loaded and repaired: kept.
    tlv_base(&t);
    tlv_user(&t, 1000, "Bad");
    tlv_next_uid(&t, 1001);
    put_tlv(&sealed_store, 0, t.b, t.n, 14, 13, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
}

// A save refuses a configuration a load would repair: nothing is written.
TEST(users_save_refuses_what_a_load_would_drop) {
    static sos_config_t a;
    blank_flash();
    sample(&a, "x");
    uint16_t alice;
    CHECK(config_user_add(&a, "alice", &alice) == NULL);
    CHECK(config_save(&store, &a));
    static uint8_t before[2][CONFIG_SLOT_SIZE];
    memcpy(before, flash.slot, sizeof(before));
    static sos_config_t b;
    for (int c = 0; c < 12; c++) {
        b = a;
        switch (c) {
        case 0: strcpy(b.users[0].name, "Alice"); break;
        case 1: strcpy(b.users[0].name, "root"); break;
        case 2: b.users[0].uid = 5; break;
        case 3: b.users[0].uid = 0; break;
        case 4: b.next_uid = b.users[0].uid; break;             // not above the uid
        case 5: b.next_uid = 0; break;
        case 6: b.user_count = CONFIG_MAX_USERS + 1; break;
        case 7: b.keys[0].uid_count = 0; break;                  // a key with no user
        case 8: b.keys[0].uids[0] = 4242; break;                 // a user that doesn't exist
        case 9: b.keys[0].uid_count = 2; b.keys[0].uids[1] = 0; break;   // root twice
        case 10: {                                               // two users with a name
            b.user_count = 2;
            b.users[1] = b.users[0];
            b.users[1].uid++;
            b.next_uid += 1;
            break;
        }
        default: {                                               // the same key twice
            b.key_count = 2;
            b.keys[1] = b.keys[0];
            break;
        }
        }
        CHECK(!config_save(&store, &b));
        CHECK_MEM(flash.slot, before, sizeof(before));
    }
    // Names, in full: unterminated.
    b = a;
    memset(b.users[0].name, 'a', sizeof(b.users[0].name));
    CHECK(!config_save(&store, &b));
    CHECK(config_save(&store, &a));
}

// Records from before users: every schema carries its keys in tag 5, all counted and dropped,
// and a record with more of them than a record could hold is malformed as before.
TEST(old_keys_tag_is_counted_and_dropped) {
    static tlv_buf_t t;
    static sos_config_t c;
    config_dropped_t d;
    uint8_t key[] = { 1, 7 };                                // a blob {7}, no comment
    sealed_start();
    for (unsigned schema = 11; schema <= 12; schema++) {
        tlv_base(&t);
        tlv_str(&t, 5, "\x01\x01");
        tlv_add(&t, 5, key, sizeof(key));
        tlv_add(&t, 5, "garbage that isn't a key", 24);       // counted all the same
        put_tlv(&sealed_store, 0, t.b, t.n, (uint16_t)schema, 11, 1);
        CHECK(config_load_dropped(&sealed_store, &c, NULL, &d));
        CHECK_EQ(d.old_keys, 3);
        CHECK_EQ(d.repaired, 0);
        CHECK_EQ(c.key_count, 0);
        CHECK_EQ(c.user_count, 0);
        CHECK(!strcmp(c.wifi[0].ssid, "HomeNet"));
        CHECK(config_needs_upgrade(&sealed_store));
    }
    tlv_base(&t);
    for (unsigned i = 0; i <= CONFIG_MAX_KEYS; i++)
        tlv_add(&t, 5, key, sizeof(key));
    put_tlv(&sealed_store, 0, t.b, t.n, 12, 11, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_INVALID);
    // A record that holds both old keys and the new ones keeps the new ones.
    tlv_base(&t);
    tlv_add(&t, 5, key, sizeof(key));
    tlv_user(&t, 1000, "alice");
    tlv_next_uid(&t, 1001);
    const uint16_t alice[] = { 1000 };
    tlv_ukey(&t, 9, "new", alice, 1);
    put_tlv(&sealed_store, 0, t.b, t.n, 13, 13, 1);
    CHECK(config_load_dropped(&sealed_store, &c, NULL, &d));
    CHECK_EQ(d.old_keys, 1);
    CHECK_EQ(c.key_count, 1);
    CHECK(!strcmp(c.keys[0].comment, "new"));
}

// The sizes: the record's worst case (7 users, 8 keys listed for all 8 users, every other
// field at its longest) is what the macro says, it fits a sealed slot, and a configuration with
// everything full saves and loads.
TEST(users_worst_case_size) {
    CHECK_EQ(config_tlv_worst_case(), CONFIG_TLV_WORST_CASE);
    CHECK(config_tlv_worst_case() <= CONFIG_SLOT_SIZE - F3_HEADER - SEALER_OVERHEAD);
    // docs/design/users.md §4.3 and config-format.md: 3,735 of the 4,032 a sealed slot holds
    // (296 more than before users: 7 users, the next uid, 8 keys with 8 uids and a comment's
    // length), and with 8 groups of 33 bytes 3,999 (groups.md §4). The four
    // clocks add 21 (clocks.md §8), and the web server's setting 5: 7 are free.
    CHECK_EQ(config_tlv_worst_case(), 3735 + 8 * 33 + 21 + 5);
    CHECK_EQ(CONFIG_SLOT_SIZE - F3_HEADER - SEALER_OVERHEAD - config_tlv_worst_case(), 7);
    // The terms this step added, by themselves: 7 users (tag, length, uid, name), the next uid, and
    // 8 keys with 8 uids each.
    static sos_config_t a;
    config_defaults(&a);
    static uint8_t enc[CONFIG_SLOT_SIZE];
    size_t base = config_tlv_encode(&a, false, enc, sizeof(enc));
    CHECK_EQ(base, 4u + 3);                                  // the hostname alone
    static sos_config_t full;
    fill_everything(&full);
    size_t with_all = config_tlv_encode(&full, true, enc, sizeof(enc));
    CHECK(with_all <= config_tlv_worst_case());
    memset(full.users, 0, sizeof(full.users));
    full.user_count = 0;
    full.next_uid = 0;
    for (unsigned i = 0; i < CONFIG_MAX_KEYS; i++) {
        full.keys[i].uid_count = 1;
        full.keys[i].uids[0] = 0;
    }
    size_t smaller = config_tlv_encode(&full, true, enc, sizeof(enc));
    // The users (7 x 22), the next uid (6) and 7 more uids on each of 8 keys (7 x 2 x 8).
    CHECK_EQ(with_all - smaller, 7u * 22 + 6 + 8u * 7 * 2);
    // Eight groups, every name and member list full, are 8 x 33 of the payload.
    memset(full.groups, 0, sizeof(full.groups));
    full.group_count = 0;
    CHECK_EQ(config_tlv_encode(&full, true, enc, sizeof(enc)), smaller - 8u * 33);
    // The whole configuration at its fullest, sealed: saved, and it reads back.
    sealed_start();
    fill_everything(&full);
    CHECK(config_save(&sealed_store, &full));
    CHECK_EQ(rd16(0, 14), CONFIG_SCHEMA_MIN_WRITE);
    static sos_config_t back;
    CHECK(config_load(&sealed_store, &back, NULL));
    CHECK_EQ(back.user_count, CONFIG_MAX_USERS);
    CHECK_EQ(back.key_count, CONFIG_MAX_KEYS);
    for (unsigned i = 0; i < CONFIG_MAX_KEYS; i++)
        CHECK_EQ(back.keys[i].uid_count, CONFIG_KEY_USERS_MAX);
}

// --- groups (docs/design/groups.md §3, §4) ------------------------------------------------------

// A group entry (tag 37: gid, name length, name, the members' uids), built by hand so that a test
// can break it.
static void tlv_group(tlv_buf_t *t, uint16_t gid, const char *name, const uint16_t *members,
                      unsigned n) {
    uint8_t v[3 + 64 + 2 * 12];
    size_t at = 0, nl = strlen(name);
    CHECK(nl <= 64 && n <= 12);
    v[at++] = (uint8_t)gid;
    v[at++] = (uint8_t)(gid >> 8);
    v[at++] = (uint8_t)nl;
    memcpy(v + at, name, nl);
    at += nl;
    for (unsigned i = 0; i < n; i++) {
        v[at++] = (uint8_t)members[i];
        v[at++] = (uint8_t)(members[i] >> 8);
    }
    tlv_add(t, 37, v, at);
}

// Groups are made from the uid counter, in a space of names they share with the users, and the
// limits are the record's room.
TEST(groups_add_and_remove) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t alice, gid;
    CHECK(config_user_add(&c, "alice", &alice) == NULL);
    CHECK(config_group_add(&c, "dev", &gid) == NULL);
    CHECK_EQ(gid, 1001);                                    // the counter's next id, after alice's
    CHECK_EQ(alice, 1000);
    CHECK_EQ(c.group_count, 1);
    CHECK_EQ(c.next_uid, 1002);
    CHECK_EQ(config_group_find(&c, "dev"), 1001);
    CHECK_EQ(config_group_find(&c, "alice"), -1);           // a user's own group isn't listed
    CHECK(!strcmp(config_group_name(&c, 1001), "dev"));
    CHECK(config_group_name(&c, 1000) == NULL);
    uint16_t bob;
    CHECK(config_user_add(&c, "bob", &bob) == NULL);
    CHECK_EQ(bob, 1002);                                    // a uid is never a gid
    // Names: the user's rule, 12 characters, nothing that is a user's, a group's or "nobody".
    static const char *const bad[] = {"Dev", "1dev", "a.b", "", "abcdefghijklm", "nobody",
                                      "console", "cron", "lua", "ssh", "ssh2", "ssh-x",
                                      "ecdsa-sha2-x"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(config_group_add(&c, bad[i], NULL) != NULL);
    CHECK(config_group_add(&c, "abcdefghijkl", NULL) == NULL);      // 12 characters
    CHECK(config_group_remove(&c, "abcdefghijkl") == NULL);         // (it took gid 1003)
    const char *err = config_group_add(&c, "alice", NULL);
    CHECK(err && strstr(err, "user"));
    err = config_group_add(&c, "root", NULL);
    CHECK(err && strstr(err, "user"));
    err = config_group_add(&c, "dev", NULL);
    CHECK(err && strstr(err, "group"));
    err = config_user_add(&c, "dev", NULL);                 // and the reverse
    CHECK(err && strstr(err, "group"));
    CHECK(config_check_groupname("nobody") != NULL);
    CHECK(config_check_username("nobody") != NULL);
    CHECK(config_check_groupname("abcdefghijklm") != NULL);
    CHECK(config_check_username("abcdefghijklm") == NULL);  // 13 characters: a user's, not a group's
    CHECK_EQ(c.group_count, 1);
    // A removed group's gid isn't given out again; the files that have it show the number.
    CHECK(config_group_remove(&c, "dev") == NULL);
    CHECK_EQ(c.group_count, 0);
    CHECK(config_group_name(&c, 1001) == NULL);
    err = config_group_remove(&c, "dev");
    CHECK(err && strstr(err, "no such group"));
    CHECK(config_group_add(&c, "dev", &gid) == NULL);
    CHECK_EQ(gid, 1004);
    // Eight groups, and no ninth.
    for (unsigned i = 1; i < CONFIG_MAX_GROUPS; i++) {
        char name[8];
        snprintf(name, sizeof(name), "g%u", i);
        CHECK(config_group_add(&c, name, NULL) == NULL);
    }
    CHECK_EQ(c.group_count, 8);
    err = config_group_add(&c, "ninth", NULL);
    CHECK(err && strstr(err, "full"));
    CHECK_EQ(c.group_count, 8);
    CHECK_EQ(config_next_uid(&c), 1012);                    // a refusal gives nothing out
    // The ids run out for groups as for users.
    config_defaults(&c);
    c.next_uid = CONFIG_UID_LAST;
    CHECK(config_group_add(&c, "late", &gid) == NULL);
    CHECK_EQ(gid, CONFIG_UID_LAST);
    err = config_group_add(&c, "later", NULL);
    CHECK(err && strstr(err, "no ids are left"));
    err = config_user_add(&c, "x", NULL);
    CHECK(err && strstr(err, "no ids are left"));
    CHECK_EQ(c.group_count, 1);
    CHECK_EQ(c.user_count, 0);
}

// Joining and leaving: all or nothing, root in no group, and a user's removal takes them out of
// every group. (There are as many members as there are users, 7: the limit can't be passed.)
TEST(groups_join_and_leave) {
    sos_config_t c;
    config_defaults(&c);
    uint16_t u[CONFIG_MAX_USERS];
    for (unsigned i = 0; i < CONFIG_MAX_USERS; i++) {
        char name[8];
        snprintf(name, sizeof(name), "u%u", i);
        CHECK(config_user_add(&c, name, &u[i]) == NULL);
    }
    CHECK(config_group_add(&c, "dev", NULL) == NULL);
    CHECK(config_group_add(&c, "web", NULL) == NULL);
    unsigned bad = 99;
    const uint16_t two[] = {u[0], u[1]};
    CHECK(config_group_join(&c, "dev", two, 2, &bad) == NULL);
    CHECK_EQ(c.groups[0].member_count, 2);
    CHECK_EQ(c.groups[0].members[0], u[0]);
    CHECK_EQ(c.groups[0].members[1], u[1]);
    CHECK(config_group_has(&c.groups[0], u[1]) && !config_group_has(&c.groups[0], u[2]));
    uint16_t gids[CONFIG_MAX_GROUPS];
    CHECK_EQ(config_user_groups(&c, u[0], gids), 1);
    CHECK_EQ(gids[0], c.groups[0].gid);
    CHECK_EQ(config_user_groups(&c, u[2], gids), 0);
    // A refusal changes nothing, and says which user it is about.
    const uint16_t again[] = {u[2], u[1]};
    const char *err = config_group_join(&c, "dev", again, 2, &bad);
    CHECK(err && strstr(err, "already") && bad == 1);
    CHECK_EQ(c.groups[0].member_count, 2);
    const uint16_t twice[] = {u[2], u[2]};
    err = config_group_join(&c, "dev", twice, 2, &bad);
    CHECK(err && strstr(err, "twice") && bad == 1);
    const uint16_t ghost[] = {u[2], 4242};
    err = config_group_join(&c, "dev", ghost, 2, &bad);
    CHECK(err && strstr(err, "no such user") && bad == 1);
    const uint16_t root[] = {CONFIG_UID_ROOT};
    err = config_group_join(&c, "dev", root, 1, &bad);
    CHECK(err && strstr(err, "root") && bad == 0);
    err = config_group_join(&c, "nope", two, 2, &bad);
    CHECK(err && strstr(err, "no such group") && bad == 2);
    err = config_group_join(&c, "dev", two, 0, &bad);
    CHECK(err != NULL);
    err = config_group_join(&c, "dev", two, 2, NULL);       // no place for the answer: fine
    CHECK(err && strstr(err, "already"));
    CHECK_EQ(c.groups[0].member_count, 2);
    // Seven members: every user.
    const uint16_t five[] = {u[2], u[3], u[4], u[5], u[6]};
    CHECK(config_group_join(&c, "dev", five, 5, &bad) == NULL);
    CHECK_EQ(c.groups[0].member_count, CONFIG_GROUP_MEMBERS_MAX);
    CHECK(config_group_leave(&c, "dev", &u[6], 1, &bad) == NULL);
    const uint16_t both[] = {u[6], u[0]};
    err = config_group_join(&c, "dev", both, 2, &bad);      // u0 is one: u6 isn't added either
    CHECK(err && strstr(err, "already") && bad == 1);
    CHECK_EQ(c.groups[0].member_count, 6);
    CHECK(config_group_join(&c, "dev", both, 1, &bad) == NULL);
    CHECK_EQ(c.groups[0].member_count, 7);
    // Leaving: the others keep their order, all or nothing.
    const uint16_t gone[] = {u[1], u[3]};
    CHECK(config_group_leave(&c, "dev", gone, 2, &bad) == NULL);
    CHECK_EQ(c.groups[0].member_count, 5);
    const uint16_t order[] = {u[0], u[2], u[4], u[5], u[6]};
    CHECK_MEM(c.groups[0].members, order, sizeof(order));
    CHECK_EQ(c.groups[0].members[5], 0);                    // nothing stale after them
    err = config_group_leave(&c, "dev", gone, 2, &bad);
    CHECK(err && strstr(err, "not a member") && bad == 0);
    const uint16_t mixed[] = {u[0], u[1]};
    err = config_group_leave(&c, "dev", mixed, 2, &bad);
    CHECK(err && bad == 1);
    CHECK_EQ(c.groups[0].member_count, 5);
    err = config_group_leave(&c, "dev", root, 1, &bad);
    CHECK(err && strstr(err, "root"));
    // A user's removal: out of every group.
    CHECK(config_group_join(&c, "web", &u[2], 1, NULL) == NULL);
    CHECK(config_group_join(&c, "web", &u[4], 1, NULL) == NULL);
    CHECK(config_user_remove(&c, "u2", NULL) == NULL);
    CHECK_EQ(c.groups[0].member_count, 4);
    CHECK_EQ(c.groups[0].members[1], u[4]);
    CHECK_EQ(c.groups[0].members[4], 0);
    CHECK_EQ(c.groups[1].member_count, 1);
    CHECK_EQ(c.groups[1].members[0], u[4]);
    CHECK(config_user_remove(&c, "u4", NULL) == NULL);
    CHECK_EQ(c.groups[1].member_count, 0);
    // Removing the group keeps the users, and the groups after it move up.
    CHECK(config_group_remove(&c, "dev") == NULL);
    CHECK_EQ(c.user_count, 5);
    CHECK(!strcmp(c.groups[0].name, "web"));
    CHECK(fixture_zero(&c.groups[1], sizeof(c.groups) - sizeof(c.groups[0])));
}

// The record: groups round trip, sealed and plain, with the bytes of §4: tag 37, the gid, the
// name's length, the name, the members.
TEST(groups_round_trip) {
    static sos_config_t a, b;
    sealed_start();
    sample(&a, "home");
    uint16_t alice, bob, dev, web;
    CHECK(config_user_add(&a, "alice", &alice) == NULL);
    CHECK(config_user_add(&a, "bob", &bob) == NULL);
    CHECK(config_group_add(&a, "dev", &dev) == NULL);
    CHECK(config_group_add(&a, "web", &web) == NULL);       // no members
    const uint16_t both[] = {bob, alice};
    CHECK(config_group_join(&a, "dev", both, 2, NULL) == NULL);
    CHECK(config_save(&sealed_store, &a));
    CHECK_EQ(rd16(0, 12), 13);                              // no schema bump
    CHECK_EQ(rd16(0, 14), 13);
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_MEM(&b, &a, sizeof(a));
    CHECK_EQ(b.groups[0].members[0], bob);                  // the order they joined
    CHECK_EQ(config_next_uid(&b), 1004);
    blank_flash();
    CHECK(config_save(&store, &a));
    CHECK(config_load(&store, &b, NULL));
    CHECK_MEM(&b, &a, sizeof(a));
    static uint8_t enc[CONFIG_SLOT_SIZE];
    size_t len = config_tlv_encode(&a, false, enc, sizeof(enc));
    static const uint8_t groups[] = {
        37, 0, 3 + 3 + 4, 0, 0xea, 0x03, 3, 'd', 'e', 'v', 0xe9, 0x03, 0xe8, 0x03,
        37, 0, 3 + 3, 0, 0xeb, 0x03, 3, 'w', 'e', 'b',
    };
    bool found = false;
    for (size_t i = 0; i + sizeof(groups) <= len; i++)
        found = found || !memcmp(enc + i, groups, sizeof(groups));
    CHECK(found);
    // No groups, no tag 37.
    config_defaults(&a);
    len = config_tlv_encode(&a, false, enc, sizeof(enc));
    for (size_t i = 0; i + 4 <= len;) {
        CHECK((uint16_t)(enc[i] | enc[i + 1] << 8) != 37);
        i += 4 + (size_t)(enc[i + 2] | enc[i + 3] << 8);
    }
}

// A group needs no schema 14: a firmware that doesn't know tag 37 carries it, and the room for
// that is there for every group a record can hold.
TEST(groups_fit_the_carry_room) {
    CHECK(CONFIG_MAX_GROUPS * (4 + 2 + 1 + CONFIG_GROUP_NAME_MAX + 2 * CONFIG_GROUP_MEMBERS_MAX) <=
          CONFIG_CARRY_MAX);
    // The same bytes under a tag this firmware doesn't know are carried and written back as they
    // came, as an older firmware does with tag 37.
    static tlv_buf_t t;
    static sos_config_t c;
    static uint8_t enc[CONFIG_SLOT_SIZE];
    config_dropped_t d;
    sealed_start();
    tlv_base(&t);
    tlv_user(&t, 1000, "alice");
    tlv_next_uid(&t, 1002);
    const uint16_t alice[] = {1000};
    size_t from = t.n;
    tlv_group(&t, 1001, "dev", alice, 1);
    t.b[from] = 0xf0;                                       // tag 240: nobody knows it
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(c.group_count, 0);
    CHECK_EQ(c.carry_len, 4 + 3 + 3 + 2);
    size_t len = config_tlv_encode(&c, true, enc, sizeof(enc));
    CHECK(len >= c.carry_len);
    CHECK_MEM(enc + len - c.carry_len, t.b + from, c.carry_len);
}

// Each bad group entry is dropped by itself, with a flag and a count; the users and the other
// groups stay as stored.
TEST(groups_bad_entries_are_dropped_one_by_one) {
    static const struct { uint16_t gid; const char *name; } bad[] = {
        {1005, "Dev"}, {1005, "root"}, {1005, "console"}, {1005, "cron"}, {1005, "lua"},
        {1005, "ssh1"}, {1005, "ssh-ed25519"}, {1005, "1abc"}, {1005, "a b"}, {1005, "a.b"},
        {1005, "nobody"}, {1005, "abcdefghijklm"},         // 13 characters
        {1005, "alice"},                                    // a user's name
        {1005, "ops"},                                      // the name twice (the first stays)
        {1001, "samegid"},                                  // the gid twice
        {1000, "low"},                                      // alice's uid
        {999, "low3"}, {0, "zero"}, {65534, "none"}, {65535, "max"},
    };
    static tlv_buf_t t;
    static sos_config_t c;
    config_dropped_t d;
    const uint16_t alice[] = {1000};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        sealed_start();
        tlv_base(&t);
        tlv_user(&t, 1000, "alice");
        tlv_group(&t, 1001, "ops", alice, 1);
        tlv_group(&t, bad[i].gid, bad[i].name, alice, 1);
        tlv_group(&t, 1002, "dev", alice, 1);
        tlv_next_uid(&t, 1006);
        CHECK(load13(&sealed_store, &t, &c, &d));
        CHECK_EQ(d.bad_groups, 1);
        CHECK_EQ(d.repaired, CONFIG_REPAIRED_FIELDS);
        CHECK_EQ(c.user_count, 1);
        CHECK_EQ(c.group_count, 2);                         // the other two, in their order
        CHECK(!strcmp(c.groups[0].name, "ops"));
        CHECK_EQ(c.groups[0].gid, 1001);
        CHECK(!strcmp(c.groups[1].name, "dev"));
        CHECK_EQ(c.groups[1].gid, 1002);
        CHECK(fixture_zero(&c.groups[2], sizeof(c.groups) - 2 * sizeof(c.groups[0])));
        CHECK_EQ(c.groups[0].members[0], 1000);
        CHECK(!strcmp(c.wifi[0].ssid, "HomeNet"));          // not the whole record
    }
    // The same gid twice, the same name twice: the second one goes.
    sealed_start();
    tlv_base(&t);
    tlv_group(&t, 1000, "a", NULL, 0);
    tlv_group(&t, 1000, "b", NULL, 0);
    tlv_group(&t, 1001, "a", NULL, 0);
    tlv_group(&t, 1002, "c", NULL, 0);
    tlv_next_uid(&t, 1003);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_groups, 2);
    CHECK_EQ(c.group_count, 2);
    CHECK(!strcmp(c.groups[0].name, "a") && !strcmp(c.groups[1].name, "c"));
    CHECK_EQ(c.groups[1].gid, 1002);
    // Malformed entries (too short, no name, a NUL in the name, a name of 13, a member cut in
    // two, a name that runs past the entry, eight members) go the same way.
    tlv_base(&t);
    tlv_add(&t, 37, "\xe8", 1);
    tlv_add(&t, 37, "\xe8\x03", 2);
    tlv_add(&t, 37, "\xe8\x03\x00", 3);
    tlv_add(&t, 37, "\xe8\x03\x03" "a\0b", 6);
    tlv_add(&t, 37, "\xe8\x03\x0d" "abcdefghijklm", 16);
    tlv_add(&t, 37, "\xe8\x03\x02" "ab\x01", 6);
    tlv_add(&t, 37, "\xe8\x03\x05" "abc", 6);
    const uint16_t eight[] = {1, 2, 3, 4, 5, 6, 7, 8};
    tlv_group(&t, 1001, "full", eight, 8);
    tlv_group(&t, 1002, "ok", NULL, 0);
    tlv_next_uid(&t, 1003);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_groups, 8);
    CHECK_EQ(c.group_count, 1);
    CHECK(!strcmp(c.groups[0].name, "ok"));
    CHECK_EQ(d.repaired, CONFIG_REPAIRED_FIELDS);
    // A dropped entry's gid isn't given out again: with the record's next uid lost, the next
    // one goes above it all the same.
    tlv_base(&t);
    tlv_group(&t, 1004, "Bad", NULL, 0);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_groups, 1);
    CHECK_EQ(c.group_count, 0);
    CHECK_EQ(c.next_uid, 1005);
    // What loaded is what a save accepts, and reads back the same.
    tlv_base(&t);
    tlv_user(&t, 1000, "alice");
    tlv_group(&t, 1001, "ops", alice, 1);
    tlv_group(&t, 1002, "Bad", alice, 1);
    tlv_next_uid(&t, 1003);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK(config_save(&sealed_store, &c));
    static sos_config_t back;
    CHECK(config_load_dropped(&sealed_store, &back, NULL, &d));
    CHECK_EQ(d.repaired, 0);
    CHECK_MEM(&back, &c, sizeof(c));
}

// A member that is no user (root's 0 included, and a gid) goes from the group alone, and a member
// listed twice once; the group stays.
TEST(groups_bad_members_are_dropped_one_by_one) {
    static tlv_buf_t t;
    static sos_config_t c;
    config_dropped_t d;
    sealed_start();
    tlv_base(&t);
    tlv_user(&t, 1000, "alice");
    tlv_user(&t, 1001, "bob");
    const uint16_t members[] = {1000, 4242, 0, 1001, 1000, 1002};
    tlv_group(&t, 1002, "dev", members, 6);                 // 1002 is its own gid, no user
    tlv_next_uid(&t, 1003);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_groups, 0);
    CHECK_EQ(d.bad_group_members, 4);
    CHECK_EQ(d.repaired, CONFIG_REPAIRED_FIELDS);
    CHECK_EQ(c.group_count, 1);
    CHECK_EQ(c.groups[0].member_count, 2);
    CHECK_EQ(c.groups[0].members[0], 1000);
    CHECK_EQ(c.groups[0].members[1], 1001);
    CHECK_EQ(c.groups[0].members[2], 0);                    // nothing stale after them
    // A user dropped for a bad name leaves its groups too.
    tlv_base(&t);
    tlv_user(&t, 1000, "BAD");
    tlv_user(&t, 1001, "bob");
    const uint16_t pair[] = {1000, 1001};
    tlv_group(&t, 1002, "dev", pair, 2);
    tlv_next_uid(&t, 1003);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_users, 1);
    CHECK_EQ(d.bad_group_members, 1);
    CHECK_EQ(c.groups[0].member_count, 1);
    CHECK_EQ(c.groups[0].members[0], 1001);
}

// The gid raises the next uid, as a user's uid does; a gid that is a user's uid goes, the user
// stays; and a user an older firmware added with a group's name keeps the name, the group goes.
TEST(groups_next_uid_and_names_meet_users) {
    static tlv_buf_t t;
    static sos_config_t c;
    config_dropped_t d;
    sealed_start();
    tlv_base(&t);
    tlv_group(&t, 1500, "dev", NULL, 0);
    tlv_next_uid(&t, 1001);                                 // below the gid
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(c.group_count, 1);
    CHECK_EQ(c.next_uid, 1501);
    CHECK_EQ(d.repaired, CONFIG_REPAIRED_FIELDS);
    uint16_t uid;
    CHECK(config_user_add(&c, "alice", &uid) == NULL);
    CHECK_EQ(uid, 1501);
    tlv_base(&t);
    tlv_group(&t, 1500, "dev", NULL, 0);
    tlv_next_uid(&t, 1501);                                 // above it: nothing to repair
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.repaired, 0);
    // A user (added by firmware that doesn't know groups) whose name is a group's, or whose uid is
    // a group's gid: the group goes.
    tlv_base(&t);
    tlv_user(&t, 1000, "dev");
    tlv_group(&t, 1001, "dev", NULL, 0);
    tlv_group(&t, 1000, "ops", NULL, 0);
    tlv_group(&t, 1002, "web", NULL, 0);
    tlv_next_uid(&t, 1003);
    CHECK(load13(&sealed_store, &t, &c, &d));
    CHECK_EQ(d.bad_groups, 2);
    CHECK_EQ(c.user_count, 1);
    CHECK(!strcmp(c.users[0].name, "dev"));
    CHECK_EQ(c.users[0].uid, 1000);
    CHECK_EQ(c.group_count, 1);
    CHECK(!strcmp(c.groups[0].name, "web"));
    CHECK_EQ(config_group_find(&c, "dev"), -1);
    // More than 8 groups in a record is a malformed list; a newer firmware's is kept.
    tlv_base(&t);
    for (unsigned i = 0; i <= CONFIG_MAX_GROUPS; i++) {
        char name[8];
        snprintf(name, sizeof(name), "g%u", i);
        tlv_group(&t, (uint16_t)(1000 + i), name, NULL, 0);
    }
    tlv_next_uid(&t, 1010);
    put_tlv(&sealed_store, 0, t.b, t.n, 13, 13, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_INVALID);
    put_tlv(&sealed_store, 0, t.b, t.n, 14, 13, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
}

// A save refuses a configuration a load would repair: nothing is written.
TEST(groups_save_refuses_what_a_load_would_drop) {
    static sos_config_t a;
    blank_flash();
    sample(&a, "x");
    uint16_t alice;
    CHECK(config_user_add(&a, "alice", &alice) == NULL);
    CHECK(config_group_add(&a, "dev", NULL) == NULL);
    CHECK(config_group_join(&a, "dev", &alice, 1, NULL) == NULL);
    CHECK(config_save(&store, &a));
    static uint8_t before[2][CONFIG_SLOT_SIZE];
    memcpy(before, flash.slot, sizeof(before));
    static sos_config_t b;
    for (int c = 0; c < 12; c++) {
        b = a;
        switch (c) {
        case 0: strcpy(b.groups[0].name, "Dev"); break;
        case 1: strcpy(b.groups[0].name, "alice"); break;       // a user's name
        case 2: strcpy(b.groups[0].name, "nobody"); break;
        case 3: b.groups[0].gid = alice; break;                 // a user's uid
        case 4: b.groups[0].gid = 5; break;
        case 5: b.next_uid = b.groups[0].gid; break;            // not above the gid
        case 6: b.group_count = CONFIG_MAX_GROUPS + 1; break;
        case 7: b.groups[0].members[0] = 4242; break;           // no such user
        case 8: b.groups[0].members[0] = 0; break;              // root
        case 9: b.groups[0].member_count = 8; break;
        case 10: b.groups[0].members[1] = alice; b.groups[0].member_count = 2; break;  // twice
        default: {                                              // two groups with a name
            b.group_count = 2;
            b.groups[1] = b.groups[0];
            b.groups[1].gid++;
            b.next_uid += 1;
            break;
        }
        }
        CHECK(!config_save(&store, &b));
        CHECK_MEM(flash.slot, before, sizeof(before));
    }
    b = a;
    memset(b.groups[0].name, 'a', sizeof(b.groups[0].name));    // unterminated
    CHECK(!config_save(&store, &b));
    CHECK(config_save(&store, &a));
}

// `config reset` starts the uids over (§4.1): the empty configuration has no users and no
// next uid.
TEST(erase_starts_the_uids_again) {
    static sos_config_t a, b;
    sealed_start();
    sample(&a, "x");
    CHECK(config_user_add(&a, "alice", NULL) == NULL);
    CHECK(config_user_add(&a, "bob", NULL) == NULL);
    CHECK(config_save(&sealed_store, &a));
    CHECK(config_erase(&sealed_store));
    CHECK(!config_load(&sealed_store, &b, NULL));           // nothing left: the defaults
    CHECK_EQ(b.user_count, 0);
    uint16_t uid;
    CHECK(config_user_add(&b, "alice", &uid) == NULL);
    CHECK_EQ(uid, 1000);
}

// A record from newer firmware that lists a key for a user (schema 14, min 13) is used by this
// firmware: min_schema 13 is within what it reads, and its users and keys are as stored.
TEST(newer_schema_with_users_loads) {
    static tlv_buf_t t;
    static sos_config_t c;
    sealed_start();
    tlv_base(&t);
    tlv_user(&t, 1000, "alice");
    tlv_next_uid(&t, 1001);
    const uint16_t alice[] = { 1000 };
    tlv_ukey(&t, 1, "k", alice, 1);
    tlv_str(&t, 300, "something newer");
    put_tlv(&sealed_store, 0, t.b, t.n, 14, 13, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_SEALED);
    CHECK(config_load(&sealed_store, &c, NULL));
    CHECK_EQ(c.user_count, 1);
    CHECK_EQ(c.key_count, 1);
    CHECK_EQ(c.carry_schema, 14);
    CHECK_EQ(c.carry_min_schema, 13);
}

// A record that needs more than this firmware knows (min_schema 14 here) is kept, users or not.
TEST(schema_13_is_not_newer) {
    static tlv_buf_t t;
    sealed_start();
    tlv_base(&t);
    put_tlv(&sealed_store, 0, t.b, t.n, 13, 13, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_SEALED);
    put_tlv(&sealed_store, 0, t.b, t.n, 14, 14, 1);
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_NEWER);
}

// --- the owner secret is kept only once stored (#372) ------------------------------------------

static int random_calls;
static bool random_ok = true;
static bool test_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    random_calls++;
    if (!random_ok)
        return false;
    for (size_t i = 0; i < len; i++)
        out[i] = (uint8_t)(0x31 + i);
    return true;
}

// A save that goes through keeps the new owner secret, and the record holds it.
TEST(new_owner_secret_kept_when_saved) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "Net");
    CHECK(owner_is_zero(&a));
    bool made = false;
    random_ok = true;
    CHECK(config_save_new_owner(&sealed_store, &a, test_random, NULL, &made));
    CHECK(made);
    CHECK_EQ(a.owner_secret[0], 0x31);
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK_MEM(b.owner_secret, a.owner_secret, sizeof(a.owner_secret));
    // Saved again: the secret it has is kept, not replaced.
    int calls = random_calls;
    CHECK(config_save_new_owner(&sealed_store, &a, test_random, NULL, &made));
    CHECK(!made);
    CHECK_EQ(random_calls, calls);
}

// A save that is refused (both slots hold a newer firmware's records: the guard state) or fails
// at the flash leaves NO owner secret behind: nothing that a card could be encrypted under and
// lose at the next boot (#372).
TEST(new_owner_secret_dropped_when_save_fails) {
    sos_config_t a;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&sealed_store, &a));
    CHECK(config_save(&sealed_store, &a));
    make_newer(&sealed_store, 0, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 0);
    make_newer(&sealed_store, 1, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 0);
    static uint8_t before[2][CONFIG_SLOT_SIZE];
    memcpy(before, flash.slot, sizeof(before));
    sample(&a, "Net");                              // a new board's configuration: no owner
    bool made = true;
    random_ok = true;
    CHECK(!config_save_new_owner(&sealed_store, &a, test_random, NULL, &made));
    CHECK(!made);
    CHECK(owner_is_zero(&a));
    CHECK_MEM(flash.slot, before, sizeof(before));
    // The flash write failing: the same.
    sealed_start();
    sample(&a, "Net");
    flash.fail = true;
    CHECK(!config_save_new_owner(&sealed_store, &a, test_random, NULL, &made));
    flash.fail = false;
    CHECK(!made);
    CHECK(owner_is_zero(&a));
}

// An owner secret the configuration already had (loaded from a record) stays when a save fails:
// a saved record holds it.
TEST(existing_owner_secret_kept_when_save_fails) {
    sos_config_t a;
    sealed_start();
    sample(&a, "Net");
    memset(a.owner_secret, 0x77, sizeof(a.owner_secret));
    flash.fail = true;
    bool made = true;
    CHECK(!config_save_new_owner(&sealed_store, &a, test_random, NULL, &made));
    flash.fail = false;
    CHECK(!made);
    CHECK_EQ(a.owner_secret[0], 0x77);
}

// No random numbers: the configuration is saved without an owner secret, as before; and a store
// that doesn't seal never makes one (a plain record couldn't hold it).
TEST(owner_secret_without_random_or_sealer) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "Net");
    bool made = true;
    random_ok = false;
    CHECK(config_save_new_owner(&sealed_store, &a, test_random, NULL, &made));
    random_ok = true;
    CHECK(!made);
    CHECK(owner_is_zero(&a));
    CHECK(config_load(&sealed_store, &b, NULL));
    CHECK(owner_is_zero(&b));
    blank_flash();
    sample(&a, "Net");
    int calls = random_calls;
    CHECK(config_save_new_owner(&store, &a, test_random, NULL, &made));
    CHECK(!made);
    CHECK_EQ(random_calls, calls);
    CHECK(owner_is_zero(&a));
}

// --- config reset in one decisive write (#411) --------------------------------------------------

// `config reset` with the power cut after any number of its writes: once the empty configuration
// is written (the first write), a load returns neither the configuration being reset nor the
// older one in the other slot. A cut before (or during) that first write leaves the current
// configuration: the reset didn't happen, and config_erase() says so.
TEST(config_reset_survives_a_power_cut_anywhere) {
    for (int cut = 0; cut <= 4; cut++) {
        for (int torn = 0; torn < 2; torn++) {
            sos_config_t a, b;
            sealed_start();
            sample(&a, "older");
            memset(a.owner_secret, 0x41, sizeof(a.owner_secret));
            CHECK(config_save(&sealed_store, &a));          // slot 0, seq 1
            strcpy(a.wifi[0].ssid, "current");
            CHECK(config_save(&sealed_store, &a));          // slot 1, seq 2
            flash.writes = 0;
            if (cut == 0)
                flash.fail = true;                          // nothing gets written
            else
                flash.cut_after = cut;
            if (torn && cut)
                flash.tear_after = 20;                      // the last write is torn
            bool ok = config_erase(&sealed_store);
            flash.fail = false;
            flash.tear_after = 0;
            flash.cut_after = 0;
            bool loaded = config_load(&sealed_store, &b, NULL);
            // Never the older configuration, whatever happened.
            CHECK(!loaded || strcmp(b.wifi[0].ssid, "older") != 0);
            if (cut == 0) {
                CHECK(!ok);                                 // nothing written: no reset
                CHECK(loaded && !strcmp(b.wifi[0].ssid, "current"));
                continue;
            }
            if (torn) {
                // The empty record was torn (the first write): the reset didn't take; the
                // fallback blanks the older slot first, so what's left is the current
                // configuration or nothing.
                CHECK(!loaded || !strcmp(b.wifi[0].ssid, "current"));
                continue;
            }
            // The empty record was written: from here on, it or nothing.
            CHECK(!loaded || (b.wifi[0].ssid[0] == 0 && owner_is_zero(&b) && b.key_count == 0));
            if (cut >= 3) {
                CHECK(ok);                                  // all three writes done
                CHECK(!loaded);
            }
        }
    }
}

// The empty record loads like any record of this firmware's, with nothing to repair: the
// hostname's default, no network, no keys, no owner secret. And with a newer firmware's record
// beside the one in use, the reset still erases both.
TEST(config_reset_empty_record_and_newer_slot) {
    sos_config_t a, b;
    sealed_start();
    sample(&a, "Net");
    CHECK(config_save(&sealed_store, &a));
    CHECK(config_save(&sealed_store, &a));
    flash.writes = 0;
    flash.cut_after = 1;                            // only the empty record is written
    config_erase(&sealed_store);
    flash.cut_after = 0;
    unsigned repaired = 99;
    CHECK(config_load_repaired(&sealed_store, &b, NULL, &repaired));
    CHECK_EQ(repaired, 0);
    CHECK(!strcmp(b.hostname, "sos"));
    CHECK_EQ(config_wifi_count(&b), 0);
    CHECK_EQ(b.key_count, 0);
    CHECK(owner_is_zero(&b));
    // A newer record in slot 1, this firmware's in slot 0: both go.
    sealed_start();
    CHECK(config_save(&sealed_store, &a));
    CHECK(config_save(&sealed_store, &a));
    make_newer(&sealed_store, 1, CONFIG_SCHEMA + 1, CONFIG_SCHEMA + 1, 0);
    CHECK(config_erase(&sealed_store));
    CHECK_EQ(kind_of(&sealed_store, 0), CONFIG_SLOT_EMPTY);
    CHECK_EQ(kind_of(&sealed_store, 1), CONFIG_SLOT_EMPTY);
}

TEST_MAIN(
    RUN(blank_flash_loads_defaults);
    RUN(save_and_load_round_trip);
    RUN(invalid_hostname_loads_as_default);
    RUN(repair_is_not_written_back_by_load);
    RUN(hostname_at_the_limit_loads_as_stored);
    RUN(valid_fields_are_not_reported_repaired);
    RUN(all_zero_record_loads_with_defaults);
    RUN(saves_alternate_slots);
    RUN(torn_write_keeps_previous_version);
    RUN(failed_write_keeps_previous_version);
    RUN(corrupt_newest_record_falls_back);
    RUN(both_corrupt_loads_defaults);
    RUN(out_of_range_contents_rejected_even_with_valid_crc);
    RUN(new_fields_round_trip);
    RUN(ipv4_parse);
    RUN(dns_servers_checked);
    RUN(static_ip_checked);
    RUN(static_network_round_trips);
    RUN(wifi_country_checked);
    RUN(wifi_powersave_out_of_range_rejected);
    RUN(sequence_wraps_around);
    RUN(erase_resets_to_defaults);
    RUN(ssid_rules);
    RUN(password_rules);
    RUN(hostname_rules);
    RUN(ntp_server_rules);
    RUN(base64_known_values);
    RUN(base64_rejects_malformed);
    RUN(parse_ed25519);
    RUN(parse_ecdsa);
    RUN(parse_without_comment_and_with_extra_spaces);
    RUN(parse_rejects_mismatched_embedded_type);
    RUN(long_comment_is_truncated);
    RUN(parse_rejects_bad_keys);
    RUN(key_list_add_find_remove);
    RUN(remove_keeps_order);
    RUN(key_list_capacity);
    RUN(crc32_known_value);
    RUN(glitch_detector_setting);
    RUN(temp_offset_setting);
    RUN(console_password_fields_are_appended);
    RUN(console_password_checks);
    RUN(verifier_round_trips_sealed_and_the_password_is_not_stored);
    RUN(plain_record_carries_the_password_but_never_a_verifier);
    RUN(bad_console_password_fields_are_rejected);
    RUN(owner_secret_is_appended);
    RUN(owner_secret_round_trips_sealed);
    RUN(plain_save_never_writes_the_owner_secret);
    RUN(plain_record_cannot_carry_an_owner_secret);
    RUN(sealed_save_and_load_round_trip);
    RUN(sealed_record_layout);
    RUN(sealed_saves_alternate_slots_with_fresh_nonces);
    RUN(sealed_torn_write_keeps_previous_version);
    RUN(save_fails_when_sealing_fails);
    RUN(changed_sealed_record_does_not_load);
    RUN(sealed_rollback_by_sequence_number_fails);
    RUN(sealed_under_another_key_does_not_load);
    RUN(sealed_contents_out_of_range_rejected);
    RUN(store_without_sealer_ignores_sealed_records);
    RUN(plain_record_loads_then_is_sealed_and_erased);
    RUN(plain_record_left_by_a_failed_blank_fails_the_save);
    RUN(an_interrupted_sealing_is_done_again);
    RUN(plain_record_saved_after_a_downgrade_wins);
    RUN(secured_board_ignores_a_plain_record_saved_after_a_downgrade);
    RUN(scrub_keeps_a_plain_record_that_is_the_only_copy);
    RUN(failed_erase_of_the_plain_copy_is_reported);
    RUN(scrub_erases_a_damaged_plain_record);
    RUN(secured_board_does_not_load_a_plain_record);
    RUN(secured_board_plain_record_cannot_hide_the_sealed_one);
    RUN(secured_board_no_fallback_to_plain_when_sealed_fails);
    RUN(bad_log_rotation_is_rejected);
    RUN(unterminated_time_zone_is_rejected);
    RUN(wifi_list_add_remove_prefer);
    RUN(wifi_list_capacity);
    RUN(wifi_set_first_replaces_and_drops_a_duplicate);
    RUN(wifi_networks_round_trip_sealed_and_plain);
    RUN(bad_wifi_extra_is_rejected);
    RUN(slot_info_empty_and_blanked);
    RUN(slot_info_sealed_pair_and_damage);
    RUN(slot_info_under_another_key_does_not_open);
    RUN(slot_info_out_of_bounds_contents);
    RUN(slot_info_plain_refused_and_in_use_rules);
    RUN(slot_info_in_use_wraps_around);
    RUN(format3_header_metadata);
    RUN(format3_bad_headers);
    RUN(newer_record_is_kept_and_saves_go_elsewhere);
    RUN(newer_schema_loads_by_min_schema);
    RUN(both_slots_newer_refuses_saves);
    RUN(downgrade_after_upgrade_loads_the_older_record);
    RUN(sealed_newer_record_must_open);
    RUN(plain_newer_record_and_the_scrub);
    RUN(legacy_blanked_slot_is_empty);
    RUN(older_schema_beside_newer_is_not_resaved);
    RUN(newer_record_with_unknown_flag_is_kept);
    RUN(plain_sealed_in_place_beside_sealed_newer);
    RUN(tlv_table_rules);
    RUN(tlv_worst_case_fits);
    RUN(tlv_round_trip_everything);
    RUN(tlv_field_repair);
    RUN(tlv_bad_structure);
    RUN(tlv_fields_of_the_wrong_kind_are_dropped);
    RUN(tlv_unknown_fields_are_carried);
    RUN(tlv_sd_card_detect);
    RUN(tlv_ext4_group);
    RUN(tlv_sd_clock);
    RUN(tlv_other_clocks);
    RUN(tlv_carry_overflow);
    RUN(tlv_newer_record_not_taken_exactly_is_kept);
    RUN(tlv_verifier_fields_come_together);
    RUN(tlv_newer_record_missing_a_field_loads);
    RUN(retired_ssh_user_is_ignored);
    RUN(stray_first_password_is_dropped_on_load);
    RUN(raw_records_are_refused);
    RUN(save_refuses_out_of_range_contents);
    RUN(new_owner_secret_kept_when_saved);
    RUN(new_owner_secret_dropped_when_save_fails);
    RUN(existing_owner_secret_kept_when_save_fails);
    RUN(owner_secret_without_random_or_sealer);
    RUN(config_reset_survives_a_power_cut_anywhere);
    RUN(config_reset_empty_record_and_newer_slot);
    RUN(golden_legacy_records_refused);
    RUN(golden_f3_plain_records);
    RUN(golden_f3_schema12_loses_its_keys_only);
    RUN(golden_f3_schema13_plain_record);
    RUN(golden_f3_newer_plain_record_is_carried);
    RUN(user_names_follow_the_rule);
    RUN(user_add_gives_stable_uids);
    RUN(user_uid_is_never_reused);
    RUN(user_limits);
    RUN(key_listed_for_two_users);
    RUN(key_remove_user_removes_the_key_with_its_last);
    RUN(user_remove_with_a_shared_key);
    RUN(users_and_keys_round_trip);
    RUN(no_users_writes_no_user_fields);
    RUN(users_bad_entries_are_dropped_one_by_one);
    RUN(users_bad_key_entries_are_dropped_one_by_one);
    RUN(a_dropped_user_leaves_its_keys);
    RUN(users_next_uid_is_repaired);
    RUN(users_and_keys_past_their_limits);
    RUN(users_save_refuses_what_a_load_would_drop);
    RUN(old_keys_tag_is_counted_and_dropped);
    RUN(users_worst_case_size);
    RUN(groups_add_and_remove);
    RUN(groups_join_and_leave);
    RUN(groups_round_trip);
    RUN(groups_fit_the_carry_room);
    RUN(groups_bad_entries_are_dropped_one_by_one);
    RUN(groups_bad_members_are_dropped_one_by_one);
    RUN(groups_next_uid_and_names_meet_users);
    RUN(groups_save_refuses_what_a_load_would_drop);
    RUN(erase_starts_the_uids_again);
    RUN(newer_schema_with_users_loads);
    RUN(schema_13_is_not_newer);
)
