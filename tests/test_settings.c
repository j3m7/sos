// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/settings.c with the real records, sealing and key derivation, over a flash in memory:
// a change is in flash and in use, or in neither.

#include <stdlib.h>

#include "test.h"

#include "core/consoleonly.h"
#include "core/featstore.h"
#include "core/flashlayout.h"
#include "core/flashop.h"
#include "core/health.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/settings.h"
#include "core/version.h"
#include "pico/stdlib.h"
#include "time/timesync.h"

// --- the board -----------------------------------------------------------------------------------

uint8_t fake_flash[PICO_FLASH_SIZE_BYTES];
uint8_t fake_slot[PICO_FLASH_SIZE_BYTES], fake_slot_nocache[PICO_FLASH_SIZE_BYTES];
__asm__(".globl __flash_binary_end\n.set __flash_binary_end, fake_slot");

static unsigned writes;
static bool broken;                     // the flash takes no more data
void flash_range_erase(uint32_t offset, size_t len) {
    CHECK(offset + len <= sizeof(fake_flash));
    memset(fake_flash + offset, 0xff, len);
    writes++;
}
void flash_range_program(uint32_t offset, const uint8_t *data, size_t len) {
    CHECK(offset + len <= sizeof(fake_flash));
    for (size_t i = 0; i < len && !broken; i++)
        fake_flash[offset + i] &= data[i];
    writes++;
}
static bool on_trial;
bool flashop_holding(void) { return on_trial; }
bool flashop_run(flashop_store_t store, void (*fn)(void *), void *param) {
    CHECK_EQ(store, FLASHOP_CONFIG);
    CHECK(!on_trial);
    fn(param);
    return true;
}

static uint32_t failing;                // the gates that are closed
const char *health_gate(uint32_t gate) { return gate & failing ? "trng" : NULL; }
const char *health_keys_ready(uint32_t gates) { return health_gate(gates); }
void log_msg(int pri, const char *fmt, ...) { (void)pri; (void)fmt; }
bool random_bytes(void *ctx, uint8_t *o, size_t len) {
    static uint8_t n;
    (void)ctx;
    memset(o, ++n | 1, len);
    return true;
}
bool consoleonly(void) { return false; }
const char *const sos_version = "0123456789ab";
bool timesync_clock_set(void) { return false; }
uint64_t time_us_64(void) { return 0; }
void featstore_erase(void) {}
void panic(const char *fmt, ...) { (void)fmt; abort(); }

static bool root(void *ctx, uint8_t out[KEYPROV_ROOT_LEN]) {
    (void)ctx;
    memset(out, 0x5a, KEYPROV_ROOT_LEN);
    return true;
}
static const keyprov_backend_t backend = {root, NULL, NULL};

// A restart: only what is in flash stays.
static void restart(void) {
    keyprov_test_reset();
    keyprov_init(&backend);
    settings_init();
    keyprov_lock();
}

static void setup(void) {
    memset(fake_flash, 0xff, sizeof(fake_flash));
    on_trial = broken = false;
    failing = 0;
    restart();
    CHECK(!settings_set(rtc_offset, 5));
}

// Nothing changed: neither in use nor after a restart, and flash wasn't touched before that.
#define REFUSED(call, word) do { \
    sos_config_t was_ = *settings(); \
    const char *why_ = (call); \
    CHECK(why_ && strstr(why_, word)); \
    CHECK(!memcmp(&was_, settings(), sizeof(was_))); \
} while (0)

// --- changing ------------------------------------------------------------------------------------

TEST(a_change_is_kept) {
    setup();
    CHECK(settings_has_owner_secret());
    char name[sizeof(settings()->hostname)] = "bench";
    CHECK(!settings_set_array(hostname, name));
    CHECK_EQ(settings()->rtc_offset, 5);
    restart();
    CHECK(!strcmp(settings()->hostname, "bench"));
    CHECK_EQ(settings()->rtc_offset, 5);
    CHECK(settings_has_owner_secret());
}

static const char *half_done(sos_config_t *cfg, void *arg) {
    (void)arg;
    cfg->rtc_offset = 9;
    return "no such thing";
}

TEST(a_refused_change_leaves_nothing) {
    setup();
    unsigned was = writes;
    REFUSED(settings_change(half_done, NULL), "no such thing");
    REFUSED(settings_set(sd_clock, 0xffff), "bounds");
    on_trial = true;
    REFUSED(settings_set(rtc_offset, 6), "update keep");
    on_trial = false;
    failing = HEALTH_GATE_CRYPTO;
    REFUSED(settings_set(rtc_offset, 6), "health check trng failed");
    CHECK_EQ(writes, was);
    failing = 0;
    broken = true;
    REFUSED(settings_set(rtc_offset, 6), "flash failed");
    broken = false;
    restart();
    CHECK_EQ(settings()->rtc_offset, 5);
    CHECK(!settings_set(rtc_offset, 6));
    CHECK_EQ(settings()->rtc_offset, 6);
}

// One field needs no memory: with none left, a clock's trial must still be recorded (clocks_board.c).
static bool no_memory;
void *__real_malloc(size_t n);
void *__wrap_malloc(size_t n);
void *__wrap_malloc(size_t n) { return no_memory ? NULL : __real_malloc(n); }

TEST(without_memory) {
    setup();
    no_memory = true;
    const char *why = settings_change(half_done, NULL);
    const char *one = settings_set(rtc_offset, 7);
    no_memory = false;
    CHECK(why && strstr(why, "memory"));
    CHECK(!one);
    restart();
    CHECK_EQ(settings()->rtc_offset, 7);
}

// --- the owner secret ----------------------------------------------------------------------------

TEST(no_owner_secret_that_is_not_stored) {
    memset(fake_flash, 0xff, sizeof(fake_flash));
    on_trial = broken = false;
    failing = HEALTH_GATE_KEYS;
    restart();
    CHECK(strstr(settings_may_save(), "health check"));
    CHECK(settings_make_owner());
    CHECK(!settings_has_owner_secret());
    failing = 0;
    broken = true;
    CHECK(settings_make_owner());
    CHECK(!settings_has_owner_secret());
    broken = false;
    CHECK(!settings_make_owner());
    uint8_t secret[sizeof(settings()->owner_secret)];
    memcpy(secret, settings()->owner_secret, sizeof(secret));
    restart();
    CHECK(settings_has_owner_secret());
    CHECK(!settings_make_owner());
    CHECK(!memcmp(secret, settings()->owner_secret, sizeof(secret)));
}

// --- taking away ---------------------------------------------------------------------------------

static const char *cron_off(sos_config_t *cfg, void *arg) {
    if (*(bool *)arg)
        return "refused";
    cfg->cron_off = 1;
    return NULL;
}

TEST(taking_away_holds_until_the_restart) {
    bool held, no = false, yes = true;
    setup();
    on_trial = true;
    CHECK(strstr(settings_take_away(cron_off, &no, &held), "update keep"));
    CHECK(held);
    CHECK_EQ(settings()->cron_off, 1);
    on_trial = false;
    restart();
    CHECK_EQ(settings()->cron_off, 0);
    CHECK(!strcmp(settings_take_away(cron_off, &yes, &held), "refused"));
    CHECK(!held);
    CHECK_EQ(settings()->cron_off, 0);
    CHECK(!settings_take_away(cron_off, &no, &held));
    CHECK(!held);
    restart();
    CHECK_EQ(settings()->cron_off, 1);
}

// --- the console password ------------------------------------------------------------------------

static const char *password(sos_config_t *cfg, void *arg) {
    return settings_console_set_password(cfg, arg);
}

TEST(a_password_that_is_not_saved_is_not_asked_for) {
    char pw[] = "correct horse";
    setup();
    on_trial = true;
    REFUSED(settings_change(password, pw), "update keep");
    on_trial = false;
    broken = true;
    REFUSED(settings_change(password, pw), "flash failed");
    CHECK(!settings_console_has_password());
    broken = false;
    CHECK(!settings_change(password, pw));
    restart();
    CHECK(settings_console_check_begin(pw));
    int r;
    while (!(r = settings_console_check_step()))
        ;
    CHECK_EQ(r, 1);
}

TEST_MAIN(RUN(a_change_is_kept); RUN(a_refused_change_leaves_nothing); RUN(without_memory);
          RUN(no_owner_secret_that_is_not_stored); RUN(taking_away_holds_until_the_restart);
          RUN(a_password_that_is_not_saved_is_not_asked_for);)
