// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The one question src/tls/tls.c asks the routes, in tests/test_tls_conn.c.
#pragma once

#include <stdbool.h>

#include "lwip/tcp.h"

bool route_out_reaches(const ip_addr_t *to);
