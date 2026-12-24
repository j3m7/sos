// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/settings.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "hardware/flash.h"
#include "pico/stdlib.h"

#include "core/config_priv.h"
#include "core/featstore.h"
#include "core/flashlayout.h"
#include "core/flashop.h"
#include "core/flashslot.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/pwverify.h"
#include "core/random.h"
#include "core/seal.h"
#include "core/consoleonly.h"
#include "core/version.h"
#include "time/timesync.h"

// Slot A and B: the two sectors below the host key (core/flashlayout.h).
#define SLOT_OFFSET(slot) FLASHLAYOUT_CONFIG_OFFSET(slot)

_Static_assert(CONFIG_SLOT_SIZE == FLASH_SECTOR_SIZE, "a config slot is one flash sector");

static sos_config_t live;
static bool persistent;
static bool loaded, readable;           // from flash at boot (settings_readable())
static bool reset_this_run;             // settings_reset() ran: the ids start over (settings_was_reset())

// --- flash backend for config_store_t ------------------------------------------------------------

static const uint8_t *flash_slot_read(void *ctx, unsigned slot) {
    (void)ctx;
    return flashlayout_ptr(SLOT_OFFSET(slot));
}

static bool flash_slot_write(void *ctx, unsigned slot, const void *data, size_t len) {
    (void)ctx;
    return persistent && flashslot_write(FLASHOP_CONFIG, SLOT_OFFSET(slot), data, len);
}

// The key the configuration is sealed under (KEYPROV_CONFIG_SEAL), derived once in
// settings_init(), before the key provider locks. It stays here, in RAM, for as long as the
// board runs: every save needs it. Nothing copies it elsewhere.
static seal_ctx_t seal = { .random = random_bytes };

// The health check that stopped the last save, or NULL.
static const char *save_refused;

// Sealing is new encrypted data: refused while a check holding HEALTH_GATE_CRYPTO fails
// (core/health.h). Opening a sealed record is not gated: the board can still read what it has.
static bool gated_seal(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                       size_t len, uint8_t *out) {
    const char *held = health_gate(HEALTH_GATE_CRYPTO);
    if (!held)
        return seal_seal(ctx, aad, aad_len, plain, len, out);
    save_refused = held;
    memset(out, 0, len + SEALER_OVERHEAD);
    log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: not sealed: health check %s failed", held);
    return false;
}

static const sealer_t sealer = { gated_seal, seal_open, &seal };

// An open board: plain records (from older firmware, or a provisioning image) are loaded, and
// sealed at once. A console-only board refuses them (core/consoleonly.h): refuse_plain is set in
// settings_init(), and starts true so that nothing is loaded plain before the board has been
// asked.
static config_store_t store = { flash_slot_read, flash_slot_write, NULL, &sealer, true,
                                NULL, NULL };

// Each record's header says who wrote it: the first CONFIG_WRITER_LEN characters of this
// firmware's commit, the last one '+' when the tree had uncommitted changes. Set in
// settings_init().
static char writer[CONFIG_WRITER_LEN + 1];

// And when: UTC seconds if the clock is set, else 0.
static uint32_t now_utc(void) {
    return timesync_clock_set() ? (uint32_t)time(NULL) : 0;
}

// Both slots hold a record from newer firmware: saves are refused (config_save) until
// `config reset`.
static bool newer_in_both(void) {
    config_slot_info_t a, b;
    config_slot_info(&store, 0, &a);
    config_slot_info(&store, 1, &b);
    return a.kind == CONFIG_SLOT_NEWER && b.kind == CONFIG_SLOT_NEWER;
}

// --- console password --------------------------------------------------------------------------------

// PBKDF2 iterations for a newly set password: about 0.3 s per check. Measured on the RP2350
// (a debug build, 150 MHz): 4000 iterations took 634 ms, so about 158 us each. Setting a
// password logs the time it took (`dmesg`), to check this on other builds. The count is stored
// with each verifier, so changing it doesn't affect a password already set.
#ifndef SOS_CONSOLE_PW_ITERATIONS
#define SOS_CONSOLE_PW_ITERATIONS 2000
#endif
// Iterations per main-loop pass while a password is checked.
#define CHECK_SLICE 100

_Static_assert(PWV_SALT_LEN == CONFIG_CONSOLE_SALT_LEN && PWV_LEN == CONFIG_CONSOLE_VERIFIER_LEN &&
               PWV_ITERATIONS_MIN == CONFIG_CONSOLE_ITERATIONS_MIN &&
               PWV_ITERATIONS_MAX == CONFIG_CONSOLE_ITERATIONS_MAX, "config.h mirrors pwverify.h");

// The key the verifier is keyed with: in RAM while the board runs (a password can be checked
// or set at any time). Nothing copies it elsewhere.
static uint8_t pw_key[PWV_LEN];
static bool have_pw_key;
static pwv_job_t pw_job;                // a check in progress, or setting a password: one at a time
static bool pw_checking;

bool settings_console_has_password(void) {
    return live.console_iterations != 0;
}

const char *settings_console_set_password(sos_config_t *cfg, const char *password) {
    const char *err = config_check_console_password(password);
    if (err)
        return err;
    if (!have_pw_key)
        return "this board has no key to protect a password with (see `rootsecret`)";
    // A new salt is a random number: refused while a check holding HEALTH_GATE_KEYS fails.
    const char *held = health_keys_ready(HEALTH_GATE_KEYS);
    if (held) {
        static char why[48 + HEALTH_NAME_MAX];
        snprintf(why, sizeof(why), "refused: health check %s failed (see `health`)", held);
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: console password not set: health check %s "
                "failed", held);
        return why;
    }
    uint8_t salt[PWV_SALT_LEN], verifier[PWV_LEN];
    uint64_t t0 = time_us_64();
    // The derivation uses pw_job, the one job there is. A check still running in it is given
    // up: it would be against the password this call replaces. (None is, in practice: a
    // password is set at boot from a provisioned record, or on the console after its login.)
    settings_console_check_abort();
    if (!random_bytes(NULL, salt, sizeof(salt)) ||
        !pwv_compute(&pw_job, password, strlen(password), salt, SOS_CONSOLE_PW_ITERATIONS, pw_key,
                     verifier))
        return "making the password's verifier failed";
    // How long one check of this password costs (the same derivation), for tuning the count.
    log_msg(SOS_LOG_AUTH | SOS_LOG_INFO, "config: password verifier made in %lu ms (%u iterations)",
            (unsigned long)((time_us_64() - t0) / 1000), (unsigned)SOS_CONSOLE_PW_ITERATIONS);
    cfg->console_iterations = SOS_CONSOLE_PW_ITERATIONS;
    memcpy(cfg->console_salt, salt, sizeof(salt));
    memcpy(cfg->console_verifier, verifier, sizeof(verifier));
    keyprov_wipe(verifier, sizeof(verifier));   // not a memset the compiler may drop (F200)
    return NULL;
}

bool settings_console_check_begin(const char *password) {
    settings_console_check_abort();
    pw_checking = have_pw_key && settings_console_has_password() &&
                  pwv_start(&pw_job, password, strlen(password), live.console_salt,
                            live.console_iterations);
    return pw_checking;
}

int settings_console_check_step(void) {
    if (!pw_checking)
        return -1;
    if (!pwv_step(&pw_job, CHECK_SLICE))
        return 0;
    uint8_t verifier[PWV_LEN];
    pw_checking = false;
    bool right = pwv_finish(&pw_job, pw_key, verifier) &&
                 pwv_equal(verifier, live.console_verifier);
    keyprov_wipe(verifier, sizeof(verifier));
    return right ? 1 : -1;
}

void settings_console_check_abort(void) {
    if (pw_checking)
        pwv_abort(&pw_job);
    pw_checking = false;
}

// A plain record (provisioning) may bring the console password to set: turn it into the
// verifier and forget it, before the record is sealed.
static void take_provisioned_password(void) {
    if (!live.console_password[0])
        return;
    const char *err = settings_console_set_password(&live, live.console_password);
    memset(live.console_password, 0, sizeof(live.console_password));
    if (err)
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "config: the provisioned console password wasn't set: %s", err);
    else
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "config: console password set from the provisioned "
                                "configuration");
}

// --- owner secret ------------------------------------------------------------------------------------

static bool has_owner(const sos_config_t *cfg) {
    for (unsigned i = 0; i < sizeof(cfg->owner_secret); i++)
        if (cfg->owner_secret[i])
            return true;
    return false;
}

bool settings_has_owner_secret(void) {
    return has_owner(&live);
}

// The save every path uses (#372): a configuration without an owner secret gets a new one, but
// only kept if the save goes through (config_save_new_owner), and only when it can be stored
// sealed. Making one is refused while a health check holding HEALTH_GATE_KEYS fails: then
// nothing is saved, and save_refused names the check. "New owner" is logged only once stored.
static bool save_with_owner(sos_config_t *cfg) {
    bool make = !has_owner(cfg) && seal.have_key;
    if (make) {
        const char *held = health_keys_ready(HEALTH_GATE_KEYS);
        if (held) {
            save_refused = held;
            log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                    "config: owner secret not made: health check %s failed", held);
            return false;
        }
    }
    bool made = false;
    if (!config_save_new_owner(&store, cfg, make ? random_bytes : NULL, NULL, &made))
        return false;
    if (made)
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                "config: this configuration is a new owner for encrypted SD "
                "cards (cards encrypted under an earlier one stay locked)");
    else if (make && !has_owner(cfg))
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "config: making the owner secret failed (no random numbers)");
    return true;
}

static const char *refused_by(const char *check) {
    static char why[64 + HEALTH_NAME_MAX];
    snprintf(why, sizeof(why), "health check %s failed ('health' says why)", check);
    return why;
}

const char *settings_may_save(void) {
    if (flashop_holding())
        return FLASHOP_HELD_TEXT;
    if (!persistent)
        return "the firmware leaves no room for the settings in flash";
    if (!seal.have_key)
        return "this board has no key to seal the settings with (see `rootsecret`)";
    const char *check = health_gate(HEALTH_GATE_CRYPTO);
    if (!check && !settings_has_owner_secret())
        check = health_gate(HEALTH_GATE_KEYS);      // the save would make one
    if (check)
        return refused_by(check);
    if (newer_in_both())
        return "the saved settings are from newer firmware: flash that, or run 'config reset'";
    return NULL;
}

// Write cfg, with an owner secret if it has none. NULL, or why it isn't saved.
static const char *save(sos_config_t *cfg) {
    save_refused = NULL;
    const char *why = settings_may_save();
    if (!why && !save_with_owner(cfg))
        why = save_refused ? refused_by(save_refused) : "writing them to flash failed";
    if (why)
        log_msg(SOS_LOG_AUTH | (flashop_holding() ? SOS_LOG_WARNING : SOS_LOG_ERR),
                "config: not saved: %s", why);
    else
        log_msg(SOS_LOG_AUTH | SOS_LOG_INFO, "config: saved");
    return why;
}

// The record that was loaded, written again if it isn't as this firmware writes it.
static void store_again(void) {
    bool plain = config_stored(&store) == CONFIG_STORED_PLAIN;
    bool sealed = seal.have_key && config_stored(&store) == CONFIG_STORED_SEALED;
    // A sealed configuration from before the owner secret is given one now, so "no owner secret"
    // only ever means that nothing is saved. One in an older format or schema is saved again as this
    // firmware writes it (design D3); the old record stays in the other slot until the next save.
    bool upgrade = sealed && config_needs_upgrade(&store);
    if (flashop_holding()) {            // settings_after_trial() does it
        if (plain || upgrade)
            log_msg(SOS_LOG_AUTH | SOS_LOG_INFO,
                    "config: saved in this firmware's format once its trial has passed");
        return;
    }
    if (plain) {
        // From older firmware or a provisioning image: store it sealed, and erase the plain copy
        // (config_save does both). A plain record has no owner secret, so this configuration gets a
        // new one.
        save_refused = NULL;
        if (save_with_owner(&live))
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                    "config: the saved configuration was unsealed (older "
                    "firmware, or provisioning); it's now stored sealed");
        else
            log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                    "config: sealing the saved configuration failed%s%s%s; it stays "
                    "unsealed in flash", save_refused ? " (health check " : "",
                    save_refused ? save_refused : "", save_refused ? " failed)" : "");
    }
    if (!config_scrub_plain(&store))
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "config: an unsealed configuration record is still in flash "
                "(erasing it failed)");
    if (sealed && (!settings_has_owner_secret() || upgrade) && !save(&live) && upgrade)
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                "config: saved again as format 3, schema %u", CONFIG_SCHEMA);
}

// --- public API ----------------------------------------------------------------------------------

void settings_after_trial(void) {
    if (loaded)
        store_again();
}

bool settings_readable(void) {
    return readable;
}

void settings_init(void) {
    extern char __flash_binary_end;
    store.refuse_plain = consoleonly();
    persistent = (uintptr_t)&__flash_binary_end <= XIP_BASE + SLOT_OFFSET(0);
    if (!persistent) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "config: firmware overlaps the config area; settings won't be saved");
        config_defaults(&live);
        return;
    }

    seal.have_key = keyprov_derive(KEYPROV_CONFIG_SEAL, seal.key);
    have_pw_key = keyprov_derive(KEYPROV_CONSOLE_PASSWORD, pw_key);
    if (!seal.have_key)
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "config: no key to seal the configuration with (see `rootsecret`): "
                "a sealed configuration can't be read, and nothing can be saved");

    snprintf(writer, sizeof(writer), "%s", sos_version);
    if (strstr(sos_version, "-dirty"))
        writer[CONFIG_WRITER_LEN - 1] = '+';
    store.writer = writer;
    store.now = now_utc;
#ifdef SOS_TEST_CONFIG_SCHEMA_BUMP
    log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
            "config: TEST BUILD: writes schema 14 (SOS_TEST_CONFIG_SCHEMA_BUMP); normal images "
            "will keep these records and not load them until the sectors are restored");
#endif

    uint32_t seq;
    config_dropped_t dropped;
    config_slot_info_t newer;
    if (config_load_dropped(&store, &live, &seq, &dropped)) {
        unsigned repaired = dropped.repaired;
        log_msg(SOS_LOG_AUTH | SOS_LOG_INFO, "config: loaded (revision %lu)", (unsigned long)seq);
        // Trusted keys from a record that predates users: dropped, since nothing says whom
        // they were for (docs/design/users.md §4.4). The record is saved again below when it
        // can be (sealed, the health check passing), and then this is said once.
        if (dropped.old_keys)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: %u trusted key%s from before users %s dropped; add one with "
                    "'key add root <key>' on the console (no SSH logins until then)",
                    dropped.old_keys, dropped.old_keys == 1 ? "" : "s",
                    dropped.old_keys == 1 ? "was" : "were");
        if (dropped.bad_users)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: stored users dropped: %u (a bad or repeated name or uid)",
                    dropped.bad_users);
        if (dropped.bad_groups)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: stored groups dropped: %u (a bad or repeated name or gid, or a "
                    "user's name)", dropped.bad_groups);
        if (dropped.bad_group_members)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: stored group members dropped: %u (no such user)",
                    dropped.bad_group_members);
        if (dropped.bad_keys)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: stored keys dropped: %u (malformed, repeated, or listed for no "
                    "user that exists)", dropped.bad_keys);
        if (dropped.bad_key_users)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: stored key users dropped: %u (no such user)",
                    dropped.bad_key_users);
        // A field the stored record has no valid value for (written without setup or mkconfig):
        // its default is in use, and the record isn't rewritten until something else saves.
        if (repaired & CONFIG_REPAIRED_HOSTNAME)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: the stored hostname is empty or invalid; using \"%s\"", live.hostname);
        if (repaired & CONFIG_REPAIRED_FIELDS)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: some stored settings were out of range, or a user or key was bad, "
                    "and load as their defaults or are dropped (the rest as stored)");
        loaded = readable = true;
        if (config_stored(&store) == CONFIG_STORED_PLAIN)
            take_provisioned_password();
        store_again();
        // A record from newer firmware in the other slot (flashed back after an upgrade): it
        // stays as it is (docs/design/config-format.md §3.3, §3.4).
        if (config_newer_present(&store, &newer))
            log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                    "config: a record saved by newer firmware (%s, schema %u) is kept beside "
                    "the one in use", newer.writer[0] ? newer.writer : "?", newer.schema);
        return;
    }
    if (config_newer_present(&store, &newer)) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "config: saved by newer firmware (%s, schema %u); not loaded and kept; flash "
                "newer firmware or run 'config reset'", newer.writer[0] ? newer.writer : "?",
                newer.schema);
        return;
    }
    if (config_sealed_unopened(&store))
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "config: a sealed configuration is present and doesn't open "
                "(sealed under another root secret, or changed); it's left as it "
                "is and the board starts unconfigured");
    else
        readable = true;
    // Nothing saved (a new board, after `config reset`, or records this firmware can't read):
    // no network and no trusted keys until someone sets it up. The firmware carries no
    // configuration of its own.
    config_defaults(&live);
    if (store.refuse_plain) {
        // A console-only board: say so if an unsealed record is lying there, so that nobody
        // wonders why a provisioned configuration didn't take. It is not loaded and not erased.
        config_store_t open_board = store;
        open_board.refuse_plain = false;
        if (config_stored(&open_board) == CONFIG_STORED_PLAIN)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING,
                    "config: an unsealed configuration record is in flash and "
                    "was REFUSED: this is a console-only board");
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
                "config: none saved; run 'setup' on the console (a console-only "
                "board can't be provisioned from a file)");
        return;
    }
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
            "config: none saved; run 'setup' on the console (or provision the board)");
}

const sos_config_t *settings(void) {
    return &live;
}

const char *settings_change(settings_change_fn fn, void *arg) {
    const char *why = settings_may_save();
    if (why)
        return why;
    // It holds the Wi-Fi passwords and the owner secret: never in PSRAM, and wiped.
    sos_config_t *copy = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*copy));
    if (!copy)
        return "not enough free memory";
    *copy = live;
    why = fn(copy, arg);
    if (!why && !config_contents_valid(copy))
        why = "a value is out of bounds";
    if (!why)
        why = save(copy);
    if (!why)
        live = *copy;
    keyprov_wipe(copy, sizeof(*copy));
    heap_release(HEAP_SHELL, copy);
    return why;
}

#define SETTINGS_FIELD_MAX 64
typedef struct { size_t offset, len; const void *from; } bytes_t;

static const char *put_bytes(sos_config_t *cfg, void *arg) {
    const bytes_t *b = arg;
    memcpy((uint8_t *)cfg + b->offset, b->from, b->len);
    return NULL;
}

// Without the heap, so that a clock's trial (clocks_board.c) can be recorded whatever is free: the
// field is changed in place, and put back if that isn't saved.
const char *settings_set_bytes(size_t offset, const void *from, size_t len) {
    bytes_t b = {offset, len, from};
    uint8_t was[SETTINGS_FIELD_MAX];
    if (len > sizeof(was))
        return settings_change(put_bytes, &b);
    memcpy(was, (const uint8_t *)&live + offset, len);
    const char *why = settings_may_save();
    if (why)
        return why;
    put_bytes(&live, &b);
    why = config_contents_valid(&live) ? save(&live) : "a value is out of bounds";
    if (why)
        memcpy((uint8_t *)&live + offset, was, len);
    return why;
}

static const char *as_it_is(sos_config_t *cfg, void *arg) {
    (void)cfg;
    (void)arg;
    return NULL;
}

const char *settings_make_owner(void) {
    if (settings_has_owner_secret())
        return NULL;
    const char *why = settings_change(as_it_is, NULL);      // every save makes a missing one
    if (!why && !settings_has_owner_secret())
        why = "no random numbers to make the owner secret with";
    return why;
}

const char *settings_take_away(settings_change_fn fn, void *arg, bool *held) {
    *held = false;
    const char *why = fn(&live, arg);
    if (why)
        return why;
    why = save(&live);
    *held = why != NULL;
    return why;
}

bool settings_was_reset(void) {
    return reset_this_run;
}

bool settings_reset(void) {
    reset_this_run = true;
    bool ok = persistent && config_erase(&store);
    featstore_erase();                  // sealed under the owner secret that just went
    config_defaults(&live);
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE,
            "config: reset%s", ok ? "" : " (erasing the saved one failed)");
    return ok;
}

static settings_owner_gone_fn owner_hooks[SETTINGS_OWNER_HOOKS];
static unsigned owner_hook_count;

void settings_on_owner_gone(settings_owner_gone_fn fn) {
    if (owner_hook_count == SETTINGS_OWNER_HOOKS)
        panic("settings: no room for another owner-gone hook (SETTINGS_OWNER_HOOKS)");
    owner_hooks[owner_hook_count++] = fn;
}

void settings_owner_gone(void) {
    for (unsigned i = 0; i < owner_hook_count; i++)
        owner_hooks[i]();
}

bool settings_persistent(void) {
    return persistent;
}

void settings_config_slot(unsigned slot, config_slot_info_t *out) {
    config_slot_info(&store, slot, out);
}
