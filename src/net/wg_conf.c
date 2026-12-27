// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wg_conf.h"

#include <stdio.h>
#include <string.h>

#include "core/keyprov.h"
#include "net/prefix.h"

_Static_assert(IDENTITY_WG_KEY == WG_CONF_KEY, "one kind of key");

static bool get_key(const uint8_t from[WG_CONF_KEY], uint8_t out[WG_CONF_KEY]) {
    uint8_t any = 0;
    for (unsigned i = 0; i < WG_CONF_KEY; i++)
        any |= out[i] = from[i];
    return any != 0;
}

static void put_key(bool have, const uint8_t from[WG_CONF_KEY], uint8_t out[WG_CONF_KEY]) {
    if (have)
        memcpy(out, from, WG_CONF_KEY);
    else
        memset(out, 0, WG_CONF_KEY);
}

static bool address_ok(const uint8_t a[4], unsigned prefix) {
    if (prefix < 8 || prefix == 31 || prefix > 32 || a[0] == 0 || a[0] == 127 || a[0] >= 224)
        return false;
    if (prefix == 32)
        return true;
    uint32_t ip = (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
    uint32_t hosts = 0xffffffffu >> prefix;
    return (ip & hosts) != 0 && (ip & hosts) != hosts;
}

void wg_conf_get(const settings_identity_t *id, const settings_network_t *net, wg_conf_t *c) {
    memset(c, 0, sizeof(*c));
    c->imported = get_key(net->wg_imported, c->priv);
    c->have_priv = c->imported || get_key(id->wg_private, c->priv);
    c->have_peer = get_key(net->wg_peer, c->peer_pub);
    c->have_psk = get_key(net->wg_psk, c->psk);
    if (!config_check_ntp_server(net->wg_host))
        memcpy(c->host, net->wg_host, sizeof(c->host));
    c->port = net->wg_port;
    if (address_ok(net->wg_addr, net->wg_prefix)) {
        memcpy(c->addr, net->wg_addr, 4);
        c->prefix = net->wg_prefix;
    }
    c->keepalive_s = net->wg_keepalive_s;
    c->allowed_count = net->wg_allowed_count;
    memcpy(c->allowed, net->wg_allowed, sizeof(c->allowed));
    c->dns_count = net->wg_dns_count;
    memcpy(c->dns, net->wg_dns, sizeof(c->dns));
    c->on = net->wg_on;
}

void wg_conf_put(const wg_conf_t *c, settings_network_t *net) {
    put_key(c->imported, c->priv, net->wg_imported);
    put_key(c->have_peer, c->peer_pub, net->wg_peer);
    put_key(c->have_psk, c->psk, net->wg_psk);
    memset(net->wg_host, 0, sizeof(net->wg_host));
    memcpy(net->wg_host, c->host, strlen(c->host));
    net->wg_port = c->port;
    memcpy(net->wg_addr, c->addr, 4);
    net->wg_prefix = c->prefix;
    net->wg_keepalive_s = c->keepalive_s;
    net->wg_allowed_count = c->allowed_count;
    memcpy(net->wg_allowed, c->allowed, sizeof(net->wg_allowed));
    net->wg_dns_count = c->dns_count;
    memcpy(net->wg_dns, c->dns, sizeof(net->wg_dns));
    net->wg_on = c->on;
}

bool wg_conf_complete(const wg_conf_t *c) {
    return c->have_priv && c->have_peer && c->host[0] && c->port && c->prefix;
}

const char *wg_conf_parse_key(const char *text, uint8_t out[WG_CONF_KEY]) {
    uint8_t key[WG_CONF_KEY];
    size_t n = strlen(text);
    bool ok = n == WG_CONF_KEY_TEXT - 1 &&
              config_base64_decode(text, n, key, sizeof(key)) == (int)sizeof(key);
    if (ok)
        memcpy(out, key, sizeof(key));
    keyprov_wipe(key, sizeof(key));
    return ok ? NULL : "a key is 44 characters of base64, ending with '='";
}

void wg_conf_key_text(const uint8_t key[WG_CONF_KEY], char out[WG_CONF_KEY_TEXT]) {
    static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (unsigned i = 0; i < 11; i++) {
        uint32_t v = (uint32_t)key[3 * i] << 16 | (uint32_t)key[3 * i + 1] << 8 |
                     (i < 10 ? key[3 * i + 2] : 0u);
        for (unsigned k = 0; k < 4; k++)
            out[4 * i + k] = set[v >> (18 - 6 * k) & 63];
    }
    out[43] = '=';
    out[44] = '\0';
}

// A whole decimal number of at most `max`; -1 if it isn't one.
static long number(const char *s, long max) {
    long v = 0;
    if (!*s)
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
        if (v > max)
            return -1;
    }
    return v;
}

const char *wg_conf_parse_endpoint(const char *text, wg_conf_t *c) {
    char host[WG_CONF_HOST_MAX + 1];
    const char *colon = strchr(text, ':');
    size_t n = colon ? (size_t)(colon - text) : strlen(text);
    if (n > WG_CONF_HOST_MAX)
        return "the peer's name is longer than 63 characters";
    memcpy(host, text, n);
    host[n] = '\0';
    if (config_check_ntp_server(host))
        return "give the peer as a name or an IPv4 address, with :port if it isn't 51820";
    long port = colon ? number(colon + 1, 65535) : (long)WG_CONF_PORT;
    if (port <= 0)
        return "the port must be 1 to 65535";
    memcpy(c->host, host, n + 1);
    c->port = (uint16_t)port;
    return NULL;
}

const char *wg_conf_parse_address(const char *text, wg_conf_t *c) {
    char ip[16];
    uint8_t a[4];
    const char *slash = strchr(text, '/');
    size_t n = slash ? (size_t)(slash - text) : sizeof(ip);
    if (n >= sizeof(ip))
        return "give the address with its prefix length, like 10.99.0.2/24";
    memcpy(ip, text, n);
    ip[n] = '\0';
    long prefix = number(slash + 1, 32);
    if (prefix < 0 || !config_parse_ipv4(ip, a))
        return "give the address with its prefix length, like 10.99.0.2/24";
    if (prefix < 8 || prefix == 31)
        return "the prefix length must be 8 to 30, or 32 for the address alone";
    if (!address_ok(a, (unsigned)prefix))
        return "that isn't an address a host can have in that network";
    memcpy(c->addr, a, 4);
    c->prefix = (uint8_t)prefix;
    return NULL;
}

const char *wg_conf_parse_keepalive(const char *text, wg_conf_t *c) {
    long s = number(text, 3600);
    if (s < 0)
        return "the keepalive is 0 to 3600 seconds";
    c->keepalive_s = (uint16_t)s;
    return NULL;
}

// The next word of a list into w. False: there is none. One too long for w comes out cut, and no
// address is that long.
static bool word(const char **at, char w[PREFIX_WORD]) {
    size_t n = 0;
    while (**at == ' ' || **at == ',' || **at == '\t')
        ++*at;
    for (; **at && **at != ' ' && **at != ',' && **at != '\t'; ++*at)
        if (n < PREFIX_WORD - 1)
            w[n++] = **at;
    w[n] = '\0';
    return n != 0;
}

static void put_address(uint8_t out[4], uint32_t a) {
    for (unsigned i = 0; i < 4; i++)
        out[i] = (uint8_t)(a >> (24 - 8 * i));
}

static uint32_t get_address(const uint8_t a[4]) {
    return (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
}

// Two halves are the whole, as the default route is only one.
static void join_halves(uint8_t list[][5], unsigned *n) {
    int low = -1, high = -1;
    for (unsigned i = 0; i < *n; i++) {
        if (list[i][4] == 1 && list[i][0] == 0)
            low = (int)i;
        if (list[i][4] == 1 && list[i][0] == 128)
            high = (int)i;
    }
    if (low < 0 || high < 0)
        return;
    list[low][4] = 0;
    memmove(list[high], list[high + 1], (*n - (unsigned)high - 1) * 5);
    --*n;
}

const char *wg_conf_parse_networks(const char *text, wg_conf_t *c) {
    uint8_t list[NET_ALLOWED + 1][5] = {{0}};       // one more, for the two halves
    unsigned n = 0;
    char w[PREFIX_WORD];
    while (strcmp(text, "-") && word(&text, w)) {
        uint32_t to;
        uint8_t prefix;
        if (!prefix_parse(w, &to, &prefix))
            return "a network is given like 10.0.0.0/8; 0.0.0.0/0 is everything";
        if (n == NET_ALLOWED + 1)
            return "4 networks at most";
        put_address(list[n], to);
        list[n++][4] = prefix;
        join_halves(list, &n);
    }
    if (n > NET_ALLOWED)
        return "4 networks at most";
    memset(c->allowed, 0, sizeof(c->allowed));
    memcpy(c->allowed, list, n * sizeof(list[0]));
    c->allowed_count = (uint8_t)n;
    return NULL;
}

const char *wg_conf_parse_dns(const char *text, wg_conf_t *c) {
    uint8_t list[NET_DNS][4] = {{0}};
    unsigned n = 0;
    char w[PREFIX_WORD];
    while (strcmp(text, "-") && word(&text, w)) {
        uint8_t a[4];
        if (!config_parse_ipv4(w, a) || !a[0] || a[0] == 127 || a[0] >= 224)
            return "a DNS server is given by its address, like 10.99.0.1";
        if (n == NET_DNS)
            return "2 DNS servers at most";
        memcpy(list[n++], a, 4);
    }
    memcpy(c->dns, list, sizeof(c->dns));
    c->dns_count = (uint8_t)n;
    return NULL;
}

const char *wg_conf_networks_text(const wg_conf_t *c, char out[WG_CONF_LIST]) {
    size_t at = 0;
    out[0] = '\0';
    for (unsigned i = 0; i < c->allowed_count; i++) {
        char one[PREFIX_TEXT];
        prefix_text(get_address(c->allowed[i]), c->allowed[i][4], one);
        at += (size_t)snprintf(out + at, WG_CONF_LIST - at, "%s%s", i ? ", " : "", one);
    }
    return out;
}

const char *wg_conf_dns_text(const wg_conf_t *c, char out[WG_CONF_LIST]) {
    size_t at = 0;
    out[0] = '\0';
    for (unsigned i = 0; i < c->dns_count; i++)
        at += (size_t)snprintf(out + at, WG_CONF_LIST - at, "%s%u.%u.%u.%u", i ? ", " : "",
                               c->dns[i][0], c->dns[i][1], c->dns[i][2], c->dns[i][3]);
    return out;
}
