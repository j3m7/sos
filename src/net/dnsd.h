// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The DNS server of the board's own Wi-Fi network (docs/design/access-point.md §8): what it says about the
// names of the DHCP server's clients (net/dhcpd.h) and the board's own. It knows nothing else and asks
// nobody: with forwarding, net/ap_dns.c passes on what it refuses. Pure code: host tested and fuzzed. net/ap_dns.h has the socket.

#ifndef SOS_DNSD_H
#define SOS_DNSD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net/dhcpd.h"

#define DNSD_TTL_S      60u
// The header, the longest question (a name of 255 bytes, type, class), and the longest record: a pointer to
// the name, 10 bytes, and NAME.zone as labels.
#define DNSD_ANSWER     (12u + 255u + 4u + 2u + 10u + (DHCPD_NAME_MAX + 1u) + (DHCPD_ZONE_MAX + 2u))

// The answer to m, all of a datagram to port 53. Returns its length; 0: none.
size_t dnsd_answer(const dhcpd_t *d, uint32_t now_s, const uint8_t *m, size_t len, uint8_t out[DNSD_ANSWER]);

// Is that an answer to a question about something else than this network?
bool dnsd_refused(const uint8_t *answer);

// The address of `name`, n bytes: NAME.zone, and with bare also NAME. 0: not a name of this network.
uint32_t dnsd_lookup(const dhcpd_t *d, uint32_t now_s, const char *name, size_t n, bool bare);

#endif
