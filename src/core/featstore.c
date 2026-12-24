// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/featstore.h"

#include <string.h>

#include "hardware/flash.h"
#include "pico/stdlib.h"

#include "core/flashlayout.h"
#include "core/flashslot.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/seal.h"
#include "core/settings.h"

_Static_assert(FEATREC_SLOT == FLASH_SECTOR_SIZE, "a slot is one flash sector");
_Static_assert(SEAL_KEY_LEN == KEYPROV_KEY_LEN, "key sizes");

// In RAM while the board runs: the owner secret it's combined with can change after the key
// provider has locked (`config reset`, then a new setup). Nothing copies it elsewhere.
static uint8_t base[KEYPROV_KEY_LEN];
static bool have_base, persistent;

static const uint8_t *slot_read(void *ctx, unsigned slot) {
    (void)ctx;
    return flashlayout_ptr(FLASHLAYOUT_FEATURES_OFFSET(slot));
}

static bool slot_write(void *ctx, unsigned slot, const void *data, size_t len) {
    (void)ctx;
    return persistent && flashslot_write(FLASHOP_FEATURES, FLASHLAYOUT_FEATURES_OFFSET(slot), data, len);
}

void featstore_init(void) {
    extern char __flash_binary_end;
    persistent = (uintptr_t)&__flash_binary_end <= XIP_BASE + FLASHLAYOUT_FEATURES_OFFSET(0);
    if (!persistent)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR,
                "features: firmware overlaps the feature settings; they won't be used");
    have_base = keyprov_derive(KEYPROV_FEATURES_SEAL_BASE, base);
}

const char *featstore_unavailable(void) {
    if (!persistent)
        return "the firmware is too large to leave room for feature settings";
    if (!have_base)
        return "this board has no root secret to seal settings with (see `rootsecret`)";
    if (!settings_has_owner_secret())
        return "the board has no owner secret yet: set it up and save the configuration first";
    return NULL;
}

// The key, for one use. seal_wipe() it afterwards.
static bool make_key(seal_ctx_t *seal) {
    static const char info[] = "SOS v1 feature settings key";
    seal->random = random_bytes;
    seal->have_key = !featstore_unavailable() &&
                     keyprov_hkdf(base, sizeof(base), settings()->owner_secret,
                                  CONFIG_OWNER_SECRET_LEN, (const uint8_t *)info,
                                  sizeof(info) - 1, seal->key, sizeof(seal->key));
    return seal->have_key;
}

// The list, and in *lost whether the record is there and doesn't open. NULL, or why it isn't
// known what is saved: then nothing may be saved over it.
static const char *load(uint8_t *list, size_t cap, size_t *len, bool *lost) {
    seal_ctx_t seal = {0};
    *len = 0;
    *lost = false;
    if (!persistent)
        return NULL;
    bool have_key = make_key(&seal);        // without one a record is there, and doesn't open
    sealer_t sealer = seal_sealer(&seal);
    featrec_store_t store = {slot_read, slot_write, NULL, &sealer};
    featrec_status_t st = featrec_load(&store, list, cap, len);
    bool tried = seal.tried;
    seal_wipe(&seal);
    switch (st) {
    case FEATREC_OK:
    case FEATREC_NONE:
        return NULL;
    case FEATREC_UNOPENED:
        if (have_key && tried) {
            *lost = true;
            return NULL;
        }
        return featstore_unavailable() ? featstore_unavailable()
                                       : "the saved settings can't be read now (memory?): try again";
    default:
        return "the saved settings are from newer firmware";
    }
}

static const char *save(const uint8_t *list, size_t len) {
    if (flashop_holding())
        return FLASHOP_HELD_TEXT;
    // Sealing is new encrypted data, as for the configuration (core/settings.c).
    if (health_gate(HEALTH_GATE_CRYPTO))
        return "a health check failed (see `health`)";
    size_t work_len = FEATREC_HEADER + len + SEALER_OVERHEAD;
    uint8_t *work = heap_alloc_reserved(HEAP_NET, work_len);
    if (!work)
        return "not enough free memory";
    seal_ctx_t seal = {0};
    bool ok = make_key(&seal);
    if (ok) {
        sealer_t sealer = seal_sealer(&seal);
        featrec_store_t store = {slot_read, slot_write, NULL, &sealer};
        ok = featrec_save(&store, list, len, work, work_len);
    }
    seal_wipe(&seal);
    heap_release(HEAP_NET, work);
    if (ok)
        return NULL;
    log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "features: settings not saved");
    return "sealing the settings or writing them to flash failed";
}

const char *featstore_read(featstore_read_fn fn, void *arg, bool *lost) {
    size_t len;
    bool gone = false;
    if (lost)
        *lost = false;
    uint8_t *list = heap_alloc_reserved(HEAP_NET, FEATREC_MAX);
    if (!list)
        return "not enough free memory";
    const char *err = load(list, FEATREC_MAX, &len, &gone);
    if (!err && gone)
        err = "the saved settings don't open: set them up again";
    if (!err)
        fn(list, len, arg);
    if (lost)
        *lost = gone;
    keyprov_wipe(list, FEATREC_MAX);
    heap_release(HEAP_NET, list);
    return err;
}

const char *featstore_change(featstore_change_fn fn, void *arg) {
    size_t len;
    bool lost;
    const char *err = featstore_unavailable();
    if (err)
        return err;
    uint8_t *list = heap_alloc_reserved(HEAP_NET, FEATREC_MAX);
    if (!list)
        return "not enough free memory";
    err = load(list, FEATREC_MAX, &len, &lost);
    if (!err && !fn(list, &len, FEATREC_MAX, arg))
        err = "the feature settings are full";
    if (!err)
        err = save(list, len);
    if (!err && lost)
        log_msg(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                "features: the settings saved before didn't open; they are replaced");
    keyprov_wipe(list, FEATREC_MAX);
    heap_release(HEAP_NET, list);
    return err;
}

void featstore_erase(void) {
    featrec_store_t store = {slot_read, slot_write, NULL, NULL};
    if (persistent && !featrec_erase(&store))
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "features: erasing the settings failed");
}
