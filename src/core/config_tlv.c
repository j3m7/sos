// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The schema 11 payload: the configuration as a list of fields, each `tag (u16) | length (u16)
// | value`, little-endian (docs/design/config-format.md §4, option C; the tag numbers are part
// of the format and listed there). config.c seals and checks the record around it.
//
// A tag's top two bits say where the field may be stored, so the plain/sealed rules are part of
// the format: CONFIG_TAG_SECRET only in a sealed record, CONFIG_TAG_PROVISION only in a plain
// one. A field of the wrong kind is dropped on load and never written. Fields this firmware has
// no entry for are carried (sos_config_t.carry) under the same rules.

#include <string.h>

#include "core/config_priv.h"

#define F(field) offsetof(sos_config_t, field), sizeof(((sos_config_t *)0)->field)

const config_tlv_field_t config_tlv_fields[] = {
    // The first network keeps its own two tags and the others are tag 19 (as in schema 11), so
    // schema 11 readers still read the list: wifi[0] here, wifi[1..4] there.
    {1, CONFIG_TLV_STR, 0, F(wifi[0].ssid)},
    {2, CONFIG_TLV_STR, 0, F(wifi[0].password)},
    {3, CONFIG_TLV_STR, 0, F(hostname)},
    {4, CONFIG_TLV_RETIRED, 0, 0, 0},               // the SSH user name, retired in schema 12
    {5, CONFIG_TLV_OLD_KEY, 0, 0, 0},               // a trusted key before users (schema 13): dropped
    {6, CONFIG_TLV_U16, 0, F(ntp_sync_hours)},
    {7, CONFIG_TLV_STR, 0, F(ntp_server)},
    {8, CONFIG_TLV_BYTES, CONFIG_TLV_KM_NO, F(certs_hash)},
    {9, CONFIG_TLV_U8, 0, F(wifi_powersave)},
    {10, CONFIG_TLV_I8, 0, F(rtc_offset)},
    {11, CONFIG_TLV_STR, 0, F(wifi_country)},
    {12 | CONFIG_TAG_SECRET, CONFIG_TLV_BYTES, CONFIG_TLV_KM_YES, F(owner_secret)},
    {13 | CONFIG_TAG_SECRET, CONFIG_TLV_U32, 0, F(console_iterations)},
    {14 | CONFIG_TAG_SECRET, CONFIG_TLV_BYTES, CONFIG_TLV_KM_NO, F(console_salt)},
    {15 | CONFIG_TAG_SECRET, CONFIG_TLV_BYTES, CONFIG_TLV_KM_YES, F(console_verifier)},
    {16 | CONFIG_TAG_PROVISION, CONFIG_TLV_STR, 0, F(console_password)},
    {17, CONFIG_TLV_U8, 0, F(glitch_detector)},
    {18, CONFIG_TLV_I16, 0, F(temp_offset)},
    {19, CONFIG_TLV_NET, 0, F(wifi)},
    {20, CONFIG_TLV_U16, 0, F(log_rotate_days)},
    {21, CONFIG_TLV_U16, 0, F(log_rotate_minute)},
    {22, CONFIG_TLV_STR, 0, F(tz_name)},
    {23, CONFIG_TLV_STR, 0, F(tz_rule)},
    {24, CONFIG_TLV_U8, 0, F(sd_card_detect)},          // #191
    {25, CONFIG_TLV_BYTES, CONFIG_TLV_KM_NO, F(dns_servers)},   // #610
    {26, CONFIG_TLV_BYTES, CONFIG_TLV_KM_NO, F(ip_addr)},
    {27, CONFIG_TLV_U8, 0, F(ip_prefix)},
    {28, CONFIG_TLV_BYTES, CONFIG_TLV_KM_NO, F(ip_gateway)},
    {29, CONFIG_TLV_U8, 0, F(cron_off)},                 // #673
    {30, CONFIG_TLV_U8, 0, F(ext4_group_mode)},          // #1324
    {31, CONFIG_TLV_U16, 0, F(ext4_group_kb)},
    {32, CONFIG_TLV_U16, 0, F(ext4_group_ms)},
    {33, CONFIG_TLV_U8, 0, F(ext4_group_blocks)},
    // Users and the keys listed for them (schema 13, docs/design/users.md §4.3).
    {34, CONFIG_TLV_USER, 0, F(users)},
    {35, CONFIG_TLV_U16, 0, F(next_uid)},
    {36, CONFIG_TLV_KEY, 0, F(keys)},
    // Groups (docs/design/groups.md §4): added without a schema bump, older readers carry it.
    {37, CONFIG_TLV_GROUP, 0, F(groups)},
    {38, CONFIG_TLV_RETIRED, 0, 0, 0},              // test images of 2026-12-23: docs/design/httpd.md §8
    {39, CONFIG_TLV_U16, 0, F(sd_clock)},                // docs/design/clocks.md §8
    {40, CONFIG_TLV_U8, 0, F(sys_clock)},
    {41, CONFIG_TLV_U8, 0, F(psram_clock)},
    {42, CONFIG_TLV_U8, 0, F(wifi_clock)},
};
const size_t config_tlv_field_count = sizeof(config_tlv_fields) / sizeof(config_tlv_fields[0]);
_Static_assert(sizeof(config_tlv_fields) / sizeof(config_tlv_fields[0]) <= 64,
               "the decoder's seen-mask has 64 bits");

// Value bytes of one list entry at most: a key (blob length, blob, comment length, comment, its
// uids), a user (uid, name), a group (gid, name length, name, its members' uids), a network (SSID
// length, SSID, passphrase).
#define KEY_VALUE_MAX (1 + CONFIG_KEY_BLOB_MAX + 1 + CONFIG_KEY_COMMENT_MAX + \
                       2 * CONFIG_KEY_USERS_MAX)
#define USER_VALUE_MAX (2 + CONFIG_USER_NAME_MAX)
#define GROUP_VALUE_MAX (2 + 1 + CONFIG_GROUP_NAME_MAX + 2 * CONFIG_GROUP_MEMBERS_MAX)
#define NET_VALUE_MAX (1 + CONFIG_SSID_MAX + CONFIG_PASSWORD_MAX)

// May a field with this tag be stored in a record of this kind?
static bool allowed(uint16_t tag, bool sealed) {
    if (tag & CONFIG_TAG_SECRET)
        return sealed;
    if (tag & CONFIG_TAG_PROVISION)
        return !sealed;
    return true;
}

static const config_tlv_field_t *field_by_id(uint16_t tag) {
    for (size_t i = 0; i < config_tlv_field_count; i++)
        if (CONFIG_TAG_ID(config_tlv_fields[i].tag) == CONFIG_TAG_ID(tag))
            return &config_tlv_fields[i];
    return NULL;
}

static uint32_t get_le(const uint8_t *p, size_t n) {
    uint32_t v = 0;
    for (size_t i = n; i-- > 0;)
        v = v << 8 | p[i];
    return v;
}

static size_t int_size(uint8_t kind) {
    switch (kind) {
    case CONFIG_TLV_U8:
    case CONFIG_TLV_I8:  return 1;
    case CONFIG_TLV_U16:
    case CONFIG_TLV_I16: return 2;
    case CONFIG_TLV_U32: return 4;
    default:             return 0;
    }
}

size_t config_tlv_worst_case(void) {
    size_t n = 0;
    for (size_t i = 0; i < config_tlv_field_count; i++) {
        const config_tlv_field_t *f = &config_tlv_fields[i];
        switch (f->kind) {
        case CONFIG_TLV_STR:   n += 4 + f->size - 1u; break;
        case CONFIG_TLV_BYTES: n += 4 + (size_t)f->size; break;
        case CONFIG_TLV_KEY:   n += CONFIG_MAX_KEYS * (4 + KEY_VALUE_MAX); break;
        case CONFIG_TLV_USER:  n += CONFIG_MAX_USERS * (4 + USER_VALUE_MAX); break;
        case CONFIG_TLV_GROUP: n += CONFIG_MAX_GROUPS * (4 + GROUP_VALUE_MAX); break;
        case CONFIG_TLV_NET:   n += CONFIG_WIFI_EXTRA * (4 + NET_VALUE_MAX); break;
        case CONFIG_TLV_RETIRED:
        case CONFIG_TLV_OLD_KEY: break;             // never written
        default:               n += 4 + int_size(f->kind); break;
        }
    }
    return n + CONFIG_CARRY_MAX;
}

// --- decoding -----------------------------------------------------------------------------------

static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)get_le(p, 2);
}

int config_tlv_decode(const uint8_t *p, size_t len, bool sealed, sos_config_t *c,
                      unsigned *repaired, config_dropped_t *dropped) {
    config_dropped_t none = {0};
    if (!dropped)
        dropped = &none;
    uint8_t *base = (uint8_t *)c;
    uint64_t seen = 0;
    size_t at = 0;
    while (at < len) {
        if (len - at < 4)
            return CONFIG_TLV_BAD;
        uint16_t tag = (uint16_t)get_le(p + at, 2);
        size_t l = get_le(p + at + 2, 2);
        const uint8_t *v = p + at + 4;
        if (l > len - at - 4)
            return CONFIG_TLV_BAD;
        at += 4 + l;
        const config_tlv_field_t *f = field_by_id(tag);
        if (!f) {
            // Newer firmware's field: carried as it is, unless this kind of record may not
            // hold it.
            if (!allowed(tag, sealed))
                continue;
            if (c->carry_len + 4 + l > CONFIG_CARRY_MAX)
                return CONFIG_TLV_NO_ROOM;
            memcpy(c->carry + c->carry_len, v - 4, 4 + l);
            c->carry_len = (uint16_t)(c->carry_len + 4 + l);
            continue;
        }
        if (f->tag != tag)
            return CONFIG_TLV_BAD;          // a known field under other flags
        size_t idx = (size_t)(f - config_tlv_fields);
        bool list = f->kind == CONFIG_TLV_KEY || f->kind == CONFIG_TLV_NET ||
                    f->kind == CONFIG_TLV_USER || f->kind == CONFIG_TLV_GROUP ||
                    f->kind == CONFIG_TLV_OLD_KEY;
        if (!list) {
            if (seen & (1ull << idx))
                return CONFIG_TLV_BAD;      // twice: which one?
            seen |= 1ull << idx;
        }
        if (f->kind == CONFIG_TLV_OLD_KEY && allowed(tag, sealed)) {
            // A key from before users: nothing says whom it was for, so it goes (§4.4). As many
            // as a record could hold; more is a malformed list, as it was.
            if (++dropped->old_keys > CONFIG_MAX_KEYS)
                return CONFIG_TLV_BAD;
            continue;
        }
        if (!allowed(tag, sealed) || f->kind == CONFIG_TLV_RETIRED)
            continue;                       // dropped: never held here, or no longer used
        uint8_t *dst = base + f->offset;
        switch (f->kind) {
        case CONFIG_TLV_STR:
            if (l > f->size - 1u || memchr(v, 0, l))
                *repaired |= CONFIG_REPAIRED_FIELDS;
            else
                memcpy(dst, v, l);          // the rest of the field stays zero: terminated
            break;
        case CONFIG_TLV_BYTES:
            if (l != f->size)
                *repaired |= CONFIG_REPAIRED_FIELDS;
            else
                memcpy(dst, v, l);
            break;
        case CONFIG_TLV_USER: {
            if (c->user_count >= CONFIG_MAX_USERS)
                return CONFIG_TLV_BAD;
            // uid (u16), then the name: 1 to 16 bytes, no NUL. Whether the name and the uid are
            // allowed is for config.c (users_repair), which sees them all.
            if (l < 3 || l > USER_VALUE_MAX || memchr(v + 2, 0, l - 2)) {
                *repaired |= CONFIG_REPAIRED_FIELDS;
                dropped->bad_users++;
                break;
            }
            config_user_t *u = &c->users[c->user_count++];
            u->uid = get_u16(v);
            memcpy(u->name, v + 2, l - 2);
            break;
        }
        case CONFIG_TLV_GROUP: {
            if (c->group_count >= CONFIG_MAX_GROUPS)
                return CONFIG_TLV_BAD;
            // gid (u16), the name's length (u8, 1..12), the name, then the members' uids (u16
            // each, up to 7). Whether the name, the gid and the members are allowed is for config.c
            // (groups_repair), which sees users and groups together.
            size_t nl = l >= 3 ? v[2] : 0;
            size_t rest = l >= 3 + nl ? l - 3 - nl : 1;
            if (nl < 1 || nl > CONFIG_GROUP_NAME_MAX || rest % 2 ||
                rest / 2 > CONFIG_GROUP_MEMBERS_MAX || memchr(v + 3, 0, nl)) {
                *repaired |= CONFIG_REPAIRED_FIELDS;
                dropped->bad_groups++;
                break;
            }
            config_group_t *g = &c->groups[c->group_count++];
            g->gid = get_u16(v);
            memcpy(g->name, v + 3, nl);
            g->member_count = (uint8_t)(rest / 2);
            for (unsigned i = 0; i < g->member_count; i++)
                g->members[i] = get_u16(v + 3 + nl + 2 * i);
            break;
        }
        case CONFIG_TLV_KEY: {
            if (c->key_count >= CONFIG_MAX_KEYS)
                return CONFIG_TLV_BAD;
            // Blob length, blob, comment length, comment, then the uids (u16 each, 1 to 8).
            size_t bl = l ? v[0] : 0;
            size_t cl = l > 1 + bl ? v[1 + bl] : 0;
            size_t rest = l >= 2 + bl + cl ? l - 2 - bl - cl : 0;
            if (!l || bl < 1 || bl > CONFIG_KEY_BLOB_MAX || cl > CONFIG_KEY_COMMENT_MAX ||
                rest < 2 || rest % 2 || rest / 2 > CONFIG_KEY_USERS_MAX ||
                memchr(v + 2 + bl, 0, cl)) {            // (the checks before it keep it inside v)
                *repaired |= CONFIG_REPAIRED_FIELDS;
                dropped->bad_keys++;
                break;
            }
            config_key_t *k = &c->keys[c->key_count++];
            k->len = (uint16_t)bl;
            memcpy(k->blob, v + 1, bl);
            memcpy(k->comment, v + 2 + bl, cl);
            k->uid_count = (uint8_t)(rest / 2);
            for (unsigned i = 0; i < k->uid_count; i++)
                k->uids[i] = get_u16(v + 2 + bl + cl + 2 * i);
            break;
        }
        case CONFIG_TLV_NET: {
            size_t n = 1;                   // the others: after the first network (tags 1, 2)
            while (n < CONFIG_WIFI_NETS && c->wifi[n].ssid[0])
                n++;
            if (n >= CONFIG_WIFI_NETS)
                return CONFIG_TLV_BAD;
            size_t sl = l ? v[0] : 0;
            size_t pl = l > sl ? l - 1 - sl : 0;
            if (!l || sl < 1 || sl > CONFIG_SSID_MAX || 1 + sl > l || pl > CONFIG_PASSWORD_MAX ||
                memchr(v + 1, 0, sl) || memchr(v + 1 + sl, 0, pl)) {
                *repaired |= CONFIG_REPAIRED_FIELDS;
                break;
            }
            memcpy(c->wifi[n].ssid, v + 1, sl);
            memcpy(c->wifi[n].password, v + 1 + sl, pl);
            break;
        }
        default: {
            size_t n = int_size(f->kind);
            if (l != n) {
                *repaired |= CONFIG_REPAIRED_FIELDS;
                break;
            }
            // Stored little-endian; the struct holds the host's order (little-endian on the
            // board and on the hosts that build mkconfig, but don't depend on it).
            uint32_t u = get_le(v, n);
            if (n == 1) {
                uint8_t b = (uint8_t)u;
                memcpy(dst, &b, 1);
            } else if (n == 2) {
                uint16_t h = (uint16_t)u;
                memcpy(dst, &h, 2);
            } else {
                memcpy(dst, &u, 4);
            }
            break;
        }
        }
    }
    return CONFIG_TLV_OK;
}

// --- encoding -----------------------------------------------------------------------------------

typedef struct {
    uint8_t *out;
    size_t cap, len;
    bool full;
} writer_t;

static void put(writer_t *w, uint16_t tag, const void *a, size_t alen, const void *b,
                size_t blen) {
    size_t l = alen + blen;
    if (w->full || l > UINT16_MAX || w->cap - w->len < 4 + l) {
        w->full = true;
        return;
    }
    uint8_t *o = w->out + w->len;
    o[0] = (uint8_t)tag;
    o[1] = (uint8_t)(tag >> 8);
    o[2] = (uint8_t)l;
    o[3] = (uint8_t)(l >> 8);
    if (alen)
        memcpy(o + 4, a, alen);
    if (blen)
        memcpy(o + 4 + alen, b, blen);
    w->len += 4 + l;
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

size_t config_tlv_encode(const sos_config_t *c, bool sealed, uint8_t *out, size_t cap) {
    writer_t w = { out, cap, 0, false };
    const uint8_t *base = (const uint8_t *)c;
    for (size_t i = 0; i < config_tlv_field_count; i++) {
        const config_tlv_field_t *f = &config_tlv_fields[i];
        if (!allowed(f->tag, sealed))
            continue;
        const uint8_t *src = base + f->offset;
        switch (f->kind) {
        case CONFIG_TLV_STR: {
            size_t n = strnlen((const char *)src, f->size - 1u);
            if (n)                          // empty: the default, not written
                put(&w, f->tag, src, n, NULL, 0);
            break;
        }
        case CONFIG_TLV_BYTES:
            if (!all_zero(src, f->size))
                put(&w, f->tag, src, f->size, NULL, 0);
            break;
        case CONFIG_TLV_USER:
            for (unsigned n = 0; n < c->user_count && n < CONFIG_MAX_USERS; n++) {
                const config_user_t *u = &c->users[n];
                size_t nl = strnlen(u->name, CONFIG_USER_NAME_MAX);
                if (!nl)
                    continue;
                uint8_t uid[2] = { (uint8_t)u->uid, (uint8_t)(u->uid >> 8) };
                put(&w, f->tag, uid, sizeof(uid), u->name, nl);
            }
            break;
        case CONFIG_TLV_GROUP:
            for (unsigned n = 0; n < c->group_count && n < CONFIG_MAX_GROUPS; n++) {
                const config_group_t *g = &c->groups[n];
                size_t nl = strnlen(g->name, CONFIG_GROUP_NAME_MAX);
                if (!nl || g->member_count > CONFIG_GROUP_MEMBERS_MAX)
                    continue;
                uint8_t v[GROUP_VALUE_MAX];
                size_t at = 0;
                v[at++] = (uint8_t)g->gid;
                v[at++] = (uint8_t)(g->gid >> 8);
                v[at++] = (uint8_t)nl;
                memcpy(v + at, g->name, nl);
                at += nl;
                for (unsigned m = 0; m < g->member_count; m++) {
                    v[at++] = (uint8_t)g->members[m];
                    v[at++] = (uint8_t)(g->members[m] >> 8);
                }
                put(&w, f->tag, v, at, NULL, 0);
            }
            break;
        case CONFIG_TLV_KEY:
            for (unsigned k = 0; k < c->key_count && k < CONFIG_MAX_KEYS; k++) {
                const config_key_t *key = &c->keys[k];
                if (key->len < 1 || key->len > CONFIG_KEY_BLOB_MAX || key->uid_count < 1 ||
                    key->uid_count > CONFIG_KEY_USERS_MAX)
                    continue;
                uint8_t v[KEY_VALUE_MAX];
                size_t at = 0, cl = strnlen(key->comment, CONFIG_KEY_COMMENT_MAX);
                v[at++] = (uint8_t)key->len;
                memcpy(v + at, key->blob, key->len);
                at += key->len;
                v[at++] = (uint8_t)cl;
                memcpy(v + at, key->comment, cl);
                at += cl;
                for (unsigned u = 0; u < key->uid_count; u++) {
                    v[at++] = (uint8_t)key->uids[u];
                    v[at++] = (uint8_t)(key->uids[u] >> 8);
                }
                put(&w, f->tag, v, at, NULL, 0);
            }
            break;
        case CONFIG_TLV_RETIRED:
        case CONFIG_TLV_OLD_KEY:
            break;
        case CONFIG_TLV_NET:
            for (unsigned n = 1; n < CONFIG_WIFI_NETS && c->wifi[n].ssid[0]; n++) {
                const config_wifi_net_t *net = &c->wifi[n];
                uint8_t head[1 + CONFIG_SSID_MAX];
                size_t sl = strnlen(net->ssid, CONFIG_SSID_MAX);
                head[0] = (uint8_t)sl;
                memcpy(head + 1, net->ssid, sl);
                put(&w, f->tag, head, 1 + sl, net->password,
                    strnlen(net->password, CONFIG_PASSWORD_MAX));
            }
            break;
        default: {
            size_t n = int_size(f->kind);
            uint32_t u = 0;
            if (n == 1) {
                uint8_t b;
                memcpy(&b, src, 1);
                u = b;
            } else if (n == 2) {
                uint16_t h;
                memcpy(&h, src, 2);
                u = h;
            } else {
                memcpy(&u, src, 4);
            }
            if (u) {                        // 0: the default, not written
                uint8_t le[4] = { (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16),
                                  (uint8_t)(u >> 24) };
                put(&w, f->tag, le, n, NULL, 0);
            }
            break;
        }
        }
    }
    // Newer firmware's fields, as they came, under the same rules.
    size_t carried = c->carry_len < CONFIG_CARRY_MAX ? c->carry_len : CONFIG_CARRY_MAX;
    for (size_t at = 0; at + 4 <= carried;) {
        uint16_t tag = (uint16_t)get_le(c->carry + at, 2);
        size_t l = get_le(c->carry + at + 2, 2);
        if (l > carried - at - 4)
            break;
        if (allowed(tag, sealed) && !field_by_id(tag))
            put(&w, tag, c->carry + at + 4, l, NULL, 0);
        at += 4 + l;
    }
    return w.full ? SIZE_MAX : w.len;
}
