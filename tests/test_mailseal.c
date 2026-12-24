// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/mailseal.c: an account's password sealed under the account key, bound to the
// account's lines (docs/design/email-sync.md §2).

#include <stdio.h>
#include <string.h>

#include "core/keyprov.h"
#include "mail/mailseal.h"

#include "test.h"

static uint8_t counter;
static bool fake_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; i++)
        out[i] = counter++;
    return true;
}
static bool no_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    (void)out;
    (void)len;
    return false;
}

static const uint8_t base[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
static const uint8_t owner[32] = {0xaa, 0xbb};
static const uint8_t other_owner[32] = {0xaa, 0xbc};

static mail_account_t acct;
static char pw[MAIL_PASSWORD_MAX + 1];

static void fresh(void) {
    memset(&acct, 0, sizeof(acct));
    acct.owner = 1000;
    strcpy(acct.name, "work");
    strcpy(acct.host, "imap.gmail.com");
    acct.port = 993;
    strcpy(acct.smtp, "smtp.gmail.com");
    acct.smtp_port = 465;
    strcpy(acct.user, "me@example.com");
    strcpy(acct.from, "me@example.com");
    acct.cap = MAIL_CAP_DEFAULT;
}

static void key_for(const uint8_t *own, uint8_t key[MAIL_KEY_LEN]) {
    CHECK(mailseal_account_key(base, own, 32, key));
}

TEST(the_account_key_is_hkdf_of_base_and_owner) {
    uint8_t key[MAIL_KEY_LEN], want[MAIL_KEY_LEN], other[MAIL_KEY_LEN];
    key_for(owner, key);
    static const char info[] = "SOS v1 mail account key";
    CHECK(keyprov_hkdf(base, 32, owner, 32, (const uint8_t *)info, sizeof(info) - 1, want, 32));
    CHECK(!memcmp(key, want, 32));
    key_for(other_owner, other);
    CHECK(memcmp(key, other, 32) != 0);
}

TEST(a_sealed_password_opens) {
    uint8_t key[MAIL_KEY_LEN];
    key_for(owner, key);
    fresh();
    static const char p[] = "abcd efgh ijkl mnop";      // a Gmail app password has spaces
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, p, strlen(p)) == NULL);
    CHECK_EQ(acct.sealed_len, strlen(p) + SEALER_OVERHEAD);
    CHECK(memmem(acct.sealed, acct.sealed_len, p, strlen(p)) == NULL);   // not in the clear
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) == NULL);
    CHECK(!strcmp(pw, p));
    // Through the file and back.
    char file[MAIL_ACCOUNT_FILE_MAX];
    size_t n = mail_account_format(&acct, file, sizeof(file));
    CHECK(n > 0);
    mail_account_t back;
    CHECK(mail_account_parse(1000, "work", file, n, &back) == NULL);
    CHECK(mailseal_open(key, &back, pw, sizeof(pw)) == NULL);
    CHECK(!strcmp(pw, p));
}

TEST(a_changed_account_does_not_open) {
    uint8_t key[MAIL_KEY_LEN], other[MAIL_KEY_LEN];
    key_for(owner, key);
    key_for(other_owner, other);
    fresh();
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, "secret", 6) == NULL);
    mail_account_t saved = acct;

    strcpy(acct.host, "imap.evil.example");
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    CHECK(pw[0] == '\0');
    acct = saved;
    acct.port = 143;
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    acct = saved;
    strcpy(acct.user, "you@example.com");
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    acct = saved;
    strcpy(acct.name, "home");                          // renamed file
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    acct = saved;
    acct.owner = (uint16_t)(saved.owner + 1);           // moved into another user's directory
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    acct = saved;
    acct.sealed[20] ^= 1;
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    acct = saved;
    CHECK(mailseal_open(other, &acct, pw, sizeof(pw)) != NULL);   // after `config reset`

    // sent and cap aren't bound.
    acct = saved;
    acct.cap = 2000;
    acct.sent_append = !acct.sent_append;
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) == NULL);
    CHECK(!strcmp(pw, "secret"));
    // from and the SMTP server are (email-send.md §6): another identity or server won't open.
    acct = saved;
    strcpy(acct.from, "alias@example.com");
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    acct = saved;
    strcpy(acct.smtp, "smtp.evil.example");
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    acct = saved;
    acct.smtp_port = 25;
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    // STARTTLS put into a file sealed without it, and taken out of one sealed with it (email.md §10.4).
    acct = saved;
    acct.smtp_starttls = true;
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, "secret", 6) == NULL);
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) == NULL);
    CHECK(!strcmp(pw, "secret"));
    acct.smtp_starttls = false;
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);
}

TEST(passwords) {
    uint8_t key[MAIL_KEY_LEN];
    key_for(owner, key);
    fresh();
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, "", 0) != NULL);
    CHECK_EQ(acct.sealed_len, 0);
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, "a\nb", 3) != NULL);
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, "a\0b", 3) != NULL);
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, "a\x7f", 2) != NULL);
    char longest[MAIL_PASSWORD_MAX + 1];
    memset(longest, 'x', sizeof(longest));
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, longest, MAIL_PASSWORD_MAX + 1) != NULL);
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, longest, MAIL_PASSWORD_MAX) == NULL);
    CHECK_EQ(acct.sealed_len, MAIL_SEALED_MAX);
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) == NULL);
    CHECK_EQ(strlen(pw), MAIL_PASSWORD_MAX);
    CHECK(mailseal_open(key, &acct, pw, MAIL_PASSWORD_MAX) != NULL);   // out too small
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, "\xc3\xa9t\xc3\xa9", 5) == NULL);
}

TEST(failures_leave_no_secret) {
    uint8_t key[MAIL_KEY_LEN];
    key_for(owner, key);
    fresh();
    CHECK(mailseal_seal(key, no_random, NULL, &acct, "secret", 6) != NULL);
    CHECK_EQ(acct.sealed_len, 0);
    fresh();
    strcpy(acct.host, "Bad Host");
    CHECK(mailseal_seal(key, fake_random, NULL, &acct, "secret", 6) != NULL);
    CHECK_EQ(acct.sealed_len, 0);
    fresh();
    CHECK(mailseal_open(key, &acct, pw, sizeof(pw)) != NULL);         // nothing sealed
}

int main(void) {
    RUN(the_account_key_is_hkdf_of_base_and_owner);
    RUN(a_sealed_password_opens);
    RUN(a_changed_account_does_not_open);
    RUN(passwords);
    RUN(failures_leave_no_secret);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
