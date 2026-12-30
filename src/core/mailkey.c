// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The keys that seal what clients keep on the card (see mailkey.h).

#include "core/mailkey.h"

#include <string.h>

#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/settings.h"

// In RAM while the board runs: the owner secret it's combined with can change after the key
// provider has locked (`config reset`, then a new setup). Nothing copies it elsewhere.
static uint8_t base[KEYPROV_KEY_LEN];
static bool have_base;

void mailkey_init(void) {
    have_base = keyprov_derive(KEYPROV_MAIL_SEAL_BASE, base);
    if (!have_base)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR,
                "ssh, secret: no key to seal passwords and keys with (see `rootsecret`): they "
                "can't be added or used");
}

const char *mailkey_unavailable(void) {
    if (!have_base)
        return "this board has no root secret to seal secrets with (see `rootsecret`)";
    if (!settings_has_owner_secret())
        return "the board has no owner secret yet: set it up and save the configuration first";
    return NULL;
}

// Each use's own name in the derivation. ("SOS v1 mail account key" was the firmware mail's: not to be taken.)
static const char *const use_info[MAILKEY_USES] = {
    [MAILKEY_SSH_USER] = "SOS v1 ssh user key",
    [MAILKEY_SECRETS] = "SOS v1 server secret key",
};

bool mailkey_derive(mailkey_use_t use, uint8_t out[MAILKEY_LEN]) {
    const char *info = (unsigned)use < MAILKEY_USES ? use_info[use] : NULL;
    if (info && !mailkey_unavailable() &&
        keyprov_hkdf(base, sizeof(base), settings_owner_secret(), CONFIG_OWNER_SECRET_LEN,
                     (const uint8_t *)info, strlen(info), out, MAILKEY_LEN))
        return true;
    keyprov_wipe(out, MAILKEY_LEN);
    return false;
}
