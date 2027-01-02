// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#ifndef SOS_PKG_B64_H
#define SOS_PKG_B64_H

#include <stddef.h>
#include <stdint.h>

// Base64 in one piece, no spaces or line ends: how many bytes it gave, or -1 if it isn't that or doesn't fit. The firmware's rule
// (core/config.c), which the program doesn't have.
int pkg_b64(const char *in, size_t len, uint8_t *out, size_t room);

#endif
