// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/ap_conf.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "net/dhcpd.h"
#include "net/prefix.h"
#include "net/route.h"

// What an address left at the default can be. man/wifi.txt names them.
static const uint32_t choice[] = {AP_ADDRESS_DEFAULT, 0xac160401u, 0x0ad60401u};

static bool is_default(const char *text) {
    return !strcmp(text, "default");
}

// A host's address in a private subnet of a size the servers are made for.
static bool usable(uint32_t address, unsigned prefix) {
    if (prefix < AP_PREFIX_MIN || prefix > AP_PREFIX_MAX || !route_private(address, prefix) ||
        address >> 16 == 0xa9fe)            // link-local: nobody's to give out
        return false;
    uint32_t host = address & ~prefix_mask(prefix);
    return host && host != ~prefix_mask(prefix);
}

void ap_conf_name(const settings_network_t *net, const char *hostname, char out[AP_NAME_MAX + 1]) {
    if (net->ap_name[0])
        snprintf(out, AP_NAME_MAX + 1, "%s", net->ap_name);
    else                                    // cut to what fits
        snprintf(out, AP_NAME_MAX + 1, "sos-%.*s", AP_NAME_MAX - 4, hostname);
}

// Channels 12 and 13 aren't for everywhere. Without a country, and where they are closed or were for
// long, 11 is the last one: too few is no harm.
bool ap_conf_allowed(unsigned channel, const char *country) {
    static const char eleven[][3] = {"US", "CA", "MX", "TW", "CO", "PR"};
    if (channel <= 11)
        return true;
    for (unsigned i = 0; i < sizeof(eleven) / sizeof(eleven[0]); i++)
        if (!strcmp(country, eleven[i]))
            return false;
    return country[0] != '\0';
}

unsigned ap_conf_channel(const settings_network_t *net, const char *country) {
    if (!net->ap_channel)
        return 0;
    return ap_conf_allowed(net->ap_channel, country) ? net->ap_channel : AP_CHANNEL_DEFAULT;
}

unsigned ap_conf_security(const settings_network_t *net) {
    return net->ap_security ? net->ap_security : AP_WPA2;
}

const char *ap_conf_security_name(unsigned security) {
    static const char *const names[] = {
        [AP_WPA2] = "WPA2", [AP_WPA3] = "WPA3", [AP_WPA3_WPA2] = "WPA3 and WPA2"};
    return security < sizeof(names) / sizeof(names[0]) ? names[security] : NULL;
}

bool ap_conf_address(const settings_network_t *net, uint32_t *address, uint8_t *prefix) {
    const uint8_t *a = net->ap_addr;
    *address = (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
    *prefix = net->ap_prefix;
    if (usable(*address, *prefix))
        return true;
    *address = AP_ADDRESS_DEFAULT;
    *prefix = AP_PREFIX_DEFAULT;
    return false;
}

const char *ap_conf_set_name(settings_network_t *net, const char *text) {
    size_t n = strlen(text);
    if (!n || n > AP_NAME_MAX)
        return "a network's name has 1 to 32 bytes";
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)text[i] < 0x20 || text[i] == 0x7f)
            return "no control characters in a network's name";
    memset(net->ap_name, 0, sizeof(net->ap_name));
    if (!is_default(text))
        memcpy(net->ap_name, text, n);
    return NULL;
}

const char *ap_conf_set_channel(settings_network_t *net, const char *text, const char *country) {
    bool automatic = is_default(text) || !strcmp(text, "auto");
    long n = automatic ? 0 : prefix_number(text, '\0', 13, NULL);
    if (n < 0 || (!n && !automatic))
        return "a channel from 1 to 13, or 'auto'";
    if (!ap_conf_allowed((unsigned)n, country))
        return "channels 12 and 13 need a country that allows them ('wifi country')";
    net->ap_channel = (uint8_t)n;
    return NULL;
}

// Is the network's address one that no other board has by default?
static bool of_its_own(const settings_network_t *net) {
    uint32_t address;
    uint8_t prefix;
    if (!ap_conf_address(net, &address, &prefix))
        return false;
    for (unsigned i = 0; i < sizeof(choice) / sizeof(choice[0]); i++)
        if (ap_conf_overlaps(address, prefix, choice[i], 24))
            return false;
    return true;
}

const char *ap_conf_set_address(settings_network_t *net, const char *text) {
    static const char bad[] = "an address and a length from /24 to /28 in a private network, "
                              "like 192.168.7.1/24";
    uint32_t address = 0;
    long prefix = 0;
    if (!is_default(text)) {
        char alone[PREFIX_TEXT];
        const char *slash = strchr(text, '/');
        uint8_t whole;
        if (!slash || (size_t)(slash - text) >= sizeof(alone))
            return bad;
        memcpy(alone, text, (size_t)(slash - text));
        alone[slash - text] = '\0';
        prefix = prefix_number(slash + 1, '\0', 32, NULL);
        if (prefix < 0 || !prefix_parse(alone, &address, &whole) ||
            !usable(address, (unsigned)prefix))
            return bad;
    }
    settings_network_t to = *net;
    for (int i = 0; i < 4; i++)
        to.ap_addr[i] = (uint8_t)(address >> (24 - 8 * i));
    to.ap_prefix = (uint8_t)prefix;
    if (net->ap_forward && !of_its_own(&to))
        return "with 'forward on' the network needs an address of its own, not one that boards have by default";
    *net = to;
    return NULL;
}

const char *ap_conf_set_join(settings_network_t *net, const char *text) {
    bool on = !strcmp(text, "on");
    if (!on && strcmp(text, "off") && !is_default(text))
        return "'on' or 'off'";
    net->ap_join = on;
    return NULL;
}

bool ap_conf_forward(const settings_network_t *net) {
    return net->ap_forward && of_its_own(net);
}

const char *ap_conf_set_forward(settings_network_t *net, const char *text) {
    bool on = !strcmp(text, "on");
    if (!on && strcmp(text, "off") && !is_default(text))
        return "'on' or 'off'";
    if (on && !of_its_own(net))
        return "first give the network an address that no other has, on the LAN neither: 'wifi ap set address', "
               "like 192.168.7.1/24";
    net->ap_forward = on;
    return NULL;
}

_Static_assert(NET_DOMAIN_MAX == DHCPD_ZONE_MAX, "one that is set fits in the DHCP server's answers");

// NULL, or why not.
static const char *check_domain(const char *text) {
    static const char bad[] = "a domain has 1 to 30 letters, digits, '-' and '.', like bench.lan; a part of it "
                              "is never empty and has no '-' at an end";
    static const char *const alone[] = {"lan", "home", "internal"};
    size_t n = strlen(text);
    if (!n || n > NET_DOMAIN_MAX)
        return bad;
    const char *last = text;
    bool letters = false;                   // in the last part
    for (size_t i = 0; i < n; i++) {
        char c = text[i], next = text[i + 1];
        bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'), at_end = !next || next == '.';
        if (c == '.' || c == '-') {
            if (&text[i] == last || at_end)
                return bad;
        } else if (!letter && (c < '0' || c > '9')) {
            return bad;
        }
        letters |= letter;
        if (c == '.') {
            last = &text[i + 1];
            letters = false;
        }
    }
    if (!letters)
        return "a domain doesn't end in a number";
    if (!strcasecmp(last, "local") || !strcasecmp(last, "localhost") || !strcasecmp(last, "onion"))
        return "names that end in local, localhost or onion are not for a DNS server";
    static const char home[] = AP_DOMAIN_DEFAULT;
    size_t h = sizeof(home) - 1;
    if (!strcasecmp(last, "arpa") &&
        (n < h || strcasecmp(text + n - h, home) || (n > h && text[n - h - 1] != '.')))
        return "of arpa, only home.arpa is for a network of your own";
    for (unsigned i = 0; last == text && i < sizeof(alone) / sizeof(alone[0]); i++)
        if (!strcasecmp(text, alone[i]))
            return NULL;
    return last == text ? "one word alone can be lan, home or internal; else two or more, like bench.lan" : NULL;
}

const char *ap_conf_domain(const settings_network_t *net) {
    return net->ap_domain[0] && !check_domain(net->ap_domain) ? net->ap_domain : AP_DOMAIN_DEFAULT;
}

const char *ap_conf_set_domain(settings_network_t *net, const char *text) {
    const char *why = is_default(text) ? NULL : check_domain(text);
    if (why)
        return why;
    memset(net->ap_domain, 0, sizeof(net->ap_domain));
    if (!is_default(text))
        memcpy(net->ap_domain, text, strlen(text));
    return NULL;
}

const char *ap_conf_set_security(settings_network_t *net, const char *text) {
    static const struct {
        const char *text;
        uint8_t security;
    } known[] = {{"default", 0}, {"wpa2", AP_WPA2}, {"wpa3", AP_WPA3}, {"wpa3-wpa2", AP_WPA3_WPA2}};
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (!strcmp(text, known[i].text)) {
            net->ap_security = known[i].security;
            return NULL;
        }
    return "wpa2, wpa3 or wpa3-wpa2 (both)";
}

void ap_conf_password(const uint8_t random[AP_PASSWORD_LEN], char out[AP_PASSWORD_LEN + 1]) {
    static const char letters[] = "abcdefghijkmnpqrstuvwxyz23456789";     // no l, o, 0 or 1
    _Static_assert(sizeof(letters) == 32 + 1, "every byte's low five bits are one of them");
    for (unsigned i = 0; i < AP_PASSWORD_LEN; i++)
        out[i] = letters[random[i] & 31];
    out[AP_PASSWORD_LEN] = '\0';
}

bool ap_conf_rules(fw_set_t *s) {
    static const uint8_t what[] = {FW_DHCP, FW_DNS, FW_SSH};    // each goes before the last
    fw_set_t to = *s;
    for (unsigned i = 0; i < sizeof(what); i++) {
        const fw_rule_t r = {.verdict = FW_ALLOW, .what = what[i], .interface = FW_AP};
        uint8_t want[FW_RULE_LEN], have[FW_RULE_LEN];
        bool there = false;
        fw_rule_save(&r, want);
        for (unsigned k = 0; k < to.rules; k++) {
            fw_rule_save(&to.rule[k], have);
            there = there || !memcmp(want, have, sizeof(want));
        }
        if (there)
            continue;
        if (fw_rules_full(&to, &r))
            return false;
        memmove(&to.rule[1], &to.rule[0], to.rules * sizeof(to.rule[0]));
        to.rule[0] = r;
        to.rules++;
    }
    *s = to;
    return true;
}

bool ap_conf_overlaps(uint32_t a, unsigned a_prefix, uint32_t b, unsigned b_prefix) {
    return prefix_has(a, a_prefix < b_prefix ? a_prefix : b_prefix, b);
}

static uint32_t word(const uint8_t a[4]) {
    return (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
}

// Does a route or the tunnel lead to addresses of this subnet, or is a DNS server in it? The subnet would
// take that traffic: it is the narrower one, or as good as. A route for everything, or half of it, is no
// claim to these, and one that says "unreachable" loses nothing.
static bool led_to(const settings_network_t *net, const ap_joined_t *joined, uint32_t a, unsigned prefix) {
    for (unsigned i = 0; i < net->routes && i < NET_ROUTES; i++) {
        const uint8_t *r = net->route[i];
        if (r[4] > 1 && r[5] != NET_ROUTE_UNREACHABLE && ap_conf_overlaps(a, prefix, word(r), r[4]))
            return true;
    }
    if (net->wg_prefix) {
        for (unsigned i = 0; i < net->wg_allowed_count && i < NET_ALLOWED; i++) {
            const uint8_t *w = net->wg_allowed[i];
            if (w[4] > 1 && ap_conf_overlaps(a, prefix, word(w), w[4]))
                return true;
        }
        for (unsigned i = 0; i < net->wg_dns_count && i < NET_DNS; i++)
            if (prefix_has(a, prefix, word(net->wg_dns[i])))
                return true;
    }
    for (unsigned i = 0; joined && i < AP_DNS_MAX; i++)
        if (joined->dns[i] && prefix_has(a, prefix, joined->dns[i]))
            return true;
    return false;
}

const char *ap_conf_clash(const settings_network_t *net, const ap_joined_t *joined, uint32_t address,
                          uint8_t prefix, bool set) {
    if (joined && joined->address && ap_conf_overlaps(address, prefix, joined->address, joined->prefix))
        return "the joined network has these addresses: 'wifi ap set address'";
    if (net->wg_prefix && ap_conf_overlaps(address, prefix, word(net->wg_addr), net->wg_prefix))
        return "the tunnel has these addresses: 'wifi ap set address'";
    return !set && led_to(net, joined, address, prefix)
        ? "a route or a DNS server has these addresses: 'wifi ap set address'" : NULL;
}

const char *ap_conf_place(const settings_network_t *net, const ap_joined_t *joined, uint32_t *address,
                          uint8_t *prefix) {
    if (ap_conf_address(net, address, prefix))
        return ap_conf_clash(net, joined, *address, *prefix, true);
    for (unsigned i = 0; i < sizeof(choice) / sizeof(choice[0]); i++) {
        if (!ap_conf_clash(net, joined, choice[i], *prefix, false)) {
            *address = choice[i];
            return NULL;
        }
    }
    return "other networks have all of its default addresses: 'wifi ap set address'";
}
