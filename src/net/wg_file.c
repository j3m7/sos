// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/wg_file.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "core/keyprov.h"

#define LIST_MAX    128u                    // room for 5 networks, the two halves of all among them

typedef struct {
    wg_conf_t c;
    char networks[LIST_MAX];                // every AllowedIPs, IPv4
    bool any_networks, address, keepalive;
    unsigned left;
} parse_t;

static bool blank(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r';
}

static char *trim(char *s) {
    while (blank(*s))
        s++;
    size_t n = strlen(s);
    while (n && blank(s[n - 1]))
        s[--n] = '\0';
    return s;
}

// The next of a value's comma-separated parts, or NULL.
static char *part(char **at) {
    while (*at) {
        char *s = *at, *comma = strchr(s, ',');
        if (comma)
            *comma = '\0';
        *at = comma ? comma + 1 : NULL;
        s = trim(s);
        if (*s)
            return s;
    }
    return NULL;
}

static const char *address(parse_t *p, char *v) {
    for (char *one; (one = part(&v));) {
        char full[24];
        if (strchr(one, ':')) {
            p->left |= WG_FILE_IPV6;
            continue;
        }
        if (p->address)
            return "more than one IPv4 address: the board takes one";
        if ((size_t)snprintf(full, sizeof(full), "%s%s", one, strchr(one, '/') ? "" : "/32") >= sizeof(full))
            return "that isn't an address";
        const char *err = wg_conf_parse_address(full, &p->c);
        if (err)
            return err;
        p->address = true;
    }
    return NULL;
}

static const char *dns(parse_t *p, char *v) {
    for (char *one; (one = part(&v));) {
        wg_conf_t a;
        if (strchr(one, ':')) {
            p->left |= WG_FILE_IPV6;
        } else if (strspn(one, "0123456789.") != strlen(one) || p->c.dns_count == NET_DNS) {
            p->left |= WG_FILE_DNS_LEFT;    // a search domain, or one too many
        } else {
            const char *err = wg_conf_parse_dns(one, &a);
            if (err)
                return err;
            memcpy(p->c.dns[p->c.dns_count++], a.dns[0], 4);
        }
    }
    return NULL;
}

static const char *networks(parse_t *p, char *v) {
    for (char *one; (one = part(&v));) {
        if (strchr(one, ':')) {
            p->left |= WG_FILE_IPV6;
            continue;
        }
        wg_conf_t o;
        const char *err = strpbrk(one, " \t") ? "AllowedIPs has commas between its networks"
                                              : wg_conf_parse_networks(one, &o);
        if (err)
            return err;
        // The tunnel's own network isn't one behind the peer.
        settings_network_t own = {.wg_prefix = p->c.prefix};
        memcpy(own.wg_addr, p->c.addr, sizeof(own.wg_addr));
        if (!o.allowed_count)               // "-", which is nothing here
            return "a network is given like 10.0.0.0/8";
        const uint8_t *a = o.allowed[0];
        if (net_wg_allows(&own, (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3], a[4]))
            continue;
        size_t n = strlen(p->networks), k = strlen(one);
        if (n + k + 2 > sizeof(p->networks))
            return "more than 4 networks in AllowedIPs: 0.0.0.0/0 is everything";
        p->networks[n] = ' ';
        memcpy(p->networks + n + 1, one, k + 1);
        p->any_networks = true;
    }
    return NULL;
}

static bool is(const char *a, const char *b) {
    return !strcasecmp(a, b);
}

static const char *key(const char *text, bool *have, uint8_t out[WG_CONF_KEY]) {
    if (*have)
        return "that key is there twice";
    const char *err = wg_conf_parse_key(text, out);
    *have = !err;
    return err;
}

static const char *in_interface(parse_t *p, const char *name, char *v) {
    static const char *const other[] = {"MTU", "ListenPort", "Table", "FwMark", "SaveConfig"};
    static const char *const commands[] = {"PreUp", "PostUp", "PreDown", "PostDown"};
    if (is(name, "PrivateKey"))
        return key(v, &p->c.have_priv, p->c.priv);
    if (is(name, "Address"))
        return address(p, v);
    if (is(name, "DNS"))
        return dns(p, v);
    for (unsigned i = 0; i < sizeof(other) / sizeof(other[0]); i++)
        if (is(name, other[i])) {
            p->left |= WG_FILE_OTHER;
            return NULL;
        }
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++)
        if (is(name, commands[i])) {
            p->left |= WG_FILE_COMMANDS;
            return NULL;
        }
    return "WireGuard has no such setting in [Interface]";
}

static const char *in_peer(parse_t *p, const char *name, char *v) {
    if (is(name, "PublicKey"))
        return key(v, &p->c.have_peer, p->c.peer_pub);
    if (is(name, "PresharedKey"))
        return key(v, &p->c.have_psk, p->c.psk);
    if (is(name, "Endpoint"))
        return wg_conf_parse_endpoint(v, &p->c);
    if (is(name, "AllowedIPs"))
        return networks(p, v);
    if (is(name, "PersistentKeepalive")) {
        p->keepalive = true;
        return wg_conf_parse_keepalive(is(v, "off") ? "0" : v, &p->c);
    }
    return "WireGuard has no such setting in [Peer]";
}

static const char *whole(parse_t *p) {
    if (!p->c.have_priv)
        return "it has no PrivateKey: is it a WireGuard file?";
    if (!p->address)
        return "it has no IPv4 Address";
    if (!p->c.have_peer)
        return "it has no PublicKey of the peer";
    if (!p->c.host[0])
        return "it has no Endpoint";
    if (!p->keepalive)
        p->c.keepalive_s = WG_CONF_KEEPALIVE;
    return p->any_networks ? wg_conf_parse_networks(p->networks, &p->c) : NULL;
}

static const char *line_of(parse_t *p, char *line, int *section) {
    line[strcspn(line, "#")] = '\0';
    char *s = trim(line);
    if (!*s)
        return NULL;
    if (*s == '[') {
        if (is(s, "[Interface]") && !*section) {
            *section = 1;
            return NULL;
        }
        if (is(s, "[Peer]"))
            return *section == 1 ? (*section = 2, NULL)
                   : *section    ? "more than one peer: the board has one"
                                 : "[Interface] comes first";
        return "only one [Interface] and one [Peer] are known";
    }
    char *eq = strchr(s, '=');
    if (!eq || !*section)
        return "this isn't a line of a WireGuard file";
    *eq = '\0';
    char *v = trim(eq + 1);
    return *section == 1 ? in_interface(p, trim(s), v) : in_peer(p, trim(s), v);
}

const char *wg_file_parse(char *text, size_t len, wg_conf_t *c, wg_file_note_t *note) {
    parse_t p;
    int section = 0;
    const char *err = memchr(text, '\0', len) ? "it isn't a text file" : NULL;
    memset(&p, 0, sizeof(p));
    *note = (wg_file_note_t){0};
    size_t start = len >= 3 && !memcmp(text, "\xef\xbb\xbf", 3) ? 3 : 0;   // some editors' mark of UTF-8
    for (size_t at = start; !err && at < len;) {
        const char *nl = memchr(text + at, '\n', len - at);
        size_t n = nl ? (size_t)(nl - text) - at : len - at;
        note->line++;
        text[at + n] = '\0';
        err = line_of(&p, text + at, &section);
        at += n + 1;
    }
    if (!err) {
        note->line = 0;
        err = whole(&p);
    }
    note->left = p.left;
    if (!err) {
        p.c.imported = true;
        p.c.on = c->on;
        *c = p.c;
    }
    keyprov_wipe(&p, sizeof(p));
    return err;
}
