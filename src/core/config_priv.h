// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What src/core/config.c has for the settings records (core/setrec.c, core/setrecords.c). Not for
// other users: config.h is the interface.

#ifndef SOS_CONFIG_PRIV_H
#define SOS_CONFIG_PRIV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/config.h"

// CRC-32 (IEEE 802.3, as zlib) continued over len more bytes.
uint32_t config_crc_update(uint32_t crc, const void *data, size_t len);

// Are the lists as a record may hold them: networks, keys, users and groups, and how they refer to
// each other? Of a name only the form counts, not whether it is a word that is refused where names
// are typed.
bool config_lists_valid(const sos_config_t *c);

#endif
