// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/updrun.c: an image's trial from boot to its end, over a flash in memory and a boot ROM
// that does what docs/design/ota.md says the real one does, and also what it did on the board when
// it went wrong: return 0 with the flag's sector erased.

#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>

#include "test.h"

#undef SOS_HAVE_SLOTS
#define SOS_HAVE_SLOTS 1
#include "core/updrun.c"        // with its variables, which a restart clears

#include "updimg_make.h"

uint8_t fake_flash[PICO_FLASH_SIZE_BYTES];
fake_pads_t fake_pads;
fake_qmi_t fake_qmi;
const char *const sos_version = "v9.9.9";

// --- flash, and what is allowed while it is away ---------------------------------------------------

static bool xip = true, holding;
static unsigned outside;                // writes to anything but the slots and what is beside them
static int erase_fails;                 // so many erases of `bad_sector` leave it wrong
static uint32_t bad_sector;

void flash_range_erase(uint32_t at, size_t n) {
    CHECK(at % FLASH_SECTOR_SIZE == 0 && n == FLASH_SECTOR_SIZE);
    outside += at < SLOT_A_OFFSET || at + n > UPDRUN_RECORD_OFFSET + FLASH_SECTOR_SIZE;
    memset(fake_flash + at, 0xff, n);
    if (at == bad_sector && erase_fails && erase_fails--)
        fake_flash[at + 99] = 0;
}
void flash_range_program(uint32_t at, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        fake_flash[at + i] &= p[i];
}
void __real_flash_range_program(uint32_t at, const uint8_t *p, size_t n) { flash_range_program(at, p, n); }

static bool core1_stops, twice;
void flashop_hold(bool on) { holding = on; }
bool flashop_holding(void) { return holding; }
bool flashop_run(flashop_store_t store, void (*fn)(void *), void *param) {
    CHECK(store == FLASHOP_UPDATE);
    if (!core1_stops)
        return false;
    fn(param);
    CHECK(xip);
    if (twice)                          // as when core 1 faults while it is let go again
        fn(param);
    return true;
}

// --- the boot ROM ----------------------------------------------------------------------------------

static slot_id_t running;
static bool pending;                    // the running image was started on trial
static enum { ROM_RIGHT, ROM_SECTOR_ERASED, ROM_REFUSES } rom;
static bool cleaned, connected, wdog_on;
static unsigned buys;

void xip_cache_clean_all(void) { cleaned = true; }
static void rom_connect(void) { CHECK(cleaned); connected = true; memset(&fake_pads, 0, sizeof(fake_pads)); }
static void rom_exit_xip(void) { CHECK(connected); xip = false; memset(&fake_qmi, 0, sizeof(fake_qmi)); }
void flash_start_xip(void) { xip = true; }
void wdog_rearm(void) { CHECK(xip); wdog_on = true; }

static uint32_t base(slot_id_t s) { return s == SLOT_B ? SLOT_B_OFFSET : SLOT_A_OFFSET; }
static uint8_t *flag_of(slot_id_t s) {
    uint32_t block = updimg_last_block(fake_flash + base(s), SLOT_SIZE);
    return block ? fake_flash + base(s) + block + UPDIMG_FLAG_IN : NULL;
}
static uint8_t flag(slot_id_t s) { const uint8_t *p = flag_of(s); return p ? *p : 0xff; }
static void set_flag(slot_id_t s, uint8_t to) { uint8_t *p = flag_of(s); CHECK(p); if (p) *p = to; }
static int rom_buy(uint8_t *buffer, uint32_t size) {
    CHECK(!xip && size == FLASH_SECTOR_SIZE && buffer);
    buys++;
    wdog_on = false;
    memset(buffer, 0xee, size);
    if (rom == ROM_REFUSES || !pending)
        return -4;
    uint32_t sector = (uint32_t)(flag_of(running) - fake_flash) / FLASH_SECTOR_SIZE * FLASH_SECTOR_SIZE;
    set_flag(running, flag(running) & 0x7f);
    if (rom == ROM_SECTOR_ERASED)
        memset(fake_flash + sector, 0xff, FLASH_SECTOR_SIZE);
    if (rom == ROM_RIGHT && running == SLOT_B)
        memset(fake_flash + SLOT_A_OFFSET, 0xff, FLASH_SECTOR_SIZE);
    pending = false;
    return 0;
}
void *rom_func_lookup(uint32_t code) {
    return code == ROM_FUNC_EXPLICIT_BUY ? (void *)rom_buy
         : code == ROM_FUNC_FLASH_EXIT_XIP ? (void *)rom_exit_xip : (void *)rom_connect;
}
static bool rom_silent;
bool rom_get_boot_info(boot_info_t *info) { info->tbyb_and_update_info = pending; return !rom_silent; }

// A normal start: slot A's image wins, and none on trial starts.
static slot_id_t rom_picks(void) {
    for (slot_id_t s = SLOT_A; s <= SLOT_B; s++)
        if (!(flag(s) & UPDIMG_FLAG))
            return s;
    return SLOT_NONE;
}

// --- the rest of the board ---------------------------------------------------------------------------

static uint64_t now_us;
static jmp_buf reset;
static sos_config_t cfg;
static bool joined, listening, readable;
static health_check_t checks[2] = {{.name = "a", .tier = HEALTH_BOOT},
                                   {.name = "b", .tier = HEALTH_BACKGROUND}};
static health_entry_t entries[2];
static unsigned after, allocations, fail_alloc;
static char logged[8192];
static uint32_t started_at;

uint64_t time_us_64(void) { return now_us; }
void loop_due(uint64_t at) { CHECK(at > now_us); }
slot_id_t slot_running(void) { return running; }
const uint8_t *slot_bytes(slot_id_t s) { return fake_flash + base(s); }
const sos_config_t *settings(void) { return &cfg; }
bool settings_readable(void) { return readable; }
static bool owner;
bool settings_has_owner_secret(void) { return owner; }
static setrec_status_t network;
static unsigned lost_id = SETREC_SYSTEM;    // unless `readable`
static unsigned untried;                // the record that couldn't be tried just now (0: none)
setrec_status_t settings_record(unsigned id, setrec_info_t *info) {
    CHECK(!info);
    return id == SETREC_NETWORK ? network : id == untried ? SETREC_UNTRIED
           : readable || id != lost_id ? SETREC_OK : SETREC_DAMAGED;
}
void settings_after_trial(void) { CHECK(!holding); after++; }
void hostkey_after_trial(void) { CHECK(!holding); after++; }
static bool own_network, beside, station;       // beside a joined one, which `station` says it is on
bool wifi_network(void) { return joined; }
bool wifi_up(void) { return beside ? station : joined; }
bool wifi_ap_on(void) { return own_network; }
bool wifi_ap_alone(void) { return own_network && !beside; }
bool sshd_running(void) { return listening; }
unsigned health_count(void) { return 2; }
const health_entry_t *health_entry(unsigned i) { return &entries[i]; }
const char *resetwhy_text(void) { return "watchdog timeout"; }
void wdog_reboot(void) { longjmp(reset, 1); }
void wdog_reboot_update(uint32_t at) { started_at = at; }
void *heap_alloc(heap_tag_t tag, size_t n) {
    (void)tag;
    return ++allocations == fail_alloc ? NULL : malloc(n);
}
void heap_release(heap_tag_t tag, void *p) { (void)tag; free(p); }
void log_msg(int pri, const char *fmt, ...) {
    (void)pri;
    size_t at = strlen(logged);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged + at, sizeof(logged) - at, fmt, ap);
    va_end(ap);
}

// A restart: into `slot`, or (SLOT_NONE) into what the ROM picks.
static void boot(slot_id_t slot) {
    running = slot ? slot : rom_picks();
    CHECK(running != SLOT_NONE);
    pending = flag_of(running) && (flag(running) & UPDIMG_FLAG);
    on_trial = damaged = holding = false;
    flag_at = 0;
    loop_from_us = try_again_us = 0;
    now_us = 7000000;
    logged[0] = '\0';
    after = allocations = fail_alloc = 0;
    updrun_boot();
}

static uint8_t image[2][32768];         // what the slots were given
static void fill(slot_id_t s, uint32_t at, bool trial) {
    make_image(at, 1, 2);
    img[200] = (uint8_t)s;
    memset(fake_flash + base(s), 0xff, SLOT_SIZE);
    memcpy(fake_flash + base(s), img, len);
    memset(image[s == SLOT_B], 0xff, sizeof(image[0]));
    memcpy(image[s == SLOT_B], img, len);
    if (trial)
        set_flag(s, flag(s) | UPDIMG_FLAG);
}

// `from` runs, and has installed an image into the other slot.
static void setup(slot_id_t from, uint32_t at) {
    slot_id_t to = from == SLOT_A ? SLOT_B : SLOT_A;
    memset(fake_flash, 0xff, sizeof(fake_flash));
    fill(from, 12000, false);
    fill(to, at, true);
    for (unsigned i = 0; i < 6; i++)
        fake_pads.io[i] = i + 1;
    fake_qmi.m[0].timing = 7, fake_qmi.m[0].rfmt = 8, fake_qmi.m[0].rcmd = 9;
    fake_qmi.atrans[2] = 10, fake_qmi.atrans[3] = 11;
    rom = ROM_RIGHT;
    core1_stops = readable = joined = listening = wdog_on = true;
    own_network = beside = false;
    cleaned = connected = false;
    buys = outside = 0;
    erase_fails = 0;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.wifi[0].ssid, "net");
    cfg.key_count = 1;
    owner = true;
    network = SETREC_OK;
    for (unsigned i = 0; i < 2; i++)
        entries[i] = (health_entry_t){.check = &checks[i], .result.status = HEALTH_PASS};
    boot(from);
    CHECK(!on_trial);
    started_at = 0;
    updrun_start(to, "v9.9.9");
    CHECK_EQ(started_at, base(to));
}

// The main loop, until `s` seconds after its start or a restart: true for that.
static bool loop_until(unsigned s) {
    if (setjmp(reset))
        return true;
    uint64_t start = 7000000;
    while (now_us <= start + s * 1000000ull) {
        updrun_poll();
        now_us += 500000;
    }
    return false;
}

static bool whole(slot_id_t s) { return !memcmp(fake_flash + base(s), image[s == SLOT_B], sizeof(image[0])); }
static updtrial_record_t rec(void) { updtrial_record_t r; updrun_record(&r); return r; }

static const uint32_t defs[] = {12000, 12288 - 8, 12288 - 4, 12288, 8192};
#define EACH(i, from) for (unsigned i = 0; i < 5; i++) for (slot_id_t from = SLOT_A; from <= SLOT_B; from++)
#define OTHER(s) ((s) == SLOT_A ? SLOT_B : SLOT_A)

TEST(kept_after_a_minute) {
    EACH(i, from) {
        slot_id_t to = OTHER(from);
        setup(from, defs[i]);
        boot(to);
        CHECK(on_trial && holding);
        CHECK_EQ(rec().outcome, UPDTRIAL_STARTED);
        CHECK(!loop_until(59));
        CHECK(on_trial && !buys && !after);
        CHECK(!loop_until(61));
        CHECK(!on_trial && !holding && buys == 1 && wdog_on);
        CHECK_EQ(after, 2);
        CHECK_EQ(rec().outcome, UPDTRIAL_KEPT);
        CHECK(whole(to));                                   // the flag clear, all else as it was
        CHECK_MEM(fake_flash + UPDRUN_FIRST_OFFSET, image[from == SLOT_B], 4096);
        CHECK(fake_pads.io[5] == 6 && fake_qmi.m[0].timing == 7 && fake_qmi.m[0].rcmd == 9);
#ifdef SOS_CODE_IN_FLASH
        CHECK(fake_qmi.atrans[2] == 10 && fake_qmi.atrans[3] == 11);
#endif
        CHECK(!loop_until(1000));
        CHECK_EQ(buys, 1);                                  // it would turn the watchdog off
        boot(SLOT_NONE);
        CHECK_EQ(running, to);
        CHECK(!on_trial && !strstr(logged, "undone"));
        CHECK_EQ(outside, 0);
    }
}

TEST(right_whatever_the_rom_does) {
    EACH(i, from)
        for (int how = ROM_SECTOR_ERASED; how <= ROM_REFUSES; how++) {
            slot_id_t to = OTHER(from);
            setup(from, defs[i]);
            boot(to);
            rom = how;
            CHECK(!loop_until(61));
            CHECK(!on_trial && whole(to) && wdog_on);
            boot(SLOT_NONE);
            CHECK_EQ(running, to);
        }
}

TEST(confirmed_twice) {
    EACH(i, from) {
        setup(from, defs[i]);
        boot(OTHER(from));
        twice = true;
        CHECK(!loop_until(61));
        twice = false;
        CHECK(!on_trial && whole(OTHER(from)) && wdog_on);
    }
}

TEST(a_sector_that_takes_more_than_one_repair) {
    for (int n = 1; n <= 4; n++) {
        setup(SLOT_A, 12000);
        boot(SLOT_B);
        rom = ROM_SECTOR_ERASED;
        bad_sector = SLOT_B_OFFSET + 8192;
        erase_fails = n;
        CHECK(!loop_until(1000));                           // never a restart into nothing
        CHECK_EQ(on_trial, n > 2);
        CHECK_EQ(whole(SLOT_B), n < 3);
        CHECK_EQ(updrun_no_restart() != NULL, n > 2);       // `reboot`, `update back`
        CHECK_EQ(buys, 1);
        CHECK(wdog_on);
        if (n > 2) {
            joined = false;                                 // not even then
            CHECK(!loop_until(2000));
        }
        CHECK_EQ(updrun_keep("again") != NULL, true);
        CHECK_EQ(buys, 1);
        erase_fails = 0;
    }
}

TEST(given_up_when_something_is_missing) {
    static const char *const missing[] = {"the configuration", "the health checks", "Wi-Fi",
                                          "the SSH server"};
    EACH(i, from)
        for (int w = 0; w < 4; w++) {
            setup(from, defs[i]);
            boot(OTHER(from));
            readable = w != 0;
            entries[0].result.status = w == 1 ? HEALTH_FAIL : HEALTH_PASS;
            entries[1].result.status = HEALTH_FAIL;         // not a boot check: doesn't count
            joined = w != 2;
            listening = w != 3;
            CHECK(!loop_until(299));
            CHECK(on_trial);
            const char *waits;
            CHECK(updrun_time_left_s(&waits) <= 2);
            CHECK(!strcmp(waits, missing[w]));
            CHECK(loop_until(301));
            CHECK(!buys && !after);
            boot(SLOT_NONE);
            CHECK_EQ(running, from);
            CHECK(whole(from) && !on_trial);
            CHECK(strstr(logged, "undone") && strstr(logged, missing[w]));
            CHECK(!strstr(logged, "watchdog"));
            boot(SLOT_NONE);
            CHECK(!strstr(logged, "undone"));               // said once
            CHECK_EQ(outside, 0);
        }
}

// A board with only a network of its own: that one counts, and it has to be up.
TEST(a_network_of_its_own) {
    for (int up = 0; up < 2; up++) {
        setup(SLOT_A, 12000);
        cfg.wifi[0].ssid[0] = '\0';
        own_network = true;
        boot(SLOT_B);
        joined = up;
        CHECK_EQ(loop_until(301), !up);
        CHECK_EQ(buys, up);
    }
}

// With both, it must join again if it was joined at the update, and only then.
TEST(a_network_of_its_own_beside_a_joined_one) {
    for (int was = 0; was < 2; was++)
        for (int is = 0; is < 2; is++) {
            setup(SLOT_A, 12000);
            own_network = beside = joined = true;       // its own is up all the time
            station = was;
            updrun_start(SLOT_B, "v9.9.9");
            boot(SLOT_B);
            station = is;
            CHECK_EQ(loop_until(301), was && !is);
            CHECK_EQ(buys, !(was && !is));
        }
}

// `wifi ap set join on` was saved, and counts from the restart on: the board wasn't joined.
TEST(joining_begins_with_the_update) {
    setup(SLOT_A, 12000);
    own_network = true;
    beside = station = joined = false;                                     // what wifi_up() says while it is alone
    updrun_start(SLOT_B, "v9.9.9");
    boot(SLOT_B);
    beside = joined = true;
    CHECK(!loop_until(301));
    CHECK_EQ(buys, 1);
}

// It comes up well, but as a board that was never set up: it can't read what is there.
TEST(an_image_that_lost_the_settings) {
    for (int w = 0; w < 3; w++) {
        setup(SLOT_A, 12000);
        boot(SLOT_B);
        owner = w != 0;
        if (w == 1)
            cfg.wifi[0].ssid[0] = '\0', joined = false;
        if (w == 2)
            cfg.key_count = 0, listening = false;
        CHECK(loop_until(301));
        CHECK_EQ(buys, 0);
        boot(SLOT_NONE);
        CHECK_EQ(running, SLOT_A);
    }
    setup(SLOT_A, 12000);                                   // never set up: nothing is missing
    memset(&cfg, 0, sizeof(cfg));
    owner = joined = listening = false;
    boot(SLOT_A);
    updrun_start(SLOT_B, "v9.9.9");
    boot(SLOT_B);
    CHECK(!loop_until(61));
    CHECK(!on_trial);
}

// The filter and the tunnel, that the image before could read: whatever is wrong with them now.
TEST(an_image_that_lost_the_network_record) {
    static const setrec_status_t gone[] = {SETREC_NEVER, SETREC_DAMAGED, SETREC_NEWER, SETREC_UNTRIED};
    for (unsigned i = 0; i < 4; i++) {
        setup(SLOT_A, 12000);
        boot(SLOT_A);
        updrun_start(SLOT_B, "v9.9.9");
        CHECK(rec().had & UPDTRIAL_HAD_NETWORK);
        boot(SLOT_B);
        network = gone[i];
        CHECK(loop_until(301));
        CHECK_EQ(buys, 0);
        CHECK(strstr(rec().reason, "the network settings"));
        // Without one before, or with one that was no use then either, nothing is missing.
        setup(SLOT_A, 12000);
        boot(SLOT_A);
        network = gone[i];
        updrun_start(SLOT_B, "v9.9.9");
        CHECK(!(rec().had & UPDTRIAL_HAD_NETWORK));
        boot(SLOT_B);
        CHECK(!loop_until(61));
        CHECK(!on_trial);
    }
}

TEST(not_kept_by_hand_without_the_settings) {
    for (int w = 0; w < 3; w++) {
        setup(SLOT_A, 12000);
        boot(SLOT_A);
        updrun_start(SLOT_B, "v9.9.9");
        boot(SLOT_B);
        owner = w != 0;
        readable = w != 1;
        network = w == 2 ? SETREC_NEWER : SETREC_OK;
        const char *why = updrun_keep("x");
        CHECK(why && strstr(why, "can't read the settings"));
        CHECK(on_trial && holding && !damaged);
        CHECK_EQ(buys, 0);
        owner = readable = true;                            // found after all
        network = SETREC_OK;
        CHECK(updrun_keep("x") == NULL);
    }
    // No Wi-Fi and no keys alone are for whoever is there to say.
    setup(SLOT_A, 12000);
    boot(SLOT_A);
    updrun_start(SLOT_B, "v9.9.9");
    boot(SLOT_B);
    memset(&cfg, 0, sizeof(cfg));
    joined = listening = false;
    CHECK(updrun_keep("x") == NULL);
    // Nothing that could be read before either: not refused.
    setup(SLOT_A, 12000);
    boot(SLOT_A);
    owner = readable = false;
    network = SETREC_DAMAGED;
    updrun_start(SLOT_B, "v9.9.9");
    boot(SLOT_B);
    CHECK(updrun_keep("x") == NULL);
}

// The system record was damaged before the update already: that alone stops neither way of keeping it.
TEST(settings_that_were_damaged_before) {
    for (int w = 0; w < 4; w++) {
        setup(SLOT_A, 12000);
        boot(SLOT_A);
        readable = false;
        updrun_start(SLOT_B, "v9.9.9");
        CHECK_EQ(rec().had & (UPDTRIAL_HAD_CONFIG | UPDTRIAL_HAD_UNREAD), UPDTRIAL_HAD_CONFIG | UPDTRIAL_HAD_UNREAD);
        boot(SLOT_B);
        if (w == 0)
            CHECK(updrun_keep("x") == NULL);
        readable = w == 2;                                  // this one can read them, say
        owner = w != 3;                                     // lost by this one
        CHECK_EQ(loop_until(301), w == 3);
        CHECK_EQ(buys, w != 3);
    }
    // Only not known at that moment: the new image must read them.
    for (untried = SETREC_IDENTITY; untried <= SETREC_SYSTEM; untried++) {
        setup(SLOT_A, 12000);
        boot(SLOT_A);
        readable = false;
        updrun_start(SLOT_B, "v9.9.9");
        CHECK(!(rec().had & UPDTRIAL_HAD_UNREAD));
    }
    // The identity lost: the system record, sealed under it, can't be tried.
    lost_id = SETREC_IDENTITY;
    untried = SETREC_SYSTEM;
    setup(SLOT_A, 12000);
    boot(SLOT_A);
    owner = readable = false;
    updrun_start(SLOT_B, "v9.9.9");
    CHECK(rec().had & UPDTRIAL_HAD_UNREAD);
    lost_id = SETREC_SYSTEM;
    untried = 0;
}

TEST(a_crash_goes_back) {
    EACH(i, from) {
        setup(from, defs[i]);
        boot(OTHER(from));
        CHECK(!loop_until(30));
        boot(SLOT_NONE);
        CHECK_EQ(running, from);
        CHECK(strstr(logged, "undone (last reset: watchdog timeout)"));
        CHECK(rec().reported && !strcmp(rec().reason, "watchdog timeout"));
    }
}

TEST(by_hand) {
    setup(SLOT_A, 12000);
    CHECK(updrun_keep("x") != NULL);                        // nothing on trial
    CHECK_EQ(buys, 0);
    boot(SLOT_B);
    joined = false;
    CHECK(updrun_keep("x") == NULL);
    CHECK(!on_trial && whole(SLOT_B));
    setup(SLOT_A, 12000);
    boot(SLOT_B);
    if (!setjmp(reset)) {
        updrun_give_up("asked for");
        CHECK(false);
    }
    boot(SLOT_NONE);
    CHECK_EQ(running, SLOT_A);
    CHECK(strstr(logged, "undone (asked for)"));
}

TEST(what_can_fail_before) {
    setup(SLOT_A, 12000);
    rom_silent = true;                                      // the flag alone says it too
    boot(SLOT_B);
    CHECK(on_trial && holding);
    rom_silent = false;
    for (unsigned n = 1; n <= 2; n++) {
        setup(SLOT_A, 12000);
        boot(SLOT_B);
        fail_alloc = n;
        CHECK(!loop_until(69));                             // tried again 10 s later
        CHECK(on_trial && !buys);
        CHECK(!loop_until(75));
        CHECK(!on_trial && buys == 1);
    }
    setup(SLOT_A, 12000);
    boot(SLOT_B);
    core1_stops = false;                                    // never: it goes back
    started_at = 0;
    updrun_start(SLOT_A, "x");                              // no record: not started
    CHECK_EQ(started_at, 0);
    CHECK(loop_until(302));
    CHECK_EQ(buys, 0);
    boot(SLOT_NONE);
    CHECK_EQ(running, SLOT_A);
}

TEST_MAIN(RUN(kept_after_a_minute); RUN(right_whatever_the_rom_does); RUN(confirmed_twice);
          RUN(a_sector_that_takes_more_than_one_repair); RUN(given_up_when_something_is_missing);
          RUN(a_network_of_its_own); RUN(a_network_of_its_own_beside_a_joined_one);
          RUN(joining_begins_with_the_update);
    RUN(an_image_that_lost_the_settings);
          RUN(an_image_that_lost_the_network_record); RUN(not_kept_by_hand_without_the_settings);
          RUN(settings_that_were_damaged_before); RUN(a_crash_goes_back); RUN(by_hand); RUN(what_can_fail_before);)
