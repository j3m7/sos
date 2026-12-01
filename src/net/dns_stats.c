// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/dns_stats.h"

#include <string.h>

static dns_counts_t counts;
static struct {
    char name[DNS_STATS_NAME_MAX + 1];  // "" for a free entry
    uint64_t answered_us;
} ring[DNS_STATS_RING];

static int find(const char *name) {
    for (int i = 0; i < DNS_STATS_RING; i++)
        if (ring[i].name[0] && !strncmp(ring[i].name, name, DNS_STATS_NAME_MAX))
            return i;
    return -1;
}

dns_outcome_t dns_stats_lookup(const char *name, bool literal, dns_result_t r, uint64_t now_us,
                               uint32_t *asked_again_s) {
    *asked_again_s = DNS_STATS_NEVER;
    if (r == DNS_R_OTHER) {
        counts.refused++;
        return DNS_REFUSED;
    }
    if (literal)
        return DNS_LITERAL;
    if (r == DNS_R_OK) {
        counts.hits++;
        return DNS_HIT;
    }
    counts.misses++;
    int i = find(name);
    if (i >= 0 && now_us >= ring[i].answered_us) {
        uint64_t s = (now_us - ring[i].answered_us) / 1000000;
        *asked_again_s = s < DNS_STATS_NEVER ? (uint32_t)s : DNS_STATS_NEVER - 1;
    }
    return DNS_MISS;
}

void dns_stats_answer(const char *name, uint64_t now_us) {
    int i = find(name);
    if (i < 0) {                        // a free entry, or the one answered longest ago
        i = 0;
        for (int k = 0; k < DNS_STATS_RING; k++) {
            if (!ring[k].name[0]) {
                i = k;
                break;
            }
            if (ring[k].answered_us < ring[i].answered_us)
                i = k;
        }
        strncpy(ring[i].name, name, DNS_STATS_NAME_MAX);
        ring[i].name[DNS_STATS_NAME_MAX] = '\0';
    }
    ring[i].answered_us = now_us;
}

void dns_stats_counts(dns_counts_t *out) {
    *out = counts;
}

void dns_stats_reset(void) {
    memset(&counts, 0, sizeof(counts));
    memset(ring, 0, sizeof(ring));
}
