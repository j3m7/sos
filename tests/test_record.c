// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The record of changes (src/shell/record.c, docs/design/users.md §8.4): the one tail every
// root-gated change ends with, who made it, however the line is long.

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "core/log.h"
#include "shell/shell.h"
#include "test.h"

static char logged[512];             // the last line
static char lines[4][512];           // every line since forget()
static int n_lines;
static int priority_seen;

static void forget(void) {
    n_lines = 0;
    logged[0] = '\0';
}

void log_msg(int priority, const char *fmt, ...) {
    priority_seen = priority;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged, sizeof(logged), fmt, ap);
    va_end(ap);
    if (n_lines < 4)
        snprintf(lines[n_lines], sizeof(lines[0]), "%s", logged);
    n_lines++;
}

static uint64_t now_us = 1000;
uint64_t shell_now_us(void) { return now_us; }

static const char *who_comes_from = "(SHA256:abcdefghijklmnopqrstuvwxyz0123456789ABCDEFG laptop) from 192.168.1.79";
static void identity(const shell_t *sh, char *out, size_t len) {
    (void)sh;
    snprintf(out, len, "%s", who_comes_from);
}

static const shell_io_t console_io = {.name = "console", .console = true};
static const shell_io_t ssh_io = {.name = "ssh", .identity = identity};
static const shell_io_t bare_io = {.name = "other"};      // a channel with nothing to add

static shell_t make(const shell_io_t *io, uint16_t uid, const char *user) {
    shell_t sh = {.io = io, .login_uid = uid};
    snprintf(sh.login_user, sizeof(sh.login_user), "%s", user);
    return sh;
}

TEST(the_console_is_named_by_where_it_is) {
    shell_t sh = make(&console_io, SHELL_UID_ROOT, "root");
    shell_log_change(&sh, "config: wifi country %s", "DE");
    CHECK(!strcmp(logged, "config: wifi country DE, by root on the console"));
    CHECK_EQ(priority_seen, SOS_LOG_AUTH | SOS_LOG_NOTICE);
}

// An ordinary user's changes have a limit, one for each user; root's never, nor what root's
// schedule and scripts do.
TEST(a_users_changes_have_a_limit) {
    shell_t root = make(&bare_io, SHELL_UID_ROOT, "root");
    shell_t nobody = make(&bare_io, SHELL_UID_NOBODY, "");
    shell_t alice = make(&bare_io, 1001, "alice"), bob = make(&bare_io, 1002, "bob");
    forget();
    for (unsigned i = 0; i < LOG_SPARE + 7; i++)
        shell_log_change(&alice, "one");
    CHECK_EQ(n_lines, LOG_SPARE + 1);
    CHECK(!strcmp(logged, "many changes: most are left out here from now on, by alice"));
    forget();
    shell_log_change(&bob, "two");
    CHECK_EQ(n_lines, 1);
    for (unsigned i = 0; i < 2 * LOG_SPARE; i++) {
        shell_log_change(&root, "three");
        shell_log_change(&nobody, "four");
    }
    CHECK_EQ(n_lines, 1 + 4 * LOG_SPARE);
    forget();
    shell_log_change(&alice, "five");
    CHECK_EQ(n_lines, 0);
    now_us += LOG_SPARE_US;
    shell_log_change(&alice, "six");
    CHECK_EQ(n_lines, 2);
    CHECK(!strcmp(lines[0], "8 changes were left out before this, by alice"));
    CHECK(!strcmp(lines[1], "six, by alice"));
    // More users than there are places: each still gets its lines, and the one that used most keeps
    // its place, so nothing starts afresh for it.
    forget();
    for (uint16_t u = 0; u < 20; u++) {
        shell_t sh = make(&bare_io, (uint16_t)(1100 + u), "x");
        shell_log_change(&sh, "seven");
    }
    CHECK_EQ(n_lines, 20);
    forget();
    shell_log_change(&alice, "eight");
    CHECK_EQ(n_lines, 1);
    CHECK(!strstr(logged, "eight"));
}

TEST(root_over_ssh_is_named_by_user_key_and_address) {
    shell_t sh = make(&ssh_io, SHELL_UID_ROOT, "root");
    forget();
    shell_log_change(&sh, "config: ntp sync off");
    CHECK(!strcmp(logged, "config: ntp sync off, by root (SHA256:abcdefghijklmnopqrstuvwxyz0123456789ABCDEFG "
                          "laptop) from 192.168.1.79"));
    char by[160];
    shell_by(&sh, by, sizeof(by));
    CHECK(!strncmp(by, "root (SHA256:", 13));
    CHECK(!strstr(logged, "key 1"));                    // never the key's number
}

TEST(a_channel_with_nothing_to_add_is_the_user_alone) {
    shell_t sh = make(&bare_io, SHELL_UID_ROOT, "root");
    shell_log_change(&sh, "config: x");
    CHECK(!strcmp(logged, "config: x, by root"));
    shell_t none = make(&bare_io, SHELL_UID_NOBODY, "");
    shell_log_change(&none, "config: x");
    CHECK(!strcmp(logged, "config: x, by a script"));
    shell_log_change(NULL, "config: x");
    CHECK(!strcmp(logged, "config: x, by a script"));
}

// A message too long for the log with a short tail (the console) is cut in its body; with a long
// one (key and address over SSH) it goes in two lines, the second one whole in its tail.
TEST(a_long_message_gives_way_before_the_tail) {
    char big[400];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    shell_t con = make(&console_io, SHELL_UID_ROOT, "root");
    forget();
    shell_log_change(&con, "config: %s", big);
    CHECK_EQ(n_lines, 1);
    CHECK(strlen(logged) <= LOG_LINE_MAX - 16);
    CHECK(strstr(logged, "..., by root on the console") != NULL);

    shell_t sh = make(&ssh_io, SHELL_UID_ROOT, "root");
    forget();
    shell_log_change(&sh, "config: trusted key removed (SHA256:abcdefghijklmnopqrstuvwxyz0123456789ABCDEFG desk; it was for root,alice)");
    CHECK_EQ(n_lines, 2);
    CHECK(strlen(lines[0]) <= LOG_LINE_MAX - 16 && strlen(lines[1]) <= LOG_LINE_MAX - 16);
    CHECK(strstr(lines[0], ", by root (key and address on the next line, #") != NULL);
    CHECK(strstr(lines[1], " by root (SHA256:abcdefghijklmnopqrstuvwxyz0123456789ABCDEFG laptop) from 192.168.1.79") != NULL);
    // The same tag ends the first line and starts the second: one record, read as two.
    const char *tag1 = strstr(lines[0], ", #");
    CHECK(tag1 != NULL && lines[1][0] == '#' && !strncmp(lines[1], tag1 + 2, 4));
    CHECK(strstr(lines[1], "config: trusted") != NULL);        // what it was about

    // A tail of the longest allowed sizes is kept whole too.
    who_comes_from = "(SHA256:0123456789012345678901234567890123456789012 a-comment-of-the-longest-allowed-size) from 192.168.100.200";
    forget();
    shell_log_change(&sh, "config: Wi-Fi network 'office-guest' removed");
    CHECK_EQ(n_lines, 2);
    CHECK(strstr(lines[1], "from 192.168.100.200") != NULL);
    // ...and a message that fits with it is one line, the user's name made printable by the log.
    who_comes_from = "(SHA256:x) from 10.0.0.1";
    forget();
    shell_log_change(&sh, "config: y");
    CHECK_EQ(n_lines, 1);
}

int main(void) {
    RUN(the_console_is_named_by_where_it_is);
    RUN(a_users_changes_have_a_limit);
    RUN(root_over_ssh_is_named_by_user_key_and_address);
    RUN(a_channel_with_nothing_to_add_is_the_user_alone);
    RUN(a_long_message_gives_way_before_the_tail);
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures != 0;
}
