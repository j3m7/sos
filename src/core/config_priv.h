// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What src/core/config.c (format 3 records) and src/core/config_tlv.c (their fields) share.
// Not for other users: config.h is the interface. docs/design/config-format.md §3, §4.1.

#ifndef SOS_CONFIG_PRIV_H
#define SOS_CONFIG_PRIV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/config.h"

#define CONFIG_MAGIC 0x43534f53u    // "SOSC", at offset 0 of every record
// The 16-bit field at offset 4 tells the formats apart: format 3's `format`, or the legacy
// header's `version` (1 plain, 2 sealed). Legacy records are no longer read (stage 5 of #351:
// they are CONFIG_SLOT_BAD_HEADER), but a legacy plain header is still recognised, so that a
// leftover one beside the sealed configuration is erased: it may hold a Wi-Fi password.
#define CONFIG_FORMAT_OFFSET 4
#define CONFIG_FORMAT_LEGACY_PLAIN  1
#define CONFIG_FORMAT_LEGACY_SEALED 2
#define CONFIG_FORMAT_3             3

// --- schema 11: tag-length-value (config_tlv.c; docs/design/config-format.md §4.1) --------------

#define CONFIG_TAG_SECRET    0x8000u    // only in a sealed record
#define CONFIG_TAG_PROVISION 0x4000u    // only in a plain record
#define CONFIG_TAG_ID(tag)   ((tag) & 0x3fffu)

enum {
    CONFIG_TLV_STR = 1,     // a char array: up to size - 1 bytes, no NUL
    CONFIG_TLV_U8, CONFIG_TLV_U16, CONFIG_TLV_U32, CONFIG_TLV_I8, CONFIG_TLV_I16,
    CONFIG_TLV_BYTES,       // exactly size bytes
    CONFIG_TLV_KEY,         // one trusted key per field: blob length (u8), blob, comment length
                            // (u8), comment, its uids (u16 each, 1 to 8)
    CONFIG_TLV_USER,        // one user per field: uid (u16), name (1..16 bytes)
    CONFIG_TLV_OLD_KEY,     // tag 5, a trusted key from before users: counted and dropped
    CONFIG_TLV_NET,         // one extra Wi-Fi network per field: SSID length (u8), SSID, passphrase
    CONFIG_TLV_RETIRED,     // a field no longer used: skipped when read, never written
    CONFIG_TLV_GROUP,       // one group per field: gid (u16), name length (u8), name (1..12), then
                            // its members' uids (u16 each, 0..7)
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
// CONFIG_REPAIRED_FIELDS in *repaired and stays at its default; a user or key entry that is
// malformed is dropped by itself (and counted in *dropped, if not NULL, with the keys of tag 5,
// which a record from before users holds), a group entry likewise. CONFIG_TLV_BAD: the list itself
// is malformed (a length past the end, a known field twice or under other flags, more keys, users,
// groups or networks than there is room for). Values are not range-checked here (config.c does), and nor is
// whether a key's uids or a group's members are users'.
int config_tlv_decode(const uint8_t *p, size_t len, bool sealed, sos_config_t *c,
                      unsigned *repaired, config_dropped_t *dropped);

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
     CONFIG_MAX_KEYS * (4 + 1 + CONFIG_KEY_BLOB_MAX + 1 + CONFIG_KEY_COMMENT_MAX +             \
                        2 * CONFIG_KEY_USERS_MAX) +                                             \
     CONFIG_MAX_USERS * (4 + 2 + CONFIG_USER_NAME_MAX) + (4 + 2) +                              \
     CONFIG_MAX_GROUPS * (4 + 2 + 1 + CONFIG_GROUP_NAME_MAX + 2 * CONFIG_GROUP_MEMBERS_MAX) +   \
     (4 + 2) + (4 + CONFIG_NTP_SERVER_MAX) + (4 + CONFIG_CERTS_HASH_LEN) + (4 + 1) + (4 + 1) +  \
     (4 + 3) + (4 + CONFIG_OWNER_SECRET_LEN) + (4 + 4) + (4 + CONFIG_CONSOLE_SALT_LEN) +        \
     (4 + CONFIG_CONSOLE_VERIFIER_LEN) + (4 + CONFIG_CONSOLE_PW_MAX) + (4 + 1) + (4 + 2) +      \
     CONFIG_WIFI_EXTRA * (4 + 1 + CONFIG_SSID_MAX + CONFIG_PASSWORD_MAX) + (4 + 2) + (4 + 2) +  \
     (4 + CONFIG_TZ_NAME_MAX) + (4 + CONFIG_TZ_RULE_MAX) + (4 + 1) +                         \
     (4 + CONFIG_DNS_SERVERS * 4) + (4 + 4) + (4 + 1) + (4 + 4) + (4 + 1) +                    \
     (4 + 1) + (4 + 2) + (4 + 2) + (4 + 1) + (4 + 2) + 3 * (4 + 1) + CONFIG_CARRY_MAX)

// CRC-32 (IEEE 802.3, as zlib) continued over len more bytes.
uint32_t config_crc_update(uint32_t crc, const void *data, size_t len);

// Zero len bytes in a way the compiler keeps.
void config_wipe(void *p, size_t len);

// Is a configuration within bounds (what config_save() requires)?
bool config_contents_valid(const sos_config_t *c);

// Its lists alone, for core/setrecords.c: networks, keys, users and groups, and how they refer to
// each other. Not quite config_contents_valid()'s rules: the first network must be valid too, and
// of a name only the form counts, not whether it is a word that is refused where names are typed.
bool config_lists_valid(const sos_config_t *c);

// What a plain record never carries (the owner secret, the verifier), for a configuration
// loaded from one: zeroed.
void config_strip_plain(sos_config_t *c);

#endif
