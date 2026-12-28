// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's side of sealing mail passwords (see mailkey.h).

#include "mail/mailkey.h"

#include <string.h>

#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/settings.h"
#include "mail/mailseal.h"

// In RAM while the board runs: the owner secret it's combined with can change after the key
// provider has locked (`config reset`, then a new setup). Nothing copies it elsewhere.
static uint8_t base[KEYPROV_KEY_LEN];
static bool have_base;

void mailkey_init(void) {
    have_base = keyprov_derive(KEYPROV_MAIL_SEAL_BASE, base);
    if (!have_base)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR,
                "mail, irc, ssh: no key to seal passwords and keys with (see `rootsecret`): they "
                "can't be added or used");
}

const char *mailkey_unavailable(void) {
    if (!have_base)
        return "this board has no root secret to seal secrets with (see `rootsecret`)";
    if (!settings_has_owner_secret())
        return "the board has no owner secret yet: set it up and save the configuration first";
    return NULL;
}

static bool account_key(uint8_t out[MAIL_KEY_LEN]) {
    return !mailkey_unavailable() &&
           mailseal_account_key(base, settings_owner_secret(), CONFIG_OWNER_SECRET_LEN, out);
}

// Each use's own name in the derivation. Mail's is in mailseal.c, "SOS v1 mail account key".
static const char *const use_info[MAILKEY_USES] = {
    [MAILKEY_IRC] = "SOS v1 irc account key",
    [MAILKEY_SSH_USER] = "SOS v1 ssh user key",
    [MAILKEY_SECRETS] = "SOS v1 server secret key",
};

bool mailkey_derive(mailkey_use_t use, uint8_t out[MAIL_KEY_LEN]) {
    const char *info = (unsigned)use < MAILKEY_USES ? use_info[use] : NULL;
    if (info && !mailkey_unavailable() &&
        keyprov_hkdf(base, sizeof(base), settings_owner_secret(), CONFIG_OWNER_SECRET_LEN,
                     (const uint8_t *)info, strlen(info), out, MAIL_KEY_LEN))
        return true;
    keyprov_wipe(out, MAIL_KEY_LEN);
    return false;
}

const char *mailkey_seal(mail_account_t *a, const char *pw, size_t n) {
    uint8_t key[MAIL_KEY_LEN];
    a->sealed_len = 0;
    if (!account_key(key))
        return mailkey_unavailable() ? mailkey_unavailable() : "deriving the account key failed";
    const char *err = mailseal_seal(key, random_bytes, NULL, a, pw, n);
    keyprov_wipe(key, sizeof(key));
    return err;
}

const char *mailkey_open(const mail_account_t *a, char *out, size_t cap) {
    uint8_t key[MAIL_KEY_LEN];
    memset(out, 0, cap);
    if (!account_key(key))
        return mailkey_unavailable() ? mailkey_unavailable() : "deriving the account key failed";
    const char *err = mailseal_open(key, a, out, cap);
    keyprov_wipe(key, sizeof(key));
    return err;
}
