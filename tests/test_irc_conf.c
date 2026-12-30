// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// apps/irc/irc_conf.c: the server, the nickname, the account, the secret's name, and the file.

#include <string.h>

#include "irc_conf.h"

#include "test.h"

TEST(servers) {
    irc_conf_t c = {0};
    CHECK(!irc_conf_server(&c, "irc.example.org"));
    CHECK(!strcmp(c.host, "irc.example.org"));
    CHECK_EQ(c.port, 6697);
    c.plain = true;
    CHECK(!irc_conf_server(&c, "10.0.0.5"));
    CHECK_EQ(c.port, 6667);
    CHECK(!irc_conf_server(&c, "a:65535"));
    CHECK_EQ(c.port, 65535);
    static const char *const bad[] = {"", ":1", "a:", "a:0", "a:65536", "a:99999999999", "a:1x",
                                      "a b", "-a", ".a", "a\x1b", "a:1:2"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(irc_conf_server(&c, bad[i]) != NULL);
    char big[IRC_HOST_MAX + 2];
    memset(big, 'a', sizeof(big));
    big[IRC_HOST_MAX + 1] = '\0';
    CHECK(irc_conf_server(&c, big) != NULL);
    CHECK(!irc_conf_server(&c, big + 1));
    CHECK_EQ(strlen(c.host), IRC_HOST_MAX);
}

TEST(names) {
    irc_conf_t c = {0};
    CHECK(!irc_conf_nick(&c, "board_1"));
    CHECK(!strcmp(c.nick, "board_1"));
    CHECK(irc_conf_nick(&c, "1") != NULL);
    CHECK(!irc_conf_user(&c, "me@example.org"));
    CHECK(!strcmp(c.user, "me@example.org"));
    CHECK(irc_conf_user(&c, "") != NULL);
    CHECK(irc_conf_user(&c, "a b") != NULL);
    CHECK(irc_conf_user(&c, "caf\xc3\xa9") != NULL);
    char big[IRC_USER_MAX + 2];
    memset(big, 'a', sizeof(big));
    big[IRC_USER_MAX + 1] = '\0';
    CHECK(irc_conf_user(&c, big) != NULL);
    CHECK(!irc_conf_user(&c, big + 1));
    CHECK(!irc_conf_secret(&c, "irc-2"));
    CHECK(!strcmp(c.secret, "irc-2"));
    CHECK(irc_conf_secret(&c, "") != NULL);
    CHECK(irc_conf_secret(&c, "Irc") != NULL);
    CHECK(irc_conf_secret(&c, "../x") != NULL);
    CHECK(irc_conf_secret(&c, big + 1 + IRC_USER_MAX - IRC_SECRET_MAX - 1) != NULL);
    CHECK(!irc_conf_secret(&c, big + 1 + IRC_USER_MAX - IRC_SECRET_MAX));
}

#define FILE1 "v=1\nhost=irc.example.org\nport=6697\ntls=yes\nnick=me\nuser=alice\nsecret="
#define HEX29 "000102030405060708090a0b0c0d0e0f101112131415161718191a1bff"

static const char *parse(const char *text, irc_conf_t *c, bool *old) {
    return irc_conf_parse(text, strlen(text), c, old);
}

TEST(the_file_goes_both_ways) {
    irc_conf_t c;
    bool old = true;
    char text[IRC_CONF_FILE_MAX];
    CHECK(!parse(FILE1 "work\n", &c, &old));
    CHECK(!old);
    CHECK(!strcmp(c.host, "irc.example.org") && c.port == 6697 && !c.plain);
    CHECK(!strcmp(c.nick, "me") && !strcmp(c.user, "alice") && !strcmp(c.secret, "work"));
    CHECK_EQ(irc_conf_write(&c, text, sizeof(text)), strlen(FILE1 "work\n"));
    CHECK(!strcmp(text, FILE1 "work\n"));
    CHECK(!parse(FILE1 "\n", &c, NULL));
    CHECK_EQ(c.secret[0], 0);
    CHECK(!parse("v=1\nhost=a\nport=1\ntls=no\nnick=me\nuser=\nsecret=\n", &c, NULL));
    CHECK(c.plain);
    // The longest there is.
    memset(&c, 0, sizeof(c));
    memset(c.host, 'h', IRC_HOST_MAX);
    memset(c.nick, 'n', IRC_NICK_MAX);
    memset(c.user, 'u', IRC_USER_MAX);
    memset(c.secret, 's', IRC_SECRET_MAX);
    c.port = 65535;
    size_t n = irc_conf_write(&c, text, sizeof(text));
    CHECK(n > 0);
    irc_conf_t d;
    CHECK(!irc_conf_parse(text, n, &d, NULL));
    CHECK(!strcmp(c.host, d.host) && !strcmp(c.secret, d.secret) && !strcmp(c.user, d.user));
    CHECK_EQ(irc_conf_write(&c, text, n), 0);       // no room for the NUL
}

// The client that was in the firmware kept the password sealed, in hex: the rest is taken over.
TEST(an_old_file_loses_its_password) {
    irc_conf_t c;
    bool old = false;
    CHECK(!parse(FILE1 HEX29 "\n", &c, &old));
    CHECK(old);
    CHECK_EQ(c.secret[0], 0);
    CHECK(!strcmp(c.user, "alice"));
    // The longest: 128 characters and the seal's 28 bytes.
    char text[IRC_CONF_FILE_MAX] = FILE1;
    size_t n = strlen(text);
    memset(text + n, 'a', 312);
    text[n + 312] = '\n';
    old = false;
    CHECK(!irc_conf_parse(text, n + 313, &c, &old));
    CHECK(old);
}

TEST(other_files_are_refused) {
    static const char *const bad[] = {
        "", "v=1\n", "v=2\n", FILE1, FILE1 "\n\n", FILE1 HEX29 "0\n", FILE1 "FF" HEX29 "\n",
        FILE1 "a b\n", FILE1 "../../x\n", " " FILE1 "\n", FILE1 "\nmore=1\n",
        "v=1\nhost=a\nport=01\ntls=yes\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=a\nport=\ntls=yes\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=a:5\nport=1\ntls=yes\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=\nport=1\ntls=yes\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=a\nport=1\ntls=maybe\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=a\nport=1\ntls=yes\nnick=1\nuser=\nsecret=\n",
        "v=1\nhost=a\nport=1\ntls=no\nnick=me\nuser=alice\nsecret=\n",
        "v=1\nhost=a\nport=1\ntls=yes\nnick=me\nuser=\nsecret=work\n",
        "v=1\nhost=a\nport=1\ntls=yes\nnick=me\nuser=\nsecret=" HEX29 "\n",
        "v=1\nport=1\nhost=a\ntls=yes\nnick=me\nuser=\nsecret=\n"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        irc_conf_t c;
        CHECK(parse(bad[i], &c, NULL) != NULL);
        CHECK_EQ(c.host[0], 0);
        CHECK_EQ(c.secret[0], 0);
    }
    // The old client took names of up to 128 characters: said as what it is.
    char far[IRC_CONF_FILE_MAX] = "v=1\nhost=";
    memset(far + strlen(far), 'a', 128);
    strcat(far, "\nport=1\ntls=yes\nnick=me\nuser=\nsecret=\n");
    irc_conf_t c;
    const char *why = parse(far, &c, NULL);
    CHECK(why && strstr(why, "up to 63 characters"));
    CHECK(irc_conf_parse("v=1\nhost=a\0b\n", 13, &c, NULL) != NULL);
}

TEST_MAIN(
    RUN(servers);
    RUN(names);
    RUN(the_file_goes_both_ways);
    RUN(an_old_file_loses_its_password);
    RUN(other_files_are_refused);
)
