// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/config.c: the configuration record in flash. On an open board anyone with USB
// access can write a plain record (`ninja provision` does), so its contents are untrusted.
// Random bytes would almost never pass the CRC, so each slot is built here: a header chosen by
// the input (a legacy one with a known length, or a format 3 one with the input's schema, flags
// and payload length) with the right CRC, around payload bytes from the input. Then
// config_load() validates and loads it, and the loaded strings are read back to the end.
//
// config.c and config_legacy.c are included to get at the records' private layouts
// (record_header_t, legacy_header_t, the lengths).

#include "../../src/core/config.c"  // NOLINT(bugprone-suspicious-include): see above
#include "../../src/core/config_legacy.c"  // NOLINT(bugprone-suspicious-include): see above
#include "../../src/core/config_tlv.c"  // NOLINT(bugprone-suspicious-include): see above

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

static void build_legacy(uint8_t *slot, uint8_t sel, const uint8_t **data, size_t *size) {
    size_t nlengths = sizeof(record_lengths) / sizeof(record_lengths[0]);
    legacy_header_t h = {
        .magic = CONFIG_MAGIC,
        .version = (sel & 0x40) ? CONFIG_FORMAT_LEGACY_SEALED : CONFIG_FORMAT_LEGACY_PLAIN,
        .length = record_lengths[(sel & 0x1f) % nlengths],
    };
    h.seq = fuzz_u32(data, size);
    fill_payload(slot, LEGACY_HEADER_LEN, h.length, data, size);
    memcpy(slot, &h, LEGACY_HEADER_LEN);
    uint32_t crc = config_crc_update(0, slot, LEGACY_AAD);
    h.crc = config_crc_update(crc, slot + LEGACY_HEADER_LEN, h.length);
    if (sel & 0x80)
        h.crc ^= 1;                                 // sometimes wrong, to take that path too
    memcpy(slot, &h, LEGACY_HEADER_LEN);
}

static void build_f3(uint8_t *slot, uint8_t sel, const uint8_t **data, size_t *size) {
    uint8_t shape = fuzz_byte(data, size);
    record_header_t h = {
        .magic = CONFIG_MAGIC,
        .format = CONFIG_FORMAT_3,
        // Mostly this firmware's schema, sometimes older or newer ones.
        .schema = (uint16_t)(CONFIG_SCHEMA - 2 + (shape & 0x07) % 5),
        .flags = (sel & 0x40) ? FLAG_SEALED : 0,
    };
    h.min_schema = (shape & 0x08) ? (uint16_t)(h.schema + 1) : h.schema;
    if (shape & 0x10)
        h.flags |= (uint16_t)(fuzz_byte(data, size) << 1);
    size_t want = schema_payload(h.schema) ? schema_payload(h.schema) : sizeof(sos_config_t);
    h.payload_len = (shape & 0x20) ? fuzz_u32(data, size) % (CONFIG_SLOT_SIZE + 16)
                                   : (uint32_t)want;
    h.seq = fuzz_u32(data, size);
    for (size_t i = 0; i < sizeof(h.writer); i++)
        h.writer[i] = (char)fuzz_byte(data, size);
    h.saved_at = fuzz_u32(data, size);
    size_t stored = h.payload_len < CONFIG_SLOT_SIZE - HEADER_LEN ? h.payload_len
                                                                  : CONFIG_SLOT_SIZE - HEADER_LEN;
    fill_payload(slot, HEADER_LEN, stored, data, size);
    memcpy(slot, &h, HEADER_LEN);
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
    const config_store_t store = {slot_read_fn, slot_write_fn, NULL, NULL, false, NULL, NULL};
    config_stored(&store);
    sos_config_t cfg;
    uint32_t seq;
    if (!config_load(&store, &cfg, &seq))
        return 0;
    // What the firmware then uses as C strings must be terminated inside its field.
    len_of(cfg.wifi_ssid, sizeof(cfg.wifi_ssid));
    len_of(cfg.wifi_password, sizeof(cfg.wifi_password));
    len_of(cfg.hostname, sizeof(cfg.hostname));
    len_of(cfg.ssh_user, sizeof(cfg.ssh_user));
    len_of(cfg.ntp_server, sizeof(cfg.ntp_server));
    len_of(cfg.wifi_country, sizeof(cfg.wifi_country));
    len_of(cfg.console_password, sizeof(cfg.console_password));
    if (cfg.key_count > CONFIG_MAX_KEYS)
        abort();
    for (unsigned i = 0; i < cfg.key_count; i++)
        len_of(cfg.keys[i].comment, sizeof(cfg.keys[i].comment));
    config_wifi_net_t nets[CONFIG_WIFI_NETS];
    unsigned n = wifi_unpack(&cfg, nets);
    for (unsigned i = 0; i < n; i++) {
        len_of(nets[i].ssid, sizeof(nets[i].ssid));
        len_of(nets[i].password, sizeof(nets[i].password));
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
    if (config_tlv_decode(enc, len, false, &back, &repaired) != CONFIG_TLV_OK || repaired)
        abort();
    size_t len2 = config_tlv_encode(&back, false, again, sizeof(again));
    if (len2 != len || memcmp(enc, again, len) != 0)
        abort();
    return 0;
}
