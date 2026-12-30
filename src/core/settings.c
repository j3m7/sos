// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The board's settings, in use and in flash: three records (docs/design/settings-store.md).

#include "core/settings.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "hardware/flash.h"
#include "pico/stdlib.h"

#include "core/consoleonly.h"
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
#include "core/setstore.h"
#include "core/version.h"
#include "time/timesync.h"

_Static_assert(SETREC_SECTOR == FLASH_SECTOR_SIZE, "a copy of a record is one flash sector");
_Static_assert(SEAL_KEY_LEN == KEYPROV_KEY_LEN, "key sizes");

// In use.
static settings_identity_t me;
static sos_config_t live;
static settings_network_t network;

static bool persistent;
static bool reset_this_run;             // settings_reset() ran: the ids start over
static bool provisioned;                // the system record in use is the unsealed one
static bool taking;                     // and `me` is the identity being made for it
static bool replacing;                  // `setup` runs: a damaged record may be replaced
static bool unsaved;                    // `live` has what flash hasn't (settings_take_away())
static uint8_t buf[SETREC_SECTOR];      // for every load, save and check; wiped after each

// --- the records in flash ------------------------------------------------------------------------

// The keys the records are sealed under, in RAM while the board runs: every save needs one. The
// identity's comes from the root secret, the others' from `base` and the owner secret, so without
// the identity they don't open. Nothing copies them elsewhere.
static seal_ctx_t identity_seal = {.random = random_bytes};
static seal_ctx_t system_seal = {.random = random_bytes};
static seal_ctx_t network_seal = {.random = random_bytes};
static uint8_t base[KEYPROV_KEY_LEN];
static bool have_base;

typedef struct { uint8_t id; seal_ctx_t *seal; } place_t;

static uint32_t offset_of(const place_t *p, unsigned copy) {
    return FLASHLAYOUT_SECTOR_FROM_END(SETREC_SECTOR_FROM_END(p->id, copy));
}

static const uint8_t *flash_read(void *ctx, unsigned copy) {
    return flashlayout_ptr(offset_of(ctx, copy));
}

static bool flash_write(void *ctx, unsigned copy, const void *data, size_t len) {
    return persistent && flashslot_write(FLASHOP_CONFIG, offset_of(ctx, copy), data, len);
}

static bool was_tried(void *ctx) {
    return ((const place_t *)ctx)->seal->tried;
}

// The health check that stopped the last save, or NULL.
static const char *save_refused;

// Sealing is new encrypted data: refused while a check holding HEALTH_GATE_CRYPTO fails
// (core/health.h). Opening a record is not gated: the board can still read what it has.
static bool gated_seal(void *ctx, const uint8_t *aad, size_t aad_len, const uint8_t *plain,
                       size_t len, uint8_t *out) {
    const char *held = health_gate(HEALTH_GATE_CRYPTO);
    if (!held)
        return seal_seal(ctx, aad, aad_len, plain, len, out);
    save_refused = held;
    memset(out, 0, len + SEALER_OVERHEAD);
    return false;
}

static const sealer_t identity_sealer = {gated_seal, seal_open, &identity_seal};
static const sealer_t system_sealer = {gated_seal, seal_open, &system_seal};
static const sealer_t network_sealer = {gated_seal, seal_open, &network_seal};
static place_t identity_place = {SETREC_IDENTITY, &identity_seal};
static place_t system_place = {SETREC_SYSTEM, &system_seal};
static place_t network_place = {SETREC_NETWORK, &network_seal};

static const setrec_store_t identity_store = {flash_read, flash_write, was_tried, &identity_place,
                                              &identity_sealer, SETREC_IDENTITY, false};
// An open board takes an unsealed system record, as provisioning writes it; a console-only one
// doesn't (core/consoleonly.h): .plain is set in settings_init().
static setrec_store_t system_store = {flash_read, flash_write, was_tried, &system_place,
                                      &system_sealer, SETREC_SYSTEM, false};
static const setrec_store_t network_store = {flash_read, flash_write, was_tried, &network_place,
                                             &network_sealer, SETREC_NETWORK, false};

static setstore_t identity_rec = SETSTORE(&identity_store, &settings_identity_table);
static setstore_t system_rec = SETSTORE(&system_store, &settings_system_table);
static setstore_t network_rec = SETSTORE(&network_store, &settings_network_table);
static setstore_t *const records[] = {&identity_rec, &system_rec, &network_rec};
#define RECORDS 3u

static setstore_t *record(unsigned id) {
    return id >= SETREC_IDENTITY && id <= SETREC_NETWORK ? records[id - SETREC_IDENTITY] : NULL;
}

static bool has_owner(const settings_identity_t *id) {
    for (unsigned i = 0; i < sizeof(id->owner_secret); i++)
        if (id->owner_secret[i])
            return true;
    return false;
}

// The other two records' keys, for the owner in `me`. Without one they have none.
static void owner_keys(void) {
    static const char system_info[] = "SOS v1 system record key";
    static const char network_info[] = "SOS v1 network record key";
    bool can = have_base && has_owner(&me);
    keyprov_wipe(system_seal.key, sizeof(system_seal.key));
    keyprov_wipe(network_seal.key, sizeof(network_seal.key));
    system_seal.have_key = can && keyprov_hkdf(base, sizeof(base), me.owner_secret,
                                               sizeof(me.owner_secret),
                                               (const uint8_t *)system_info,
                                               sizeof(system_info) - 1, system_seal.key,
                                               sizeof(system_seal.key));
    network_seal.have_key = can && keyprov_hkdf(base, sizeof(base), me.owner_secret,
                                                sizeof(me.owner_secret),
                                                (const uint8_t *)network_info,
                                                sizeof(network_info) - 1, network_seal.key,
                                                sizeof(network_seal.key));
}

static setrec_save_t how(bool replace) {
    return (setrec_save_t){timesync_clock_set() ? (uint32_t)time(NULL) : 0, sos_version, replace};
}

// --- may it be saved? ----------------------------------------------------------------------------

static const char *refused_by(const char *check) {
    static char why[64 + HEALTH_NAME_MAX];
    snprintf(why, sizeof(why), "health check %s failed ('health' says why)", check);
    return why;
}

// `replace`: a damaged record may be written over.
static const char *record_may_save(const setstore_t *s, bool replace) {
    switch (s->status) {
    case SETREC_NEWER:
        return "the saved settings are from newer firmware: flash that, or run 'config reset'";
    case SETREC_UNTRIED:
        return "the saved settings can't be read now ('health' says more)";
    case SETREC_DAMAGED:
        return replace ? NULL
             : s == &network_rec ? "the saved network settings are damaged: 'fw reset' starts anew"
                                 : "the saved settings are damaged: 'setup' on the console starts "
                                   "anew";
    default:
        return NULL;
    }
}

// Can anything be written now, and an owner secret made if `me` has none?
static const char *board_may_save(void) {
    if (flashop_holding())
        return FLASHOP_HELD_TEXT;
    if (!persistent)
        return "the firmware leaves no room for the settings in flash";
    if (!identity_seal.have_key || !have_base)
        return "this board has no key to seal the settings with (see `rootsecret`)";
    const char *check = health_gate(HEALTH_GATE_CRYPTO);
    if (!check && !has_owner(&me))
        check = health_gate(HEALTH_GATE_KEYS);      // the save would make one
    return check ? refused_by(check) : NULL;
}

static const char *identity_may_save(void) {
    const char *why = board_may_save();
    // Beside a provisioned record the identity in flash is an earlier owner's: take_over() ends it.
    return why || provisioned ? why : record_may_save(&identity_rec, replacing);
}

// A record of the owner's. Without an owner there is none yet: what is there is another's, and is
// erased before the first save (new_owner()).
static const char *may_save(const setstore_t *s, bool replace) {
    const char *why = identity_may_save();
    return why || !has_owner(&me) ? why : record_may_save(s, replace);
}

const char *settings_may_save(void) {
    return may_save(&system_rec, replacing);
}

const char *settings_network_may_save(void) {
    return may_save(&network_rec, false);
}

const char *settings_unread(unsigned id) {
    const setstore_t *s = record(id);
    if (!s || provisioned)
        return NULL;                            // in use, or an earlier owner's
    // Without the identity the others don't open. If there never was one, they are nobody's.
    const char *why = record_may_save(&identity_rec, false);
    return why || !has_owner(&me) ? why : record_may_save(s, false);
}

const char *settings_setup_begin(void) {
    replacing = true;
    const char *why = settings_may_save();
    replacing = !why;
    return why;
}

void settings_setup_end(void) {
    replacing = false;
}

// --- saving --------------------------------------------------------------------------------------

#define OUT_OF_BOUNDS "a value is out of bounds"

// Asked before an owner is made for it, as that erases what an earlier one left.
static bool fits(const setstore_t *s, const void *rec) {
    return settab_check(s->table, rec, NULL) == SETTAB_OK;
}

static const char *write_record(setstore_t *s, const void *rec, bool replace) {
    setrec_save_t h = how(replace);
    save_refused = NULL;
    setrec_saved_t r = setstore_save(s, rec, &h, buf);
    const char *why = r == SETREC_SAVED || r == SETREC_SAVED_ONE ? NULL
                    : r == SETREC_REFUSED ? OUT_OF_BOUNDS
                    : save_refused ? refused_by(save_refused)
                    : r == SETREC_NOT_SEALED ? "sealing them failed" : "writing them to flash failed";
    if (why)
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: %s not saved: %s", s->table->name, why);
    else
        log_msg(SOS_LOG_AUTH | SOS_LOG_INFO, "config: %s saved", s->table->name);
    if (r == SETREC_SAVED_ONE)
        log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING, "config: one of the two copies of %s couldn't be "
                "written; the next start tries again", s->table->name);
    return why;
}

// Is what is in use in both copies of the record? Then a value it has already needs no save: each one
// wears the flash. Flash is asked, as a copy may have gone bad since.
static bool stored(const setstore_t *s) {
    setrec_info_t now;
    return !s->stuck && setstore_check(s, &now, buf) == SETREC_OK && !now.unequal &&
           now.copy[now.use] == SETREC_COPY_GOOD;
}

// Erase what an earlier owner left in a record that is sealed under the owner secret. One bad sector
// doesn't stop the new owner, if nothing whole is left in it.
static bool clear(setstore_t *s) {
    if (setstore_erase(s))
        return true;
    if (!setstore_gone(s, buf))
        return false;
    log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING, "config: a sector of %s can't be erased; what was in it "
            "can't be used any more", s->table->name);
    return true;
}

// Give `id` an owner secret. What an earlier owner left can't be opened any more, and must not come
// back: it is erased first, but for the unsealed record that is being taken over.
static const char *new_owner(settings_identity_t *id) {
    const char *held = health_keys_ready(HEALTH_GATE_KEYS);
    if (held) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: owner secret not made: health check %s failed",
                held);
        return refused_by(held);
    }
    if (!random_bytes(NULL, id->owner_secret, sizeof(id->owner_secret)) || !has_owner(id)) {
        keyprov_wipe(id->owner_secret, sizeof(id->owner_secret));
        return "no random numbers to make the owner secret with";
    }
    if (!fits(&identity_rec, id)) {
        keyprov_wipe(id->owner_secret, sizeof(id->owner_secret));
        return OUT_OF_BOUNDS;
    }
    bool ok = setstore_erase(&identity_rec) && clear(&network_rec);
    if (!provisioned)
        ok = clear(&system_rec) && ok;
    if (ok)
        return NULL;
    keyprov_wipe(id->owner_secret, sizeof(id->owner_secret));
    return "erasing an earlier owner's settings failed";
}

// Provisioned settings that aren't sealed yet come first (take_over()).
static const char *take_over(void);
static const char *finish(void) {
    return provisioned ? take_over() : NULL;
}

// Save `id` and use it. An owner secret is only ever kept if it is stored (#372).
static const char *save_identity(settings_identity_t *id) {
    const char *why = identity_may_save();
    bool made = !has_owner(id);
    if (!why && made)
        why = new_owner(id);
    if (!why)
        why = write_record(&identity_rec, id, replacing);
    if (why)
        return why;
    me = *id;
    if (made) {
        owner_keys();
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "config: this configuration is a new owner for "
                "encrypted SD cards (cards encrypted under an earlier one stay locked)");
    }
    return NULL;
}

const char *settings_identity_change(settings_identity_fn fn, void *arg) {
    const char *why = identity_may_save();
    if (!why)
        why = finish();
    if (why)
        return why;
    settings_identity_t copy = me;
    why = fn(&copy, arg);
    bool same = has_owner(&me) && !memcmp(&copy, &me, sizeof(copy)) && stored(&identity_rec);
    if (!why && !same)
        why = save_identity(&copy);
    keyprov_wipe(&copy, sizeof(copy));
    return why;
}

static const char *as_it_is(settings_identity_t *id, void *arg) {
    (void)id;
    (void)arg;
    return NULL;
}

const char *settings_make_owner(void) {
    const char *why = finish();
    return why || has_owner(&me) ? why : settings_identity_change(as_it_is, NULL);
}

// Write cfg, for an owner who is made if there is none.
static const char *save(const sos_config_t *cfg) {
    const char *why = settings_may_save();
    if (!why && !fits(&system_rec, cfg))
        why = OUT_OF_BOUNDS;
    bool first = !has_owner(&me);               // what is left of an earlier owner's may be replaced
    if (!why)
        why = settings_make_owner();
    if (!why)
        why = write_record(&system_rec, cfg, replacing || first);
    if (!why)
        unsaved = false;
    return why;
}

// --- the console password ------------------------------------------------------------------------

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
    return me.console_iterations != 0;
}

bool settings_console_password_unknown(void) {
    return persistent && identity_rec.status == SETREC_UNTRIED;
}

uint64_t settings_console_password_id(void) {
    uint64_t id = 0;
    _Static_assert(sizeof(me.console_salt) >= sizeof(id), "part of the salt");
    if (!settings_console_has_password())
        return 0;
    memcpy(&id, me.console_salt, sizeof(id));
    return id ? id : 1;
}

// The password's verifier, into id.
static const char *put_password(settings_identity_t *id, void *arg) {
    const char *password = arg;
    if (!have_pw_key)
        return "this board has no key to protect a password with (see `rootsecret`)";
    // A new salt is a random number: refused while a check holding HEALTH_GATE_KEYS fails.
    const char *held = health_keys_ready(HEALTH_GATE_KEYS);
    if (held)
        return refused_by(held);
    uint8_t salt[PWV_SALT_LEN], verifier[PWV_LEN];
    uint64_t t0 = time_us_64();
    // The derivation uses pw_job, the one job there is. A check still running in it is given
    // up: it would be against the password this call replaces.
    settings_console_check_abort();
    if (!random_bytes(NULL, salt, sizeof(salt)) ||
        !pwv_compute(&pw_job, password, strlen(password), salt, SOS_CONSOLE_PW_ITERATIONS, pw_key,
                     verifier))
        return "making the password's verifier failed";
    // How long one check of this password costs (the same derivation), for tuning the count.
    log_msg(SOS_LOG_AUTH | SOS_LOG_INFO, "config: password verifier made in %lu ms (%u iterations)",
            (unsigned long)((time_us_64() - t0) / 1000), (unsigned)SOS_CONSOLE_PW_ITERATIONS);
    id->console_iterations = SOS_CONSOLE_PW_ITERATIONS;
    memcpy(id->console_salt, salt, sizeof(salt));
    memcpy(id->console_verifier, verifier, sizeof(verifier));
    keyprov_wipe(verifier, sizeof(verifier));   // not a memset the compiler may drop (F200)
    return NULL;
}

const char *settings_console_set_password(const char *password) {
    const char *why = config_check_console_password(password);
    return why ? why : settings_identity_change(put_password, (void *)(uintptr_t)password);
}

bool settings_console_check_begin(const char *password) {
    settings_console_check_abort();
    pw_checking = have_pw_key && settings_console_has_password() &&
                  pwv_start(&pw_job, password, strlen(password), me.console_salt,
                            me.console_iterations);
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
                 pwv_equal(verifier, me.console_verifier);
    keyprov_wipe(verifier, sizeof(verifier));
    return right ? 1 : -1;
}

int settings_console_check_now(const char *password) {
    int r = 0;
    if (pw_checking || !settings_console_check_begin(password))
        return 0;
    while (!r)
        r = settings_console_check_step();
    return r;
}

void settings_console_check_abort(void) {
    if (pw_checking)
        pwv_abort(&pw_job);
    pw_checking = false;
}

bool settings_console_checking(void) {
    return pw_checking;
}

struct settings_check {
    pwv_job_t job;
};

settings_check_t *settings_check_new(const char *password) {
    if (!have_pw_key || !settings_console_has_password())
        return NULL;
    settings_check_t *c = heap_zalloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*c));
    if (c && !pwv_start(&c->job, password, strlen(password), me.console_salt, me.console_iterations)) {
        settings_check_free(c);
        c = NULL;
    }
    return c;
}

int settings_check_step(settings_check_t *c) {
    if (!pwv_step(&c->job, CHECK_SLICE))
        return 0;
    uint8_t verifier[PWV_LEN];
    bool right = pwv_finish(&c->job, pw_key, verifier) && settings_console_has_password() &&
                 pwv_equal(verifier, me.console_verifier);
    keyprov_wipe(verifier, sizeof(verifier));
    return right ? 1 : -1;
}

void settings_check_free(settings_check_t *c) {
    if (!c)
        return;
    pwv_abort(&c->job);
    heap_release(HEAP_SHELL, c);
}

// --- loading -------------------------------------------------------------------------------------

static void defaults(void) {
    config_defaults(&live);
}

// The unsealed record that provisioning wrote is in use: make its owner, who has the password it
// brings, and seal it. A cut in between leaves the unsealed one, and the next start begins again with
// another owner. So until this is done nothing is kept under the new one: settings_has_owner_secret()
// says there is none, and every save comes through here first. NULL, or why it isn't done.
static const char *take_over(void) {
    const char *why = NULL;
    if (!taking) {
        // Whoever writes an unsealed record is a new owner, and gets nothing of the last.
        keyprov_wipe(&me, sizeof(me));
        owner_keys();
        taking = true;
    }
    if (live.console_password[0] && !me.console_iterations) {
        why = put_password(&me, live.console_password);     // asked for from now on, stored or not
        if (why)
            log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: the provisioned console password wasn't "
                    "set: %s", why);
    }
    if (flashop_holding()) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_INFO, "config: sealed once this firmware's trial has passed");
        return FLASHOP_HELD_TEXT;               // settings_after_trial() does it
    }
    if (!why)
        why = board_may_save();
    if (!why && !has_owner(&me)) {
        settings_identity_t id = me;            // an earlier owner's goes in new_owner()
        why = save_identity(&id);
        keyprov_wipe(&id, sizeof(id));
    }
    if (!why)
        why = write_record(&system_rec, &live, true);
    if (why) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: sealing the provisioned settings failed: %s; "
                "they stay unsealed in flash", why);
        return why;
    }
    provisioned = taking = false;
    keyprov_wipe(live.console_password, sizeof(live.console_password));
    log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "config: the provisioned settings are stored sealed");
    return NULL;
}

// Write a bad or older copy again.
static void repair(void) {
    for (unsigned i = 0; i < RECORDS && !flashop_holding(); i++) {
        setstore_t *s = records[i];
        if (s->status != SETREC_OK || !s->info.unequal)
            continue;
        bool ok = setstore_repair(s, buf);
        log_msg(SOS_LOG_AUTH | (ok ? SOS_LOG_NOTICE : SOS_LOG_ERR),
                ok ? "config: a bad or older copy of %s was written again from the good one"
                   : "config: a bad copy of %s can't be written again: it can't be saved",
                s->table->name);
    }
}

static void say(const setstore_t *s) {
    const char *name = s->table->name;
    switch (s->status) {
    case SETREC_OK:
        log_msg(SOS_LOG_AUTH | SOS_LOG_INFO, "config: %s loaded (revision %lu)", name,
                (unsigned long)s->info.seq);
        break;
    case SETREC_NEVER:
        break;
    case SETREC_DAMAGED:
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: %s is damaged (field %u); it is left as it is",
                name, s->tag);
        break;
    case SETREC_NEWER:
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: %s was saved by newer firmware (field %u); not "
                "loaded, and kept: flash that firmware, or run 'config reset'", name, s->tag);
        break;
    case SETREC_UNTRIED:
        if (has_owner(&me) || s == &identity_rec)
            log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: %s can't be opened now; it is left as it is",
                    name);
        break;
    }
}

void settings_after_trial(void) {
    if (provisioned)
        take_over();
    repair();
}

bool settings_readable(void) {
    if (identity_rec.status == SETREC_NEVER || provisioned)
        return persistent;
    return identity_rec.status == SETREC_OK &&
           (system_rec.status == SETREC_OK || system_rec.status == SETREC_NEVER);
}

void settings_init(void) {
    extern char __flash_binary_end;
    defaults();
    memset(&me, 0, sizeof(me));
    memset(&network, 0, sizeof(network));
    provisioned = taking = replacing = unsaved = false;
    for (unsigned i = 0; i < RECORDS; i++)
        records[i]->status = SETREC_UNTRIED;
    // The lowest of the six sectors.
    persistent = (uintptr_t)&__flash_binary_end <=
                 XIP_BASE + FLASHLAYOUT_SECTOR_FROM_END(SETREC_SECTOR_FROM_END(SETREC_IDENTITY, 1));
    if (!persistent) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR,
                "config: firmware overlaps the settings; they are neither read nor saved");
        return;
    }
    identity_seal.have_key = keyprov_derive(KEYPROV_CONFIG_SEAL, identity_seal.key);
    have_base = keyprov_derive(KEYPROV_FEATURES_SEAL_BASE, base);
    have_pw_key = keyprov_derive(KEYPROV_CONSOLE_PASSWORD, pw_key);
    if (!identity_seal.have_key || !have_base)
        log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "config: no key to seal the settings with (see "
                "`rootsecret`): sealed ones can't be read, and nothing can be saved");

    system_store.plain = !consoleonly();
    setstore_load(&identity_rec, &me, NULL, buf);
    owner_keys();
    say(&identity_rec);
    if (setstore_load(&system_rec, &live, &provisioned, buf) != SETREC_OK)
        provisioned = false;
    if (!live.hostname[0])
        memcpy(live.hostname, CONFIG_DEFAULT_HOSTNAME, sizeof(CONFIG_DEFAULT_HOSTNAME));
    if (provisioned) {
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "config: settings from provisioning found");
        take_over();
    } else {
        say(&system_rec);
        setstore_load(&network_rec, &network, NULL, buf);
        say(&network_rec);
    }
    repair();
    if (system_rec.status != SETREC_OK)
        log_msg(SOS_LOG_AUTH | SOS_LOG_NOTICE, "config: this board isn't set up; run 'setup' on the "
                "console%s", consoleonly() ? " (it can't be provisioned from a file)"
                                           : " (or provision the board)");
}

// --- in use --------------------------------------------------------------------------------------

const sos_config_t *settings(void) {
    return &live;
}

const settings_identity_t *settings_identity(void) {
    return &me;
}

const settings_network_t *settings_network(void) {
    return &network;
}

const uint8_t *settings_owner_secret(void) {
    return me.owner_secret;
}

bool settings_has_owner_secret(void) {
    return has_owner(&me) && !provisioned;
}

const char *settings_change(settings_change_fn fn, void *arg) {
    const char *why = settings_may_save();
    if (!why)
        why = finish();                         // before the copy: it wipes a password
    if (why)
        return why;
    // It holds the Wi-Fi passwords: never in PSRAM, and wiped.
    sos_config_t *copy = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*copy));
    if (!copy)
        return "not enough free memory";
    *copy = live;
    why = fn(copy, arg);
    bool same = !unsaved && !memcmp(copy, &live, sizeof(*copy)) && stored(&system_rec);
    if (!why && !same)
        why = save(copy);
    if (!why)
        live = *copy;
    keyprov_wipe(copy, sizeof(*copy));
    heap_release(HEAP_SHELL, copy);
    return why;
}

static const char *network_change(settings_network_fn fn, void *arg, bool replace) {
    const char *why = may_save(&network_rec, replace);
    if (why)
        return why;
    // Its own network's password is in it: never in PSRAM, and wiped.
    settings_network_t *copy = heap_alloc_in(HEAP_SHELL, HEAP_INTERNAL, sizeof(*copy));
    if (!copy)
        return "not enough free memory";
    *copy = network;                            // zero if the record is damaged
    why = fn(copy, arg);
    bool same = !memcmp(copy, &network, sizeof(*copy)) && stored(&network_rec);
    if (!why && !same) {
        bool first = !has_owner(&me);           // as in save()
        why = fits(&network_rec, copy) ? settings_make_owner() : OUT_OF_BOUNDS;
        if (!why)
            why = write_record(&network_rec, copy, replace || first);
        if (!why)
            network = *copy;
    }
    keyprov_wipe(copy, sizeof(*copy));
    heap_release(HEAP_SHELL, copy);
    return why;
}

const char *settings_network_change(settings_network_fn fn, void *arg) {
    return network_change(fn, arg, false);
}

const char *settings_network_replace(settings_network_fn fn, void *arg) {
    return network_change(fn, arg, true);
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
    const char *why = settings_may_save();
    if (!why)
        why = finish();
    if (why || (!unsaved && !memcmp((const uint8_t *)&live + offset, from, len) && stored(&system_rec)))
        return why;
    memcpy(was, (const uint8_t *)&live + offset, len);
    put_bytes(&live, &b);
    why = save(&live);
    if (why)
        memcpy((uint8_t *)&live + offset, was, len);
    return why;
}

const char *settings_save_again(void) {
    const char *why = settings_may_save();
    if (!why)
        why = finish();
    return why ? why : save(&live);
}

const char *settings_take_away(settings_change_fn fn, void *arg, bool *held) {
    *held = false;
    const char *why = fn(&live, arg);
    if (why)
        return why;
    why = save(&live);
    *held = unsaved = why != NULL;
    return why;
}

// --- `config reset` ------------------------------------------------------------------------------

bool settings_was_reset(void) {
    return reset_this_run;
}

bool settings_reset(void) {
    reset_this_run = true;
    // The identity first: without it the others don't open.
    bool ok = persistent;
    for (unsigned i = 0; i < RECORDS && persistent; i++)
        ok = setstore_erase(records[i]) && ok;
    keyprov_wipe(&me, sizeof(me));
    keyprov_wipe(&network, sizeof(network));
    owner_keys();
    provisioned = taking = replacing = unsaved = false;
    defaults();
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

// --- for `health` and the trial ------------------------------------------------------------------

bool settings_persistent(void) {
    return persistent;
}

setrec_status_t settings_record(unsigned id, setrec_info_t *info) {
    const setstore_t *s = record(id);
    if (!s)
        return SETREC_UNTRIED;
    if (info)
        *info = s->info;
    return s->status;
}

setrec_status_t settings_record_check(unsigned id, setrec_info_t *info) {
    const setstore_t *s = record(id);
    return s ? setstore_check(s, info, buf) : SETREC_UNTRIED;
}

bool settings_record_stuck(unsigned id) {
    const setstore_t *s = record(id);
    return s && s->stuck;
}
