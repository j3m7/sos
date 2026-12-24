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
    char big[IRC_USER_MAX + 2];
    memset(big, 'a', sizeof(big));
    big[IRC_USER_MAX + 1] = '\0';
    CHECK(irc_conf_user(&c, big) != NULL);
    CHECK(!irc_conf_user(&c, big + 1));
}

TEST_MAIN(
    RUN(servers);
    RUN(names);
)
