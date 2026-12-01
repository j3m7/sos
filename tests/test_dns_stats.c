// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/dns_stats.c: how a lookup's result is counted, and the ring that tells a
// miss for a name answered shortly before (#616).

#include "net/dns_stats.h"
#include "test.h"

#define S ((uint64_t)1000000)

TEST(classification) {
    dns_stats_reset();
    uint32_t again;
    CHECK_EQ(dns_stats_lookup("a.example", false, DNS_R_OK, 1 * S, &again), DNS_HIT);
    CHECK_EQ(dns_stats_lookup("a.example", false, DNS_R_INPROGRESS, 2 * S, &again), DNS_MISS);
    CHECK_EQ(again, DNS_STATS_NEVER);               // never answered: nothing to compare
    CHECK_EQ(dns_stats_lookup("a.example", false, DNS_R_OTHER, 3 * S, &again), DNS_REFUSED);
    CHECK_EQ(dns_stats_lookup("192.0.2.1", true, DNS_R_OK, 4 * S, &again), DNS_LITERAL);
    CHECK_EQ(dns_stats_lookup("192.0.2.1", true, DNS_R_OTHER, 4 * S, &again), DNS_REFUSED);
    dns_counts_t c;
    dns_stats_counts(&c);
    CHECK_EQ(c.hits, 1);
    CHECK_EQ(c.misses, 1);
    CHECK_EQ(c.refused, 2);                         // a literal is no hit, a refusal is counted
}

TEST(asked_again_after_its_answer) {
    dns_stats_reset();
    uint32_t again;
    dns_stats_lookup("imap.gmail.com", false, DNS_R_INPROGRESS, 10 * S, &again);
    dns_stats_answer("imap.gmail.com", 10 * S + 30000);
    // Asked 90 s later and missed: lwIP forgot it inside a 5-minute TTL (an eviction).
    CHECK_EQ(dns_stats_lookup("imap.gmail.com", false, DNS_R_INPROGRESS, 100 * S + 30000, &again),
             DNS_MISS);
    CHECK_EQ(again, 90);
    // A hit says nothing of the sort.
    CHECK_EQ(dns_stats_lookup("imap.gmail.com", false, DNS_R_OK, 101 * S, &again), DNS_HIT);
    CHECK_EQ(again, DNS_STATS_NEVER);
}

TEST(the_ring_keeps_the_last_names) {
    dns_stats_reset();
    uint32_t again;
    char name[32];
    for (int i = 0; i < DNS_STATS_RING + 2; i++) {      // two more names than the ring holds
        snprintf(name, sizeof(name), "host%d.example", i);
        dns_stats_answer(name, (uint64_t)(i + 1) * S);
    }
    // The two answered first are gone; the last eight are there.
    dns_stats_lookup("host0.example", false, DNS_R_INPROGRESS, 100 * S, &again);
    CHECK_EQ(again, DNS_STATS_NEVER);
    dns_stats_lookup("host1.example", false, DNS_R_INPROGRESS, 100 * S, &again);
    CHECK_EQ(again, DNS_STATS_NEVER);
    dns_stats_lookup("host9.example", false, DNS_R_INPROGRESS, 100 * S, &again);
    CHECK_EQ(again, 90);
    // An answer again for a name in the ring updates it, takes no second entry.
    dns_stats_answer("host9.example", 200 * S);
    dns_stats_lookup("host9.example", false, DNS_R_INPROGRESS, 205 * S, &again);
    CHECK_EQ(again, 5);
}

TEST(long_names_are_cut_and_still_match) {
    dns_stats_reset();
    uint32_t again;
    const char *longname = "a-very-long-host-name-for-a-cdn-node.region.example.com";
    dns_stats_answer(longname, 1 * S);
    dns_stats_lookup(longname, false, DNS_R_INPROGRESS, 61 * S, &again);
    CHECK_EQ(again, 60);
}

TEST_MAIN(
    RUN(classification);
    RUN(asked_again_after_its_answer);
    RUN(the_ring_keeps_the_last_names);
    RUN(long_names_are_cut_and_still_match);
)
