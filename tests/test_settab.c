// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/settab.c and the tables of the three settings records (core/setrecords.c,
// net/net_settings.c): every row at its bounds, the longest lists, what is newer and what
// is damage.

#include "test.h"

#include <stdlib.h>

#include "core/setrecords.h"
#include "net/net_settings.h"

static const settab_t *const tables[] = {&settings_identity_table, &settings_system_table,
                                         &settings_network_table};
#define TABLES (sizeof(tables) / sizeof(tables[0]))

typedef union {
    settings_identity_t identity;
    sos_config_t system;
    settings_network_t network;
    uint8_t bytes[sizeof(sos_config_t)];
} any_t;

static any_t a, b;
static uint8_t list[SETREC_MAX], again[SETREC_MAX];
static size_t len;

static bool encode(const settab_t *t, bool sealed) {
    return settab_encode(t, &a, sealed, list, sizeof(list), &len);
}

// The value in `a` is stored and comes back the same.
static bool comes_back(const settab_t *t, bool sealed) {
    uint16_t tag;
    return settab_check(t, &a, &tag) == SETTAB_OK && encode(t, sealed) &&
           settab_decode(t, list, len, sealed, &b, &tag) == SETTAB_OK && !memcmp(&a, &b, t->size);
}

static void set(const settab_field_t *f, int64_t v) {
    uint8_t *at = a.bytes + f->offset;
    if (f->size == 1) {
        *at = (uint8_t)v;
    } else if (f->size == 2) {
        uint16_t h = (uint16_t)v;
        memcpy(at, &h, 2);
    } else {
        uint32_t w = (uint32_t)v;
        memcpy(at, &w, 4);
    }
}

// One field, in a list by itself.
static settab_result_t one(const settab_t *t, uint16_t tag, const void *v, size_t n, bool sealed) {
    uint16_t which = 0xffff;
    len = 0;
    CHECK(setrec_add(list, &len, sizeof(list), tag, v, n));
    settab_result_t r = settab_decode(t, list, len, sealed, &b, &which);
    if (r != SETTAB_OK)
        for (size_t i = 0; i < t->size; i++)
            CHECK(b.bytes[i] == 0);
    return r;
}

static bool number(const settab_field_t *f) {
    return f->kind >= SETTAB_U8 && f->kind <= SETTAB_I16;
}

TEST(the_tables_are_well_formed) {
    for (size_t t = 0; t < TABLES; t++) {
        CHECK_EQ(tables[t]->id, t + 1);
        for (size_t i = 0; i < tables[t]->count; i++) {
            const settab_field_t *f = &tables[t]->fields[i];
            CHECK_EQ(f->tag & ~SETREC_TAG_OPTIONAL, i + 1);          // no gap, no number twice
            CHECK(f->kind >= SETTAB_TEXT && f->kind <= SETTAB_RETIRED);
            CHECK((size_t)f->offset + f->size <= tables[t]->size);
            bool says = f->kind == SETTAB_BYTES || f->kind == SETTAB_ARRAY ||
                        f->kind == SETTAB_LIST;
            unsigned key = f->flags & (SETTAB_KEY | SETTAB_NO_KEY);
            CHECK(says ? key == SETTAB_KEY || key == SETTAB_NO_KEY : key == 0);
            // Wi-Fi's passphrases are what provisioning hands over.
            CHECK(key != SETTAB_KEY || (f->flags & SETTAB_SECRET) ||
                  f->offset == offsetof(sos_config_t, wifi));
            CHECK(!(f->flags & SETTAB_SECRET) || !(f->flags & SETTAB_UNSEALED));
            if (number(f)) {
                size_t size = f->kind == SETTAB_U32 ? 4 : f->kind == SETTAB_U16 ||
                              f->kind == SETTAB_I16 ? 2 : 1;
                CHECK_EQ(f->size, size);
                CHECK(f->min <= f->max && f->max > 0);
                // 0 is what a field that isn't there has: it must be a value.
                CHECK((f->min <= 0) != ((f->flags & SETTAB_UNSET) != 0));
            }
            if (f->kind == SETTAB_ARRAY)
                CHECK(f->max > 0 && f->max < 256 && f->count_at < tables[t]->size && f->bytes);
            if (f->kind == SETTAB_LIST)
                CHECK(f->max > 0 && f->longest <= SETTAB_ENTRY_MAX && f->get && f->put);
        }
    }
    CHECK_EQ(settab_longest(&settings_identity_table, true), IDENTITY_LONGEST);
    CHECK_EQ(settab_longest(&settings_identity_table, false), 0);
    CHECK_EQ(settab_longest(&settings_system_table, true), SYSTEM_LONGEST);
    CHECK_EQ(settab_longest(&settings_system_table, false), SYSTEM_LONGEST_UNSEALED);
    CHECK_EQ(settab_longest(&settings_network_table, true), NETWORK_LONGEST);
}

TEST(defaults_are_an_empty_list) {
    memset(&a, 0, sizeof(a));
    for (size_t t = 0; t < TABLES; t++) {
        CHECK(comes_back(tables[t], true));
        CHECK_EQ(len, 0);
    }
}

// Each number at both ends of its range and one past them, and at the wrong length.
TEST(numbers_at_their_bounds) {
    for (size_t t = 0; t < TABLES; t++)
        for (size_t i = 0; i < tables[t]->count; i++) {
            const settab_field_t *f = &tables[t]->fields[i];
            if (!number(f))
                continue;
            bool part = f->offset == offsetof(settings_identity_t, console_iterations) && t == 0;
            bool halves = t == 1 && f->offset == offsetof(sos_config_t, sys_clock);
            bool prefix = t == 1 && f->offset == offsetof(sos_config_t, ip_prefix);
            const int64_t at[] = {f->min, f->max, (int64_t)f->min - 1, (int64_t)f->max + 1};
            for (unsigned k = 0; k < 4 && !part && !halves && !prefix; k++) {
                bool is_signed = f->kind == SETTAB_I8 || f->kind == SETTAB_I16;
                int64_t top = (1ll << (8 * f->size - is_signed)) - 1;
                int64_t bottom = is_signed ? -top - 1 : 0;
                if (at[k] < bottom || at[k] > top)
                    continue;
                memset(&a, 0, sizeof(a));
                set(f, at[k]);
                uint16_t tag = 0;
                bool in = k < 2 || (at[k] == 0 && (f->flags & SETTAB_UNSET));
                CHECK_EQ(comes_back(tables[t], true), in);
                CHECK_EQ(settab_check(tables[t], &a, &tag), in ? SETTAB_OK : SETTAB_NEWER);
                CHECK(in || tag == f->tag);
                uint8_t le[4] = {(uint8_t)at[k], (uint8_t)(at[k] >> 8), (uint8_t)(at[k] >> 16),
                                 (uint8_t)(at[k] >> 24)};
                CHECK_EQ(one(tables[t], f->tag, le, f->size, true), in ? SETTAB_OK : SETTAB_NEWER);
            }
            uint8_t zero[5] = {0};
            CHECK_EQ(one(tables[t], f->tag, zero, f->size + 1u, true), SETTAB_DAMAGED);
            CHECK_EQ(one(tables[t], f->tag, zero, f->size - 1u, true), SETTAB_DAMAGED);
        }
}

static void user(sos_config_t *c, unsigned n, const char *name) {
    c->users[n].uid = (uint16_t)(CONFIG_UID_FIRST + n);
    snprintf(c->users[n].name, sizeof(c->users[n].name), "%s", name);
    c->user_count = (uint8_t)(n + 1);
    c->next_uid = (uint16_t)(CONFIG_UID_FIRST + 100);
}

// Every list full and every text at its longest: the most a record can hold.
static void fill_system(sos_config_t *c) {
    memset(c, 0, sizeof(*c));
    for (unsigned i = 0; i < CONFIG_MAX_USERS; i++) {
        char name[] = "sixteen-letters0";
        name[15] = (char)('0' + i);
        user(c, i, name);
    }
    for (unsigned i = 0; i < CONFIG_MAX_GROUPS; i++) {
        config_group_t *g = &c->groups[i];
        g->gid = (uint16_t)(CONFIG_UID_FIRST + 50 + i);
        snprintf(g->name, sizeof(g->name), "twelveletts%u", i);
        for (unsigned m = 0; m < CONFIG_MAX_USERS; m++)
            g->members[m] = (uint16_t)(CONFIG_UID_FIRST + m);
        g->member_count = CONFIG_MAX_USERS;
    }
    c->group_count = CONFIG_MAX_GROUPS;
    for (unsigned i = 0; i < CONFIG_MAX_KEYS; i++) {
        config_key_t *k = &c->keys[i];
        k->len = CONFIG_KEY_BLOB_MAX;
        memset(k->blob, (int)i + 1, sizeof(k->blob));
        memset(k->comment, 'c', CONFIG_KEY_COMMENT_MAX);
        for (unsigned u = 1; u < CONFIG_KEY_USERS_MAX; u++)
            k->uids[u] = (uint16_t)(CONFIG_UID_FIRST + u - 1);
        k->uid_count = CONFIG_KEY_USERS_MAX;
    }
    c->key_count = CONFIG_MAX_KEYS;
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        memset(c->wifi[i].ssid, 'A' + (int)i, CONFIG_SSID_MAX);
        memset(c->wifi[i].password, 'p', CONFIG_PASSWORD_MAX);
        memset(c->wifi[i].psk, 0x50 + (int)i, sizeof(c->wifi[i].psk));
        memset(c->wifi[i].psk_check, 0x60 + (int)i, sizeof(c->wifi[i].psk_check));
        c->wifi[i].wpa3 = 1;
    }
    memcpy(c->wifi_country, "US", 2);
    c->wifi_powersave = 1;
    c->wifi_retries = CONFIG_WIFI_RETRIES_MAX;
    memcpy(c->wifi_mac, "\x02\0\x5e\x10\x20\x30", CONFIG_MAC_LEN);
    memset(c->hostname, 'h', CONFIG_HOSTNAME_MAX);
    memset(c->tz_name, 'z', CONFIG_TZ_NAME_MAX);
    memset(c->tz_rule, 'r', CONFIG_TZ_RULE_MAX);
    memset(c->ntp_server, 'n', CONFIG_NTP_SERVER_MAX);
    for (unsigned i = 0; i < CONFIG_NTP_SERVER_MAX; i += 32)
        if (i)
            c->ntp_server[i] = '.';
    memcpy(c->dns_servers, "\x0a\0\0\1\x0a\0\0\2", 8);
    memcpy(c->ip_addr, "\x0a\0\0\5", 4);
    memcpy(c->ip_gateway, "\x0a\0\0\1", 4);
    c->ip_prefix = 24;
    memset(c->certs_hash, 7, sizeof(c->certs_hash));
    c->ntp_sync_hours = 24;
    c->rtc_offset = -5;
    c->httpd_on = c->console_uart = c->cron_off = 1;
    c->log_rotate_days = 7;
    c->log_rotate_minute = 90;
    c->sd_card_detect = 17;
    c->sd_clock = 750;
    c->ext4_group_mode = 1;
    c->ext4_group_kb = 64;
    c->ext4_group_ms = 1000;
    c->ext4_group_blocks = 8;
    c->sys_clock = 0x21;
    c->psram_clock = 109;
    c->wifi_clock = 50;
    c->glitch_detector = 9;
    c->code_flash_off = 1;
    c->temp_offset = -150;
}

TEST(everything_at_its_longest) {
    memset(&a, 0, sizeof(a));
    fill_system(&a.system);
    CHECK(comes_back(&settings_system_table, true));
    CHECK_EQ(len, SYSTEM_LONGEST - 1);              // a country has two letters of the three
    memset(a.system.console_password, 'q', CONFIG_CONSOLE_PW_MAX);
    CHECK(encode(&settings_system_table, false));   // unsealed, the networks' keys aren't written
    CHECK_EQ(len, SYSTEM_LONGEST_UNSEALED - 1);
    uint16_t tag;
    CHECK_EQ(settab_decode(&settings_system_table, list, len, false, &b, &tag), SETTAB_OK);
    CHECK(memcmp(&a, &b, sizeof(a.system)) != 0);
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        memcpy(b.system.wifi[i].psk, a.system.wifi[i].psk, sizeof(b.system.wifi[i].psk));
        memcpy(b.system.wifi[i].psk_check, a.system.wifi[i].psk_check,
               sizeof(b.system.wifi[i].psk_check));
    }
    CHECK(!memcmp(&a, &b, sizeof(a.system)));       // and nothing else is missing
    CHECK(encode(&settings_system_table, true));    // sealed, the password isn't written
    CHECK_EQ(len, SYSTEM_LONGEST - 1);
    size_t cap = len - 1;
    CHECK(!settab_encode(&settings_system_table, &a, true, list, cap, &len) && !len);
    for (size_t i = 0; i < cap; i++)
        CHECK(list[i] == 0);

    memset(&a, 0, sizeof(a));
    memset(a.identity.owner_secret, 1, sizeof(a.identity.owner_secret));
    memset(a.identity.console_salt, 2, sizeof(a.identity.console_salt));
    memset(a.identity.console_verifier, 3, sizeof(a.identity.console_verifier));
    memset(a.identity.host_key, 4, sizeof(a.identity.host_key));
    memset(a.identity.wg_private, 5, sizeof(a.identity.wg_private));
    a.identity.console_iterations = 1000000;
    a.identity.host_key_len = IDENTITY_HOST_KEY_MAX;
    CHECK(comes_back(&settings_identity_table, true));
    CHECK_EQ(len, IDENTITY_LONGEST);
    CHECK(!encode(&settings_identity_table, false) && len == 0);    // never unsealed

    memset(&a, 0, sizeof(a));
    settings_network_t *n = &a.network;
    n->rules = FW_RULES;
    for (unsigned i = 0; i < FW_RULES; i++) {
        fw_rule_t r = {.verdict = FW_DROP, .what = FW_TCP_PORT, .number = (uint16_t)(i + 1),
                       .interface = FW_ANY_INTERFACE};
        fw_rule_save(&r, n->rule[i]);
    }
    n->policies = FW_INTERFACES;
    n->policy[1][0] = FW_WG;
    n->policy[2][0] = FW_AP;
    n->routes = NET_ROUTES;
    for (unsigned i = 0; i < NET_ROUTES; i++)
        memcpy(n->route[i],
               (uint8_t[10]){10, (uint8_t)i, 0, 0, 16, NET_ROUTE_WIFI, 10, 0, 0, 1}, 10);
    n->wg_on = 1;
    memset(n->wg_imported, 1, 32);
    memset(n->wg_peer, 2, 32);
    memset(n->wg_psk, 3, 32);
    memset(n->wg_host, 'h', sizeof(n->wg_host) - 1);
    n->wg_port = 51820;
    memcpy(n->wg_addr, "\x0a\x63\0\2", 4);
    n->wg_prefix = 24;
    n->wg_keepalive_s = 25;
    n->wg_allowed_count = NET_ALLOWED;
    n->wg_dns_count = NET_DNS;
    memcpy(n->wg_dns, "\1\1\1\1\x08\x08\x08\x08", 8);
    n->ap_on = 1;
    memset(n->ap_name, 'n', sizeof(n->ap_name) - 1);
    memset(n->ap_password, 'p', sizeof(n->ap_password) - 1);
    n->ap_security = 3;
    n->ap_channel = 13;
    memcpy(n->ap_addr, "\x0a\1\2\3", 4);
    n->ap_prefix = 28;
    n->ap_join = n->ap_forward = 1;
    n->passes = FW_PASS_RULES;
    for (unsigned i = 0; i < FW_PASS_RULES; i++) {
        fw_rule_t r = {.verdict = FW_ALLOW, .what = FW_TCP_PORT, .number = (uint16_t)(i + 1), .passes = true,
                       .to = 0xc0a80700u, .to_prefix = 24, .interface = FW_WIFI};
        fw_pass_save(&r, n->pass[i]);
    }
    memset(n->ap_domain, 'd', sizeof(n->ap_domain) - 1);
    CHECK(comes_back(&settings_network_table, true));
    CHECK_EQ(len, NETWORK_LONGEST - 2 * (NET_POLICIES - FW_INTERFACES));   // three interfaces so far
}

TEST(what_is_newer_and_what_is_damage) {
    const settab_t *sys = &settings_system_table, *net = &settings_network_table;
    CHECK_EQ(one(sys, 200, "x", 1, true), SETTAB_NEWER);
    CHECK_EQ(one(sys, 200 | SETREC_TAG_OPTIONAL, "x", 1, true), SETTAB_OK);
    CHECK_EQ(one(sys, 9, "", 0, true), SETTAB_DAMAGED);                     // an empty host name
    CHECK_EQ(one(sys, 9, "a\0b", 3, true), SETTAB_DAMAGED);
    CHECK_EQ(one(sys, 9, "a_b!", 4, true), SETTAB_NEWER);
    CHECK_EQ(one(sys, 9, "a123456789012345678901234567890123", 33, true), SETTAB_NEWER);
    CHECK_EQ(one(sys, 9, "board", 5, true), SETTAB_OK);
    CHECK_EQ(one(sys, 5, "password", 8, true), SETTAB_DAMAGED);             // only unsealed
    CHECK_EQ(one(sys, 5, "password", 8, false), SETTAB_OK);
    CHECK_EQ(one(&settings_identity_table, 1, again, 32, false), SETTAB_DAMAGED);    // only sealed
    CHECK_EQ(one(sys, 14, "short", 5, true), SETTAB_DAMAGED);
    CHECK_EQ(one(sys, 12, "\x18", 1, true), SETTAB_NEWER);                  // a prefix alone
    CHECK_EQ(one(sys, 31, "\x31", 1, true), SETTAB_NEWER);                  // a clock's other half
    // A password's parts apart would open the console, or lock it for good.
    CHECK_EQ(one(&settings_identity_table, 2, "\x10\x27\0\0", 4, true), SETTAB_DAMAGED);
    CHECK_EQ(one(&settings_identity_table, 4, "0123456789abcdef0123456789abcdef", 32, true),
             SETTAB_DAMAGED);
    // A user nobody gave a next uid for, a key for nobody.
    CHECK_EQ(one(sys, 1, "\xe8\3bob", 5, true), SETTAB_NEWER);
    CHECK_EQ(one(sys, 4, "\1k\0\xe8\3", 5, true), SETTAB_NEWER);
    CHECK_EQ(one(sys, 4, "\1k\0\0\0", 5, true), SETTAB_OK);                 // root's
    CHECK_EQ(one(sys, 4, "\1k\0", 3, true), SETTAB_NEWER);                   // no user's
    CHECK_EQ(one(sys, 4, "\1k\0\0", 4, true), SETTAB_DAMAGED);
    CHECK_EQ(one(sys, 4, "\xffk\0\0\0", 5, true), SETTAB_DAMAGED);
    CHECK_EQ(one(sys, 6, "\4home", 5, true), SETTAB_OK);
    CHECK_EQ(one(sys, 6, "\5home", 5, true), SETTAB_DAMAGED);
    CHECK_EQ(one(sys, 6, "\4homeshort", 10, true), SETTAB_NEWER);           // no passphrase
    CHECK_EQ(one(sys, 3, "\xe8\3\0", 3, true), SETTAB_DAMAGED);

    static const uint8_t rule[12] = {FW_ALLOW, FW_TCP_PORT, 22, 0, 10, 0, 0, 0, 8, 0xff};
    uint8_t v[12];
    CHECK_EQ(one(net, 1, rule, 12, true), SETTAB_OK);
    CHECK_EQ(one(net, 1, rule, 11, true), SETTAB_DAMAGED);
    static const struct { uint8_t at, to; settab_result_t r; } changes[] = {
        {0, 3, SETTAB_NEWER}, {1, FW_WHATS, SETTAB_NEWER}, {9, FW_INTERFACES, SETTAB_NEWER},
        {2, 0, SETTAB_DAMAGED}, {8, 33, SETTAB_DAMAGED}, {7, 1, SETTAB_DAMAGED},
        {10, 1, SETTAB_NEWER}, {11, 1, SETTAB_NEWER}, {1, FW_SSH, SETTAB_NEWER},
        {3, 1, SETTAB_OK}};
    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
        memcpy(v, rule, 12);
        v[changes[i].at] = changes[i].to;
        CHECK_EQ(one(net, 1, v, 12, true), changes[i].r);
    }
    static const uint8_t icmp[12] = {FW_ALLOW, FW_ICMP_TYPE, 8, 0, 0, 0, 0, 0, 0, FW_ANY_INTERFACE};
    CHECK_EQ(one(net, 1, icmp, 12, true), SETTAB_OK);
    for (uint8_t what = 0; what < 2; what++) {
        memcpy(v, icmp, 12);
        v[1] = what ? FW_PROTOCOL : FW_ICMP_TYPE;
        v[3] = 1;                                   // there is no type or protocol 264: newer
        CHECK_EQ(one(net, 1, v, 12, true), SETTAB_NEWER);
    }
    CHECK_EQ(one(net, 2, "\0\1\1\0", 4, true), SETTAB_OK);
    CHECK_EQ(one(net, 2, "\0\1\0\0", 4, true), SETTAB_DAMAGED);
    CHECK_EQ(one(net, 2, "\2\1", 2, true), SETTAB_OK);
    CHECK_EQ(one(net, 2, "\3\1", 2, true), SETTAB_NEWER);
    CHECK_EQ(one(net, 2, "\0\1\1\0\0\0\0\0\0\0", 10, true), SETTAB_NEWER);  // five of four
    CHECK_EQ(one(net, 3, "\0\0\0\0\0\1\0\0\0\0", 10, true), SETTAB_OK);     // all into the tunnel
    CHECK_EQ(one(net, 3, "\0\0\0\0\0\1\1\0\0\0", 10, true), SETTAB_NEWER);
    CHECK_EQ(one(net, 3, "\0\0\0\0\0\1\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 20, true),
             SETTAB_DAMAGED);                                               // the same twice
    CHECK_EQ(one(net, 3, "\0\0\0\0\0\2\0\0\0\0", 10, true), SETTAB_NEWER);
    CHECK_EQ(one(net, 3, "\x0a\0\0\1\x08\1\0\0\0\0", 10, true), SETTAB_DAMAGED);
    CHECK_EQ(one(net, 13, "\x0a\0\0\0\x08", 5, true), SETTAB_OK);
    CHECK_EQ(one(net, 13, "\x0a\0\0\0\x21", 5, true), SETTAB_DAMAGED);
    CHECK_EQ(one(net, 14, "\xe0\0\0\1", 4, true), SETTAB_DAMAGED);
    CHECK_EQ(one(net, 14, "\1\1\1\1", 4, true), SETTAB_OK);
}

// Encode what is full, and give it one more element (ARRAY) or entry (LIST) than this firmware
// takes.
TEST(one_too_many) {
    for (size_t t = 1; t < TABLES; t++)
        for (size_t i = 0; i < tables[t]->count; i++) {
            const settab_field_t *f = &tables[t]->fields[i];
            static uint8_t many[256 * 12];
            if (f->kind == SETTAB_ARRAY) {
                memset(many, 0, sizeof(many));
                CHECK_EQ(one(tables[t], f->tag, many, (size_t)(f->max + 1) * f->size, true),
                         SETTAB_NEWER);
            } else if (f->kind == SETTAB_LIST) {
                memset(&a, 0, sizeof(a));
                fill_system(&a.system);
                CHECK(encode(tables[t], true));
                size_t n = f->put(&a, 0, many);
                CHECK(setrec_add(list, &len, sizeof(list), f->tag, many, n));
                uint16_t tag;
                CHECK_EQ(settab_decode(tables[t], list, len, true, &b, &tag), SETTAB_NEWER);
                CHECK_EQ(tag, f->tag);
                memset(many, 'x', sizeof(many));                // and one that is too long
                CHECK_EQ(one(tables[t], f->tag, many, f->longest + 1u, true), SETTAB_NEWER);
            }
        }
    uint16_t tag;
    len = 0;
    setrec_add(list, &len, sizeof(list), 5, "key", 3);
    setrec_add(list, &len, sizeof(list), 5, "key", 3);
    CHECK_EQ(settab_decode(&settings_identity_table, list, len, true, &b, &tag), SETTAB_NEWER);
}

// Nothing secret is taken from an unsealed record, or written to one.
TEST(secrets_are_sealed) {
    static const uint8_t v[SETTAB_ENTRY_MAX] = {1};
    for (size_t t = 0; t < TABLES; t++)
        for (size_t i = 0; i < tables[t]->count; i++) {
            const settab_field_t *f = &tables[t]->fields[i];
            size_t n = f->kind == SETTAB_LIST ? f->longest : f->size;
            if (f->flags & SETTAB_SECRET)
                CHECK_EQ(one(tables[t], f->tag, v, n, false), SETTAB_DAMAGED);
        }
    // Only the system record comes unsealed, an empty one of the others isn't taken either.
    for (size_t t = 0; t < TABLES; t++) {
        uint16_t tag;
        CHECK_EQ(settab_decode(tables[t], list, 0, false, &b, &tag),
                 t == 1 ? SETTAB_OK : SETTAB_DAMAGED);
    }
    CHECK_EQ(one(&settings_network_table, 4, "\1", 1, false), SETTAB_DAMAGED);
}

TEST(the_password_verifier) {
    static const uint32_t at[] = {CONFIG_CONSOLE_ITERATIONS_MIN - 1, CONFIG_CONSOLE_ITERATIONS_MIN,
                                  CONFIG_CONSOLE_ITERATIONS_MAX, CONFIG_CONSOLE_ITERATIONS_MAX + 1};
    for (unsigned i = 0; i < 4; i++) {
        memset(&a, 0, sizeof(a));
        a.identity.console_iterations = at[i];
        a.identity.console_salt[3] = a.identity.console_verifier[5] = 1;
        CHECK_EQ(comes_back(&settings_identity_table, true), i == 1 || i == 2);
    }
    for (unsigned i = 0; i < 256; i++) {            // the system clock's two halves
        uint8_t v = (uint8_t)i;
        unsigned place = i & 15, proven = i >> 4;
        CHECK_EQ(one(&settings_system_table, 31, &v, 1, true),
                 !i || (place >= 1 && place <= CONFIG_SYS_CLOCK_LAST && proven <= 2) ? SETTAB_OK
                                                                                    : SETTAB_NEWER);
    }
}

// A name that is refused today where names are typed loads: the list of such words may grow.
TEST(a_word_reserved_later) {
    static const char *const names[] = {"nobody", "ssh2", "cron"};
    for (unsigned i = 0; i < 3; i++) {
        memset(&a, 0, sizeof(a));
        user(&a.system, 0, names[i]);
        CHECK(config_check_username(names[i]) != NULL);
        CHECK(comes_back(&settings_system_table, true));
    }
    user(&a.system, 0, "root");
    CHECK(!comes_back(&settings_system_table, true));
    user(&a.system, 0, "ann");
    a.system.groups[0] = (config_group_t){.gid = CONFIG_UID_FIRST + 1, .name = "nobody"};
    a.system.group_count = 1;
    CHECK(comes_back(&settings_system_table, true));
    user(&a.system, 0, "Ann");
    CHECK(!comes_back(&settings_system_table, true));
}

TEST(lists_of_fields) {
    const settab_t *sys = &settings_system_table;
    uint16_t tag;
    // A field twice.
    len = 0;
    setrec_add(list, &len, sizeof(list), 9, "one", 3);
    setrec_add(list, &len, sizeof(list), 9, "two", 3);
    CHECK_EQ(settab_decode(sys, list, len, true, &b, &tag), SETTAB_DAMAGED);
    CHECK_EQ(tag, 9);
    // Something newer first doesn't hide damage after it.
    len = 0;
    setrec_add(list, &len, sizeof(list), 200, "x", 1);
    setrec_add(list, &len, sizeof(list), 8, "xx", 2);
    CHECK_EQ(settab_decode(sys, list, len, true, &b, &tag), SETTAB_DAMAGED);
    CHECK_EQ(tag, 8);
    CHECK_EQ(settab_decode(sys, list, len - 1, true, &b, &tag), SETTAB_DAMAGED);
    // One entry more than there is room for.
    len = 0;
    for (unsigned i = 0; i <= CONFIG_WIFI_NETS; i++) {
        CHECK_EQ(settab_decode(sys, list, len, true, &b, &tag), SETTAB_OK);
        CHECK_EQ(config_wifi_count(&b.system), i);
        setrec_add(list, &len, sizeof(list), 6, "\4home", 5);
    }
    CHECK_EQ(settab_decode(sys, list, len, true, &b, &tag), SETTAB_NEWER);
}

// What newer firmware added and marked as harmless stays through a load and a save here.
TEST(optional_fields_are_kept) {
    const settab_t *net = &settings_network_table;
    len = 0;
    setrec_add(list, &len, sizeof(list), 100 | SETREC_TAG_OPTIONAL, "kept", 4);
    setrec_add(list, &len, sizeof(list), 9, "\1\2", 2);
    setrec_add(list, &len, sizeof(list), 101 | SETREC_TAG_OPTIONAL, NULL, 0);
    CHECK_EQ(settab_decode(net, list, len, true, &a, NULL), SETTAB_OK);
    a.network.wg_port = 7;
    size_t n;
    memcpy(again, list, sizeof(list));
    n = len;
    CHECK(settab_replace(net, &a, again, sizeof(again), &n));
    static const uint8_t want[] = {9, 0, 2, 0, 7, 0, 100, 0x80, 4, 0, 'k', 'e', 'p', 't',
                                   101, 0x80, 0, 0};
    CHECK(n == sizeof(want) && !memcmp(again, want, n));
    a.network.wg_on = 1;                            // one field more than there is room for
    memset(again, 0xee, sizeof(again));
    memcpy(again, list, len);
    n = len;
    CHECK(!settab_replace(net, &a, again, sizeof(want), &n) && n == 0);
    for (size_t i = 0; i < sizeof(again); i++)
        CHECK(again[i] == (i < sizeof(want) ? 0 : 0xee));
}

// The bytes of its fields: the format, which never changes.
TEST(the_own_network_as_saved) {
    memset(&a, 0, sizeof(a));
    settings_network_t *n = &a.network;
    n->ap_on = 1;
    strcpy(n->ap_name, "sos");
    strcpy(n->ap_password, "12345678");
    n->ap_security = 1;
    n->ap_channel = 11;
    memcpy(n->ap_addr, "\xc0\xa8\4\1", 4);
    n->ap_prefix = 24;
    n->ap_join = 1;
    strcpy(n->ap_domain, "lan");
    CHECK(encode(&settings_network_table, true));
    static const uint8_t want[] = {15, 0x80, 1, 0, 1, 16, 0x80, 3, 0, 's', 'o', 's',
                                   17, 0x80, 8, 0, '1', '2', '3', '4', '5', '6', '7', '8',
                                   18, 0x80, 1, 0, 1, 19, 0x80, 1, 0, 11,
                                   20, 0x80, 4, 0, 192, 168, 4, 1, 21, 0x80, 1, 0, 24, 22, 0x80, 1, 0, 1,
                                   23, 0x80, 3, 0, 'l', 'a', 'n'};
    CHECK(len == sizeof(want) && !memcmp(list, want, len));
    CHECK_EQ(one(&settings_network_table, 18 | SETREC_TAG_OPTIONAL, "\3", 1, true), SETTAB_OK);
    CHECK_EQ(one(&settings_network_table, 18 | SETREC_TAG_OPTIONAL, "\4", 1, true), SETTAB_NEWER);
}

// The board's own network: firmware from before it reads the rest of the record, and keeps it.
TEST(the_own_network_and_older_firmware) {
    const settab_t *net = &settings_network_table;
    settab_t older = *net;
    older.count = 14;
    memset(&a, 0, sizeof(a));
    a.network.wg_port = 7;
    a.network.ap_on = 1;
    strcpy(a.network.ap_name, "sos");
    strcpy(a.network.ap_password, "a passphrase");
    CHECK(encode(net, true));
    CHECK_EQ(settab_decode(&older, list, len, true, &b, NULL), SETTAB_OK);
    CHECK(b.network.wg_port == 7 && !b.network.ap_on && !b.network.ap_name[0]);
    b.network.wg_port = 8;
    CHECK(settab_replace(&older, &b, list, sizeof(list), &len));
    CHECK_EQ(settab_decode(net, list, len, true, &b, NULL), SETTAB_OK);
    CHECK(b.network.wg_port == 8 && b.network.ap_on && !strcmp(b.network.ap_password, "a passphrase"));
}

// One that this firmware knows is written from the struct, not kept beside it.
TEST(a_known_optional_field) {
    static const settab_field_t field = {.tag = 1 | SETREC_TAG_OPTIONAL, .kind = SETTAB_U8, .size = 1,
                                         .max = 9};
    static const settab_t t = {9, "small", &field, 1, 1, NULL, false};
    uint8_t rec = 3;
    uint16_t tag;
    len = 0;
    setrec_add(list, &len, sizeof(list), 1 | SETREC_TAG_OPTIONAL, "\2", 1);
    CHECK(settab_replace(&t, &rec, list, sizeof(list), &len) && len == 5);
    rec = 0;
    CHECK_EQ(settab_decode(&t, list, len, true, &rec, &tag), SETTAB_OK);
    CHECK_EQ(rec, 3);
}

// The Wi-Fi chip's tries of a frame came after the format was fixed, marked as one older firmware
// may ignore. Older firmware is this table without that row and the ones after it (the networks'
// keys and WPA3 marks and the MAC address, which have their own tests below).
static void no_keys(sos_config_t *c) {
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        memset(c->wifi[i].psk, 0, sizeof(c->wifi[i].psk));
        memset(c->wifi[i].psk_check, 0, sizeof(c->wifi[i].psk_check));
        c->wifi[i].wpa3 = 0;
    }
}

TEST(the_wifi_retries_and_older_firmware) {
    const settab_t *sys = &settings_system_table;
    const settab_field_t *last = &sys->fields[35];
    CHECK_EQ(last->tag, 36 | SETREC_TAG_OPTIONAL);
    CHECK_EQ(last->offset, offsetof(sos_config_t, wifi_retries));
    settab_t older = *sys;
    older.count = 35;
    uint16_t tag;

    // Its bytes.
    memset(&a, 0, sizeof(a));
    a.system.wifi_retries = 15;
    CHECK(encode(sys, true));
    static const uint8_t want[] = {36, 0x80, 1, 0, 15};
    CHECK(len == sizeof(want) && !memcmp(list, want, len));

    // A record with every setting and the tries: older firmware loads all but the tries,
    memset(&a, 0, sizeof(a));
    fill_system(&a.system);
    no_keys(&a.system);
    memset(a.system.wifi_mac, 0, sizeof(a.system.wifi_mac));
    a.system.code_flash_off = 0;
    CHECK(encode(sys, true));
    CHECK_EQ(settab_decode(&older, list, len, true, &b, &tag), SETTAB_OK);
    CHECK_EQ(b.system.wifi_retries, 0);
    b.system.wifi_retries = a.system.wifi_retries;
    CHECK(!memcmp(&a, &b, sys->size));
    // and keeps them when it saves a change of its own, which this firmware then loads with them.
    b.system.wifi_retries = 0;
    b.system.wifi_powersave = 0;
    memcpy(again, list, len);
    size_t n = len;
    CHECK(settab_replace(&older, &b, again, sizeof(again), &n));
    CHECK_EQ(n, len - 5);                           // the power saving it turned off: 5 bytes less
    CHECK_EQ(settab_decode(sys, again, n, true, &b, &tag), SETTAB_OK);
    a.system.wifi_powersave = 0;
    CHECK(!memcmp(&a, &b, sys->size));
    CHECK_EQ(b.system.wifi_retries, CONFIG_WIFI_RETRIES_MAX);

    // A record older firmware wrote, without them: this firmware loads it, and uses the default.
    a.system.wifi_retries = 0;
    CHECK(settab_encode(&older, &a, true, list, sizeof(list), &len));
    CHECK_EQ(settab_decode(sys, list, len, true, &b, &tag), SETTAB_OK);
    CHECK(!memcmp(&a, &b, sys->size));
    CHECK_EQ(config_wifi_retries(&b.system), CONFIG_WIFI_RETRIES_DEFAULT);

    // Without the mark, older firmware would take the whole record for a newer one.
    CHECK_EQ(one(&older, 36, "\x0f", 1, true), SETTAB_NEWER);
    CHECK_EQ(one(&older, 36 | SETREC_TAG_OPTIONAL, "\x0f", 1, true), SETTAB_OK);
    // More tries than the chip takes: this firmware doesn't guess.
    CHECK_EQ(one(sys, 36 | SETREC_TAG_OPTIONAL, "\x21", 1, true), SETTAB_NEWER);
    CHECK_EQ(one(sys, 36 | SETREC_TAG_OPTIONAL, "\x20", 1, true), SETTAB_OK);
}

static void net(sos_config_t *c, unsigned i, const char *ssid, const char *password, uint8_t key) {
    memset(&c->wifi[i], 0, sizeof(c->wifi[i]));
    strcpy(c->wifi[i].ssid, ssid);
    strcpy(c->wifi[i].password, password);
    if (key) {
        memset(c->wifi[i].psk, key, sizeof(c->wifi[i].psk));
        memset(c->wifi[i].psk_check, key + 1, sizeof(c->wifi[i].psk_check));
    }
}

static bool has_key(const sos_config_t *c, unsigned i, uint8_t key) {
    config_wifi_net_t want;
    memset(&want, 0, sizeof(want));
    if (key) {
        memset(want.psk, key, sizeof(want.psk));
        memset(want.psk_check, key + 1, sizeof(want.psk_check));
    }
    return !memcmp(c->wifi[i].psk, want.psk, sizeof(want.psk)) &&
           !memcmp(c->wifi[i].psk_check, want.psk_check, sizeof(want.psk_check));
}

// A key entry by hand: the name's length, the name, 32 bytes of key, 8 of check value.
static size_t key_entry(uint8_t *v, const char *ssid, uint8_t key) {
    size_t name = strlen(ssid);
    v[0] = (uint8_t)name;
    memcpy(v + 1, ssid, name);
    memset(v + 1 + name, key, CONFIG_WIFI_PSK_LEN);
    memset(v + 1 + name + CONFIG_WIFI_PSK_LEN, key + 1, CONFIG_WIFI_PSK_CHECK_LEN);
    return 1 + name + CONFIG_WIFI_PSK_LEN + CONFIG_WIFI_PSK_CHECK_LEN;
}

// The networks' keys came after the format was fixed too: a list of its own that older firmware
// may ignore, each entry under its network's name. Older firmware is this table without that
// row, its last: the field added after this one moves the test's `older` on, and until then it
// fails here.
TEST(the_wifi_keys_and_older_firmware) {
    const settab_t *sys = &settings_system_table;
    const settab_field_t *last = &sys->fields[36];
    CHECK_EQ(last->tag, 37 | SETREC_TAG_OPTIONAL);
    CHECK_EQ(last->flags, SETTAB_SECRET | SETTAB_KEY);
    settab_t older = *sys;
    older.count = 36;
    uint16_t tag;
    uint8_t v[SETTAB_ENTRY_MAX];

    // Its bytes, behind the network's.
    memset(&a, 0, sizeof(a));
    net(&a.system, 0, "net", "12345678", 0x11);
    CHECK(encode(sys, true));
    uint8_t want[4 + 12 + 4 + 44] = {6, 0, 12, 0, 3, 'n', 'e', 't', '1', '2', '3', '4', '5', '6',
                                     '7', '8', 37, 0x80, 44, 0, 3, 'n', 'e', 't'};
    memset(want + 24, 0x11, 32);
    memset(want + 56, 0x12, 8);
    CHECK(len == sizeof(want) && !memcmp(list, want, len));
    CHECK_EQ(settab_decode(sys, list, len, true, &b, &tag), SETTAB_OK);
    CHECK(!memcmp(&a, &b, sys->size));
    // Never in what provisioning writes or reads.
    CHECK(encode(sys, false));
    CHECK_EQ(len, 4 + 12);
    CHECK_EQ(one(sys, 37 | SETREC_TAG_OPTIONAL, v, key_entry(v, "net", 0x11), false),
             SETTAB_DAMAGED);

    // Three networks, two with a key, one open: older firmware loads them without the keys,
    memset(&a, 0, sizeof(a));
    net(&a.system, 0, "one", "passphrase 1", 0x21);
    net(&a.system, 1, "open", "", 0);
    net(&a.system, 2, "three", "passphrase 3", 0x23);
    CHECK(encode(sys, true));
    CHECK_EQ(settab_decode(&older, list, len, true, &b, &tag), SETTAB_OK);
    CHECK(has_key(&b.system, 0, 0) && has_key(&b.system, 2, 0));
    CHECK(!strcmp(b.system.wifi[2].password, "passphrase 3"));
    // and keeps them while it prefers the third and removes the first, by which the list it
    // saves has the keys in another order than the networks, and one key too many.
    CHECK(config_wifi_prefer(&b.system, 2) && config_wifi_remove(&b.system, 1));
    memcpy(again, list, len);
    size_t n = len;
    CHECK(settab_replace(&older, &b, again, sizeof(again), &n));
    CHECK_EQ(n, len - 4 - (1 + 3 + 12));
    // This firmware gives each network that is still there its key, and leaves the other out,
    CHECK_EQ(settab_decode(sys, again, n, true, &b, &tag), SETTAB_OK);
    CHECK_EQ(config_wifi_count(&b.system), 2);
    CHECK(!strcmp(b.system.wifi[0].ssid, "three") && has_key(&b.system, 0, 0x23));
    CHECK(!strcmp(b.system.wifi[1].ssid, "open") && has_key(&b.system, 1, 0));
    // for good with its own next save.
    CHECK(settab_replace(sys, &b, again, sizeof(again), &n));
    CHECK_EQ(n, 4 + (1 + 5 + 12) + 4 + (1 + 4) + 4 + (1 + 5 + 40));

    // A passphrase changed by older firmware: the key stays with the name. That it is no longer
    // the passphrase's is for its check value to say (tests/test_wifi_psk.c).
    memset(&a, 0, sizeof(a));
    net(&a.system, 0, "one", "passphrase 1", 0x21);
    CHECK(encode(sys, true));
    CHECK_EQ(settab_decode(&older, list, len, true, &b, &tag), SETTAB_OK);
    CHECK(!config_wifi_set_first(&b.system, "one", "another one"));
    n = len;
    CHECK(settab_replace(&older, &b, list, sizeof(list), &n));
    CHECK_EQ(settab_decode(sys, list, n, true, &b, &tag), SETTAB_OK);
    CHECK(!strcmp(b.system.wifi[0].password, "another one") && has_key(&b.system, 0, 0x21));

    // Entries no firmware writes. For an open network, a second one for a network, a key of
    // zeros: left out. Before its network: left out as well, a key's place is behind.
    memset(&a, 0, sizeof(a));
    net(&a.system, 0, "one", "passphrase 1", 0);
    net(&a.system, 1, "open", "", 0);
    CHECK(encode(sys, true));
    n = len;
    CHECK(setrec_add(list, &n, sizeof(list), 37 | SETREC_TAG_OPTIONAL, v, key_entry(v, "open", 0x31)));
    CHECK(setrec_add(list, &n, sizeof(list), 37 | SETREC_TAG_OPTIONAL, v, key_entry(v, "one", 0x32)));
    CHECK(setrec_add(list, &n, sizeof(list), 37 | SETREC_TAG_OPTIONAL, v, key_entry(v, "one", 0x33)));
    CHECK_EQ(settab_decode(sys, list, n, true, &b, &tag), SETTAB_OK);
    CHECK(has_key(&b.system, 0, 0x32) && has_key(&b.system, 1, 0));
    n = len;
    size_t zeros = key_entry(v, "one", 0x34);
    memset(v + 4, 0, CONFIG_WIFI_PSK_LEN);
    CHECK(setrec_add(list, &n, sizeof(list), 37 | SETREC_TAG_OPTIONAL, v, zeros));
    CHECK_EQ(settab_decode(sys, list, n, true, &b, &tag), SETTAB_OK);
    CHECK(has_key(&b.system, 0, 0));
    n = 0;
    CHECK(setrec_add(again, &n, sizeof(again), 37 | SETREC_TAG_OPTIONAL, v, key_entry(v, "one", 0x35)));
    memcpy(again + n, list, len);
    CHECK_EQ(settab_decode(sys, again, n + len, true, &b, &tag), SETTAB_OK);
    CHECK(has_key(&b.system, 0, 0));
    // Malformed is damage: no name, a NUL in it, a name too long, a length that isn't the
    // name's and 40 more.
    n = key_entry(v, "one", 0x36);
    CHECK_EQ(one(sys, 37 | SETREC_TAG_OPTIONAL, v, n, true), SETTAB_OK);
    CHECK_EQ(one(sys, 37 | SETREC_TAG_OPTIONAL, v, n - 1, true), SETTAB_DAMAGED);
    CHECK_EQ(one(sys, 37 | SETREC_TAG_OPTIONAL, v, n + 1, true), SETTAB_DAMAGED);
    v[2] = 0;
    CHECK_EQ(one(sys, 37 | SETREC_TAG_OPTIONAL, v, n, true), SETTAB_DAMAGED);
    v[0] = 0;
    CHECK_EQ(one(sys, 37 | SETREC_TAG_OPTIONAL, v, 41, true), SETTAB_DAMAGED);
    memset(v, 'n', sizeof(v));
    v[0] = CONFIG_SSID_MAX + 1;
    CHECK_EQ(one(sys, 37 | SETREC_TAG_OPTIONAL, v, 1 + CONFIG_SSID_MAX + 40, true), SETTAB_DAMAGED);
    v[0] = CONFIG_SSID_MAX;
    CHECK_EQ(one(sys, 37 | SETREC_TAG_OPTIONAL, v, 1 + CONFIG_SSID_MAX + 40, true), SETTAB_OK);
}

// The MAC address, which older firmware may ignore too.
TEST(the_wifi_mac_and_older_firmware) {
    const settab_t *sys = &settings_system_table;
    const uint16_t mac_tag = 38 | SETREC_TAG_OPTIONAL;
    CHECK_EQ(sys->fields[37].tag, mac_tag);
    CHECK_EQ(sys->fields[37].offset, offsetof(sos_config_t, wifi_mac));
    settab_t older = *sys;
    older.count = 37;
    uint16_t tag;

    memset(&a, 0, sizeof(a));
    memcpy(a.system.wifi_mac, "\x02\0\x5e\x10\x20\x30", CONFIG_MAC_LEN);
    CHECK(encode(sys, true));
    static const uint8_t want[] = {38, 0x80, 6, 0, 2, 0, 0x5e, 0x10, 0x20, 0x30};
    CHECK(len == sizeof(want) && !memcmp(list, want, len));
    CHECK(comes_back(sys, true));

    // Older firmware loads the rest, and keeps the address through a save of its own.
    CHECK_EQ(settab_decode(&older, list, len, true, &b, &tag), SETTAB_OK);
    b.system.wifi_powersave = 1;
    memcpy(again, list, len);
    size_t n = len;
    CHECK(settab_replace(&older, &b, again, sizeof(again), &n));
    CHECK_EQ(settab_decode(sys, again, n, true, &b, &tag), SETTAB_OK);
    CHECK_EQ(b.system.wifi_powersave, 1);
    CHECK(!memcmp(a.system.wifi_mac, b.system.wifi_mac, CONFIG_MAC_LEN));

    CHECK_EQ(one(sys, mac_tag, "\3\0\0\0\0\1", 6, true), SETTAB_NEWER);      // multicast
    CHECK_EQ(one(sys, mac_tag, "\2\0\0\0\0", 5, true), SETTAB_DAMAGED);
}

// Code in flash, off: one byte more, and none if it is on. Older firmware may ignore it, and keeps it.
TEST(the_code_switch_and_older_firmware) {
    const settab_t *sys = &settings_system_table;
    settab_t older = *sys;
    CHECK_EQ(sys->fields[--older.count].tag, 40 | SETREC_TAG_OPTIONAL);
    uint16_t tag;
    memset(&a, 0, sizeof(a));
    CHECK(encode(sys, true) && !len);
    a.system.code_flash_off = 1;
    CHECK(encode(sys, true));
    static const uint8_t want[] = {40, 0x80, 1, 0, 1};
    CHECK(len == sizeof(want) && !memcmp(list, want, len));
    CHECK(comes_back(sys, true));
    CHECK_EQ(settab_decode(&older, list, len, true, &b, &tag), SETTAB_OK);
    CHECK(!b.system.code_flash_off);
    b.system.wifi_powersave = 1;
    size_t n = len;
    CHECK(settab_replace(&older, &b, list, sizeof(list), &n));
    CHECK_EQ(settab_decode(sys, list, n, true, &b, &tag), SETTAB_OK);
    CHECK(b.system.code_flash_off == 1 && b.system.wifi_powersave == 1);
    CHECK_EQ(one(sys, 40 | SETREC_TAG_OPTIONAL, "\2", 1, true), SETTAB_NEWER);
}

// The networks joined with WPA3, by name; older firmware may ignore them.
TEST(the_wpa3_marks_and_older_firmware) {
    const settab_t *sys = &settings_system_table;
    const uint16_t t = 39 | SETREC_TAG_OPTIONAL;
    CHECK_EQ(sys->fields[sys->count - 2].tag, t);
    settab_t older = *sys;
    older.count -= 2;
    uint16_t tag;

    memset(&a, 0, sizeof(a));
    net(&a.system, 0, "net", "12345678", 0);
    a.system.wifi[0].wpa3 = 1;
    CHECK(encode(sys, true));
    static const uint8_t want[] = {6, 0, 12, 0, 3, 'n', 'e', 't', '1', '2', '3', '4', '5', '6', '7', '8',
                                   39, 0x80, 3, 0, 'n', 'e', 't'};
    CHECK(len == sizeof(want) && !memcmp(list, want, len));
    CHECK(comes_back(sys, true));

    // Three networks, two marked. Older firmware loads them without, and keeps the marks while it moves
    // one and removes another; then the one that is left has its own, and no other network has one.
    memset(&a, 0, sizeof(a));
    net(&a.system, 0, "one", "passphrase 1", 0);
    net(&a.system, 1, "two", "passphrase 2", 0x22);
    net(&a.system, 2, "three", "passphrase 3", 0);
    a.system.wifi[0].wpa3 = a.system.wifi[2].wpa3 = 1;
    CHECK(comes_back(sys, true));
    CHECK_EQ(settab_decode(&older, list, len, true, &b, &tag), SETTAB_OK);
    CHECK(!b.system.wifi[0].wpa3 && !b.system.wifi[2].wpa3);
    CHECK(config_wifi_prefer(&b.system, 2) && config_wifi_remove(&b.system, 1));
    size_t n = len;
    CHECK(settab_replace(&older, &b, list, sizeof(list), &n));
    CHECK_EQ(settab_decode(sys, list, n, true, &b, &tag), SETTAB_OK);
    CHECK(!strcmp(b.system.wifi[0].ssid, "three") && b.system.wifi[0].wpa3 == 1);
    CHECK(!strcmp(b.system.wifi[1].ssid, "two") && !b.system.wifi[1].wpa3 && has_key(&b.system, 1, 0x22));

    // Not for an open network; no name or a NUL in it is damage, one too long is not from this firmware.
    memset(&a, 0, sizeof(a));
    net(&a.system, 0, "open", "", 0);
    CHECK(encode(sys, true));
    n = len;
    CHECK(setrec_add(list, &n, sizeof(list), t, (const uint8_t *)"open", 4));
    CHECK_EQ(settab_decode(sys, list, n, true, &b, &tag), SETTAB_OK);
    CHECK(!b.system.wifi[0].wpa3);
    CHECK_EQ(one(sys, t, "", 0, true), SETTAB_DAMAGED);
    CHECK_EQ(one(sys, t, "a\0b", 3, true), SETTAB_DAMAGED);
    CHECK_EQ(one(sys, t, "0123456789012345678901234567890123", 33, true), SETTAB_NEWER);
    CHECK_EQ(one(sys, t, "0123456789012345678901234567890123", 32, true), SETTAB_OK);
}

// The bytes are the format: a change of a number or a length here breaks every board.
TEST(the_format_is_fixed) {
    memset(&a, 0, sizeof(a));
    user(&a.system, 0, "ann");
    a.system.next_uid = 1001;
    memcpy(a.system.wifi[0].ssid, "net", 3);
    memcpy(a.system.wifi[0].password, "12345678", 8);
    a.system.temp_offset = -2;
    CHECK(encode(&settings_system_table, true));
    static const uint8_t want[] = {1, 0, 5, 0, 0xe8, 3, 'a', 'n', 'n', 2, 0, 2, 0, 0xe9, 3,
                                   6, 0, 12, 0, 3, 'n', 'e', 't', '1', '2', '3', '4', '5', '6', '7',
                                   '8', 35, 0, 2, 0, 0xfe, 0xff};
    CHECK(len == sizeof(want) && !memcmp(list, want, len));
}

TEST_MAIN(RUN(the_tables_are_well_formed); RUN(defaults_are_an_empty_list);
          RUN(numbers_at_their_bounds); RUN(everything_at_its_longest);
          RUN(what_is_newer_and_what_is_damage); RUN(one_too_many);
          RUN(secrets_are_sealed); RUN(the_password_verifier); RUN(a_word_reserved_later);
          RUN(lists_of_fields);
          RUN(optional_fields_are_kept); RUN(the_own_network_as_saved);
          RUN(the_own_network_and_older_firmware); RUN(a_known_optional_field);
          RUN(the_wifi_retries_and_older_firmware); RUN(the_wifi_keys_and_older_firmware);
          RUN(the_wifi_mac_and_older_firmware); RUN(the_wpa3_marks_and_older_firmware);
          RUN(the_code_switch_and_older_firmware);
          RUN(the_format_is_fixed);)
