// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/mailkey.c: the keys that seal what clients keep on the card, from a made-up root secret. What is sealed
// under a key is on users' cards, so the keys themselves are pinned here: a change in how one is derived is a change
// that no card survives.

#include <string.h>

#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/settings.h"
#include "mail/mailkey.h"
#include "mail/mailseal.h"

#include "test.h"

void log_msg(int priority, const char *fmt, ...) { (void)priority; (void)fmt; }

static sos_config_t conf;
static uint8_t owner_secret[CONFIG_OWNER_SECRET_LEN];
static bool have_owner = true;
const sos_config_t *settings(void) { return &conf; }
bool settings_has_owner_secret(void) { return have_owner; }
const uint8_t *settings_owner_secret(void) { return owner_secret; }
bool random_bytes(void *ctx, uint8_t *o, size_t len) {
    (void)ctx;
    memset(o, 1, len);
    return true;
}
static bool root_secret(void *ctx, uint8_t o[KEYPROV_ROOT_LEN]) {
    (void)ctx;
    memset(o, 7, KEYPROV_ROOT_LEN);
    return true;
}
static const keyprov_backend_t backend = {root_secret, NULL, NULL};

static void reset(void) {
    memset(owner_secret, 3, sizeof(owner_secret));
    have_owner = true;
}

// Each use's key is its own, and none is the one mail seals its accounts' passwords with: an account sealed by
// mailkey_seal() opens with that one.
TEST(no_two_uses_share_a_key) {
    reset();
    uint8_t base[KEYPROV_KEY_LEN], key[MAILKEY_USES + 1][MAIL_KEY_LEN];
    CHECK(keyprov_derive(KEYPROV_MAIL_SEAL_BASE, base));
    CHECK(mailseal_account_key(base, owner_secret, sizeof(owner_secret), key[MAILKEY_USES]));
    mail_account_t a = {.owner = 1000, .name = "work", .host = "imap.example.org", .port = 993,
                        .user = "me@example.org", .from = "me@example.org",
                        .smtp = "smtp.example.org", .smtp_port = 465, .cap = MAIL_CAP_DEFAULT};
    char pw[MAIL_PASSWORD_MAX + 1];
    CHECK(!mailkey_seal(&a, "secret pw", 9));
    CHECK(!mailseal_open(key[MAILKEY_USES], &a, pw, sizeof(pw)) && !strcmp(pw, "secret pw"));
    for (unsigned i = 0; i < MAILKEY_USES; i++)
        CHECK(mailkey_derive((mailkey_use_t)i, key[i]));
    for (unsigned i = 0; i <= MAILKEY_USES; i++)
        for (unsigned k = 0; k < i; k++)
            CHECK(memcmp(key[i], key[k], MAIL_KEY_LEN) != 0);
}

// The ssh keys' and `secret`'s, for this root secret and owner secret.
TEST(the_keys_on_the_cards_are_unchanged) {
    reset();
    static const uint8_t ssh[MAIL_KEY_LEN] = {
        0x82, 0xd6, 0xd8, 0x01, 0x9d, 0x9b, 0xa6, 0xac, 0x52, 0x18, 0xe5, 0x75, 0x5b, 0xd8, 0x61, 0x22,
        0x65, 0x58, 0xca, 0x63, 0x85, 0x07, 0xc7, 0x75, 0x96, 0xe2, 0x61, 0x22, 0x53, 0x70, 0x8e, 0x47};
    static const uint8_t secrets[MAIL_KEY_LEN] = {
        0x53, 0xd4, 0x5c, 0x0d, 0x1e, 0x47, 0x78, 0xc6, 0x9c, 0x21, 0xce, 0xf8, 0x82, 0x6a, 0x02, 0x42,
        0x56, 0xab, 0x3a, 0xfc, 0x8a, 0x2d, 0xe0, 0x16, 0x05, 0x9e, 0x79, 0x76, 0x7a, 0x03, 0xfa, 0xc7};
    uint8_t key[MAIL_KEY_LEN];
    CHECK(mailkey_derive(MAILKEY_SSH_USER, key));
    CHECK(!memcmp(key, ssh, sizeof(key)));
    CHECK(mailkey_derive(MAILKEY_SECRETS, key));
    CHECK(!memcmp(key, secrets, sizeof(key)));
}

TEST(no_key_without_one) {
    reset();
    static const uint8_t none[MAIL_KEY_LEN];
    uint8_t key[MAIL_KEY_LEN];
    CHECK(!mailkey_derive(MAILKEY_USES, key));
    CHECK(!memcmp(key, none, sizeof(none)));
    have_owner = false;
    memset(key, 1, sizeof(key));
    CHECK(mailkey_unavailable() != NULL);
    CHECK(!mailkey_derive(MAILKEY_SSH_USER, key));
    CHECK(!memcmp(key, none, sizeof(none)));
}

TEST_MAIN(
    keyprov_init(&backend);
    mailkey_init();
    RUN(no_two_uses_share_a_key);
    RUN(the_keys_on_the_cards_are_unchanged);
    RUN(no_key_without_one);
)
