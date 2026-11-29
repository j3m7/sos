// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The legacy reader: configuration records as firmware before format 3 wrote them (header
// version 1 plain, 2 sealed), so a board coming from such firmware keeps its configuration and
// saves it again as format 3 at boot. Nothing writes this format any more.
//
// Isolated on purpose, behind config_legacy_inspect() (config_priv.h): stage 5 of #351 deletes
// this file once dev-1 is on format 3 (docs/design/config-format.md §6.1). The golden records
// in tests/data/config pin what it reads.

#include <string.h>

#include "core/config_priv.h"

// Payload lengths written by each release, oldest first; a record must have one of them, so a
// field is never cut off partway. Frozen: format 3 replaced this scheme.
#define CONFIG_V1_LENGTH offsetof(sos_config_t, ntp_sync_hours)    // up to the end of keys[]
_Static_assert(CONFIG_V1_LENGTH == 1540, "fields before ntp_sync_hours must not move");
#define CONFIG_V2_LENGTH offsetof(sos_config_t, certs_hash)        // + ntp_sync_hours, ntp_server
_Static_assert(CONFIG_V2_LENGTH == 1606, "fields before certs_hash must not move");
#define CONFIG_V3_LENGTH offsetof(sos_config_t, wifi_powersave)    // + certs_hash
_Static_assert(CONFIG_V3_LENGTH == 1638, "fields before wifi_powersave must not move");
#define CONFIG_V4_LENGTH offsetof(sos_config_t, wifi_country)      // + wifi_powersave, rtc_offset
_Static_assert(CONFIG_V4_LENGTH == 1640, "fields before wifi_country must not move");
#define CONFIG_V5_LENGTH offsetof(sos_config_t, owner_secret)      // + wifi_country
_Static_assert(CONFIG_V5_LENGTH == 1644, "fields before owner_secret must not move");
#define CONFIG_V6_LENGTH offsetof(sos_config_t, console_iterations) // + owner_secret
_Static_assert(CONFIG_V6_LENGTH == 1676, "fields before console_iterations must not move");
#define CONFIG_V7_LENGTH offsetof(sos_config_t, wifi_extra)       // + console fields, glitch_detector
_Static_assert(CONFIG_V7_LENGTH == 1796, "fields before wifi_extra must not move");
_Static_assert(offsetof(sos_config_t, glitch_detector) == 1793, "it takes a former padding byte");
_Static_assert(offsetof(sos_config_t, temp_offset) == 1794, "it takes two former padding bytes");
#define CONFIG_V8_LENGTH offsetof(sos_config_t, log_rotate_days)  // + wifi_extra
_Static_assert(CONFIG_V8_LENGTH == 2184, "fields before log_rotate_days must not move");
#define CONFIG_V9_LENGTH offsetof(sos_config_t, tz_name)          // + log rotation settings
_Static_assert(CONFIG_V9_LENGTH == 2188, "fields before tz_name must not move");
#define CONFIG_V10_LENGTH 2292                                     // + tz_name, tz_rule
_Static_assert(CONFIG_RAW_LENGTH == CONFIG_V10_LENGTH,
               "schema 10 is the struct up to tz_rule: the legacy reader loads into it as it is");
static const uint16_t record_lengths[] = {
    CONFIG_V1_LENGTH,
    CONFIG_V2_LENGTH,
    CONFIG_V3_LENGTH,
    CONFIG_V4_LENGTH,
    CONFIG_V5_LENGTH,
    CONFIG_V6_LENGTH,
    CONFIG_V7_LENGTH,
    CONFIG_V8_LENGTH,       // + wifi_extra
    CONFIG_V9_LENGTH,       // + log_rotate_days, log_rotate_minute
    CONFIG_V10_LENGTH,      // + tz_name, tz_rule
};
_Static_assert(sizeof(record_lengths) / sizeof(record_lengths[0]) == CONFIG_SCHEMA_LEGACY,
               "one length per legacy schema");

// The release whose length this is, 1..10, or 0.
static uint16_t length_schema(uint16_t length) {
    for (size_t i = 0; i < sizeof(record_lengths) / sizeof(record_lengths[0]); i++)
        if (length == record_lengths[i])
            return (uint16_t)(i + 1);
    return 0;
}

// The legacy header, then the payload. A plain record's payload is the first `length` bytes of
// sos_config_t. A sealed record's is those bytes sealed: nonce, ciphertext, tag (length +
// SEALER_OVERHEAD bytes), with the header up to the CRC as the associated data.
typedef struct {
    uint32_t magic;
    uint16_t version;       // CONFIG_FORMAT_LEGACY_PLAIN or CONFIG_FORMAT_LEGACY_SEALED
    uint16_t length;        // configuration bytes: one of record_lengths
    uint32_t seq;           // higher = newer (compared with wrap-around)
    uint32_t crc;           // CRC-32 over magic..seq and the payload as stored
} legacy_header_t;

#define LEGACY_HEADER_LEN sizeof(legacy_header_t)
#define LEGACY_AAD offsetof(legacy_header_t, crc)
_Static_assert(LEGACY_HEADER_LEN == 16 && LEGACY_AAD == 12, "the legacy header is frozen");
_Static_assert(offsetof(legacy_header_t, version) == CONFIG_FORMAT_OFFSET,
               "the version is where format 3 keeps its format");

config_slot_kind_t config_legacy_inspect(const config_store_t *store, const uint8_t *record,
                                         config_slot_info_t *info, sos_config_t *tmp) {
    legacy_header_t h;
    memcpy(&h, record, sizeof(h));
    info->format = h.version;
    info->sealed = h.version == CONFIG_FORMAT_LEGACY_SEALED;
    info->length = h.length;
    info->seq = h.seq;
    info->schema = length_schema(h.length);
    memset(tmp, 0, sizeof(*tmp));
    if (!info->schema)
        return CONFIG_SLOT_BAD_HEADER;
    bool sealed = info->sealed;
    size_t stored = (size_t)h.length + (sealed ? SEALER_OVERHEAD : 0);
    uint32_t crc = config_crc_update(0, record, LEGACY_AAD);
    if (h.crc != config_crc_update(crc, record + LEGACY_HEADER_LEN, stored))
        return CONFIG_SLOT_BAD_CRC;
    if (!sealed && store->refuse_plain)
        return CONFIG_SLOT_REFUSED;
    if (sealed && !store->sealer)
        return CONFIG_SLOT_UNOPENED;
    if (!sealed) {
        memcpy(tmp, record + LEGACY_HEADER_LEN, h.length);
        config_strip_plain(tmp);
    } else if (!store->sealer->open(store->sealer->ctx, record, LEGACY_AAD,
                                    record + LEGACY_HEADER_LEN, stored, (uint8_t *)tmp)) {
        config_wipe(tmp, sizeof(*tmp));
        return CONFIG_SLOT_UNOPENED;
    } else {
        config_strip_sealed(tmp);
    }
    if (!config_contents_valid(tmp, h.length)) {
        config_wipe(tmp, sizeof(*tmp));
        return CONFIG_SLOT_INVALID;
    }
    return sealed ? CONFIG_SLOT_SEALED : CONFIG_SLOT_PLAIN;
}
