// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/net/wifi_psk.c: a WPA2 network's key from its passphrase (PBKDF2-HMAC-SHA1)
// against the published test vectors, in slices, and the check value saved with a key. wolfCrypt
// built for the host.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "net/wifi_psk.h"
#include "test.h"

static wifi_psk_job_t job;

static void unhex(const char *hex, uint8_t *out, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

static bool all_zero(const void *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (((const uint8_t *)p)[i])
            return false;
    return true;
}

static bool raw(const char *password, size_t password_len, const char *salt, size_t salt_len,
                uint32_t iterations, size_t out_len, const char *want_hex) {
    uint8_t out[WIFI_PSK_OUT_MAX], want[WIFI_PSK_OUT_MAX];
    unhex(want_hex, want, out_len);
    return wifi_psk_start_raw(&job, (const uint8_t *)password, password_len,
                              (const uint8_t *)salt, salt_len, iterations, out_len) &&
           wifi_psk_step(&job, UINT32_MAX) && wifi_psk_finish(&job, out) &&
           !memcmp(out, want, out_len);
}

// RFC 6070, PBKDF2 with HMAC-SHA1, all but the one of 16,777,216 iterations.
TEST(rfc_6070) {
    CHECK(raw("password", 8, "salt", 4, 1, 20, "0c60c80f961f0e71f3a9b524af6012062fe037a6"));
    CHECK(raw("password", 8, "salt", 4, 2, 20, "ea6c014dc72d6f8ccd1ed92ace1d41f0d8de8957"));
    CHECK(raw("password", 8, "salt", 4, 4096, 20, "4b007901b765489abead49d926f721d065a429c1"));
    CHECK(raw("passwordPASSWORDpassword", 24, "saltSALTsaltSALTsaltSALTsaltSALTsalt", 36, 4096, 25,
              "3d2eec4fe41c849b80c8d83662c0e44a8b291a964cf2f07038"));
    CHECK(raw("pass\0word", 9, "sa\0lt", 5, 4096, 16, "56fa6aa75548099dcc37d7f03425e0c3"));
}

// IEEE 802.11-2020, annex J.4.2: passphrase and SSID to the key.
static const struct { const char *passphrase, *ssid, *psk; } ieee[] = {
    {"password", "IEEE", "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e"},
    {"ThisIsAPassword", "ThisIsASSID",
     "0dc0d6eb90555ed6419756b9a15ec3e3209b63df707dd508d14581f8982721af"},
    {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "ZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZZ",
     "becb93866bb8c3832cb777c2f559807c8c59afcb6eae734885001300a981cc62"},
};

TEST(ieee_802_11_keys) {
    for (unsigned i = 0; i < sizeof(ieee) / sizeof(ieee[0]); i++) {
        uint8_t psk[WIFI_PSK_LEN], want[WIFI_PSK_LEN];
        unhex(ieee[i].psk, want, sizeof(want));
        CHECK(wifi_psk_start(&job, ieee[i].passphrase, ieee[i].ssid));
        CHECK(wifi_psk_step(&job, UINT32_MAX));
        CHECK(wifi_psk_finish(&job, psk));
        CHECK(!memcmp(psk, want, sizeof(psk)));
        char hex[WIFI_PSK_HEX_LEN + 1];
        wifi_psk_hex(psk, hex);
        CHECK(!strcmp(hex, ieee[i].psk));       // as the chip takes it
    }
}

// A key longer than SHA-1's block is hashed first (RFC 2104); no passphrase is, with 63 at most.
// Expected value from Python's hashlib.pbkdf2_hmac.
TEST(a_password_longer_than_a_block) {
    char password[80];
    memset(password, 'x', sizeof(password));
    CHECK(raw(password, sizeof(password), "salt", 4, 2, 32,
              "724390ec2f4ed1df60cd4f184886745713840f80e7016dd33363246ccbee5b3c"));
}

// Any slicing gives the same key, in exactly two blocks of 4096.
TEST(slices_give_the_same_key) {
    static const uint32_t slices[] = {1, 7, 64, 4095, 4096, 4097, 8191, 8192};
    uint8_t psk[WIFI_PSK_LEN], want[WIFI_PSK_LEN];
    unhex(ieee[1].psk, want, sizeof(want));
    for (unsigned i = 0; i < sizeof(slices) / sizeof(slices[0]); i++) {
        CHECK(wifi_psk_start(&job, ieee[1].passphrase, ieee[1].ssid));
        uint32_t done = 0;
        while (!wifi_psk_step(&job, slices[i]))
            done += slices[i];
        CHECK(done < 2 * WIFI_PSK_ITERATIONS && done + slices[i] >= 2 * WIFI_PSK_ITERATIONS);
        CHECK(wifi_psk_finish(&job, psk));
        CHECK(!memcmp(psk, want, sizeof(psk)));
    }
    CHECK(wifi_psk_start(&job, ieee[1].passphrase, ieee[1].ssid));
    CHECK(!wifi_psk_step(&job, 2 * WIFI_PSK_ITERATIONS - 1));
    CHECK(wifi_psk_step(&job, 1));
    CHECK(wifi_psk_step(&job, 1));              // and stays done
    CHECK(wifi_psk_finish(&job, psk));
    CHECK(!memcmp(psk, want, sizeof(psk)));
}

TEST(what_is_out_of_range) {
    char long_pass[CONFIG_PASSWORD_MAX + 2], long_name[CONFIG_SSID_MAX + 2];
    memset(long_pass, 'p', sizeof(long_pass) - 1);
    long_pass[sizeof(long_pass) - 1] = '\0';
    memset(long_name, 'n', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    CHECK(!wifi_psk_start(&job, "", "name"));           // an open network has no key
    CHECK(!wifi_psk_start(&job, "passphrase", ""));
    CHECK(!wifi_psk_start(&job, long_pass, "name"));
    CHECK(!wifi_psk_start(&job, "passphrase", long_name));
    CHECK(all_zero(&job, sizeof(job)));
    long_pass[CONFIG_PASSWORD_MAX] = '\0';
    long_name[CONFIG_SSID_MAX] = '\0';
    CHECK(wifi_psk_start(&job, long_pass, long_name));  // both at their longest
    wifi_psk_abort(&job);
    const uint8_t *p = (const uint8_t *)"p";
    CHECK(!wifi_psk_start_raw(&job, p, 1, p, 1, 0, 20));
    CHECK(!wifi_psk_start_raw(&job, p, 1, p, 1, 1, 0));
    CHECK(!wifi_psk_start_raw(&job, p, 1, p, 1, 1, WIFI_PSK_OUT_MAX + 1));
    CHECK(!wifi_psk_start_raw(&job, p, 1, p, WIFI_PSK_SALT_MAX + 1, 1, 20));
}

TEST(finish_before_the_end_fails_and_wipes) {
    uint8_t psk[WIFI_PSK_LEN];
    memset(psk, 0xee, sizeof(psk));
    CHECK(wifi_psk_start(&job, "passphrase", "name"));
    CHECK(!wifi_psk_step(&job, 100));
    CHECK(!wifi_psk_finish(&job, psk));
    CHECK(all_zero(psk, sizeof(psk)));
    CHECK(all_zero(&job, sizeof(job)));
    // One never started, or dropped: done at once, and no key.
    CHECK(wifi_psk_step(&job, 1));
    memset(psk, 0xee, sizeof(psk));
    CHECK(!wifi_psk_finish(&job, psk));
    CHECK(all_zero(psk, sizeof(psk)));
    CHECK(wifi_psk_start(&job, "passphrase", "name"));
    wifi_psk_abort(&job);
    CHECK(all_zero(&job, sizeof(job)));
}

TEST(a_finished_job_is_wiped) {
    uint8_t psk[WIFI_PSK_LEN];
    CHECK(wifi_psk_start(&job, "passphrase", "name"));
    CHECK(wifi_psk_step(&job, UINT32_MAX));
    CHECK(wifi_psk_finish(&job, psk));
    CHECK(!all_zero(psk, sizeof(psk)));
    CHECK(all_zero(&job, sizeof(job)));
}

static uint8_t secret[CONFIG_OWNER_SECRET_LEN];

static config_wifi_net_t net_with_key(const char *ssid, const char *passphrase) {
    config_wifi_net_t net = {0};
    strcpy(net.ssid, ssid);
    strcpy(net.password, passphrase);
    for (unsigned i = 0; i < sizeof(net.psk); i++)
        net.psk[i] = (uint8_t)(0x80 + i);
    CHECK(wifi_psk_check(secret, ssid, passphrase, net.psk, net.psk_check));
    return net;
}

// The check value belongs to one name, one passphrase, one key and one board.
TEST(the_check_value) {
    for (unsigned i = 0; i < sizeof(secret); i++)
        secret[i] = (uint8_t)(i + 1);
    config_wifi_net_t net = net_with_key("home", "correct horse");
    CHECK(!all_zero(net.psk_check, sizeof(net.psk_check)));
    CHECK(wifi_psk_usable(secret, &net));

    config_wifi_net_t other = net;
    strcpy(other.password, "correct horsf");            // the passphrase was changed
    CHECK(!wifi_psk_usable(secret, &other));
    other = net;
    strcpy(other.ssid, "homf");                         // the name
    CHECK(!wifi_psk_usable(secret, &other));
    other = net;
    other.psk[31] ^= 1;                                 // the key
    CHECK(!wifi_psk_usable(secret, &other));
    for (unsigned i = 0; i < sizeof(net.psk_check); i++) {
        other = net;
        other.psk_check[i] ^= 0x80;                     // every byte of the check value counts
        CHECK(!wifi_psk_usable(secret, &other));
    }
    uint8_t another[CONFIG_OWNER_SECRET_LEN];
    memcpy(another, secret, sizeof(another));
    another[0] ^= 1;                                    // another board, or a new owner
    CHECK(!wifi_psk_usable(another, &net));

    // Where one field ends and the next begins is part of it.
    config_wifi_net_t a = net_with_key("ab", "cdefghijk"), b = net_with_key("abc", "defghijk");
    memcpy(b.psk_check, a.psk_check, sizeof(b.psk_check));
    CHECK(!wifi_psk_usable(secret, &b));

    // No key, or an open network: nothing to use.
    other = net;
    memset(other.psk, 0, sizeof(other.psk));
    CHECK(!wifi_psk_usable(secret, &other));
    other = net;
    other.password[0] = '\0';
    CHECK(!wifi_psk_usable(secret, &other));
}

// A key that can't be checked isn't handed to the chip: the join gets the passphrase. And
// after a connection made with the passphrase a key is worked out only if it could be checked
// and saved, and there isn't a usable one already.
TEST(a_key_that_cannot_be_checked_or_saved) {
    for (unsigned i = 0; i < sizeof(secret); i++)
        secret[i] = (uint8_t)(i + 1);
    config_wifi_net_t net = net_with_key("home", "correct horse");
    CHECK(wifi_psk_usable(secret, &net));
    CHECK(!wifi_psk_usable(NULL, &net));                // a board without an owner secret
    CHECK(!wifi_psk_wanted(secret, true, &net));        // it has its key

    config_wifi_net_t fresh = net;                      // a network just added: no key yet
    memset(fresh.psk, 0, sizeof(fresh.psk));
    memset(fresh.psk_check, 0, sizeof(fresh.psk_check));
    CHECK(!wifi_psk_usable(secret, &fresh));
    CHECK(wifi_psk_wanted(secret, true, &fresh));
    CHECK(!wifi_psk_wanted(NULL, true, &fresh));        // couldn't be checked afterwards
    CHECK(!wifi_psk_wanted(secret, false, &fresh));     // couldn't be saved (firmware on trial)
    CHECK(!wifi_psk_wanted(NULL, false, &fresh));

    config_wifi_net_t stale = net;                      // the passphrase changed under the key
    strcpy(stale.password, "another horse");
    CHECK(!wifi_psk_usable(secret, &stale));
    CHECK(wifi_psk_wanted(secret, true, &stale));       // so it is worked out again
    CHECK(!wifi_psk_wanted(secret, false, &stale));

    config_wifi_net_t open = fresh;                     // an open network has no key
    open.password[0] = '\0';
    CHECK(!wifi_psk_wanted(secret, true, &open));
}

// The value itself, so that a change of the label or the layout is seen: it would make every
// board work its keys out again. Expected value from Python's hmac (RFC 5869 by hand).
TEST(the_check_value_is_fixed) {
    uint8_t psk[WIFI_PSK_LEN], check[WIFI_PSK_CHECK_LEN], want[WIFI_PSK_CHECK_LEN];
    for (unsigned i = 0; i < sizeof(secret); i++)
        secret[i] = (uint8_t)(i + 1);
    unhex(ieee[0].psk, psk, sizeof(psk));
    CHECK(wifi_psk_check(secret, "IEEE", "password", psk, check));
    unhex("77fa63edd377837e", want, sizeof(want));
    CHECK(!memcmp(check, want, sizeof(check)));
}

TEST_MAIN(
    RUN(rfc_6070);
    RUN(ieee_802_11_keys);
    RUN(a_password_longer_than_a_block);
    RUN(slices_give_the_same_key);
    RUN(what_is_out_of_range);
    RUN(finish_before_the_end_fails_and_wipes);
    RUN(a_finished_job_is_wiped);
    RUN(the_check_value);
    RUN(a_key_that_cannot_be_checked_or_saved);
    RUN(the_check_value_is_fixed);
)
