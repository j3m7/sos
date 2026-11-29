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
