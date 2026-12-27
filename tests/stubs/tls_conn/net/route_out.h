// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What src/tls/tls.c asks the routes, in tests/test_tls_conn.c.
#pragma once

#include <stdbool.h>

#include "lwip/tcp.h"

bool route_out_reaches(const ip_addr_t *to);
struct netif *route_out_wifi(void);
void tcp_bind_netif(struct tcp_pcb *pcb, const struct netif *netif);
