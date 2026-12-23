// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// SHA-256 for the host tools that are built with nothing but a C compiler (tools/provision.sh).
// Not for the firmware, which has wolfCrypt and the chip's own.

#ifndef SOS_HOSTSHA256_H
#define SOS_HOSTSHA256_H

#include <stddef.h>
#include <stdint.h>

void hostsha256(const uint8_t *data, size_t len, uint8_t out[32]);

#endif
