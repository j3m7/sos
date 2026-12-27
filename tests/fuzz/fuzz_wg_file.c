// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/net/wg_file.c: a file for `wg import`. What it takes must be whole, and pass through the
// settings record unchanged.

#include "fuzz.h"

#include <stdlib.h>
#include <string.h>

#include "net/wg_file.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *text = malloc(size + 1);          // no more than it may use, so that a step past it is seen
    if (!text)
        abort();
    memcpy(text, data, size);
    static wg_conf_t c, was, got;
    static settings_network_t net;
    static const settings_identity_t id;
    wg_file_note_t note;
    memset(&c, 0, sizeof(c));
    c.port = 7;
    was = c;
    if (wg_file_parse(text, size, &c, &note)) {
        if (memcmp(&c, &was, sizeof(c)))
            abort();
    } else {
        memset(&net, 0, sizeof(net));
        wg_conf_put(&c, &net);
        wg_conf_get(&id, &net, &got);
        if (c.allowed_count > NET_ALLOWED || c.dns_count > NET_DNS || got.prefix != c.prefix ||
            got.allowed_count != c.allowed_count || strcmp(got.host, c.host))
            abort();
    }
    free(text);
    return 0;
}
