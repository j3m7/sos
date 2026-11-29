// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What src/core/config.c (format 3 records) and src/core/config_legacy.c (the format 1/2
// records of older firmware) share. Not for other users: config.h is the interface.
// docs/design/config-format.md §3, §6.1.

#ifndef SOS_CONFIG_PRIV_H
#define SOS_CONFIG_PRIV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/config.h"

#define CONFIG_MAGIC 0x43534f53u    // "SOSC", at offset 0 of every record
// The 16-bit field at offset 4 tells the formats apart: the legacy header's `version` (1 plain,
// 2 sealed) or format 3's `format`.
#define CONFIG_FORMAT_OFFSET 4
#define CONFIG_FORMAT_LEGACY_PLAIN  1
#define CONFIG_FORMAT_LEGACY_SEALED 2
#define CONFIG_FORMAT_3             3

// The schema the legacy reader's output has: a legacy record of any length loads as this
// schema (the fields it lacks as 0), and then goes through the migration chain like a format 3
// record of this schema.
#define CONFIG_SCHEMA_LEGACY 10

// --- the raw layout (schema 10 and the legacy records) -------------------------------------------
//
// The configuration as firmware up to schema 10 stored it: the bytes of its struct, which
// config_raw_t freezes (sos_config_t has moved on). Legacy records hold its first `length` bytes,
// schema 10 records all 2292. FROZEN: never change a field, its size or its place.
#define CONFIG_RAW_SSID_MAX 32
#define CONFIG_RAW_USER_MAX 32
typedef struct {
    char wifi_ssid[CONFIG_RAW_SSID_MAX + 1];
    char wifi_password[CONFIG_PASSWORD_MAX + 1];
    char hostname[CONFIG_HOSTNAME_MAX + 1];
    char ssh_user[CONFIG_RAW_USER_MAX + 1];         // retired (schema 12): read, never used
    uint8_t key_count;
    config_key_t keys[CONFIG_MAX_KEYS];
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

// Are the first `length` bytes of a raw configuration within bounds? (The fields past `length`
// are not looked at: they load as 0.) A raw record is all or nothing: one bad field fails it.
bool config_raw_valid(const config_raw_t *r, size_t length);

// What a plain raw record never carries, whatever its bytes say: the owner secret and the
// console password's verifier. And what a sealed one never carries: the console password.
void config_raw_strip_plain(config_raw_t *r);
void config_raw_strip_sealed(config_raw_t *r);

// The configuration a (checked) raw record holds, in today's struct: the first network and the
// others become wifi[], the retired SSH user name is dropped. *out is overwritten.
void config_from_raw(const config_raw_t *r, sos_config_t *out);

// --- schema 11: tag-length-value (config_tlv.c; docs/design/config-format.md §4.1) --------------

#define CONFIG_TAG_SECRET    0x8000u    // only in a sealed record
#define CONFIG_TAG_PROVISION 0x4000u    // only in a plain record
#define CONFIG_TAG_ID(tag)   ((tag) & 0x3fffu)

enum {
    CONFIG_TLV_STR = 1,     // a char array: up to size - 1 bytes, no NUL
    CONFIG_TLV_U8, CONFIG_TLV_U16, CONFIG_TLV_U32, CONFIG_TLV_I8, CONFIG_TLV_I16,
    CONFIG_TLV_BYTES,       // exactly size bytes
    CONFIG_TLV_KEY,         // one trusted key per field: blob length (u8), blob, comment
    CONFIG_TLV_NET,         // one extra Wi-Fi network per field: SSID length (u8), SSID, passphrase
};
// Whether a bytes field holds key material: every CONFIG_TLV_BYTES entry says one or the other
// (a host test refuses 0), and every one that does must carry CONFIG_TAG_SECRET.
enum { CONFIG_TLV_KM_NO = 1, CONFIG_TLV_KM_YES = 2 };

typedef struct {
    uint16_t tag;           // id | CONFIG_TAG_SECRET / CONFIG_TAG_PROVISION
    uint8_t kind;           // CONFIG_TLV_*
    uint8_t key_material;   // CONFIG_TLV_KM_* for bytes fields, else 0
    size_t offset, size;    // the field in sos_config_t (lists: the whole array)
} config_tlv_field_t;

extern const config_tlv_field_t config_tlv_fields[];
extern const size_t config_tlv_field_count;

enum { CONFIG_TLV_OK, CONFIG_TLV_BAD, CONFIG_TLV_NO_ROOM };

// Decode a schema 11 payload of len bytes into *c, which the caller zeroed. Fields this kind of
// record may not hold are dropped; unknown fields go to c->carry (CONFIG_TLV_NO_ROOM if they
// don't fit). A field whose value has the wrong size or isn't a string of its field sets
// CONFIG_REPAIRED_FIELDS in *repaired and stays at its default. CONFIG_TLV_BAD: the list itself
// is malformed (a length past the end, a known field twice or under other flags, more keys or
// networks than there is room for). Values are not range-checked here (config.c does).
int config_tlv_decode(const uint8_t *p, size_t len, bool sealed, sos_config_t *c,
                      unsigned *repaired);

// Encode *c for a record of this kind (fields it may not hold left out, defaults left out,
// carried fields after the known ones) into out. Returns the length, or SIZE_MAX if cap is too
// small.
size_t config_tlv_encode(const sos_config_t *c, bool sealed, uint8_t *out, size_t cap);

// The longest payload config_tlv_encode() can produce: every list full, every string at its
// longest, carry[] full. config_tlv_worst_case() computes it from the table; the macro is the
// same sum written out, for a compile-time check (config.c), and a host test keeps the two
// equal.
size_t config_tlv_worst_case(void);
#define CONFIG_TLV_WORST_CASE                                                                   \
    ((4 + CONFIG_SSID_MAX) + (4 + CONFIG_PASSWORD_MAX) + (4 + CONFIG_HOSTNAME_MAX) +           \
     (4 + CONFIG_USER_MAX) +                                                                    \
     CONFIG_MAX_KEYS * (4 + 1 + CONFIG_KEY_BLOB_MAX + CONFIG_KEY_COMMENT_MAX) +                 \
     (4 + 2) + (4 + CONFIG_NTP_SERVER_MAX) + (4 + CONFIG_CERTS_HASH_LEN) + (4 + 1) + (4 + 1) +  \
     (4 + 3) + (4 + CONFIG_OWNER_SECRET_LEN) + (4 + 4) + (4 + CONFIG_CONSOLE_SALT_LEN) +        \
     (4 + CONFIG_CONSOLE_VERIFIER_LEN) + (4 + CONFIG_CONSOLE_PW_MAX) + (4 + 1) + (4 + 2) +      \
     CONFIG_WIFI_EXTRA * (4 + 1 + CONFIG_SSID_MAX + CONFIG_PASSWORD_MAX) + (4 + 2) + (4 + 2) +  \
     (4 + CONFIG_TZ_NAME_MAX) + (4 + CONFIG_TZ_RULE_MAX) + CONFIG_CARRY_MAX)

// CRC-32 (IEEE 802.3, as zlib) continued over len more bytes.
uint32_t config_crc_update(uint32_t crc, const void *data, size_t len);

// Zero len bytes in a way the compiler keeps.
void config_wipe(void *p, size_t len);

// Is a configuration within bounds (what config_save() requires)? The same limits as
// config_raw_valid(), on today's struct.
bool config_contents_valid(const sos_config_t *c);

// What a plain record never carries (the owner secret, the verifier), for a configuration
// loaded from one: zeroed.
void config_strip_plain(sos_config_t *c);

// --- the legacy reader (config_legacy.c; removed in stage 5) ------------------------------------

// What a slot holding a legacy header (the magic, and 1 or 2 at CONFIG_FORMAT_OFFSET) is: one
// of config_slot_kind_t. *info gets the header's fields (format = the legacy version, length,
// seq; schema = which release's length it is, 0 if none). For CONFIG_SLOT_PLAIN and
// CONFIG_SLOT_SEALED, *raw holds the configuration (raw layout, later fields 0, checked by
// config_raw_valid); otherwise *raw is wiped. The caller converts it (config_from_raw) and wipes
// it after use.
config_slot_kind_t config_legacy_inspect(const config_store_t *store, const uint8_t *record,
                                         config_slot_info_t *info, config_raw_t *raw);

#endif
