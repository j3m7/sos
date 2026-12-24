// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/account.c: mail account files and the bytes their password is sealed with
// (docs/design/email-sync.md §2).

#include <stdio.h>
#include <string.h>

#include "mail/account.h"

#include "test.h"

// A valid file: a 20-byte password sealed (12 + 20 + 16 = 48 bytes, 96 hex digits).
#define SECRET "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f" \
               "202122232425262728292a2b2c2d2e2f"
static const char good[] =
    "v=3\nhost=imap.gmail.com\nport=993\nsmtp=smtp.gmail.com\nsmtp_port=465\n"
    "user=me@example.com\nfrom=me@example.com\nsent=server\ncap=500\nsecret=" SECRET "\n";

static mail_account_t acct;
static char out[MAIL_ACCOUNT_FILE_MAX + 1];

static const char *parse(const char *text) {
    return mail_account_parse(1000, "work", text, strlen(text), &acct);
}

// The file with one line replaced (by `with`, "" to drop it).
static const char *variant(const char *key, const char *with) {
    static char buf[2048];
    const char *at = strstr(good, key);
    const char *nl = strchr(at, '\n') + 1;
    snprintf(buf, sizeof(buf), "%.*s%s%s", (int)(at - good), good, with, nl);
    return parse(buf);
}

TEST(a_good_file_parses_and_formats_back) {
    CHECK(parse(good) == NULL);
    CHECK(!strcmp(acct.name, "work"));
    CHECK(!strcmp(acct.host, "imap.gmail.com"));
    CHECK_EQ(acct.port, 993);
    CHECK(!strcmp(acct.smtp, "smtp.gmail.com"));
    CHECK_EQ(acct.smtp_port, 465);
    CHECK(!acct.sent_append);
    CHECK(!strcmp(acct.user, "me@example.com"));
    CHECK_EQ(acct.cap, 500);
    CHECK_EQ(acct.sealed_len, 48);
    CHECK_EQ(acct.sealed[47], 0x2f);
    size_t n = mail_account_format(&acct, out, sizeof(out));
    CHECK_EQ(n, strlen(good));
    CHECK(!memcmp(out, good, n));
}

// STARTTLS: version 4, only with its line, in one spelling; the line is bound to the password.
TEST(a_starttls_account_is_version_4) {
    static const char four[] =
        "v=4\nhost=imap.mail.me.com\nport=993\nsmtp=smtp.mail.me.com\nsmtp_port=587\n"
        "smtp_tls=starttls\nuser=me@icloud.com\nfrom=me@icloud.com\nsent=append\ncap=500\n"
        "secret=" SECRET "\n";
    CHECK(parse(four) == NULL);
    CHECK(acct.smtp_starttls);
    CHECK_EQ(acct.smtp_port, 587);
    size_t n = mail_account_format(&acct, out, sizeof(out));
    CHECK_EQ(n, strlen(four));
    CHECK(!memcmp(out, four, n));
    static const char want[] =
        "v=4\nowner=1000\nname=work\nhost=imap.mail.me.com\nport=993\nsmtp=smtp.mail.me.com\n"
        "smtp_port=587\nsmtp_tls=starttls\nuser=me@icloud.com\nfrom=me@icloud.com\n";
    n = mail_account_aad(&acct, out, sizeof(out));
    CHECK_EQ(n, strlen(want));
    CHECK(!memcmp(out, want, n));
    acct.smtp_starttls = false;             // the same account without it: other bytes, version 3
    n = mail_account_aad(&acct, out, sizeof(out));
    CHECK(!strncmp(out, "v=3\n", 4) && strstr(out, "smtp_tls") == NULL);
    CHECK(parse(good) == NULL && !acct.smtp_starttls);
    static const char *const bad[] = {"tls", "", "STARTTLS", "starttls ", "starttls\nsmtp_tls=starttls"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char buf[1024];
        const char *at = strstr(four, "starttls\n");
        snprintf(buf, sizeof(buf), "%.*s%s%s", (int)(at - four), four, bad[i], at + 8);
        CHECK(parse(buf) != NULL);
    }
}

TEST(the_bytes_bound_are_the_stored_lines) {
    CHECK(parse(good) == NULL);
    size_t n = mail_account_aad(&acct, out, sizeof(out));
    static const char want[] =
        "v=3\nowner=1000\nname=work\nhost=imap.gmail.com\nport=993\nsmtp=smtp.gmail.com\nsmtp_port=465\n"
        "user=me@example.com\nfrom=me@example.com\n";
    CHECK_EQ(n, strlen(want));
    CHECK(!memcmp(out, want, n));
    // sent and cap aren't bound: changing them leaves the associated data as it was.
    acct.cap = 2000;
    acct.sent_append = true;
    CHECK_EQ(mail_account_aad(&acct, out, sizeof(out)), strlen(want));
    CHECK(!memcmp(out, want, strlen(want)));
    // The servers and from are (email-send.md §6).
    strcpy(acct.from, "other@example.com");
    CHECK(mail_account_aad(&acct, out, sizeof(out)) != strlen(want) ||
          memcmp(out, want, strlen(want)) != 0);
    CHECK(parse(good) == NULL);
    strcpy(acct.smtp, "smtp.evil.example");
    mail_account_aad(&acct, out, sizeof(out));
    CHECK(strstr(out, "smtp=smtp.evil.example\n") != NULL);
    CHECK(parse(good) == NULL);
    acct.smtp_port = 25;
    mail_account_aad(&acct, out, sizeof(out));
    CHECK(strstr(out, "smtp_port=25\n") != NULL);
    // The longest account's associated data fits MAIL_AAD_MAX.
    memset(acct.host, 'a', MAIL_HOST_MAX);
    acct.host[MAIL_HOST_MAX] = '\0';
    memcpy(acct.smtp, acct.host, sizeof(acct.smtp));
    memset(acct.user, 'u', MAIL_USER_MAX);
    acct.user[MAIL_USER_MAX] = '\0';
    memset(acct.from, 'f', MAIL_FROM_MAX);
    acct.from[MAIL_FROM_MAX] = '\0';
    strcpy(acct.name, "abcdefghijklmnop");
    acct.port = acct.smtp_port = 65535;
    static char aad[MAIL_AAD_MAX];
    CHECK(mail_account_aad(&acct, aad, sizeof(aad)) > 0);
}

// Version 3 (permissions.md §9): the owner is the directory's, never a line of the file, and the
// associated data binds it, so the same text under another owner's directory opens nothing.
TEST(the_owner_is_bound_and_not_stored) {
    CHECK(parse(good) == NULL);
    CHECK_EQ(acct.owner, 1000);
    char mine[MAIL_AAD_MAX], theirs[MAIL_AAD_MAX];
    size_t n = mail_account_aad(&acct, mine, sizeof(mine));
    CHECK(strstr(mine, "owner=1000\n") != NULL);
    CHECK(mail_account_parse(1001, "work", good, strlen(good), &acct) == NULL);
    CHECK_EQ(acct.owner, 1001);
    size_t m = mail_account_aad(&acct, theirs, sizeof(theirs));
    CHECK(n == m && memcmp(mine, theirs, n) != 0);
    // The file formats the same under either owner: it holds no owner.
    CHECK_EQ(mail_account_format(&acct, out, sizeof(out)), strlen(good));
    CHECK(strstr(out, "owner") == NULL);
    // Versions 1 and 2 are refused, with words to add the account again.
    const char *v2 = strstr(good, "host=");
    static char old[2048];
    snprintf(old, sizeof(old), "v=2\n%s", v2);
    const char *why = parse(old);
    CHECK(why && strstr(why, "per user"));
    snprintf(old, sizeof(old), "v=1\n%s", v2);
    why = parse(old);
    CHECK(why && strstr(why, "per user"));
    // The longest owner fits MAIL_AAD_MAX with the longest of the rest (the test above, owner 65535).
    CHECK(mail_account_parse(65535, "work", good, strlen(good), &acct) == NULL);
    CHECK(mail_account_aad(&acct, mine, sizeof(mine)) > 0);
}

TEST(each_value_has_one_spelling) {
    CHECK(variant("host=", "host=IMAP.gmail.com\n") != NULL);       // upper case
    CHECK(variant("host=", "host=imap.gmail.com \n") != NULL);      // a trailing space
    CHECK(variant("host=", "host=.gmail.com\n") != NULL);
    CHECK(variant("host=", "host=imap..gmail.com\n") != NULL);
    CHECK(variant("host=", "host=-imap.gmail.com\n") != NULL);
    CHECK(variant("host=", "host=imap-.gmail.com\n") != NULL);
    CHECK(variant("host=", "host=imap.gmail.com.\n") != NULL);
    CHECK(variant("port=", "port=0993\n") != NULL);                 // a leading zero
    CHECK(variant("port=", "port=65536\n") != NULL);
    CHECK(variant("port=", "port=0\n") != NULL);
    CHECK(variant("port=", "port=+993\n") != NULL);
    CHECK(variant("user=", "user=me @example.com\n") != NULL);      // a space
    CHECK(variant("user=", "user=\n") != NULL);
    CHECK(variant("cap=", "cap=2001\n") != NULL);
    CHECK(variant("cap=", "cap=0500\n") != NULL);
    CHECK(variant("cap=", "cap=1\n") == NULL);
    CHECK(variant("smtp=", "smtp=SMTP.gmail.com\n") != NULL);
    CHECK(variant("smtp=", "smtp=\n") != NULL);
    CHECK(variant("smtp_port=", "smtp_port=0465\n") != NULL);
    CHECK(variant("smtp_port=", "smtp_port=0\n") != NULL);
    CHECK(variant("sent=", "sent=append\n") == NULL);
    CHECK(acct.sent_append);
    CHECK(variant("sent=", "sent=Server\n") != NULL);
    CHECK(variant("sent=", "sent=\n") != NULL);
    CHECK(variant("sent=", "sent=both\n") != NULL);
    CHECK(variant("secret=", "secret=" "000102030405060708090A0B0C0D0E0F101112131415161718191a1b"
                             "1c1d1e1f202122232425262728292a2b2c2d2e2f\n") != NULL);   // upper hex
}

TEST(the_layout_is_fixed) {
    CHECK(variant("v=", "v=4\n") != NULL);                          // without its line
    CHECK(variant("v=", "v=5\n") != NULL);
    CHECK(variant("smtp_port=", "smtp_port=587\nsmtp_tls=starttls\n") != NULL);   // v=3 with it
    // A version 1 file (before sending) is refused with what to do.
    const char *v1 = parse("v=1\nhost=imap.gmail.com\nport=993\nuser=me@example.com\n"
                           "from=me@example.com\ncap=500\nsecret=" SECRET "\n");
    CHECK(v1 != NULL && strstr(v1, "add it again") != NULL);
    CHECK(variant("from=", "") != NULL);                             // a line missing
    CHECK(variant("sent=", "") != NULL);
    CHECK(variant("smtp=", "") != NULL);
    CHECK(variant("cap=", "cap=500\nextra=1\n") != NULL);            // a line too many
    CHECK(parse("v=2\nport=993\nhost=imap.gmail.com\nsmtp=smtp.gmail.com\nsmtp_port=465\n"
                "user=a\nfrom=a\nsent=server\ncap=5\nsecret=" SECRET "\n") != NULL);  // out of order
    char buf[1024];
    snprintf(buf, sizeof(buf), "%s\n", good);                        // more after the secret
    CHECK(parse(buf) != NULL);
    snprintf(buf, sizeof(buf), "%.*s", (int)strlen(good) - 1, good); // no final '\n'
    CHECK(parse(buf) != NULL);
    CHECK(parse("v=2\r\nhost=imap.gmail.com\r\nport=993\r\nsmtp=smtp.gmail.com\r\n"
                "smtp_port=465\r\nuser=a\r\nfrom=a\r\nsent=server\r\ncap=5\r\n"
                "secret=" SECRET "\r\n") != NULL);                   // CRLF
    char nul[sizeof(good)];
    memcpy(nul, good, sizeof(good));
    nul[30] = '\0';                                                  // a NUL inside a line
    CHECK(mail_account_parse(1000, "work", nul, sizeof(good) - 1, &acct) != NULL);
}

TEST(the_secret_is_a_sealed_password) {
    CHECK(variant("secret=", "secret=00\n") != NULL);                // shorter than nonce + tag
    CHECK(variant("secret=", "secret=000102030405060708090a0b0c0d0e0f101112131415161718191a1b\n")
          != NULL);                                                  // 28 bytes: no password
    CHECK(variant("secret=", "secret=000102030405060708090a0b0c0d0e0f101112131415161718191a1b1"
                             "\n") != NULL);                         // odd
    static char longer[512];
    int k = snprintf(longer, sizeof(longer), "secret=");
    for (int i = 0; i < MAIL_SEALED_MAX + 1; i++)                    // a password over 128
        k += snprintf(longer + k, sizeof(longer) - (size_t)k, "ab");
    snprintf(longer + k, sizeof(longer) - (size_t)k, "\n");
    CHECK(variant("secret=", longer) != NULL);
}

// #527 (F045): mail add takes only a From that mail send can send from: a bare login (the default
// when nothing is typed) or anything without a domain is refused before it's saved.
TEST(a_from_without_a_domain_is_refused) {
    CHECK(mail_account_from_ok("me@example.com"));
    CHECK(mail_account_from_ok("first.last+tag@mail.example.org"));
    CHECK(!mail_account_from_ok("jdoe"));
    CHECK(!mail_account_from_ok("jdoe@"));
    CHECK(!mail_account_from_ok("@example.com"));
    CHECK(!mail_account_from_ok("a b@example.com"));
    CHECK(!mail_account_from_ok(""));
}

TEST(names) {
    CHECK(mail_name_ok("work"));
    CHECK(mail_name_ok("a-1"));
    CHECK(mail_name_ok("abcdefghijklmnop"));                         // 16
    CHECK(!mail_name_ok("abcdefghijklmnopq"));
    CHECK(!mail_name_ok(""));
    CHECK(!mail_name_ok("_accts"));
    CHECK(!mail_name_ok("Work"));
    CHECK(!mail_name_ok("a/b"));
    CHECK(!mail_name_ok(".."));
    CHECK(mail_account_parse(1000, "../x", good, strlen(good), &acct) != NULL);
}

TEST(format_needs_valid_fields_and_a_secret) {
    CHECK(parse(good) == NULL);
    acct.sealed_len = 0;
    CHECK_EQ(mail_account_format(&acct, out, sizeof(out)), 0);
    CHECK(parse(good) == NULL);
    strcpy(acct.host, "Bad Host");
    CHECK_EQ(mail_account_format(&acct, out, sizeof(out)), 0);
    CHECK_EQ(mail_account_aad(&acct, out, sizeof(out)), 0);
    CHECK(parse(good) == NULL);
    CHECK_EQ(mail_account_format(&acct, out, 50), 0);                // doesn't fit
}

int main(void) {
    RUN(a_good_file_parses_and_formats_back);
    RUN(a_starttls_account_is_version_4);
    RUN(the_bytes_bound_are_the_stored_lines);
    RUN(the_owner_is_bound_and_not_stored);
    RUN(each_value_has_one_spelling);
    RUN(the_layout_is_fixed);
    RUN(the_secret_is_a_sealed_password);
    RUN(names);
    RUN(a_from_without_a_domain_is_refused);
    RUN(format_needs_valid_fields_and_a_secret);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
