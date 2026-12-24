// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/config.h"

#include <string.h>

#include "core/config_priv.h"
#include "core/pins.h"

// --- format 3 (docs/design/config-format.md §3) -------------------------------------------------
//
// A stored record: this header, then the payload. The payload is the configuration's fields
// (config_tlv.c), plain or sealed (nonce, ciphertext, tag), with the header
// up to the CRC as the associated data: a sealed payload can't be moved under another header
// (an older sequence number, another schema), and in a sealed record the writer and the time
// are as authenticated as the rest. In a plain record they are as good as the CRC: they catch
// accidents, not tampering.
typedef struct {
    uint32_t magic;             // CONFIG_MAGIC
    uint16_t format;            // CONFIG_FORMAT_3
    uint16_t flags;             // FLAG_SEALED; the other bits 0
    uint32_t seq;               // higher = newer (compared with wrap-around)
    uint16_t schema;            // what the fields mean
    uint16_t min_schema;        // the oldest schema a reader must understand to use the record
    uint32_t payload_len;       // bytes stored after the header
    char writer[CONFIG_WRITER_LEN];     // who saved it (config_store_t.writer); zero-padded
    uint32_t saved_at;          // UTC seconds when saved, 0 if the clock wasn't set
    uint32_t crc;               // CRC-32 over everything before it and the payload as stored
} record_header_t;

#define FLAG_SEALED 0x1u
#define HEADER_LEN sizeof(record_header_t)
#define HEADER_AAD offsetof(record_header_t, crc)

_Static_assert(HEADER_LEN == 36 && HEADER_AAD == 32, "the header's layout is part of the format");
_Static_assert(offsetof(record_header_t, format) == CONFIG_FORMAT_OFFSET,
               "every format keeps its number at the same place");
// A record fits in one slot: CONFIG_TLV_WORST_CASE (checked below, and against
// config_tlv_worst_case() by tests/test_config.c); config_save() refuses one that wouldn't.
#define PAYLOAD_MAX (CONFIG_SLOT_SIZE - HEADER_LEN - SEALER_OVERHEAD)
_Static_assert(CONFIG_TLV_WORST_CASE <= PAYLOAD_MAX, "the longest payload fits a slot, sealed");

// The first schema this firmware reads: 11, the first field payload. Schema 10 (stage 1's raw
// struct) is no longer read since stage 5 of #351: such a record is a bad header.
#define SCHEMA_FIRST_F3 11

// Erased or blanked: these first bytes all 0xff, or all zero (what blank_slot writes; the same
// 16 bytes as before format 3, so slots blanked by older firmware still read as empty).
#define BLANK_LEN 16

// The migration chain: turn a configuration of schema `from` into CONFIG_SCHEMA, one step at a
// time (docs/design/config-format.md §3.2). Each step is a case: `case N:` turns schema N into
// N + 1. False if a step is missing or fails. A newer schema (loaded because its min_schema
// allows it) runs no step.
static bool migrate(sos_config_t *c, unsigned from) {
    (void)c;
    for (unsigned s = from; s < CONFIG_SCHEMA; s++) {
        switch (s) {
        case 11:
            // 11 -> 12: the SSH user name (tag 4) is retired; nothing reads it. Its value was
            // already left out at decoding.
            break;
        case 12:
            // 12 -> 13: users. The trusted keys of a schema 12 record (tag 5, retired) have no
            // user and nothing here guesses one, so they were dropped at decoding and counted
            // (docs/design/users.md §4.4). Everything else stays.
            break;
#ifdef SOS_TEST_CONFIG_SCHEMA_BUMP
        case 13:
            // 13 -> 14: test builds only (config.h); nothing changes.
            break;
#endif
        default:
            return false;
        }
    }
    return true;
}

// --- shared with the legacy reader (config_priv.h) ----------------------------------------------

void config_wipe(void *p, size_t len) {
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

void config_strip_plain(sos_config_t *c) {
    memset(c->owner_secret, 0, sizeof(c->owner_secret));
    c->console_iterations = 0;
    memset(c->console_salt, 0, sizeof(c->console_salt));
    memset(c->console_verifier, 0, sizeof(c->console_verifier));
}

static bool terminated(const char *s, size_t size) {
    return memchr(s, '\0', size) != NULL;
}

// A stored value that is unset (0) or within its range.
static bool unset_or_within(unsigned v, unsigned min, unsigned max) {
    return v == 0 || (v >= min && v <= max);
}

bool config_ext4_group_ok(const sos_config_t *c) {
    return c->ext4_group_mode <= CONFIG_EXT4_GROUP_MODE_MAX &&
           unset_or_within(c->ext4_group_kb, CONFIG_EXT4_GROUP_KB_MIN, CONFIG_EXT4_GROUP_KB_MAX) &&
           unset_or_within(c->ext4_group_ms, CONFIG_EXT4_GROUP_MS_MIN, CONFIG_EXT4_GROUP_MS_MAX) &&
           unset_or_within(c->ext4_group_blocks, CONFIG_EXT4_GROUP_BLOCKS_MIN,
                           CONFIG_EXT4_GROUP_BLOCKS_MAX);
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

bool config_sd_card_detect_ok(unsigned stored) {
    return stored == 0 ||
           (stored <= CONFIG_SD_CARD_DETECT_MAX && !pins_reserved(stored - 1));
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

typedef const char *(*name_rule_t)(const char *name, bool group);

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
static bool users_valid_table(const sos_config_t *c, name_rule_t rule) {
    if (c->user_count > CONFIG_MAX_USERS)
        return false;
    if (c->next_uid != 0 && (c->next_uid < CONFIG_UID_FIRST || c->next_uid > CONFIG_UID_EXHAUSTED))
        return false;
    for (unsigned i = 0; i < c->user_count; i++) {
        const config_user_t *u = &c->users[i];
        if (u->uid < CONFIG_UID_FIRST || u->uid > CONFIG_UID_LAST || c->next_uid <= u->uid ||
            !terminated(u->name, sizeof(u->name)) || rule(u->name, false))
            return false;
        for (unsigned j = 0; j < i; j++)
            if (c->users[j].uid == u->uid || !strcmp(c->users[j].name, u->name))
                return false;
    }
    return true;
}

// Is every key listed for at least one user, only for users that exist, none twice in a list,
// and no blob twice?
static bool users_valid_keys(const sos_config_t *c) {
    for (unsigned k = 0; k < c->key_count; k++) {
        const config_key_t *key = &c->keys[k];
        if (key->uid_count < 1 || key->uid_count > CONFIG_KEY_USERS_MAX)
            return false;
        for (unsigned i = 0; i < key->uid_count; i++) {
            if (!config_user_name(c, key->uids[i]))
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

static bool users_valid(const sos_config_t *c, name_rule_t rule) {
    return users_valid_table(c, rule) && users_valid_keys(c);
}

// Is every group as a record may hold it (docs/design/groups.md §4): a valid name that no user or
// other group has, a gid in range below next_uid that no user or other group has, and members
// that are users, none twice?
static bool groups_valid(const sos_config_t *c, name_rule_t rule) {
    if (c->group_count > CONFIG_MAX_GROUPS)
        return false;
    for (unsigned i = 0; i < c->group_count; i++) {
        const config_group_t *g = &c->groups[i];
        if (g->gid < CONFIG_UID_FIRST || g->gid > CONFIG_UID_LAST || c->next_uid <= g->gid ||
            !terminated(g->name, sizeof(g->name)) || rule(g->name, true) ||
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

// A decoded configuration's users and keys, as far as they break the rules above: the bad entry
// goes, not the record (design D6; docs/design/users.md §4.3). A user whose name breaks the
// rule or whose uid or name is there twice; a uid on a key that no user has (root aside); a key
// left with no uid, or one already there. And next_uid is brought above every uid the record names. Counts what
// went in *d; returns CONFIG_REPAIRED_FIELDS if anything did.
static unsigned users_repair(sos_config_t *c, config_dropped_t *d) {
    unsigned r = 0;
    unsigned kept = 0;
    // The next uid goes above every uid the record names, a dropped entry's too: it may have
    // been somebody's, and a uid isn't given out twice.
    unsigned floor = 0;
    for (unsigned i = 0; i < c->user_count; i++)
        if (c->users[i].uid >= CONFIG_UID_FIRST && c->users[i].uid <= CONFIG_UID_LAST &&
            c->users[i].uid >= floor)
            floor = c->users[i].uid + 1u;
    for (unsigned i = 0; i < c->user_count; i++) {
        const config_user_t *u = &c->users[i];
        bool ok = u->uid >= CONFIG_UID_FIRST && u->uid <= CONFIG_UID_LAST &&
                  !config_check_username(u->name);
        for (unsigned j = 0; ok && j < kept; j++)
            ok = c->users[j].uid != u->uid && strcmp(c->users[j].name, u->name);
        if (!ok) {
            d->bad_users++;
            r = CONFIG_REPAIRED_FIELDS;
            continue;
        }
        if (kept != i)
            c->users[kept] = *u;
        kept++;
    }
    for (unsigned i = kept; i < c->user_count; i++)
        memset(&c->users[i], 0, sizeof(c->users[i]));
    c->user_count = (uint8_t)kept;

    // The next uid: 0 or in range, and above every uid the record named.
    if (c->next_uid > CONFIG_UID_EXHAUSTED) {
        c->next_uid = CONFIG_UID_EXHAUSTED;     // a value no uid can follow: none are given out
        r = CONFIG_REPAIRED_FIELDS;
    } else if (c->next_uid != 0 && c->next_uid < CONFIG_UID_FIRST) {
        c->next_uid = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->next_uid < floor) {
        c->next_uid = (uint16_t)floor;
        r = CONFIG_REPAIRED_FIELDS;
    }

    unsigned keys = 0;
    for (unsigned k = 0; k < c->key_count; k++) {
        config_key_t *key = &c->keys[k];
        unsigned n = 0;
        for (unsigned i = 0; i < key->uid_count; i++) {
            bool ok = config_user_name(c, key->uids[i]) != NULL;
            for (unsigned j = 0; ok && j < n; j++)
                ok = key->uids[j] != key->uids[i];
            if (!ok) {
                d->bad_key_users++;
                r = CONFIG_REPAIRED_FIELDS;
                continue;
            }
            key->uids[n++] = key->uids[i];
        }
        for (unsigned i = n; i < CONFIG_KEY_USERS_MAX; i++)
            key->uids[i] = 0;
        key->uid_count = (uint8_t)n;
        bool twice = false;
        for (unsigned j = 0; j < keys && !twice; j++)
            twice = c->keys[j].len == key->len && !memcmp(c->keys[j].blob, key->blob, key->len);
        if (!n || twice) {
            d->bad_keys++;
            r = CONFIG_REPAIRED_FIELDS;
            continue;
        }
        if (keys != k)
            c->keys[keys] = *key;
        keys++;
    }
    for (unsigned k = keys; k < c->key_count; k++)
        memset(&c->keys[k], 0, sizeof(c->keys[k]));
    c->key_count = (uint8_t)keys;
    return r;
}

// A decoded configuration's groups, as far as they break the rules of groups_valid(): the bad
// entry goes, not the record (docs/design/groups.md §4). Runs after users_repair(), which settles
// the users the rules refer to. A group whose name is a user's or another group's, whose gid is
// out of range or a user's or another group's; a member that is no user or is there twice (that
// member only). And next_uid is brought above every gid the record names, a dropped group's too.
static unsigned groups_repair(sos_config_t *c, config_dropped_t *d) {
    unsigned r = 0, kept = 0, floor = 0;
    for (unsigned i = 0; i < c->group_count; i++)
        if (c->groups[i].gid >= CONFIG_UID_FIRST && c->groups[i].gid <= CONFIG_UID_LAST &&
            c->groups[i].gid >= floor)
            floor = c->groups[i].gid + 1u;
    for (unsigned i = 0; i < c->group_count; i++) {
        config_group_t *g = &c->groups[i];
        bool ok = g->gid >= CONFIG_UID_FIRST && g->gid <= CONFIG_UID_LAST &&
                  !config_check_groupname(g->name) && config_user_find(c, g->name) < 0 &&
                  !config_user_name(c, g->gid);
        for (unsigned j = 0; ok && j < kept; j++)
            ok = c->groups[j].gid != g->gid && strcmp(c->groups[j].name, g->name);
        if (!ok) {
            d->bad_groups++;
            r = CONFIG_REPAIRED_FIELDS;
            continue;
        }
        unsigned n = 0;
        for (unsigned m = 0; m < g->member_count; m++) {
            uint16_t uid = g->members[m];
            bool mok = uid >= CONFIG_UID_FIRST && config_user_name(c, uid) != NULL;
            for (unsigned j = 0; mok && j < n; j++)
                mok = g->members[j] != uid;
            if (!mok) {
                d->bad_group_members++;
                r = CONFIG_REPAIRED_FIELDS;
                continue;
            }
            g->members[n++] = uid;
        }
        for (unsigned m = n; m < CONFIG_GROUP_MEMBERS_MAX; m++)
            g->members[m] = 0;
        g->member_count = (uint8_t)n;
        if (kept != i)
            c->groups[kept] = *g;
        kept++;
    }
    for (unsigned i = kept; i < c->group_count; i++)
        memset(&c->groups[i], 0, sizeof(c->groups[i]));
    c->group_count = (uint8_t)kept;
    if (c->next_uid < floor) {
        c->next_uid = (uint16_t)floor;
        r = CONFIG_REPAIRED_FIELDS;
    }
    return r;
}

// Networks, keys, users and groups. as_stored: by the rules of the new settings store, where the
// first network must be valid too (here it may predate the checks) and a name needs only the right
// form. Used networks first, each one valid after the first; no password without an SSID, the first network
// included (loading clears a stray first password: repair_values).
static bool lists_valid(const sos_config_t *c, bool as_stored) {
    bool used = true;
    for (unsigned i = 0; i < CONFIG_WIFI_NETS; i++) {
        const config_wifi_net_t *n = &c->wifi[i];
        if (!terminated(n->ssid, sizeof(n->ssid)) || !terminated(n->password, sizeof(n->password)))
            return false;
        if (!n->ssid[0]) {
            used = false;
            if (n->password[0])
                return false;
        } else if (!used ||
                   ((as_stored || i > 0) &&
                    (config_check_ssid(n->ssid) || config_check_password(n->password)))) {
            return false;
        }
    }
    for (unsigned i = 0; i < c->key_count; i++)
        if (c->keys[i].len == 0 || c->keys[i].len > CONFIG_KEY_BLOB_MAX ||
            !terminated(c->keys[i].comment, sizeof(c->keys[i].comment)))
            return false;
    name_rule_t rule = as_stored ? name_stored : name_check;
    return users_valid(c, rule) && groups_valid(c, rule);
}

bool config_lists_valid(const sos_config_t *c) {
    return c->key_count <= CONFIG_MAX_KEYS && lists_valid(c, true);
}

// Is a configuration within bounds? (config_priv.h)
bool config_contents_valid(const sos_config_t *c) {
    if (c->ntp_sync_hours > CONFIG_NTP_SYNC_HOURS_MAX || c->wifi_powersave > 1 ||
        c->log_rotate_days > CONFIG_LOG_ROTATE_DAYS_MAX ||
        c->log_rotate_minute > CONFIG_LOG_ROTATE_MINUTE_MAX || c->key_count > CONFIG_MAX_KEYS ||
        !config_sd_card_detect_ok(c->sd_card_detect) || !config_ext4_group_ok(c) ||
        !config_clocks_ok(c))
        return false;
    if (!terminated(c->ntp_server, sizeof(c->ntp_server)) ||
        (c->ntp_server[0] && config_check_ntp_server(c->ntp_server)) ||
        !terminated(c->tz_name, sizeof(c->tz_name)) ||
        !terminated(c->tz_rule, sizeof(c->tz_rule)) ||
        !terminated(c->wifi_country, sizeof(c->wifi_country)) ||
        config_check_country(c->wifi_country) || !terminated(c->hostname, sizeof(c->hostname)))
        return false;
    if (config_check_dns_servers(c->dns_servers) ||
        config_check_static_ip(c->ip_addr, c->ip_prefix, c->ip_gateway))
        return false;
    if (c->console_iterations != 0 && (c->console_iterations < CONFIG_CONSOLE_ITERATIONS_MIN ||
                                       c->console_iterations > CONFIG_CONSOLE_ITERATIONS_MAX))
        return false;
    if (!terminated(c->console_password, sizeof(c->console_password)) ||
        (c->console_password[0] && config_check_console_password(c->console_password)))
        return false;
    return lists_valid(c, false);
}



// --- records ------------------------------------------------------------------------------------

// Working space too big for the stack: where slot_inspect() decodes a record into a
// configuration to check it, and where config_save() encodes the payload it seals (up to a
// slot's worth: config_tlv_worst_case()). Never both at once (loads and saves are
// single-threaded, and config_save() is done with it before it reads the slot back), and wiped
// after each use: it holds the configuration in the clear.
static union {
    sos_config_t cfg;
    uint8_t bytes[CONFIG_SLOT_SIZE];
} scratch;

// A slot's worth of bytes: where config_save() builds the record it writes, and where
// slot_inspect() opens a sealed payload (a field one to decode it, a newer firmware's to know
// that it opens). Same rules as the scratch: never both at once, wiped.
static union {
    uint8_t bytes[CONFIG_SLOT_SIZE];
} io;

// Values out of their bounds in a decoded configuration: each field goes back to its default
// (design D6), and CONFIG_REPAIRED_FIELDS says so. The checks are the ones config_contents_valid()
// makes before a save, where any of them refuses the save.
// (hostname: repair_fields() at load, with its own bit.)
static unsigned repair_values(sos_config_t *c) {
    unsigned r = 0;
    if (c->ntp_sync_hours > CONFIG_NTP_SYNC_HOURS_MAX) {
        c->ntp_sync_hours = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->ntp_server[0] && config_check_ntp_server(c->ntp_server)) {
        memset(c->ntp_server, 0, sizeof(c->ntp_server));
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (config_check_dns_servers(c->dns_servers)) {             // back to DHCP's (#610)
        memset(c->dns_servers, 0, sizeof(c->dns_servers));
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (config_check_static_ip(c->ip_addr, c->ip_prefix, c->ip_gateway)) {
        memset(c->ip_addr, 0, sizeof(c->ip_addr));
        memset(c->ip_gateway, 0, sizeof(c->ip_gateway));
        c->ip_prefix = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->wifi_powersave > 1) {
        c->wifi_powersave = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->rtc_offset < CONFIG_RTC_OFFSET_MIN || c->rtc_offset > CONFIG_RTC_OFFSET_MAX) {
        c->rtc_offset = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (config_check_country(c->wifi_country)) {
        memset(c->wifi_country, 0, sizeof(c->wifi_country));
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->console_password[0] && config_check_console_password(c->console_password)) {
        memset(c->console_password, 0, sizeof(c->console_password));
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->glitch_detector > CONFIG_GLITCH_DETECTOR_MAX) {
        c->glitch_detector = CONFIG_GLITCH_DETECTOR_DEFAULT;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->temp_offset < -CONFIG_TEMP_OFFSET_MAX || c->temp_offset > CONFIG_TEMP_OFFSET_MAX) {
        c->temp_offset = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (!config_sd_card_detect_ok(c->sd_card_detect)) {
        c->sd_card_detect = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->log_rotate_days > CONFIG_LOG_ROTATE_DAYS_MAX) {
        c->log_rotate_days = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->ext4_group_mode > CONFIG_EXT4_GROUP_MODE_MAX) {
        c->ext4_group_mode = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (!unset_or_within(c->ext4_group_kb, CONFIG_EXT4_GROUP_KB_MIN, CONFIG_EXT4_GROUP_KB_MAX)) {
        c->ext4_group_kb = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (!unset_or_within(c->ext4_group_ms, CONFIG_EXT4_GROUP_MS_MIN, CONFIG_EXT4_GROUP_MS_MAX)) {
        c->ext4_group_ms = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (!unset_or_within(c->ext4_group_blocks, CONFIG_EXT4_GROUP_BLOCKS_MIN,
                         CONFIG_EXT4_GROUP_BLOCKS_MAX)) {
        c->ext4_group_blocks = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (!unset_or_within(c->sd_clock, CONFIG_SD_CLOCK_MIN, CONFIG_SD_CLOCK_MAX)) {
        c->sd_clock = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (!sys_clock_ok(c->sys_clock)) {
        c->sys_clock = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (!unset_or_within(c->psram_clock, CONFIG_PSRAM_CLOCK_MIN, CONFIG_PSRAM_CLOCK_MAX)) {
        c->psram_clock = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (!unset_or_within(c->wifi_clock, CONFIG_WIFI_CLOCK_MIN, CONFIG_WIFI_CLOCK_MAX)) {
        c->wifi_clock = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    if (c->log_rotate_minute > CONFIG_LOG_ROTATE_MINUTE_MAX) {
        c->log_rotate_minute = 0;
        r = CONFIG_REPAIRED_FIELDS;
    }
    // A first password without a first network (tag 2 without tag 1): dropped, as config_save()
    // refuses it (Reviewer, #370).
    if (!c->wifi[0].ssid[0] && c->wifi[0].password[0]) {
        memset(c->wifi[0].password, 0, sizeof(c->wifi[0].password));
        r = CONFIG_REPAIRED_FIELDS;
    }
    // The other networks: each valid one kept, in order; none without a first network.
    unsigned kept = 0;
    for (unsigned i = 0; i < CONFIG_WIFI_EXTRA; i++) {
        config_wifi_net_t *n = &c->wifi[1 + i];
        if (!n->ssid[0])
            continue;
        if (!c->wifi[0].ssid[0] || config_check_ssid(n->ssid) || config_check_password(n->password)) {
            r = CONFIG_REPAIRED_FIELDS;
            continue;
        }
        if (kept != i)
            c->wifi[1 + kept] = *n;
        kept++;
    }
    for (unsigned i = kept; i < CONFIG_WIFI_EXTRA; i++)
        memset(&c->wifi[1 + i], 0, sizeof(c->wifi[1 + i]));
    return r;
}

static bool bytes_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

// The console password's verifier is three fields that only make sense together: none of them
// (no password), or iterations in range with a salt and a verifier. Anything else isn't
// repaired field by field: dropping the iterations alone would unlock the console, dropping
// the salt or the verifier alone would lock it for good. The record is refused instead
// (design §4.1).
static bool verifier_consistent(const sos_config_t *c) {
    bool salt = !bytes_zero(c->console_salt, sizeof(c->console_salt));
    bool verifier = !bytes_zero(c->console_verifier, sizeof(c->console_verifier));
    if (c->console_iterations == 0)
        return !salt && !verifier;
    return salt && verifier && c->console_iterations >= CONFIG_CONSOLE_ITERATIONS_MIN &&
           c->console_iterations <= CONFIG_CONSOLE_ITERATIONS_MAX;
}

// Open a sealed record's payload into io: true if it opens (plaintext payload_len -
// SEALER_OVERHEAD bytes). The caller wipes io.
static bool open_payload(const config_store_t *store, const uint8_t *record, uint32_t payload_len) {
    return store->sealer->open(store->sealer->ctx, record, HEADER_AAD, record + HEADER_LEN,
                               payload_len, io.bytes);
}

// A format 3 record (the magic and CONFIG_FORMAT_3 checked): its kind, *info from the header.
// For PLAIN and SEALED, *tmp holds the configuration (schema info->schema, checked; fields of a
// newer schema this firmware doesn't know in tmp->carry) and *repaired gets the
// CONFIG_REPAIRED_FIELDS bit if fields were set back to their defaults (and d what was left out
// of the users and keys); otherwise *tmp is wiped.
static config_slot_kind_t f3_inspect(const config_store_t *store, const uint8_t *record,
                                     config_slot_info_t *info, sos_config_t *tmp,
                                     config_dropped_t *d) {
    record_header_t h;
    memcpy(&h, record, sizeof(h));
    info->sealed = (h.flags & FLAG_SEALED) != 0;
    info->length = h.payload_len > UINT16_MAX ? UINT16_MAX : (uint16_t)h.payload_len;
    info->schema = h.schema;
    info->min_schema = h.min_schema;
    memcpy(info->writer, h.writer, CONFIG_WRITER_LEN);
    info->writer[CONFIG_WRITER_LEN] = 0;
    info->saved_at = h.saved_at;
    info->seq = h.seq;
    memset(tmp, 0, sizeof(*tmp));
    // Flags this firmware doesn't know are checked once the schema is known (below): newer
    // firmware may define one, and its record must still be kept (§3.3).
    if (h.payload_len > CONFIG_SLOT_SIZE - HEADER_LEN || h.min_schema == 0 ||
        h.min_schema > h.schema || h.schema < SCHEMA_FIRST_F3 ||
        (info->sealed && h.payload_len < SEALER_OVERHEAD))
        return CONFIG_SLOT_BAD_HEADER;
    uint32_t crc = config_crc_update(0, record, HEADER_AAD);
    if (h.crc != config_crc_update(crc, record + HEADER_LEN, h.payload_len))
        return CONFIG_SLOT_BAD_CRC;
    bool sealed = info->sealed;
    if (!sealed && store->refuse_plain)
        return CONFIG_SLOT_REFUSED;
    if (sealed && !store->sealer)
        return CONFIG_SLOT_UNOPENED;

    bool newer = h.schema > CONFIG_SCHEMA;
    if (newer && (h.min_schema > CONFIG_SCHEMA || (h.flags & ~FLAG_SEALED))) {
        // Newer firmware's, and not for this firmware to use: kept, not loaded (§3.3). Its
        // min_schema says this firmware can't read it, or it uses a flag this firmware doesn't
        // know. A sealed one must open first: only a record made with this board's key is
        // protected.
        if (sealed) {
            bool opens = open_payload(store, record, h.payload_len);
            config_wipe(&io, sizeof(io));
            if (!opens)
                return CONFIG_SLOT_UNOPENED;
        }
        return CONFIG_SLOT_NEWER;
    }
    if (h.flags & ~FLAG_SEALED)
        return CONFIG_SLOT_BAD_HEADER;

    // Schema 11 and later (a newer one whose min_schema this firmware meets): fields.
    const uint8_t *payload = record + HEADER_LEN;
    size_t len = h.payload_len;
    if (sealed) {
        if (!open_payload(store, record, h.payload_len)) {
            config_wipe(&io, sizeof(io));
            return CONFIG_SLOT_UNOPENED;
        }
        payload = io.bytes;
        len = h.payload_len - SEALER_OVERHEAD;
    }
    unsigned r = 0;
    memset(d, 0, sizeof(*d));
    int rc = config_tlv_decode(payload, len, sealed, tmp, &r, d);
    if (sealed)
        config_wipe(&io, sizeof(io));
    if (rc == CONFIG_TLV_OK && !verifier_consistent(tmp))
        rc = CONFIG_TLV_BAD;
    if (rc == CONFIG_TLV_OK)
        r |= repair_values(tmp) | users_repair(tmp, d) | groups_repair(tmp, d);
    // A newer firmware's record this firmware can't take exactly as it is (its lists grew, a
    // field grew or holds a value only the newer firmware allows, its fields don't fit in
    // carry[]) is kept and not used: loading it repaired would write the change back under the
    // newer schema, and calling it invalid would let a save overwrite it and roll back to the
    // older slot (Reviewer, #366).
    if (newer && (rc != CONFIG_TLV_OK || r)) {
        config_wipe(tmp, sizeof(*tmp));
        return CONFIG_SLOT_NEWER;
    }
    if (rc != CONFIG_TLV_OK) {
        config_wipe(tmp, sizeof(*tmp));
        return CONFIG_SLOT_INVALID;
    }
    if (newer) {
        tmp->carry_schema = h.schema;
        tmp->carry_min_schema = h.min_schema;
    }
    d->repaired = r;
    return sealed ? CONFIG_SLOT_SEALED : CONFIG_SLOT_PLAIN;
}

// What a slot holds (config_slot_info): one of config_slot_kind_t, with *info the header's
// fields. A record is PLAIN or SEALED only if its header and CRC check out, it opens (a sealed
// one), its contents are within bounds and it migrates to CONFIG_SCHEMA; a plain record in a
// store that refuses them is REFUSED, a sealed one in a store without a sealer UNOPENED. *out
// (if not NULL) gets the configuration of a PLAIN or SEALED record, migrated, with the fields a
// shorter record lacks as 0; otherwise nothing of the record leaves this function (the scratch
// is wiped).
static config_slot_kind_t slot_inspect(const config_store_t *store, unsigned slot,
                                       config_slot_info_t *info, sos_config_t *out,
                                       config_dropped_t *dropped) {
    sos_config_t *tmp = &scratch.cfg;
    config_dropped_t d;
    memset(&d, 0, sizeof(d));
    const uint8_t *record = store->read(store->ctx, slot);
    memset(info, 0, sizeof(*info));
    uint32_t magic;
    memcpy(&magic, record, sizeof(magic));
    if (magic != CONFIG_MAGIC) {
        bool ones = true, zeros = true;
        for (size_t i = 0; i < BLANK_LEN; i++) {
            ones = ones && record[i] == 0xff;
            zeros = zeros && record[i] == 0;
        }
        return info->kind = ones || zeros ? CONFIG_SLOT_EMPTY : CONFIG_SLOT_JUNK;
    }
    uint16_t format;
    memcpy(&format, record + CONFIG_FORMAT_OFFSET, sizeof(format));
    info->format = format;
    config_slot_kind_t kind;
    unsigned from;
    if (format == CONFIG_FORMAT_LEGACY_PLAIN || format == CONFIG_FORMAT_LEGACY_SEALED) {
        // Firmware before format 3: no longer read (stage 5 of #351). Its header's length,
        // sequence number and kind are reported (state-dump; the scrub erases a plain one),
        // nothing of the payload is looked at.
        uint16_t length;
        memcpy(&length, record + 6, sizeof(length));
        memcpy(&info->seq, record + 8, sizeof(info->seq));
        info->length = length;
        info->sealed = format == CONFIG_FORMAT_LEGACY_SEALED;
        return info->kind = CONFIG_SLOT_BAD_HEADER;
    }
    if (format == CONFIG_FORMAT_3) {
        kind = f3_inspect(store, record, info, tmp, &d);
        from = info->schema;
    } else {
        return info->kind = CONFIG_SLOT_BAD_HEADER;
    }
    if ((kind == CONFIG_SLOT_PLAIN || kind == CONFIG_SLOT_SEALED) && !migrate(tmp, from))
        kind = CONFIG_SLOT_INVALID;
    if ((kind == CONFIG_SLOT_PLAIN || kind == CONFIG_SLOT_SEALED) && out) {
        memcpy(out, tmp, sizeof(*out));
        if (dropped)
            *dropped = d;
    }
    config_wipe(&scratch, sizeof(scratch));
    return info->kind = kind;
}

// What a slot holds that this store can use: nothing, a plain record or a sealed one.
static int stored_kind(config_slot_kind_t kind) {
    return kind == CONFIG_SLOT_PLAIN    ? CONFIG_STORED_PLAIN
         : kind == CONFIG_SLOT_SEALED ? CONFIG_STORED_SEALED
                                      : CONFIG_STORED_NONE;
}

static bool seq_newer(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) > 0;
}

// A plain record's header (any format), valid or not: it may hold a password.
static bool plain_header(const config_slot_info_t *info) {
    return info->format == CONFIG_FORMAT_LEGACY_PLAIN ||
           (info->format == CONFIG_FORMAT_3 && !info->sealed);
}

typedef struct {
    config_slot_info_t info[2];
    int kind[2];                // CONFIG_STORED_*
    int newest;                 // the slot holding the record to use, or -1
    // The sequence number for the next save: above every usable record and every record from
    // newer firmware, so that after an upgrade back the latest save wins.
    uint32_t next_seq;
} slots_t;

static bool counts_for_seq(config_slot_kind_t kind) {
    return kind == CONFIG_SLOT_PLAIN || kind == CONFIG_SLOT_SEALED || kind == CONFIG_SLOT_NEWER;
}

// Which record is the current one (config_in_use), and the next sequence number.
static void scan(const config_store_t *store, slots_t *s) {
    for (unsigned i = 0; i < 2; i++) {
        slot_inspect(store, i, &s->info[i], NULL, NULL);
        s->kind[i] = stored_kind(s->info[i].kind);
    }
    s->newest = config_in_use(s->info);
    bool c0 = counts_for_seq(s->info[0].kind), c1 = counts_for_seq(s->info[1].kind);
    if (c0 && c1)
        s->next_seq = (seq_newer(s->info[1].seq, s->info[0].seq) ? s->info[1].seq
                                                                  : s->info[0].seq) + 1;
    else if (c0 || c1)
        s->next_seq = s->info[c0 ? 0 : 1].seq + 1;
    else
        s->next_seq = 1;
}

// Between two of the same kind, the higher sequence number. Between a plain and a sealed one,
// the plain one, whatever the numbers: once a configuration is sealed its plain copy is erased,
// so a plain record next to a sealed one was written afterwards, by older firmware after a
// downgrade (which starts numbering at 1 again) or by provisioning. (Or the sealing was
// interrupted before the erase: then both hold the same configuration.) A store that refuses
// plain records never gets here with one: slot_inspect() reports them REFUSED. Records from
// newer firmware are never in use.
int config_in_use(const config_slot_info_t info[2]) {
    bool v0 = info[0].kind == CONFIG_SLOT_PLAIN || info[0].kind == CONFIG_SLOT_SEALED;
    bool v1 = info[1].kind == CONFIG_SLOT_PLAIN || info[1].kind == CONFIG_SLOT_SEALED;
    if (v0 && v1 && info[0].kind != info[1].kind)
        return info[0].kind == CONFIG_SLOT_PLAIN ? 0 : 1;
    if (v0 && v1)
        return seq_newer(info[1].seq, info[0].seq) ? 1 : 0;
    return v0 ? 0 : v1 ? 1 : -1;
}

void config_slot_info(const config_store_t *store, unsigned slot, config_slot_info_t *out) {
    slot_inspect(store, slot & 1u, out, NULL, NULL);
}

const char *config_slot_kind_name(config_slot_kind_t kind) {
    switch (kind) {
    case CONFIG_SLOT_EMPTY:      return "empty";
    case CONFIG_SLOT_JUNK:       return "junk";
    case CONFIG_SLOT_BAD_HEADER: return "bad header";
    case CONFIG_SLOT_BAD_CRC:    return "bad CRC";
    case CONFIG_SLOT_REFUSED:    return "refused plain";
    case CONFIG_SLOT_UNOPENED:   return "doesn't open";
    case CONFIG_SLOT_INVALID:    return "out of bounds";
    case CONFIG_SLOT_PLAIN:      return "plain";
    case CONFIG_SLOT_SEALED:     return "sealed";
    case CONFIG_SLOT_NEWER:      return "newer firmware";
    }
    return "?";
}

bool config_newer_present(const config_store_t *store, config_slot_info_t *out) {
    for (unsigned i = 0; i < 2; i++) {
        config_slot_info_t info;
        slot_inspect(store, i, &info, NULL, NULL);
        if (info.kind == CONFIG_SLOT_NEWER) {
            if (out)
                *out = info;
            return true;
        }
    }
    return false;
}

bool config_needs_upgrade(const config_store_t *store) {
    slots_t s;
    scan(store, &s);
    if (s.newest < 0)
        return false;
    const config_slot_info_t *in_use = &s.info[s.newest];
    if (in_use->schema >= CONFIG_SCHEMA)
        return false;
    // The save would go in place (config_save): the other slot holds a record from newer
    // firmware. Then the record in use is the only copy older images can read, and an
    // unattended rewrite at boot would risk it for nothing: this firmware reads it as it is.
    return s.info[1 - s.newest].kind != CONFIG_SLOT_NEWER;
}

void config_defaults(sos_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    strcpy(cfg->hostname, CONFIG_DEFAULT_HOSTNAME);
}

int config_stored(const config_store_t *store) {
    slots_t s;
    scan(store, &s);
    return s.newest < 0 ? CONFIG_STORED_NONE : s.kind[s.newest];
}

// A field the record stores but setup and mkconfig refuse the value of (config_check_*): its
// default instead, so the same configuration isn't refused when typed and accepted when loaded.
// The rest of the record loads; dropping all of it would lose the Wi-Fi networks and the keys
// over one field. Returns the CONFIG_REPAIRED_* bits of what it replaced.
static unsigned repair_fields(sos_config_t *cfg) {
    unsigned repaired = 0;
    if (config_check_hostname(cfg->hostname)) {
        memset(cfg->hostname, 0, sizeof(cfg->hostname));
        strcpy(cfg->hostname, CONFIG_DEFAULT_HOSTNAME);
        repaired |= CONFIG_REPAIRED_HOSTNAME;
    }
    return repaired;
}

bool config_load_dropped(const config_store_t *store, sos_config_t *cfg, uint32_t *seq,
                         config_dropped_t *dropped) {
    slots_t s;
    config_defaults(cfg);
    config_dropped_t d;
    memset(&d, 0, sizeof(d));
    if (dropped)
        *dropped = d;
    scan(store, &s);
    config_slot_info_t info;
    if (s.newest < 0 || stored_kind(slot_inspect(store, (unsigned)s.newest, &info, cfg, &d)) ==
                            CONFIG_STORED_NONE) {
        config_defaults(cfg);
        return false;
    }
    d.repaired |= repair_fields(cfg);
    if (dropped)
        *dropped = d;
    // This byte was padding before it became rtc_offset. A value out of range can only be left
    // over from that, so it means "none" instead of making the whole record invalid.
    if (cfg->rtc_offset < CONFIG_RTC_OFFSET_MIN || cfg->rtc_offset > CONFIG_RTC_OFFSET_MAX)
        cfg->rtc_offset = 0;
    // The same for the glitch detector setting, also a former padding byte: out of range means
    // "not chosen", which is the default.
    if (cfg->glitch_detector > CONFIG_GLITCH_DETECTOR_MAX)
        cfg->glitch_detector = CONFIG_GLITCH_DETECTOR_DEFAULT;
    // And the temperature calibration: out of range means uncalibrated.
    if (cfg->temp_offset < -CONFIG_TEMP_OFFSET_MAX || cfg->temp_offset > CONFIG_TEMP_OFFSET_MAX)
        cfg->temp_offset = 0;
    if (seq)
        *seq = info.seq;
    return true;
}

bool config_load_repaired(const config_store_t *store, sos_config_t *cfg, uint32_t *seq,
                          unsigned *repaired) {
    config_dropped_t d;
    bool ok = config_load_dropped(store, cfg, seq, &d);
    if (repaired)
        *repaired = ok ? d.repaired : 0;
    return ok;
}

bool config_load(const config_store_t *store, sos_config_t *cfg, uint32_t *seq) {
    return config_load_repaired(store, cfg, seq, NULL);
}

// Replace a slot with an invalid header (BLANK_LEN zeroes) and nothing else. True only if the
// slot then reads that way: the write erases the whole slot first, so what was there is gone.
static bool blank_slot(const config_store_t *store, unsigned slot) {
    static const uint8_t blank[BLANK_LEN];      // zeroes: an invalid header
    if (!store->write(store->ctx, slot, blank, sizeof(blank)))
        return false;
    const uint8_t *now = store->read(store->ctx, slot);
    if (memcmp(now, blank, sizeof(blank)) != 0)
        return false;
    for (size_t i = BLANK_LEN; i < CONFIG_SLOT_SIZE; i++)
        if (now[i] != 0xff)
            return false;
    return true;
}

bool config_sealed_unopened(const config_store_t *store) {
    slots_t s;
    scan(store, &s);
    return s.info[0].kind == CONFIG_SLOT_UNOPENED || s.info[1].kind == CONFIG_SLOT_UNOPENED;
}

bool config_scrub_plain(const config_store_t *store) {
    if (!store->sealer)
        return true;
    slots_t s;
    scan(store, &s);
    bool clean = true;
    for (unsigned i = 0; i < 2; i++) {
        // Anything with a plain record's header: it may hold a password.
        if (!plain_header(&s.info[i]))
            continue;
        // Not a plain record this store would load: that one is the current configuration
        // (see scan) and goes only when config_save() has stored it sealed. Not one from newer
        // firmware either: those are kept (§3.3). And only when the other slot holds the
        // configuration sealed: never erase the only copy.
        if (s.info[i].kind == CONFIG_SLOT_NEWER)
            continue;
        if (s.kind[i] == CONFIG_STORED_NONE && s.kind[1 - i] == CONFIG_STORED_SEALED &&
            blank_slot(store, i))
            continue;
        clean = false;
    }
    return clean;
}

static bool write_record(const config_store_t *store, const slots_t *sp, unsigned target,
                         size_t len, uint16_t schema, uint16_t min_schema);

bool config_save(const config_store_t *store, const sos_config_t *cfg) {
    // Contents out of bounds are refused before anything is written: a record would load them
    // as defaults (design D6), so the previous configuration stays instead.
    if (!config_contents_valid(cfg) || !verifier_consistent(cfg))
        return false;
    slots_t s;
    scan(store, &s);
    bool newer0 = s.info[0].kind == CONFIG_SLOT_NEWER, newer1 = s.info[1].kind == CONFIG_SLOT_NEWER;
    if (newer0 && newer1)
        return false;                   // both kept for newer firmware (§3.3)
    unsigned target = s.newest == 0 ? 1 : 0;
    if (target == 0 ? newer0 : newer1)
        target = 1 - target;            // replaces the record in use: the newer one stays

    bool sealed = store->sealer != NULL;
    // The payload: the configuration's fields, without those this kind of record never holds
    // (the owner secret and verifier plain, the console password sealed: config_tlv.c), and
    // the fields carried for newer firmware. Plain straight into the record; sealed into the
    // scratch first. slot_inspect() (in scan() above) is done with the scratch, and it is wiped
    // again before slot_inspect() checks the write below.
    memset(&io, 0xff, sizeof(io));
    size_t len = sealed ? config_tlv_encode(cfg, true, scratch.bytes, PAYLOAD_MAX)
                        : config_tlv_encode(cfg, false, io.bytes + HEADER_LEN, PAYLOAD_MAX);
    if (len == SIZE_MAX) {
        config_wipe(&scratch, sizeof(scratch));
        config_wipe(&io, sizeof(io));
        return false;
    }
    // With fields carried for a newer schema, the record keeps that schema (and its
    // min_schema): newer firmware finds its fields as it wrote them, beside this firmware's.
    uint16_t schema = cfg->carry_schema > CONFIG_SCHEMA ? cfg->carry_schema : CONFIG_SCHEMA;
    uint16_t min_schema = cfg->carry_min_schema > CONFIG_SCHEMA_MIN_WRITE
                              ? cfg->carry_min_schema : CONFIG_SCHEMA_MIN_WRITE;
    if (schema == CONFIG_SCHEMA)
        min_schema = CONFIG_SCHEMA_MIN_WRITE;
    return write_record(store, &s, target, len, schema, min_schema);
}

// Write the record whose payload (len bytes) is ready: in the scratch for a sealed store, in io
// after the header for a plain one. Header, seal, CRC, write to `target`, read it back; then,
// stored sealed, erase a plain record in the other slot (unless a newer firmware's). The
// scratch and io are wiped. False if anything failed (the slot may then hold a torn record,
// which doesn't load).
static bool write_record(const config_store_t *store, const slots_t *sp, unsigned target,
                         size_t len, uint16_t schema, uint16_t min_schema) {
    const slots_t s = *sp;
    bool sealed = store->sealer != NULL;
    record_header_t h = {
        .magic = CONFIG_MAGIC,
        .format = CONFIG_FORMAT_3,
        .flags = sealed ? FLAG_SEALED : 0,
        .seq = s.next_seq,
        .schema = schema,
        .min_schema = min_schema,
        .payload_len = (uint32_t)(len + (sealed ? SEALER_OVERHEAD : 0)),
        .saved_at = store->now ? store->now() : 0,
    };
    if (store->writer)
        // Zero-padded (h is zeroed), unterminated when the name fills it.
        memcpy(h.writer, store->writer, strnlen(store->writer, sizeof(h.writer)));
    memcpy(io.bytes, &h, HEADER_LEN);
    if (sealed) {
        bool ok = store->sealer->seal(store->sealer->ctx, io.bytes, HEADER_AAD, scratch.bytes,
                                      len, io.bytes + HEADER_LEN);
        config_wipe(&scratch, sizeof(scratch));
        if (!ok) {
            config_wipe(&io, sizeof(io));
            return false;
        }
    }
    uint32_t crc = config_crc_update(0, io.bytes, HEADER_AAD);
    h.crc = config_crc_update(crc, io.bytes + HEADER_LEN, h.payload_len);
    memcpy(io.bytes, &h, HEADER_LEN);

    bool ok = store->write(store->ctx, target, io.bytes, HEADER_LEN + h.payload_len);
    config_wipe(&io, sizeof(io));
    if (!ok)
        return false;
    config_slot_info_t back;
    config_slot_kind_t want = sealed ? CONFIG_SLOT_SEALED : CONFIG_SLOT_PLAIN;
    if (slot_inspect(store, target, &back, NULL, NULL) != want || back.seq != h.seq)
        return false;
    // The configuration is now stored sealed: the plain record it came from (from older
    // firmware or provisioning), in the other slot, must not stay readable. If this fails or
    // power is lost first, the plain record is still the current one at the next boot (see
    // scan) and is sealed again. A plain record from newer firmware is kept (§3.3).
    // A blank that fails is a failed save: at the next boot the plain record wins, without
    // what this save added. An owner secret made for this save would then be gone, with every
    // card encrypted under it (#561, the #372 rule): say so now.
    unsigned other = 1 - target;
    if (sealed && plain_header(&s.info[other]) && s.info[other].kind != CONFIG_SLOT_NEWER)
        return blank_slot(store, other);
    return true;
}

bool config_save_new_owner(const config_store_t *store, sos_config_t *cfg,
                           bool (*random)(void *ctx, uint8_t *out, size_t len), void *ctx,
                           bool *made) {
    if (made)
        *made = false;
    // Only a sealed record holds an owner secret: with no sealer it couldn't be stored.
    bool make = random && store->sealer &&
                bytes_zero(cfg->owner_secret, sizeof(cfg->owner_secret));
    if (make && !random(ctx, cfg->owner_secret, sizeof(cfg->owner_secret))) {
        config_wipe(cfg->owner_secret, sizeof(cfg->owner_secret));
        make = false;                   // saved without one, as before
    }
    bool ok = config_save(store, cfg);
    if (make && !ok)
        config_wipe(cfg->owner_secret, sizeof(cfg->owner_secret));    // not stored: not kept
    if (made)
        *made = make && ok;
    return ok;
}

// `config reset` in one decisive write (#411): first the empty configuration (the defaults: no
// network, no keys, no owner secret) is saved above every record, so from that write on a power
// cut leaves either it or nothing, never the configuration being reset. Then the slot holding
// the old record is blanked, then the empty record's. Every firmware that reads field records
// (stage 2 on) loads the empty record as it is, so the reset holds across a downgrade too.
// Only when nothing is loadable, or the empty record can't be written (both slots kept for
// newer firmware, sealing refused, a failed write), are the slots just blanked, as before.
bool config_erase(const config_store_t *store) {
    slots_t s;
    scan(store, &s);
    bool newer0 = s.info[0].kind == CONFIG_SLOT_NEWER, newer1 = s.info[1].kind == CONFIG_SLOT_NEWER;
    unsigned first = 0;                 // the slot blanked first
    if (s.newest >= 0 && !(newer0 && newer1)) {
        unsigned target = s.newest == 0 ? 1 : 0;
        if (target == 0 ? newer0 : newer1)
            target = 1 - target;
        // The empty configuration's only field: the hostname's default (tag 3), so that a
        // board left with it doesn't log a repaired hostname.
        static const uint8_t empty[] = { 3, 0, sizeof(CONFIG_DEFAULT_HOSTNAME) - 1, 0,
                                         's', 'o', 's' };
        _Static_assert(sizeof(CONFIG_DEFAULT_HOSTNAME) == 4, "the payload spells it out");
        bool sealed = store->sealer != NULL;
        memset(&io, 0xff, sizeof(io));
        memcpy(sealed ? scratch.bytes : io.bytes + HEADER_LEN, empty, sizeof(empty));
        if (write_record(store, &s, target, sizeof(empty), CONFIG_SCHEMA,
                         CONFIG_SCHEMA_MIN_WRITE))
            first = 1 - target;         // the old record's slot first, the empty record last
        else
            first = 1 - (unsigned)s.newest;     // the record in use last: a cut between the
                                                // two leaves it, not an older one
    }
    return blank_slot(store, first) && blank_slot(store, 1 - first);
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
        if (!config_user_name(cfg, key->uids[i]))
            return "there is no such user";
    int at = config_key_index(cfg, key->blob, key->len);
    if (at < 0) {
        if (cfg->key_count >= CONFIG_MAX_KEYS)
            return "key list is full (8 keys)";
        at = cfg->key_count++;
        cfg->keys[at] = *key;
        config_key_t *k = &cfg->keys[at];
        // Each user once, in the order given.
        unsigned n = 0;
        for (unsigned i = 0; i < key->uid_count; i++) {
            bool seen = false;
            for (unsigned j = 0; j < n; j++)
                seen = seen || k->uids[j] == key->uids[i];
            if (!seen)
                k->uids[n++] = key->uids[i];
        }
        for (unsigned i = n; i < CONFIG_KEY_USERS_MAX; i++)
            k->uids[i] = 0;
        k->uid_count = (uint8_t)n;
        return NULL;
    }
    // Already trusted: the key gains the users it didn't have, and keeps its comment.
    config_key_t *k = &cfg->keys[at];
    for (unsigned i = 0; i < key->uid_count; i++)
        if (!config_key_has_user(k, key->uids[i]))
            k->uids[k->uid_count++] = key->uids[i];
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

bool config_key_remove_user(sos_config_t *cfg, unsigned index, uint16_t uid, bool *key_removed) {
    if (key_removed)
        *key_removed = false;
    if (index >= cfg->key_count || !config_key_has_user(&cfg->keys[index], uid))
        return false;
    config_key_t *k = &cfg->keys[index];
    unsigned at = 0;
    while (k->uids[at] != uid)
        at++;
    memmove(&k->uids[at], &k->uids[at + 1], (k->uid_count - at - 1u) * sizeof(k->uids[0]));
    k->uid_count--;
    k->uids[k->uid_count] = 0;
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
    config_wipe(&cfg->wifi[CONFIG_WIFI_NETS - 1], sizeof(cfg->wifi[0]));
    return true;
}

bool config_wifi_prefer(sos_config_t *cfg, unsigned index) {
    if (index >= config_wifi_count(cfg))
        return false;
    config_wifi_net_t moved = cfg->wifi[index];
    memmove(&cfg->wifi[1], &cfg->wifi[0], index * sizeof(cfg->wifi[0]));
    cfg->wifi[0] = moved;
    config_wipe(&moved, sizeof(moved));
    return true;
}
