// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "ssh/hostkey.h"

#include <stdio.h>
#include <string.h>

#include "hardware/flash.h"
#include "pico/stdlib.h"

#include <wolfssh/ssh.h>
#include <wolfssh/keygen.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/flashop.h"
#include "core/health.h"
#include "core/keyprov.h"
#include "core/keysector.h"
#include "core/log.h"
#include "core/random.h"
#include "core/seal.h"
#include "core/consoleonly.h"
#include "core/settings.h"
#include "ssh/hostkey_record.h"
#include "ssh/sshd.h"

// The host key is the first page of the key sector (core/keysector.h), which survives
// reflashing. It's stored sealed (ssh/hostkey_record.h) under a key made from two things: a
// base key derived from the board's root secret, and the owner secret in the configuration.
// Erasing the configuration therefore makes the stored host key unreadable, and the next
// setup makes a new one.
//
// The base key is derived once at boot, before the key provider locks, and kept here in RAM:
// the host key may have to be made later, when a board that started without a configuration
// is set up. The key in use is kept in RAM too, since the SSH server needs it for every
// connection.

_Static_assert(HOSTREC_PAGE == FLASH_PAGE_SIZE, "the record is one flash page");
_Static_assert(HOSTREC_KEY_LEN == KEYPROV_KEY_LEN && HOSTREC_KEY_LEN == SEAL_KEY_LEN,
               "the base key, the owner key and the seal key are the same size");
_Static_assert(HOSTREC_OWNER_LEN == CONFIG_OWNER_SECRET_LEN,
               "the owner key is derived from the whole owner secret");

static uint8_t base[HOSTREC_KEY_LEN];       // from the root secret; zero if there is none
static bool have_base;
static uint8_t key_der[HOSTREC_PAGE];       // the private key in use
static uint32_t key_len;
static bool have_key;
static bool held_back;                      // a write waits for the end of this image's trial
static bool gave_up;                        // it failed for a reason that won't change before a reboot
static bool refused;                        // ...or because a health check refused a new key
static bool said_no_owner;
// For the `hostkey` health check: a SHA-256 of the key sector's page as it was when the key in
// use was opened or stored (the sealed record as stored: ciphertext, not key material), so the
// check can see whether what is stored is still the key being served without opening it. Every
// path here that rewrites the page records it again or clears it.
static uint8_t page_digest[WC_SHA256_DIGEST_SIZE];
static bool have_digest;
static bool in_use_unsealed;                // the key in use is a plain record, used as it is
static uint8_t page[HOSTREC_PAGE];          // a record being built

static void wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--)
        *v++ = 0;
}

// `config reset` (core/settings.h): the host key was the old owner's. SSH stops now (it would
// otherwise go on answering with the old key until a reboot) and starts again, with a new host
// key, once the board is set up.
static void owner_gone(void) {
    sshd_stop();
    hostkey_owner_gone();
}

void hostkey_init(void) {
    settings_on_owner_gone(owner_gone);
    have_base = keyprov_derive(KEYPROV_HOSTKEY_SEAL, base);
}

// Seal key_der[0..len) under the owner's key and store it, in both copies (#410): the second
// copy (its own sector) first, read back, and only then the key sector's page, which is erased
// and rewritten for this (keysector_write). A power cut at any point leaves one whole copy, of
// the old key or the new.
static bool store_sealed(const sealer_t *sealer, uint32_t len) {
    if (flashop_holding()) {
        held_back = true;
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                "hostkey: not stored while this firmware is on trial");
        return false;
    }
    bool ok = hostrec_seal(page, sealer, key_der, len) && keysector_copy_write(page) &&
              hostrec_kind(keysector_copy_page()) == HOSTREC_SEALED &&
              keysector_write(KEYSECTOR_HOSTKEY, page) &&
              hostrec_kind(keysector_page(KEYSECTOR_HOSTKEY)) == HOSTREC_SEALED;
    wipe(page, sizeof(page));
    return ok;
}

// The copy in use opened; the other copy differs from it (torn, missing, an earlier owner's or
// older firmware's): make it the same, one write. A healthy board, whose copies match, writes
// nothing. The page goes through `page` (RAM: the source of a flash write must be).
static void repair_other(const uint8_t *used) {
    const uint8_t *a = keysector_page(KEYSECTOR_HOSTKEY), *b = keysector_copy_page();
    if (!memcmp(a, b, HOSTREC_PAGE))
        return;
    if (flashop_holding()) {
        held_back = true;
        return;
    }
    memcpy(page, used, sizeof(page));
    bool ok = used == a ? keysector_copy_write(page) : keysector_write(KEYSECTOR_HOSTKEY, page);
    wipe(page, sizeof(page));
    log_msg(SOS_LOG_AUTH | (ok ? SOS_LOG_NOTICE : SOS_LOG_ERR),
            ok ? "hostkey: repaired the host key's %s copy from the %s (same key)"
               : "hostkey: repairing the host key's %s copy from the %s failed",
            used == a ? "second" : "first", used == a ? "first" : "second");
}

static bool make_new(const sealer_t *sealer, uint32_t *len) {
    // A new key is random numbers: refused while a check holding HEALTH_GATE_KEYS fails. No host
    // key means no sshd; the console still works.
    const char *held = health_keys_ready(HEALTH_GATE_KEYS);
    if (held) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "hostkey: no new host key made: health check %s failed",
                held);
        refused = true;
        return false;
    }
    int n = wolfSSH_MakeEd25519Key(key_der, sizeof(key_der), WOLFSSH_ED25519KEY);
    if (n <= 0 || n > HOSTREC_MAX_KEY) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "hostkey: key generation failed (%d)", n);
        return false;
    }
    if (!store_sealed(sealer, (uint32_t)n)) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "hostkey: failed to store host key in flash");
        return false;
    }
    *len = (uint32_t)n;
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
            "hostkey: stored new host key (%lu bytes, sealed for this owner)",
            (unsigned long)*len);
    return true;
}

bool hostkey_get(const uint8_t **der, uint32_t *len) {
    *der = key_der;
    *len = have_key ? key_len : 0;
    if (have_key)
        return true;
    // A refusal lasts only as long as the check fails (the latest result counts): asked again
    // once the gate is open.
    if (gave_up && refused && !health_gate(HEALTH_GATE_KEYS))
        gave_up = refused = false;
    if (gave_up)
        return false;

    // Two copies (#410): the key sector's page (A) and the second copy (B). A unless it holds
    // no record and B does (A torn by a cut, or never written).
    const uint8_t *copy_a = keysector_page(KEYSECTOR_HOSTKEY), *copy_b = keysector_copy_page();
    const uint8_t *stored = copy_a;
    if (hostrec_kind(copy_a) == HOSTREC_NONE && hostrec_kind(copy_b) != HOSTREC_NONE)
        stored = copy_b;
    int kind = hostrec_kind(stored);
    bool have_owner = settings_has_owner_secret();
    hostkey_action_t action = hostrec_decide(kind, have_base, have_owner, consoleonly());

    if (action == HOSTKEY_NONE_NO_OWNER) {
        // Not an error and not final: the board hasn't been set up. Asked again later.
        if (!said_no_owner)
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                    "hostkey: no host key yet: this board isn't set up, and its "
                    "host key belongs to its owner (it is made at setup)");
        said_no_owner = true;
        return false;
    }

    // The two seal keys, needed only here: the owner's (base and owner secret), and the base
    // alone for a record from older firmware. Used and wiped.
    seal_ctx_t owner_seal = { .random = random_bytes }, old_seal = { .random = random_bytes };
    if (have_base && have_owner)
        owner_seal.have_key = hostrec_owner_key(owner_seal.key, base, settings()->owner_secret);
    if (have_base) {
        memcpy(old_seal.key, base, sizeof(base));
        old_seal.have_key = true;
    }
    sealer_t sealer = seal_sealer(&owner_seal), old_sealer = seal_sealer(&old_seal);
    uint32_t n = 0;
    bool ok = false;
    bool left_plain = false;            // a plain key taken over but not sealed (#524)

    switch (action) {
    case HOSTKEY_OPEN:
        ok = owner_seal.have_key && hostrec_open(stored, &sealer, true, key_der, &n);
        if (!ok && owner_seal.have_key) {
            // The other copy may be the one that opens: the new owner's key in B while A still
            // holds an earlier owner's (a cut between the two writes), or A damaged.
            const uint8_t *other = stored == copy_a ? copy_b : copy_a;
            if (hostrec_kind(other) == HOSTREC_SEALED &&
                hostrec_open(other, &sealer, true, key_der, &n)) {
                stored = other;
                ok = true;
            }
        }
        if (ok)
            repair_other(stored);
        if (!ok && owner_seal.have_key) {
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                    "hostkey: the stored host key doesn't open (it belongs to an "
                    "earlier owner or root secret, or is damaged); making a NEW "
                    "host key: SSH clients will see a changed fingerprint");
            ok = make_new(&sealer, &n);
        }
        break;
    case HOSTKEY_TAKE_OVER_OLD:
        if (owner_seal.have_key && hostrec_kind(stored == copy_a ? copy_b : copy_a) ==
                                       HOSTREC_SEALED) {
            // A cut between B's and A's writes of the one-time migration, then A damaged:
            // B may already hold this owner's copy of the same key (#524, audit F112).
            const uint8_t *other = stored == copy_a ? copy_b : copy_a;
            if (hostrec_open(other, &sealer, true, key_der, &n)) {
                repair_other(other);
                ok = true;
                break;
            }
        }
        if (owner_seal.have_key && hostrec_open(stored, &old_sealer, true, key_der, &n)) {
            // From firmware before host keys were tied to the owner: keep the key (and its
            // fingerprint) and store it the new way.
            ok = true;
            if (store_sealed(&sealer, n))
                log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                        "hostkey: the stored host key is now sealed for this "
                        "owner (same key, same fingerprint)");
            else if (!held_back)
                log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                        "hostkey: sealing the stored host key for this owner "
                        "failed; it stays as it was");
        } else if (owner_seal.have_key) {
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                    "hostkey: the stored host key doesn't open (sealed under "
                    "another root secret, or damaged); making a NEW host key: "
                    "SSH clients will see a changed fingerprint");
            ok = make_new(&sealer, &n);
        }
        break;
    case HOSTKEY_TAKE_OVER_PLAIN:
        if (owner_seal.have_key && hostrec_open(stored, NULL, false, key_der, &n)) {
            ok = true;
            if (store_sealed(&sealer, n))
                log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                        "hostkey: sealed the stored host key (same key, same "
                        "fingerprint)");
            else {
                // Still a plaintext key in flash: `health` must say so (#524, audit F113).
                left_plain = true;
                if (!held_back)
                    log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                            "hostkey: sealing the stored host key failed; it stays "
                            "unsealed");
            }
        }
        break;
    case HOSTKEY_MAKE_NEW:
        if (owner_seal.have_key) {
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, kind == HOSTREC_SEALED_OLD
                        ? "hostkey: the stored host key isn't tied to an owner, and a "
                          "console-only board doesn't carry it over; making a new host key"
                        : kind == HOSTREC_PLAIN
                              ? "hostkey: the stored host key is unsealed and isn't used; making "
                                "a new host key"
                              : "hostkey: no valid host key in flash, generating Ed25519 key...");
            ok = make_new(&sealer, &n);
        }
        break;
    case HOSTKEY_USE_PLAIN_UNSEALED:
        ok = hostrec_open(stored, NULL, false, key_der, &n);
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "hostkey: the host key is stored unsealed and there's no key to "
                "seal it with (see `rootsecret`); using it as it is");
        break;
    case HOSTKEY_NONE_NO_KEYS:
        // Without the root secret a sealed key can't be opened and a new one couldn't be
        // sealed. No host key, so no SSH, until that's put right.
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "hostkey: no host key: there's no key to %s (see `rootsecret`)",
                kind == HOSTREC_SEALED || kind == HOSTREC_SEALED_OLD ? "open the stored one with"
                                                                      : "seal a new one with");
        break;
    case HOSTKEY_NONE_NO_OWNER:
        break;                          // handled above
    }
    if (have_base && have_owner && !owner_seal.have_key)
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "hostkey: making the key that seals the host key failed");

    seal_wipe(&owner_seal);
    seal_wipe(&old_seal);
    if (ok) {
        have_key = true;
        key_len = n;
        // The page as it is now, after any store above.
        have_digest = wc_Sha256Hash(keysector_page(KEYSECTOR_HOSTKEY), HOSTREC_PAGE,
                                    page_digest) == 0;
        in_use_unsealed = action == HOSTKEY_USE_PLAIN_UNSEALED || left_plain;
    } else {
        wipe(key_der, sizeof(key_der));
        gave_up = true;                 // a reboot tries again
    }
    *len = have_key ? key_len : 0;
    return ok;
}

void hostkey_after_trial(void) {
    if (!held_back)
        return;
    held_back = false;
    if (!have_key) {
        gave_up = refused = false;      // the next hostkey_get() makes one, and can store it
        return;
    }
    // The key in use, as it is: the SSH server points to it.
    seal_ctx_t seal = { .random = random_bytes };
    seal.have_key = have_base && settings_has_owner_secret() &&
                    hostrec_owner_key(seal.key, base, settings()->owner_secret);
    sealer_t sealer = seal_sealer(&seal);
    bool ok = seal.have_key && store_sealed(&sealer, key_len);
    seal_wipe(&seal);
    if (ok) {
        in_use_unsealed = false;
        have_digest = wc_Sha256Hash(keysector_page(KEYSECTOR_HOSTKEY), HOSTREC_PAGE,
                                    page_digest) == 0;
    }
    log_msg(SOS_LOG_AUTH | (ok ? SOS_LOG_NOTICE : SOS_LOG_ERR),
            ok ? "hostkey: stored in this firmware's format (same key)"
               : "hostkey: storing the host key failed; it stays as it was until the next start");
}

void hostkey_owner_gone(void) {
    wipe(key_der, sizeof(key_der));
    key_len = 0;
    have_key = false;
    gave_up = false;                    // what failed for the old owner may not for the next
    refused = false;
    said_no_owner = false;
    have_digest = false;
    in_use_unsealed = false;
}

void hostkey_health(hostkey_health_t *out) {
    out->have_key = have_key;
    out->gave_up = gave_up;
    out->unsealed = in_use_unsealed;
    out->page_matches = false;
    uint8_t now[sizeof(page_digest)];
    if (have_key && have_digest &&
        wc_Sha256Hash(keysector_page(KEYSECTOR_HOSTKEY), HOSTREC_PAGE, now) == 0)
        out->page_matches = memcmp(now, page_digest, sizeof(now)) == 0;
}
