// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What lwIP's resolver does with the board's lookups, counted (#616; docs/design/dns.md §3.3):
// each lookup is a hit (a name answered from lwIP's 4-entry table at once), a miss (a query goes
// out), or refused (lwIP took none: its table is full of queries in flight), and an IP literal
// counts as none of them. A ring of the last DNS_STATS_RING names keeps when each was last
// answered, so a miss for a name answered shortly before (inside its TTL: an eviction) shows.
// Pure C, host tested (tests/test_dns_stats.c); src/net/resolve.c feeds it from lwIP.

#ifndef SOS_NET_DNS_STATS_H
#define SOS_NET_DNS_STATS_H

#include <stdbool.h>
#include <stdint.h>

#define DNS_STATS_RING     8
#define DNS_STATS_NAME_MAX 40           // bytes of a name kept; longer names are cut
#define DNS_STATS_NEVER    UINT32_MAX   // "asked again" when the name has no answer in the ring

typedef enum { DNS_R_OK, DNS_R_INPROGRESS, DNS_R_OTHER } dns_result_t;
typedef enum { DNS_HIT, DNS_MISS, DNS_REFUSED, DNS_LITERAL } dns_outcome_t;

typedef struct {
    uint32_t hits, misses, refused;
} dns_counts_t;

// One lookup of `name` (`literal`: an IP address, not a name) that lwIP answered with `r`,
// counted. For a miss, *asked_again_s is the seconds since the name's last answer if it is
// in the ring, else DNS_STATS_NEVER.
dns_outcome_t dns_stats_lookup(const char *name, bool literal, dns_result_t r, uint64_t now_us,
                               uint32_t *asked_again_s);

// lwIP answered `name` (a query that went out) at now_us: into the ring, the oldest out.
void dns_stats_answer(const char *name, uint64_t now_us);

void dns_stats_counts(dns_counts_t *out);
// Back to nothing counted and an empty ring: for the host tests (the firmware counts since boot).
void dns_stats_reset(void);

#endif
