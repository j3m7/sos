// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/ssh/hostkey.c: the host key over the life of a board and its owners. The
// settings (core/settings.c has tests of its own), key generation and the log are stand-ins.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/flashop.h"
#include "core/health.h"
#include "core/log.h"
#include "core/settings.h"
#include "ssh/hostkey.h"
#include "ssh/sshd.h"
#include "test.h"

// --- stand-ins -----------------------------------------------------------------------------------

static settings_identity_t id, stored;
static bool owner, on_trial, write_fails;
static int saves, sshd_stops;
const settings_identity_t *settings_identity(void) { return &id; }
bool settings_has_owner_secret(void) { return owner; }
const char *settings_identity_change(settings_identity_fn fn, void *arg) {
    if (on_trial)
        return FLASHOP_HELD_TEXT;
    settings_identity_t copy = id;
    const char *why = fn(&copy, arg);
    if (why)
        return why;
    saves++;
    if (write_fails)
        return "writing them to flash failed";
    id = stored = copy;
    return NULL;
}
static settings_owner_gone_fn gone;
void settings_on_owner_gone(settings_owner_gone_fn fn) { gone = fn; }
void sshd_stop(void) { sshd_stops++; }
bool flashop_holding(void) { return on_trial; }

static int keys_made, key_size;
int wolfSSH_MakeEd25519Key(uint8_t *out, uint32_t out_size, uint32_t size);
int wolfSSH_MakeEd25519Key(uint8_t *out, uint32_t out_size, uint32_t size) {
    (void)size;
    CHECK_EQ(out_size, IDENTITY_HOST_KEY_MAX);
    if (key_size < 0)
        return key_size;
    keys_made++;
    memset(out, keys_made, 82);
    return key_size;
}

static const char *keys_held_by;            // the check that shuts the gate
static uint32_t held_gate;
const char *health_gate(uint32_t gate) { return (gate & held_gate) ? keys_held_by : NULL; }
const char *health_keys_ready(uint32_t gates) { return health_gate(gates); }

static char last_log[512];
static int logs;
void log_msg(int level, const char *fmt, ...) {
    (void)level;
    logs++;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_log, sizeof(last_log), fmt, ap);
    va_end(ap);
}

// --- helpers -------------------------------------------------------------------------------------

static void factory(void) {
    memset(&id, 0, sizeof(id));
    stored = id;
    owner = on_trial = write_fails = false;
    keys_made = saves = sshd_stops = logs = 0;
    key_size = 82;
    keys_held_by = NULL;
    if (!gone)
        hostkey_init();
    hostkey_owner_gone();
}

// The key in use, by the number it was made with, or 0.
static int get(void) {
    const uint8_t *der;
    uint32_t len = 99;
    bool ok = hostkey_get(&der, &len);
    CHECK_EQ(len, ok ? 82 : 0);
    return ok ? der[0] : 0;
}

static bool gave_up(void) {
    hostkey_health_t h;
    hostkey_health(&h);
    CHECK_EQ(h.have_key, id.host_key_len != 0);
    return h.gave_up;
}

// --- tests ---------------------------------------------------------------------------------------

TEST(no_host_key_until_the_board_has_an_owner) {
    factory();
    for (int i = 0; i < 5; i++)
        CHECK(!get());
    CHECK(!keys_made && !saves && logs == 1 && !gave_up());
    owner = true;                               // set up on the console
    CHECK_EQ(get(), 1);
    CHECK_EQ(stored.host_key_len, 82);
    CHECK_EQ(get(), 1);                         // the same, nothing redone
    CHECK(keys_made == 1 && saves == 1);
}

TEST(config_reset_takes_the_key_with_the_owner) {
    factory();
    owner = true;
    CHECK_EQ(get(), 1);
    memset(&id, 0, sizeof(id));                 // settings_reset()
    owner = false;
    gone();
    CHECK_EQ(sshd_stops, 1);
    CHECK(!get());
    owner = true;                               // the next one's: another key
    CHECK_EQ(get(), 2);
}

TEST(a_key_that_cannot_be_stored_is_not_used) {
    factory();
    owner = write_fails = true;
    CHECK(!get() && gave_up());
    write_fails = false;
    CHECK(!get() && saves == 1);                // not tried at every pass: a reboot does
    factory();
    owner = true;
    key_size = -5;
    CHECK(!get() && gave_up() && !saves);
    CHECK(strstr(last_log, "key generation failed"));
}

static void a_failed_check(uint32_t gate) {
    factory();
    held_gate = gate;
    owner = true;
    keys_held_by = "trng";
    CHECK(!get() && !keys_made && gave_up());
    CHECK(strstr(last_log, "health"));
    int said = logs;
    CHECK(!get() && logs == said);
    keys_held_by = NULL;                        // the check passes: without a reboot
    CHECK_EQ(get(), 1);
    keys_held_by = "trng";                      // a key there is, is used all the same
    CHECK_EQ(get(), 1);
}

TEST(a_failed_health_check_refuses_a_new_key) {
    a_failed_check(HEALTH_GATE_KEYS);
    a_failed_check(HEALTH_GATE_CRYPTO);         // it couldn't be sealed
}

TEST(on_trial_nothing_is_stored) {
    factory();
    owner = on_trial = true;
    CHECK(!get() && !keys_made && !saves && gave_up());
    on_trial = false;
    hostkey_after_trial();
    CHECK_EQ(get(), 1);
    hostkey_after_trial();                      // nothing waits
    CHECK_EQ(get(), 1);
    CHECK_EQ(saves, 1);
}

TEST_MAIN(
    RUN(no_host_key_until_the_board_has_an_owner);
    RUN(config_reset_takes_the_key_with_the_owner);
    RUN(a_key_that_cannot_be_stored_is_not_used);
    RUN(a_failed_health_check_refuses_a_new_key);
    RUN(on_trial_nothing_is_stored);
)
