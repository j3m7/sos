// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The tables of the settings records identity and system (see setrecords.h, and settab.h for the
// rules: a tag's number and meaning are for good).

#include "core/setrecords.h"

#include <string.h>

#include "core/config_priv.h"

#define ROWS(table) (table), sizeof(table) / sizeof((table)[0])
#define AT(type, field) .offset = offsetof(type, field), .size = sizeof(((type *)0)->field)

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

static uint16_t get_u16(const uint8_t *p) {
    return (uint16_t)(p[0] | p[1] << 8);
}

static size_t put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    return 2;
}

// --- identity -----------------------------------------------------------------------------------

static settab_result_t host_key_get(void *rec, unsigned n, const uint8_t *v, size_t len) {
    settings_identity_t *id = rec;
    (void)n;
    if (!len)
        return SETTAB_DAMAGED;
    id->host_key_len = (uint8_t)len;
    memcpy(id->host_key, v, len);
    return SETTAB_OK;
}

static size_t host_key_put(const void *rec, unsigned n, uint8_t v[SETTAB_ENTRY_MAX]) {
    const settings_identity_t *id = rec;
    if (n || id->host_key_len > IDENTITY_HOST_KEY_MAX)
        return 0;
    memcpy(v, id->host_key, id->host_key_len);
    return id->host_key_len;
}

// The password's verifier is three fields that only make sense together. Without the iterations the
// console would be open, without another it would be locked for good.
static settab_result_t identity_together(const void *rec) {
    const settings_identity_t *id = rec;
    bool salt = !all_zero(id->console_salt, sizeof(id->console_salt));
    bool verifier = !all_zero(id->console_verifier, sizeof(id->console_verifier));
    bool set = id->console_iterations != 0;
    return salt == set && verifier == set && id->host_key_len <= IDENTITY_HOST_KEY_MAX
               ? SETTAB_OK : SETTAB_DAMAGED;
}

#define ID(field) AT(settings_identity_t, field)
static const settab_field_t identity_fields[] = {
    {.tag = 1, .kind = SETTAB_BYTES, .flags = SETTAB_SECRET | SETTAB_KEY, ID(owner_secret)},
    {.tag = 2, .kind = SETTAB_U32, .flags = SETTAB_SECRET | SETTAB_UNSET, ID(console_iterations),
     .min = CONFIG_CONSOLE_ITERATIONS_MIN, .max = CONFIG_CONSOLE_ITERATIONS_MAX},
    {.tag = 3, .kind = SETTAB_BYTES, .flags = SETTAB_SECRET | SETTAB_NO_KEY, ID(console_salt)},
    {.tag = 4, .kind = SETTAB_BYTES, .flags = SETTAB_SECRET | SETTAB_KEY, ID(console_verifier)},
    {.tag = 5, .kind = SETTAB_LIST, .flags = SETTAB_SECRET | SETTAB_KEY, ID(host_key), .max = 1,
     .longest = IDENTITY_HOST_KEY_MAX, .get = host_key_get, .put = host_key_put},
    {.tag = 6, .kind = SETTAB_BYTES, .flags = SETTAB_SECRET | SETTAB_KEY, ID(wg_private)},
};

const settab_t settings_identity_table = {
    SETREC_IDENTITY, "identity", ROWS(identity_fields), sizeof(settings_identity_t),
    identity_together, false,
};

// --- system -------------------------------------------------------------------------------------

// A network: the name's length, the name, the passphrase.
static settab_result_t wifi_get(void *rec, unsigned n, const uint8_t *v, size_t len) {
    config_wifi_net_t *net = &((sos_config_t *)rec)->wifi[n];
    size_t name = len ? v[0] : 0;
    if (!name || name >= len || memchr(v + 1, 0, len - 1))
        return SETTAB_DAMAGED;
    size_t pass = len - 1 - name;
    if (name > CONFIG_SSID_MAX || pass > CONFIG_PASSWORD_MAX)
        return SETTAB_NEWER;
    memcpy(net->ssid, v + 1, name);
    memcpy(net->password, v + 1 + name, pass);
    return SETTAB_OK;
}

static size_t wifi_put(const void *rec, unsigned n, uint8_t v[SETTAB_ENTRY_MAX]) {
    const config_wifi_net_t *net = &((const sos_config_t *)rec)->wifi[n];
    size_t name = strnlen(net->ssid, CONFIG_SSID_MAX);
    size_t pass = strnlen(net->password, CONFIG_PASSWORD_MAX);
    if (!name)
        return 0;
    v[0] = (uint8_t)name;
    memcpy(v + 1, net->ssid, name);
    memcpy(v + 1 + name, net->password, pass);
    return 1 + name + pass;
}

// A network's key (net/wifi_psk.h): the name's length, the name, the key, its check value. It
// goes to the network of that name, which is in the list before it. One for a network that isn't
// there, is open or has a key already is left out: firmware from before this field keeps the
// entries as they are while it removes or changes networks. Whether a key is the passphrase's
// is for its check value to say, where it is used.
#define WIFI_PSK_ENTRY(name) (1u + (name) + CONFIG_WIFI_PSK_LEN + CONFIG_WIFI_PSK_CHECK_LEN)
static settab_result_t wifi_psk_get(void *rec, unsigned n, const uint8_t *v, size_t len) {
    sos_config_t *c = rec;
    size_t name = len ? v[0] : 0;
    (void)n;
    if (!name || name > CONFIG_SSID_MAX || len != WIFI_PSK_ENTRY(name) || memchr(v + 1, 0, name))
        return SETTAB_DAMAGED;
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        config_wifi_net_t *net = &c->wifi[i];
        if (strnlen(net->ssid, CONFIG_SSID_MAX) != name || memcmp(net->ssid, v + 1, name))
            continue;
        if (net->password[0] && !config_wifi_has_psk(net)) {
            memcpy(net->psk, v + 1 + name, sizeof(net->psk));
            memcpy(net->psk_check, v + 1 + name + sizeof(net->psk), sizeof(net->psk_check));
            if (!config_wifi_has_psk(net))      // an all-zero key is none
                memset(net->psk_check, 0, sizeof(net->psk_check));
        }
        break;
    }
    return SETTAB_OK;
}

// Entry n: the key of the n-th network that has one.
static size_t wifi_psk_put(const void *rec, unsigned n, uint8_t v[SETTAB_ENTRY_MAX]) {
    const sos_config_t *c = rec;
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        const config_wifi_net_t *net = &c->wifi[i];
        size_t name = strnlen(net->ssid, CONFIG_SSID_MAX);
        if (!name || !net->password[0] || !config_wifi_has_psk(net) || n--)
            continue;
        v[0] = (uint8_t)name;
        memcpy(v + 1, net->ssid, name);
        memcpy(v + 1 + name, net->psk, sizeof(net->psk));
        memcpy(v + 1 + name + sizeof(net->psk), net->psk_check, sizeof(net->psk_check));
        return WIFI_PSK_ENTRY(name);
    }
    return 0;
}

// The networks joined with WPA3 (net/wifi_sec.h): a name each. As with the keys, one whose network isn't
// there or is open is left out.
static settab_result_t wifi_wpa3_get(void *rec, unsigned n, const uint8_t *v, size_t len) {
    sos_config_t *c = rec;
    (void)n;
    if (!len || len > CONFIG_SSID_MAX || memchr(v, 0, len))
        return SETTAB_DAMAGED;
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        config_wifi_net_t *net = &c->wifi[i];
        if (net->password[0] && strnlen(net->ssid, CONFIG_SSID_MAX) == len && !memcmp(net->ssid, v, len))
            net->wpa3 = 1;
    }
    return SETTAB_OK;
}

// Entry n: the n-th of them.
static size_t wifi_wpa3_put(const void *rec, unsigned n, uint8_t v[SETTAB_ENTRY_MAX]) {
    const sos_config_t *c = rec;
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        const config_wifi_net_t *net = &c->wifi[i];
        size_t name = strnlen(net->ssid, CONFIG_SSID_MAX);
        if (!name || !net->password[0] || !net->wpa3 || n--)
            continue;
        memcpy(v, net->ssid, name);
        return name;
    }
    return 0;
}

// A user: uid, name.
static settab_result_t user_get(void *rec, unsigned n, const uint8_t *v, size_t len) {
    sos_config_t *c = rec;
    if (len < 3 || memchr(v + 2, 0, len - 2))
        return SETTAB_DAMAGED;
    c->users[n].uid = get_u16(v);
    memcpy(c->users[n].name, v + 2, len - 2);
    c->user_count = (uint8_t)(n + 1);
    return SETTAB_OK;
}

static size_t user_put(const void *rec, unsigned n, uint8_t v[SETTAB_ENTRY_MAX]) {
    const sos_config_t *c = rec;
    if (n >= c->user_count)
        return 0;
    size_t name = strnlen(c->users[n].name, CONFIG_USER_NAME_MAX);
    memcpy(v + put_u16(v, c->users[n].uid), c->users[n].name, name);
    return 2 + name;
}

// A group: gid, the name's length, the name, its members' uids.
static settab_result_t group_get(void *rec, unsigned n, const uint8_t *v, size_t len) {
    sos_config_t *c = rec;
    config_group_t *g = &c->groups[n];
    size_t name = len >= 3 ? v[2] : 0;
    if (!name || len < 3 + name || (len - 3 - name) % 2 || memchr(v + 3, 0, name))
        return SETTAB_DAMAGED;
    size_t members = (len - 3 - name) / 2;
    if (name > CONFIG_GROUP_NAME_MAX || members > CONFIG_GROUP_MEMBERS_MAX)
        return SETTAB_NEWER;
    g->gid = get_u16(v);
    memcpy(g->name, v + 3, name);
    for (size_t i = 0; i < members; i++)
        g->members[i] = get_u16(v + 3 + name + 2 * i);
    g->member_count = (uint8_t)members;
    c->group_count = (uint8_t)(n + 1);
    return SETTAB_OK;
}

static size_t group_put(const void *rec, unsigned n, uint8_t v[SETTAB_ENTRY_MAX]) {
    const sos_config_t *c = rec;
    if (n >= c->group_count)
        return 0;
    const config_group_t *g = &c->groups[n];
    size_t name = strnlen(g->name, CONFIG_GROUP_NAME_MAX), at = put_u16(v, g->gid);
    v[at++] = (uint8_t)name;
    memcpy(v + at, g->name, name);
    at += name;
    for (unsigned i = 0; i < g->member_count && i < CONFIG_GROUP_MEMBERS_MAX; i++)
        at += put_u16(v + at, g->members[i]);
    return at;
}

// A trusted key: the blob's length, the blob, the comment's length, the comment, its users' uids.
static settab_result_t key_get(void *rec, unsigned n, const uint8_t *v, size_t len) {
    sos_config_t *c = rec;
    config_key_t *k = &c->keys[n];
    size_t blob = len ? v[0] : 0;
    size_t comment = len > 1 + blob ? v[1 + blob] : 0;
    if (!blob || len < 2 + blob + comment || (len - 2 - blob - comment) % 2 ||
        memchr(v + 2 + blob, 0, comment))
        return SETTAB_DAMAGED;
    size_t uids = (len - 2 - blob - comment) / 2;
    if (blob > CONFIG_KEY_BLOB_MAX || comment > CONFIG_KEY_COMMENT_MAX || !uids ||
        uids > CONFIG_KEY_USERS_MAX)
        return SETTAB_NEWER;
    k->len = (uint16_t)blob;
    memcpy(k->blob, v + 1, blob);
    memcpy(k->comment, v + 2 + blob, comment);
    for (size_t i = 0; i < uids; i++)
        k->uids[i] = get_u16(v + 2 + blob + comment + 2 * i);
    k->uid_count = (uint8_t)uids;
    c->key_count = (uint8_t)(n + 1);
    return SETTAB_OK;
}

static size_t key_put(const void *rec, unsigned n, uint8_t v[SETTAB_ENTRY_MAX]) {
    const sos_config_t *c = rec;
    if (n >= c->key_count)
        return 0;
    const config_key_t *k = &c->keys[n];
    size_t blob = k->len <= CONFIG_KEY_BLOB_MAX ? k->len : 0, at = 0;
    size_t comment = strnlen(k->comment, CONFIG_KEY_COMMENT_MAX);
    v[at++] = (uint8_t)blob;
    memcpy(v + at, k->blob, blob);
    at += blob;
    v[at++] = (uint8_t)comment;
    memcpy(v + at, k->comment, comment);
    at += comment;
    for (unsigned i = 0; i < k->uid_count && i < CONFIG_KEY_USERS_MAX; i++)
        at += put_u16(v + at, k->uids[i]);
    return at;
}

// Networks, users, groups and keys refer to each other, and the fixed address is three fields.
static settab_result_t system_together(const void *rec) {
    const sos_config_t *c = rec;
    static const uint8_t no_mac[CONFIG_MAC_LEN];
    return config_lists_valid(c) && !config_check_dns_servers(c->dns_servers) &&
           !config_check_static_ip(c->ip_addr, c->ip_prefix, c->ip_gateway) &&
           (!memcmp(c->wifi_mac, no_mac, sizeof(no_mac)) || !config_check_mac(c->wifi_mac)) &&
           config_clocks_ok(c) ? SETTAB_OK : SETTAB_NEWER;
}

#define SYS(field) AT(sos_config_t, field)
#define ONOFF .kind = SETTAB_U8, .max = 1
static const settab_field_t system_fields[] = {
    // Who may use it.
    {.tag = 1, .kind = SETTAB_LIST, .flags = SETTAB_NO_KEY, SYS(users), .max = CONFIG_MAX_USERS,
     .longest = 2 + CONFIG_USER_NAME_MAX, .get = user_get, .put = user_put},
    {.tag = 2, .kind = SETTAB_U16, .flags = SETTAB_UNSET, SYS(next_uid), .min = CONFIG_UID_FIRST,
     .max = CONFIG_UID_EXHAUSTED},
    {.tag = 3, .kind = SETTAB_LIST, .flags = SETTAB_NO_KEY, SYS(groups), .max = CONFIG_MAX_GROUPS,
     .longest = 2 + 1 + CONFIG_GROUP_NAME_MAX + 2 * CONFIG_GROUP_MEMBERS_MAX, .get = group_get,
     .put = group_put},
    {.tag = 4, .kind = SETTAB_LIST, .flags = SETTAB_NO_KEY, SYS(keys), .max = CONFIG_MAX_KEYS,
     .longest = 1 + CONFIG_KEY_BLOB_MAX + 1 + CONFIG_KEY_COMMENT_MAX + 2 * CONFIG_KEY_USERS_MAX,
     .get = key_get, .put = key_put},
    {.tag = 5, .kind = SETTAB_TEXT, .flags = SETTAB_UNSEALED, SYS(console_password),
     .text = config_check_console_password},
    // On the network. The passphrases stay readable for provisioning, so they aren't SECRET.
    {.tag = 6, .kind = SETTAB_LIST, .flags = SETTAB_KEY, SYS(wifi), .max = CONFIG_WIFI_NETS,
     .longest = 1 + CONFIG_SSID_MAX + CONFIG_PASSWORD_MAX, .get = wifi_get, .put = wifi_put},
    {.tag = 7, .kind = SETTAB_TEXT, SYS(wifi_country), .text = config_check_country},
    {.tag = 8, ONOFF, SYS(wifi_powersave)},
    // Empty: CONFIG_DEFAULT_HOSTNAME, which whoever loads the record puts there.
    {.tag = 9, .kind = SETTAB_TEXT, SYS(hostname), .text = config_check_hostname},
    {.tag = 10, .kind = SETTAB_BYTES, .flags = SETTAB_NO_KEY, SYS(dns_servers)},
    {.tag = 11, .kind = SETTAB_BYTES, .flags = SETTAB_NO_KEY, SYS(ip_addr)},
    {.tag = 12, .kind = SETTAB_U8, SYS(ip_prefix), .max = 32},
    {.tag = 13, .kind = SETTAB_BYTES, .flags = SETTAB_NO_KEY, SYS(ip_gateway)},
    {.tag = 14, .kind = SETTAB_BYTES, .flags = SETTAB_NO_KEY, SYS(certs_hash)},
    // Time.
    {.tag = 15, .kind = SETTAB_TEXT, SYS(tz_name)},
    {.tag = 16, .kind = SETTAB_TEXT, SYS(tz_rule)},
    {.tag = 17, .kind = SETTAB_TEXT, SYS(ntp_server), .text = config_check_ntp_server},
    {.tag = 18, .kind = SETTAB_U16, SYS(ntp_sync_hours), .max = CONFIG_NTP_SYNC_HOURS_MAX},
    {.tag = 19, .kind = SETTAB_I8, SYS(rtc_offset), .min = CONFIG_RTC_OFFSET_MIN,
     .max = CONFIG_RTC_OFFSET_MAX},
    // Features.
    {.tag = 20, ONOFF, SYS(httpd_on)},
    {.tag = 21, ONOFF, SYS(console_uart)},
    {.tag = 22, ONOFF, SYS(cron_off)},
    {.tag = 23, .kind = SETTAB_U16, SYS(log_rotate_days), .max = CONFIG_LOG_ROTATE_DAYS_MAX},
    {.tag = 24, .kind = SETTAB_U16, SYS(log_rotate_minute), .max = CONFIG_LOG_ROTATE_MINUTE_MAX},
    // The card.
    {.tag = 25, .kind = SETTAB_U8, SYS(sd_card_detect), .max = CONFIG_SD_CARD_DETECT_MAX},
    {.tag = 26, .kind = SETTAB_U16, .flags = SETTAB_UNSET, SYS(sd_clock),
     .min = CONFIG_SD_CLOCK_MIN, .max = CONFIG_SD_CLOCK_MAX},
    {.tag = 27, .kind = SETTAB_U8, SYS(ext4_group_mode), .max = CONFIG_EXT4_GROUP_MODE_MAX},
    {.tag = 28, .kind = SETTAB_U16, .flags = SETTAB_UNSET, SYS(ext4_group_kb),
     .min = CONFIG_EXT4_GROUP_KB_MIN, .max = CONFIG_EXT4_GROUP_KB_MAX},
    {.tag = 29, .kind = SETTAB_U16, .flags = SETTAB_UNSET, SYS(ext4_group_ms),
     .min = CONFIG_EXT4_GROUP_MS_MIN, .max = CONFIG_EXT4_GROUP_MS_MAX},
    {.tag = 30, .kind = SETTAB_U8, .flags = SETTAB_UNSET, SYS(ext4_group_blocks),
     .min = CONFIG_EXT4_GROUP_BLOCKS_MIN, .max = CONFIG_EXT4_GROUP_BLOCKS_MAX},
    // The chip.
    // Two halves, which system_together() checks.
    {.tag = 31, .kind = SETTAB_U8, SYS(sys_clock), .max = UINT8_MAX},
    {.tag = 32, .kind = SETTAB_U8, .flags = SETTAB_UNSET, SYS(psram_clock),
     .min = CONFIG_PSRAM_CLOCK_MIN, .max = CONFIG_PSRAM_CLOCK_MAX},
    {.tag = 33, .kind = SETTAB_U8, .flags = SETTAB_UNSET, SYS(wifi_clock),
     .min = CONFIG_WIFI_CLOCK_MIN, .max = CONFIG_WIFI_CLOCK_MAX},
    {.tag = 34, .kind = SETTAB_U8, SYS(glitch_detector), .max = CONFIG_GLITCH_DETECTOR_MAX},
    {.tag = 35, .kind = SETTAB_I16, SYS(temp_offset), .min = -CONFIG_TEMP_OFFSET_MAX,
     .max = CONFIG_TEMP_OFFSET_MAX},
    // The radio. Firmware from before this field may ignore it: it then leaves the chip at its own
    // 5 tries, and keeps the value for the firmware that knows it.
    {.tag = 36 | SETREC_TAG_OPTIONAL, .kind = SETTAB_U8, .flags = SETTAB_UNSET, SYS(wifi_retries),
     .min = CONFIG_WIFI_RETRIES_MIN, .max = CONFIG_WIFI_RETRIES_MAX},
    // The networks' keys, behind the networks (tag 6) they belong to. Firmware from before this
    // field may ignore them: it joins with the passphrases. Never in what provisioning writes.
    {.tag = 37 | SETREC_TAG_OPTIONAL, .kind = SETTAB_LIST, .flags = SETTAB_SECRET | SETTAB_KEY,
     SYS(wifi), .max = CONFIG_WIFI_NETS, .longest = WIFI_PSK_ENTRY(CONFIG_SSID_MAX),
     .get = wifi_psk_get, .put = wifi_psk_put},
    // Firmware from before this field may ignore it: it uses the chip's own address.
    {.tag = 38 | SETREC_TAG_OPTIONAL, .kind = SETTAB_BYTES, .flags = SETTAB_NO_KEY, SYS(wifi_mac)},
    // Firmware from before this field may ignore it: it joins with WPA2 only.
    {.tag = 39 | SETREC_TAG_OPTIONAL, .kind = SETTAB_LIST, .flags = SETTAB_NO_KEY, SYS(wifi),
     .max = CONFIG_WIFI_NETS, .longest = CONFIG_SSID_MAX, .get = wifi_wpa3_get, .put = wifi_wpa3_put},
    // Releases from before this field run no program from flash and may ignore it. (Builds between #2185 and this with SOS_CODE_IN_FLASH do.)
    {.tag = 40 | SETREC_TAG_OPTIONAL, ONOFF, SYS(code_flash_off)},
};

const settab_t settings_system_table = {
    SETREC_SYSTEM, "system", ROWS(system_fields), sizeof(sos_config_t), system_together,
    true,
};
