// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The one question src/tls/tls.c asks the tunnel, in tests/test_tls_conn.c.
#pragma once

#include <stdbool.h>

#include "lwip/tcp.h"

bool wg_covers(const ip_addr_t *addr);
