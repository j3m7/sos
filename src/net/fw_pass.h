// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the board passes on between its own Wi-Fi network and the one it has joined
// (docs/design/forwarding.md §4). It keeps no table of TCP connections: only a segment that opens one is
// judged by the rules. UDP and pings have nothing in a packet that tells an answer, so the last ones
// are remembered.
//
// Pure like net/fw.h: no lwIP, allocates nothing, host tested and fuzzed.

#ifndef SOS_FW_PASS_H
#define SOS_FW_PASS_H

#include "net/fw.h"

#define FW_FLOWS        48u
#define FW_FLOWS_EACH   16u                 // of one host: it can't push out all of the others'
#define FW_FLOW_MS      120000u             // after its last packet

// A datagram or an echo request that was let through, for its answers.
typedef struct {
    uint32_t from, to, at_ms;
    uint16_t from_port, to_port;            // an echo: its id, and 0
    uint8_t protocol, interface;            // where it came in; protocol 0: free
} fw_flow_t;

typedef struct {
    fw_flow_t flow[FW_FLOWS];
} fw_flows_t;

// p->passes is set, and the caller has seen to its addresses: from a host of the interface it came in on, to
// one behind the other of the two. FW_TAKE: pass it on; the rest as fw_decide().
fw_action_t fw_pass(const fw_set_t *s, fw_flows_t *f, fw_limit_t *l, const fw_packet_t *p, uint32_t now_ms,
                    int *rule);

#endif
