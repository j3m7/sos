// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Sealing a mail account's password (see mailseal.h).

#include "mail/mailseal.h"

#include <string.h>

#include "core/keyprov.h"
#include "core/seal.h"

_Static_assert(MAIL_KEY_LEN == SEAL_KEY_LEN && MAIL_KEY_LEN == KEYPROV_KEY_LEN, "key sizes");

static const char info[] = "SOS v1 mail account key";

bool mailseal_account_key(const uint8_t base[MAIL_KEY_LEN], const uint8_t *owner,
                          size_t owner_len, uint8_t out[MAIL_KEY_LEN]) {
    if (keyprov_hkdf(base, MAIL_KEY_LEN, owner, owner_len, (const uint8_t *)info,
                     sizeof(info) - 1, out, MAIL_KEY_LEN))
        return true;
    keyprov_wipe(out, MAIL_KEY_LEN);
    return false;
}

const char *mailseal_password_check(const char *pw, size_t n) {
    if (n == 0 || n > MAIL_PASSWORD_MAX)
        return "the password isn't 1-128 bytes";
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)pw[i] < 0x20 || (unsigned char)pw[i] == 0x7f)
            return "the password has a control character";
    return NULL;
}

const char *mailseal_seal(const uint8_t key[MAIL_KEY_LEN],
                          bool (*rnd)(void *ctx, uint8_t *out, size_t len), void *rctx,
                          mail_account_t *a, const char *pw, size_t n) {
    a->sealed_len = 0;
    const char *bad = mailseal_password_check(pw, n);
    if (bad)
        return bad;
    char aad[MAIL_AAD_MAX];
    size_t aad_len = mail_account_aad(a, aad, sizeof(aad));
    if (aad_len == 0)
        return mail_account_check(a) ? mail_account_check(a) : "the account's lines don't fit";
    seal_ctx_t ctx = {.have_key = true, .random = rnd, .random_ctx = rctx};
    memcpy(ctx.key, key, MAIL_KEY_LEN);
    bool ok = seal_seal(&ctx, (const uint8_t *)aad, aad_len, (const uint8_t *)pw, n, a->sealed);
    seal_wipe(&ctx);
    if (!ok)
        return "sealing failed (no random numbers?)";
    a->sealed_len = n + SEALER_OVERHEAD;
    return NULL;
}

const char *mailseal_open(const uint8_t key[MAIL_KEY_LEN], const mail_account_t *a, char *out,
                          size_t cap) {
    memset(out, 0, cap);
    if (a->sealed_len <= SEALER_OVERHEAD || a->sealed_len > MAIL_SEALED_MAX ||
        cap < MAIL_PASSWORD_MAX + 1)
        return "the account has no sealed password";
    char aad[MAIL_AAD_MAX];
    size_t aad_len = mail_account_aad(a, aad, sizeof(aad));
    if (aad_len == 0)
        return "the account file isn't valid";
    seal_ctx_t ctx = {.have_key = true};
    memcpy(ctx.key, key, MAIL_KEY_LEN);
    bool ok = seal_open(&ctx, (const uint8_t *)aad, aad_len, a->sealed, a->sealed_len,
                        (uint8_t *)out);
    seal_wipe(&ctx);
    size_t n = a->sealed_len - SEALER_OVERHEAD;
    if (!ok)
        return "the password doesn't open: the account file was changed, or sealed before "
               "the configuration was erased, or on another board";
    out[n] = '\0';
    if (mailseal_password_check(out, n)) {
        keyprov_wipe(out, cap);
        return "the sealed password isn't a password";
    }
    return NULL;
}
