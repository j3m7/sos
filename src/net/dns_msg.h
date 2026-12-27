// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// DNS messages for SOS's own lookups (net/dns_wifi.h): a query for an IPv4 address, and what a
// server says to it (RFC 1035). Allocates nothing; no Pico SDK or lwIP dependency, host tested and
// fuzzed.

#ifndef SOS_DNS_MSG_H
#define SOS_DNS_MSG_H

#include <stddef.h>
#include <stdint.h>

#define DNS_MSG_NAME_MAX    253u            // of a name asked for, without a dot at the end: any name
#define DNS_MSG_QUERY_MAX   (12u + DNS_MSG_NAME_MAX + 2u + 4u)

// The query into out. Returns its length; 0: that isn't a name to ask for.
size_t dns_msg_query(uint8_t out[DNS_MSG_QUERY_MAX], uint16_t id, const char *name);

typedef enum {
    DNS_MSG_OTHER,                          // no answer to this query: go on waiting
    DNS_MSG_FOUND,
    DNS_MSG_NONE,                           // there is no such name, or it has no address
    DNS_MSG_FAILED,                         // the server can't say: another one may
} dns_msg_t;

// What m, all of a datagram, says to the query with that id and name. DNS_MSG_FOUND: *address, as a
// number, one a host can have.
dns_msg_t dns_msg_answer(const uint8_t *m, size_t len, uint16_t id, const char *name,
                         uint32_t *address);

#endif
