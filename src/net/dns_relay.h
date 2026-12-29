// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Questions of the clients on the board's own Wi-Fi network that its DNS server (net/ap_dns.h) can't answer,
// passed on to the servers of the network the board has joined, while the board forwards
// (docs/design/forwarding.md §6). Questions and answers go through as they are but for their id. Nothing is kept.
//
// lwIP's lock is held in all of these.

#ifndef SOS_DNS_RELAY_H
#define SOS_DNS_RELAY_H

#include <stdbool.h>
#include <stdint.h>

#include "lwip/ip_addr.h"

struct pbuf;
struct udp_pcb;

// Takes a client's question, a DNS message with its one question whole (dnsd_answer() has read it), from this
// address and port. The answer is sent from `server`, the DNS server's socket, on interface `on`. p stays the
// caller's. False: not passed on: no server or socket, or the default route isn't the joined network's.
bool dns_relay_ask(struct pbuf *p, const ip_addr_t *from, uint16_t port, struct udp_pcb *server, struct netif *on);
// Nobody waits any more: before `server` or `on` goes.
void dns_relay_close(void);

#endif
