// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "ssh/hostkey.h"

#include "hardware/flash.h"

#include <wolfssh/ssh.h>
#include <wolfssh/keygen.h>

#include "core/flashop.h"
#include "core/health.h"
#include "core/log.h"
#include "core/settings.h"
#include "ssh/sshd.h"

// The host key is in the identity record (core/setrecords.h), with the owner secret: `config reset`
// destroys both, and the next owner gets a new one. Otherwise whoever wiped a board and set it up as
// theirs would answer SSH with the old key, and the previous owner's clients would trust it.

static bool held_back;                      // it waits for the end of this image's trial
static bool gave_up;                        // it failed for a reason that won't change before a reboot
static bool refused;                        // ...or because a health check refused a new key
static bool said_no_owner;

// `config reset` (core/settings.h): SSH stops now (it would otherwise go on with the old owner's
// sessions until a reboot) and starts again, with a new host key, once the board is set up.
static void owner_gone(void) {
    sshd_stop();
    hostkey_owner_gone();
}

void hostkey_init(void) {
    settings_on_owner_gone(owner_gone);
}

// A new key is random numbers, and is stored sealed: refused while a check holding either gate fails.
// No host key means no sshd; the console still works.
#define GATES (HEALTH_GATE_KEYS | HEALTH_GATE_CRYPTO)

static const char *make_new(settings_identity_t *id, void *arg) {
    (void)arg;
    int n = wolfSSH_MakeEd25519Key(id->host_key, sizeof(id->host_key), WOLFSSH_ED25519KEY);
    if (n <= 0 || n > IDENTITY_HOST_KEY_MAX)
        return "key generation failed";
    id->host_key_len = (uint8_t)n;
    return NULL;
}

bool hostkey_get(const uint8_t **der, uint32_t *len) {
    const settings_identity_t *id = settings_identity();
    *der = id->host_key;
    *len = id->host_key_len;
    if (*len)
        return true;
    // A refusal lasts only as long as the check fails (the latest result counts): asked again
    // once the gate is open.
    if (gave_up && refused && !health_gate(GATES))
        gave_up = refused = false;
    if (gave_up)
        return false;
    if (!settings_has_owner_secret()) {
        // Not an error and not final: the board hasn't been set up. Asked again later.
        if (!said_no_owner)
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                    "hostkey: no host key yet: this board isn't set up, and its "
                    "host key belongs to its owner (it is made at setup)");
        said_no_owner = true;
        return false;
    }
    refused = health_keys_ready(GATES) != NULL;
    const char *why = refused ? "a health check failed (see `health`)"
                              : settings_identity_change(make_new, NULL);
    if (why) {
        gave_up = true;                     // a reboot tries again
        held_back = flashop_holding();
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "hostkey: no new host key made: %s", why);
        return false;
    }
    *len = id->host_key_len;
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "hostkey: made and stored a new host key");
    return true;
}

void hostkey_after_trial(void) {
    if (held_back)
        held_back = gave_up = refused = false;      // the next hostkey_get() can store one
}

void hostkey_owner_gone(void) {
    held_back = gave_up = refused = said_no_owner = false;  // what failed for them may not for the next
}

void hostkey_health(hostkey_health_t *out) {
    out->have_key = settings_identity()->host_key_len != 0;
    out->gave_up = gave_up;
}
