// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wg_conf.h"

#include <string.h>

#include "core/keyprov.h"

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
    if (prefix < 8 || prefix > 30 || a[0] == 0 || a[0] == 127 || a[0] >= 224)
        return false;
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
    if (prefix < 8 || prefix > 30)
        return "the prefix length must be 8 to 30";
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
