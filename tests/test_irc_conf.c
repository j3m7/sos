// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/irc/irc_conf.c: the server, the nickname and the account.

#include <string.h>

#include "irc/irc_conf.h"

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
}

#define FILE1 "v=1\nhost=irc.example.org\nport=6697\ntls=yes\nnick=me\nuser=alice\nsecret="
#define HEX29 "000102030405060708090a0b0c0d0e0f101112131415161718191a1bff"

static const char *parse(const char *text, irc_conf_t *c) {
    return irc_conf_parse(1000, text, strlen(text), c);
}

TEST(the_file_goes_both_ways) {
    irc_conf_t c;
    char text[IRC_CONF_FILE_MAX];
    CHECK(!parse(FILE1 HEX29 "\n", &c));
    CHECK(!strcmp(c.host, "irc.example.org") && c.port == 6697 && !c.plain);
    CHECK(!strcmp(c.nick, "me") && !strcmp(c.user, "alice") && c.owner == 1000);
    CHECK_EQ(c.sealed_len, 29);
    CHECK_EQ(c.sealed[28], 0xff);
    CHECK_EQ(irc_conf_write(&c, text, sizeof(text)), strlen(FILE1 HEX29 "\n"));
    CHECK(!strcmp(text, FILE1 HEX29 "\n"));
    CHECK(!parse(FILE1 "\n", &c));
    CHECK_EQ(c.sealed_len, 0);
    CHECK(!parse("v=1\nhost=a\nport=1\ntls=no\nnick=me\nuser=\nsecret=\n", &c));
    CHECK(c.plain);
    // The longest there is.
    memset(c.host, 'h', IRC_HOST_MAX);
    c.host[IRC_HOST_MAX] = '\0';
    memset(c.nick, 'n', IRC_NICK_MAX);
    c.nick[IRC_NICK_MAX] = '\0';
    memset(c.user, 'u', IRC_USER_MAX);
    c.user[IRC_USER_MAX] = '\0';
    c.port = 65535;
    c.plain = false;
    c.sealed_len = IRC_SEALED_MAX;
    size_t n = irc_conf_write(&c, text, sizeof(text));
    CHECK(n > 0 && n < IRC_CONF_FILE_MAX - 1);
    irc_conf_t d;
    CHECK(!irc_conf_parse(1000, text, n, &d));
    CHECK(!memcmp(&c.sealed, &d.sealed, sizeof(c.sealed)) && !strcmp(c.host, d.host));
    CHECK_EQ(irc_conf_write(&c, text, n), 0);       // no room for the NUL
}

TEST(other_files_are_refused) {
    static const char *const bad[] = {
        "", "v=1\n", "v=2\n", FILE1, FILE1 "\n\n", FILE1 "00\n", FILE1 HEX29 "0\n",
        FILE1 "FF" HEX29 "\n", " " FILE1 "\n", FILE1 "\nmore=1\n",
        "v=1\nhost=a\nport=01\ntls=yes\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=a\nport=\ntls=yes\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=a:5\nport=1\ntls=yes\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=\nport=1\ntls=yes\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=a\nport=1\ntls=maybe\nnick=me\nuser=\nsecret=\n",
        "v=1\nhost=a\nport=1\ntls=yes\nnick=1\nuser=\nsecret=\n",
        "v=1\nhost=a\nport=1\ntls=no\nnick=me\nuser=alice\nsecret=\n",
        "v=1\nhost=a\nport=1\ntls=yes\nnick=me\nuser=\nsecret=" HEX29 "\n",
        "v=1\nport=1\nhost=a\ntls=yes\nnick=me\nuser=\nsecret=\n"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        irc_conf_t c;
        CHECK(parse(bad[i], &c) != NULL);
        CHECK_EQ(c.host[0], 0);
        CHECK_EQ(c.sealed_len, 0);
    }
    irc_conf_t c;
    CHECK(irc_conf_parse(0, "v=1\nhost=a\0b\n", 13, &c) != NULL);
}

TEST_MAIN(
    RUN(servers);
    RUN(names);
    RUN(the_file_goes_both_ways);
    RUN(other_files_are_refused);
)
