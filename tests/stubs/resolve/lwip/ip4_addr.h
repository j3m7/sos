// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host stand-in for lwIP's ip4_addr.h, for tests/test_resolve.c (which defines the parser).
#pragma once

#include <stdint.h>

typedef struct { uint32_t addr; } ip4_addr_t;

int ip4addr_aton(const char *cp, ip4_addr_t *addr);
