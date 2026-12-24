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

#define IDENTITY_HOST_KEY_MAX 216       // the key's DER form, as ssh/hostkey_record.h allows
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
#define SYSTEM_LONGEST          2835u
#define SYSTEM_LONGEST_UNSEALED (SYSTEM_LONGEST + 4u + CONFIG_CONSOLE_PW_MAX)
_Static_assert(IDENTITY_LONGEST + SETTAB_ROOM <= SETREC_MAX &&
               SYSTEM_LONGEST_UNSEALED + SETTAB_ROOM <= SETREC_MAX, "room for newer firmware");

#endif
