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
    return (const uint8_t *)(XIP_BASE + FLASHLAYOUT_FEATURES_OFFSET(slot));
}

static bool slot_write(void *ctx, unsigned slot, const void *data, size_t len) {
    (void)ctx;
    return persistent && flashslot_write(FLASHLAYOUT_FEATURES_OFFSET(slot), data, len);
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

featrec_status_t featstore_load(uint8_t *list, size_t cap, size_t *len) {
    seal_ctx_t seal = {0};
    *len = 0;
    if (!persistent)
        return FEATREC_NONE;
    make_key(&seal);                        // without one a record is there, and doesn't open
    sealer_t sealer = seal_sealer(&seal);
    featrec_store_t store = {slot_read, slot_write, NULL, &sealer};
    featrec_status_t st = featrec_load(&store, list, cap, len);
    seal_wipe(&seal);
    return st;
}

const char *featstore_save(const uint8_t *list, size_t len) {
    const char *why = featstore_unavailable();
    if (why)
        return why;
    // Sealing is new encrypted data, as for the configuration (core/settings.c).
    if (health_gate(HEALTH_GATE_CRYPTO))
        return "a health check failed (see `health`)";
    if (len > FEATREC_MAX)
        return "the feature settings are full";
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
    return "saving to flash failed, or newer firmware's settings are stored there";
}

void featstore_erase(void) {
    featrec_store_t store = {slot_read, slot_write, NULL, NULL};
    if (persistent && !featrec_erase(&store))
        log_msg(SOS_LOG_DAEMON | SOS_LOG_ERR, "features: erasing the settings failed");
}
