// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The settings records identity and system (docs/design/settings-store.md §4). The third, network,
// is net/net_settings.h.

#ifndef SOS_SETRECORDS_H
#define SOS_SETRECORDS_H

#include "core/config.h"
#include "core/settab.h"

// Record ids: in every record's header, never renumbered.
enum { SETREC_IDENTITY = 1, SETREC_SYSTEM = 2, SETREC_NETWORK = 3 };

// Where copy 0 or 1 of a record is: its 4 KB sector counted from the end of flash, 1 the last
// (core/flashlayout.h; no SDK, as tools/host/mkconfig.c needs it too). The copies of a record are
// in two groups, with sectors that aren't settings between them.
#define SETREC_SECTOR_FROM_END(id, copy) ((copy) ? 10u - (id) : 4u - (id))
// 1 to 3 and 7 to 9: six different sectors, and never 4 to 6, which are other stores'.
_Static_assert(SETREC_SECTOR_FROM_END(SETREC_NETWORK, 0) == 1 &&
               SETREC_SECTOR_FROM_END(SETREC_SYSTEM, 0) == 2 &&
               SETREC_SECTOR_FROM_END(SETREC_IDENTITY, 0) == 3 &&
               SETREC_SECTOR_FROM_END(SETREC_NETWORK, 1) == 7 &&
               SETREC_SECTOR_FROM_END(SETREC_SYSTEM, 1) == 8 &&
               SETREC_SECTOR_FROM_END(SETREC_IDENTITY, 1) == 9, "where the settings are");

#define IDENTITY_HOST_KEY_MAX 216       // the key's DER form, Ed25519
#define IDENTITY_WG_KEY       32

// Whose board it is: what it made itself and can't get back, and the console password.
typedef struct {
    uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN];
    uint32_t console_iterations;        // the password's verifier: these three, or none of them
    uint8_t console_salt[CONFIG_CONSOLE_SALT_LEN];
    uint8_t console_verifier[CONFIG_CONSOLE_VERIFIER_LEN];
    uint8_t host_key_len;
    uint8_t host_key[IDENTITY_HOST_KEY_MAX];
    uint8_t wg_private[IDENTITY_WG_KEY];
} settings_identity_t;

extern const settab_t settings_identity_table;      // settings_identity_t
// sos_config_t, without its owner secret, verifier and carried fields.
extern const settab_t settings_system_table;

// The longest lists, checked against the tables by tests/test_settab.c.
#define IDENTITY_LONGEST        356u
#define SYSTEM_LONGEST          3225u
// Unsealed: with the console password, without the networks' keys (five entries of 4 + 73).
#define SYSTEM_WIFI_KEYS        385u
#define SYSTEM_LONGEST_UNSEALED (SYSTEM_LONGEST - SYSTEM_WIFI_KEYS + 4u + CONFIG_CONSOLE_PW_MAX)
_Static_assert(IDENTITY_LONGEST + SETTAB_ROOM <= SETREC_MAX &&
               SYSTEM_LONGEST + SETTAB_ROOM <= SETREC_MAX &&
               SYSTEM_LONGEST_UNSEALED + SETTAB_ROOM <= SETREC_MAX, "room for newer firmware");

#endif
