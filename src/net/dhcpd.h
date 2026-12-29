// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The DHCP server of the board's own Wi-Fi network: what it answers, and who has which address
// (docs/design/access-point.md §7). A subset of RFC 2131. It is the only server on its network, so it
// also lets a client keep an address it knows nothing of, as after a restart of the board (§4.3.2 of
// the RFC would have it say nothing). Allocates nothing; no Pico SDK or lwIP dependency, host tested
// and fuzzed. The caller makes sure that the sender is a client the chip has let in.
//
// Addresses are numbers, the first byte highest. now_s: seconds since the start, never 0.

#ifndef SOS_DHCPD_H
#define SOS_DHCPD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DHCPD_LEASES        16u
#define DHCPD_NAME_MAX      32u             // as the board's own (config_check_hostname())
#define DHCPD_LEASE_S       3600u
#define DHCPD_OFFER_S       60u             // an offer nobody took up
#define DHCPD_DECLINED_S    300u            // an address that a client found in use
#define DHCPD_GONE_S        60u             // a client the chip no longer has
#define DHCPD_ANSWER        308u            // every answer's length: BOOTP had 300 at least
#define DHCPD_ZONE_MAX      30u             // so that every option fits in DHCPD_ANSWER

typedef struct {
    uint32_t address;                       // 0: no such place
    uint32_t until_s;                       // of the lease, the offer or the decline
    uint32_t gone_s;                        // since when the chip hasn't had the client; 0: it has
    uint8_t state;                          // DHCPD_FREE...
    uint8_t mac[6];                         // DHCPD_FREE: who had it last, to give it to them again
    char name[DHCPD_NAME_MAX + 1];          // "": none, or not a valid one, or somebody else's
} dhcpd_lease_t;
enum { DHCPD_FREE, DHCPD_OFFERED, DHCPD_BOUND, DHCPD_DECLINED };

typedef struct {
    uint32_t self;                          // the board's address there
    uint8_t prefix;
    bool routes;                            // the board is the clients' way to other networks
    char own_name[DHCPD_NAME_MAX + 1];
    char zone[DHCPD_ZONE_MAX + 1];          // what the names end in: "home.arpa"
    dhcpd_lease_t lease[DHCPD_LEASES];
} dhcpd_t;

// address/prefix: the board's (ap_conf_address()). clients: at most as many addresses. zone: a valid one
// (ap_conf_domain()). It is no router: set `routes` after it for one.
void dhcpd_start(dhcpd_t *d, uint32_t address, uint8_t prefix, unsigned clients, const char *own_name,
                 const char *zone);

typedef enum {
    DHCPD_NOTHING,                          // no answer, nothing changed that is worth a line
    DHCPD_ANSWERED,                         // an answer, nothing new
    DHCPD_NEW,                              // an answer: *who has a lease now that it hadn't
    DHCPD_FULL,                             // no answer: no address left
    DHCPD_IN_USE,                           // no answer: a client found *who's address in use
} dhcpd_what_t;

// m, all of a datagram to port 67, sent by the hardware address src. DHCPD_ANSWERED and DHCPD_NEW:
// out is the answer, for everybody's port 68. *who may be NULL after the others.
dhcpd_what_t dhcpd_message(dhcpd_t *d, uint32_t now_s, const uint8_t *m, size_t len, const uint8_t src[6],
                           uint8_t out[DHCPD_ANSWER], const dhcpd_lease_t **who);

// Where that answer goes: the address that the client has and uses already (it renews, or has set one by
// hand), as some then listen on that alone; 0: to everybody.
uint32_t dhcpd_to(const dhcpd_t *d, const uint8_t out[DHCPD_ANSWER]);

// The n clients that the chip has: the leases of others end after DHCPD_GONE_S.
void dhcpd_clients(dhcpd_t *d, uint32_t now_s, const uint8_t (*macs)[6], unsigned n);

// The board has another name now: a client that had it loses it.
void dhcpd_rename(dhcpd_t *d, const char *own_name);

// The names of the network, the board's own included: the address of one of n bytes (0: nobody's), and
// the name at an address (NULL: none).
uint32_t dhcpd_address(const dhcpd_t *d, uint32_t now_s, const char *name, size_t n);
const char *dhcpd_name(const dhcpd_t *d, uint32_t now_s, uint32_t address);

// The lease of a client, NULL: it has none.
const dhcpd_lease_t *dhcpd_of(const dhcpd_t *d, uint32_t now_s, const uint8_t mac[6]);

#endif
