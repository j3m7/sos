// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the time sync asks the routes, in tests/test_nts_sync.c and tests/test_clock_sync.c.
#pragma once

#include "net/fw.h"

struct netif;
struct netif *route_out_wifi(void);
unsigned route_out_default(void);
