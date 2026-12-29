// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// tools/host/mkconfig.c: the provisioning file parser and the settings record it produces, checked
// by loading it the way the device does, and the file picotool loads.

#define _POSIX_C_SOURCE 200809L     // umask, chmod
#include "mkconfig.h"

#include <stdio.h>
#include <sys/stat.h>

#include "hostsha256.h"
#include "test.h"

#define KEY "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDj0pL9cW2vAC8YN5tBpXkS1x0rG0jB1q6VZ8kq2m3Yd me@host"
// A second key, another type, and the same one with a letter changed (key_n() makes more).
#define KEY2 "ecdsa-sha2-nistp256 AAAAE2VjZHNhLXNoYTItbmlzdHAyNTYAAAAIbmlzdHAyNTYAAABBBBJYwefdIfYjG5Vfsih2eq16zeCC4jakEGQKVYqHlpaPeH1gxQ8yWgi4r8BeoggJql5W6m/HevYH2MLYXoo94v8= bob@desk"

static const uint8_t *rd(void *ctx, unsigned copy) {
    return (const uint8_t *)ctx + copy * SETREC_SECTOR;
}
static bool wr(void *ctx, unsigned copy, const void *d, size_t n) {
    (void)ctx; (void)copy; (void)d; (void)n;
    return false;
}

static uint8_t flash[2 * SETREC_SECTOR];        // the system record's two copies

// Builds the record and loads it into *back as an open board does.
static bool load_back(const sos_config_t *cfg, sos_config_t *back) {
    static uint8_t list[SETREC_MAX];
    size_t len;
    memset(flash, 0xff, sizeof(flash));
    if (!mkconfig_record(cfg, flash))
        return false;
    const setrec_store_t store = {rd, wr, NULL, flash, NULL, SETREC_SYSTEM, true};
    setrec_info_t info;
    return setrec_load(&store, list, &len, &info) == SETREC_OK &&
           info.copy[0] == SETREC_COPY_PLAIN && info.copy[1] == SETREC_COPY_EMPTY &&
           settab_decode(&settings_system_table, list, len, false, back, NULL) == SETTAB_OK;
}

static const char *parse(const char *text, sos_config_t *cfg) {
    static char buf[2048], err[160];
    snprintf(buf, sizeof(buf), "%s", text);
    memset(cfg, 0, sizeof(*cfg));
    return mkconfig_parse(buf, cfg, err, sizeof(err));
}

TEST(full_file_loads_like_on_the_device) {
    sos_config_t cfg, back;
    CHECK(!parse("# a board\n"
                 "\n"
                 "  wifi_ssid = My Network  \r\n"
                 "wifi_password=correct horse\n"
                 "wifi_powersave = on\n"
                 "wifi_retries = 20\n"
                 "wifi_country = US\n"
                 "hostname = bench1\n"
                 "ssh_user = dev\n"
                 "ssh_key = root,alice " KEY "\n"
                 "nts_server = time.example.org\n"
                 "nts_sync_hours = 24\n"
                 "rtc_cal_ppm = 92\n"
                 "temp_cal = 1.8\n", &cfg));
    CHECK(load_back(&cfg, &back));
    CHECK_EQ(flash[SETREC_OFF_SEQ], 1);
    CHECK(!strcmp(back.wifi[0].ssid, "My Network"));       // inner space kept, ends trimmed
    CHECK(!strcmp(back.wifi[0].password, "correct horse"));
    CHECK_EQ(back.wifi_powersave, 1);
    CHECK_EQ(back.wifi_retries, 20);
    CHECK(!strcmp(back.wifi_country, "US"));
    CHECK(!strcmp(back.hostname, "bench1"));
    // ssh_user = dev: retired, accepted and ignored (an old file still parses).
    CHECK_EQ(back.key_count, 1);
    CHECK(!strcmp(back.keys[0].comment, "me@host"));
    CHECK_EQ(back.user_count, 1);                       // alice, made by the key's line
    CHECK(!strcmp(back.users[0].name, "alice"));
    CHECK_EQ(back.users[0].uid, 1000);
    CHECK_EQ(back.keys[0].uid_count, 2);
    CHECK_EQ(back.keys[0].uids[0], 0);
    CHECK_EQ(back.keys[0].uids[1], 1000);
    CHECK(!strcmp(back.ntp_server, "time.example.org"));
    CHECK_EQ(back.ntp_sync_hours, 24);
    CHECK_EQ(back.rtc_offset, 21);                      // 92 ppm fast: 21 steps of 4.34 ppm
    CHECK_EQ(back.temp_offset, 18);                     // temp_cal = 1.8
    // Unsealed, saying the provisioning tool wrote it and when.
    CHECK_EQ(flash[SETREC_OFF_FLAGS], 0);
    CHECK(!strcmp((const char *)flash + SETREC_OFF_WRITER, "mkconfig"));
    CHECK((flash[SETREC_OFF_TIME + 3] & 0xffu) >= 0x65);        // the host's clock: after 2023
}

// Every block of the file: where it goes, and that all but the record is erased.
TEST(the_file_for_picotool) {
    static uint8_t sector[SETREC_SECTOR], uf2[MKCONFIG_UF2_SIZE], seen[16];
    static const uint32_t sizes[] = {4u << 20, 16u << 20};
    sos_config_t cfg;
    CHECK(!parse("hostname = bench1\n", &cfg));
    CHECK(mkconfig_record(&cfg, sector));
    for (unsigned k = 0; k < 2; k++) {
        mkconfig_uf2(sector, sizes[k], uf2);
        memset(seen, 0, sizeof(seen));
        uint32_t last = 0, blocks = MKCONFIG_UF2_SIZE / 512;
        for (uint32_t n = 0; n < blocks; n++) {
            uint32_t w[8], end;
            const uint8_t *b = uf2 + 512 * n;
            memcpy(w, b, sizeof(w));
            memcpy(&end, b + 508, 4);
            CHECK(w[0] == 0x0a324655 && w[1] == 0x9e5d5157 && w[2] == 0x2000 && w[4] == 256 &&
                  w[5] == n && w[6] == blocks && w[7] == 0xe48bff57 && end == 0x0ab16f30);
            CHECK(w[3] > last);
            last = w[3];
            uint32_t below = 0x10000000u + sizes[k] - w[3];         // to the end of flash
            uint32_t from_end = (below + SETREC_SECTOR - 1) / SETREC_SECTOR;
            CHECK(from_end >= 1 && from_end <= 9);
            seen[from_end & 15]++;
            for (unsigned i = 0; i < 256; i++)
                if (b[32 + i] != (from_end == 2 ? sector[w[3] % SETREC_SECTOR + i] : 0xff)) {
                    CHECK(0 && "a block's bytes");
                    break;
                }
        }
        for (unsigned i = 0; i < 16; i++)       // not 4 to 6: the root secret and two more
            CHECK_EQ(seen[i], (i >= 1 && i <= 3) || (i >= 7 && i <= 9) ? 16 : 0);
    }
}

// What the table refuses isn't written.
TEST(a_bad_value_is_refused) {
    static uint8_t sector[SETREC_SECTOR];
    sos_config_t cfg;
    CHECK(!parse("hostname = a\n", &cfg));
    cfg.ntp_sync_hours = CONFIG_NTP_SYNC_HOURS_MAX + 1;
    CHECK(!mkconfig_record(&cfg, sector));
    for (size_t i = 0; i < sizeof(sector); i++)
        CHECK(sector[i] == 0xff);
}

TEST(empty_file_gives_defaults) {
    sos_config_t cfg;
    CHECK(!parse("# nothing\n", &cfg));
    CHECK(!strcmp(cfg.hostname, "sos"));
    CHECK_EQ(cfg.key_count, 0);
    CHECK_EQ(cfg.wifi[0].ssid[0], 0);
}

TEST(errors_name_the_line) {
    sos_config_t cfg;
    const char *e = parse("hostname = ok\nwifi_password = short\n", &cfg);
    CHECK(e && strstr(e, "line 2") && strstr(e, "wifi_password"));
    e = parse("colour = blue\n", &cfg);
    CHECK(e && strstr(e, "unknown setting"));
    e = parse("just some words\n", &cfg);
    CHECK(e && strstr(e, "line 1"));
    e = parse("ssh_key = root ssh-ed25519 AAAA\n", &cfg);
    CHECK(e && strstr(e, "ssh_key"));
    e = parse("wifi_powersave = maybe\n", &cfg);
    CHECK(e != NULL);
    e = parse("wifi_retries = 33\n", &cfg);
    CHECK(e && strstr(e, "1 to 32"));
    CHECK(!parse("wifi_retries = 20\nwifi_retries = default\n", &cfg) && cfg.wifi_retries == 0);
    e = parse("wifi_country = usa\n", &cfg);
    CHECK(e != NULL);
    e = parse("nts_sync_hours = 9999\n", &cfg);
    CHECK(e != NULL);
    e = parse("rtc_cal_ppm = 300\n", &cfg);
    CHECK(e != NULL);
    e = parse("rtc_cal_ppm = fast\n", &cfg);
    CHECK(e != NULL);
    CHECK(!parse("rtc_cal_ppm = -12.5\n", &cfg));
    CHECK_EQ(cfg.rtc_offset, -3);
    CHECK(!parse("temp_cal = -2.4\n", &cfg));
    CHECK_EQ(cfg.temp_offset, -24);
    CHECK(!parse("temp_cal = 15\n", &cfg));
    CHECK_EQ(cfg.temp_offset, 150);
    e = parse("temp_cal = 15.1\n", &cfg);
    CHECK(e != NULL);
    e = parse("temp_cal = warm\n", &cfg);
    CHECK(e != NULL);
    e = parse("hostname = bad name\n", &cfg);
    CHECK(e != NULL);
}

// console_password travels in the unsealed record (the board turns it into a verifier when it
// seals the record); a bad one is refused with its line number.
TEST(console_password_line) {
    sos_config_t cfg, back;
    CHECK(!parse("wifi_ssid = net\nconsole_password = open sesame 123\n", &cfg));
    CHECK(!strcmp(cfg.console_password, "open sesame 123"));
    CHECK(load_back(&cfg, &back));
    CHECK(!strcmp(back.console_password, "open sesame 123"));
    const char *err = parse("wifi_ssid = net\nconsole_password = short\n", &cfg);
    CHECK(err != NULL && strstr(err, "line 2") != NULL);
    // Without the line there's no password in the record.
    CHECK(!parse("wifi_ssid = net\n", &cfg));
    CHECK_EQ(cfg.console_password[0], '\0');
}

// tz = <name> is looked up in tz/zones.bundle, as on the board, and both fields go into the record.
// #191: the card-detect pin, stored plus one.
TEST(sd_card_detect_line) {
    sos_config_t cfg;
    CHECK(!parse("wifi_ssid = net\nsd_card_detect = 15\n", &cfg));
    CHECK_EQ(cfg.sd_card_detect, 16);
    CHECK(!parse("wifi_ssid = net\nsd_card_detect = 2\n", &cfg));
    CHECK_EQ(cfg.sd_card_detect, 3);
    const char *owned = parse("wifi_ssid = net\nsd_card_detect = 17\n", &cfg);   // SPI0 CS
    CHECK(owned && strstr(owned, "already uses"));
    CHECK(parse("wifi_ssid = net\nsd_card_detect = 0\n", &cfg) != NULL);       // UART0
    CHECK(!parse("wifi_ssid = net\nsd_card_detect = off\n", &cfg));
    CHECK_EQ(cfg.sd_card_detect, 0);
    const char *err = parse("wifi_ssid = net\nsd_card_detect = 30\n", &cfg);
    CHECK(err && strstr(err, "line 2: sd_card_detect") && strstr(err, "0 to 29"));
    err = parse("wifi_ssid = net\nsd_card_detect = 1x\n", &cfg);
    CHECK(err != NULL);
}

TEST(time_zone_line) {
    sos_config_t cfg, back;
    mkconfig_set_bundle(TZ_BUNDLE);
    CHECK(!parse("wifi_ssid = net\ntz = europe/madrid\n", &cfg));
    CHECK(!strcmp(cfg.tz_name, "Europe/Madrid"));
    CHECK(!strcmp(cfg.tz_rule, "CET-1CEST,M3.5.0,M10.5.0/3"));
    CHECK(load_back(&cfg, &back));
    CHECK(!strcmp(back.tz_name, "Europe/Madrid"));
    CHECK(!strcmp(back.tz_rule, "CET-1CEST,M3.5.0,M10.5.0/3"));
    CHECK(!parse("tz = Europe/Madrid\ntz = UTC\n", &cfg));
    CHECK_EQ(cfg.tz_name[0], '\0');
    // A second tz line leaves nothing of the first: the record still loads back as cfg (#552).
    CHECK(load_back(&cfg, &back));
    CHECK(!parse("tz = UTC\ntz = Europe/Madrid\n", &cfg));
    CHECK(load_back(&cfg, &back));
    CHECK(!parse("tz = America/Los_Angeles\ntz = Asia/Tokyo\n", &cfg));   // longer, then shorter
    CHECK(!strcmp(cfg.tz_name, "Asia/Tokyo"));
    CHECK(load_back(&cfg, &back));
    const char *err = parse("wifi_ssid = net\ntz = Europe/Madird\n", &cfg);
    CHECK(err && strstr(err, "line 2: tz: no zone Europe/Madird") &&
          strstr(err, "did you mean Europe/Madrid"));
    err = parse("tz = A234567890123456789012345678901234567890\n", &cfg);
    CHECK(err && strstr(err, "that long"));
    mkconfig_set_bundle(NULL);
    err = parse("tz = Europe/Madrid\n", &cfg);
    CHECK(err && strstr(err, "can't be read"));
    CHECK(!parse("wifi_ssid = net\n", &cfg));            // no tz line: no bundle needed
    CHECK_EQ(cfg.tz_name[0], '\0');
}

TEST(glitch_detector_line) {
    sos_config_t cfg;
    CHECK(!parse("wifi_ssid = net\n", &cfg));
    CHECK_EQ(cfg.glitch_detector, CONFIG_GLITCH_DETECTOR_DEFAULT);  // no line: the default
    CHECK(!parse("wifi_ssid = net\nglitch_detector = default\n", &cfg));
    CHECK_EQ(cfg.glitch_detector, CONFIG_GLITCH_DETECTOR_DEFAULT);
    CHECK(!parse("wifi_ssid = net\nglitch_detector = 0\n", &cfg));
    CHECK_EQ(cfg.glitch_detector, 1);                   // sensitivity 0 is setting 1
    CHECK(!parse("wifi_ssid = net\nglitch_detector = 3\n", &cfg));
    CHECK_EQ(cfg.glitch_detector, 4);
    CHECK(!parse("wifi_ssid = net\nglitch_detector = off\n", &cfg));
    CHECK_EQ(cfg.glitch_detector, CONFIG_GLITCH_DETECTOR_OFF);
    CHECK(!parse("wifi_ssid = net\nglitch_detector = watch 0\n", &cfg));
    CHECK_EQ(cfg.glitch_detector, 5);
    CHECK(!parse("wifi_ssid = net\nglitch_detector = watch 3\n", &cfg));
    CHECK_EQ(cfg.glitch_detector, 8);
    CHECK(parse("wifi_ssid = net\nglitch_detector = watch 4\n", &cfg) != NULL);
    CHECK(parse("wifi_ssid = net\nglitch_detector = 4\n", &cfg) != NULL);
    CHECK(parse("wifi_ssid = net\nglitch_detector = on\n", &cfg) != NULL);
}

TEST(several_wifi_networks_in_order) {
    sos_config_t cfg, back;
    CHECK(!parse("wifi_ssid = home\n"
                 "wifi_password = correct horse\n"
                 "hostname = bench1\n"
                 "wifi_ssid = phone\n"                  // open: no password line
                 "wifi_ssid = work\n"
                 "wifi_password = battery staple\n", &cfg));
    CHECK(load_back(&cfg, &back));
    CHECK_EQ(config_wifi_count(&back), 3);
    CHECK(!strcmp(back.wifi[0].ssid, "home"));
    CHECK(!strcmp(back.wifi[0].password, "correct horse"));
    CHECK(!strcmp(back.wifi[1].ssid, "phone"));
    CHECK_EQ(back.wifi[1].password[0], 0);
    CHECK(!strcmp(back.wifi[2].ssid, "work"));
    CHECK(!strcmp(back.wifi[2].password, "battery staple"));
}

// As files written for one network had it: the password may come first.
TEST(password_before_the_ssid) {
    sos_config_t cfg;
    CHECK(!parse("wifi_password = correct horse\nwifi_ssid = home\n", &cfg));
    CHECK(!strcmp(cfg.wifi[0].ssid, "home"));
    CHECK(!strcmp(cfg.wifi[0].password, "correct horse"));
}

TEST(bad_wifi_lists_name_the_line) {
    sos_config_t cfg;
    const char *e = parse("wifi_ssid = a\nwifi_ssid = a\n", &cfg);
    CHECK(e && strstr(e, "line 2") && strstr(e, "already listed"));
    e = parse("wifi_ssid = a\nwifi_password = 12345678\nwifi_password = 87654321\n", &cfg);
    CHECK(e && strstr(e, "line 3") && strstr(e, "second wifi_password"));
    e = parse("wifi_ssid = a\nwifi_ssid = b\nwifi_ssid = c\nwifi_ssid = d\nwifi_ssid = e\n"
              "wifi_ssid = f\n", &cfg);
    CHECK(e && strstr(e, "line 6") && strstr(e, "at most 5"));
    e = parse("wifi_password = 12345678\n", &cfg);
    CHECK(e && strstr(e, "without a wifi_ssid"));
}

// #480 (F262): the record holds the passwords in the clear, so the file is 0600 whatever the
// umask, and an existing file is narrowed to 0600 too.
TEST(record_file_is_private) {
    static uint8_t uf2[MKCONFIG_UF2_SIZE];
    memset(uf2, 0x5a, sizeof(uf2));
    const char *path = "mkconfig-test.uf2";
    remove(path);
    mode_t old = umask(0);
    CHECK(mkconfig_write(path, uf2));
    struct stat st;
    CHECK_EQ(stat(path, &st), 0);
    CHECK_EQ(st.st_mode & 0777, 0600u);
    CHECK_EQ((long long)st.st_size, (long long)MKCONFIG_UF2_SIZE);
    CHECK_EQ(chmod(path, 0644), 0);
    CHECK(mkconfig_write(path, uf2));
    CHECK_EQ(stat(path, &st), 0);
    CHECK_EQ(st.st_mode & 0777, 0600u);
    umask(old);
    remove(path);
    CHECK(!mkconfig_write("no-such-dir/mkconfig-test.uf2", uf2));
}


// --- ssh_key = <users> <line> (docs/design/users.md §4.5) -----------------------------------------

// KEY with one letter of its data changed: the i-th distinct key.
static const char *key_n(unsigned i) {
    static char line[sizeof(KEY) + 1];
    static const char alphabet[] = "ABCDEFGHIJKLMNOP";
    snprintf(line, sizeof(line), "%s", KEY);
    line[sizeof("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAID") + 3] = alphabet[i % 16];
    return line;
}

TEST(ssh_key_users_make_the_users_in_file_order) {
    sos_config_t cfg, back;
    CHECK(!parse("wifi_ssid = net\n"
                 "ssh_key = zed,root " KEY "\n"
                 "ssh_key = amy,zed " KEY2 "\n", &cfg));
    CHECK_EQ(cfg.user_count, 2);
    CHECK(!strcmp(cfg.users[0].name, "zed"));           // the order of the file, not of the names
    CHECK_EQ(cfg.users[0].uid, 1000);
    CHECK(!strcmp(cfg.users[1].name, "amy"));
    CHECK_EQ(cfg.users[1].uid, 1001);
    CHECK_EQ(cfg.key_count, 2);
    CHECK_EQ(cfg.keys[0].uid_count, 2);
    CHECK_EQ(cfg.keys[0].uids[0], 1000);                // each key's users in the order written
    CHECK_EQ(cfg.keys[0].uids[1], 0);
    CHECK_EQ(cfg.keys[1].uid_count, 2);
    CHECK_EQ(cfg.keys[1].uids[0], 1001);
    CHECK_EQ(cfg.keys[1].uids[1], 1000);                // zed again: the same user, not a new one
    CHECK_EQ(config_next_uid(&cfg), 1002);
    // The record reads back as it was built, and loads on a board as the file says.
    CHECK(load_back(&cfg, &back));
    CHECK_MEM(&back, &cfg, sizeof(cfg));
}

// "+sudo" beside a user marks the key (docs/design/sudo.md §4.2): no user is made for it.
TEST(ssh_key_may_sudo) {
    sos_config_t cfg, back;
    CHECK(!parse("ssh_key = alice,+sudo " KEY "\n", &cfg));
    CHECK_EQ(cfg.user_count, 1);
    CHECK_EQ(cfg.keys[0].uid_count, 2);
    CHECK(config_key_has_user(&cfg.keys[0], CONFIG_UID_SUDO));
    CHECK(!config_key_has_user(&cfg.keys[0], CONFIG_UID_ROOT));
    CHECK(load_back(&cfg, &back));
    CHECK_MEM(&back, &cfg, sizeof(cfg));
    CHECK(parse("ssh_key = +sudo " KEY "\n", &cfg) != NULL);
    CHECK(parse("ssh_key = root,+sudo " KEY "\n", &cfg) != NULL);
    CHECK(parse("ssh_key = alice,+root " KEY "\n", &cfg) != NULL);
}

TEST(ssh_key_for_root_alone_makes_no_user) {
    sos_config_t cfg;
    CHECK(!parse("ssh_key = root " KEY "\n", &cfg));
    CHECK_EQ(cfg.user_count, 0);
    CHECK_EQ(cfg.next_uid, 0);
    CHECK_EQ(cfg.key_count, 1);
    CHECK_EQ(cfg.keys[0].uid_count, 1);
    CHECK_EQ(cfg.keys[0].uids[0], 0);
    CHECK(!strcmp(cfg.keys[0].comment, "me@host"));
    // Extra blanks between the users and the key are fine, and root named twice is once.
    CHECK(!parse("ssh_key =   root,root \t " KEY "\n", &cfg));
    CHECK_EQ(cfg.keys[0].uid_count, 1);
}

// The same key on two lines is one key, listed for the users of both (the first line's comment
// stays).
TEST(ssh_key_twice_is_merged) {
    sos_config_t cfg;
    CHECK(!parse("ssh_key = root,alice " KEY "\n"
                 "ssh_key = bob,alice ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIDj0pL9cW2vAC8YN5tBpXkS1"
                 "x0rG0jB1q6VZ8kq2m3Yd other\n"
                 "ssh_key = root " KEY "\n", &cfg));
    CHECK_EQ(cfg.key_count, 1);
    CHECK(!strcmp(cfg.keys[0].comment, "me@host"));
    CHECK_EQ(cfg.keys[0].uid_count, 3);
    CHECK_EQ(cfg.keys[0].uids[0], 0);
    CHECK_EQ(cfg.keys[0].uids[1], 1000);
    CHECK_EQ(cfg.keys[0].uids[2], 1001);
    CHECK_EQ(cfg.user_count, 2);
}

TEST(ssh_key_without_users_says_how_to_write_it) {
    sos_config_t cfg;
    const char *e = parse("wifi_ssid = net\nssh_key = " KEY "\n", &cfg);
    CHECK(e && strstr(e, "line 2") && strstr(e, "ssh_key"));
    CHECK(strstr(e, "users first") && strstr(e, "ssh_key = root,alice ssh-ed25519"));
    CHECK_EQ(cfg.key_count, 0);
    CHECK_EQ(cfg.user_count, 0);
    e = parse("ssh_key = " KEY2 "\n", &cfg);
    CHECK(e && strstr(e, "users first"));
    e = parse("ssh_key = ssh-ed25519 AAAA\n", &cfg);    // not a whole key either
    CHECK(e && strstr(e, "users first"));
    e = parse("ssh_key = ssh-rsa AAAAB3NzaC1yc2E me\n", &cfg);
    CHECK(e && strstr(e, "users first"));
    // The other key types' beginnings too, whatever follows; "sk-bob" doesn't start like one.
    e = parse("ssh_key = ecdsa-sha2-x " KEY "\n", &cfg);
    CHECK(e && strstr(e, "users first"));
    e = parse("ssh_key = sk-ssh-x " KEY "\n", &cfg);
    CHECK(e && strstr(e, "users first"));
    CHECK(!parse("ssh_key = sk-bob " KEY "\n", &cfg));
    CHECK(!strcmp(cfg.users[0].name, "sk-bob"));
    e = parse("ssh_key = root\n", &cfg);                // users and no key
    CHECK(e && strstr(e, "users and a key expected"));
    e = parse("ssh_key =\n", &cfg);
    CHECK(e && strstr(e, "users and a key expected"));
    e = parse("ssh_key = root,,alice " KEY "\n", &cfg);
    CHECK(e && strstr(e, "an empty name"));
    e = parse("ssh_key = ,root " KEY "\n", &cfg);
    CHECK(e && strstr(e, "an empty name"));
    e = parse("ssh_key = root, " KEY "\n", &cfg);       // a space ends the list: this is no list
    CHECK(e != NULL);
}

TEST(ssh_key_refuses_bad_user_names) {
    static const char *const bad[] = {
        "Alice", "1abc", "a b", "ssh", "ssh1", "ssh-ed25519", "sk-ssh-x", "console", "cron", "lua", "x0123456789abcdef",
        "alice.", "al@ce",
    };
    sos_config_t cfg;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char text[512];
        snprintf(text, sizeof(text), "ssh_key = root,%s " KEY "\n", bad[i]);
        const char *e = parse(text, &cfg);
        CHECK(e && strstr(e, "line 1") && strstr(e, "ssh_key"));
    }
}

// The first `keys` lines: u0..u6 each with a key of their own, then root's.
static void key_lines(char *text, size_t size, unsigned keys) {
    text[0] = '\0';
    for (unsigned i = 0; i < keys; i++) {
        char who[8] = "root";
        if (i < 7)
            snprintf(who, sizeof(who), "u%u", i);
        snprintf(text + strlen(text), size - strlen(text), "ssh_key = %s %s\n", who, key_n(i));
    }
}

TEST(ssh_key_limits) {
    sos_config_t cfg;
    char text[4096];
    // Seven users, each with a key of their own, and root's: eight keys.
    key_lines(text, sizeof(text), 8);
    CHECK(!parse(text, &cfg));
    CHECK_EQ(cfg.user_count, 7);
    CHECK_EQ(cfg.key_count, 8);
    // An eighth user, or a ninth key.
    key_lines(text, sizeof(text), 8);
    snprintf(text + strlen(text), sizeof(text) - strlen(text), "ssh_key = u7,root %s\n", key_n(0));
    const char *e = parse(text, &cfg);
    CHECK(e && strstr(e, "line 9") && strstr(e, "full"));
    key_lines(text, sizeof(text), 8);
    snprintf(text + strlen(text), sizeof(text) - strlen(text), "ssh_key = root %s\n", key_n(8));
    e = parse(text, &cfg);
    CHECK(e && strstr(e, "line 9") && strstr(e, "full"));
    // One key for root and all seven users.
    snprintf(text, sizeof(text), "ssh_key = root,a,b,c,d,e,f,g %s\n", KEY);
    CHECK(!parse(text, &cfg));
    CHECK_EQ(cfg.keys[0].uid_count, 8);
    snprintf(text, sizeof(text), "ssh_key = root,a,b,c,d,e,f,g,h %s\n", KEY);
    CHECK(parse(text, &cfg) != NULL);
}

static const char *hex(const uint8_t h[32]) {
    static char s[65];
    for (unsigned i = 0; i < 32; i++)
        snprintf(s + 2 * i, 3, "%02x", h[i]);
    return s;
}

TEST(sha256_vectors) {
    static const struct { const char *text, *want; } v[] = {
        {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
    };
    uint8_t h[32];
    for (unsigned i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        hostsha256((const uint8_t *)v[i].text, strlen(v[i].text), h);
        CHECK(!strcmp(hex(h), v[i].want));
    }
    static uint8_t a[1000000];
    memset(a, 'a', sizeof(a));
    hostsha256(a, sizeof(a), h);
    CHECK(!strcmp(hex(h), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

// The hash of the file's bytes, in the record as the device loads it.
TEST(roots_file_pins_the_files_hash) {
    sos_config_t cfg, back;
    CHECK(!parse("roots_file = " CERTS_DIR "/root_a.pem\n", &cfg));
    CHECK(load_back(&cfg, &back));
    CHECK(!strcmp(hex(back.certs_hash), ROOT_A_SHA256));
    // A relative path is looked up beside the provisioning file.
    mkconfig_set_dir(CERTS_DIR);
    CHECK(!parse("roots_file = root_a.pem\n", &cfg));
    CHECK(!strcmp(hex(cfg.certs_hash), ROOT_A_SHA256));
    CHECK(!parse("roots_file = " CERTS_DIR "/root_a.pem\n", &cfg));
    mkconfig_set_dir(NULL);
    // Without the line: nothing approved.
    static const uint8_t none[CONFIG_CERTS_HASH_LEN];
    CHECK(!parse("hostname = a\n", &cfg));
    CHECK(!memcmp(cfg.certs_hash, none, sizeof(none)));
}

// Not `tls roots approve`'s check of each certificate: one that isn't a CA is taken, and the board
// skips it when it loads the file (tests/test_certstore.c).
TEST(roots_file_does_not_judge_certificates) {
    sos_config_t cfg;
    CHECK(!parse("roots_file = " CERTS_DIR "/leaf_a.pem\n", &cfg));
}

static const char *roots_of(const void *data, size_t len) {
    sos_config_t cfg;
    FILE *f = fopen("mkconfig-roots.tmp", "wb");
    CHECK(f && fwrite(data, 1, len, f) == len);
    if (f)
        fclose(f);
    const char *e = parse("roots_file = mkconfig-roots.tmp\n", &cfg);
    remove("mkconfig-roots.tmp");
    return e;
}

TEST(roots_file_refuses_what_the_board_would) {
    sos_config_t cfg;
    const char *e = parse("hostname = a\nroots_file = /nonexistent/roots.pem\n", &cfg);
    CHECK(e && strstr(e, "line 2: roots_file") && strstr(e, "/nonexistent/roots.pem"));
    // A long path keeps its end, which names the file.
    static char deep[400];
    snprintf(deep, sizeof(deep), "roots_file = /%0200d/my-roots.pem\n", 0);
    e = parse(deep, &cfg);
    CHECK(e && strstr(e, "my-roots.pem: No such file"));
    CHECK(parse("roots_file =\n", &cfg) != NULL);
    CHECK(parse("roots_file = " CERTS_DIR "\n", &cfg) != NULL);      // a directory
    e = parse("roots_file = " CERTS_DIR "/root_a.pem\nroots_file = " CERTS_DIR "/root_b.pem\n",
              &cfg);
    CHECK(e && strstr(e, "line 2") && strstr(e, "twice"));
    CHECK(roots_of("", 0) != NULL);
    CHECK(roots_of("no certificate here\n", 20) != NULL);
    static const char key[] = "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n";
    CHECK(roots_of(key, sizeof(key) - 1) != NULL);
    // One certificate, then text up to the board's limit, and one byte past it.
    static char big[MKCONFIG_ROOTS_MAX + 1];
    memset(big, '\n', sizeof(big));
    FILE *f = fopen(CERTS_DIR "/root_a.pem", "rb");
    CHECK(f && fread(big, 1, sizeof(big), f) > 0);
    if (f)
        fclose(f);
    CHECK(!roots_of(big, sizeof(big) - 1));
    e = roots_of(big, sizeof(big));
    CHECK(e && strstr(e, "64 KB"));
}

TEST_MAIN(
    RUN(sha256_vectors);
    RUN(roots_file_pins_the_files_hash);
    RUN(roots_file_refuses_what_the_board_would);
    RUN(roots_file_does_not_judge_certificates);
    RUN(sd_card_detect_line);
    RUN(time_zone_line);
    RUN(several_wifi_networks_in_order);
    RUN(password_before_the_ssid);
    RUN(bad_wifi_lists_name_the_line);
    RUN(glitch_detector_line);
    RUN(console_password_line);
    RUN(full_file_loads_like_on_the_device);
    RUN(the_file_for_picotool);
    RUN(a_bad_value_is_refused);
    RUN(empty_file_gives_defaults);
    RUN(errors_name_the_line);
    RUN(record_file_is_private);
    RUN(ssh_key_users_make_the_users_in_file_order);
    RUN(ssh_key_may_sudo);
    RUN(ssh_key_for_root_alone_makes_no_user);
    RUN(ssh_key_twice_is_merged);
    RUN(ssh_key_without_users_says_how_to_write_it);
    RUN(ssh_key_refuses_bad_user_names);
    RUN(ssh_key_limits);
)
