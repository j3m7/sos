// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// An account's settings: /var/mail/<uid>/_accounts/<account>, a text file of the user's own, a "key = value" on each line, in
// any order. Empty lines and those that begin with # don't count.
//
//   imap = imap.example.com:993        TLS from the start; without a port 993
//   user = me@example.com              the login name
//   secret = work                      the password's name (`secret add`); without the line, the account's
//   cap = 500                          how many of a folder's newest messages are kept here, 1 to 2000; 500
//
// There is no password in it, and the servers it is sent to are the secret's, so a file that somebody edited can't send it
// elsewhere. A key that isn't known is an error: a misspelt one would be missed otherwise.

#ifndef MAIL_APP_SETTINGS_H
#define MAIL_APP_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SETTINGS_FILE_MAX 2048
#define SETTINGS_NAME_MAX 16            // an account's name: a-z, 0-9 and '-'

typedef struct {
    char imap[64];
    uint16_t imap_port;
    char user[129];
    char secret[32];
    unsigned cap;
} settings_t;

bool settings_name_ok(const char *name);
// NULL, or what is wrong; *line is then its number, 0 for something that is missing.
const char *settings_parse(const char *account, const char *text, size_t n, settings_t *s, unsigned *line);

#endif
