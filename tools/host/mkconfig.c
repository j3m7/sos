// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// sos-mkconfig <provision.conf> <out.uf2> <flash bytes>: see mkconfig.h and tools/provision.sh.

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L     // open, fchmod, fdopen
#endif
#include "mkconfig.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <strings.h>

#include "core/pins.h"
#include "core/sensors.h"
#include "hostsha256.h"
#include "time/timeconv.h"
#include "time/tzbundle.h"
#include "tls/certbundle.h"

static const char *bundle_path;                 // mkconfig_set_bundle()

void mkconfig_set_bundle(const char *path) {
    bundle_path = path;
}

static const char *conf_dir;                    // mkconfig_set_dir()

void mkconfig_set_dir(const char *dir) {
    conf_dir = dir;
}

static bool read_file(void *ctx, char *buf, size_t cap) {
    return fgets(buf, (int)cap, ctx) != NULL;
}

// tz = <name>: looked up in tz/zones.bundle, as `timectl zone <name>` does on the card; "utc": none.
// Both fields are zeroed whole before they're written, as set_text() does: a second tz line after
// a longer first one must leave no tail, or the record's read-back differs (#552).
static const char *apply_zone(sos_config_t *cfg, const char *value, char *msg, size_t msglen) {
    if (!strcasecmp(value, "utc")) {
        memset(cfg->tz_name, 0, sizeof(cfg->tz_name));
        memset(cfg->tz_rule, 0, sizeof(cfg->tz_rule));
        return NULL;
    }
    if (strlen(value) > TZBUNDLE_NAME_MAX)
        return "no zone has a name that long";
    FILE *f = bundle_path ? fopen(bundle_path, "r") : NULL;
    if (!f)
        return "the zone bundle (tz/zones.bundle) can't be read";
    tzbundle_find_t found;
    tzbundle_result_t r = tzbundle_find(read_file, f, value, &found);
    fclose(f);
    if (r == TZBUNDLE_NOT_A_BUNDLE)
        return "tz/zones.bundle isn't a zone bundle";
    if (r == TZBUNDLE_NOT_FOUND) {
        int n = snprintf(msg, msglen, "no zone %s in tz/zones.bundle (tzdata %s)", value,
                         found.version);
        for (unsigned i = 0; i < found.near_count && n > 0 && (size_t)n < msglen; i++)
            n += snprintf(msg + n, msglen - (size_t)n, "%s %s", i ? "," : "; did you mean",
                          found.near[i]);
        if (found.near_count && n > 0 && (size_t)n < msglen)
            snprintf(msg + n, msglen - (size_t)n, "?");
        return msg;
    }
    memset(cfg->tz_name, 0, sizeof(cfg->tz_name));
    memset(cfg->tz_rule, 0, sizeof(cfg->tz_rule));
    snprintf(cfg->tz_name, sizeof(cfg->tz_name), "%s", found.name);
    snprintf(cfg->tz_rule, sizeof(cfg->tz_rule), "%s", found.rule);
    return NULL;
}

// A path's last 90 characters: a message has room for so much, and the end names the file.
static const char *path_end(const char *path) {
    size_t n = strlen(path);
    return n > 90 ? path + n - 90 : path;
}

// roots_file = <path>: the SHA-256 of the file as it is, which is what `tls roots approve` saves
// after 'yes'. The board uses /var/conf/tls/roots.pem only while it has this hash, so the file
// itself can follow by any way. Read with the board's own limits and parser: a file it couldn't
// read is refused here. Unlike `approve`, this doesn't check that TLS can use each certificate (that
// needs wolfSSL): the board skips those it can't use when it loads the file (certstore_load()).
static const char *apply_roots(sos_config_t *cfg, const char *value, char *msg, size_t msglen) {
    static const uint8_t none[CONFIG_CERTS_HASH_LEN];
    if (memcmp(cfg->certs_hash, none, sizeof(none)))
        return "given twice: the board has one roots file";
    if (!*value)
        return "needs a file";
    char path[1024];
    bool relative = value[0] != '/' && conf_dir;
    int n = snprintf(path, sizeof(path), "%s%s%s", relative ? conf_dir : "", relative ? "/" : "",
                     value);
    if (n < 0 || (size_t)n >= sizeof(path))
        return "the path is too long";
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(msg, msglen, "%.90s: %.50s", path_end(path), strerror(errno));
        return msg;
    }
    static uint8_t file[MKCONFIG_ROOTS_MAX + 1], der[MKCONFIG_ROOTS_MAX];
    size_t len = fread(file, 1, sizeof(file), f);
    bool failed = ferror(f);
    fclose(f);
    if (failed) {
        snprintf(msg, msglen, "%.90s: can't be read", path_end(path));
        return msg;
    }
    if (len > MKCONFIG_ROOTS_MAX)
        return "the file is over 64 KB, the most a board reads";
    certbundle_cert_t certs[CERTBUNDLE_MAX_CERTS];
    const char *why = "no certificates";
    if (!certbundle_parse(file, len, der, sizeof(der), certs, CERTBUNDLE_MAX_CERTS, &why)) {
        snprintf(msg, msglen, "%.90s: %.50s", path_end(path), why);
        return msg;
    }
    _Static_assert(CONFIG_CERTS_HASH_LEN == 32, "certs_hash holds a SHA-256");
    hostsha256(file, len, cfg->certs_hash);
    return NULL;
}

// --- parsing -------------------------------------------------------------------------------------

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t')
        s++;
    char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r'))
        *--end = '\0';
    return s;
}

static const char *set_text(char *field, size_t size, const char *value,
                            const char *(*check)(const char *)) {
    const char *err = check(value);
    if (err)
        return err;
    // The whole field: nothing of the default it replaces stays after the terminator (the
    // record stores strings up to it, and mkconfig_record() checks the record loads back as
    // cfg, byte for byte).
    memset(field, 0, size);
    snprintf(field, size, "%s", value);
    return NULL;
}

// The Wi-Fi networks read so far: each wifi_ssid line starts one, and a wifi_password line
// belongs to the network before it (or to the first, if no wifi_ssid came yet).
typedef struct {
    config_wifi_net_t nets[CONFIG_WIFI_NETS];
    bool password_set[CONFIG_WIFI_NETS];
    unsigned count;
} wifi_list_t;

static const char *apply_wifi(wifi_list_t *w, const char *name, const char *value) {
    if (!strcmp(name, "wifi_ssid")) {
        const char *err = config_check_ssid(value);
        if (err)
            return err;
        for (unsigned i = 0; i < w->count; i++)
            if (!strcmp(w->nets[i].ssid, value))
                return "that network is already listed";
        if (w->count == CONFIG_WIFI_NETS)
            return "at most 5 networks";
        snprintf(w->nets[w->count].ssid, sizeof(w->nets[0].ssid), "%s", value);
        w->count++;
        return NULL;
    }
    unsigned i = w->count ? w->count - 1 : 0;
    if (w->password_set[i])
        return "a second wifi_password for one network (each wifi_ssid takes at most one)";
    w->password_set[i] = true;
    return set_text(w->nets[i].password, sizeof(w->nets[0].password), value, config_check_password);
}

// ssh_key = <users> <authorized_keys line> (docs/design/users.md §4.5): the users the key may log
// in as, separated by commas ("root", or a name that makes the user), then the key's line. A
// name other than root makes the user if an earlier line hasn't, so users are made in the
// order the file names them. The same key on two lines is one key listed for both lines' users.
// "+sudo" among them marks the key as one that may use `sudo` (docs/design/sudo.md §4.2).
// A line with no users (its first word is the key's type) is refused, saying how to write it.
static const char *apply_key(sos_config_t *cfg, const char *value, char *msg, size_t msglen) {
    static const char how[] = "write the users first, comma-separated: ssh_key = root,alice "
                              "ssh-ed25519 AAAA... laptop";
    size_t wl = strcspn(value, " \t");
    const char *line = value + wl + strspn(value + wl, " \t");
    // A key's type, not a user: no name starts like one (config_check_username).
    if (config_key_type_word(value)) {
        snprintf(msg, msglen, "no users before the key: %s", how);
        return msg;
    }
    if (!wl || !*line) {
        snprintf(msg, msglen, "users and a key expected: %s", how);
        return msg;
    }
    config_key_t key;
    const char *err = config_key_parse(line, &key);
    if (err)
        return err;
    // The names, checked all before any user is made, so a bad name makes none (a full list
    // can still leave earlier ones made; the caller drops the configuration on any error).
    char list[CONFIG_KEY_USERS_MAX * (CONFIG_USER_NAME_MAX + 1) + 2];
    if (wl >= sizeof(list))
        return "too many users for one key (root and 7 others)";
    memcpy(list, value, wl);
    list[wl] = '\0';
    char *names[CONFIG_KEY_USERS_MAX + 1];
    unsigned n = 0;
    for (char *p = list;;) {
        char *comma = strchr(p, ',');
        if (comma)
            *comma = '\0';
        if (n == CONFIG_KEY_USERS_MAX)
            return "too many users for one key (root and 7 others)";
        if (!*p) {
            snprintf(msg, msglen, "an empty name in the list of users: %s", how);
            return msg;
        }
        err = strcmp(p, "root") && strcmp(p, "+sudo") ? config_check_username(p) : NULL;
        if (err) {
            snprintf(msg, msglen, "user %s: %s", p, err);
            return msg;
        }
        names[n++] = p;
        if (!comma)
            break;
        p = comma + 1;
    }
    for (unsigned i = 0; i < n; i++) {
        int uid = strcmp(names[i], "+sudo") ? config_user_find(cfg, names[i]) : CONFIG_UID_SUDO;
        if (uid < 0) {
            uint16_t made;
            if ((err = config_user_add(cfg, names[i], &made)))
                return err;
            uid = made;
        }
        key.uids[key.uid_count++] = (uint16_t)uid;
    }
    return config_key_add(cfg, &key);
}

static const char *apply(sos_config_t *cfg, const char *name, const char *value, char *msg,
                         size_t msglen) {
    if (!strcmp(name, "tz"))
        return apply_zone(cfg, value, msg, msglen);
    if (!strcmp(name, "roots_file"))
        return apply_roots(cfg, value, msg, msglen);
    if (!strcmp(name, "hostname"))
        return set_text(cfg->hostname, sizeof(cfg->hostname), value, config_check_hostname);
    if (!strcmp(name, "ssh_user"))
        return NULL;            // retired (schema 12): accepted so older files still work

    if (!strcmp(name, "dns_servers")) {     // "a.b.c.d [a.b.c.d]" (#610)
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", value);
        char *a = strtok(buf, " \t"), *b = a ? strtok(NULL, " \t") : NULL;
        memset(cfg->dns_servers, 0, sizeof(cfg->dns_servers));
        if (!a || strtok(NULL, " \t") || !config_parse_ipv4(a, cfg->dns_servers[0]) ||
            (b && !config_parse_ipv4(b, cfg->dns_servers[1])))
            return "dns_servers: one or two IPv4 addresses";
        return config_check_dns_servers(cfg->dns_servers);
    }
    if (!strcmp(name, "ip")) {              // "a.b.c.d/prefix gateway" (#610)
        char buf[64];
        snprintf(buf, sizeof(buf), "%s", value);
        char *a = strtok(buf, " \t"), *g = a ? strtok(NULL, " \t") : NULL;
        char *slash = a ? strchr(a, '/') : NULL, *end = NULL;
        long p = slash ? strtol(slash + 1, &end, 10) : -1;
        if (slash)
            *slash = '\0';
        if (!slash || !g || strtok(NULL, " \t") || !end || *end || p < 1 || p > 32 ||
            !config_parse_ipv4(a, cfg->ip_addr) || !config_parse_ipv4(g, cfg->ip_gateway))
            return "ip: <address>/<prefix> <gateway>";
        cfg->ip_prefix = (uint8_t)p;
        return config_check_static_ip(cfg->ip_addr, cfg->ip_prefix, cfg->ip_gateway);
    }
    if (!strcmp(name, "nts_server"))
        return set_text(cfg->ntp_server, sizeof(cfg->ntp_server), value, config_check_ntp_server);
    if (!strcmp(name, "ssh_key"))
        return apply_key(cfg, value, msg, msglen);
    if (!strcmp(name, "console_password"))
        return set_text(cfg->console_password, sizeof(cfg->console_password), value,
                        config_check_console_password);
    if (!strcmp(name, "wifi_country"))
        return set_text(cfg->wifi_country, sizeof(cfg->wifi_country), value, config_check_country);
    if (!strcmp(name, "wifi_powersave")) {
        if (strcmp(value, "on") && strcmp(value, "off"))
            return "must be on or off";
        cfg->wifi_powersave = !strcmp(value, "on");
        return NULL;
    }
    if (!strcmp(name, "wifi_retries"))
        return config_parse_wifi_retries(value, &cfg->wifi_retries)
                   ? NULL : "must be 1 to 32, or default";
    if (!strcmp(name, "rtc_cal_ppm")) {
        int32_t mppm;
        int steps;
        if (!timeconv_parse_ppm(value, &mppm) || !timeconv_cal_steps(mppm, &steps))
            return "must be how fast the RTC runs in ppm, from -277 to 273";
        cfg->rtc_offset = (int8_t)steps;
        return NULL;
    }
    if (!strcmp(name, "temp_cal")) {
        int tenths;
        if (!sensors_parse_temp(value, &tenths) || tenths < -CONFIG_TEMP_OFFSET_MAX ||
            tenths > CONFIG_TEMP_OFFSET_MAX)
            return "must be the degrees to add to the chip temperature, from -15.0 to 15.0";
        cfg->temp_offset = (int16_t)tenths;
        return NULL;
    }
    if (!strcmp(name, "glitch_detector")) {
        if (!strcmp(value, "off")) {
            cfg->glitch_detector = CONFIG_GLITCH_DETECTOR_OFF;
            return NULL;
        }
        if (!strcmp(value, "default")) {        // as with no line at all: armed at the highest
            cfg->glitch_detector = CONFIG_GLITCH_DETECTOR_DEFAULT;
            return NULL;
        }
        // "<n>" arms at sensitivity n; "watch <n>" only logs triggers.
        unsigned base = 1;
        if (!strncmp(value, "watch ", 6)) {
            base = 5;
            value += 6;
        }
        if (value[0] < '0' || value[0] > '3' || value[1])
            return "must be off, default, a sensitivity from 0 to 3, or 'watch' and a sensitivity";
        cfg->glitch_detector = (uint8_t)((unsigned)(value[0] - '0') + base);
        return NULL;
    }
    if (!strcmp(name, "sd_card_detect")) {     // #191: the card-detect switch's GPIO, or off
        if (!strcmp(value, "off")) {
            cfg->sd_card_detect = 0;
            return NULL;
        }
        char *end;
        unsigned long g = strtoul(value, &end, 10);
        if (!*value || *end || g > CONFIG_SD_CARD_DETECT_MAX - 1)
            return "must be the GPIO the SD socket's card-detect switch reaches (0 to 29; 15 on "
                   "the PiCowbell with SJ1 closed), or off";
        if (pins_reserved((unsigned)g))
            return "names a pin SOS already uses (UART0, I2C0, SPI0 or the Wi-Fi chip); 15 on "
                   "the PiCowbell with SJ1 closed";
        cfg->sd_card_detect = (uint8_t)(g + 1);
        return NULL;
    }
    if (!strcmp(name, "nts_sync_hours")) {
        char *end;
        unsigned long h = strtoul(value, &end, 10);
        if (!*value || *end || h > CONFIG_NTP_SYNC_HOURS_MAX)
            return "must be hours from 0 (off) to 720";
        cfg->ntp_sync_hours = (uint16_t)h;
        return NULL;
    }
    return "unknown setting";
}

const char *mkconfig_parse(char *text, sos_config_t *cfg, char *errbuf, size_t errlen) {
    config_defaults(cfg);
    wifi_list_t wifi;
    memset(&wifi, 0, sizeof(wifi));
    char msg[160];
    unsigned lineno = 0;
    for (char *line = text; line && *line;) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = '\0';
        lineno++;
        char *s = trim(line);
        line = next;
        if (!*s || *s == '#')
            continue;
        char *eq = strchr(s, '=');
        if (!eq) {
            snprintf(errbuf, errlen, "line %u: expected 'name = value'", lineno);
            return errbuf;
        }
        *eq = '\0';
        const char *name = trim(s);
        const char *err = !strcmp(name, "wifi_ssid") || !strcmp(name, "wifi_password")
                              ? apply_wifi(&wifi, name, trim(eq + 1))
                              : apply(cfg, name, trim(eq + 1), msg, sizeof(msg));
        if (err) {
            memset(&wifi, 0, sizeof(wifi));
            snprintf(errbuf, errlen, "line %u: %s: %s", lineno, name, err);
            return errbuf;
        }
    }
    if (!wifi.count && wifi.password_set[0]) {
        memset(&wifi, 0, sizeof(wifi));
        snprintf(errbuf, errlen, "wifi_password without a wifi_ssid");
        return errbuf;
    }
    for (unsigned i = 0; i < wifi.count; i++)
        config_wifi_add(cfg, wifi.nets[i].ssid, wifi.nets[i].password);    // checked above
    memset(&wifi, 0, sizeof(wifi));
    return NULL;
}

// --- record --------------------------------------------------------------------------------------

static const uint8_t *copies_read(void *ctx, unsigned copy) {
    return (const uint8_t *)ctx + copy * SETREC_SECTOR;
}

static bool copies_write(void *ctx, unsigned copy, const void *data, size_t len) {
    (void)ctx, (void)copy, (void)data, (void)len;
    return false;                           // only read back here
}

bool mkconfig_record(const sos_config_t *cfg, uint8_t sector[SETREC_SECTOR]) {
    // The header says the provisioning tool wrote it, and when (the host's clock).
    const setrec_save_t how = {(uint32_t)time(NULL), "mkconfig", false};
    static uint8_t list[SETREC_MAX], copies[2 * SETREC_SECTOR];
    static sos_config_t back;
    size_t len, used;
    memset(sector, 0xff, SETREC_SECTOR);
    if (settab_check(&settings_system_table, cfg, NULL) != SETTAB_OK ||
        !settab_encode(&settings_system_table, cfg, false, list, sizeof(list), &len))
        return false;
    uint8_t *copy = copies;
    used = setrec_plain(SETREC_SYSTEM, list, len, &how, copy);
    if (!used)
        return false;
    memset(copy + used, 0xff, sizeof(copies) - used);       // and copy 1 erased
    // As an open board reads it.
    const setrec_store_t store = {copies_read, copies_write, NULL, copies, NULL, SETREC_SYSTEM, true};
    if (setrec_load(&store, list, &len, NULL) != SETREC_OK ||
        settab_decode(&settings_system_table, list, len, false, &back, NULL) != SETTAB_OK ||
        memcmp(&back, cfg, sizeof(back)))
        return false;
    memcpy(sector, copy, SETREC_SECTOR);
    return true;
}

static void put_u32(uint8_t *p, uint32_t v) {
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

void mkconfig_uf2(const uint8_t sector[SETREC_SECTOR], uint32_t flash_size,
                  uint8_t uf2[MKCONFIG_UF2_SIZE]) {
    static const uint8_t ids[] = {SETREC_IDENTITY, SETREC_SYSTEM, SETREC_NETWORK};
    const uint32_t pages = SETREC_SECTOR / 256u;
    memset(uf2, 0, MKCONFIG_UF2_SIZE);
    uint32_t n = 0;
    for (unsigned copy = 2; copy-- > 0;)                    // copy 1's group is the lower one
        for (unsigned i = 0; i < sizeof(ids); i++) {
            uint32_t at = 0x10000000u + flash_size -
                          SETREC_SECTOR_FROM_END(ids[i], copy) * SETREC_SECTOR;
            bool ours = ids[i] == SETREC_SYSTEM && copy == 0;
            for (uint32_t page = 0; page < pages; page++, n++) {
                uint8_t *b = uf2 + 512 * n;
                put_u32(b, 0x0a324655u);                    // "UF2\n"
                put_u32(b + 4, 0x9e5d5157u);
                put_u32(b + 8, 0x2000u);                    // the family is given
                put_u32(b + 12, at + 256 * page);
                put_u32(b + 16, 256);
                put_u32(b + 20, n);
                put_u32(b + 24, MKCONFIG_SECTORS * pages);
                put_u32(b + 28, 0xe48bff57u);               // absolute: no partition's
                if (ours)
                    memcpy(b + 32, sector + 256 * page, 256);
                else
                    memset(b + 32, 0xff, 256);
                put_u32(b + 508, 0x0ab16f30u);
            }
        }
}

// --- command -------------------------------------------------------------------------------------

bool mkconfig_write(const char *path, const uint8_t uf2[MKCONFIG_UF2_SIZE]) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0)
        return false;
    // An existing file keeps its mode through open(): narrow it before anything is written.
    if (fchmod(fd, 0600)) {
        int e = errno;
        close(fd);
        errno = e;
        return false;
    }
    FILE *out = fdopen(fd, "wb");
    if (!out) {
        int e = errno;
        close(fd);
        errno = e;
        return false;
    }
    bool ok = fwrite(uf2, 1, MKCONFIG_UF2_SIZE, out) == MKCONFIG_UF2_SIZE;
    return fclose(out) == 0 && ok;
}

#ifndef MKCONFIG_NO_MAIN
int main(int argc, char **argv) {
    char *end = NULL;
    unsigned long flash = argc == 4 || argc == 5 ? strtoul(argv[3], &end, 10) : 0;
    if (!end || *end || flash < 10 * SETREC_SECTOR || flash > 16 * 1024 * 1024 ||
        flash % SETREC_SECTOR) {
        fprintf(stderr, "usage: %s <provision.conf> <out.uf2> <flash bytes> [<tz/zones.bundle>]\n",
                argv[0]);
        return 2;
    }
    if (argc == 5)
        mkconfig_set_bundle(argv[4]);
    static char dir[1024];
    const char *slash = strrchr(argv[1], '/');
    if (slash) {
        size_t n = slash == argv[1] ? 1 : (size_t)(slash - argv[1]);
        if (n >= sizeof(dir)) {
            fprintf(stderr, "%s: the path is too long\n", argv[1]);
            return 1;
        }
        memcpy(dir, argv[1], n);
        mkconfig_set_dir(dir);
    }
    FILE *in = fopen(argv[1], "rb");
    if (!in) {
        perror(argv[1]);
        return 1;
    }
    static char text[16384];
    size_t n = fread(text, 1, sizeof(text) - 1, in);
    bool too_big = !feof(in);
    fclose(in);
    if (too_big) {
        fprintf(stderr, "%s: too large\n", argv[1]);
        return 1;
    }
    text[n] = '\0';

    // Zeroed first: the record stores strings up to their terminator and the read-back starts
    // from zeroed defaults, so the struct must have nothing after a terminator (or in padding)
    // for mkconfig_record()'s byte-for-byte compare.
    static sos_config_t cfg;
    char err[160];
    if (mkconfig_parse(text, &cfg, err, sizeof(err))) {
        fprintf(stderr, "%s: %s\n", argv[1], err);
        return 1;
    }
    static uint8_t sector[SETREC_SECTOR], uf2[MKCONFIG_UF2_SIZE];
    if (!mkconfig_record(&cfg, sector)) {
        fprintf(stderr, "building the settings record failed\n");
        return 1;
    }
    mkconfig_uf2(sector, (uint32_t)flash, uf2);
    if (!mkconfig_write(argv[2], uf2)) {
        perror(argv[2]);
        return 1;
    }
    printf("hostname %s, Wi-Fi %s (%s)", cfg.hostname,
           cfg.wifi[0].ssid[0] ? cfg.wifi[0].ssid : "not set",
           cfg.wifi[0].password[0] ? "password set" : "open");
    for (unsigned i = 1; i < config_wifi_count(&cfg); i++)
        printf(", then %s (%s)", cfg.wifi[i].ssid,
               cfg.wifi[i].password[0] ? "password set" : "open");
    printf(", %u user(s) besides root, %u trusted key(s)", cfg.user_count, cfg.key_count);
    if (cfg.tz_name[0])
        printf(", time zone %s", cfg.tz_name);
    printf("\n");
    // As `tls roots approve` and tools/root-bundle.sh print it, to compare.
    static const uint8_t none[CONFIG_CERTS_HASH_LEN];
    if (memcmp(cfg.certs_hash, none, sizeof(none))) {
        printf("trusted roots: the board will use /var/conf/tls/roots.pem only with\nFile SHA-256: ");
        for (unsigned i = 0; i < sizeof(cfg.certs_hash); i++)
            printf("%s%02X", i ? ":" : "", cfg.certs_hash[i]);
        printf("\nnote: whether TLS can use its certificates wasn't checked (docs/tls.md, "
               "root_bundle_check)\n");
    } else {
        printf("trusted roots: none approved (no roots_file)\n");
    }
    return 0;
}
#endif
