// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Persistent device configuration: Wi-Fi network and power saving, hostname, users, trusted SSH
// public keys (each listed for one or more users), time sync, approved TLS roots.
//
// Stored as one record in two alternating flash slots (A/B), sealed on the device (see "storage"
// below; the format is docs/design/config-format.md). Each save goes to the slot not
// holding the current record, with a higher sequence number; loading picks the valid record with
// the highest sequence number, so a power cut during a save leaves the previous version in place.
// Storage is reached through config_store_t so the logic runs (and is tested) without flash.
//
// Pure C: no Pico SDK or wolfSSL dependency.

#ifndef SOS_CONFIG_H
#define SOS_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/sealer.h"

#define CONFIG_SSID_MAX      32     // 802.11 SSID limit
#define CONFIG_PASSWORD_MAX  63     // WPA2 passphrase limit
#define CONFIG_HOSTNAME_MAX  32
#define CONFIG_DEFAULT_HOSTNAME "sos"
#define CONFIG_MAX_KEYS      8
// Users (docs/design/users.md §4.1): root is implicit (uid 0, never stored) and up to 7 others
// are kept. A key can be listed for root and for every other user.
#define CONFIG_MAX_USERS     7
#define CONFIG_KEY_USERS_MAX (1 + CONFIG_MAX_USERS)
#define CONFIG_USER_NAME_MAX 16
// Groups (docs/design/groups.md §3, §4): up to 8, with names of 1 to 12 characters and up to 7
// members each. A group's gid comes from the same counter as the uids (next_uid), so it is never a
// uid.
#define CONFIG_MAX_GROUPS    8
#define CONFIG_GROUP_NAME_MAX 12
#define CONFIG_GROUP_MEMBERS_MAX CONFIG_MAX_USERS
#define CONFIG_UID_ROOT      0
#define CONFIG_UID_FIRST     1000       // the first uid given out
#define CONFIG_UID_LAST      65533      // the last one: 65534 is "nobody" (users.md §7), 65535 no uid
#define CONFIG_UID_EXHAUSTED 65534      // what next_uid holds once uid 65533 has been given out
#define CONFIG_KEY_BLOB_MAX  128    // SSH wire-format public key (Ed25519 51, ECDSA P-256 104)
#define CONFIG_KEY_COMMENT_MAX 40
#define CONFIG_NTP_SYNC_HOURS_MAX 720       // 30 days
#define CONFIG_LOG_ROTATE_DAYS_DEFAULT 7     // a week
#define CONFIG_LOG_ROTATE_DAYS_MAX 365
#define CONFIG_LOG_ROTATE_MINUTE_MAX 1439   // 23:59
#define CONFIG_NTP_SERVER_MAX 63
#define CONFIG_DNS_SERVERS 2                // static resolvers (#610), lwIP's DNS_MAX_SERVERS
#define CONFIG_TZ_NAME_MAX 39             // tz/zones.bundle's names and rules fit (tools/tz-bundle.sh)
#define CONFIG_TZ_RULE_MAX 63
#define CONFIG_CERTS_HASH_LEN 32    // SHA-256
#define CONFIG_RTC_OFFSET_MIN (-64)
#define CONFIG_RTC_OFFSET_MAX 63
#define CONFIG_TEMP_OFFSET_MAX 150          // tenths of a degree: the chip temperature's
                                            // calibration is at most 15.0 degrees either way
#define CONFIG_SYS_CLOCK_LAST 2             // sys_clock: the last place in core/clocks.c's list
// Of what is stored: only ever loosened (core/settab.h). A stricter limit goes where it is used.
#define CONFIG_PSRAM_CLOCK_MIN 32           // psram_clock: MHz. Lower needs a divider over 7 at 218
#define CONFIG_PSRAM_CLOCK_MAX 109          // MHz, whose sample delay doesn't fit its field
#define CONFIG_WIFI_CLOCK_MIN 5             // wifi_clock: MHz
#define CONFIG_WIFI_CLOCK_MAX 50
#define CONFIG_SD_CLOCK_MIN 10              // sd_clock: 1 to 75 MHz, in tenths
#define CONFIG_SD_CLOCK_MAX 750
#define CONFIG_SD_CARD_DETECT_MAX 30        // sd_card_detect: GPIO29 plus one
// Write grouping over ext4 (docs/design/ext4.md §16; fs/fs_ext4.h has the same ranges, which
// fs/ext4_card.c checks). The mode as stored: 0 = not chosen (the default, which is
// CONFIG_EXT4_GROUP_SYNC), then off, grouped with closes that commit, grouped with closes that
// don't.
#define CONFIG_EXT4_GROUP_OFF        1
#define CONFIG_EXT4_GROUP_CLOSE      2
#define CONFIG_EXT4_GROUP_SYNC       3
#define CONFIG_EXT4_GROUP_MODE_MAX   3
#define CONFIG_EXT4_GROUP_KB_MIN     16
#define CONFIG_EXT4_GROUP_KB_MAX     4096
#define CONFIG_EXT4_GROUP_MS_MIN     100
#define CONFIG_EXT4_GROUP_MS_MAX     30000
#define CONFIG_EXT4_GROUP_BLOCKS_MIN 4
#define CONFIG_EXT4_GROUP_BLOCKS_MAX 64
#define CONFIG_OWNER_SECRET_LEN 32
#define CONFIG_CONSOLE_PW_MIN 8
#define CONFIG_CONSOLE_PW_MAX 64
#define CONFIG_CONSOLE_SALT_LEN 16
#define CONFIG_CONSOLE_VERIFIER_LEN 32
// Of what is stored: only ever loosened (core/settab.h). A stricter limit goes where it is used.
#define CONFIG_CONSOLE_ITERATIONS_MIN 1000      // as core/pwverify.h accepts
#define CONFIG_CONSOLE_ITERATIONS_MAX 1000000
// sos_config_t.glitch_detector as stored: 0 = not chosen, which means the default (armed at the
// highest sensitivity); 1..4 = armed at sensitivity 0..3; 5..8 = watching at sensitivity 0..3;
// 9 = off. config_glitch_mode() turns that into what core/glitchdet.h takes.
#define CONFIG_GLITCH_DETECTOR_DEFAULT 0
#define CONFIG_GLITCH_DETECTOR_OFF     9
#define CONFIG_GLITCH_DETECTOR_MAX     9
#define CONFIG_GLITCH_DEFAULT_MODE     4        // armed at sensitivity 3
// Room for fields from newer firmware this firmware carries without knowing them (carry[]).
#define CONFIG_CARRY_MAX 1024
// Saved Wi-Fi networks: the first and up to four others.
#define CONFIG_WIFI_EXTRA 4
#define CONFIG_WIFI_NETS  (1 + CONFIG_WIFI_EXTRA)

// A trusted key: it may log in as the users it is listed for, at least one (docs/design/
// users.md §4.2). A key left with no user is removed.
typedef struct {
    uint16_t len;                               // blob length; 0 = unused entry
    uint8_t blob[CONFIG_KEY_BLOB_MAX];          // as in authorized_keys, base64-decoded
    char comment[CONFIG_KEY_COMMENT_MAX + 1];   // a label for the key ("laptop"), not a person
    uint8_t uid_count;                          // how many of uids[] are used
    uint16_t uids[CONFIG_KEY_USERS_MAX];        // the users it is listed for: 0 is root; in the order given
} config_key_t;

// A user other than root: a stable uid and a name (config_check_username()).
typedef struct {
    uint16_t uid;                               // CONFIG_UID_FIRST.. ; 0 = unused entry
    char name[CONFIG_USER_NAME_MAX + 1];
} config_user_t;

// A group (docs/design/groups.md §3): a stable gid, a name (config_check_groupname()) and the uids of
// its members, users other than root. A group may have no members.
typedef struct {
    uint16_t gid;                               // CONFIG_UID_FIRST.. from next_uid; 0 = unused entry
    uint8_t member_count;                       // how many of members[] are used
    char name[CONFIG_GROUP_NAME_MAX + 1];
    uint16_t members[CONFIG_GROUP_MEMBERS_MAX]; // in the order they joined
} config_group_t;

// A Wi-Fi network: SSID (empty = unused entry) and passphrase (empty = open network).
typedef struct {
    char ssid[CONFIG_SSID_MAX + 1];
    char password[CONFIG_PASSWORD_MAX + 1];
} config_wifi_net_t;

// The configuration as the firmware uses it. Since schema 11 nothing stores this struct as it
// is (records hold its fields, config_tlv.c), so fields may be added, moved or changed here.
typedef struct {
    // The saved Wi-Fi networks, in the order they are preferred: wifi[0] is the first (empty
    // SSID = no network configured). Used entries come first. Edit them with the
    // config_wifi_*() functions, which keep that so.
    config_wifi_net_t wifi[CONFIG_WIFI_NETS];
    char hostname[CONFIG_HOSTNAME_MAX + 1];
    uint8_t key_count;
    config_key_t keys[CONFIG_MAX_KEYS];
    // The users besides root, in the order they were made; used entries come first. Edit them
    // with the config_user_*() functions. next_uid is the uid the next user gets: 0 = not yet
    // given out (CONFIG_UID_FIRST). It only goes up, so a removed user's uid is never given to
    // someone else while this configuration lives (docs/design/users.md §4.1); use
    // config_next_uid().
    uint8_t user_count;
    config_user_t users[CONFIG_MAX_USERS];
    uint16_t next_uid;
    // The groups, in the order they were made; used entries come first. Edit them with the
    // config_group_*() functions. A group's gid is taken from next_uid too (docs/design/groups.md §3).
    uint8_t group_count;
    config_group_t groups[CONFIG_MAX_GROUPS];
    uint16_t ntp_sync_hours;                    // periodic NTS sync interval; 0 = off
    char ntp_server[CONFIG_NTP_SERVER_MAX + 1]; // NTS-KE server; empty = build default (SOS_NTS_SERVER)
    // SHA-256 of the approved /certs/roots.pem (extra TLS roots on the SD card); all zero = none.
    uint8_t certs_hash[CONFIG_CERTS_HASH_LEN];
    uint8_t wifi_powersave;                     // 1 = Wi-Fi power saving on; 0 = off (default)
    // RTC calibration: the PCF8523 offset register's value, -64..63 steps of 4.34 ppm; positive
    // slows the RTC. 0 = none. This byte was padding (zero) in records saved before it had a
    // use, so those load as "none", and the record's length doesn't change.
    int8_t rtc_offset;
    // Two capital letters (ISO 3166, e.g. "US"): the radio rules to follow. Empty = the chip's
    // worldwide set, which is allowed everywhere but may perform worse.
    char wifi_country[4];
    // The owner secret: random bytes that tie the SD cards this board encrypts to this
    // configuration (files/cardkey.h). All zero = none yet. It exists only in a sealed record:
    // a plain record never carries one (it's zeroed on load and on a plain save), so a
    // configuration that arrives plain gets a new owner. Erasing the configuration destroys it.
    // Never shown, logged or exported.
    uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN];
    // The console password, as its verifier (core/pwverify.h): the password is asked for
    // before the console takes any command. console_iterations 0 = no password set. Like the
    // owner secret these three exist only in a sealed record (zeroed when a plain record
    // loads, never written plain): the verifier is keyed with a key from the board's root
    // secret, so nothing outside the board can make one.
    uint32_t console_iterations;
    uint8_t console_salt[CONFIG_CONSOLE_SALT_LEN];
    uint8_t console_verifier[CONFIG_CONSOLE_VERIFIER_LEN];
    // The other way round: only in a plain record. The provisioning tool puts the console
    // password to set here; the board turns it into the verifier when it seals the record,
    // and it is never written sealed (zeroed before sealing). Empty = none given.
    char console_password[CONFIG_CONSOLE_PW_MAX + 1];
    // The glitch detector, set up by software at boot (core/glitchdet.h): 0 = the default
    // (armed at the highest sensitivity), 1..4 = armed at sensitivity 0..3 (a trigger resets
    // the board), 5..8 = watching at sensitivity 0..3 (a trigger is only logged), 9 = off.
    // Not protection (see glitchdet.h). This byte was padding (zero) in records saved before it
    // had a use, so those load as the default and the record's length doesn't change.
    uint8_t glitch_detector;
    // The chip temperature's calibration (`temp cal`, core/sensors.h): tenths of a degree added
    // to every reading, -CONFIG_TEMP_OFFSET_MAX..CONFIG_TEMP_OFFSET_MAX; 0 = uncalibrated. These
    // two bytes were padding (zero) in every record saved before they had a use, so those load
    // as uncalibrated and the record's length doesn't change: firmware without the field still
    // reads a record that has it.
    int16_t temp_offset;
    // Log file rotation (core/logfile.h): every log_rotate_days days (0 = the default,
    // CONFIG_LOG_ROTATE_DAYS_DEFAULT), at log_rotate_minute minutes after midnight UTC (0 to
    // 1439; 0 = 00:00, the default).
    uint16_t log_rotate_days;
    uint16_t log_rotate_minute;
    // The time zone shown on screen (#240): its IANA name ("Europe/Madrid") and the POSIX rule
    // tz/zones.bundle gave for it ("CET-1CEST,M3.5.0,M10.5.0/3", time/tzrule.h). Both empty: UTC.
    // Only shown times use it; everything stored stays UTC. A rule that doesn't parse shows UTC.
    char tz_name[CONFIG_TZ_NAME_MAX + 1];
    char tz_rule[CONFIG_TZ_RULE_MAX + 1];
    // The SD socket's card-detect switch (#191, files/sdcard.h): the GPIO it reaches plus one
    // (16 = GPIO15, the PiCowbell's pin with SJ1 closed), 0 = not wired. Plus one because a field
    // at 0 isn't stored: GPIO0 would read as "not wired". The firmware can't tell an open SJ1 from
    // a socket with no card, so it's set per board (provisioning, or `sd detect` on the console).
    uint8_t sd_card_detect;
    // Static network settings (#610), IPv4 addresses as their four bytes in order (192.168.1.5
    // is {192, 168, 1, 5}); all zero = not set. dns_servers: resolvers used instead of the DHCP
    // lease's (the second may be unset). ip_prefix 0 = DHCP; otherwise ip_addr/ip_prefix with
    // ip_gateway, and no DHCP at all (docs/configuration.md).
    uint8_t dns_servers[CONFIG_DNS_SERVERS][4];
    uint8_t ip_addr[4];
    uint8_t ip_prefix;
    uint8_t ip_gateway[4];
    // Scheduled tasks (#673, cron/cron.h): 1 = `cron off`, kept across reboots; 0 = on.
    uint8_t cron_off;
    // Write grouping over ext4 (#1324, docs/design/ext4.md §16; `sd group`): the mode
    // (CONFIG_EXT4_GROUP_*), and a group's limits: the file data written into it in KB, its age
    // in ms, the changed blocks it holds. 0 in any of them = not set, which means the board's
    // default (fs/ext4_card.c: closes don't commit, 256 KB, 1 s, 16 blocks on the Plus 2 W and
    // 8 on the Pico 2 W).
    uint8_t ext4_group_mode;
    uint8_t ext4_group_blocks;
    uint16_t ext4_group_kb;
    uint16_t ext4_group_ms;
    // The most the SD card's SPI clock may be, in tenths of a MHz (`clocks sd`,
    // docs/design/clocks.md): 0 = not set, the default of 25 MHz.
    uint16_t sd_clock;
    // The system clock and how far it has been proven (core/clocks.h: clocks_sys_*()), and the
    // most the PSRAM's and the Wi-Fi chip's buses may run at, in MHz. 0 = not set, the default.
    // They are used at boot only.
    uint8_t sys_clock;
    uint8_t psram_clock;
    uint8_t wifi_clock;
    // Not in use yet: `httpd on` and the console on the UART are in the feature record until the
    // settings store of docs/design/settings-store.md takes over (core/setrecords.c).
    uint8_t httpd_on;
    uint8_t console_uart;
    // Everything above is the configuration. What follows isn't a setting: it is what a
    // record from newer firmware held that this firmware doesn't know (fields with tags it has
    // no entry for), carried through load and save unchanged so that newer firmware finds them
    // again (docs/design/config-format.md §4, option C; design D5). Empty for records this
    // firmware or older firmware wrote. Never shown; config_defaults() clears it.
    uint16_t carry_schema;              // that record's schema and min_schema (0: none)
    uint16_t carry_min_schema;
    uint16_t carry_len;                 // bytes used in carry[]
    uint8_t carry[CONFIG_CARRY_MAX];    // the unknown fields, as stored (tag, length, value)
} sos_config_t;

// The stored setting as glitchdet_start() and glitchdet_apply() take it: 0 = off, 1..4 = armed
// at sensitivity 0..3, 5..8 = watching at sensitivity 0..3.
static inline unsigned config_glitch_mode(unsigned stored) {
    if (stored == CONFIG_GLITCH_DETECTOR_OFF)
        return 0;
    return stored >= 1 && stored <= 8 ? stored : CONFIG_GLITCH_DEFAULT_MODE;
}

// --- storage ------------------------------------------------------------------------------------

#define CONFIG_SLOT_SIZE 4096               // one flash sector per slot

// The schema this firmware reads and writes: what the fields of a record mean
// (docs/design/config-format.md §3, §4.1). Records are written as format 3 with this schema;
// older schemas load through the migration chain in config.c. A newer one loads if its
// min_schema is at most this (its unknown fields carried, see carry[]), else it is kept and not
// loaded (CONFIG_SLOT_NEWER). Schema 11: tag-length-value; 12: the same fields without the
// retired SSH user name (tag 4), which no reader needs (#351 stage 3). A schema 11 reader can
// still use a schema 12 record: min_schema stays 11. 13: users, and keys that are listed for
// users (docs/design/users.md §4.3): the meaning of a trusted key changed, so min_schema is 13
// and older firmware keeps the record and starts unconfigured; a schema 12 record loads with
// its keys dropped (§4.4). Records from before the field payload (formats 1/2, and format 3
// schema 10) are not read since stage 5 of #351: bad headers.
#ifndef SOS_TEST_CONFIG_SCHEMA_BUMP
#define CONFIG_SCHEMA 13
// The oldest schema a reader must understand to use what this firmware writes: 13, the first
// with users (a reader that doesn't know them must not use the keys).
#define CONFIG_SCHEMA_MIN_WRITE 13
#else
// TEST BUILDS ONLY (-DSOS_TEST_CONFIG_SCHEMA_BUMP=ON, refused without SOS_TEST_COMMANDS and in
// release builds): reads and writes schema 14 with min_schema 14, the same fields as 13, so
// that every normal image sees its records as a newer firmware's (CONFIG_SLOT_NEWER). It exists
// to put a board in the downgrade-guard state without flashing an image below the board floor
// (#372).
#define CONFIG_SCHEMA 14
#define CONFIG_SCHEMA_MIN_WRITE 14
#endif
#define CONFIG_WRITER_LEN 8                 // the writer field: the firmware's commit, cut short

typedef struct {
    // Contents of slot 0 or 1 (CONFIG_SLOT_SIZE bytes; erased flash reads as 0xff).
    const uint8_t *(*read)(void *ctx, unsigned slot);
    // Replace slot 0 or 1 with len bytes of data (len <= CONFIG_SLOT_SIZE). True on success.
    bool (*write)(void *ctx, unsigned slot, const void *data, size_t len);
    void *ctx;
    // How records are sealed (the device: AES-256-GCM under a key derived from the root secret,
    // core/seal.h). NULL: records are saved plain and sealed ones can't be read (the host
    // provisioning tool, which has no key).
    const sealer_t *sealer;
    // Don't load plain records. For a secured board, where anyone can write the flash over USB
    // and a plain record would be a way to inject a configuration. An open board loads them
    // (records from older firmware, provisioning images) and seals them: see config_save().
    bool refuse_plain;
    // Who writes: up to CONFIG_WRITER_LEN characters stored in each record's header (the
    // firmware's commit, "mkconfig"); NULL = none.
    const char *writer;
    // UTC seconds now, for the header's saved_at, or 0 if the clock isn't set. NULL = always 0.
    uint32_t (*now)(void);
} config_store_t;

// What the newest usable record is.
enum { CONFIG_STORED_NONE, CONFIG_STORED_PLAIN, CONFIG_STORED_SEALED };
int config_stored(const config_store_t *store);

// What one slot holds, for the `config` health check and `health state-dump`. It reports the
// slot's kind, header fields and sequence number ONLY, never the record's contents: a sealed
// record is opened (with the store's sealer, to know whether it opens) into the buffer loading
// uses, and wiped there.
typedef enum {
    CONFIG_SLOT_EMPTY,          // header all 0xff (erased) or all zero (blanked by config_erase)
    CONFIG_SLOT_JUNK,           // no magic, and not empty
    CONFIG_SLOT_BAD_HEADER,     // the magic, with an unknown version or length
    CONFIG_SLOT_BAD_CRC,
    CONFIG_SLOT_REFUSED,        // a plain record, CRC right, in a store that refuses them
    CONFIG_SLOT_UNOPENED,       // sealed, CRC right, doesn't open (or the store has no sealer)
    CONFIG_SLOT_INVALID,        // opens, but its contents are out of bounds
    CONFIG_SLOT_PLAIN,          // a plain record this store loads
    CONFIG_SLOT_SEALED,         // a sealed record this store loads
    // Intact (CRC right; a sealed one opens) but written by newer firmware, with a schema this
    // firmware can't read. Not loaded, and never written over except by config_erase()
    // (`config reset`): docs/design/config-format.md §3.3.
    CONFIG_SLOT_NEWER,
} config_slot_kind_t;

typedef struct {
    config_slot_kind_t kind;
    // From the header, meaningful from BAD_HEADER on:
    uint16_t format;            // 3; 1 or 2 for a legacy header (not read: BAD_HEADER)
    bool sealed;                // the header says sealed
    // The header's length: format 3, the bytes stored after the header (sealed: with the nonce
    // and tag); legacy, the configuration's bytes.
    uint16_t length;
    uint16_t schema;            // format 3 only (else 0)
    uint16_t min_schema;        // format 3 only (else 0)
    char writer[CONFIG_WRITER_LEN + 1];     // format 3 only (else empty); NUL-terminated
    uint32_t saved_at;          // format 3 only: UTC seconds, 0 = clock not set
    uint32_t seq;               // meaningful from BAD_CRC on
} config_slot_info_t;

void config_slot_info(const config_store_t *store, unsigned slot, config_slot_info_t *out);

// The slot config_load() takes, from the two slots' info: a plain record before a sealed one
// whatever the sequence numbers (see config_load), else the higher sequence number. -1: none.
int config_in_use(const config_slot_info_t info[2]);

// "empty", "bad CRC", "sealed", ...
const char *config_slot_kind_name(config_slot_kind_t kind);

// True if a slot holds a record from newer firmware (CONFIG_SLOT_NEWER); *out (if not NULL)
// gets that slot's info (the first such slot).
bool config_newer_present(const config_store_t *store, config_slot_info_t *out);

// True if the record config_load() takes was written with an older schema (below CONFIG_SCHEMA)
// and saving it again would go to the other slot:
// settings_init() then saves it again at once, so it is stored as this firmware writes and the
// old record stays beside it (design D3, §3.4). False when the other slot holds a record from
// newer firmware: that save would replace the old record in place, its only copy older images
// can read, so it isn't made at boot.
// (A record that is only plain, or has no owner secret, is still saved at boot by
// settings_init(): those saves are needed, in place or not.)
bool config_needs_upgrade(const config_store_t *store);

// Is sd_card_detect's stored value usable: 0 (not wired), or a GPIO plus one that exists and
// that isn't one of SOS's fixed pins (core/pins.h: pins_reserved())? Out of it: invalid at save,
// repaired to 0 at load.
bool config_sd_card_detect_ok(unsigned stored);
// The write-grouping fields: each unset (0) or within its range (CONFIG_EXT4_GROUP_*).
bool config_ext4_group_ok(const sos_config_t *c);
bool config_clocks_ok(const sos_config_t *c);     // sys_clock, psram_clock, wifi_clock, sd_clock

// Defaults: hostname "sos", no Wi-Fi, no keys.
void config_defaults(sos_config_t *cfg);

// Load the current record: the valid one with the highest sequence number, except that a
// plain record a store accepts comes before a sealed one whatever the numbers (it was written
// after the sealing: by older firmware after a downgrade, or by provisioning). Returns false (and leaves *cfg as defaults) if neither slot
// holds one. *seq, if not NULL, receives the record's sequence number.
bool config_load(const config_store_t *store, sos_config_t *cfg, uint32_t *seq);

// config_load(), and *repaired (if not NULL) gets which fields of the loaded record were
// replaced by their defaults, as CONFIG_REPAIRED_* bits (0 if none, and when false is returned).
// A field is replaced when setup and mkconfig would refuse its value (config_check_*): an empty
// or invalid hostname becomes "sos". The rest of the record loads as stored. Fields where empty is a valid value (Wi-Fi SSID and passphrase, NTP server,
// country) are not touched here.
#define CONFIG_REPAIRED_HOSTNAME 0x1u
// A schema 11 record: some other field held a value out of its bounds (or of the wrong size)
// and loads as its default; the rest loads as stored (design D6).
#define CONFIG_REPAIRED_FIELDS   0x4u
bool config_load_repaired(const config_store_t *store, sos_config_t *cfg, uint32_t *seq,
                          unsigned *repaired);

// What loading left out of a record, for the boot log. A user or a key entry that is bad is
// dropped by itself (and CONFIG_REPAIRED_FIELDS is set); the keys of a record from before users
// are dropped whole, each counted in old_keys, since nothing says whom they were for
// (docs/design/users.md §4.4).
typedef struct {
    unsigned repaired;          // CONFIG_REPAIRED_* bits, as config_load_repaired()
    unsigned old_keys;          // trusted keys of a schema 12 (or older) record, dropped
    unsigned bad_users;         // user entries dropped: a bad or taken name or uid
    unsigned bad_keys;          // key entries dropped: malformed, twice, or left with no user
    unsigned bad_key_users;     // uids dropped from keys because no such user exists
    unsigned bad_groups;        // group entries dropped: a bad or taken name, or a gid that isn't free
    unsigned bad_group_members; // uids dropped from groups because no such user exists
} config_dropped_t;

// config_load_repaired(), and *dropped (if not NULL) says what was left out of the record.
bool config_load_dropped(const config_store_t *store, sos_config_t *cfg, uint32_t *seq,
                         config_dropped_t *dropped);

// Save cfg to the slot not holding the newest valid record, as format 3, schema CONFIG_SCHEMA.
// Returns false, writing nothing, if cfg's contents are out of bounds (config_check_* and the
// field limits), and false if the write failed or the written record doesn't read back as
// valid; the previous record is then still in place. With a sealer the record is sealed, and once it's
// stored a plain record in the other slot is erased, so a configuration that arrived plain
// doesn't stay readable.
// A slot holding a record from newer firmware (CONFIG_SLOT_NEWER) is never written: the save
// goes to the other slot even if that replaces the record in use there, and with both slots
// holding one it is refused (false; config_newer_present() says why).
bool config_save(const config_store_t *store, const sos_config_t *cfg);

// config_save(), first giving cfg an owner secret if it has none, `random` is given (fills len
// bytes, true on success) and the store seals (only a sealed record holds one). If the save fails, a secret made here is wiped from cfg again:
// cfg never holds an owner secret that isn't stored, so "the configuration has an owner secret"
// means "a saved record holds it" (#372). *made (if not NULL) is true only when a new secret
// was made AND stored. If the random source fails, the configuration is saved without one (as
// before: a setting change isn't refused for it); *made stays false.
bool config_save_new_owner(const config_store_t *store, sos_config_t *cfg,
                           bool (*random)(void *ctx, uint8_t *out, size_t len), void *ctx,
                           bool *made);

// Erase a slot that has a plain record's header but isn't a record this store loads (damaged,
// or any plain record in a store that refuses them), while the other slot holds the
// configuration sealed: it may still hold a password. A plain record the store does load is the
// current configuration and is left for config_save() to seal. Nothing to do without a
// sealer. False if a slot with a plain record's header is still there afterwards.
bool config_scrub_plain(const config_store_t *store);

// True if a slot holds a sealed record, intact as stored (its CRC is right), that this store
// can't open: sealed under another root secret, or changed since. Such a record counts as no
// record and is not erased automatically; this is for saying so.
bool config_sealed_unopened(const config_store_t *store);

// Erase both records (factory reset), records from newer firmware included: the next load
// returns defaults. In one decisive write (#411): the empty configuration is saved above every
// record first, so a power cut at any later point leaves it or nothing, never the configuration
// being reset; then both slots are blanked.
bool config_erase(const config_store_t *store);

// --- validation and editing -------------------------------------------------------------------

// Each returns NULL if valid, otherwise a short reason.
const char *config_check_ssid(const char *ssid);
const char *config_check_password(const char *password);
const char *config_check_hostname(const char *hostname);
// 8 to 64 printable ASCII characters (what the console's line editor takes).
const char *config_check_console_password(const char *password);
// Empty (worldwide) or two capital letters.
const char *config_check_country(const char *country);
// A DNS name or IPv4 address: letters, digits, '-' and '.', no empty labels.
const char *config_check_ntp_server(const char *server);

// "a.b.c.d" (decimal, 0-255 each, nothing else) into out; false if it isn't one.
bool config_parse_ipv4(const char *s, uint8_t out[4]);
// NULL if the static resolvers are usable (#610): each set one a unicast address, not
// 0.0.0.0, 255.255.255.255, 127.x or a multicast one; the second only with the first.
const char *config_check_dns_servers(const uint8_t servers[CONFIG_DNS_SERVERS][4]);
// NULL if a static address is usable (#610): prefix 8-30, the address neither the subnet's
// network nor its broadcast address and not reserved as above, the gateway inside the subnet
// and not the address itself. prefix 0 (DHCP) is always fine.
const char *config_check_static_ip(const uint8_t addr[4], uint8_t prefix, const uint8_t gw[4]);

// --- Wi-Fi networks ------------------------------------------------------------------------------
// Numbered 0 (wifi[0]) to config_wifi_count() - 1, in the order they are preferred.

unsigned config_wifi_count(const sos_config_t *cfg);

// Copy network `index` to *net. False if out of range.
bool config_wifi_get(const sos_config_t *cfg, unsigned index, config_wifi_net_t *net);

// The index of the network named ssid, or -1.
int config_wifi_find(const sos_config_t *cfg, const char *ssid);

// Add a network after the others. Returns NULL on success, otherwise a reason (invalid SSID or
// passphrase, already saved, list full).
const char *config_wifi_add(sos_config_t *cfg, const char *ssid, const char *password);

// Make ssid the first network, with this passphrase, in place of the current first one (or as
// the only one); a later entry with the same SSID is dropped. NULL on success, otherwise a reason.
const char *config_wifi_set_first(sos_config_t *cfg, const char *ssid, const char *password);

// Remove network `index`, keeping the order of the rest (removing 0 makes 1 the first). False
// if out of range.
bool config_wifi_remove(sos_config_t *cfg, unsigned index);

// Move network `index` to the front; the others keep their order. False if out of range.
bool config_wifi_prefer(sos_config_t *cfg, unsigned index);

// --- users --------------------------------------------------------------------------------------
// docs/design/users.md §4.1. Root is always there with uid 0 and is not in the table.

// NULL if name can be a user's: 1 to 16 characters, a lowercase letter and then lowercase
// letters, digits, '_' or '-'. Refused: "root", "nobody" (what `ls -l` shows for uid 65534), the
// names the system shows for things that aren't users (console, cron, lua, ssh, ssh and digits)
// and anything that starts as a key's type does (config_key_type_word(), so that a key's type is
// never read as a user). Otherwise a short reason.
const char *config_check_username(const char *name);

// Does word start as a public key's type does ("ssh-", "ecdsa-sha2-", "sk-ssh-", "sk-ecdsa-")?
// No user's name does, so the first word of "<users> <key line>" is never taken for the other.
bool config_key_type_word(const char *word);

// The same for a group's name: 1 to 12 characters, the same characters and the same refused names
// (but "root" is refused as a user's name: config_group_add() does that). Whether a user or
// another group has the name is for config_group_add() and config_user_add().
const char *config_check_groupname(const char *name);

// The uid or gid the next user or group would get, or 0 if there are no more to give out.
unsigned config_next_uid(const sos_config_t *cfg);

// The uid of the user called name ("root" is 0), or -1.
int config_user_find(const sos_config_t *cfg, const char *name);

// The name of uid ("root" for 0), or NULL if nobody has it.
const char *config_user_name(const sos_config_t *cfg, uint16_t uid);

// Make a user. NULL on success, with *uid (if not NULL) the new uid; otherwise a reason (a bad
// or taken name, a group's included, 7 users already, no ids left).
const char *config_user_add(sos_config_t *cfg, const char *name, uint16_t *uid);

// Remove a user: their uid goes from every key's list, and a key left with no user is removed
// with it, and from every group's members. *keys_removed (if not NULL) gets how many keys went. NULL on success, otherwise a
// reason (root, or no such user). The uid is not given out again.
const char *config_user_remove(sos_config_t *cfg, const char *name, unsigned *keys_removed);

// How many keys list uid.
unsigned config_user_key_count(const sos_config_t *cfg, uint16_t uid);

// --- groups -------------------------------------------------------------------------------------
// docs/design/groups.md §3, §4. Root is a member of nothing: it passes the access test anyway.

// The gid of the group called name, or -1.
int config_group_find(const sos_config_t *cfg, const char *name);

// The name of gid if it is a group's, or NULL.
const char *config_group_name(const sos_config_t *cfg, uint16_t gid);

// Is uid a member of g?
bool config_group_has(const config_group_t *g, uint16_t uid);

// The gids of the groups uid belongs to, in the order the groups were made, into gids (room for
// CONFIG_MAX_GROUPS). Returns how many.
unsigned config_user_groups(const sos_config_t *cfg, uint16_t uid, uint16_t *gids);

// Make a group, with no members, and the next gid. NULL on success, with *gid (if not NULL) the new
// gid; otherwise a reason (a bad name, one a user or a group has, 8 groups already, no ids left).
const char *config_group_add(sos_config_t *cfg, const char *name, uint16_t *gid);

// Remove a group. NULL on success, otherwise a reason (no such group). The gid is not given out
// again; files that have it show the number.
const char *config_group_remove(sos_config_t *cfg, const char *name);

// Add the users uids[0..n) to a group, or take them out. All or nothing: NULL on success, otherwise
// a reason and nothing changed (no such group; a uid that is no user, or is root; a user already a
// member, or not one, or named twice; more than 7 members). *bad (if not NULL) is the index in
// uids of the user the reason is about, n when it is about none.
const char *config_group_join(sos_config_t *cfg, const char *name, const uint16_t *uids,
                              unsigned n, unsigned *bad);
const char *config_group_leave(sos_config_t *cfg, const char *name, const uint16_t *uids,
                               unsigned n, unsigned *bad);

// --- keys ---------------------------------------------------------------------------------------

// Parse an authorized_keys line: "<type> <base64> [comment]". Supported types: ssh-ed25519,
// ecdsa-sha2-nistp256. Returns NULL on success, otherwise a short reason.
// The key lists no user yet (uid_count 0): the caller says whom it is for.
const char *config_key_parse(const char *line, config_key_t *key);

// Key type name from the blob ("ssh-ed25519", ...), or "?" if malformed.
const char *config_key_type(const config_key_t *key, char *buf, size_t buflen);

// Add a key for the users in key->uids (at least one; each root or a user the configuration
// has). A key that is already trusted isn't stored twice: it gains the users (the comment stays
// as it was). Returns NULL on success, otherwise a reason (no user, an unknown one, list full).
const char *config_key_add(sos_config_t *cfg, const config_key_t *key);

// The index of the trusted key with this blob, or -1.
int config_key_index(const sos_config_t *cfg, const uint8_t *blob, size_t len);

// Remove key `index` (0-based), keeping the order of the rest. False if out of range.
bool config_key_remove(sos_config_t *cfg, unsigned index);

// Stop listing key `index` for uid. The key goes when no user is left (*key_removed, if not
// NULL, says so). False if the key is out of range or isn't listed for that user.
bool config_key_remove_user(sos_config_t *cfg, unsigned index, uint16_t uid, bool *key_removed);

// Is this key listed for uid?
bool config_key_has_user(const config_key_t *key, uint16_t uid);

// True if blob matches one of the configured keys, whoever it is listed for.
bool config_key_find(const sos_config_t *cfg, const uint8_t *blob, size_t len);

// True if blob is a configured key listed for uid: what a login as that user needs.
bool config_key_listed(const sos_config_t *cfg, const uint8_t *blob, size_t len, uint16_t uid);

// --- helpers (exposed for tests) ----------------------------------------------------------------

uint32_t config_crc32(const void *data, size_t len);

// Decode base64 (standard alphabet, '=' padding). Returns the decoded length, or -1 if the
// input is malformed or doesn't fit in outlen.
int config_base64_decode(const char *in, size_t inlen, uint8_t *out, size_t outlen);

#endif
