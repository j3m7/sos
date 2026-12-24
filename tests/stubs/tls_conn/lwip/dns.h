// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// lwIP's lookup callback for src/tls/tls.c in tests/test_tls_conn.c, and the one call of a TCP
// client that tests/stubs/lwip_fake/lwip/tcp.h (a server's) doesn't have.
#pragma once

#include "lwip/tcp.h"

typedef void (*dns_found_callback)(const char *name, const ip_addr_t *ipaddr, void *callback_arg);
typedef err_t (*tcp_connected_fn)(void *arg, struct tcp_pcb *tpcb, err_t err);
err_t tcp_connect(struct tcp_pcb *pcb, const ip_addr_t *ipaddr, u16_t port,
                  tcp_connected_fn connected);
#define IP_GET_TYPE(ipaddr) 0
