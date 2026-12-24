// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/irc/irc_conf.c with anything as the settings file (its user can write one by hand). A file
// that reads has one spelling: written again it is the same bytes. And its parts pass the checks
// the command's words go through.

#include <stdlib.h>
#include <string.h>

#include "irc/irc_conf.h"

#include "fuzz.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    irc_conf_t c, d = {0};
    char out[IRC_CONF_FILE_MAX];
    const char *err = irc_conf_parse(7, (const char *)data, size, &c);
    if (c.owner != 7)
        abort();
    if (err) {
        if (c.host[0] || c.nick[0] || c.user[0] || c.sealed_len)
            abort();
        return 0;
    }
    size_t n = irc_conf_write(&c, out, sizeof(out));
    if (n != size || memcmp(out, data, n) != 0)
        abort();
    if (irc_conf_server(&d, c.host) || irc_conf_nick(&d, c.nick) || !c.port ||
        (c.user[0] && (irc_conf_user(&d, c.user) || c.plain)) || c.sealed_len > IRC_SEALED_MAX)
        abort();
    return 0;
}
