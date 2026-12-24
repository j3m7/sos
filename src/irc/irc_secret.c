// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Sealing the IRC account's password (see irc_secret.h).

#include "irc/irc_secret.h"

#include <stdio.h>
#include <string.h>

// What the password is for. One spelling: no value has a line's end in it (irc_conf.c).
static size_t bound(const irc_conf_t *c, char *out, size_t cap) {
    int n = snprintf(out, cap, "sos irc v=1\nowner=%u\nhost=%s\nport=%u\ntls=%s\nuser=%s\n",
                     (unsigned)c->owner, c->host, (unsigned)c->port, c->plain ? "no" : "yes",
                     c->user);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

bool irc_secret_seal(const uint8_t key[SEAL_KEY_LEN],
                     bool (*rnd)(void *ctx, uint8_t *out, size_t len), void *rctx, irc_conf_t *c,
                     const char *pw, size_t n) {
    char aad[IRC_HOST_MAX + IRC_USER_MAX + 80];
    size_t aad_len = bound(c, aad, sizeof(aad));
    c->sealed_len = 0;
    if (!aad_len || !n || n > IRC_PASS_MAX || memchr(pw, '\0', n))
        return false;
    seal_ctx_t ctx = {.have_key = true, .random = rnd, .random_ctx = rctx};
    memcpy(ctx.key, key, SEAL_KEY_LEN);
    bool ok = seal_seal(&ctx, (const uint8_t *)aad, aad_len, (const uint8_t *)pw, n, c->sealed);
    seal_wipe(&ctx);
    if (ok)
        c->sealed_len = n + SEALER_OVERHEAD;
    return ok;
}

bool irc_secret_open(const uint8_t key[SEAL_KEY_LEN], const irc_conf_t *c, char *out) {
    char aad[IRC_HOST_MAX + IRC_USER_MAX + 80];
    size_t aad_len = bound(c, aad, sizeof(aad));
    memset(out, 0, IRC_PASS_MAX + 1);
    if (!aad_len || c->sealed_len <= SEALER_OVERHEAD || c->sealed_len > IRC_SEALED_MAX)
        return false;
    seal_ctx_t ctx = {.have_key = true};
    memcpy(ctx.key, key, SEAL_KEY_LEN);
    bool ok = seal_open(&ctx, (const uint8_t *)aad, aad_len, c->sealed, c->sealed_len,
                        (uint8_t *)out);
    seal_wipe(&ctx);
    if (!ok)
        memset(out, 0, IRC_PASS_MAX + 1);
    return ok;
}
