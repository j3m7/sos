// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/ssh/hostkey.c: the host key over the life of a board and its owners. The
// record and seal code are the real ones (hostkey_record.c, core/seal.c); the flash page, the
// key provider, the settings, key generation and the log are stand-ins here.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/config.h"
#include "core/flashop.h"
#include "core/health.h"
#include "core/keyprov.h"
#include "core/keysector.h"
#include "core/log.h"
#include "core/random.h"
#include "core/seal.h"
#include "core/settings.h"
#include "core/consoleonly.h"
#include "core/settings.h"
#include "ssh/hostkey.h"
#include "ssh/sshd.h"
#include "ssh/hostkey_record.h"
#include "test.h"

// --- stand-ins ----------------------------------------------------------------------------------------

static uint8_t flash_page[HOSTREC_PAGE];        // the key sector's host key page
static int page_writes;
static bool write_fails;
const uint8_t *keysector_page(unsigned page) { (void)page; return flash_page; }

static uint8_t copy_page[HOSTREC_PAGE];         // the second copy (its own sector, #410)
static int copy_writes;
static bool copy_write_fails;
const uint8_t *keysector_copy_page(void) { return copy_page; }
bool keysector_copy_write(const uint8_t *data) {
    if (copy_write_fails)
        return false;
    copy_writes++;
    if (data)
        memcpy(copy_page, data, HOSTREC_PAGE);
    else
        memset(copy_page, 0xff, HOSTREC_PAGE);
    return true;
}
bool keysector_write(unsigned page, const uint8_t *data) {
    (void)page;
    if (write_fails)
        return false;
    page_writes++;
    if (data)
        memcpy(flash_page, data, HOSTREC_PAGE);
    else
        memset(flash_page, 0xff, HOSTREC_PAGE);
    return true;
}

static bool have_root = true;
static uint8_t root_base[KEYPROV_KEY_LEN];
static bool provider_locked;
bool keyprov_derive(unsigned purpose, uint8_t out[KEYPROV_KEY_LEN]) {
    CHECK_EQ(purpose, KEYPROV_HOSTKEY_SEAL);
    CHECK(!provider_locked);                    // only ever asked at boot
    if (!have_root) {
        memset(out, 0, KEYPROV_KEY_LEN);
        return false;
    }
    memcpy(out, root_base, KEYPROV_KEY_LEN);
    return true;
}

static sos_config_t cfg;
const sos_config_t *settings(void) { return &cfg; }
bool settings_has_owner_secret(void) {
    for (unsigned i = 0; i < sizeof(cfg.owner_secret); i++)
        if (cfg.owner_secret[i])
            return true;
    return false;
}

static bool is_console_only;
bool consoleonly(void) { return is_console_only; }
// hostkey_init() adds its `config reset` hook (core/settings.h), which stops the SSH server: the
// tests call hostkey_owner_gone() themselves.
void settings_on_owner_gone(settings_owner_gone_fn fn) { (void)fn; }
void sshd_stop(void) {}

static unsigned rng;
bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    for (size_t i = 0; i < len; i++) {
        rng = rng * 1103515245u + 12345u;
        out[i] = (uint8_t)(rng >> 16);
    }
    return true;
}

static int keys_made;
// Stands in for wolfSSH's key generation, which hostkey.c declares itself.
int wolfSSH_MakeEd25519Key(uint8_t *out, uint32_t out_size, uint32_t size);
int wolfSSH_MakeEd25519Key(uint8_t *out, uint32_t out_size, uint32_t size) {
    (void)size;
    CHECK(out_size >= 82);
    keys_made++;
    for (unsigned i = 0; i < 82; i++)
        out[i] = (uint8_t)((unsigned)keys_made * 16 + i);  // each key made is different
    return 82;
}

// The health gate (core/health.h): a check holding HEALTH_GATE_KEYS failing, or not.
static const char *keys_held_by;
static bool on_trial;                    // core/flashop.h: this image's trial holds the stores
bool flashop_holding(void) { return on_trial; }
const char *health_gate(uint32_t gate) {
    return (gate & HEALTH_GATE_KEYS) ? keys_held_by : NULL;
}
// The gate, then the master DRBG's reseed (core/health_board.c), which doesn't fail here.
const char *health_keys_ready(uint32_t gates) {
    return health_gate(gates);
}

static char last_log[512];
void log_msg(int level, const char *fmt, ...) {
    (void)level;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_log, sizeof(last_log), fmt, ap);
    va_end(ap);
}

// --- helpers ------------------------------------------------------------------------------------------

static void new_owner(uint8_t seed) {
    for (unsigned i = 0; i < sizeof(cfg.owner_secret); i++)
        cfg.owner_secret[i] = (uint8_t)(seed + i);
}
static void no_owner(void) { memset(cfg.owner_secret, 0, sizeof(cfg.owner_secret)); }

// A boot: the base key is derived, the provider locks, and whatever RAM held is gone. The
// flash page and the configuration are what they were.
static void boot(void) {
    provider_locked = false;
    hostkey_owner_gone();                       // stands for RAM being cleared by the reset
    hostkey_init();
    provider_locked = true;
}

static void factory(void) {
    memset(flash_page, 0xff, sizeof(flash_page));
    memset(copy_page, 0xff, sizeof(copy_page));
    memset(&cfg, 0, sizeof(cfg));
    for (unsigned i = 0; i < sizeof(root_base); i++)
        root_base[i] = (uint8_t)(0xc0 + i);
    have_root = true;
    is_console_only = write_fails = copy_write_fails = false;
    page_writes = copy_writes = keys_made = 0;
    keys_held_by = NULL;
    rng = 99;
    boot();
}

static bool get(uint8_t key[82]) {
    const uint8_t *der;
    uint32_t len = 0;
    bool ok = hostkey_get(&der, &len);
    if (ok) {
        CHECK_EQ(len, 82);
        memcpy(key, der, 82);
    } else {
        CHECK_EQ(len, 0);
    }
    return ok;
}

// --- tests --------------------------------------------------------------------------------------------

// A board that isn't set up has no host key, however often it is asked, and nothing is made
// or written. Once it is set up it gets one, without a reboot, and keeps it.
TEST(no_host_key_until_the_board_has_an_owner) {
    uint8_t k1[82], k2[82];
    factory();
    for (int i = 0; i < 5; i++)
        CHECK(!get(k1));
    CHECK_EQ(keys_made, 0);
    CHECK_EQ(page_writes, 0);
    new_owner(1);                               // set up on the console
    CHECK(get(k1));
    CHECK_EQ(keys_made, 1);
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_SEALED);
    CHECK(get(k2));                             // asked again: the same key, nothing redone
    CHECK(!memcmp(k1, k2, 82));
    CHECK_EQ(keys_made, 1);
    CHECK_EQ(page_writes, 1);
    boot();                                     // and after a reboot
    CHECK(get(k2));
    CHECK(!memcmp(k1, k2, 82));
    CHECK_EQ(keys_made, 1);
}

// The gap this closes: `config reset` and a new setup in one session, with no reboot. The
// host key in RAM was the old owner's. It must be gone the moment the owner secret is, and
// the next owner must get a different one.
TEST(config_reset_takes_the_host_key_with_the_owner) {
    uint8_t old_key[82], new_key[82];
    factory();
    new_owner(1);
    CHECK(get(old_key));
    // `config reset`: the owner secret is destroyed, sshd is stopped, the key is forgotten.
    no_owner();
    hostkey_owner_gone();
    CHECK(!get(new_key));                       // no owner: no host key, not the old one
    CHECK(!get(new_key));
    CHECK_EQ(keys_made, 1);
    // `setup`, same session.
    new_owner(2);
    CHECK(get(new_key));
    CHECK_EQ(keys_made, 2);
    CHECK(memcmp(new_key, old_key, 82) != 0);   // a new identity
    // The stored record is the new owner's too: after a reboot it is still the new key.
    boot();
    CHECK(get(old_key));
    CHECK(!memcmp(new_key, old_key, 82));
    CHECK_EQ(keys_made, 2);
}

// WITHOUT that step the old key would still be handed out: this is what the code did before,
// kept as a test of the test (hostkey_get caches the key it has).
TEST(without_owner_gone_the_old_key_would_stay) {
    uint8_t old_key[82], k[82];
    factory();
    new_owner(1);
    CHECK(get(old_key));
    no_owner();
    new_owner(2);                               // reset and setup, the key not forgotten
    CHECK(get(k));
    CHECK(!memcmp(k, old_key, 82));             // the old owner's key: the defect
    hostkey_owner_gone();
    CHECK(get(k));
    CHECK(memcmp(k, old_key, 82) != 0);
}

// The same over a reboot: an erase over USB, then the board set up again.
TEST(a_wipe_over_usb_then_a_new_owner) {
    uint8_t old_key[82], new_key[82];
    factory();
    new_owner(1);
    CHECK(get(old_key));
    no_owner();                                 // the configuration sectors erased
    boot();
    CHECK(!get(new_key));
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_SEALED);     // the old record is left alone
    CHECK_EQ(page_writes, 1);
    new_owner(2);
    CHECK(get(new_key));
    CHECK(memcmp(new_key, old_key, 82) != 0);
    // The same owner coming back (a restored configuration) would still not get the old key
    // back: the record was replaced.
    new_owner(1);
    boot();
    CHECK(get(old_key));
    CHECK(memcmp(old_key, new_key, 82) != 0);
}

// No root secret: no host key, and asking again doesn't retry until a reboot.
TEST(no_root_secret) {
    uint8_t k[82];
    factory();
    have_root = false;
    new_owner(1);
    boot();
    CHECK(!get(k));
    CHECK(!get(k));
    CHECK_EQ(keys_made, 0);
    CHECK_EQ(page_writes, 0);
}

// A key that can't be stored isn't used: a host key that would change at the next boot is
// worse than none. Final until a reboot.
TEST(a_key_that_cannot_be_stored_is_not_used) {
    uint8_t k[82];
    factory();
    new_owner(1);
    write_fails = true;
    CHECK(!get(k));
    write_fails = false;
    CHECK(!get(k));                             // not retried in this boot
    CHECK_EQ(keys_made, 1);
    boot();
    CHECK(get(k));
}

// A record from firmware before this (sealed under the base key alone): an open board takes
// it over, same key; a console-only board makes a new one.
TEST(a_version_2_record) {
    uint8_t made[82], k[82], v2[HOSTREC_PAGE];
    factory();
    new_owner(1);
    CHECK(get(made));
    // Rebuild that key as a version 2 record, as older firmware stored it.
    seal_ctx_t old = { .random = random_bytes };
    memcpy(old.key, root_base, sizeof(root_base));
    old.have_key = true;
    sealer_t old_sealer = seal_sealer(&old);
    memset(v2, 0xff, sizeof(v2));
    memcpy(v2, "SOSK", 4);
    v2[4] = 2; v2[5] = v2[6] = v2[7] = 0;
    v2[8] = 82; v2[9] = v2[10] = v2[11] = 0;
    CHECK(old_sealer.seal(old_sealer.ctx, v2, 12, made, 82, v2 + 12));
    memcpy(flash_page, v2, sizeof(v2));
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_SEALED_OLD);

    boot();                                     // an open board
    CHECK(get(k));
    CHECK(!memcmp(k, made, 82));                // the same key
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_SEALED);     // now stored for the owner
    CHECK_EQ(keys_made, 1);

    memcpy(flash_page, v2, sizeof(v2));
    is_console_only = true;
    boot();
    CHECK(get(k));
    CHECK(memcmp(k, made, 82) != 0);            // not carried over: a new key
    CHECK_EQ(keys_made, 2);
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_SEALED);
}

// A failed health check holding HEALTH_GATE_KEYS: no new host key, nothing written, no sshd.
// An existing key still opens. Once the check passes, the key is made without a reboot.
TEST(a_failed_health_check_refuses_a_new_key) {
    uint8_t k1[82], k2[82];
    factory();
    new_owner(1);
    keys_held_by = "trng";
    CHECK(!get(k1));
    CHECK(!get(k1));                            // asked again (the main loop does): still no
    CHECK_EQ(keys_made, 0);
    CHECK_EQ(page_writes, 0);
    CHECK(strstr(last_log, "health check trng failed") != NULL);
    keys_held_by = NULL;                        // `health run`: it passes
    CHECK(get(k1));
    CHECK_EQ(keys_made, 1);
    // The key stored: reading it isn't gated.
    boot();
    keys_held_by = "trng";
    CHECK(get(k2));
    CHECK(!memcmp(k1, k2, 82));
    CHECK_EQ(keys_made, 1);
}

// --- two copies (#410) --------------------------------------------------------------------------

// A new key goes into both copies, the second one first; they end up byte for byte the same,
// and a later boot with matching copies writes nothing.
TEST(both_copies_written_and_matching_copies_left_alone) {
    uint8_t key[82], again[82];
    factory();
    new_owner(1);
    CHECK(get(key));
    CHECK_EQ(copy_writes, 1);
    CHECK_EQ(page_writes, 1);
    CHECK(!memcmp(flash_page, copy_page, HOSTREC_PAGE));
    CHECK_EQ(hostrec_kind(copy_page), HOSTREC_SEALED);
    boot();
    CHECK(get(again));
    CHECK(!memcmp(key, again, 82));
    CHECK_EQ(copy_writes, 1);                       // nothing written at a healthy boot
    CHECK_EQ(page_writes, 1);
}

// The first copy torn (a cut while the key sector was rewritten): the second is used, the same
// key (fingerprint), and the first is repaired from it.
TEST(first_copy_torn_second_used_and_first_repaired) {
    uint8_t key[82], again[82];
    factory();
    new_owner(1);
    CHECK(get(key));
    static const int damage[] = { 0 /* erased */, 1 /* half-written */, 2 /* zeroed */ };
    for (size_t d = 0; d < 3; d++) {
        if (damage[d] == 0)
            memset(flash_page, 0xff, sizeof(flash_page));
        else if (damage[d] == 1)
            memset(flash_page + 40, 0xff, sizeof(flash_page) - 40);
        else
            memset(flash_page, 0, sizeof(flash_page));
        boot();
        CHECK(get(again));
        CHECK(!memcmp(key, again, 82));
        CHECK_EQ(keys_made, 1);
        CHECK(!memcmp(flash_page, copy_page, HOSTREC_PAGE));
    }
}

// The reverse: the second copy torn or missing, the first used and the second repaired.
TEST(second_copy_torn_first_used_and_second_repaired) {
    uint8_t key[82], again[82];
    factory();
    new_owner(1);
    CHECK(get(key));
    memset(copy_page + 30, 0xff, sizeof(copy_page) - 30);
    boot();
    int writes = copy_writes;
    CHECK(get(again));
    CHECK(!memcmp(key, again, 82));
    CHECK_EQ(copy_writes, writes + 1);
    CHECK(!memcmp(flash_page, copy_page, HOSTREC_PAGE));
    CHECK_EQ(keys_made, 1);
    // A board from before #410 (no second copy at all): the same.
    memset(copy_page, 0xff, sizeof(copy_page));
    boot();
    CHECK(get(again));
    CHECK(!memcmp(key, again, 82));
    CHECK(!memcmp(flash_page, copy_page, HOSTREC_PAGE));
}

// A cut between the two writes of an owner change: the second copy holds the new owner's key,
// the first still the earlier owner's (which doesn't open any more). The second copy is used
// (no third key), and the first repaired.
TEST(cut_mid_owner_change_uses_the_new_key) {
    uint8_t old_key[82], new_key[82], again[82];
    factory();
    new_owner(1);
    CHECK(get(old_key));
    static uint8_t old_page[HOSTREC_PAGE];
    memcpy(old_page, flash_page, sizeof(old_page));
    no_owner();
    hostkey_owner_gone();
    new_owner(2);
    CHECK(get(new_key));                            // both copies: the new owner's
    CHECK_EQ(keys_made, 2);
    memcpy(flash_page, old_page, sizeof(old_page)); // as if the cut came before A's write
    boot();
    CHECK(get(again));
    CHECK(!memcmp(again, new_key, 82));
    CHECK_EQ(keys_made, 2);
    CHECK(!memcmp(flash_page, copy_page, HOSTREC_PAGE));
}

// Neither copy opens (both an earlier owner's, or both damaged): a new key, in both copies.
TEST(neither_copy_opens_makes_a_new_key_in_both) {
    uint8_t key[82], again[82];
    factory();
    new_owner(1);
    CHECK(get(key));
    new_owner(3);                                   // another owner, without config reset
    boot();
    CHECK(get(again));
    CHECK(memcmp(key, again, 82) != 0);
    CHECK_EQ(keys_made, 2);
    CHECK(!memcmp(flash_page, copy_page, HOSTREC_PAGE));
}

// --- #524 -----------------------------------------------------------------------------------------

static uint32_t fnv(const uint8_t *p, uint32_t n) {
    uint32_t h = 2166136261u;
    while (n--) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}

// A plain (version 1) record of `key`, as the oldest firmware stored it.
static void plain_record(uint8_t page[HOSTREC_PAGE], const uint8_t key[82]) {
    memset(page, 0xff, HOSTREC_PAGE);
    memcpy(page, "SOSK", 4);
    page[4] = 1; page[5] = page[6] = page[7] = 0;
    page[8] = 82; page[9] = page[10] = page[11] = 0;
    uint32_t c = fnv(key, 82);
    page[12] = (uint8_t)c; page[13] = (uint8_t)(c >> 8); page[14] = (uint8_t)(c >> 16);
    page[15] = (uint8_t)(c >> 24);
    memcpy(page + 16, key, 82);
}

// F113: an open board takes over a plain key; sealing it fails (a flash write fails). The key
// is used, and health must see it unsealed, not "sealed, as loaded".
TEST(plain_take_over_with_failed_seal_is_reported_unsealed) {
    uint8_t made[82], k[82];
    factory();
    new_owner(1);
    CHECK(get(made));
    plain_record(flash_page, made);
    memset(copy_page, 0xff, sizeof(copy_page));
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_PLAIN);
    copy_write_fails = true;
    boot();
    CHECK(get(k));
    CHECK(!memcmp(k, made, 82));                // the same key goes on being used
    hostkey_health_t h;
    hostkey_health(&h);
    CHECK(h.have_key);
    CHECK(h.unsealed);                          // and health is told
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_PLAIN);
    copy_write_fails = false;
    boot();                                     // the next boot seals it
    CHECK(get(k));
    hostkey_health(&h);
    CHECK(!h.unsealed);
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_SEALED);
}

// F112: a version 2 A whose body is damaged, and B already holding this owner's sealed copy
// of the same key (a cut between the migration's two writes, then A damaged): B opens, the
// fingerprint stays, nothing new is made, and A is repaired.
TEST(damaged_old_a_with_owner_sealed_b_keeps_the_key) {
    uint8_t made[82], k[82];
    factory();
    new_owner(1);
    CHECK(get(made));                           // both copies: owner-sealed
    // A becomes a version 2 header with a damaged body.
    flash_page[4] = 2;
    flash_page[40] ^= 0x5a;
    CHECK_EQ(hostrec_kind(flash_page), HOSTREC_SEALED_OLD);
    CHECK_EQ(hostrec_kind(copy_page), HOSTREC_SEALED);
    int made_before = keys_made;
    boot();
    CHECK(get(k));
    CHECK(!memcmp(k, made, 82));
    CHECK_EQ(keys_made, made_before);
    CHECK(!memcmp(flash_page, copy_page, HOSTREC_PAGE));    // A repaired from B
}

// An image on trial (docs/design/ota.md §6) uses the key and writes nothing; once it is kept, what it
// would have written is.
TEST(on_trial_nothing_is_stored) {
    uint8_t made[82], k[82], page_was[HOSTREC_PAGE];
    factory();
    new_owner(1);
    CHECK(get(made));
    for (int how = 0; how < 2; how++) {
        if (how)
            plain_record(flash_page, made);     // a plain record, to be sealed
        memset(copy_page, 0xff, sizeof(copy_page));     // the second copy gone
        memcpy(page_was, flash_page, sizeof(page_was));
        on_trial = true;
        boot();
        page_writes = copy_writes = 0;
        CHECK(get(k));
        CHECK(!memcmp(k, made, 82));
        CHECK_EQ(page_writes + copy_writes, 0);
        CHECK(!memcmp(page_was, flash_page, sizeof(page_was)));
        on_trial = false;
        hostkey_after_trial();
        CHECK(get(k));
        CHECK(!memcmp(k, made, 82));
        CHECK_EQ(hostrec_kind(flash_page), HOSTREC_SEALED);
        CHECK(!memcmp(flash_page, copy_page, HOSTREC_PAGE));
        int all = page_writes + copy_writes;
        hostkey_after_trial();                  // once
        CHECK_EQ(page_writes + copy_writes, all);
    }
    // No key it could use: none is made, as it couldn't be stored. Then it is.
    memset(flash_page, 0xff, sizeof(flash_page));
    memset(copy_page, 0xff, sizeof(copy_page));
    on_trial = true;
    boot();
    page_writes = copy_writes = 0;
    CHECK(!get(k));
    CHECK_EQ(page_writes + copy_writes, 0);
    on_trial = false;
    hostkey_after_trial();
    CHECK(get(k));
    CHECK(page_writes > 0);
}

TEST_MAIN(
    RUN(on_trial_nothing_is_stored);
    RUN(no_host_key_until_the_board_has_an_owner);
    RUN(config_reset_takes_the_host_key_with_the_owner);
    RUN(without_owner_gone_the_old_key_would_stay);
    RUN(a_wipe_over_usb_then_a_new_owner);
    RUN(no_root_secret);
    RUN(a_key_that_cannot_be_stored_is_not_used);
    RUN(a_version_2_record);
    RUN(a_failed_health_check_refuses_a_new_key);
    RUN(both_copies_written_and_matching_copies_left_alone);
    RUN(first_copy_torn_second_used_and_first_repaired);
    RUN(second_copy_torn_first_used_and_second_repaired);
    RUN(cut_mid_owner_change_uses_the_new_key);
    RUN(neither_copy_opens_makes_a_new_key_in_both);
    RUN(plain_take_over_with_failed_seal_is_reported_unsealed);
    RUN(damaged_old_a_with_owner_sealed_b_keeps_the_key);
)
