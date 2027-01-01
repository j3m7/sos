// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/settings.c with the real records, sealing and key derivation, over a flash in memory:
// a change is in flash and in use, or in neither.

#include <stdlib.h>

#include "test.h"

#include "core/config_priv.h"
#include "core/consoleonly.h"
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
#include "core/seal.h"
#include "core/setstore.h"

// --- the board -----------------------------------------------------------------------------------

uint8_t fake_flash[PICO_FLASH_SIZE_BYTES];
uint8_t fake_slot[PICO_FLASH_SIZE_BYTES], fake_slot_nocache[PICO_FLASH_SIZE_BYTES];
__asm__(".globl __flash_binary_end\n.set __flash_binary_end, fake_slot");

static unsigned writes;
static bool on_trial;
static bool broken;                     // the flash takes no more data
static const uint8_t *worn;             // the sector whose first byte keeps a bit when it is erased
static const uint8_t *dead;             // the one that doesn't erase at all
static unsigned power;                  // erases and writes until it is cut
void flash_range_erase(uint32_t offset, size_t len) {
    CHECK(offset + len <= sizeof(fake_flash));
    CHECK(!on_trial);
    writes++;
    if (!power)
        return;
    power--;
    if (fake_flash + offset == dead)
        return;
    memset(fake_flash + offset, 0xff, len);
    if (fake_flash + offset == worn)
        fake_flash[offset] = 0xfe;
}
void flash_range_program(uint32_t offset, const uint8_t *data, size_t len) {
    CHECK(offset + len <= sizeof(fake_flash));
    writes++;
    if (!power)
        return;
    // The last one stops half way.
    if (!--power)
        len /= 2;
    for (size_t i = 0; i < len && !broken; i++)
        fake_flash[offset + i] &= data[i];
}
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
    n = n == 255 ? 1 : n + 1;             // each time another, never zero
    memset(o, n, len);
    return true;
}
static bool console_only;
bool consoleonly(void) { return console_only; }
const char *const sos_version = "0123456789ab";
bool timesync_clock_set(void) { return false; }
uint64_t time_us_64(void) { return 0; }
void panic(const char *fmt, ...) { (void)fmt; abort(); }

static bool no_root;
static bool root(void *ctx, uint8_t out[KEYPROV_ROOT_LEN]) {
    (void)ctx;
    if (no_root)
        return false;
    memset(out, 0x5a, KEYPROV_ROOT_LEN);
    return true;
}
static const keyprov_backend_t backend = {root, NULL, NULL};

// A restart: only what is in flash stays.
static void restart(void) {
    power = 1u << 30;
    keyprov_test_reset();
    keyprov_init(&backend);
    settings_init();
    keyprov_lock();
}

static void setup(void) {
    memset(fake_flash, 0xff, sizeof(fake_flash));
    on_trial = broken = console_only = false;
    worn = dead = NULL;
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

static const char *open_wg(settings_network_t *net, void *arg);

// Programs' code in flash: on when never set, and after `config reset`; off is there after a restart. During a trial neither is saved.
TEST(code_in_flash) {
    setup();
    CHECK(!settings()->code_flash_off);
    on_trial = true;
    CHECK(settings_set(code_flash_off, 1) != NULL && !settings()->code_flash_off);
    on_trial = false;
    CHECK(!settings_set(code_flash_off, 1));
    restart();
    CHECK(settings()->code_flash_off == 1 && !settings_unread(SETREC_SYSTEM));
    CHECK(settings_reset() && !settings()->code_flash_off);
    restart();
    CHECK(!settings()->code_flash_off && !settings_unread(SETREC_SYSTEM));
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
    CHECK(strstr(settings_network_change(open_wg, &(uint8_t){1}), "memory"));
    no_memory = false;
    CHECK(why && strstr(why, "memory"));
    CHECK(!one);
    restart();
    CHECK_EQ(settings()->rtc_offset, 7);
}

// --- the owner secret ----------------------------------------------------------------------------

// A value that is there already isn't written, whichever way it is set; one that isn't stored is.
static const char *same_value(sos_config_t *cfg, void *arg) {
    (void)arg;
    cfg->rtc_offset = 5;
    return NULL;
}
static const char *mark(settings_identity_t *id, void *arg);
static const char *cron_off(sos_config_t *cfg, void *arg);
static uint8_t *sector(unsigned id, unsigned copy);

TEST(the_same_value_again) {
    uint8_t one = 1;
    bool held;
    setup();
    CHECK(!settings_network_change(open_wg, &one) && !settings_identity_change(mark, NULL));
    unsigned was = writes;
    CHECK(!settings_set(rtc_offset, 5) && !settings_change(same_value, NULL));
    CHECK(!settings_network_change(open_wg, &one) && !settings_identity_change(mark, NULL));
    CHECK_EQ(writes, was);
    on_trial = true;                                    // refused as before, not "done"
    REFUSED(settings_set(rtc_offset, 5), "update keep");
    on_trial = false;
    CHECK(!settings_save_again());
    CHECK_EQ(writes, was + 4);

    // A copy that went bad since is written again.
    for (unsigned id = SETREC_IDENTITY; id <= SETREC_NETWORK; id++)
        for (unsigned way = 0; way < (id == SETREC_SYSTEM ? 2 : 1); way++) {
            sector(id, 1)[40] ^= 1;
            CHECK(!(id == SETREC_IDENTITY ? settings_identity_change(mark, NULL)
                    : id == SETREC_NETWORK ? settings_network_change(open_wg, &one)
                    : way ? settings_change(same_value, NULL) : settings_set(rtc_offset, 5)));
            CHECK(!memcmp(sector(id, 0), sector(id, 1), SETREC_SECTOR));
        }

    // In use, but not stored yet: the next save of the same is a real one.
    for (unsigned way = 0; way < 2; way++) {
        setup();
        on_trial = true;
        CHECK(settings_take_away(cron_off, &(bool){false}, &held) && held);
        on_trial = false;
        CHECK(!(way ? settings_change(cron_off, &(bool){false}) : settings_set(cron_off, 1)));
        restart();
        CHECK_EQ(settings()->cron_off, 1);
    }
}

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
    uint8_t secret[CONFIG_OWNER_SECRET_LEN];
    memcpy(secret, settings_owner_secret(), sizeof(secret));
    restart();
    CHECK(settings_has_owner_secret());
    CHECK(!settings_make_owner());
    CHECK(!memcmp(secret, settings_owner_secret(), sizeof(secret)));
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

TEST(a_password_that_is_not_saved_is_not_asked_for) {
    char pw[] = "correct horse";
    setup();
    on_trial = true;
    REFUSED(settings_console_set_password(pw), "update keep");
    on_trial = false;
    broken = true;
    REFUSED(settings_console_set_password(pw), "flash failed");
    CHECK(!settings_console_has_password());
    broken = false;
    CHECK(!settings_console_set_password(pw));
    restart();
    CHECK(settings_console_check_begin(pw));
    int r;
    while (!(r = settings_console_check_step()))
        ;
    CHECK_EQ(r, 1);
}

static bool password_is(const char *pw) {
    if (!settings_console_check_begin(pw))
        return false;
    int r;
    while (!(r = settings_console_check_step()))
        ;
    return r == 1;
}

// A check with its own job (`sudo`'s) beside the console's: each gives its own answer, whichever
// ends first, and neither ends the other.
TEST(two_checks_at_once_stay_apart) {
    setup();
    CHECK(!settings_check_new("anything"));         // no password is set
    CHECK(!settings_console_set_password("the right one"));
    for (int first = 0; first < 2; first++) {
        settings_check_t *mine = settings_check_new(first ? "the right one" : "a wrong one");
        CHECK(mine != NULL);
        CHECK_EQ(settings_check_step(mine), 0);
        CHECK(settings_console_check_begin(first ? "a wrong one" : "the right one"));
        int console = 0, own = 0;
        while (!console || !own) {
            if (!own)
                own = settings_check_step(mine);
            if (!console)
                console = settings_console_check_step();
        }
        CHECK_EQ(own, first ? 1 : -1);
        CHECK_EQ(console, first ? -1 : 1);
        settings_check_free(mine);
    }
    // Dropped half way, the console's goes on.
    settings_check_t *mine = settings_check_new("the right one");
    CHECK(settings_console_check_begin("the right one"));
    CHECK_EQ(settings_check_step(mine), 0);
    settings_check_free(mine);
    int r;
    while (!(r = settings_console_check_step()))
        ;
    CHECK_EQ(r, 1);
    // The password in use when it ends decides: one changed meanwhile is wrong.
    mine = settings_check_new("the right one");
    CHECK_EQ(settings_check_step(mine), 0);
    CHECK(!settings_console_set_password("another one"));
    while (!(r = settings_check_step(mine)))
        ;
    CHECK_EQ(r, -1);
    settings_check_free(mine);
    no_memory = true;
    CHECK(!settings_check_new("another one"));
    no_memory = false;
    // Which password is set: another number each time, for the same words too.
    uint64_t id = settings_console_password_id();
    CHECK(id && id == settings_console_password_id());
    CHECK(!settings_console_set_password("another one"));
    CHECK(settings_console_password_id() && settings_console_password_id() != id);
    CHECK(settings_reset() || true);
    CHECK_EQ(settings_console_password_id(), 0);
}

// --- the three records ---------------------------------------------------------------------------

static uint8_t *sector(unsigned id, unsigned copy) {
    return fake_flash + sizeof(fake_flash) - SETREC_SECTOR_FROM_END(id, copy) * SETREC_SECTOR;
}

static bool in_flash(const char *text) {
    size_t n = strlen(text);
    for (const uint8_t *p = sector(SETREC_IDENTITY, 1); p + n <= fake_flash + sizeof(fake_flash); p++)
        if (!memcmp(p, text, n))
            return true;
    return false;
}

// What tools/provision.sh writes: everything erased, and an unsealed system record.
static void provision(const char *name, const char *pw) {
    static sos_config_t cfg;
    static uint8_t list[SETREC_MAX];
    size_t len;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.hostname, name);
    strcpy(cfg.console_password, pw);
    memcpy(cfg.wifi[0].ssid, "home", 4);
    memcpy(cfg.wifi[0].password, "a passphrase", 12);
    CHECK(settab_encode(&settings_system_table, &cfg, false, list, sizeof(list), &len));
    for (unsigned id = SETREC_IDENTITY; id <= SETREC_NETWORK; id++)
        for (unsigned copy = 0; copy < 2; copy++)
            memset(sector(id, copy), 0xff, SETREC_SECTOR);
    const setrec_save_t how = {0, "mkconfig", false};
    CHECK(setrec_plain(SETREC_SYSTEM, list, len, &how, sector(SETREC_SYSTEM, 0)) > 0);
}

static bool provisioned_well(const char *name, const char *pw) {
    return !strcmp(settings()->hostname, name) && !strcmp(settings()->wifi[0].ssid, "home") &&
           settings_has_owner_secret() && password_is(pw) && !in_flash("a passphrase") &&
           !in_flash(pw) && !settings()->console_password[0] &&
           settings_record(SETREC_IDENTITY, NULL) == SETREC_OK &&
           settings_record(SETREC_SYSTEM, NULL) == SETREC_OK;
}

static const char *open_wg(settings_network_t *net, void *arg) {
    net->policies = 1;
    net->policy[0][0] = FW_WG;
    net->policy[0][1] = *(const uint8_t *)arg;
    return NULL;
}

TEST(a_provisioned_board) {
    setup();
    CHECK(!settings_console_set_password("the old password"));
    uint8_t one = 1, before[CONFIG_OWNER_SECRET_LEN];
    CHECK(!settings_network_change(open_wg, &one));
    memcpy(before, settings_owner_secret(), sizeof(before));
    provision("fresh", "the new password");
    restart();
    CHECK(provisioned_well("fresh", "the new password"));
    CHECK(memcmp(before, settings_owner_secret(), sizeof(before)));
    CHECK_EQ(settings()->rtc_offset, 0);
    CHECK_EQ(settings_network()->policies, 0);
    memcpy(before, settings_owner_secret(), sizeof(before));
    restart();
    CHECK(provisioned_well("fresh", "the new password"));
    CHECK(!memcmp(before, settings_owner_secret(), sizeof(before)));
}

// The power goes at each erase and write of the first boot; the next one ends it.
TEST(provisioning_is_cut) {
    unsigned n;
    for (unsigned cut = 0;; cut++) {
        setup();
        provision("fresh", "the new password");
        restart();
        setup();
        provision("fresh", "the new password");
        power = 1u << 30;
        keyprov_test_reset();
        keyprov_init(&backend);
        writes = 0;
        power = cut;
        settings_init();
        keyprov_lock();
        n = writes;
        restart();
        CHECK(provisioned_well("fresh", "the new password"));
        restart();
        CHECK(provisioned_well("fresh", "the new password"));
        if (cut > n)
            break;
    }
    CHECK(n >= 8);                      // two copies of two records, erased and written
}

static void make_newer(uint8_t *p) {
    p[SETREC_OFF_FORMAT]++;
    uint32_t crc = config_crc_update(0, p, SETREC_OFF_CRC);
    crc = config_crc_update(crc, p + SETREC_HEADER, p[SETREC_OFF_LEN] |
                                                        (size_t)p[SETREC_OFF_LEN + 1] << 8);
    for (unsigned i = 0; i < 4; i++)
        p[SETREC_OFF_CRC + i] = (uint8_t)(crc >> 8 * i);
}

// An unsealed record beside another owner's: it gets nothing of theirs (their password least of all).
TEST(an_unsealed_record_beside_an_identity) {
    static uint8_t plain[SETREC_SECTOR];
    provision("fresh", "");
    memcpy(plain, sector(SETREC_SYSTEM, 0), sizeof(plain));
    setup();
    CHECK(!settings_console_set_password("the old password"));
    uint8_t before[CONFIG_OWNER_SECRET_LEN];
    memcpy(before, settings_owner_secret(), sizeof(before));
    memcpy(sector(SETREC_SYSTEM, 0), plain, sizeof(plain));
    restart();
    CHECK(!strcmp(settings()->hostname, "fresh"));
    CHECK(memcmp(before, settings_owner_secret(), sizeof(before)));
    CHECK(!settings_console_has_password());

    // Nor does one from newer firmware stand in the way.
    setup();
    for (unsigned copy = 0; copy < 2; copy++)
        make_newer(sector(SETREC_IDENTITY, copy));
    memcpy(sector(SETREC_SYSTEM, 0), plain, sizeof(plain));
    restart();
    CHECK(!strcmp(settings()->hostname, "fresh") && settings_has_owner_secret());
    restart();
    CHECK(!strcmp(settings()->hostname, "fresh") && settings_has_owner_secret());

    // A console-only board takes none.
    setup();
    memset(sector(SETREC_SYSTEM, 1), 0xff, SETREC_SECTOR);
    memcpy(sector(SETREC_SYSTEM, 0), plain, sizeof(plain));
    memcpy(before, settings_owner_secret(), sizeof(before));
    console_only = true;
    restart();
    CHECK(strcmp(settings()->hostname, "fresh"));
    CHECK(!memcmp(before, settings_owner_secret(), sizeof(before)));
    console_only = false;
}

// Provisioned, and no owner can be made yet: the settings hold, nothing is written, the next start
// tries again.
TEST(provisioned_but_no_random_numbers) {
    setup();
    CHECK(!settings_console_set_password("the old password"));
    provision("fresh", "the new password");
    failing = HEALTH_GATE_KEYS;
    writes = 0;
    restart();
    CHECK(!strcmp(settings()->hostname, "fresh"));
    CHECK_EQ(writes, 0);
    CHECK(!settings_has_owner_secret());
    failing = 0;
    restart();
    CHECK(provisioned_well("fresh", "the new password"));
}

TEST(on_trial_nothing_is_written) {
    setup();
    provision("fresh", "the new password");
    on_trial = true;
    writes = 0;
    restart();
    CHECK(!strcmp(settings()->hostname, "fresh") && password_is("the new password"));
    CHECK(settings_readable());
    CHECK_EQ(writes, 0);
    on_trial = false;
    settings_after_trial();
    CHECK(provisioned_well("fresh", "the new password"));
    // A copy that went bad is left alone until then too.
    sector(SETREC_SYSTEM, 1)[40] ^= 1;
    on_trial = true;
    writes = 0;
    restart();
    CHECK_EQ(writes, 0);
    on_trial = false;
    settings_after_trial();
    CHECK(!memcmp(sector(SETREC_SYSTEM, 0), sector(SETREC_SYSTEM, 1), SETREC_SECTOR));
}

// The sectors hold what older firmware left there: nothing is taken from it, and nothing written
// before someone sets the board up.
TEST(old_contents) {
    memset(fake_flash, 0xff, sizeof(fake_flash));
    on_trial = broken = false;
    failing = 0;
    for (unsigned id = SETREC_IDENTITY; id <= SETREC_NETWORK; id++)
        for (unsigned copy = 0; copy < 2; copy++)
            for (unsigned i = 0; i < 700; i++)
                sector(id, copy)[i] = (uint8_t)(i * 7 + id);
    static uint8_t was[sizeof(fake_flash)];
    memcpy(was, fake_flash, sizeof(was));
    restart();
    CHECK(!settings_has_owner_secret() && !settings_readable());
    CHECK(!strcmp(settings()->hostname, CONFIG_DEFAULT_HOSTNAME));
    REFUSED(settings_set(rtc_offset, 1), "'setup'");
    CHECK(settings_make_owner());
    CHECK(settings_network_may_save());
    CHECK(!memcmp(was, fake_flash, sizeof(was)));
    CHECK(!settings_setup_begin());
    CHECK(!settings_console_set_password("the new password"));
    CHECK(!settings_set(rtc_offset, 1));
    settings_setup_end();
    restart();
    CHECK(password_is("the new password"));
    CHECK_EQ(settings()->rtc_offset, 1);
    CHECK(!settings_network_may_save());
}

// One copy, then both, of each record.
TEST(damage) {
    for (unsigned id = SETREC_IDENTITY; id <= SETREC_NETWORK; id++) {
        setup();
        uint8_t one = 1, before[CONFIG_OWNER_SECRET_LEN];
        CHECK(!settings_console_set_password("the old password"));
        CHECK(!settings_network_change(open_wg, &one));
        memcpy(before, settings_owner_secret(), sizeof(before));
        sector(id, 0)[40] ^= 1;
        setrec_info_t info;
        CHECK_EQ(settings_record_check(id, &info), SETREC_OK);
        CHECK(info.unequal);
        restart();                                      // repaired
        CHECK_EQ(settings()->rtc_offset, 5);
        CHECK_EQ(settings_network()->policies, 1);
        CHECK(!memcmp(sector(id, 0), sector(id, 1), SETREC_SECTOR));
        CHECK(!settings_record_stuck(id));

        sector(id, 0)[40] ^= 1;
        sector(id, 1)[40] ^= 1;
        writes = 0;
        restart();
        CHECK_EQ(writes, 0);
        CHECK_EQ(settings_record(id, NULL), SETREC_DAMAGED);
        CHECK_EQ(settings_record_check(id, NULL), SETREC_DAMAGED);
        switch (id) {
        case SETREC_IDENTITY:                           // like a new board, but only `setup` saves
            CHECK(!settings_console_has_password() && !settings_has_owner_secret());
            CHECK_EQ(settings()->rtc_offset, 0);
            CHECK(!settings_readable());
            REFUSED(settings_set(rtc_offset, 1), "damaged");
            break;
        case SETREC_SYSTEM:                             // the password and the cards stay
            CHECK(password_is("the old password") && !settings_readable());
            REFUSED(settings_set(rtc_offset, 1), "damaged");
            CHECK(!settings_setup_begin());
            CHECK(!settings_set(rtc_offset, 1));
            settings_setup_end();
            restart();
            CHECK(!memcmp(before, settings_owner_secret(), sizeof(before)));
            CHECK_EQ(settings()->rtc_offset, 1);
            CHECK_EQ(settings_network()->policies, 1);
            break;
        default:                                        // only the network's own command
            CHECK(settings_readable());
            CHECK_EQ(settings()->rtc_offset, 5);
            CHECK(!settings_set(rtc_offset, 1));
            CHECK(strstr(settings_network_change(open_wg, &one), "fw reset"));
            CHECK(!settings_network_replace(open_wg, &one));
            restart();
            CHECK_EQ(settings_network()->policies, 1);
        }
    }
}

TEST(newer) {
    setup();
    // The header alone says it.
    for (unsigned copy = 0; copy < 2; copy++)
        make_newer(sector(SETREC_IDENTITY, copy));
    writes = 0;
    restart();
    CHECK_EQ(settings_record(SETREC_IDENTITY, NULL), SETREC_NEWER);
    REFUSED(settings_set(rtc_offset, 1), "newer firmware");
    CHECK(strstr(settings_setup_begin(), "newer firmware"));
    CHECK(settings_make_owner());
    CHECK_EQ(writes, 0);
    CHECK(settings_reset());
    CHECK(!settings_set(rtc_offset, 1));
}

// Only the identity is gone: what it left can't be opened, and doesn't come back under the next.
TEST(leftovers_without_an_identity) {
    setup();
    uint8_t one = 1;
    CHECK(!settings_network_change(open_wg, &one));
    memset(sector(SETREC_IDENTITY, 0), 0xff, SETREC_SECTOR);
    memset(sector(SETREC_IDENTITY, 1), 0xff, SETREC_SECTOR);
    writes = 0;
    restart();
    CHECK_EQ(writes, 0);
    CHECK_EQ(settings_record(SETREC_SYSTEM, NULL), SETREC_UNTRIED);
    CHECK_EQ(settings()->rtc_offset, 0);
    CHECK_EQ(settings_network()->policies, 0);
    CHECK(!settings_make_owner());
    CHECK_EQ(sector(SETREC_SYSTEM, 0)[0], 0xff);
    CHECK_EQ(sector(SETREC_NETWORK, 1)[0], 0xff);
    CHECK(!settings_set(rtc_offset, 1));
    restart();
    CHECK_EQ(settings()->rtc_offset, 1);
}

// `setup` was cancelled: a damaged record is safe from other commands again.
TEST(setup_is_cancelled) {
    setup();
    sector(SETREC_SYSTEM, 0)[40] ^= 1;
    sector(SETREC_SYSTEM, 1)[40] ^= 1;
    restart();
    CHECK(!settings_setup_begin());
    settings_setup_end();
    REFUSED(settings_set(rtc_offset, 1), "damaged");
}

// A sector that no longer erases, met after `config reset` and by the owner after it.
TEST(a_worn_sector_and_a_new_owner) {
    uint8_t one = 1, before[CONFIG_OWNER_SECRET_LEN];
    for (unsigned id = SETREC_SYSTEM; id <= SETREC_NETWORK; id++)
        for (unsigned copy = 0; copy < 2; copy++) {
            setup();
            CHECK(!settings_network_change(open_wg, &one));
            memcpy(before, settings_owner_secret(), sizeof(before));
            worn = sector(id, copy);
            CHECK(!settings_reset());
            if (copy)
                restart();
            // The first copy of a first save is the one that must be written: only this record's own fails.
            const char *why = settings_set(rtc_offset, 2);
            CHECK(!why == !(id == SETREC_SYSTEM && copy == 0));
            CHECK(settings_has_owner_secret() && memcmp(before, settings_owner_secret(), sizeof(before)));
            CHECK(settings_record_stuck(id) || id == SETREC_SYSTEM);
            CHECK_EQ(settings_network()->policies, 0);
            if (id == SETREC_NETWORK && copy) {         // closed, until root's `fw reset`
                CHECK(strstr(settings_network_change(open_wg, &one), "fw reset"));
                CHECK(!settings_network_replace(open_wg, &one));
            }
            restart();
            CHECK(settings_has_owner_secret() && memcmp(before, settings_owner_secret(), sizeof(before)));
            CHECK_EQ(settings()->rtc_offset, why ? 0 : 2);
            CHECK(settings_network()->policy[0][1] == (id == SETREC_NETWORK && copy));
        }
    // The same with the network's record as the new owner's first save.
    setup();
    CHECK(!settings_network_change(open_wg, &one));
    worn = sector(SETREC_NETWORK, 1);
    CHECK(!settings_reset());
    one = 0;
    CHECK(!settings_network_change(open_wg, &one));
    CHECK(settings_has_owner_secret());
    one = 1;
    // Still whole, or the identity's: no new owner, as something could come back.
    for (unsigned i = 0; i < 4; i++) {
        setup();
        CHECK(!settings_network_change(open_wg, &one));
        if (i < 2)
            dead = sector(i ? SETREC_SYSTEM : SETREC_NETWORK, 0);
        else
            worn = sector(SETREC_IDENTITY, i - 2);
        CHECK(!settings_reset());
        CHECK(strstr(settings_set(rtc_offset, 2), "earlier owner") && !settings_has_owner_secret());
        worn = dead = NULL;
        CHECK(!settings_set(rtc_offset, 2));
    }
}

TEST(reset) {
    setup();
    uint8_t one = 1, before[CONFIG_OWNER_SECRET_LEN];
    CHECK(!settings_console_set_password("the old password"));
    CHECK(!settings_network_change(open_wg, &one));
    memcpy(before, settings_owner_secret(), sizeof(before));
    CHECK(settings_reset());
    CHECK(settings_was_reset() && !settings_has_owner_secret());
    CHECK(!settings_console_has_password());
    CHECK_EQ(settings_network()->policies, 0);
    for (const uint8_t *p = sector(SETREC_IDENTITY, 1); p < sector(SETREC_IDENTITY, 1) + 3 * 4096; p++)
        CHECK(*p == 0xff);
    CHECK(!settings_set(rtc_offset, 2));                // set up again, in the same run
    CHECK(memcmp(before, settings_owner_secret(), sizeof(before)));
    restart();
    CHECK_EQ(settings()->rtc_offset, 2);
    CHECK_EQ(settings_network()->policies, 0);
}

// The power is cut at any write of `config reset`: the board is the old owner's as before, with their
// password, or nobody's. Never open with their settings. A second reset finishes it.
TEST(reset_is_cut) {
    uint8_t one = 1, before[CONFIG_OWNER_SECRET_LEN];
    unsigned kept = 0, gone = 0;
    for (unsigned cut = 0; cut < 8; cut++) {
        setup();
        CHECK(!settings_console_set_password("the old password"));
        CHECK(!settings_network_change(open_wg, &one));
        memcpy(before, settings_owner_secret(), sizeof(before));
        power = cut;
        CHECK(settings_reset() == (cut >= 6));
        restart();
        if (settings_has_owner_secret()) {
            kept++;
            CHECK_MEM(settings_owner_secret(), before, sizeof(before));
            CHECK(password_is("the old password"));
        } else {
            gone++;
            CHECK(settings()->rtc_offset == 0 && !settings_network()->policies);
            CHECK(!settings_console_has_password() && !settings_console_password_unknown());
        }
        CHECK(settings_reset());
        restart();
        CHECK(!settings_has_owner_secret() && !settings_set(rtc_offset, 2));
    }
    CHECK(kept == 2 && gone == 6);
}

// An identity that can't be opened now may hold a password: the console mustn't be open meanwhile.
TEST(a_password_that_cannot_be_read) {
    setup();
    CHECK(!settings_console_password_unknown());
    CHECK(!settings_console_set_password("the old password"));
    no_root = true;
    restart();
    CHECK(settings_console_password_unknown() && !settings_console_has_password());
    CHECK(settings_set(rtc_offset, 2) && settings_setup_begin());
    no_root = false;
    restart();
    CHECK(!settings_console_password_unknown() && password_is("the old password"));
    sector(SETREC_IDENTITY, 0)[60] ^= 1;                // damaged isn't unread: a new owner may come
    sector(SETREC_IDENTITY, 1)[60] ^= 1;
    restart();
    CHECK(!settings_console_password_unknown());

    // The same beside provisioned settings that bring no password.
    static uint8_t was[2][SETREC_SECTOR];
    setup();
    CHECK(!settings_console_set_password("the old password"));
    for (unsigned c = 0; c < 2; c++)
        memcpy(was[c], sector(SETREC_IDENTITY, c), SETREC_SECTOR);
    provision("bench", "");
    for (unsigned c = 0; c < 2; c++)
        memcpy(sector(SETREC_IDENTITY, c), was[c], SETREC_SECTOR);
    no_root = true;
    restart();
    CHECK(settings_console_password_unknown() && !settings_console_has_password());
    no_root = false;
}

// Provisioned, but the earlier owner's identity stayed, damaged.
static void provision_beside(const char *name, const char *pw, bool damaged) {
    static uint8_t old[2][SETREC_SECTOR];
    for (unsigned c = 0; c < 2; c++)
        memcpy(old[c], sector(SETREC_IDENTITY, c), SETREC_SECTOR);
    provision(name, pw);
    for (unsigned c = 0; c < 2 && damaged; c++) {
        memcpy(sector(SETREC_IDENTITY, c), old[c], SETREC_SECTOR);
        sector(SETREC_IDENTITY, c)[60] ^= 1;
    }
}

static const char *mark(settings_identity_t *id, void *arg) {
    (void)arg;
    id->wg_private[0] = 7;
    return NULL;
}

// Provisioned settings that couldn't be sealed at the first boot: whatever is saved later in the same
// run finishes that first, so that the owner it is kept under is the one the next start finds.
TEST(sealing_fails_then_works) {
    uint8_t was[CONFIG_OWNER_SECRET_LEN];
    for (unsigned cut = 0; cut < 14; cut++) {
        for (unsigned way = 0; way < 7; way++) {
            if ((cut / 2 + way) % 2)
                continue;                       // half of them: each makes several verifiers
            setup();
            CHECK(!settings_set(cron_off, 1));                  // an earlier owner
            provision_beside("fresh", "the new password", way % 2);
            keyprov_test_reset();
            keyprov_init(&backend);
            power = cut;
            settings_init();
            keyprov_lock();
            power = 1u << 30;
            CHECK(password_is("the new password"));             // from the start, stored or not
            CHECK(!in_flash("the new password") || !settings_has_owner_secret());
            CHECK(!settings_unread(SETREC_SYSTEM) && !settings_unread(SETREC_NETWORK));
            switch (way) {
            case 0: CHECK(!settings_make_owner()); break;
            case 1: CHECK(!settings_identity_change(mark, NULL)); break;
            case 2: CHECK(!settings_console_set_password("a third password")); break;
            case 3: CHECK(!settings_set(httpd_on, 1)); break;
            case 4: CHECK(!settings_network_change(open_wg, &(uint8_t){1})); break;
            case 6: CHECK(!settings_change(cron_off, &(bool){false})); break;
            case 5: {
                bool held;
                CHECK(!settings_take_away(cron_off, &(bool){false}, &held) && !held);
            }
            }
            CHECK(settings_has_owner_secret() && !settings()->console_password[0]);
            memcpy(was, settings_owner_secret(), sizeof(was));
            restart();
            CHECK_MEM(settings_owner_secret(), was, sizeof(was));
            CHECK(!in_flash("the new password") && !strcmp(settings()->hostname, "fresh"));
            CHECK(password_is(way == 2 ? "a third password" : "the new password"));
            CHECK_EQ(settings_identity()->wg_private[0], way == 1 ? 7 : 0);
            CHECK_EQ(settings()->httpd_on, way == 3);
            CHECK_EQ(settings()->cron_off, way >= 5);
        }
    }
}

// It still can't: nothing is made under an owner that the next start wouldn't find.
TEST(sealing_keeps_failing) {
    for (unsigned gate = 0; gate < 2; gate++) {
        setup();
        CHECK(!settings_set(httpd_on, 1));
        provision_beside("fresh", "the new password", gate);
        failing = gate ? HEALTH_GATE_CRYPTO : HEALTH_GATE_KEYS;
        restart();
        CHECK(!strcmp(settings()->hostname, "fresh") && !settings_has_owner_secret());
        CHECK(!settings_unread(SETREC_SYSTEM) && !settings_unread(SETREC_NETWORK));
        unsigned before = writes;
        bool held;
        CHECK(settings_make_owner() && settings_identity_change(mark, NULL));
        CHECK(settings_console_set_password("a third password") && settings_set(httpd_on, 1));
        CHECK(settings_network_change(open_wg, &(uint8_t){1}));
        CHECK(settings_take_away(cron_off, &(bool){false}, &held) && held && settings()->cron_off);
        CHECK_EQ(writes, before);
        CHECK(!settings_has_owner_secret() && !settings_identity()->wg_private[0]);
        failing = 0;
        restart();
        CHECK(provisioned_well("fresh", "the new password"));
    }
}

static const char *bad_policy(settings_network_t *net, void *arg) {
    (void)arg;
    net->policies = 250;
    return NULL;
}

// A value that isn't taken makes no owner, and erases nothing.
TEST(out_of_bounds_makes_no_owner) {
    setup();
    CHECK(settings_reset());
    memset(sector(SETREC_NETWORK, 0), 0x33, 64);                // an earlier owner's
    restart();
    unsigned before = writes;
    CHECK(strstr(settings_set(sd_clock, 0xffff), "bounds"));
    CHECK(strstr(settings_network_change(bad_policy, NULL), "bounds"));
    CHECK(writes == before && !settings_has_owner_secret());
}

// The first save meets a sector that takes nothing: `health` is told.
TEST(a_first_save_that_cannot_be_written) {
    setup();
    CHECK(settings_reset());
    restart();
    failing = HEALTH_GATE_CRYPTO;
    CHECK(settings_set(rtc_offset, 1) && !settings_record_stuck(SETREC_IDENTITY));
    failing = 0;
    broken = true;
    CHECK(settings_set(rtc_offset, 1) && settings_record_stuck(SETREC_IDENTITY));
    broken = false;
    CHECK(!settings_set(rtc_offset, 1) && !settings_record_stuck(SETREC_IDENTITY));
}

// Without the identity the others don't open: that is said, not "nothing saved".
TEST(unread) {
    for (unsigned newer = 0; newer < 2; newer++) {
        setup();
        for (unsigned id = SETREC_IDENTITY; id <= SETREC_NETWORK; id++)
            CHECK(!settings_unread(id));                        // never saved
        CHECK(!settings_set(httpd_on, 1) && !settings_network_change(open_wg, &(uint8_t){1}));
        for (unsigned c = 0; c < 2; c++)
            if (newer)
                make_newer(sector(SETREC_IDENTITY, c));
            else
                sector(SETREC_IDENTITY, c)[60] ^= 1;
        restart();
        for (unsigned id = SETREC_IDENTITY; id <= SETREC_NETWORK; id++)
            CHECK(settings_unread(id) && strstr(settings_unread(id), newer ? "newer" : "damaged"));
        CHECK(settings_reset() && !settings_unread(SETREC_SYSTEM));
    }
}

TEST_MAIN(RUN(the_same_value_again); RUN(a_worn_sector_and_a_new_owner); RUN(sealing_fails_then_works); RUN(sealing_keeps_failing); RUN(unread); RUN(out_of_bounds_makes_no_owner);
          RUN(a_first_save_that_cannot_be_written);
          RUN(a_change_is_kept); RUN(code_in_flash); RUN(a_refused_change_leaves_nothing); RUN(without_memory);
          RUN(no_owner_secret_that_is_not_stored); RUN(taking_away_holds_until_the_restart);
          RUN(a_password_that_is_not_saved_is_not_asked_for); RUN(a_provisioned_board);
          RUN(provisioning_is_cut); RUN(an_unsealed_record_beside_an_identity);
          RUN(provisioned_but_no_random_numbers); RUN(on_trial_nothing_is_written);
          RUN(old_contents); RUN(damage); RUN(newer);
          RUN(leftovers_without_an_identity); RUN(setup_is_cancelled); RUN(reset);
          RUN(reset_is_cut); RUN(a_password_that_cannot_be_read);
          RUN(two_checks_at_once_stay_apart);)
