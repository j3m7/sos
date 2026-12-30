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
struct udp_pcb;

// The rules and policies from now on: copied. Until the first call every interface is open.
void fw_in_use(const fw_set_t *s);

// Who knows the requests of our `ping`: is `id` the identifier of one that runs, and `to` (0: any)
// the address it asks?
void fw_in_pings(bool (*ours)(uint16_t id, uint32_t to));

// This socket is a server's: what comes for it is judged by the rules, as what comes to a TCP
// listener. Without it an unconnected UDP socket counts as waiting for an answer, which always gets
// in. Until udp_remove(). Bind it to its interface too.
void fw_in_serves(struct udp_pcb *u);

// True if lwIP may have the packet. False: it is dealt with, and freed.
bool fw_in(struct pbuf *p, struct netif *inp);

// Pass packets on between the board's own network and the joined one (docs/design/forwarding.md), or not, as from
// the start. Only in firmware with SOS_FEATURE_FORWARD.
void fw_in_forward(bool on);
// Is this the packet that fw_in() has just let through to another host?
bool fw_in_passes(const struct pbuf *p);
// How many it let through since boot that came in on this interface.
uint32_t fw_in_passed(unsigned interface);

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

// How many packets rule `rule` has refused, by its place in the set in use, answered or not; from
// FW_NO_RULE + interface on: how many were refused because no rule fits. Since the last
// fw_in_use(), so that a count never stands beside another rule.
#define FW_NO_RULE      (FW_RULES + FW_PASS_RULES)
uint32_t fw_in_refusals(unsigned rule);

// What was refused since the last call, for the log: of what is sent to the board's own address,
// and of TCP only what opens a connection. The rest is what a network says to everybody, and
// stragglers of connections that are over.
typedef struct {
    uint32_t n;                             // how many; the rest is about the last one
    uint32_t from;
    uint16_t from_port, number;             // TCP and UDP: number is our port; ICMP: the type
    uint8_t protocol, interface;
    int8_t rule;                            // or -1: none fits
    bool before;                            // the rules have changed since
} fw_refused_t;
bool fw_in_refused(fw_refused_t *r);        // false: nothing was
bool fw_in_any_refused(void);               // the same, without lwIP's lock

#endif
