// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The filter for incoming traffic (docs/design/firewall.md) around lwIP: every IPv4 packet of every
// interface goes through it before lwIP sees it. What to do with one is net/fw.h's; here are
// lwIP's buffers, sockets and answers.
//
// lwIP's lock is held in all of these. fw_in() runs in its interrupt.

#ifndef SOS_FW_IN_H
#define SOS_FW_IN_H

#include <stdbool.h>
#include <stdint.h>

#include "net/fw.h"

struct netif;
struct pbuf;

// The rules and policies from now on: copied. Until the first call every interface is open.
void fw_in_use(const fw_set_t *s);

// Who knows the requests of our `ping`: is `id` the identifier of one that runs, and `to` (0: any)
// the address it asks?
void fw_in_pings(bool (*ours)(uint16_t id, uint32_t to));

// True if lwIP may have the packet. False: it is dealt with, and freed.
bool fw_in(struct pbuf *p, struct netif *inp);

// The interface that has this address of the board's; FW_INTERFACES: none.
unsigned fw_in_interface(uint32_t address);

// End the connections to our services that the rules in use wouldn't let in now. Returns how many.
unsigned fw_in_close(void);

typedef struct {
    uint32_t dropped;                       // by a rule, the policy, or as no packet for us
    uint32_t refused;                       // answered with a refusal of the filter's own
    uint32_t limited;                       // dropped, as its answer was over the limit
} fw_in_stats_t;
// Since boot. interface: fw_interface_t.
fw_in_stats_t fw_in_stats(unsigned interface);

#endif
