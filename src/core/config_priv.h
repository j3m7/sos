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

// Schema 10's payload, and the legacy records': the struct's bytes up to tz_rule (2292). The
// fields after it (carry) were never stored that way.
#define CONFIG_RAW_LENGTH offsetof(sos_config_t, carry_schema)
_Static_assert(CONFIG_RAW_LENGTH == 2292, "schema 10 is frozen");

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

// Are the first `length` bytes of a configuration within bounds? (The fields past `length` are
// not looked at: they load as 0.)
bool config_contents_valid(const sos_config_t *c, size_t length);

// What a plain record never carries, whatever its bytes say: the owner secret and the console
// password's verifier (iterations, salt, verifier).
void config_strip_plain(sos_config_t *c);
// What a sealed record never carries: the console password in the clear.
void config_strip_sealed(sos_config_t *c);

// --- the legacy reader (config_legacy.c; removed in stage 5) ------------------------------------

// What a slot holding a legacy header (the magic, and 1 or 2 at CONFIG_FORMAT_OFFSET) is: one
// of config_slot_kind_t. *info gets the header's fields (format = the legacy version, length,
// seq; schema = which release's length it is, 0 if none). For CONFIG_SLOT_PLAIN and
// CONFIG_SLOT_SEALED, *tmp holds the configuration (schema CONFIG_SCHEMA_LEGACY, later fields 0,
// checked by config_contents_valid); otherwise *tmp is wiped. The caller wipes it after use.
config_slot_kind_t config_legacy_inspect(const config_store_t *store, const uint8_t *record,
                                         config_slot_info_t *info, sos_config_t *tmp);

#endif
