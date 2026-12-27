// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/dns_msg.c: a DNS query, and what counts as its answer.

#include <stdint.h>
#include <string.h>

#include "net/dns_msg.h"
#include "test.h"

#define ID 0x1234
static uint8_t m[600];
static size_t len;

static void put16(unsigned v) {
    m[len++] = (uint8_t)(v >> 8);
    m[len++] = (uint8_t)v;
}

static void name(const char *s) {
    while (*s) {
        const char *dot = strchr(s, '.');
        size_t n = dot ? (size_t)(dot - s) : strlen(s);
        m[len++] = (uint8_t)n;
        memcpy(m + len, s, n);
        len += n;
        s += n + !!dot;
    }
    m[len++] = 0;
}

// The start of an answer to "a.example".
static void answer(unsigned flags, unsigned records) {
    len = dns_msg_query(m, ID, "a.example");
    m[2] = (uint8_t)(flags >> 8);
    m[3] = (uint8_t)flags;
    m[7] = (uint8_t)records;
}

static void record(const char *owner, unsigned type, unsigned size) {
    if (owner)
        name(owner);
    else
        put16(0xc00c);                      // the question's
    put16(type);
    put16(1);
    put16(0);
    put16(60);
    put16(size);
}

static void a_record(const char *owner, uint32_t a) {
    record(owner, 1, 4);
    put16(a >> 16);
    put16(a & 0xffff);
}

static void cname(const char *owner, const char *to) {
    record(owner, 5, (unsigned)strlen(to) + 2);
    name(to);
}

static uint32_t got;
static dns_msg_t read_it(void) {
    got = 0;
    return dns_msg_answer(m, len, ID, "a.example", &got);
}

TEST(query) {
    static const uint8_t want[] = {0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 'a', 7,
                                   'e', 'x', 'a', 'm', 'p', 'l', 'e', 0, 0, 1, 0, 1};
    uint8_t q[DNS_MSG_QUERY_MAX];
    CHECK_EQ(dns_msg_query(q, ID, "a.example"), sizeof(want));
    CHECK(!memcmp(q, want, sizeof(want)));
    CHECK_EQ(dns_msg_query(q, ID, "a.example."), sizeof(want));
    char longest[DNS_MSG_NAME_MAX + 2];
    memset(longest, 'x', sizeof(longest));
    longest[63] = longest[127] = longest[191] = '.';
    longest[DNS_MSG_NAME_MAX] = 0;          // three of 63 and one of 61
    CHECK_EQ(dns_msg_query(q, ID, longest), DNS_MSG_QUERY_MAX);
    longest[DNS_MSG_NAME_MAX] = 'x';
    longest[DNS_MSG_NAME_MAX + 1] = 0;
    CHECK_EQ(dns_msg_query(q, ID, longest), 0);
    longest[63] = 'x';
    longest[100] = 0;
    CHECK_EQ(dns_msg_query(q, ID, longest), 0);         // a label of 100
    CHECK_EQ(dns_msg_query(q, ID, ""), 0);
    CHECK_EQ(dns_msg_query(q, ID, "."), 0);
    CHECK_EQ(dns_msg_query(q, ID, "a..b"), 0);
    CHECK_EQ(dns_msg_query(q, ID, ".a"), 0);
}

TEST(found) {
    answer(0x8180, 1);
    a_record(NULL, 0xcb007107);
    CHECK_EQ(read_it(), DNS_MSG_FOUND);
    CHECK_EQ(got, 0xcb007107);
    m[13] = 'A';                            // the case of a letter doesn't count
    CHECK_EQ(read_it(), DNS_MSG_FOUND);
    answer(0x8180, 3);                      // through CNAMEs, whatever is between
    cname(NULL, "b.example");
    a_record("other.example", 0x08080808);
    a_record("B.example", 0xcb007107);
    CHECK_EQ(read_it(), DNS_MSG_FOUND);
    CHECK_EQ(got, 0xcb007107);
    answer(0x8180, 3);                      // in no order
    a_record("c.example", 0xcb007107);
    cname("b.example", "c.example");
    cname(NULL, "b.example");
    CHECK_EQ(read_it(), DNS_MSG_FOUND);
    CHECK_EQ(got, 0xcb007107);
}

TEST(none) {
    answer(0x8183, 0);
    CHECK_EQ(read_it(), DNS_MSG_NONE);
    answer(0x8180, 0);
    CHECK_EQ(read_it(), DNS_MSG_NONE);
    answer(0x8180, 1);
    a_record("other.example", 0x08080808);  // somebody else's address
    CHECK_EQ(read_it(), DNS_MSG_NONE);
    static const uint32_t bad[] = {0, 0x7f000001, 0xe0000001, 0xffffffff};
    for (unsigned i = 0; i < 4; i++) {
        answer(0x8180, 1);
        a_record(NULL, bad[i]);
        CHECK_EQ(read_it(), DNS_MSG_NONE);
    }
    answer(0x8180, 2);                      // a loop of names ends
    cname(NULL, "b.example");
    cname("b.example", "a.example");
    CHECK_EQ(read_it(), DNS_MSG_NONE);
}

TEST(failed) {
    static const unsigned codes[] = {1, 2, 4, 5};
    for (unsigned i = 0; i < 4; i++) {
        answer(0x8180 | codes[i], 0);
        CHECK_EQ(read_it(), DNS_MSG_FAILED);
    }
    answer(0x8380, 0);                      // truncated, and nothing of use in it
    CHECK_EQ(read_it(), DNS_MSG_FAILED);
    answer(0x8180, 1);
    a_record(NULL, 0xcb007107);
    size_t whole = len, question = dns_msg_query((uint8_t[DNS_MSG_QUERY_MAX]){0}, ID, "a.example");
    for (len = question; len < whole; len++)
        CHECK_EQ(read_it(), DNS_MSG_FAILED);
    answer(0x8180, 1);                      // a pointer to itself
    m[len] = 0xc0;
    m[len + 1] = (uint8_t)len;
    len += 2;
    put16(1);
    put16(1);
    put16(0);
    put16(60);
    put16(4);
    put16(1);
    put16(1);
    CHECK_EQ(read_it(), DNS_MSG_NONE);
}

TEST(not_ours) {
    answer(0x8180, 1);
    a_record(NULL, 0xcb007107);
    for (len = 0; len < 27; len++)
        CHECK_EQ(read_it(), DNS_MSG_OTHER);
    len = 43;
    CHECK_EQ(read_it(), DNS_MSG_FOUND);
    static const uint8_t at[] = {0, 1, 2, 5, 14, 22, 24, 26};       // id, a query, count, name, type, class
    for (unsigned i = 0; i < sizeof(at); i++) {
        uint8_t was = m[at[i]];
        m[at[i]] = at[i] == 2 ? 1 : (uint8_t)(was + 1);
        CHECK_EQ(read_it(), DNS_MSG_OTHER);
        m[at[i]] = was;
    }
}

TEST_MAIN(RUN(query); RUN(found); RUN(none); RUN(failed); RUN(not_ours);)
