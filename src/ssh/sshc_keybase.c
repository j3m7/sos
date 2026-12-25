// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's side of sealing the users' SSH keys (see sshc_keybase.h).

#include "ssh/sshc_keybase.h"

#include "core/keyprov.h"
#include "core/random.h"
#include "mail/mailkey.h"

// The sealing key, wiped by the caller. NULL, or why there is none.
static const char *sealing_key(uint8_t out[SSHC_KEY_LEN]) {
    _Static_assert(SSHC_KEY_LEN == MAIL_KEY_LEN, "one length of key");
    const char *why = mailkey_unavailable();
    if (!why && !mailkey_derive(MAILKEY_SSH_USER, out))
        why = "deriving the sealing key failed";
    return why;
}

const char *sshc_keybase_make(uint16_t uid, const char *comment, sshc_key_t *k) {
    uint8_t key[SSHC_KEY_LEN];
    const char *err = sealing_key(key);
    if (!err)
        err = sshc_key_make(key, random_bytes, NULL, uid, comment, k);
    keyprov_wipe(key, sizeof(key));
    return err;
}

const char *sshc_keybase_open(uint16_t uid, const sshc_key_t *k, uint8_t seed[SSHC_KEY_LEN]) {
    uint8_t key[SSHC_KEY_LEN];
    const char *err = sealing_key(key);
    if (!err)
        err = sshc_key_open(key, uid, k, seed);
    keyprov_wipe(key, sizeof(key));
    return err;
}
