// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/config.h"

#include <string.h>

#include "core/config_priv.h"

// --- helpers (config_priv.h) --------------------------------------------------------------------

static void wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--)
        *v++ = 0;
}

// CRC-32 (IEEE 802.3, as used by zlib).
uint32_t config_crc_update(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = data;
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

uint32_t config_crc32(const void *data, size_t len) {
    return config_crc_update(0, data, len);
}

static bool terminated(const char *s, size_t size) {
    return memchr(s, '\0', size) != NULL;
}

// A stored value that is unset (0) or within its range.
static bool unset_or_within(unsigned v, unsigned min, unsigned max) {
    return v == 0 || (v >= min && v <= max);
}

// The clock's place in core/clocks.c's list (low half), and how far it is proven (0 to 2).
static bool sys_clock_ok(uint8_t v) {
    return v == 0 || ((v & 0x0fu) >= 1 && (v & 0x0fu) <= CONFIG_SYS_CLOCK_LAST && (v >> 4) <= 2);
}

bool config_clocks_ok(const sos_config_t *c) {
    return sys_clock_ok(c->sys_clock) &&
           unset_or_within(c->psram_clock, CONFIG_PSRAM_CLOCK_MIN, CONFIG_PSRAM_CLOCK_MAX) &&
           unset_or_within(c->wifi_clock, CONFIG_WIFI_CLOCK_MIN, CONFIG_WIFI_CLOCK_MAX) &&
           unset_or_within(c->sd_clock, CONFIG_SD_CLOCK_MIN, CONFIG_SD_CLOCK_MAX);
}

// --- users (docs/design/users.md §4.1, §4.3) -----------------------------------------------------

#define USERNAME_ROOT "root"

// Does name only hold what a user's or a group's name may: a lowercase letter, then lowercase
// letters, digits, '_' or '-', up to 16 characters for a user and 12 for a group?
static const char *name_shape(const char *name, bool group) {
    size_t n = strlen(name);
    if (n == 0 || n > (group ? CONFIG_GROUP_NAME_MAX : CONFIG_USER_NAME_MAX))
        return group ? "a group name is 1 to 12 characters" : "a user name is 1 to 16 characters";
    if (name[0] < 'a' || name[0] > 'z')
        return group ? "a group name starts with a lowercase letter"
                     : "a user name starts with a lowercase letter";
    for (size_t i = 1; i < n; i++) {
        char ch = name[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
            return group ? "a group name has only lowercase letters, digits, '_' and '-'"
                         : "a user name has only lowercase letters, digits, '_' and '-'";
    }
    return NULL;
}

// The rule of config_check_username() and config_check_groupname(): one space of names, the
// same refused ones (docs/design/groups.md §3). A group named "root" is refused where a group is
// made, as a user's name taken.
static const char *name_check(const char *name, bool group) {
    const char *err = name_shape(name, group);
    if (err)
        return err;
    if (!group && !strcmp(name, USERNAME_ROOT))
        return "root is always there";
    // `ls -l` shows uid and gid 65534 as "nobody" (files_user_name()).
    if (!strcmp(name, "nobody"))
        return "nobody is the name the system shows for the unprivileged identity";
    // The names the system shows for what isn't a user (who, the log, cron's lines): a session
    // is "ssh1", "ssh2", ...
    if (!strcmp(name, "console") || !strcmp(name, "cron") || !strcmp(name, "lua"))
        return "that name is what the system shows for something that isn't a user";
    // "ssh" is the SSH channel's own name, "ssh2" a session's.
    if (!strncmp(name, "ssh", 3)) {
        bool digits = true;
        for (const char *d = name + 3; *d; d++)
            digits = digits && *d >= '0' && *d <= '9';
        if (digits)
            return "that name is what the system shows for an SSH session";
    }
    if (config_key_type_word(name))
        return "a name starting like a key type could be read as one";
    return NULL;
}

// May a record hold this name? Its form, and not root's. The refused words of name_check() are for
// where a name is typed: the list may grow, and a record with such a name must still load.
static const char *name_stored(const char *name, bool group) {
    return strcmp(name, USERNAME_ROOT) ? name_shape(name, group) : "root is always there";
}


const char *config_check_username(const char *name) {
    return name_check(name, false);
}

const char *config_check_groupname(const char *name) {
    return name_check(name, true);
}

// The beginnings of the public key types OpenSSH writes: ssh-ed25519, ssh-rsa,
// ecdsa-sha2-nistp256, sk-ssh-ed25519@openssh.com, sk-ecdsa-sha2-nistp256@openssh.com.
bool config_key_type_word(const char *word) {
    return !strncmp(word, "ssh-", 4) || !strncmp(word, "ecdsa-sha2-", 11) ||
           !strncmp(word, "sk-ssh-", 7) || !strncmp(word, "sk-ecdsa-", 9);
}

unsigned config_next_uid(const sos_config_t *cfg) {
    unsigned n = cfg->next_uid ? cfg->next_uid : CONFIG_UID_FIRST;
    return n > CONFIG_UID_LAST ? 0 : n;
}

int config_user_find(const sos_config_t *cfg, const char *name) {
    if (!strcmp(name, USERNAME_ROOT))
        return CONFIG_UID_ROOT;
    for (unsigned i = 0; i < cfg->user_count && i < CONFIG_MAX_USERS; i++)
        if (!strcmp(cfg->users[i].name, name))
            return cfg->users[i].uid;
    return -1;
}

const char *config_user_name(const sos_config_t *cfg, uint16_t uid) {
    if (uid == CONFIG_UID_ROOT)
        return USERNAME_ROOT;
    for (unsigned i = 0; i < cfg->user_count && i < CONFIG_MAX_USERS; i++)
        if (cfg->users[i].uid == uid)
            return cfg->users[i].name;
    return NULL;
}

const char *config_user_add(sos_config_t *cfg, const char *name, uint16_t *uid) {
    const char *err = config_check_username(name);
    if (err)
        return err;
    if (config_user_find(cfg, name) >= 0)
        return "there is a user with that name";
    if (config_group_find(cfg, name) >= 0)
        return "there is a group with that name";       // one space of names (groups.md §3)
    if (cfg->user_count >= CONFIG_MAX_USERS)
        return "the user list is full (7 users besides root)";
    unsigned next = config_next_uid(cfg);
    if (!next)
        return "no ids are left";
    config_user_t *u = &cfg->users[cfg->user_count++];
    memset(u, 0, sizeof(*u));
    u->uid = (uint16_t)next;
    strcpy(u->name, name);
    cfg->next_uid = (uint16_t)(next + 1);       // never goes back, so the uid isn't given out twice
    if (uid)
        *uid = u->uid;
    return NULL;
}

// --- groups (docs/design/groups.md §3, §4) ------------------------------------------------------

int config_group_find(const sos_config_t *cfg, const char *name) {
    for (unsigned i = 0; i < cfg->group_count && i < CONFIG_MAX_GROUPS; i++)
        if (!strcmp(cfg->groups[i].name, name))
            return cfg->groups[i].gid;
    return -1;
}

const char *config_group_name(const sos_config_t *cfg, uint16_t gid) {
    for (unsigned i = 0; i < cfg->group_count && i < CONFIG_MAX_GROUPS; i++)
        if (cfg->groups[i].gid == gid)
            return cfg->groups[i].name;
    return NULL;
}

bool config_group_has(const config_group_t *g, uint16_t uid) {
    for (unsigned i = 0; i < g->member_count && i < CONFIG_GROUP_MEMBERS_MAX; i++)
        if (g->members[i] == uid)
            return true;
    return false;
}

unsigned config_user_groups(const sos_config_t *cfg, uint16_t uid, uint16_t *gids) {
    unsigned n = 0;
    for (unsigned i = 0; i < cfg->group_count && i < CONFIG_MAX_GROUPS; i++)
        if (config_group_has(&cfg->groups[i], uid))
            gids[n++] = cfg->groups[i].gid;
    return n;
}

const char *config_group_add(sos_config_t *cfg, const char *name, uint16_t *gid) {
    const char *err = config_check_groupname(name);
    if (err)
        return err;
    if (config_user_find(cfg, name) >= 0)               // root's name too
        return "there is a user with that name";
    if (config_group_find(cfg, name) >= 0)
        return "there is a group with that name";
    if (cfg->group_count >= CONFIG_MAX_GROUPS)
        return "the group list is full (8 groups)";
    unsigned next = config_next_uid(cfg);
    if (!next)
        return "no ids are left";
    config_group_t *g = &cfg->groups[cfg->group_count++];
    memset(g, 0, sizeof(*g));
    g->gid = (uint16_t)next;
    strcpy(g->name, name);
    cfg->next_uid = (uint16_t)(next + 1);       // the one counter: a gid is never a uid, nor given twice
    if (gid)
        *gid = g->gid;
    return NULL;
}

const char *config_group_remove(sos_config_t *cfg, const char *name) {
    unsigned at = 0;
    while (at < cfg->group_count && strcmp(cfg->groups[at].name, name))
        at++;
    if (at == cfg->group_count)
        return "there is no such group";
    memmove(&cfg->groups[at], &cfg->groups[at + 1],
            (cfg->group_count - at - 1u) * sizeof(cfg->groups[0]));
    cfg->group_count--;
    memset(&cfg->groups[cfg->group_count], 0, sizeof(cfg->groups[0]));
    return NULL;
}

static config_group_t *group_by_name(sos_config_t *cfg, const char *name) {
    for (unsigned i = 0; i < cfg->group_count && i < CONFIG_MAX_GROUPS; i++)
        if (!strcmp(cfg->groups[i].name, name))
            return &cfg->groups[i];
    return NULL;
}

// Take uid out of g's members, keeping the order of the rest. True if it was one.
static bool group_drop_member(config_group_t *g, uint16_t uid) {
    for (unsigned i = 0; i < g->member_count && i < CONFIG_GROUP_MEMBERS_MAX; i++) {
        if (g->members[i] != uid)
            continue;
        for (unsigned j = i + 1; j < g->member_count; j++)
            g->members[j - 1] = g->members[j];
        g->member_count--;
        g->members[g->member_count] = 0;
        return true;
    }
    return false;
}

// Join and leave check every uid before changing any: *bad (if not NULL) is the index of the
// one a refusal is about, or n when it is about none of them.
static const char *group_change(sos_config_t *cfg, const char *name, const uint16_t *uids,
                                unsigned n, bool join, unsigned *bad) {
    unsigned none = 0;
    if (!bad)
        bad = &none;
    *bad = n;
    config_group_t *g = group_by_name(cfg, name);
    if (!g)
        return "there is no such group";
    if (!n)
        return "no users given";
    if (n > CONFIG_MAX_USERS)
        return "more users than there are";
    for (unsigned i = 0; i < n; i++) {
        *bad = i;
        if (uids[i] == CONFIG_UID_ROOT)
            return "root is in no group: it passes every check as root";
        if (!config_user_name(cfg, uids[i]))
            return "there is no such user";
        for (unsigned j = 0; j < i; j++)
            if (uids[j] == uids[i])
                return "a user is named twice";
        bool member = config_group_has(g, uids[i]);
        if (join && member)
            return "already a member";
        if (!join && !member)
            return "not a member";
    }
    *bad = n;
    if (join && g->member_count + n > CONFIG_GROUP_MEMBERS_MAX)
        return "a group has at most 7 members";
    for (unsigned i = 0; i < n; i++) {
        if (join)
            g->members[g->member_count++] = uids[i];
        else
            group_drop_member(g, uids[i]);
    }
    return NULL;
}

const char *config_group_join(sos_config_t *cfg, const char *name, const uint16_t *uids,
                              unsigned n, unsigned *bad) {
    return group_change(cfg, name, uids, n, true, bad);
}

const char *config_group_leave(sos_config_t *cfg, const char *name, const uint16_t *uids,
                               unsigned n, unsigned *bad) {
    return group_change(cfg, name, uids, n, false, bad);
}

const char *config_user_remove(sos_config_t *cfg, const char *name, unsigned *keys_removed) {
    unsigned gone = 0;
    if (keys_removed)
        *keys_removed = 0;
    if (!strcmp(name, USERNAME_ROOT))
        return "root can't be removed";
    unsigned at = 0;
    while (at < cfg->user_count && strcmp(cfg->users[at].name, name))
        at++;
    if (at == cfg->user_count)
        return "there is no such user";
    uint16_t uid = cfg->users[at].uid;
    // Their keys lose them; a key left with nobody goes (design §4.2). Walked from the end so
    // that a removal doesn't move the ones still to be looked at.
    for (unsigned k = cfg->key_count; k-- > 0;) {
        bool removed = false;
        if (config_key_has_user(&cfg->keys[k], uid))
            config_key_remove_user(cfg, k, uid, &removed);
        gone += removed;
    }
    // And out of every group (docs/design/groups.md §3).
    for (unsigned g = 0; g < cfg->group_count && g < CONFIG_MAX_GROUPS; g++)
        group_drop_member(&cfg->groups[g], uid);
    memmove(&cfg->users[at], &cfg->users[at + 1],
            (cfg->user_count - at - 1u) * sizeof(cfg->users[0]));
    cfg->user_count--;
    memset(&cfg->users[cfg->user_count], 0, sizeof(cfg->users[0]));
    if (keys_removed)
        *keys_removed = gone;
    return NULL;
}

unsigned config_user_key_count(const sos_config_t *cfg, uint16_t uid) {
    unsigned n = 0;
    for (unsigned k = 0; k < cfg->key_count && k < CONFIG_MAX_KEYS; k++)
        n += config_key_has_user(&cfg->keys[k], uid);
    return n;
}

// Is a user table as a record may hold it: valid names and uids, none twice, and a next_uid above
// all of them?
static bool users_valid_table(const sos_config_t *c) {
    if (c->user_count > CONFIG_MAX_USERS)
        return false;
    if (c->next_uid != 0 && (c->next_uid < CONFIG_UID_FIRST || c->next_uid > CONFIG_UID_EXHAUSTED))
        return false;
    for (unsigned i = 0; i < c->user_count; i++) {
        const config_user_t *u = &c->users[i];
        if (u->uid < CONFIG_UID_FIRST || u->uid > CONFIG_UID_LAST || c->next_uid <= u->uid ||
            !terminated(u->name, sizeof(u->name)) || name_stored(u->name, false))
            return false;
        for (unsigned j = 0; j < i; j++)
            if (c->users[j].uid == u->uid || !strcmp(c->users[j].name, u->name))
                return false;
    }
    return true;
}

// Is the key listed for a user other than root? The "may sudo" entry needs one beside it.
static bool key_has_ordinary(const config_key_t *key) {
    for (unsigned i = 0; i < key->uid_count && i < CONFIG_KEY_USERS_MAX; i++)
        if (key->uids[i] != CONFIG_UID_ROOT && key->uids[i] != CONFIG_UID_SUDO)
            return true;
    return false;
}

// Is every key listed for at least one user, only for users that exist, none twice in a list,
// marked for `sudo` only beside a user other than root, and no blob twice?
static bool users_valid_keys(const sos_config_t *c) {
    for (unsigned k = 0; k < c->key_count; k++) {
        const config_key_t *key = &c->keys[k];
        if (key->uid_count < 1 || key->uid_count > CONFIG_KEY_USERS_MAX)
            return false;
        for (unsigned i = 0; i < key->uid_count; i++) {
            if (key->uids[i] == CONFIG_UID_SUDO ? !key_has_ordinary(key)
                                                : !config_user_name(c, key->uids[i]))
                return false;
            for (unsigned j = 0; j < i; j++)
                if (key->uids[j] == key->uids[i])
                    return false;
        }
        for (unsigned j = 0; j < k; j++)
            if (c->keys[j].len == key->len && !memcmp(c->keys[j].blob, key->blob, key->len))
                return false;
    }
    return true;
}

static bool users_valid(const sos_config_t *c) {
    return users_valid_table(c) && users_valid_keys(c);
}

// Is every group as a record may hold it (docs/design/groups.md §4): a valid name that no user or
// other group has, a gid in range below next_uid that no user or other group has, and members
// that are users, none twice?
static bool groups_valid(const sos_config_t *c) {
    if (c->group_count > CONFIG_MAX_GROUPS)
        return false;
    for (unsigned i = 0; i < c->group_count; i++) {
        const config_group_t *g = &c->groups[i];
        if (g->gid < CONFIG_UID_FIRST || g->gid > CONFIG_UID_LAST || c->next_uid <= g->gid ||
            !terminated(g->name, sizeof(g->name)) || name_stored(g->name, true) ||
            config_user_find(c, g->name) >= 0 || config_user_name(c, g->gid) ||
            g->member_count > CONFIG_GROUP_MEMBERS_MAX)
            return false;
        for (unsigned j = 0; j < i; j++)
            if (c->groups[j].gid == g->gid || !strcmp(c->groups[j].name, g->name))
                return false;
        for (unsigned m = 0; m < g->member_count; m++) {
            if (g->members[m] < CONFIG_UID_FIRST || !config_user_name(c, g->members[m]))
                return false;
            for (unsigned j = 0; j < m; j++)
                if (g->members[j] == g->members[m])
                    return false;
        }
    }
    return true;
}

bool config_lists_valid(const sos_config_t *c) {
    if (c->key_count > CONFIG_MAX_KEYS)
        return false;
    // Used networks first; no password without a name.
    bool used = true;
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        const config_wifi_net_t *n = &c->wifi[i];
        if (!terminated(n->ssid, sizeof(n->ssid)) || !terminated(n->password, sizeof(n->password)))
            return false;
        if (!n->password[0] && config_wifi_has_psk(n))     // no key without a passphrase
            return false;
        if (n->wpa3 > 1 || (n->wpa3 && !n->password[0]))
            return false;
        if (!n->ssid[0]) {
            used = false;
            if (n->password[0])
                return false;
        } else if (!used || config_check_ssid(n->ssid) || config_check_password(n->password)) {
            return false;
        }
    }
    for (unsigned i = 0; i < c->key_count; i++)
        if (c->keys[i].len == 0 || c->keys[i].len > CONFIG_KEY_BLOB_MAX ||
            !terminated(c->keys[i].comment, sizeof(c->keys[i].comment)))
            return false;
    return users_valid(c) && groups_valid(c);
}

void config_defaults(sos_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    strcpy(cfg->hostname, CONFIG_DEFAULT_HOSTNAME);
}

// --- validation ---------------------------------------------------------------------------------

const char *config_check_ssid(const char *ssid) {
    size_t n = strlen(ssid);
    if (n == 0)
        return "SSID is empty";
    if (n > CONFIG_SSID_MAX)
        return "SSID is longer than 32 bytes";
    return NULL;
}

const char *config_check_password(const char *password) {
    size_t n = strlen(password);
    if (n == 0)
        return NULL;                                    // open network
    if (n < 8 || n > CONFIG_PASSWORD_MAX)
        return "WPA2 passphrase must be 8 to 63 characters";
    for (const char *p = password; *p; p++)
        if (*p < 0x20 || *p > 0x7e)
            return "passphrase must be printable ASCII";
    return NULL;
}

const char *config_check_hostname(const char *hostname) {
    size_t n = strlen(hostname);
    if (n == 0 || n > CONFIG_HOSTNAME_MAX)
        return "hostname must be 1 to 32 characters";
    if (hostname[0] == '-' || hostname[n - 1] == '-')
        return "hostname can't start or end with '-'";
    for (const char *p = hostname; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-'))
            return "hostname may only contain letters, digits and '-'";
    }
    return NULL;
}

const char *config_check_console_password(const char *password) {
    size_t n = strlen(password);
    if (n < CONFIG_CONSOLE_PW_MIN || n > CONFIG_CONSOLE_PW_MAX)
        return "the console password must be 8 to 64 characters";
    for (const char *p = password; *p; p++)
        if (*p < 0x20 || *p > 0x7e)
            return "the console password may only contain printable ASCII characters";
    return NULL;
}

const char *config_check_country(const char *country) {
    if (!country[0])
        return NULL;
    if (strlen(country) != 2 || country[0] < 'A' || country[0] > 'Z' || country[1] < 'A' ||
        country[1] > 'Z')
        return "country must be two capital letters (e.g. US), or empty for worldwide";
    return NULL;
}

unsigned config_wifi_retries(const sos_config_t *cfg) {
    return cfg->wifi_retries ? cfg->wifi_retries : CONFIG_WIFI_RETRIES_DEFAULT;
}

bool config_parse_wifi_retries(const char *s, uint8_t *out) {
    if (!strcmp(s, "default")) {
        *out = 0;
        return true;
    }
    unsigned n = 0, digits = 0;
    for (; *s >= '0' && *s <= '9' && digits < 3; s++, digits++)
        n = n * 10 + (unsigned)(*s - '0');
    if (*s || !digits || n < CONFIG_WIFI_RETRIES_MIN || n > CONFIG_WIFI_RETRIES_MAX)
        return false;
    *out = (uint8_t)n;
    return true;
}

const char *config_check_mac(const uint8_t mac[CONFIG_MAC_LEN]) {
    static const uint8_t none[CONFIG_MAC_LEN];
    if (!memcmp(mac, none, sizeof(none)))
        return "an address of all zeros is no device's";
    if (mac[0] & 1)
        return "that is a multicast or broadcast address: the first pair must be even";
    return NULL;
}

static int hex_digit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
         : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

bool config_parse_mac(const char *s, uint8_t out[CONFIG_MAC_LEN]) {
    uint8_t mac[CONFIG_MAC_LEN];
    char between = 0;
    for (unsigned i = 0; i < CONFIG_MAC_LEN; i++) {
        if (i) {
            if ((*s != ':' && *s != '-') || (between && *s != between))
                return false;
            between = *s++;
        }
        int high = hex_digit(*s), low = high < 0 ? -1 : hex_digit(s[1]);
        if (low < 0)
            return false;
        mac[i] = (uint8_t)(high << 4 | low);
        s += 2;
    }
    if (*s)
        return false;
    memcpy(out, mac, sizeof(mac));
    return true;
}

bool config_parse_ipv4(const char *s, uint8_t out[4]) {
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9')
            return false;
        unsigned v = 0, digits = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (unsigned)(*s++ - '0');
            if (++digits > 3 || v > 255)
                return false;
        }
        out[i] = (uint8_t)v;
        if (i < 3 && *s++ != '.')
            return false;
    }
    return *s == '\0';
}

static bool ipv4_zero(const uint8_t a[4]) {
    return !(a[0] | a[1] | a[2] | a[3]);
}

static uint32_t ipv4_u32(const uint8_t a[4]) {
    return (uint32_t)a[0] << 24 | (uint32_t)a[1] << 16 | (uint32_t)a[2] << 8 | a[3];
}

// Not an address a host can use: 0.0.0.0/8, 127.0.0.0/8, multicast and above.
static bool ipv4_reserved(const uint8_t a[4]) {
    return a[0] == 0 || a[0] == 127 || a[0] >= 224;
}

const char *config_check_dns_servers(const uint8_t servers[CONFIG_DNS_SERVERS][4]) {
    if (ipv4_zero(servers[0]) && !ipv4_zero(servers[1]))
        return "the second DNS server is set without the first";
    for (int i = 0; i < CONFIG_DNS_SERVERS; i++)
        if (!ipv4_zero(servers[i]) && ipv4_reserved(servers[i]))
            return "a DNS server must be a unicast address (not 0.x, 127.x or multicast)";
    return NULL;
}

const char *config_check_static_ip(const uint8_t addr[4], uint8_t prefix, const uint8_t gw[4]) {
    if (prefix == 0)
        return ipv4_zero(addr) && ipv4_zero(gw) ? NULL : "an address without a prefix length";
    if (prefix < 8 || prefix > 30)
        return "the prefix length must be 8 to 30";
    if (ipv4_reserved(addr))
        return "the address must be a unicast address (not 0.x, 127.x or multicast)";
    uint32_t mask = ~0u << (32 - prefix), a = ipv4_u32(addr), g = ipv4_u32(gw);
    if ((a & ~mask) == 0 || (a & ~mask) == ~mask)
        return "the address is the subnet's network or broadcast address";
    if ((g & mask) != (a & mask))
        return "the gateway must be inside the address's subnet";
    if (g == a || (g & ~mask) == 0 || (g & ~mask) == ~mask)
        return "the gateway must be another host on the subnet";
    return NULL;
}

const char *config_check_ntp_server(const char *server) {
    size_t n = strlen(server);
    if (n == 0 || n > CONFIG_NTP_SERVER_MAX)
        return "server must be 1 to 63 characters";
    if (server[0] == '.' || server[n - 1] == '.' || strstr(server, ".."))
        return "server name has an empty part ('..' or a '.' at either end)";
    for (const char *p = server; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '-' || c == '.'))
            return "server may only contain letters, digits, '-' and '.'";
    }
    return NULL;
}

// --- base64 -------------------------------------------------------------------------------------

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

int config_base64_decode(const char *in, size_t inlen, uint8_t *out, size_t outlen) {
    if (inlen % 4 != 0)
        return -1;
    size_t n = 0;
    for (size_t i = 0; i < inlen; i += 4) {
        int v[4], pad = 0;
        for (size_t k = 0; k < 4; k++) {
            char c = in[i + k];
            if (c == '=' && i + 4 == inlen && k >= 2) {
                v[k] = 0;
                pad++;
            } else if (pad || (v[k] = b64_value(c)) < 0) {
                return -1;                              // bad character, or data after '='
            }
        }
        uint32_t bits = (uint32_t)v[0] << 18 | (uint32_t)v[1] << 12 | (uint32_t)v[2] << 6 | (uint32_t)v[3];
        int bytes = 3 - pad;
        if (n + (size_t)bytes > outlen)
            return -1;
        for (int k = 0; k < bytes; k++)
            out[n++] = (uint8_t)(bits >> (16 - 8 * k));
    }
    return (int)n;
}

// --- keys ---------------------------------------------------------------------------------------

static const struct {
    const char *type;
    uint16_t blob_len;      // exact wire-format length for this type
} key_types[] = {
    { "ssh-ed25519", 4 + 11 + 4 + 32 },
    { "ecdsa-sha2-nistp256", 4 + 19 + 4 + 8 + 4 + 65 },
};

static uint32_t get_u32be(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

const char *config_key_parse(const char *line, config_key_t *key) {
    memset(key, 0, sizeof(*key));
    while (*line == ' ' || *line == '\t')
        line++;

    size_t tlen = strcspn(line, " \t");
    const char *b64 = line + tlen;
    while (*b64 == ' ' || *b64 == '\t')
        b64++;
    size_t blen = strcspn(b64, " \t\r\n");
    if (tlen == 0 || blen == 0)
        return "expected '<type> <base64-key> [comment]'";

    int type = -1;
    for (unsigned i = 0; i < sizeof(key_types) / sizeof(key_types[0]); i++)
        if (strlen(key_types[i].type) == tlen && !memcmp(line, key_types[i].type, tlen))
            type = (int)i;
    if (type < 0)
        return "unsupported key type (use ssh-ed25519 or ecdsa-sha2-nistp256)";

    int n = config_base64_decode(b64, blen, key->blob, sizeof(key->blob));
    if (n < 0)
        return "key data is not valid base64";
    // The blob starts with its own type name, which must match the one given in front of it.
    if ((size_t)n != key_types[type].blob_len || get_u32be(key->blob) != tlen ||
        memcmp(key->blob + 4, line, tlen) != 0) {
        memset(key, 0, sizeof(*key));
        return "key data doesn't match its type";
    }
    key->len = (uint16_t)n;

    const char *comment = b64 + blen;
    while (*comment == ' ' || *comment == '\t')
        comment++;
    size_t clen = strcspn(comment, "\r\n");
    while (clen > 0 && (comment[clen - 1] == ' ' || comment[clen - 1] == '\t'))
        clen--;
    if (clen > CONFIG_KEY_COMMENT_MAX)
        clen = CONFIG_KEY_COMMENT_MAX;
    memcpy(key->comment, comment, clen);
    return NULL;
}

const char *config_key_type(const config_key_t *key, char *buf, size_t buflen) {
    if (key->len < 4 || buflen == 0)
        return "?";
    uint32_t tlen = get_u32be(key->blob);
    if (tlen == 0 || tlen > key->len - 4u || tlen >= buflen)
        return "?";
    memcpy(buf, key->blob + 4, tlen);
    buf[tlen] = '\0';
    return buf;
}

bool config_key_find(const sos_config_t *cfg, const uint8_t *blob, size_t len) {
    return config_key_index(cfg, blob, len) >= 0;
}

int config_key_index(const sos_config_t *cfg, const uint8_t *blob, size_t len) {
    for (unsigned i = 0; i < cfg->key_count && i < CONFIG_MAX_KEYS; i++)
        if (cfg->keys[i].len == len && !memcmp(cfg->keys[i].blob, blob, len))
            return (int)i;
    return -1;
}

bool config_key_has_user(const config_key_t *key, uint16_t uid) {
    for (unsigned i = 0; i < key->uid_count && i < CONFIG_KEY_USERS_MAX; i++)
        if (key->uids[i] == uid)
            return true;
    return false;
}

bool config_key_listed(const sos_config_t *cfg, const uint8_t *blob, size_t len, uint16_t uid) {
    int i = config_key_index(cfg, blob, len);
    return i >= 0 && config_key_has_user(&cfg->keys[i], uid);
}

const char *config_key_add(sos_config_t *cfg, const config_key_t *key) {
    if (key->len == 0 || key->len > CONFIG_KEY_BLOB_MAX)
        return "invalid key";
    if (key->uid_count == 0 || key->uid_count > CONFIG_KEY_USERS_MAX)
        return "a key is trusted for at least one user";
    for (unsigned i = 0; i < key->uid_count; i++)
        if (key->uids[i] != CONFIG_UID_SUDO && !config_user_name(cfg, key->uids[i]))
            return "there is no such user";
    int at = config_key_index(cfg, key->blob, key->len);
    if (at < 0 && cfg->key_count >= CONFIG_MAX_KEYS)
        return "key list is full (8 keys)";
    // One already trusted gains the users it didn't have, and keeps its comment. Each user once, in
    // the order given. Made aside: a refusal changes nothing.
    config_key_t k = at < 0 ? *key : cfg->keys[at];
    if (at < 0) {
        memset(k.uids, 0, sizeof(k.uids));
        k.uid_count = 0;
    }
    for (unsigned i = 0; i < key->uid_count; i++) {
        if (config_key_has_user(&k, key->uids[i]))
            continue;
        if (k.uid_count >= CONFIG_KEY_USERS_MAX)    // root, 7 users and the mark: one too many
            return CONFIG_KEY_USERS_FULL;
        k.uids[k.uid_count++] = key->uids[i];
    }
    if (config_key_has_user(&k, CONFIG_UID_SUDO) && !key_has_ordinary(&k))
        return "+sudo needs a user other than root beside it";
    if (at < 0)
        at = cfg->key_count++;
    cfg->keys[at] = k;
    return NULL;
}

bool config_key_remove(sos_config_t *cfg, unsigned index) {
    if (index >= cfg->key_count)
        return false;
    memmove(&cfg->keys[index], &cfg->keys[index + 1],
            (cfg->key_count - index - 1) * sizeof(cfg->keys[0]));
    cfg->key_count--;
    memset(&cfg->keys[cfg->key_count], 0, sizeof(cfg->keys[0]));
    return true;
}

// Take uid out of the key's list, if it is there.
static void key_drop(config_key_t *k, uint16_t uid) {
    for (unsigned i = 0; i < k->uid_count && i < CONFIG_KEY_USERS_MAX; i++)
        if (k->uids[i] == uid) {
            memmove(&k->uids[i], &k->uids[i + 1], (k->uid_count - i - 1u) * sizeof(k->uids[0]));
            k->uids[--k->uid_count] = 0;
            return;
        }
}

bool config_key_remove_user(sos_config_t *cfg, unsigned index, uint16_t uid, bool *key_removed) {
    if (key_removed)
        *key_removed = false;
    if (index >= cfg->key_count || !config_key_has_user(&cfg->keys[index], uid))
        return false;
    config_key_t *k = &cfg->keys[index];
    key_drop(k, uid);
    if (!key_has_ordinary(k))           // "may sudo" goes with the last user other than root
        key_drop(k, CONFIG_UID_SUDO);
    if (k->uid_count == 0) {
        config_key_remove(cfg, index);
        if (key_removed)
            *key_removed = true;
    }
    return true;
}

// --- Wi-Fi networks ------------------------------------------------------------------------------

unsigned config_wifi_count(const sos_config_t *cfg) {
    unsigned n = 0;
    while (n < CONFIG_WIFI_NETS && cfg->wifi[n].ssid[0])
        n++;
    return n;
}

bool config_wifi_get(const sos_config_t *cfg, unsigned index, config_wifi_net_t *net) {
    if (index >= config_wifi_count(cfg))
        return false;
    *net = cfg->wifi[index];
    return true;
}

int config_wifi_find(const sos_config_t *cfg, const char *ssid) {
    unsigned n = config_wifi_count(cfg);
    for (unsigned i = 0; i < n; i++)
        if (!strcmp(cfg->wifi[i].ssid, ssid))
            return (int)i;
    return -1;
}

static void set_net(config_wifi_net_t *net, const char *ssid, const char *password) {
    memset(net, 0, sizeof(*net));
    strcpy(net->ssid, ssid);
    strcpy(net->password, password);
}

const char *config_wifi_add(sos_config_t *cfg, const char *ssid, const char *password) {
    const char *err = config_check_ssid(ssid);
    if (!err)
        err = config_check_password(password);
    if (err)
        return err;
    if (config_wifi_find(cfg, ssid) >= 0)
        return "that network is already saved";
    unsigned n = config_wifi_count(cfg);
    if (n == CONFIG_WIFI_NETS)
        return "the network list is full (5 networks)";
    set_net(&cfg->wifi[n], ssid, password);
    return NULL;
}

const char *config_wifi_set_first(sos_config_t *cfg, const char *ssid, const char *password) {
    const char *err = config_check_ssid(ssid);
    if (!err)
        err = config_check_password(password);
    if (err)
        return err;
    int dup = config_wifi_find(cfg, ssid);
    if (dup > 0)
        config_wifi_remove(cfg, (unsigned)dup);
    set_net(&cfg->wifi[0], ssid, password);
    return NULL;
}

bool config_wifi_remove(sos_config_t *cfg, unsigned index) {
    if (index >= config_wifi_count(cfg))
        return false;
    memmove(&cfg->wifi[index], &cfg->wifi[index + 1],
            (CONFIG_WIFI_NETS - index - 1) * sizeof(cfg->wifi[0]));
    wipe(&cfg->wifi[CONFIG_WIFI_NETS - 1], sizeof(cfg->wifi[0]));
    return true;
}

bool config_wifi_has_psk(const config_wifi_net_t *net) {
    uint8_t any = 0;
    for (unsigned i = 0; i < sizeof(net->psk); i++)
        any |= net->psk[i];
    return any != 0;
}

bool config_wifi_set_psk(sos_config_t *cfg, const char *ssid, const char *password,
                         const uint8_t psk[CONFIG_WIFI_PSK_LEN],
                         const uint8_t check[CONFIG_WIFI_PSK_CHECK_LEN]) {
    int i = config_wifi_find(cfg, ssid);
    config_wifi_net_t with = {0};
    memcpy(with.psk, psk, sizeof(with.psk));
    bool ok = i >= 0 && password[0] && !strcmp(cfg->wifi[i].password, password) &&
              config_wifi_has_psk(&with);
    if (ok) {
        memcpy(cfg->wifi[i].psk, psk, sizeof(cfg->wifi[i].psk));
        memcpy(cfg->wifi[i].psk_check, check, sizeof(cfg->wifi[i].psk_check));
    }
    wipe(&with, sizeof(with));
    return ok;
}

bool config_wifi_clear_psk(sos_config_t *cfg, const char *ssid) {
    int i = config_wifi_find(cfg, ssid);
    if (i < 0)
        return false;
    wipe(cfg->wifi[i].psk, sizeof(cfg->wifi[i].psk));
    wipe(cfg->wifi[i].psk_check, sizeof(cfg->wifi[i].psk_check));
    return true;
}

bool config_wifi_set_wpa3(sos_config_t *cfg, const char *ssid, const char *password) {
    int i = config_wifi_find(cfg, ssid);
    if (i < 0 || !password[0] || strcmp(cfg->wifi[i].password, password))
        return false;
    cfg->wifi[i].wpa3 = 1;
    return config_wifi_clear_psk(cfg, ssid);
}

bool config_wifi_prefer(sos_config_t *cfg, unsigned index) {
    if (index >= config_wifi_count(cfg))
        return false;
    config_wifi_net_t moved = cfg->wifi[index];
    memmove(&cfg->wifi[1], &cfg->wifi[0], index * sizeof(cfg->wifi[0]));
    cfg->wifi[0] = moved;
    wipe(&moved, sizeof(moved));
    return true;
}
