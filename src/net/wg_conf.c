// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wg_conf.h"

#include <string.h>

#include "core/featrec.h"
#include "core/keyprov.h"

// The format (core/featrec.h): never reuse or renumber one.
enum {
    TAG_WG_PRIVATE = 1,
    TAG_WG_PEER = 2,
    TAG_WG_PSK = 3,
    TAG_WG_HOST = 4,
    TAG_WG_PORT = 5,
    TAG_WG_ADDRESS = 6,                     // 4 bytes
    TAG_WG_PREFIX = 7,
    TAG_WG_KEEPALIVE = 8,
    TAG_WG_FLAGS = 9,                       // bit 0: on
};

static bool get_key(const uint8_t *list, size_t len, uint16_t tag, uint8_t out[WG_CONF_KEY]) {
    size_t n;
    const uint8_t *v = featrec_get(list, len, tag, &n);
    if (!v || n != WG_CONF_KEY)
        return false;
    memcpy(out, v, WG_CONF_KEY);
    return true;
}

static unsigned get_number(const uint8_t *list, size_t len, uint16_t tag, size_t size) {
    size_t n;
    const uint8_t *v = featrec_get(list, len, tag, &n);
    if (!v || n != size)
        return 0;
    return size == 1 ? v[0] : v[0] | (unsigned)v[1] << 8;
}

static bool address_ok(const uint8_t a[4], unsigned prefix) {
    if (prefix < 8 || prefix > 30 || a[0] == 0 || a[0] == 127 || a[0] >= 224)
        return false;
    uint32_t ip = (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
    uint32_t hosts = 0xffffffffu >> prefix;
    return (ip & hosts) != 0 && (ip & hosts) != hosts;
}

void wg_conf_get(const uint8_t *list, size_t len, wg_conf_t *c) {
    size_t n;
    memset(c, 0, sizeof(*c));
    c->have_priv = get_key(list, len, TAG_WG_PRIVATE, c->priv);
    c->have_peer = get_key(list, len, TAG_WG_PEER, c->peer_pub);
    c->have_psk = get_key(list, len, TAG_WG_PSK, c->psk);
    const uint8_t *v = featrec_get(list, len, TAG_WG_HOST, &n);
    if (v && n <= WG_CONF_HOST_MAX) {
        memcpy(c->host, v, n);
        if (config_check_ntp_server(c->host))
            c->host[0] = '\0';
    }
    c->port = (uint16_t)get_number(list, len, TAG_WG_PORT, 2);
    v = featrec_get(list, len, TAG_WG_ADDRESS, &n);
    unsigned prefix = get_number(list, len, TAG_WG_PREFIX, 1);
    if (v && n == 4 && address_ok(v, prefix)) {
        memcpy(c->addr, v, 4);
        c->prefix = (uint8_t)prefix;
    }
    c->keepalive_s = (uint16_t)get_number(list, len, TAG_WG_KEEPALIVE, 2);
    c->on = get_number(list, len, TAG_WG_FLAGS, 1) & 1;
}

bool wg_conf_put(uint8_t *list, size_t *len, size_t cap, const wg_conf_t *c) {
    const uint8_t port[2] = {(uint8_t)c->port, (uint8_t)(c->port >> 8)};
    const uint8_t keepalive[2] = {(uint8_t)c->keepalive_s, (uint8_t)(c->keepalive_s >> 8)};
    const uint8_t flags = c->on;
    return featrec_put(list, len, cap, TAG_WG_PRIVATE, c->priv, c->have_priv ? WG_CONF_KEY : 0) &&
           featrec_put(list, len, cap, TAG_WG_PEER, c->peer_pub, c->have_peer ? WG_CONF_KEY : 0) &&
           featrec_put(list, len, cap, TAG_WG_PSK, c->psk, c->have_psk ? WG_CONF_KEY : 0) &&
           featrec_put(list, len, cap, TAG_WG_HOST, c->host, strlen(c->host)) &&
           featrec_put(list, len, cap, TAG_WG_PORT, port, sizeof(port)) &&
           featrec_put(list, len, cap, TAG_WG_ADDRESS, c->addr, c->prefix ? 4 : 0) &&
           featrec_put(list, len, cap, TAG_WG_PREFIX, &c->prefix, c->prefix ? 1 : 0) &&
           featrec_put(list, len, cap, TAG_WG_KEEPALIVE, keepalive, sizeof(keepalive)) &&
           featrec_put(list, len, cap, TAG_WG_FLAGS, &flags, 1);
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
