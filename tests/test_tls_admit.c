// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/tls/tls_admit.c: which new TLS connections may open.

#include "tls/tls_admit.h"
#include "test.h"

#define PLENTY (TLS_HEAP_NEEDED * 4)

// A refusal for memory, from tls_admit() or tls_admit_setup(): it says "free memory".
static bool for_memory(const char *refused) {
    return refused && strstr(refused, "free memory");
}

TEST(limits_are_consistent) {
    CHECK(TLS_MAX_USER_CONNS >= 1);
    CHECK(TLS_MAX_USER_CONNS < TLS_MAX_PEOPLE_CONNS);   // always one left for root
    CHECK(TLS_MAX_PEOPLE_CONNS < TLS_MAX_CONNS);        // and one for the system
}

TEST(user_requests_leave_a_slot_for_the_system) {
    for (unsigned u = 0; u < TLS_MAX_USER_CONNS; u++)
        CHECK(tls_admit(u, u, 0, 0, TLS_USER, false, PLENTY, PLENTY, 0) == NULL);
    const unsigned max = TLS_MAX_USER_CONNS;
    const char *why = tls_admit(max, max, 0, 0, TLS_USER, false, PLENTY, PLENTY, 0);
    CHECK(why != NULL && strstr(why, "HTTP requests") != NULL);
    // ...but the system still gets in.
    CHECK(tls_admit(max, max, 0, 0, TLS_SYSTEM, false, PLENTY, PLENTY, 0) == NULL);
}

TEST(system_connection_doesnt_count_against_users) {
    // NTS running: users still get their full share.
    CHECK(tls_admit(1, 0, 0, 0, TLS_USER, false, PLENTY, PLENTY, 0) == NULL);
    CHECK(tls_admit(2, 1, 0, 0, TLS_USER, false, PLENTY, PLENTY, 0) == NULL);
    CHECK(tls_admit(3, 2, 0, 0, TLS_USER, false, PLENTY, PLENTY, 0) != NULL);
}

// Ordinary users can't keep root from the network, nor all of them the system. 4 at most: 2, 1 and 1.
TEST(root_has_a_place_ordinary_users_leave) {
    static const struct { unsigned user, root; const char *user_why, *root_why; } S[] = {
        {0, 0, NULL, NULL},         {1, 0, NULL, NULL}, {2, 0, "(2 at most", NULL}, {0, 1, NULL, NULL},
        {1, 1, NULL, NULL},         {0, 2, NULL, NULL}, {2, 1, "(2 at most", "(3 at most"},
        {1, 2, "(3 at most", "(3 at most"},             {0, 3, "(3 at most", "(3 at most"},
    };
    for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++)
        for (int plain = 0; plain < 2; plain++) {
            unsigned n = S[i].user + S[i].root;
            const char *user = tls_admit(n, S[i].user, S[i].root, 0, TLS_USER, plain, PLENTY, PLENTY, 0);
            const char *root = tls_admit(n, S[i].user, S[i].root, 0, TLS_ROOT, plain, PLENTY, PLENTY, 0);
            CHECK(S[i].user_why ? user && strstr(user, S[i].user_why) : !user);
            CHECK(S[i].root_why ? root && strstr(root, S[i].root_why) : !root);
            CHECK(!tls_admit(n, S[i].user, S[i].root, 0, TLS_SYSTEM, plain, PLENTY, PLENTY, 0));
        }
    // With too little memory root's is refused for that, as anybody's.
    CHECK(for_memory(tls_admit(2, 2, 0, 0, TLS_ROOT, false, TLS_HEAP_NEEDED - 1, PLENTY, 0)));
    CHECK(for_memory(tls_admit(2, 2, 0, 1, TLS_ROOT, false, TLS_HEAP_NEEDED * 2 - 1, PLENTY, 0)));
}

TEST(total_limit) {
    const char *why = tls_admit(TLS_MAX_CONNS, 0, 0, 0, TLS_SYSTEM, false, PLENTY, PLENTY, 0);
    CHECK(why != NULL && strstr(why, "too many TLS connections") != NULL);
    CHECK(tls_admit(TLS_MAX_CONNS, 1, 0, 0, TLS_USER, false, PLENTY, PLENTY, 0) != NULL);
    CHECK(tls_admit(TLS_MAX_CONNS - 1, 0, 0, 0, TLS_SYSTEM, false, PLENTY, PLENTY, 0) == NULL);
}

TEST(low_heap_is_refused) {
    const char *why = tls_admit(0, 0, 0, 0, TLS_USER, false, TLS_HEAP_NEEDED - 1, PLENTY, 0);
    CHECK(why != NULL && strstr(why, "memory") != NULL);
    // The system too.
    CHECK(tls_admit(0, 0, 0, 0, TLS_SYSTEM, false, TLS_HEAP_NEEDED - 1, PLENTY, 0) != NULL);
    CHECK(tls_admit(0, 0, 0, 0, TLS_USER, false, TLS_HEAP_NEEDED, PLENTY, 0) == NULL);
    CHECK(tls_admit(0, 0, 0, 0, TLS_SYSTEM, false, 0, PLENTY, 0) != NULL);
}

TEST(connections_still_opening_count_against_the_heap) {
    // One handshake under way: room for it and the new one is needed.
    CHECK(tls_admit(1, 1, 0, 1, TLS_USER, false, TLS_HEAP_NEEDED * 2, PLENTY, 0) == NULL);
    CHECK(tls_admit(1, 1, 0, 1, TLS_USER, false, TLS_HEAP_NEEDED * 2 - 1, PLENTY, 0) != NULL);
    CHECK(tls_admit(2, 1, 0, 2, TLS_SYSTEM, false, TLS_HEAP_NEEDED * 3 - 1, PLENTY, 0) != NULL);
    CHECK(tls_admit(2, 1, 0, 2, TLS_SYSTEM, false, TLS_HEAP_NEEDED * 3, PLENTY, 0) == NULL);
    // Finished handshakes have already taken their memory: only the new one counts.
    CHECK(tls_admit(2, 2, 0, 0, TLS_SYSTEM, false, TLS_HEAP_NEEDED, PLENTY, 0) == NULL);
}

TEST(refusal_names_the_limit) {
    char expect[16];
    snprintf(expect, sizeof(expect), "(%d at most", TLS_MAX_USER_CONNS);
    const unsigned max = TLS_MAX_USER_CONNS;
    const char *why = tls_admit(max, max, 0, 0, TLS_USER, false, PLENTY, PLENTY, 0);
    CHECK(why && strstr(why, expect) != NULL);
}

TEST(plain_connections_share_the_slots) {
    // Plain http (fetch) counts as a user request: two of any kind, then refused, and the
    // system's slot is still kept.
    CHECK(tls_admit(1, 1, 0, 0, TLS_USER, true, PLENTY, PLENTY, 0) == NULL);
    CHECK(tls_admit(2, 2, 0, 0, TLS_USER, true, PLENTY, PLENTY, 0) != NULL);
    CHECK(tls_admit(2, 2, 0, 0, TLS_USER, false, PLENTY, PLENTY, 0) != NULL);
    CHECK(tls_admit(2, 2, 0, 0, TLS_SYSTEM, false, PLENTY, PLENTY, 0) == NULL);
    CHECK(tls_admit(TLS_MAX_CONNS, 1, 0, 0, TLS_USER, true, PLENTY, PLENTY, 0) != NULL);
}

TEST(plain_connections_need_less_heap) {
    CHECK(TLS_PLAIN_HEAP_NEEDED < TLS_HEAP_NEEDED);
    CHECK(tls_admit(0, 0, 0, 0, TLS_USER, true, TLS_PLAIN_HEAP_NEEDED, PLENTY, 0) == NULL);
    const char *why = tls_admit(0, 0, 0, 0, TLS_USER, true, TLS_PLAIN_HEAP_NEEDED - 1, PLENTY, 0);
    CHECK(why && strstr(why, "memory") != NULL);
    // A TLS handshake under way still needs its share.
    CHECK(tls_admit(1, 0, 0, 1, TLS_USER, true, TLS_HEAP_NEEDED + TLS_PLAIN_HEAP_NEEDED, PLENTY,
                    0) == NULL);
    CHECK(tls_admit(1, 0, 0, 1, TLS_USER, true, TLS_HEAP_NEEDED + TLS_PLAIN_HEAP_NEEDED - 1, PLENTY,
                    0) !=
          NULL);
}

// #487 (F143): with the clock unset only the system's connection (NTS-KE) goes ahead, dates
// waived; a user's TLS connection is refused, a plain one isn't.
TEST(clock_not_set) {
    CHECK(tls_admit_clock(TLS_SYSTEM, false, false) == NULL);
    const char *why = tls_admit_clock(TLS_USER, false, false);
    CHECK(why && strstr(why, "the clock isn't set") && strstr(why, "timectl sync"));
    CHECK(tls_admit_clock(TLS_USER, true, false) == NULL);
    CHECK(tls_admit_clock(TLS_ROOT, false, false) == why);     // root's neither
    CHECK(!tls_dates_waived(TLS_ROOT, false, true));
    CHECK(tls_admit_clock(TLS_USER, false, true) == NULL);
    CHECK(tls_admit_clock(TLS_SYSTEM, false, true) == NULL);
    CHECK(tls_dates_waived(TLS_SYSTEM, false, false));
    CHECK(!tls_dates_waived(TLS_USER, false, false));
    CHECK(!tls_dates_waived(TLS_SYSTEM, true, false));
    CHECK(!tls_dates_waived(TLS_USER, true, false));
}

// #488: dates are relaxed on a set clock only for the system's connection (the NTS-KE retry) that
// asks for it with tls_opts_t.relax_dates; a user's connection never, even if it asks.
TEST(relax_dates_system_only) {
    CHECK(tls_dates_waived(TLS_SYSTEM, true, true));
    CHECK(!tls_dates_waived(TLS_SYSTEM, true, false));
    CHECK(!tls_dates_waived(TLS_USER, true, true));
    CHECK(!tls_dates_waived(TLS_USER, false, true));
    CHECK(tls_dates_waived(TLS_SYSTEM, false, true));     // unset: waived anyway
}

// #490 (F153): TLS to an IP address is refused before it starts.
TEST(ip_literal_hosts) {
    CHECK(tls_host_is_ip("192.168.1.10"));
    CHECK(tls_host_is_ip("10.1"));                       // inet_aton forms too
    CHECK(tls_host_is_ip("127.0.0.1"));
    CHECK(tls_host_is_ip("::1"));
    CHECK(tls_host_is_ip("fe80::1"));
    CHECK(!tls_host_is_ip("letsencrypt.org"));
    CHECK(!tls_host_is_ip("1.2.3.4.nip.io"));
    CHECK(!tls_host_is_ip("123abc"));
    CHECK(!tls_host_is_ip("nas"));                       // F154: a policy row, not refused here
    CHECK(!tls_host_is_ip(""));
    CHECK(!tls_host_is_ip(NULL));
    CHECK(strstr(TLS_IP_HOST, "host name") != NULL);
}

// #687: 101 KB free in all, but in holes. The total passes; the largest block decides: the
// ring and wolfSSL's record buffer must fit in it together.
TEST(holes_refuse_what_the_total_admits) {
    const size_t free_total = 101 * 1024, ring = 8 * 1460;
    const char *why = tls_admit(0, 0, 0, 0, TLS_USER, false, free_total,
                                ring + TLS_BLOCK_NEEDED - 1, ring);
    CHECK(why && !strcmp(why, TLS_NO_BLOCK));
    CHECK(tls_admit(0, 0, 0, 0, TLS_USER, false, free_total, ring + TLS_BLOCK_NEEDED, ring) == NULL);
    // The system's own (NTS) too: a handshake that would fail halfway is no better for it.
    CHECK(tls_admit(0, 0, 0, 0, TLS_SYSTEM, false, free_total, 4096, ring) != NULL);
}

TEST(a_piece_that_fits_either_block_but_not_both_is_refused) {
    const size_t ring = 8 * 1460;
    size_t piece = (ring > TLS_BLOCK_NEEDED ? ring : TLS_BLOCK_NEEDED) + 1024;
    CHECK(piece < ring + TLS_BLOCK_NEEDED);
    CHECK(tls_admit(0, 0, 0, 0, TLS_USER, false, PLENTY, piece, ring) != NULL);
    // fetch's 16-segment ring: 23,360 + 18 KB in one piece.
    const size_t big = 16 * 1460;
    CHECK(tls_admit(0, 0, 0, 0, TLS_USER, false, PLENTY, big + TLS_BLOCK_NEEDED - 1, big) != NULL);
    CHECK(tls_admit(0, 0, 0, 0, TLS_USER, false, PLENTY, big + TLS_BLOCK_NEEDED, big) == NULL);
}

TEST(plain_connections_need_their_ring_only) {
    CHECK(tls_admit(0, 0, 0, 0, TLS_USER, true, PLENTY, 8 * 1460, 8 * 1460) == NULL);
    const char *why = tls_admit(0, 0, 0, 0, TLS_USER, true, PLENTY, 8 * 1460 - 1, 8 * 1460);
    CHECK(why && !strcmp(why, TLS_NO_BLOCK_PLAIN));
}

TEST(the_total_is_still_checked_first) {
    // Short in all: the old message, whatever the largest block.
    const char *why = tls_admit(0, 0, 0, 0, TLS_USER, false, TLS_HEAP_NEEDED - 1, PLENTY, 0);
    CHECK(why && !strcmp(why, "not enough free memory for a TLS connection"));
}

// The card's approved roots load at setup, in one block of the file's size, freed before the
// handshake (#760): the larger of the two is needed, after what connections still opening need.
TEST(the_roots_file_counts_at_setup) {
    size_t big = 63 * 1024, small = 2 * 1024;
    CHECK(tls_admit_setup(0, false, 0, 0, 0) == NULL);                  // no file: nothing more
    CHECK(tls_admit_setup(0, true, big, 0, 0) == NULL);                 // plain: no setup
    CHECK(tls_admit_setup(0, false, small, TLS_HEAP_NEEDED, TLS_HEAP_NEEDED) == NULL);
    CHECK(tls_admit_setup(0, false, big, TLS_HEAP_NEEDED, TLS_HEAP_NEEDED) != NULL);
    size_t need = big + TLS_SETUP_BASE + TLS_ROOTS_HELD(big);
    CHECK(tls_admit_setup(0, false, big, need, need) == NULL);
    CHECK(tls_admit_setup(0, false, big, need - 1, need) != NULL);
    CHECK(tls_admit_setup(1, false, big, need, need) != NULL);          // one still opening
    CHECK(tls_admit_setup(1, false, big, need + TLS_HEAP_NEEDED, need) == NULL);
    CHECK(tls_admit_setup(1, false, big, TLS_HEAP_NEEDED / 2, need) != NULL);   // no wrap
    const char *why = tls_admit_setup(0, false, big, PLENTY, big - 1);   // holes: no block for it
    CHECK(why && !strcmp(why, TLS_NO_BLOCK));
    why = tls_admit_setup(0, false, big, need - 1, PLENTY);
    CHECK(why && strstr(why, "not enough free memory for a TLS connection"));
    // The largest file, all RSA-4096: 25.4 KB beside it while its last root loads.
    CHECK(TLS_SETUP_BASE + TLS_ROOTS_HELD(big) > 26 * 1024);
}

// The context is allocated first and may come out of the largest block,
// so the file needs its margin in that block too: a block just the file's size is refused up
// front, not left to fail as "out of memory" after DNS and connect (#916).
TEST(the_roots_file_and_its_margin_share_the_largest_block) {
    size_t big = 60 * 1024, need = big + TLS_SETUP_MARGIN;
    const char *why = tls_admit_setup(0, false, big, PLENTY, big + 1024);   // the issue's case
    CHECK(why && !strcmp(why, TLS_NO_BLOCK));
    why = tls_admit_setup(0, false, big, PLENTY, need - 1);
    CHECK(why && !strcmp(why, TLS_NO_BLOCK));
    CHECK(tls_admit_setup(0, false, big, PLENTY, need) == NULL);
}

// What counts as still opening (#763): a TLS connection before it is ready, up to its deadline.
// Past it (a stopped job doesn't poll its connection, so it isn't failed yet) it no longer holds
// the heap's reserve up; nor does a plain connection, or one that is ready.
TEST(an_opening_connection_past_its_deadline_doesnt_count) {
    CHECK(tls_counts_as_opening(false, true, 1000, 5000));
    CHECK(tls_counts_as_opening(false, true, 5000, 5000));
    CHECK(!tls_counts_as_opening(false, true, 5001, 5000));
    CHECK(!tls_counts_as_opening(true, true, 1000, 5000));
    CHECK(!tls_counts_as_opening(false, false, 1000, 5000));
}

// Every memory refusal says "free memory"; the others don't.
TEST(every_memory_refusal_says_free_memory) {
    CHECK(for_memory(tls_admit(0, 0, 0, 0, TLS_USER, false, 1000, PLENTY, 0)));
    CHECK(for_memory(tls_admit(0, 0, 0, 0, TLS_USER, true, 1000, PLENTY, 0)));
    CHECK(for_memory(tls_admit(0, 0, 0, 0, TLS_USER, false, PLENTY, 1000, 0)));
    CHECK(for_memory(tls_admit(0, 0, 0, 0, TLS_USER, true, PLENTY, 100, 4096)));
    CHECK(for_memory(tls_admit_setup(0, false, 40000, 1000, PLENTY)));
    CHECK(for_memory(tls_admit_setup(0, false, 40000, PLENTY, 1000)));
    CHECK(!for_memory(tls_admit(TLS_MAX_CONNS, 0, 0, 0, TLS_SYSTEM, false, PLENTY, PLENTY, 0)));
    CHECK(!for_memory(tls_admit(TLS_MAX_USER_CONNS, TLS_MAX_USER_CONNS, 0, 0, TLS_USER, false,
                                PLENTY, PLENTY, 0)));
    CHECK(!for_memory(tls_admit_clock(TLS_USER, false, false)));
    CHECK(!for_memory(NULL));
}

TEST_MAIN(
    RUN(root_has_a_place_ordinary_users_leave);
    RUN(the_roots_file_counts_at_setup);
    RUN(the_roots_file_and_its_margin_share_the_largest_block);
    RUN(holes_refuse_what_the_total_admits);
    RUN(a_piece_that_fits_either_block_but_not_both_is_refused);
    RUN(plain_connections_need_their_ring_only);
    RUN(the_total_is_still_checked_first);
    RUN(limits_are_consistent);
    RUN(user_requests_leave_a_slot_for_the_system);
    RUN(relax_dates_system_only);
    RUN(system_connection_doesnt_count_against_users);
    RUN(total_limit);
    RUN(low_heap_is_refused);
    RUN(connections_still_opening_count_against_the_heap);
    RUN(refusal_names_the_limit);
    RUN(plain_connections_share_the_slots);
    RUN(plain_connections_need_less_heap);
    RUN(clock_not_set);
    RUN(ip_literal_hosts);
    RUN(an_opening_connection_past_its_deadline_doesnt_count);
    RUN(every_memory_refusal_says_free_memory);
)
