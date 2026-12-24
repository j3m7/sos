// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/config.c: the configuration record in flash. On an open board anyone with USB
// access can write a plain record (`ninja provision` does), so its contents are untrusted.
// Random bytes would almost never pass the CRC, so each slot is built here: a header chosen by
// the input (a legacy one with a known length, or a format 3 one with the input's schema, flags
// and payload length) with the right CRC, around payload bytes from the input, sealed with a
// stand-in sealer when the input says so. Then
// config_load() validates and loads it, and the loaded strings are read back to the end.
//
// config.c and config_tlv.c are included to get at the record's private layout
// (record_header_t). Legacy (format 1/2) headers are still generated: they are no longer read
// (stage 5 of #351) and must come out as bad headers, whatever follows them.

#include "../../src/core/config.c"  // NOLINT(bugprone-suspicious-include): see above
#include "../../src/core/config_tlv.c"  // NOLINT(bugprone-suspicious-include): see above
#include "../../src/core/pins.c"  // NOLINT(bugprone-suspicious-include): see above

#include <stdlib.h>

#include "fuzz.h"

static uint8_t slots[2][CONFIG_SLOT_SIZE];

static const uint8_t *slot_read_fn(void *ctx, unsigned slot) {
    (void)ctx;
    return slots[slot];
}

static bool slot_write_fn(void *ctx, unsigned slot, const void *data, size_t len) {
    (void)ctx; (void)slot; (void)data; (void)len;
    return false;                                   // loading only
}

// A stand-in sealer, so the paths behind the seal (opening into io, decoding the plaintext) are
// fuzzed too: a zero nonce, the plaintext XORed with 0x5a, and a tag that is the CRC of the
// associated data and the plaintext, four times. Not cryptography: the record builders below
// seal with it, and a record the input changed afterwards doesn't open, like a real one.
static uint32_t fz_tag(const uint8_t *aad, size_t aad_len, const uint8_t *plain, size_t len) {
    return config_crc_update(config_crc_update(0, aad, aad_len), plain, len);
}

static bool fz_seal(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                    size_t len, uint8_t *out) {
    (void)ctx;
    memset(out, 0, SEALER_NONCE_LEN);
    for (size_t i = 0; i < len; i++)
        out[SEALER_NONCE_LEN + i] = plain[i] ^ 0x5a;
    uint32_t tag = fz_tag(aad, aad_len, plain, len);
    for (size_t i = 0; i < SEALER_TAG_LEN; i += 4)
        memcpy(out + SEALER_NONCE_LEN + len + i, &tag, 4);
    return true;
}

static bool fz_open(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *sealed,
                    size_t sealed_len, uint8_t *plain) {
    (void)ctx;
    if (sealed_len < SEALER_OVERHEAD)
        return false;
    size_t len = sealed_len - SEALER_OVERHEAD;
    for (size_t i = 0; i < len; i++)
        plain[i] = sealed[SEALER_NONCE_LEN + i] ^ 0x5a;
    uint32_t tag = fz_tag(aad, aad_len, plain, len);
    for (size_t i = 0; i < SEALER_TAG_LEN; i += 4)
        if (memcmp(sealed + SEALER_NONCE_LEN + len + i, &tag, 4) != 0)
            return false;
    return true;
}

static const sealer_t fz_sealer = { fz_seal, fz_open, NULL };

static uint32_t fuzz_u32(const uint8_t **data, size_t *size) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++)
        v = v << 8 | fuzz_byte(data, size);
    return v;
}

// Payload bytes from the input after a header of hlen bytes; the rest stays 0xff.
static void fill_payload(uint8_t *slot, size_t hlen, size_t len, const uint8_t **data,
                         size_t *size) {
    size_t n = *size < len ? *size : len;
    memcpy(slot + hlen, *data, n);
    *data += n;
    *size -= n;
}

// The legacy header firmware before format 3 wrote, and the lengths it used (frozen: only so
// that the fuzzer can still produce such records).
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t length;
    uint32_t seq;
    uint32_t crc;
} legacy_header_t;
#define LEGACY_HEADER_LEN sizeof(legacy_header_t)
#define LEGACY_AAD offsetof(legacy_header_t, crc)
static const uint16_t record_lengths[] = {
    1540, 1606, 1638, 1640, 1644, 1676, 1796, 2184, 2188, 2292,
};

static void build_legacy(uint8_t *slot, uint8_t sel, const uint8_t **data, size_t *size) {
    size_t nlengths = sizeof(record_lengths) / sizeof(record_lengths[0]);
    legacy_header_t h = {
        .magic = CONFIG_MAGIC,
        .version = (sel & 0x40) ? CONFIG_FORMAT_LEGACY_SEALED : CONFIG_FORMAT_LEGACY_PLAIN,
        .length = record_lengths[(sel & 0x1f) % nlengths],
    };
    h.seq = fuzz_u32(data, size);
    bool sealed = h.version == CONFIG_FORMAT_LEGACY_SEALED;
    size_t stored = (size_t)h.length + (sealed ? (size_t)SEALER_OVERHEAD : 0);
    memcpy(slot, &h, LEGACY_HEADER_LEN);
    if (sealed) {
        static uint8_t plain[CONFIG_SLOT_SIZE];
        memset(plain, 0xff, sizeof(plain));
        fill_payload(plain, 0, h.length, data, size);
        fz_seal(NULL, slot, LEGACY_AAD, plain, h.length, slot + LEGACY_HEADER_LEN);
    } else {
        fill_payload(slot, LEGACY_HEADER_LEN, h.length, data, size);
    }
    uint32_t crc = config_crc_update(0, slot, LEGACY_AAD);
    h.crc = config_crc_update(crc, slot + LEGACY_HEADER_LEN, stored);
    if (sel & 0x80)
        h.crc ^= 1;                                 // sometimes wrong, to take that path too
    memcpy(slot, &h, LEGACY_HEADER_LEN);
}

static void build_f3(uint8_t *slot, uint8_t sel, const uint8_t **data, size_t *size) {
    uint8_t shape = fuzz_byte(data, size);
    record_header_t h = {
        .magic = CONFIG_MAGIC,
        .format = CONFIG_FORMAT_3,
        // Schemas 9 to 13: below format 3's first, the raw one, the field ones, newer ones.
        // Absolute, so the seeds in tests/fuzz/corpus/config keep their meaning.
        .schema = (uint16_t)(9 + (shape & 0x07) % 5),
        .flags = (sel & 0x40) ? FLAG_SEALED : 0,
    };
    h.min_schema = (shape & 0x08) ? (uint16_t)(h.schema + 1) : h.schema;
    if (shape & 0x40)
        h.min_schema = CONFIG_SCHEMA_MIN_WRITE;     // a newer schema this firmware may use
    if (shape & 0x10)
        h.flags |= (uint16_t)(fuzz_byte(data, size) << 1);
    size_t want = h.schema == 10 ? 2292 : sizeof(sos_config_t);   // 2292: stage 1's raw size
    h.payload_len = (shape & 0x20) ? fuzz_u32(data, size) % (CONFIG_SLOT_SIZE + 16)
                                   : (uint32_t)want;
    h.seq = fuzz_u32(data, size);
    for (size_t i = 0; i < sizeof(h.writer); i++)
        h.writer[i] = (char)fuzz_byte(data, size);
    h.saved_at = fuzz_u32(data, size);
    size_t stored = h.payload_len < CONFIG_SLOT_SIZE - HEADER_LEN ? h.payload_len
                                                                  : CONFIG_SLOT_SIZE - HEADER_LEN;
    memcpy(slot, &h, HEADER_LEN);
    if ((h.flags & FLAG_SEALED) && stored >= SEALER_OVERHEAD) {
        // The input gives the plaintext; it is sealed under the header as associated data.
        static uint8_t plain[CONFIG_SLOT_SIZE];
        memset(plain, 0xff, sizeof(plain));
        fill_payload(plain, 0, stored - SEALER_OVERHEAD, data, size);
        fz_seal(NULL, slot, HEADER_AAD, plain, stored - SEALER_OVERHEAD, slot + HEADER_LEN);
    } else {
        fill_payload(slot, HEADER_LEN, stored, data, size);
    }
    uint32_t crc = config_crc_update(0, slot, HEADER_AAD);
    h.crc = config_crc_update(crc, slot + HEADER_LEN, stored);
    if (sel & 0x80)
        h.crc ^= 1;
    memcpy(slot, &h, HEADER_LEN);
}

static void build_slot(uint8_t *slot, const uint8_t **data, size_t *size) {
    memset(slot, 0xff, CONFIG_SLOT_SIZE);
    if (!*size)
        return;                                     // erased
    uint8_t sel = fuzz_byte(data, size);
    if (sel & 0x20)
        build_f3(slot, sel, data, size);
    else
        build_legacy(slot, sel, data, size);
}

static size_t len_of(const char *s, size_t size) {
    size_t n = strlen(s);                           // runs off the field if not terminated
    if (n >= size)
        abort();
    return n;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    build_slot(slots[0], &data, &size);
    build_slot(slots[1], &data, &size);
    const config_store_t store = {slot_read_fn, slot_write_fn, NULL, &fz_sealer, false, NULL,
                                  NULL};
    config_stored(&store);
    sos_config_t cfg;
    uint32_t seq;
    if (!config_load(&store, &cfg, &seq))
        return 0;
    // What the firmware then uses as C strings must be terminated inside its field.
    len_of(cfg.hostname, sizeof(cfg.hostname));
    len_of(cfg.ntp_server, sizeof(cfg.ntp_server));
    len_of(cfg.wifi_country, sizeof(cfg.wifi_country));
    len_of(cfg.console_password, sizeof(cfg.console_password));
    if (cfg.key_count > CONFIG_MAX_KEYS)
        abort();
    for (unsigned i = 0; i < cfg.key_count; i++)
        len_of(cfg.keys[i].comment, sizeof(cfg.keys[i].comment));
    // The users and the keys' uids: only what a save accepts comes out of a load (a bad entry
    // is dropped by itself).
    if (!users_valid(&cfg, name_check) || !groups_valid(&cfg, name_check))
        abort();
    for (unsigned i = 0; i < cfg.user_count; i++)
        len_of(cfg.users[i].name, sizeof(cfg.users[i].name));
    for (unsigned i = 0; i < cfg.group_count; i++)
        len_of(cfg.groups[i].name, sizeof(cfg.groups[i].name));
    for (unsigned i = 0; i < cfg.key_count; i++)
        for (unsigned j = 0; j < cfg.keys[i].uid_count; j++)
            if (!config_user_name(&cfg, cfg.keys[i].uids[j]))
                abort();
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        len_of(cfg.wifi[i].ssid, sizeof(cfg.wifi[i].ssid));
        len_of(cfg.wifi[i].password, sizeof(cfg.wifi[i].password));
    }
    // Carried fields stay inside carry[], and whatever loaded survives a save: encoded (as the
    // plain record the fuzz store writes), decoded with nothing to repair, and encoded again,
    // it gives the same bytes. (Compared as encodings: a raw-struct record may hold bytes past
    // a string's terminator that no encoding keeps.)
    if (cfg.carry_len > CONFIG_CARRY_MAX)
        abort();
    static uint8_t enc[CONFIG_SLOT_SIZE], again[CONFIG_SLOT_SIZE];
    static sos_config_t back;
    size_t len = config_tlv_encode(&cfg, false, enc, sizeof(enc));
    if (len == SIZE_MAX)
        abort();
    memset(&back, 0, sizeof(back));
    unsigned repaired = 0;
    if (config_tlv_decode(enc, len, false, &back, &repaired, NULL) != CONFIG_TLV_OK || repaired)
        abort();
    size_t len2 = config_tlv_encode(&back, false, again, sizeof(again));
    if (len2 != len || memcmp(enc, again, len) != 0)
        abort();
    return 0;
}
