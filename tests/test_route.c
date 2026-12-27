// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/route.c and prefix.c: every rule of docs/design/routing.md §3 and §4 that is the table's,
// the check on incoming addresses (§7), and routes as text and as saved.

#include "test.h"

#include "net/net_settings.h"
#include "net/prefix.h"
#include "net/route.h"

// The settings store keeps them (net/net_settings.h).
_Static_assert(ROUTE_MAX == NET_ROUTES &&
               ROUTE_LEN == sizeof(((settings_network_t *)0)->route[0]) &&
               (int)FW_WIFI == NET_ROUTE_WIFI && (int)FW_WG == NET_ROUTE_WG &&
               ROUTE_UNREACHABLE == NET_ROUTE_UNREACHABLE, "one form of a saved route");

#define A(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))
#define INTERNET A(1, 1, 1, 1)

// The board at home: 192.168.1.22/24 behind .1, a tunnel with 10.99.0.2/24.
static route_table_t home(void) {
    return (route_table_t){.net = {
        [FW_WIFI] = {true, A(192, 168, 1, 22), A(192, 168, 1, 1), 24},
        [FW_WG] = {true, A(10, 99, 0, 2), 0, 24}}};
}

// And the board's own network, 192.168.4.1/24.
static route_table_t with_own(void) {
    route_table_t t = home();
    t.net[FW_AP] = (route_net_t){true, A(192, 168, 4, 1), 0, 24};
    return t;
}

static void add(route_table_t *t, const char *text) {
    route_t r;
    const char *err = route_parse(&r, text);
    if (err)
        printf("%s: %s\n", text, err);
    CHECK(!err);
    CHECK(route_put(t, &r));
}

#define FINDS(t, to, state_, from_, interface_, gateway_) do {  \
        route_found_t f_ = route_find(t, to);                   \
        CHECK_EQ(f_.state, state_);                             \
        CHECK_EQ(f_.from, from_);                               \
        CHECK_EQ(f_.interface, interface_);                     \
        CHECK_EQ(f_.gateway, gateway_);                         \
    } while (0)

TEST(as_today) {
    route_table_t t = home();
    FINDS(&t, A(192, 168, 1, 9), ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
    FINDS(&t, A(10, 99, 0, 1), ROUTE_OK, ROUTE_CONNECTED, FW_WG, 0);
    FINDS(&t, INTERNET, ROUTE_OK, ROUTE_LEASE, FW_WIFI, A(192, 168, 1, 1));
    route_found_t f = route_find(&t, A(192, 168, 1, 9));
    CHECK(f.index == -1 && f.net == A(192, 168, 1, 0) && f.prefix == 24);
    f = route_find(&t, INTERNET);
    CHECK(f.index == -1 && f.net == 0 && f.prefix == 0);
    t.net[FW_WG].up = false;                // `wg off`: its subnet is nobody's
    FINDS(&t, A(10, 99, 0, 1), ROUTE_OK, ROUTE_LEASE, FW_WIFI, A(192, 168, 1, 1));
    t.net[FW_WIFI].gateway = 0;
    FINDS(&t, INTERNET, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    t.net[FW_WIFI] = (route_net_t){false, A(192, 168, 1, 22), A(192, 168, 1, 1), 24};
    FINDS(&t, INTERNET, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);     // no link: no lease's
    t.net[FW_WIFI] = (route_net_t){.up = true};                 // a link, no address yet
    FINDS(&t, INTERNET, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    t.net[FW_WIFI].gateway = A(192, 168, 1, 1);
    FINDS(&t, INTERNET, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    CHECK_EQ(route_gateway(&t, FW_WIFI, INTERNET), 0);
    add(&t, "9.9.9.0/24 wifi");
    add(&t, "172.16.0.0/12 192.168.1.2");
    FINDS(&t, A(9, 9, 9, 9), ROUTE_DOWN, ROUTE_STATIC, FW_WIFI, 0);
    FINDS(&t, A(172, 16, 1, 1), ROUTE_DOWN, ROUTE_STATIC, FW_WIFI, 0);
    t = (route_table_t){0};
    FINDS(&t, INTERNET, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    FINDS(&t, 0, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
}

TEST(special_addresses) {
    route_table_t t = home();
    FINDS(&t, A(169, 254, 5, 5), ROUTE_OK, ROUTE_LEASE, FW_WIFI, 0);
    t.net[FW_WIFI].gateway = 0;
    FINDS(&t, A(169, 254, 5, 5), ROUTE_OK, ROUTE_LEASE, FW_WIFI, 0);
    FINDS(&t, A(169, 253, 5, 5), ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    t.unread = true;
    FINDS(&t, A(169, 254, 5, 5), ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    t = home();
    FINDS(&t, A(127, 0, 0, 1), ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    FINDS(&t, A(126, 0, 0, 1), ROUTE_OK, ROUTE_LEASE, FW_WIFI, A(192, 168, 1, 1));
    add(&t, "default wg");
    FINDS(&t, A(127, 0, 0, 1), ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    FINDS(&t, A(169, 254, 5, 5), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
}

TEST(the_longest_wins) {
    route_table_t t = home();
    add(&t, "10.0.0.0/8 wg");
    add(&t, "10.1.0.0/16 192.168.1.2");
    add(&t, "10.1.2.0/24 unreachable");
    add(&t, "10.1.2.3 wg");
    FINDS(&t, A(10, 9, 9, 9), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
    FINDS(&t, A(10, 1, 9, 9), ROUTE_OK, ROUTE_STATIC, FW_WIFI, A(192, 168, 1, 2));
    FINDS(&t, A(10, 1, 2, 9), ROUTE_REFUSED, ROUTE_STATIC, FW_INTERFACES, 0);
    FINDS(&t, A(10, 1, 2, 3), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
    CHECK_EQ(route_find(&t, A(10, 1, 2, 9)).index, 2);
    CHECK_EQ(route_find(&t, A(10, 1, 9, 9)).net, A(10, 1, 0, 0));
    CHECK_EQ(route_find(&t, A(10, 1, 9, 9)).prefix, 16);
    // A subnet that is longer than the static one, and one that is the same.
    FINDS(&t, A(10, 99, 0, 1), ROUTE_OK, ROUTE_CONNECTED, FW_WG, 0);
    add(&t, "192.168.1.0/24 wg");
    FINDS(&t, A(192, 168, 1, 9), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
    // One subnet inside the other's.
    t = home();
    t.net[FW_WIFI] = (route_net_t){true, A(10, 99, 3, 22), A(10, 99, 3, 1), 16};
    FINDS(&t, A(10, 99, 0, 1), ROUTE_OK, ROUTE_CONNECTED, FW_WG, 0);
    FINDS(&t, A(10, 99, 1, 1), ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
    // Two interfaces with the same subnet: Wi-Fi's.
    t = home();
    t.net[FW_WG].address = A(192, 168, 1, 23);
    FINDS(&t, A(192, 168, 1, 9), ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
}

// What a static route covers never goes another way.
TEST(lost_not_leaked) {
    route_table_t t = home();
    add(&t, "default wg");
    add(&t, "172.16.0.0/12 192.168.1.2");
    FINDS(&t, INTERNET, ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
    t.net[FW_WG] = (route_net_t){0};
    FINDS(&t, INTERNET, ROUTE_DOWN, ROUTE_STATIC, FW_WG, 0);
    FINDS(&t, A(172, 16, 1, 1), ROUTE_OK, ROUTE_STATIC, FW_WIFI, A(192, 168, 1, 2));
    // Another Wi-Fi network: the gateway isn't there. Nor is the board its own.
    t.net[FW_WIFI] = (route_net_t){true, A(192, 168, 7, 5), A(192, 168, 7, 1), 24};
    FINDS(&t, A(172, 16, 1, 1), ROUTE_NO_GATEWAY, ROUTE_STATIC, FW_WIFI, 0);
    t.net[FW_WIFI] = (route_net_t){true, A(192, 168, 1, 2), A(192, 168, 1, 1), 24};
    FINDS(&t, A(172, 16, 1, 1), ROUTE_NO_GATEWAY, ROUTE_STATIC, FW_WIFI, 0);
    t.net[FW_WIFI].up = false;
    FINDS(&t, A(172, 16, 1, 1), ROUTE_DOWN, ROUTE_STATIC, FW_WIFI, 0);
}

TEST(by_the_interfaces_own_gateway) {
    route_table_t t = home();
    add(&t, "default wg");
    add(&t, "9.9.9.0/24 wifi");
    FINDS(&t, A(9, 9, 9, 9), ROUTE_OK, ROUTE_STATIC, FW_WIFI, A(192, 168, 1, 1));
    t.net[FW_WIFI].gateway = 0;
    FINDS(&t, A(9, 9, 9, 9), ROUTE_NO_GATEWAY, ROUTE_STATIC, FW_WIFI, 0);
    // Inside the subnet lwIP goes to the address itself.
    add(&t, "192.168.1.128/25 192.168.1.2");
    add(&t, "192.168.1.64/26 wifi");
    FINDS(&t, A(192, 168, 1, 200), ROUTE_OK, ROUTE_STATIC, FW_WIFI, 0);
    FINDS(&t, A(192, 168, 1, 70), ROUTE_OK, ROUTE_STATIC, FW_WIFI, 0);
}

// The netmask comes from whoever runs the Wi-Fi network.
TEST(a_subnet_cant_take_the_internet) {
    static const char *const internet[] = {"default wg", "0.0.0.0/1 wg", "128.0.0.0/1 wg",
                                           "default unreachable"};
    for (unsigned i = 0; i < 4; i++) {
        route_table_t t = home();
        t.net[FW_WIFI].prefix = 0;
        FINDS(&t, INTERNET, ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);     // today's
        add(&t, internet[i]);
        if (i == 2) {
            FINDS(&t, INTERNET, ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
            FINDS(&t, A(200, 1, 1, 1), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
        } else {
            CHECK_EQ(route_find(&t, INTERNET).from, ROUTE_STATIC);
        }
        t.net[FW_WIFI] = (route_net_t){true, A(1, 1, 0, 5), A(1, 1, 0, 1), 16};
        if (i != 2)
            CHECK_EQ(route_find(&t, INTERNET).from, ROUTE_STATIC);
        t.net[FW_WIFI] = (route_net_t){true, A(100, 64, 0, 5), A(100, 64, 0, 1), 16};
        FINDS(&t, A(100, 64, 9, 9), ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
    }
    // Nor a part of it, from a route that isn't the default, up or down.
    route_table_t t = home();
    add(&t, "203.0.113.0/24 wg");
    t.net[FW_WIFI] = (route_net_t){true, A(203, 0, 113, 5), A(203, 0, 113, 1), 25};
    FINDS(&t, A(203, 0, 113, 9), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
    t.net[FW_WG].up = false;
    FINDS(&t, A(203, 0, 113, 9), ROUTE_DOWN, ROUTE_STATIC, FW_WG, 0);
    add(&t, "203.0.113.0/28 wifi");         // root says it is there
    FINDS(&t, A(203, 0, 113, 9), ROUTE_OK, ROUTE_STATIC, FW_WIFI, 0);
    add(&t, "203.0.113.0/24 wifi");
    FINDS(&t, A(203, 0, 113, 99), ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
    // A tunnel's subnet is root's own setting: it counts, public or not.
    t = home();
    t.net[FW_WG].address = A(25, 0, 0, 2);
    add(&t, "default wifi");
    FINDS(&t, A(25, 0, 0, 1), ROUTE_OK, ROUTE_CONNECTED, FW_WG, 0);
    add(&t, "default unreachable");
    FINDS(&t, A(25, 0, 0, 1), ROUTE_OK, ROUTE_CONNECTED, FW_WG, 0);
    t.unread = true;
    t.routes = 0;
    FINDS(&t, A(25, 0, 0, 1), ROUTE_OK, ROUTE_CONNECTED, FW_WG, 0);
    CHECK(route_private(A(10, 0, 0, 0), 8) && !route_private(A(10, 0, 0, 0), 7));
    CHECK(route_private(A(172, 31, 0, 0), 16) && !route_private(A(172, 32, 0, 0), 16));
    CHECK(route_private(A(192, 168, 0, 0), 16) && !route_private(A(192, 168, 0, 0), 15));
    CHECK(route_private(A(100, 127, 0, 0), 24) && !route_private(A(100, 128, 0, 0), 24));
    CHECK(route_private(A(169, 254, 0, 0), 16) && !route_private(A(169, 255, 0, 0), 16));
    CHECK(!route_private(0, 0));
}

// Saved routes that can't be read may have had a default through the tunnel.
TEST(unread_has_no_default) {
    route_table_t t = home();
    CHECK(!route_load(&t, (const uint8_t *)"x", 1));
    CHECK(t.unread && !t.routes);
    FINDS(&t, INTERNET, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    FINDS(&t, A(192, 168, 1, 9), ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
    t.net[FW_WIFI].prefix = 0;
    FINDS(&t, INTERNET, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
}

// An answer leaves by the interface it was asked on, whatever the default.
TEST(gateway_of_an_interface) {
    route_table_t t = home();
    add(&t, "default wg");
    CHECK_EQ(route_gateway(&t, FW_WIFI, INTERNET), A(192, 168, 1, 1));
    CHECK_EQ(route_gateway(&t, FW_WG, INTERNET), 0);
    CHECK_EQ(route_gateway(&t, FW_WIFI, A(192, 168, 1, 9)), 0);
    CHECK_EQ(route_gateway(&t, FW_INTERFACES, INTERNET), 0);
    add(&t, "172.16.0.0/12 192.168.1.2");
    add(&t, "172.16.5.0/24 wg");
    CHECK_EQ(route_gateway(&t, FW_WIFI, A(172, 16, 5, 1)), A(192, 168, 1, 2));
    add(&t, "172.16.6.0/24 192.168.9.2");   // of another network
    CHECK_EQ(route_gateway(&t, FW_WIFI, A(172, 16, 6, 1)), A(192, 168, 1, 1));
    t.net[FW_WIFI].up = false;
    CHECK_EQ(route_gateway(&t, FW_WIFI, INTERNET), 0);
}

TEST(where_a_packet_may_come_in) {
    route_table_t t = home();
    CHECK(route_source_ok(&t, FW_WIFI, INTERNET) && route_source_ok(&t, FW_WG, INTERNET));
    CHECK(route_source_ok(&t, FW_WIFI, A(192, 168, 1, 9)) && !route_source_ok(&t, FW_WG, A(192, 168, 1, 9)));
    CHECK(!route_source_ok(&t, FW_WIFI, A(10, 99, 0, 1)) && route_source_ok(&t, FW_WG, A(10, 99, 0, 1)));
    add(&t, "default wg");
    add(&t, "0.0.0.0/1 wg");
    CHECK(route_source_ok(&t, FW_WIFI, INTERNET));      // SSH from behind the LAN's router
    add(&t, "10.0.0.0/8 wg");
    add(&t, "10.5.0.0/16 unreachable");
    CHECK(!route_source_ok(&t, FW_WIFI, A(10, 1, 1, 1)) && route_source_ok(&t, FW_WG, A(10, 1, 1, 1)));
    CHECK(!route_source_ok(&t, FW_WIFI, A(10, 5, 1, 1)) && !route_source_ok(&t, FW_WG, A(10, 5, 1, 1)));
    t.net[FW_WG].up = false;
    CHECK(!route_source_ok(&t, FW_WIFI, A(10, 1, 1, 1)));       // down: still not from there
    // The Wi-Fi network is inside a route to the tunnel: the longer one counts.
    t.net[FW_WIFI] = (route_net_t){true, A(10, 7, 0, 5), A(10, 7, 0, 1), 24};
    CHECK(route_source_ok(&t, FW_WIFI, A(10, 7, 0, 9)) && !route_source_ok(&t, FW_WIFI, A(10, 8, 0, 9)));
    // The same subnet: the static route's. A public one: its hosts reach the board, no others do.
    add(&t, "10.7.0.0/24 wg");
    CHECK(!route_source_ok(&t, FW_WIFI, A(10, 7, 0, 9)) && route_source_ok(&t, FW_WG, A(10, 7, 0, 9)));
    t = home();
    add(&t, "default wg");
    add(&t, "200.0.0.0/8 wg");
    t.net[FW_WIFI] = (route_net_t){true, A(200, 1, 1, 5), A(200, 1, 1, 1), 24};
    CHECK(route_source_ok(&t, FW_WIFI, A(200, 1, 1, 9)) && !route_source_ok(&t, FW_WIFI, A(200, 1, 2, 9)));
    CHECK(route_source_ok(&t, FW_WG, A(200, 1, 1, 9)));     // its way out is the tunnel
    add(&t, "200.1.1.0/24 wg");             // the same as Wi-Fi's: the static route's
    CHECK(!route_source_ok(&t, FW_WIFI, A(200, 1, 1, 99)));
    CHECK(route_take(&t, A(200, 1, 1, 0), 24));
    add(&t, "200.1.1.0/28 unreachable");
    CHECK(!route_source_ok(&t, FW_WIFI, A(200, 1, 1, 9)) && route_source_ok(&t, FW_WIFI, A(200, 1, 1, 99)));
    CHECK(!route_source_ok(&t, FW_INTERFACES, A(200, 1, 1, 9)));
    // Two interfaces with one subnet: its way out is Wi-Fi, so only that one's.
    t = home();
    t.net[FW_WG].address = A(192, 168, 1, 23);
    CHECK(route_source_ok(&t, FW_WIFI, A(192, 168, 1, 9)) && !route_source_ok(&t, FW_WG, A(192, 168, 1, 9)));
    // Nor can a wide public netmask pass for the tunnel's subnet.
    t = home();
    t.net[FW_WG].address = A(25, 0, 0, 2);
    t.net[FW_WIFI] = (route_net_t){true, A(25, 0, 9, 5), 0, 16};
    add(&t, "default wg");
    CHECK(!route_source_ok(&t, FW_WIFI, A(25, 0, 0, 1)) && route_source_ok(&t, FW_WG, A(25, 0, 0, 1)));
    // A netmask that claims everything says nothing about the tunnel's packets.
    t = home();
    t.net[FW_WIFI].prefix = 1;
    CHECK(route_source_ok(&t, FW_WG, A(200, 1, 1, 1)));
    CHECK(route_source_ok(&t, FW_WG, A(193, 1, 1, 1)));
}

TEST(our_addresses) {
    route_table_t t = home();
    CHECK_EQ(route_ours(&t, A(192, 168, 1, 22)), FW_WIFI);
    CHECK_EQ(route_ours(&t, A(10, 99, 0, 2)), FW_WG);
    CHECK_EQ(route_ours(&t, A(10, 99, 0, 1)), FW_INTERFACES);
    t.net[FW_WIFI].address = A(10, 99, 0, 2);       // the network gives it the tunnel's
    CHECK_EQ(route_ours(&t, A(10, 99, 0, 2)), FW_WG);
    FINDS(&t, A(10, 99, 0, 2), ROUTE_OK, ROUTE_CONNECTED, FW_WG, 0);
    add(&t, "10.99.0.0/28 192.168.1.2");
    FINDS(&t, A(10, 99, 0, 2), ROUTE_OK, ROUTE_CONNECTED, FW_WG, 0);
    CHECK_EQ(route_find(&t, A(10, 99, 0, 2)).prefix, 32);
    // The network can't have what goes to the tunnel by giving the board its address.
    static const uint32_t given[] = {A(10, 64, 0, 1), INTERNET};
    for (unsigned i = 0; i < 2; i++) {
        t = home();
        add(&t, "default wg");
        add(&t, "10.64.0.1 wg");
        t.net[FW_WIFI].address = given[i];
        FINDS(&t, given[i], ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
        t.net[FW_WG].up = false;
        FINDS(&t, given[i], ROUTE_DOWN, ROUTE_STATIC, FW_WG, 0);
    }
    // To all: Wi-Fi.
    t = home();
    add(&t, "default wg");
    FINDS(&t, A(192, 168, 1, 22), ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
    t.net[FW_WIFI].gateway = 0;
    static const struct {
        uint32_t to, net;
        uint8_t prefix;
    } all[] = {{UINT32_MAX, UINT32_MAX, 32}, {A(224, 0, 0, 251), A(224, 0, 0, 0), 4},
               {A(239, 255, 255, 250), A(224, 0, 0, 0), 4}};
    for (unsigned i = 0; i < 3; i++) {
        t.net[FW_WIFI].up = true;
        FINDS(&t, all[i].to, ROUTE_OK, ROUTE_CONNECTED, FW_WIFI, 0);
        CHECK_EQ(route_find(&t, all[i].to).net, all[i].net);
        CHECK_EQ(route_find(&t, all[i].to).prefix, all[i].prefix);
        t.net[FW_WIFI].up = false;
        FINDS(&t, all[i].to, ROUTE_DOWN, ROUTE_CONNECTED, FW_WIFI, 0);
    }
    FINDS(&t, A(223, 1, 1, 1), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
    FINDS(&t, A(240, 1, 1, 1), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
    t = home();
    t.net[FW_WG].address = 0;               // up, no address yet
    CHECK_EQ(route_ours(&t, 0), FW_INTERFACES);
    t = home();
    t.net[FW_WG].up = false;
    CHECK_EQ(route_ours(&t, A(10, 99, 0, 2)), FW_INTERFACES);
}

TEST(put_and_take) {
    route_table_t t = home();
    char text[ROUTE_TEXT];
    for (unsigned i = 0; i < ROUTE_MAX; i++) {
        snprintf(text, sizeof(text), "10.%u.0.0/16 wg", i);
        add(&t, text);
    }
    route_t r;
    CHECK(!route_parse(&r, "10.8.0.0/16 wg"));
    CHECK(!route_put(&t, &r));
    CHECK_EQ(t.routes, ROUTE_MAX);
    add(&t, "10.3.0.0/16 unreachable");     // in place of the one there
    CHECK_EQ(t.routes, ROUTE_MAX);
    FINDS(&t, A(10, 3, 0, 1), ROUTE_REFUSED, ROUTE_STATIC, FW_INTERFACES, 0);
    CHECK(!route_take(&t, A(10, 3, 0, 0), 15) && !route_take(&t, A(10, 8, 0, 0), 16));
    CHECK(route_take(&t, A(10, 3, 0, 0), 16));
    CHECK_EQ(t.routes, ROUTE_MAX - 1);
    FINDS(&t, A(10, 3, 0, 1), ROUTE_OK, ROUTE_LEASE, FW_WIFI, A(192, 168, 1, 1));
    FINDS(&t, A(10, 7, 0, 1), ROUTE_OK, ROUTE_STATIC, FW_WG, 0);
    CHECK(route_take(&t, A(10, 7, 0, 0), 16) && route_take(&t, A(10, 0, 0, 0), 16));
    CHECK_EQ(t.routes, ROUTE_MAX - 3);
}

TEST(own_network) {
    route_table_t t = with_own();
    FINDS(&t, A(192, 168, 4, 2), ROUTE_OK, ROUTE_CONNECTED, FW_AP, 0);
    FINDS(&t, INTERNET, ROUTE_OK, ROUTE_LEASE, FW_WIFI, A(192, 168, 1, 1));
    CHECK_EQ(route_ours(&t, A(192, 168, 4, 1)), FW_AP);
    CHECK(route_source_ok(&t, FW_AP, A(192, 168, 4, 2)));
    CHECK(!route_source_ok(&t, FW_AP, INTERNET) && route_source_ok(&t, FW_WIFI, INTERNET));
    CHECK(!route_source_ok(&t, FW_AP, A(192, 168, 1, 9)) && !route_source_ok(&t, FW_AP, A(10, 99, 0, 1)));
    CHECK(!route_source_ok(&t, FW_WIFI, A(192, 168, 4, 2)) && !route_source_ok(&t, FW_WG, A(192, 168, 4, 2)));
    t.net[FW_WIFI].up = false;              // without another network it is no way out
    FINDS(&t, INTERNET, ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    FINDS(&t, A(169, 254, 5, 5), ROUTE_NONE, ROUTE_CONNECTED, FW_INTERFACES, 0);
    CHECK(!route_source_ok(&t, FW_AP, INTERNET));
    t.net[FW_AP].up = false;
    CHECK(!route_source_ok(&t, FW_AP, A(192, 168, 4, 2)));
    route_t r;
    CHECK(route_parse(&r, "10.0.0.0/8 ap") != NULL);
    uint8_t saved[ROUTE_LEN];
    route_save(&(route_t){A(10, 0, 0, 0), 0, 8, FW_AP}, saved);
    CHECK(!route_load(&t, saved, sizeof(saved)) && t.unread);
}

TEST(as_text) {
    static const char *const good[][2] = {
        {"default wg", "default wg"}, {"0.0.0.0/0 wifi", "default wifi"},
        {" 10.1.2.3/8\twg ", "10.0.0.0/8 wg"}, {"10.1.2.3 wg", "10.1.2.3 wg"},
        {"172.16.0.0/12 192.168.1.2", "172.16.0.0/12 192.168.1.2"},
        {"default 192.168.1.2", "default 192.168.1.2"}, {"128.0.0.0/1 wg", "128.0.0.0/1 wg"},
        {"223.255.255.255/32 unreachable", "223.255.255.255 unreachable"}};
    static const char *const bad[] = {
        "", "wg", "10.0.0.0/8", "10.0.0.0/33 wg", "10.0.0/8 wg", "010.0.0.0/8 wg", "10.0.0.0/08 wg",
        "10.0.0.0/ wg", "10.0.0.256 wg", "10.0.0.0.0/8 wg", "10.0.0.0/8 wg0", "10.0.0.0/8 wg wifi",
        "10.0.0.0/8 192.168.1.2/32", "10.0.0.0/8 192.168.1.2 wifi", "10.0.0.0/8 0.0.0.0",
        "10.0.0.0/8 224.0.0.1", "10.0.0.0/8 127.0.0.1", "127.0.0.0/8 wg", "224.0.0.0/4 wg",
        "255.255.255.255 wg", "0.0.0.0/8 wg", "any wg", "Default wg", "10.0.0.0/8 any",
        "10.0.0.0/8 255.255.255.2555555555555555555"};
    for (unsigned i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        route_t r;
        char text[ROUTE_TEXT];
        CHECK(!route_parse(&r, good[i][0]));
        route_text(&r, text);
        CHECK(!strcmp(text, good[i][1]));
    }
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        route_t r;
        if (!route_parse(&r, bad[i]))
            printf("taken: %s\n", bad[i]);
        CHECK(route_parse(&r, bad[i]) != NULL);
    }
    char text[ROUTE_TEXT];
    route_text(&(route_t){A(255, 255, 255, 254), A(255, 255, 255, 255), 31, FW_WIFI}, text);
    CHECK(!strcmp(text, "255.255.255.254/31 255.255.255.255"));
}

TEST(as_saved) {
    route_table_t t = home(), u = home();
    add(&t, "172.16.0.0/12 192.168.1.2");
    add(&t, "default wg");
    add(&t, "10.0.0.0/8 unreachable");
    uint8_t b[(ROUTE_MAX + 1) * ROUTE_LEN];
    for (unsigned i = 0; i < 3; i++)
        route_save(&t.fixed[i], b + i * ROUTE_LEN);
    static const uint8_t want[] = {172, 16, 0, 0, 12, 0, 192, 168, 1, 2, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0,
                                   10,  0,  0, 0, 8, 255, 0, 0, 0, 0};
    CHECK(!memcmp(b, want, sizeof(want)));
    CHECK(route_load(&u, b, sizeof(want)));
    CHECK(u.routes == 3 && !u.unread && !memcmp(u.fixed, t.fixed, 3 * sizeof(route_t)));
    u.unread = true;
    CHECK(route_load(&u, b, 0));
    CHECK(!u.routes && !u.unread);
    static const struct {
        uint8_t at, value;
    } wrong[] = {{4, 33}, {4, 11}, {5, 2}, {5, 1}, {3, 1}, {14, 255}, {19, 1}, {25, 254}, {29, 1}};
    for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        memcpy(b, want, sizeof(want));
        b[wrong[i].at] = wrong[i].value;
        CHECK(!route_load(&u, b, sizeof(want)));
        CHECK(u.unread && !u.routes);
    }
    memcpy(b, want, sizeof(want));
    CHECK(!route_load(&u, b, sizeof(want) - 1));
    memset(b, 0, ROUTE_LEN);                            // no host bits to catch it
    b[4] = 33;
    CHECK(!route_load(&u, b, ROUTE_LEN));
    memcpy(b, want, sizeof(want));
    memcpy(b + 20, want, 10);                           // twice the same prefix
    CHECK(!route_load(&u, b, 30));
    for (unsigned i = 0; i <= ROUTE_MAX; i++) {
        memcpy(b + i * ROUTE_LEN, want, ROUTE_LEN);
        b[i * ROUTE_LEN + 1] = (uint8_t)(16 * i);
    }
    CHECK(route_load(&u, b, ROUTE_MAX * ROUTE_LEN));
    CHECK(!route_load(&u, b, sizeof(b)));
}

// What `route` asks before a change: does somebody who came in by this way still get in, and is the
// answer sent as before?
TEST(keeps_the_way) {
    route_table_t now = {.net = {[FW_WIFI] = {.up = true, .address = 0x0a000001, .prefix = 24,
                                              .gateway = 0x0a0000fe}}}, then = now;
    route_t r;
    CHECK(route_keeps(&now, &then, FW_WIFI, 0x09090909) && route_keeps(&now, &then, FW_WIFI, 0x0a000009));
    CHECK(!route_parse(&r, "9.0.0.0/8 10.0.0.2") && route_put(&then, &r));
    CHECK(!route_keeps(&now, &then, FW_WIFI, 0x09090909) && route_keeps(&now, &then, FW_WIFI, 0x08080808));
    CHECK(!route_keeps(&then, &now, FW_WIFI, 0x09090909));
    then = now;
    CHECK(!route_parse(&r, "10.0.0.9 unreachable") && route_put(&then, &r));
    CHECK(!route_keeps(&now, &then, FW_WIFI, 0x0a000009) && route_keeps(&now, &then, FW_WIFI, 0x0a000008));
}

TEST(state_of_a_static_one) {
    static const struct {
        const char *route;
        route_state_t state, no_gateway;
    } t[] = {{"172.16.0.0/12 10.0.0.2", ROUTE_OK, ROUTE_OK},
             {"172.16.0.0/12 10.0.0.1", ROUTE_NO_GATEWAY, ROUTE_NO_GATEWAY},        // our own address
             {"172.16.0.0/12 192.168.1.2", ROUTE_NO_GATEWAY, ROUTE_NO_GATEWAY},
             {"default wifi", ROUTE_OK, ROUTE_NO_GATEWAY},
             {"10.0.0.0/8 wifi", ROUTE_OK, ROUTE_NO_GATEWAY},
             {"10.0.0.128/25 wifi", ROUTE_OK, ROUTE_OK},
             {"10.0.0.0/8 unreachable", ROUTE_REFUSED, ROUTE_REFUSED},
             {"10.0.0.0/8 wg", ROUTE_DOWN, ROUTE_DOWN}};
    for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        route_table_t x = {.net = {[FW_WIFI] = {.up = true, .address = 0x0a000001, .prefix = 24,
                                                .gateway = 0x0a0000fe}}};
        route_t r;
        CHECK(!route_parse(&r, t[i].route) && route_put(&x, &r));
        CHECK_EQ(route_fixed_state(&x, 0), t[i].state);
        x.net[FW_WIFI].gateway = 0;
        CHECK_EQ(route_fixed_state(&x, 0), t[i].no_gateway);
        x.net[FW_WIFI].up = false;
        CHECK_EQ(route_fixed_state(&x, 0), t[i].state == ROUTE_REFUSED ? ROUTE_REFUSED : ROUTE_DOWN);
    }
}

TEST_MAIN(RUN(keeps_the_way); RUN(state_of_a_static_one); RUN(as_today); RUN(special_addresses); RUN(the_longest_wins); RUN(lost_not_leaked);
          RUN(by_the_interfaces_own_gateway); RUN(a_subnet_cant_take_the_internet);
          RUN(unread_has_no_default); RUN(gateway_of_an_interface); RUN(where_a_packet_may_come_in);
          RUN(our_addresses); RUN(put_and_take); RUN(own_network); RUN(as_text); RUN(as_saved);)
