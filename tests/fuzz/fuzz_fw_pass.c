// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/fw_pass.c: packets between two hosts on each side, in any order, as records of 7 bytes. With no
// rules nothing from the joined network may pass that a client hasn't begun: a model that forgets nothing
// checks it. TCP is kept apart, as only openings are judged.

#include "fuzz.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "net/fw_pass.h"

static void need(bool ok) {
    if (!ok)
        abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static fw_flows_t flows;
    static bool asked[2][4][4][4];          // UDP or ping, client, host, ports
    fw_set_t set = {0};
    fw_limit_t limit[FW_INTERFACES] = {0};
    memset(&flows, 0, sizeof(flows));
    memset(asked, 0, sizeof(asked));
    uint32_t now = 0;
    for (; size >= 7; data += 7, size -= 7) {
        static const uint8_t protocols[] = {FW_UDP, FW_ICMP, FW_TCP, 47};
        bool out = data[0] & 1;
        unsigned c = data[1] & 1, h = data[1] >> 1 & 1, pc = data[2] & 1, ph = data[2] >> 1 & 1;
        uint32_t client = 0xc0a8070au + c, host = 0x0a000009u + h;
        fw_packet_t p = {.protocol = protocols[data[0] >> 1 & 3], .interface = out ? FW_AP : FW_WIFI,
                         .passes = true, .ttl = data[0] >> 3 ? 64 : data[3] & 1, .from = out ? client : host,
                         .to = out ? host : client, .from_port = (uint16_t)(out ? pc : ph),
                         .to_port = (uint16_t)(out ? ph : pc), .tcp_flags = data[3], .icmp_id = (uint16_t)pc};
        p.icmp_type = data[3] & 128 ? FW_ECHO : data[3] & 64 ? FW_ECHO_REPLY : data[3] & 15;
        if (p.protocol == FW_ICMP && (p.icmp_type == FW_UNREACHABLE || p.icmp_type == FW_TIME_EXCEEDED)) {
            p.quoted_protocol = protocols[data[4] & 3];
            p.quotes_echo = p.quoted_protocol == FW_ICMP && data[4] & 4;
            p.quoted_from = data[4] & 8 ? p.to : host;
            p.quoted_to = data[4] & 16 ? p.from : 0x01010101u;
            p.quoted_from_port = p.to_port;
            p.quoted_to_port = p.from_port;
            p.quoted_id = p.icmp_id;
        }
        now += (uint32_t)data[5] << (data[6] & 15);
        int rule;
        fw_action_t a = fw_pass(&set, &flows, &limit[p.interface], &p, now, &rule);
        need(a == FW_TAKE || a == FW_SILENT || (a == FW_LIMITED && p.ttl == 1));
        need((rule == -1 || rule == FW_NOT_JUDGED) && (p.ttl || a == FW_SILENT));
        if (a != FW_TAKE)
            continue;
        need(p.protocol != 47);
        unsigned k = p.protocol == FW_ICMP, ports = k ? pc : pc | ph << 1;
        if (out) {
            if (p.protocol == FW_UDP || p.icmp_type == FW_ECHO)
                asked[k][c][h][ports] = true;
        } else if (p.protocol == FW_TCP) {
            need((p.tcp_flags & (FW_TCP_SYN | FW_TCP_ACK)) != FW_TCP_SYN);
        } else if (p.protocol == FW_UDP) {
            need(asked[0][c][h][ports]);
        } else if (p.icmp_type == FW_ECHO_REPLY) {
            need(asked[1][c][h][ports]);
        } else {
            need((p.icmp_type == FW_UNREACHABLE || p.icmp_type == FW_TIME_EXCEEDED) && p.quoted_from == p.to);
            need(p.quoted_protocol == FW_TCP ||
                 (p.quoted_to == p.from && asked[p.quoted_protocol == FW_ICMP][c][h][p.quoted_protocol == FW_ICMP ? pc : pc | ph << 1]));
        }
    }
    return 0;
}
