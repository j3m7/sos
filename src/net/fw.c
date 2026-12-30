// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "net/fw.h"

#include <stdio.h>
#include <string.h>

#include "net/prefix.h"

#define IP_LEN      20u                     // without options, the only kind that is taken

static uint16_t get16(const uint8_t *p) {
    return (uint16_t)(p[0] << 8 | p[1]);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)get16(p) << 16 | get16(p + 2);
}

// --- packets ------------------------------------------------------------------------------------

// IP's checksum over a whole header, its own field too: 0 if it is right.
static uint16_t checksum(const uint8_t *p) {
    uint32_t sum = 0;
    for (unsigned i = 0; i < IP_LEN; i += 2)
        sum += get16(p + i);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static bool is_error(uint8_t icmp_type) {
    return icmp_type == FW_UNREACHABLE || icmp_type == 4 || icmp_type == 5 ||
           icmp_type == FW_TIME_EXCEEDED || icmp_type == 12;
}

static void read_quote(fw_packet_t *p, const uint8_t *q, size_t len) {
    // Its header may have had options added on the way: only one without them is looked into.
    if (len < IP_LEN + 8 || q[0] != 0x45 || (get16(q + 6) & 0x1fff))
        return;
    const uint8_t *b = q + IP_LEN;
    if (q[9] == FW_ICMP) {
        if (b[0] != FW_ECHO && b[0] != FW_ECHO_REPLY)
            return;
        p->quotes_echo = b[0] == FW_ECHO;
        p->quoted_id = get16(b + 4);
    } else if (q[9] == FW_TCP || q[9] == FW_UDP) {
        p->quoted_from_port = get16(b);
        p->quoted_to_port = get16(b + 2);
    } else {
        return;
    }
    p->quoted_protocol = q[9];
    p->quoted_from = get32(q + 12);
    p->quoted_to = get32(q + 16);
}

bool fw_read(fw_packet_t *p, uint8_t interface, const uint8_t *head, size_t have, size_t total) {
    memset(p, 0, sizeof(*p));
    if (have < IP_LEN || head[0] != 0x45 || checksum(head))
        return false;
    size_t len = get16(head + 2);
    if (len < IP_LEN || len > total || (get16(head + 6) & 0x3fff))
        return false;                       // 0x3fff: more fragments, or not the first
    if (have > len)
        have = len;
    p->interface = interface;
    p->ttl = head[8];
    p->protocol = head[9];
    p->from = get32(head + 12);
    p->to = get32(head + 16);
    p->len = (uint16_t)len;
    const uint8_t *b = head + IP_LEN;
    size_t n = have - IP_LEN;
    switch (p->protocol) {
    case FW_TCP:
        if (n < 20 || (b[12] >> 4) < 5 || (size_t)(b[12] >> 4) * 4 > len - IP_LEN)
            return false;
        p->tcp_flags = b[13];
        break;
    case FW_UDP:
        if (n < 8 || get16(b + 4) < 8 || get16(b + 4) > len - IP_LEN)
            return false;
        break;
    case FW_ICMP:
        if (n < 8)
            return false;
        p->icmp_type = b[0];
        if (b[0] == FW_ECHO || b[0] == FW_ECHO_REPLY)
            p->icmp_id = get16(b + 4);
        else if (is_error(b[0]))
            read_quote(p, b + 8, n - 8);
        return true;
    default:
        return true;
    }
    p->from_port = get16(b);
    p->to_port = get16(b + 2);
    return true;
}

// --- rules --------------------------------------------------------------------------------------

static bool to_service(const fw_packet_t *p, uint16_t port) {
    return port && p->protocol == FW_TCP && p->to_port == port;
}

static bool fits(const fw_set_t *s, const fw_rule_t *r, const fw_packet_t *p) {
    if (r->passes != p->passes || (r->interface != FW_ANY_INTERFACE && r->interface != p->interface) ||
        ((p->from ^ r->from) & prefix_mask(r->prefix)) ||
        (r->passes && ((p->to ^ r->to) & prefix_mask(r->to_prefix))))
        return false;
    switch ((fw_what_t)r->what) {
    case FW_ANY:
        return true;
    case FW_SSH:
        return to_service(p, s->ssh_port);
    case FW_HTTP:
        return to_service(p, s->http_port);
    case FW_ICMP_ANY:
        return p->protocol == FW_ICMP;
    case FW_ICMP_TYPE:
        return p->protocol == FW_ICMP && p->icmp_type == r->number;
    case FW_TCP_ANY:
        return p->protocol == FW_TCP;
    case FW_TCP_PORT:
        return p->protocol == FW_TCP && p->to_port == r->number;
    case FW_UDP_ANY:
        return p->protocol == FW_UDP;
    case FW_UDP_PORT:
        return p->protocol == FW_UDP && p->to_port == r->number;
    case FW_PROTOCOL:
        return p->protocol == r->number;
    case FW_DNS:
        return p->protocol == FW_UDP && p->to_port == FW_DNS_PORT;
    case FW_DHCP:
        return p->protocol == FW_UDP && p->to_port == FW_DHCP_PORT;
    case FW_WHATS:
        break;
    }
    return false;
}

fw_verdict_t fw_judge(const fw_set_t *s, const fw_packet_t *p, int *rule) {
    for (unsigned i = 0; i < s->rules && i < FW_RULES + FW_PASS_RULES; i++) {
        if (fits(s, &s->rule[i], p)) {
            *rule = (int)i;
            return (fw_verdict_t)s->rule[i].verdict;
        }
    }
    *rule = -1;
    if (p->passes)
        return p->interface == FW_AP ? FW_ALLOW : FW_DROP;
    return p->interface < FW_INTERFACES && s->open[p->interface] ? FW_ALLOW : FW_DROP;
}

// --- what to do ---------------------------------------------------------------------------------

static uint16_t refill(uint16_t left, uint32_t ms, uint32_t per_s) {
    // per_s answers a second are per_s thousandths a ms. Never more than a second's worth.
    uint32_t full = per_s * 1000;
    return (uint16_t)(ms >= 1000 || left + ms * per_s > full ? full : left + ms * per_s);
}

// May one more go out?
static bool within(fw_limit_t *l, bool echo, uint32_t now_ms) {
    uint32_t ms = l->started ? now_ms - l->at_ms : 1000;
    l->echoes = refill(l->echoes, ms, FW_ECHOES_PER_S);
    l->refusals = refill(l->refusals, ms, FW_REFUSALS_PER_S);
    l->at_ms = now_ms;
    l->started = true;
    uint16_t *left = echo ? &l->echoes : &l->refusals;
    if (*left < 1000)
        return false;
    *left = (uint16_t)(*left - 1000);
    return true;
}

bool fw_limit_refusal(fw_limit_t *l, uint32_t now_ms) {
    return within(l, false, now_ms);
}

// From lwIP if it gets the packet, and from `reject`.
fw_action_t fw_refusal(const fw_packet_t *p) {
    switch (p->protocol) {
    case FW_TCP:
        return p->tcp_flags & FW_TCP_RST ? FW_SILENT : FW_RESET;
    case FW_UDP:
        return FW_NO_PORT;
    case FW_ICMP:
        return p->icmp_type == FW_ECHO ? FW_PROHIBITED : FW_SILENT;
    default:
        return FW_NO_PROTOCOL;
    }
}

fw_action_t fw_decide(const fw_set_t *s, fw_limit_t *l, const fw_packet_t *p, fw_socket_t socket,
                      bool for_us, uint32_t now_ms, int *rule) {
    *rule = FW_NOT_JUDGED;
    if (socket == FW_ANSWERS)
        return FW_TAKE;
    fw_verdict_t v = fw_judge(s, p, rule);
    if (v == FW_DROP)
        return FW_SILENT;
    fw_action_t no = for_us ? fw_refusal(p) : FW_SILENT;
    if (v == FW_REJECT)
        return no == FW_SILENT || within(l, false, now_ms) ? no : FW_LIMITED;
    // Allowed. lwIP answers what it has no socket for, and echo requests. A port that listens refuses
    // all but the opening of a connection, as one that doesn't.
    if (socket == FW_LISTENS && p->protocol == FW_TCP &&
        (p->tcp_flags & (FW_TCP_SYN | FW_TCP_ACK)) != FW_TCP_SYN)
        socket = FW_NO_SOCKET;
    if (socket == FW_LISTENS || no == FW_SILENT)
        return FW_TAKE;
    return within(l, no == FW_PROHIBITED, now_ms) ? FW_TAKE : FW_LIMITED;
}

// --- as text ------------------------------------------------------------------------------------

static const char *const interfaces[FW_INTERFACES] = {[FW_WIFI] = "wifi", [FW_WG] = "wg",
                                                       [FW_AP] = "ap"};
static const char *const verdicts[] = {[FW_DROP] = "drop", [FW_REJECT] = "reject",
                                       [FW_ALLOW] = "allow"};
static const struct {
    const char *name;
    uint8_t number;
} icmp_types[] = {{"echo", FW_ECHO}, {"unreachable", FW_UNREACHABLE},
                  {"time-exceeded", FW_TIME_EXCEEDED}};
#define ICMP_TYPES  (sizeof(icmp_types) / sizeof(icmp_types[0]))

const char *fw_interface_name(unsigned interface) {
    return interface < FW_INTERFACES ? interfaces[interface] : NULL;
}

int fw_interface_number(const char *name) {
    for (int i = 0; i < FW_INTERFACES; i++)
        if (!strcmp(name, interfaces[i]))
            return i;
    return -1;
}

static bool parse_address(const char *s, uint32_t *address, uint8_t *prefix) {
    return !strcmp(s, "any") || prefix_parse(s, address, prefix);
}

static bool ends_what(const char *w) {
    return !*w || !strcmp(w, "from") || !strcmp(w, "to") || !strcmp(w, "on");
}

// What it is about, and its number if it has one. w: the word after `text`'s last, moved on.
static const char *parse_what(fw_rule_t *r, const char **text, char w[PREFIX_WORD]) {
    static const struct {
        const char *name;
        uint8_t what, with_number;          // with_number FW_ANY: takes none
        uint16_t number;
    } kinds[] = {
        {"any", FW_ANY, FW_ANY, 0},           {"ssh", FW_SSH, FW_ANY, 0},
        {"http", FW_HTTP, FW_ANY, 0},         {"ping", FW_ICMP_TYPE, FW_ANY, FW_ECHO},
        {"icmp", FW_ICMP_ANY, FW_ICMP_TYPE, 0}, {"tcp", FW_TCP_ANY, FW_TCP_PORT, 0},
        {"udp", FW_UDP_ANY, FW_UDP_PORT, 0},  {"proto", FW_WHATS, FW_PROTOCOL, 0},
        {"dns", FW_DNS, FW_ANY, 0},           {"dhcp", FW_DHCP, FW_ANY, 0},
    };
    unsigned k = 0;
    while (k < sizeof(kinds) / sizeof(kinds[0]) && strcmp(w, kinds[k].name))
        k++;
    if (k == sizeof(kinds) / sizeof(kinds[0]))
        return "say what it is about: ssh, http, dns, dhcp, ping, icmp, tcp, udp, proto or any";
    r->what = kinds[k].what;
    r->number = kinds[k].number;
    prefix_word(text, w);
    if (ends_what(w) || kinds[k].with_number == FW_ANY)
        return r->what == FW_WHATS ? "proto needs IP's number for it, 0 to 255" : NULL;
    long v = -1;
    r->what = kinds[k].with_number;
    if (r->what == FW_ICMP_TYPE)
        for (unsigned i = 0; i < ICMP_TYPES; i++)
            if (!strcmp(w, icmp_types[i].name))
                v = icmp_types[i].number;
    bool port = r->what == FW_TCP_PORT || r->what == FW_UDP_PORT;
    if (v < 0)
        v = prefix_number(w, '\0', port ? 65535 : 255, NULL);
    if (v < port)
        return port ? "a port is 1 to 65535"
               : r->what == FW_PROTOCOL ? "proto needs IP's number for it, 0 to 255"
                                        : "an ICMP type is echo, unreachable, time-exceeded or 0 to 255";
    r->number = (uint16_t)v;
    prefix_word(text, w);
    return NULL;
}

// Is it about something that passes through at all (net/fw_pass.h)?
static bool may_pass(const fw_rule_t *r) {
    return r->what == FW_ANY || r->what == FW_TCP_ANY || r->what == FW_TCP_PORT || r->what == FW_UDP_ANY ||
           r->what == FW_UDP_PORT || (r->what == FW_ICMP_TYPE && r->number == FW_ECHO);
}

const char *fw_rule_parse(fw_rule_t *r, const char *text) {
    char w[PREFIX_WORD];
    memset(r, 0, sizeof(*r));
    r->interface = FW_ANY_INTERFACE;
    prefix_word(&text, w);
    unsigned v = 0;
    while (v <= FW_ALLOW && strcmp(w, verdicts[v]))
        v++;
    if (v > FW_ALLOW)
        return "a rule starts with allow, drop or reject";
    r->verdict = (uint8_t)v;
    prefix_word(&text, w);
    const char *err = parse_what(r, &text, w);
    if (err)
        return err;
    if (!strcmp(w, "from")) {
        prefix_word(&text, w);
        if (!parse_address(w, &r->from, &r->prefix))
            return "after 'from' comes an address, like 10.1.2.3 or 10.0.0.0/8, or any";
        prefix_word(&text, w);
    }
    if (!strcmp(w, "to")) {
        prefix_word(&text, w);
        if (!parse_address(w, &r->to, &r->to_prefix))
            return "after 'to' comes the address of another host, like 10.1.2.3 or 10.0.0.0/8, or any";
        if (!may_pass(r))
            return "only tcp, udp, ping or any pass through: with 'to', name a service by its port, like tcp 22";
        r->passes = true;
        prefix_word(&text, w);
    }
    if (!strcmp(w, "on")) {
        prefix_word(&text, w);
        int i = fw_interface_number(w);
        if (i < 0 && strcmp(w, "any"))
            return "after 'on' comes wifi, wg, ap or any";
        r->interface = i < 0 ? FW_ANY_INTERFACE : (uint8_t)i;
        prefix_word(&text, w);
    }
    return *w ? "a rule is: allow|drop|reject WHAT from ADDRESS to ADDRESS on INTERFACE" : NULL;
}

static void what_text(const fw_rule_t *r, char *out, size_t cap) {
    static const char *const names[FW_WHATS] = {
        [FW_ANY] = "any",      [FW_SSH] = "ssh",      [FW_HTTP] = "http",
        [FW_ICMP_ANY] = "icmp", [FW_ICMP_TYPE] = "icmp", [FW_TCP_ANY] = "tcp",
        [FW_TCP_PORT] = "tcp", [FW_UDP_ANY] = "udp",  [FW_UDP_PORT] = "udp",
        [FW_PROTOCOL] = "proto", [FW_DNS] = "dns",   [FW_DHCP] = "dhcp",
    };
    const char *name = r->what < FW_WHATS ? names[r->what] : "?";
    if (r->what == FW_ICMP_TYPE) {
        if (r->number == FW_ECHO) {
            snprintf(out, cap, "ping");
            return;
        }
        for (unsigned i = 0; i < ICMP_TYPES; i++) {
            if (r->number == icmp_types[i].number) {
                snprintf(out, cap, "%s %s", name, icmp_types[i].name);
                return;
            }
        }
    }
    if (r->what == FW_ICMP_TYPE || r->what == FW_TCP_PORT || r->what == FW_UDP_PORT ||
        r->what == FW_PROTOCOL)
        snprintf(out, cap, "%s %u", name, r->number);
    else
        snprintf(out, cap, "%s", name);
}

void fw_rule_text(const fw_rule_t *r, char out[FW_RULE_TEXT]) {
    char what[24], from[PREFIX_TEXT] = "any", to[PREFIX_TEXT] = "any";
    const char *on = fw_interface_name(r->interface);
    what_text(r, what, sizeof(what));
    if (r->prefix)
        prefix_text(r->from, r->prefix, from);
    if (r->to_prefix)
        prefix_text(r->to, r->to_prefix, to);
    snprintf(out, FW_RULE_TEXT, "%s %s from %s%s%s on %s", r->verdict <= FW_ALLOW ? verdicts[r->verdict] : "?",
             what, from, r->passes ? " to " : "", r->passes ? to : "", on ? on : "any");
}

// --- as saved -----------------------------------------------------------------------------------

// verdict, what, number (little-endian), from (as in a packet), prefix, interface, two zeros.
void fw_rule_save(const fw_rule_t *r, uint8_t out[FW_RULE_LEN]) {
    memset(out, 0, FW_RULE_LEN);
    out[0] = r->verdict;
    out[1] = r->what;
    out[2] = (uint8_t)r->number;
    out[3] = (uint8_t)(r->number >> 8);
    for (int i = 0; i < 4; i++)
        out[4 + i] = (uint8_t)(r->from >> (24 - 8 * i));
    out[8] = r->prefix;
    out[9] = r->interface;
}

static bool load_rule(fw_rule_t *r, const uint8_t *in) {
    *r = (fw_rule_t){.verdict = in[0], .what = in[1], .number = (uint16_t)(in[2] | in[3] << 8),
                     .from = get32(in + 4), .prefix = in[8], .interface = in[9]};
    bool port = r->what == FW_TCP_PORT || r->what == FW_UDP_PORT;
    bool byte = r->what == FW_ICMP_TYPE || r->what == FW_PROTOCOL;
    return r->verdict <= FW_ALLOW && r->what < FW_WHATS && r->prefix <= 32 &&
           !(r->from & ~prefix_mask(r->prefix)) &&
           (r->interface < FW_INTERFACES || r->interface == FW_ANY_INTERFACE) &&
           (port ? r->number > 0 : byte ? r->number < 256 : !r->number) && !in[10] && !in[11];
}

bool fw_rules_load(fw_set_t *s, const uint8_t *in, size_t len) {
    size_t n = len / FW_RULE_LEN, i = 0;
    s->rules = 0;
    if (!(len % FW_RULE_LEN) && n <= FW_RULES)
        while (i < n && load_rule(&s->rule[i], in + i * FW_RULE_LEN))
            i++;
    if (i * FW_RULE_LEN != len) {
        memset(s->open, 0, sizeof(s->open));
        return false;
    }
    s->rules = (uint8_t)n;
    return true;
}

// As above, and to (as in a packet), its prefix.
void fw_pass_save(const fw_rule_t *r, uint8_t out[FW_PASS_LEN]) {
    fw_rule_save(r, out);
    for (int i = 0; i < 4; i++)
        out[FW_RULE_LEN + (unsigned)i] = (uint8_t)(r->to >> (24 - 8 * i));
    out[FW_RULE_LEN + 4] = r->to_prefix;
}

bool fw_pass_load(fw_set_t *s, const uint8_t *in, size_t len) {
    size_t n = len / FW_PASS_LEN, i = 0;
    if (!(len % FW_PASS_LEN) && n <= FW_PASS_RULES && s->rules <= FW_RULES) {
        for (fw_rule_t *r = &s->rule[s->rules]; i < n; i++, r++) {
            const uint8_t *at = in + i * FW_PASS_LEN;
            if (!load_rule(r, at) || !may_pass(r) || at[FW_RULE_LEN + 4] > 32)
                break;
            r->passes = true;
            r->to = get32(at + FW_RULE_LEN);
            r->to_prefix = at[FW_RULE_LEN + 4];
            if (r->to & ~prefix_mask(r->to_prefix))
                break;
        }
    }
    if (i * FW_PASS_LEN != len) {
        s->rules = 0;
        memset(s->open, 0, sizeof(s->open));
        return false;
    }
    s->rules = (uint8_t)(s->rules + n);
    return true;
}

// How many are about the board itself: the first ones.
static unsigned own_rules(const fw_set_t *s) {
    unsigned n = 0;
    while (n < s->rules && !s->rule[n].passes)
        n++;
    return n;
}

bool fw_rules_full(const fw_set_t *s, const fw_rule_t *r) {
    unsigned own = own_rules(s);
    return r->passes ? s->rules - own >= FW_PASS_RULES : own >= FW_RULES;
}

unsigned fw_rule_put(fw_set_t *s, const fw_rule_t *r, unsigned at) {
    unsigned ours = own_rules(s);
    if (r->passes ? at < ours : at > ours)
        at = ours;
    memmove(&s->rule[at + 1], &s->rule[at], (s->rules - at) * sizeof(*r));
    s->rule[at] = *r;
    s->rules++;
    return at;
}
