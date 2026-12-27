// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/resolve.c (#616): lookups pass through to lwIP's resolver and are
// counted, a full resolver table is refused with a message saying so, and the caller's callback
// gets each answer. The board can't fill lwIP's table (one Lua request at a time, four shells),
// so the refusal is checked here against a fake resolver that refuses as lwIP's does.

#include <arpa/inet.h>
#include <stdarg.h>
#include <string.h>

#include "core/log.h"
#include "lwip/ip4_addr.h"
#include "net/dns_stats.h"
#include "net/dns_wifi.h"
#include "net/resolve.h"
#include "pico/time.h"
#include "test.h"

// --- fakes -----------------------------------------------------------------------------------

uint64_t time_us_64(void) {
    return 1000000;
}

void log_msg(int priority, const char *fmt, ...) {
    (void)priority;
    (void)fmt;
}

int ip4addr_aton(const char *cp, ip4_addr_t *addr) {
    struct in_addr a;
    if (inet_pton(AF_INET, cp, &a) != 1)
        return 0;
    addr->addr = a.s_addr;
    return 1;
}

// A resolver like lwIP's: names in `cached` answer at once; others wait in a table of `cap`
// entries, and a lookup with every entry waiting is refused with ERR_MEM. `fail` forces an error.
#define FAKE_MAX 16
static unsigned cap = 4;
static err_t fail = ERR_OK;
static const char *cached = "";
static struct {
    char name[64];
    dns_found_callback found;
    void *arg;
} asking[FAKE_MAX];
static unsigned n_asking;

err_t dns_gethostbyname(const char *hostname, ip_addr_t *addr, dns_found_callback found,
                        void *callback_arg) {
    if (fail != ERR_OK)
        return fail;
    if (!strcmp(hostname, cached)) {
        addr->addr = 0x0a000001;
        return ERR_OK;
    }
    if (n_asking == cap)
        return ERR_MEM;
    snprintf(asking[n_asking].name, sizeof(asking[n_asking].name), "%s", hostname);
    asking[n_asking].found = found;
    asking[n_asking].arg = callback_arg;
    n_asking++;
    return ERR_INPROGRESS;
}

// Answer the oldest waiting lookup (addr NULL: not found).
static void answer_oldest(const ip_addr_t *addr) {
    char name[64];
    dns_found_callback found = asking[0].found;
    void *arg = asking[0].arg;
    memcpy(name, asking[0].name, sizeof(name));
    memmove(&asking[0], &asking[1], (n_asking - 1) * sizeof(asking[0]));
    n_asking--;
    found(name, addr, arg);
}

static err_t wifi_says;
err_t dns_wifi_ask(const char *name, dns_found_callback found, void *arg) {
    (void)name;
    (void)found;
    (void)arg;
    return wifi_says;
}

static unsigned got_calls;
static int got_arg;
static bool got_addr;
static void caller_found(const char *name, const ip_addr_t *addr, void *arg) {
    (void)name;
    got_calls++;
    got_arg = (int)(intptr_t)arg;
    got_addr = addr != NULL;
}

static void reset(void) {
    dns_stats_reset();
    cap = 4;
    fail = ERR_OK;
    cached = "";
    n_asking = 0;
    got_calls = 0;
    got_arg = 0;
    got_addr = false;
}

static void answer_all(void) {
    ip_addr_t a = {0x0a000002};
    while (n_asking)
        answer_oldest(&a);
}

static dns_counts_t counts(void) {
    dns_counts_t c;
    dns_stats_counts(&c);
    return c;
}

// --- tests -----------------------------------------------------------------------------------

TEST(a_full_table_is_refused_with_why) {
    reset();
    ip_addr_t addr;
    char name[32];
    for (int i = 0; i < 4; i++) {
        snprintf(name, sizeof(name), "n%d.example", i);
        CHECK_EQ(net_resolve(name, &addr, caller_found, NULL), ERR_INPROGRESS);
    }
    CHECK_EQ(net_resolve("n4.example", &addr, caller_found, NULL), ERR_MEM);
    CHECK(!strcmp(net_resolve_refused(),
                  "DNS lookup refused: the resolver's table is full (4 lookups in flight)"));
    dns_counts_t c = counts();
    CHECK_EQ(c.misses, 4);
    CHECK_EQ(c.refused, 1);
    answer_all();
    CHECK_EQ(got_calls, 4);
}

TEST(over_wifi) {
    static const struct { err_t err; const char *why; } refusals[] = {
        {ERR_RTE, "DNS lookup refused: Wi-Fi is down, or has no DNS servers"},
        {ERR_MEM, "DNS lookup refused: too many are waiting"},
        {ERR_ARG, "DNS lookup refused: not a name"}};
    reset();
    ip_addr_t addr = {0};
    CHECK_EQ(net_resolve_wifi("10.0.0.1", &addr, caller_found, NULL), ERR_OK);
    CHECK_EQ(addr.addr, inet_addr("10.0.0.1"));
    wifi_says = ERR_INPROGRESS;
    CHECK_EQ(net_resolve_wifi("n.example", &addr, caller_found, NULL), ERR_INPROGRESS);
    CHECK_EQ(counts().misses, 1);
    for (unsigned i = 0; i < 3; i++) {
        wifi_says = refusals[i].err;
        CHECK_EQ(net_resolve_wifi("n.example", &addr, caller_found, NULL), wifi_says);
        CHECK(!strcmp(net_resolve_refused(), refusals[i].why));
    }
    CHECK_EQ(counts().refused, 3);
    CHECK_EQ(n_asking, 0);                      // lwIP's resolver wasn't asked
}

TEST(another_error_is_named) {
    reset();
    ip_addr_t addr;
    fail = ERR_VAL;
    CHECK_EQ(net_resolve("bad.example", &addr, caller_found, NULL), ERR_VAL);
    CHECK(!strcmp(net_resolve_refused(), "DNS lookup refused: there are no DNS servers ('net')"));
    fail = ERR_ARG;
    CHECK_EQ(net_resolve("bad.example", &addr, caller_found, NULL), ERR_ARG);
    CHECK(!strcmp(net_resolve_refused(), "DNS lookup refused (lwIP error -16)"));
    CHECK_EQ(counts().refused, 2);
}

TEST(the_caller_gets_its_answer_and_an_answer_is_noted) {
    reset();
    ip_addr_t addr;
    CHECK_EQ(net_resolve("a.example", &addr, caller_found, (void *)(intptr_t)7), ERR_INPROGRESS);
    ip_addr_t a = {0x0a000003};
    answer_oldest(&a);
    CHECK_EQ(got_calls, 1);
    CHECK_EQ(got_arg, 7);
    CHECK(got_addr);
    // Not found: the caller hears it, with its own argument.
    CHECK_EQ(net_resolve("b.example", &addr, caller_found, (void *)(intptr_t)8), ERR_INPROGRESS);
    answer_oldest(NULL);
    CHECK_EQ(got_calls, 2);
    CHECK_EQ(got_arg, 8);
    CHECK(!got_addr);
    // Answered at once from lwIP's cache: a hit, and no callback.
    cached = "a.example";
    CHECK_EQ(net_resolve("a.example", &addr, caller_found, NULL), ERR_OK);
    CHECK_EQ(addr.addr, 0x0a000001);
    CHECK_EQ(got_calls, 2);
    dns_counts_t c = counts();
    CHECK_EQ(c.hits, 1);
    CHECK_EQ(c.misses, 2);
}

TEST(more_than_eight_in_flight_still_resolve) {
    // A resolver with room for more than resolve.c's 8 slots: the 9th and 10th lookups go
    // straight to the caller's callback, and every slot frees again as answers come.
    reset();
    cap = 10;
    ip_addr_t addr;
    char name[32];
    for (int i = 0; i < 10; i++) {
        snprintf(name, sizeof(name), "m%d.example", i);
        void *arg = (void *)(intptr_t)(100 + i);
        CHECK_EQ(net_resolve(name, &addr, caller_found, arg), ERR_INPROGRESS);
    }
    CHECK(asking[8].found == caller_found);
    CHECK(asking[9].found == caller_found);
    CHECK(asking[0].found != caller_found);
    answer_all();
    CHECK_EQ(got_calls, 10);
    CHECK_EQ(got_arg, 109);
    // All 8 slots are free: 8 more go through resolve.c's own callback.
    for (int i = 0; i < 8; i++) {
        snprintf(name, sizeof(name), "k%d.example", i);
        CHECK_EQ(net_resolve(name, &addr, caller_found, NULL), ERR_INPROGRESS);
        CHECK(asking[i].found != caller_found);
    }
    answer_all();
}

TEST(a_literal_takes_no_slot) {
    reset();
    cap = 10;
    ip_addr_t addr;
    cached = "192.0.2.1";
    CHECK_EQ(net_resolve("192.0.2.1", &addr, caller_found, NULL), ERR_OK);
    dns_counts_t c = counts();
    CHECK_EQ(c.hits + c.misses + c.refused, 0);
}

TEST_MAIN(
    RUN(a_full_table_is_refused_with_why);
    RUN(over_wifi); RUN(another_error_is_named);
    RUN(the_caller_gets_its_answer_and_an_answer_is_noted);
    RUN(more_than_eight_in_flight_still_resolve);
    RUN(a_literal_takes_no_slot);
)
