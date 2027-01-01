// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's configuration: Wi-Fi networks and power saving, hostname, users, trusted SSH public
// keys (each listed for one or more users), time sync, approved TLS roots, and the checks of what is
// typed for them. It is stored as the settings record "system" (core/setrecords.c).
//
// Pure C: no Pico SDK or wolfSSL dependency.

#ifndef SOS_CONFIG_H
#define SOS_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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
#define CONFIG_UID_LAST      65533      // the last one: 65534 is "nobody" (users.md §7), 65535 no user's
#define CONFIG_UID_SUDO      65535      // in a key's list only: the key may use `sudo` (docs/design/sudo.md §4.3)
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
// How many times the Wi-Fi chip sends a frame before it gives it up (`wifi retries`). The chip's
// own figure is 5. With it, on a busy channel, the chip gave up 2 to 4 % of the frames it sent,
// and each one costs a TCP connection 200 to 300 ms before it is sent again; with 15 it gave up
// 0.2 % (src/net/README.md, "Tries of a frame"). The chip takes no more than 32.
#define CONFIG_WIFI_RETRIES_MIN     1
#define CONFIG_WIFI_RETRIES_MAX     32
#define CONFIG_WIFI_RETRIES_DEFAULT 15
#define CONFIG_MAC_LEN              6
#define CONFIG_WIFI_EXTRA 4
// A WPA2 network's key as worked out from its name and passphrase, and the check value saved
// with it (net/wifi_psk.h).
#define CONFIG_WIFI_PSK_LEN       32
#define CONFIG_WIFI_PSK_CHECK_LEN 8
#define CONFIG_WIFI_NETS  (1 + CONFIG_WIFI_EXTRA)

// A trusted key: it may log in as the users it is listed for, at least one (docs/design/
// users.md §4.2). A key left with no user is removed.
typedef struct {
    uint16_t len;                               // blob length; 0 = unused entry
    uint8_t blob[CONFIG_KEY_BLOB_MAX];          // as in authorized_keys, base64-decoded
    char comment[CONFIG_KEY_COMMENT_MAX + 1];   // a label for the key ("laptop"), not a person
    uint8_t uid_count;                          // how many of uids[] are used
    uint16_t uids[CONFIG_KEY_USERS_MAX];        // the users it is listed for: 0 is root; in the order given;
                                                // CONFIG_UID_SUDO among them: "may sudo"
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

// A Wi-Fi network: SSID (empty = unused entry) and passphrase (empty = open network). psk: the
// key worked out from the two, all zero = none, and psk_check, which says whose it is (net/
// wifi_psk.h). The key is as secret as the passphrase. wpa3: 1 once the board has joined it with WPA3,
// after which it isn't joined with less (net/wifi_sec.h). Both go whenever the name or the passphrase
// is set, and move with the network.
typedef struct {
    char ssid[CONFIG_SSID_MAX + 1];
    char password[CONFIG_PASSWORD_MAX + 1];
    uint8_t psk[CONFIG_WIFI_PSK_LEN];
    uint8_t psk_check[CONFIG_WIFI_PSK_CHECK_LEN];
    uint8_t wpa3;
} config_wifi_net_t;

// The configuration as the firmware uses it. Nothing stores this struct as it is, so fields may be
// added, moved or changed here, each with a row in core/setrecords.c.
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
    // Tries of a frame by the Wi-Fi chip: CONFIG_WIFI_RETRIES_MIN to _MAX; 0 = not set, which is
    // CONFIG_WIFI_RETRIES_DEFAULT (config_wifi_retries()).
    uint8_t wifi_retries;
    // The Wi-Fi MAC address to use in place of the chip's own; all 0 = not set, the chip's own.
    uint8_t wifi_mac[CONFIG_MAC_LEN];
    // RTC calibration: the PCF8523 offset register's value, -64..63 steps of 4.34 ppm; positive
    // slows the RTC. 0 = none.
    int8_t rtc_offset;
    // Two capital letters (ISO 3166, e.g. "US"): the radio rules to follow. Empty = the chip's
    // worldwide set, which is allowed everywhere but may perform worse.
    char wifi_country[4];
    // Only in an unsealed record: the console password to set, from the provisioning tool. The board
    // turns it into the identity's verifier (core/setrecords.h) and wipes it. Empty = none given.
    char console_password[CONFIG_CONSOLE_PW_MAX + 1];
    // The glitch detector, set up by software at boot (core/glitchdet.h): 0 = the default
    // (armed at the highest sensitivity), 1..4 = armed at sensitivity 0..3 (a trigger resets
    // the board), 5..8 = watching at sensitivity 0..3 (a trigger is only logged), 9 = off.
    // Not protection (see glitchdet.h).
    uint8_t glitch_detector;
    // The chip temperature's calibration (`temp cal`, core/sensors.h): tenths of a degree added
    // to every reading, -CONFIG_TEMP_OFFSET_MAX..CONFIG_TEMP_OFFSET_MAX; 0 = uncalibrated.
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
    // Start the web server at boot (`httpd on`), and the console on the UART's pins too
    // (`console uart on`): 1 = on.
    uint8_t httpd_on;
    uint8_t console_uart;
    // 1: no program's code is copied to flash, and none runs from there (`progmem flash off`).
    uint8_t code_flash_off;
} sos_config_t;

// The stored setting as glitchdet_start() and glitchdet_apply() take it: 0 = off, 1..4 = armed
// at sensitivity 0..3, 5..8 = watching at sensitivity 0..3.
static inline unsigned config_glitch_mode(unsigned stored) {
    if (stored == CONFIG_GLITCH_DETECTOR_OFF)
        return 0;
    return stored >= 1 && stored <= 8 ? stored : CONFIG_GLITCH_DEFAULT_MODE;
}

bool config_clocks_ok(const sos_config_t *c);     // sys_clock, psram_clock, wifi_clock, sd_clock

// Defaults: hostname "sos", no Wi-Fi, no keys.
void config_defaults(sos_config_t *cfg);

// --- validation and editing -------------------------------------------------------------------

// Each returns NULL if valid, otherwise a short reason.
const char *config_check_ssid(const char *ssid);
const char *config_check_password(const char *password);
const char *config_check_hostname(const char *hostname);
// 8 to 64 printable ASCII characters (what the console's line editor takes).
const char *config_check_console_password(const char *password);
// Empty (worldwide) or two capital letters.
const char *config_check_country(const char *country);
// The tries of a frame in use: the saved ones, or the default.
unsigned config_wifi_retries(const sos_config_t *cfg);
// `wifi retries`' word, and a provisioning file's: a number in range, or "default". *out is what
// wifi_retries then holds (0 for the default). False for anything else, with *out untouched.
bool config_parse_wifi_retries(const char *s, uint8_t *out);
// An address one device may have: not all 0, and not a multicast address (broadcast is one).
const char *config_check_mac(const uint8_t mac[CONFIG_MAC_LEN]);
// Six pairs of hex digits with ':' between them all, or '-' (02:00:5e:10:20:30), and nothing else.
// Whether it may be used is config_check_mac()'s. False if it isn't one, with *out untouched.
bool config_parse_mac(const char *s, uint8_t out[CONFIG_MAC_LEN]);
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

// Has the network a key (net/wifi_psk.h)? Whether it is this passphrase's, its check value says.
bool config_wifi_has_psk(const config_wifi_net_t *net);

// Give the network named ssid its key and check value, if it still has this passphrase. False,
// with nothing changed, if there's no such network, it is open, or the key is all zero.
bool config_wifi_set_psk(sos_config_t *cfg, const char *ssid, const char *password,
                         const uint8_t psk[CONFIG_WIFI_PSK_LEN],
                         const uint8_t check[CONFIG_WIFI_PSK_CHECK_LEN]);

// Take the key of the network named ssid away. False if there's no such network.
bool config_wifi_clear_psk(sos_config_t *cfg, const char *ssid);

// The network named ssid was joined with WPA3 and this passphrase: from now on with nothing less. Its key,
// which only WPA2 uses, goes. False, with nothing changed, if there's no such network or it is open.
bool config_wifi_set_wpa3(sos_config_t *cfg, const char *ssid, const char *password);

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
// as it was). CONFIG_UID_SUDO among them marks it as one that may use `sudo`: the key must then be
// listed for a user other than root. Returns NULL on success, otherwise a reason (no user, an
// unknown one, a list full) with nothing changed.
#define CONFIG_KEY_USERS_FULL "no room for +sudo beside root and 7 users: take one off the key first"
const char *config_key_add(sos_config_t *cfg, const config_key_t *key);

// The index of the trusted key with this blob, or -1.
int config_key_index(const sos_config_t *cfg, const uint8_t *blob, size_t len);

// Remove key `index` (0-based), keeping the order of the rest. False if out of range.
bool config_key_remove(sos_config_t *cfg, unsigned index);

// Stop listing key `index` for uid. CONFIG_UID_SUDO goes with the last user other than root, and
// the key when no user is left (*key_removed, if not NULL, says so). False if the key is out of
// range or isn't listed for that user.
bool config_key_remove_user(sos_config_t *cfg, unsigned index, uint16_t uid, bool *key_removed);

// Is this key listed for uid? (CONFIG_UID_SUDO: is it marked as one that may use `sudo`?)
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
