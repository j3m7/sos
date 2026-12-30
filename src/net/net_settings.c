// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The table of the settings record network (see net_settings.h, and core/settab.h for the rules:
// a tag's number and meaning are for good). A field that restricts anything may not be ignored by
// firmware that doesn't know it: left out, it would be a hole. The board's own network restricts
// nothing, and firmware without it just doesn't start it: those fields are SETREC_TAG_OPTIONAL. They
// are in every build, with SOS_FEATURE_AP or without.

#include "net/net_settings.h"

#include <string.h>

#include "net/prefix.h"
#include "net/wg_conf.h"

_Static_assert(IDENTITY_WG_KEY == WG_CONF_KEY && WG_CONF_HOST_MAX == CONFIG_NTP_SERVER_MAX,
               "the tunnel's sizes");

static uint32_t address(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// An address and a prefix length with nothing past the prefix.
static bool subnet(const uint8_t *at, unsigned prefix) {
    return prefix <= 32 && (prefix == 32 || !(address(at) & (UINT32_MAX >> prefix)));
}

bool net_policy_chosen(const settings_network_t *net, unsigned interface) {
    for (unsigned i = 0; i < net->policies; i++)
        if (net->policy[i][0] == interface)
            return true;
    return false;
}

static bool inside(uint32_t to, unsigned prefix, uint32_t net, unsigned of) {
    return prefix >= of && prefix_has(net, of, to);
}

bool net_inside(uint32_t to, unsigned prefix, const uint8_t addr[4], unsigned of) {
    return of && inside(to, prefix, address(addr), of);
}

bool net_wg_allows(const settings_network_t *net, uint32_t to, unsigned prefix) {
    if (net_inside(to, prefix, net->wg_addr, net->wg_prefix))
        return true;
    for (unsigned i = 0; i < net->wg_allowed_count; i++)
        if (inside(to, prefix, address(net->wg_allowed[i]), net->wg_allowed[i][4]))
            return true;
    return false;
}

// A rule with something in a place that has none today is newer firmware's: its two spare bytes, the
// number of a kind that takes none, the high byte of an ICMP type's or a protocol's.
static settab_result_t rules_ok(const uint8_t *v, size_t len) {
    fw_set_t s = {0};
    for (size_t i = 0; i < len; i += FW_RULE_LEN) {
        const uint8_t *r = v + i;
        bool port = r[1] == FW_TCP_PORT || r[1] == FW_UDP_PORT;
        bool byte = r[1] == FW_ICMP_TYPE || r[1] == FW_PROTOCOL;
        if (r[0] > FW_ALLOW || r[1] >= FW_WHATS || r[10] || r[11] ||
            (!port && (r[3] || (!byte && r[2]))) ||
            (r[9] >= FW_INTERFACES && r[9] != FW_ANY_INTERFACE))
            return SETTAB_NEWER;
    }
    return fw_rules_load(&s, v, len) ? SETTAB_OK : SETTAB_DAMAGED;
}

// As above, for those about what passes through.
static settab_result_t passes_ok(const uint8_t *v, size_t len) {
    fw_set_t s = {0};
    for (size_t i = 0; i < len; i += FW_PASS_LEN) {
        settab_result_t r = rules_ok(v + i, FW_RULE_LEN);
        if (r != SETTAB_OK)
            return r;
    }
    return fw_pass_load(&s, v, len) ? SETTAB_OK : SETTAB_DAMAGED;
}

static settab_result_t policies_ok(const uint8_t *v, size_t len) {
    for (size_t i = 0; i < len; i += 2) {
        if (v[i] >= FW_INTERFACES || v[i + 1] > 1)
            return SETTAB_NEWER;
        for (size_t j = 0; j < i; j += 2)
            if (v[j] == v[i])
                return SETTAB_DAMAGED;
    }
    return SETTAB_OK;
}

static settab_result_t routes_ok(const uint8_t *v, size_t len) {
    for (size_t i = 0; i < len; i += 10) {
        const uint8_t *r = v + i;
        if ((r[5] != NET_ROUTE_WIFI && r[5] != NET_ROUTE_WG && r[5] != NET_ROUTE_UNREACHABLE) ||
            (r[5] != NET_ROUTE_WIFI && address(r + 6)))         // a gateway there: newer
            return SETTAB_NEWER;
        if (!subnet(r, r[4]))
            return SETTAB_DAMAGED;
        for (size_t j = 0; j < i; j += 10)
            if (!memcmp(v + j, r, 5))
                return SETTAB_DAMAGED;
    }
    return SETTAB_OK;
}

static settab_result_t allowed_ok(const uint8_t *v, size_t len) {
    for (size_t i = 0; i < len; i += 5)
        if (!subnet(v + i, v[i + 4]))
            return SETTAB_DAMAGED;
    return SETTAB_OK;
}

static settab_result_t dns_ok(const uint8_t *v, size_t len) {
    for (size_t i = 0; i < len; i += 4)
        if (!address(v + i) || v[i] >= 224)         // multicast and above, broadcast among them
            return SETTAB_DAMAGED;
    return SETTAB_OK;
}

#define NET(field) .offset = offsetof(settings_network_t, field), \
                   .size = sizeof(((settings_network_t *)0)->field)
#define LIST_OF(field, count) .kind = SETTAB_ARRAY, .flags = SETTAB_NO_KEY,             \
                              .offset = offsetof(settings_network_t, field),            \
                              .size = sizeof(((settings_network_t *)0)->field[0]),      \
                              .max = sizeof(((settings_network_t *)0)->field) /         \
                                     sizeof(((settings_network_t *)0)->field[0]),       \
                              .count_at = offsetof(settings_network_t, count)
static const settab_field_t network_fields[] = {
    {.tag = 1, LIST_OF(rule, rules), .bytes = rules_ok},
    {.tag = 2, LIST_OF(policy, policies), .bytes = policies_ok},
    {.tag = 3, LIST_OF(route, routes), .bytes = routes_ok},
    // The tunnel.
    {.tag = 4, .kind = SETTAB_U8, NET(wg_on), .max = 1},
    {.tag = 5, .kind = SETTAB_BYTES, .flags = SETTAB_SECRET | SETTAB_KEY, NET(wg_imported)},
    {.tag = 6, .kind = SETTAB_BYTES, .flags = SETTAB_NO_KEY, NET(wg_peer)},
    {.tag = 7, .kind = SETTAB_BYTES, .flags = SETTAB_SECRET | SETTAB_KEY, NET(wg_psk)},
    {.tag = 8, .kind = SETTAB_TEXT, NET(wg_host)},
    {.tag = 9, .kind = SETTAB_U16, NET(wg_port), .max = UINT16_MAX},
    {.tag = 10, .kind = SETTAB_BYTES, .flags = SETTAB_NO_KEY, NET(wg_addr)},
    {.tag = 11, .kind = SETTAB_U8, NET(wg_prefix), .max = 32},
    {.tag = 12, .kind = SETTAB_U16, NET(wg_keepalive_s), .max = NET_KEEPALIVE_MAX},
    {.tag = 13, LIST_OF(wg_allowed, wg_allowed_count), .bytes = allowed_ok},
    {.tag = 14, LIST_OF(wg_dns, wg_dns_count), .bytes = dns_ok},
    // The board's own Wi-Fi network.
    {.tag = 15 | SETREC_TAG_OPTIONAL, .kind = SETTAB_U8, NET(ap_on), .max = 1},
    {.tag = 16 | SETREC_TAG_OPTIONAL, .kind = SETTAB_TEXT, NET(ap_name)},
    {.tag = 17 | SETREC_TAG_OPTIONAL, .kind = SETTAB_TEXT, .flags = SETTAB_SECRET, NET(ap_password)},
    {.tag = 18 | SETREC_TAG_OPTIONAL, .kind = SETTAB_U8, NET(ap_security), .max = 3},
    {.tag = 19 | SETREC_TAG_OPTIONAL, .kind = SETTAB_U8, NET(ap_channel), .max = 13},
    {.tag = 20 | SETREC_TAG_OPTIONAL, .kind = SETTAB_BYTES, .flags = SETTAB_NO_KEY, NET(ap_addr)},
    {.tag = 21 | SETREC_TAG_OPTIONAL, .kind = SETTAB_U8, NET(ap_prefix), .max = 32},
    {.tag = 22 | SETREC_TAG_OPTIONAL, .kind = SETTAB_U8, NET(ap_join), .max = 1},
    {.tag = 23 | SETREC_TAG_OPTIONAL, .kind = SETTAB_TEXT, NET(ap_domain)},
    {.tag = 24 | SETREC_TAG_OPTIONAL, LIST_OF(pass, passes), .bytes = passes_ok},
    {.tag = 25 | SETREC_TAG_OPTIONAL, .kind = SETTAB_U8, NET(ap_forward), .max = 1},
};

const settab_t settings_network_table = {
    SETREC_NETWORK, "network", network_fields, sizeof(network_fields) / sizeof(network_fields[0]),
    sizeof(settings_network_t), NULL, false,
};
