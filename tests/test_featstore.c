// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/core/featstore.c with the real record, sealing and key derivation, and src/core/flashslot.c,
// over a flash in memory: two features in one record, owners, and every allocation failing.

#include <stdlib.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/memory.h>

#include "test.h"

#include "core/featstore.h"
#include "core/flashlayout.h"
#include "core/flashop.h"
#include "core/flashslot.h"
#include "core/health.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/random.h"
#include "core/settings.h"

// --- the board -----------------------------------------------------------------------------------

uint8_t fake_flash[PICO_FLASH_SIZE_BYTES];
uint8_t fake_slot[PICO_FLASH_SIZE_BYTES], fake_slot_nocache[PICO_FLASH_SIZE_BYTES];
// The firmware's end, here the start of flash: the image leaves room.
__asm__(".globl __flash_binary_end\n.set __flash_binary_end, fake_slot");

static unsigned erases, programs;
void flash_range_erase(uint32_t offset, size_t len) {
    CHECK(offset % FLASH_SECTOR_SIZE == 0 && len == FLASH_SECTOR_SIZE);
    CHECK(offset + len <= sizeof(fake_flash));
    memset(fake_flash + offset, 0xff, len);
    erases++;
}
void flash_range_program(uint32_t offset, const uint8_t *data, size_t len) {
    CHECK(len && offset % FLASH_PAGE_SIZE == 0 && len % FLASH_PAGE_SIZE == 0);
    CHECK(offset + len <= sizeof(fake_flash));
    for (size_t i = 0; i < len; i++)
        fake_flash[offset + i] &= data[i];              // programming only clears bits
    programs++;
}
static bool on_trial;
const char *settings_may_save(void) { return on_trial ? FLASHOP_HELD_TEXT : NULL; }
bool flashop_run(flashop_store_t store, void (*fn)(void *), void *param) {
    (void)store;
    fn(param);
    return true;
}

static sos_config_t cfg;
static bool owner;
const sos_config_t *settings(void) { return &cfg; }
bool settings_has_owner_secret(void) { return owner; }
static const char *held;
const char *health_gate(uint32_t gate) { (void)gate; return held; }
void log_msg(int pri, const char *fmt, ...) { (void)pri; (void)fmt; }
bool random_bytes(void *ctx, uint8_t *o, size_t len) {
    static uint8_t n;
    (void)ctx;
    memset(o, ++n, len);
    return true;
}

static bool root(void *ctx, uint8_t out[KEYPROV_ROOT_LEN]) {
    (void)ctx;
    memset(out, 0x5a, KEYPROV_ROOT_LEN);
    return true;
}
static const keyprov_backend_t backend = {root, NULL, NULL};

// wolfCrypt's memory: the allocation with this number fails (0: none does).
static unsigned fail_at, allocations;
static void *w_malloc(size_t n) { return ++allocations == fail_at ? NULL : malloc(n); }
static void w_free(void *p) { free(p); }
static void *w_realloc(void *p, size_t n) {
    return ++allocations == fail_at ? NULL : realloc(p, n);
}

static void setup(void) {
    memset(fake_flash, 0xff, sizeof(fake_flash));
    memset(fake_slot, 0xa5, sizeof(fake_slot));
    memset(fake_slot_nocache, 0xa5, sizeof(fake_slot_nocache));
    memset(&cfg, 0, sizeof(cfg));
    memset(cfg.owner_secret, 7, sizeof(cfg.owner_secret));
    owner = true;
    held = NULL;
    fail_at = 0;
    keyprov_test_reset();
    keyprov_init(&backend);
    featstore_init();
    keyprov_lock();
    CHECK_EQ(wolfSSL_SetAllocators(w_malloc, w_free, w_realloc), 0);
}

// --- two features --------------------------------------------------------------------------------

typedef struct { uint16_t tag; const char *value; } field_t;

static bool put(uint8_t *list, size_t *len, size_t cap, void *arg) {
    const field_t *f = arg;
    return featrec_put(list, len, cap, f->tag, f->value, strlen(f->value));
}
static const char *set(uint16_t tag, const char *value) {
    field_t f = {tag, value};
    return featstore_change(put, &f);
}
static char got[32];
static void get(const uint8_t *list, size_t len, void *arg) {
    size_t n;
    const uint8_t *v = featrec_get(list, len, *(const uint16_t *)arg, &n);
    snprintf(got, sizeof(got), "%.*s", v ? (int)n : 4, v ? (const char *)v : "none");
}
static bool lost;
static const char *value(uint16_t tag) {
    snprintf(got, sizeof(got), "unread");
    featstore_read(get, &tag, &lost);
    return got;
}
#define IS(tag, text) CHECK(!strcmp(value(tag), text))

TEST(each_keeps_the_others) {
    setup();
    IS(1, "none");
    CHECK(!set(1, "a key"));
    CHECK(!set(10, "web"));
    CHECK(!set(900, "from the future"));
    for (int i = 0; i < 5; i++) {
        CHECK(!set(10, i % 2 ? "on" : "off"));
        IS(1, "a key");
        IS(900, "from the future");
    }
    IS(10, "off");
    // The stores next to it: untouched.
    for (size_t i = 2 * FLASH_SECTOR_SIZE; i < sizeof(fake_flash); i++)
        if (fake_flash[i] != 0xff)
            CHECK(!"another store was written");
}

// Whichever allocation fails, a save changes its own field or nothing, and says which.
TEST(held_while_firmware_is_on_trial) {
    setup();
    CHECK(!set(1, "a key"));
    unsigned was = erases + programs;
    on_trial = true;
    CHECK(strstr(set(1, "another"), "update keep"));
    IS(1, "a key");
    CHECK_EQ(erases + programs, was);
    on_trial = false;
    CHECK(!set(1, "another"));
    IS(1, "another");
}

TEST(no_memory_loses_nothing) {
    setup();
    CHECK(!set(1, "a key"));
    CHECK(!set(10, "old"));
    allocations = 0;
    CHECK(!set(10, "old"));
    unsigned all = allocations;
    CHECK(all > 3);
    for (unsigned i = 1; i <= all; i++) {
        allocations = 0;
        fail_at = i;
        const char *err = set(10, "new");
        fail_at = 0;
        CHECK(err != NULL);
        IS(1, "a key");
        IS(10, "old");
    }
    allocations = 0;
    IS(1, "a key");
    all = allocations;
    for (unsigned i = 1; i <= all; i++) {
        allocations = 0;
        fail_at = i;
        IS(1, "unread");
        CHECK(!lost);                                   // it isn't: it can't be read now
        fail_at = 0;
    }
}

TEST(another_owner) {
    setup();
    CHECK(!set(1, "a key"));
    CHECK(!set(10, "web"));
    owner = false;                                      // after `config reset`, before a setup
    CHECK(strstr(set(10, "x"), "owner secret"));
    IS(1, "unread");
    CHECK(!lost);
    owner = true;
    IS(1, "a key");
    cfg.owner_secret[0] ^= 1;
    IS(1, "unread");
    CHECK(lost);
    CHECK(!set(10, "mine"));                            // starts a new record
    IS(1, "none");
    IS(10, "mine");
    cfg.owner_secret[0] ^= 1;
    IS(1, "unread");
}

// Whole pages are programmed from where they are, and flash can't be read meanwhile: a source in
// flash is refused through every window, up to its last byte, and nothing is erased.
TEST(source_in_flash) {
    setup();
    static uint8_t ram[FLASH_PAGE_SIZE];
    const uint32_t to = FLASHLAYOUT_FEATURES_OFFSET(0);
    uint8_t *const windows[] = {fake_flash, fake_slot, fake_slot_nocache};
    for (unsigned i = 0; i < 3; i++) {
        erases = programs = 0;
        CHECK(!flashslot_write(FLASHOP_FEATURES, to, windows[i], FLASH_PAGE_SIZE));
        CHECK(!flashslot_write(FLASHOP_FEATURES, to, windows[i] + sizeof(fake_flash) - FLASH_PAGE_SIZE,
                               FLASH_PAGE_SIZE));
        CHECK(flashlayout_in_flash((uintptr_t)windows[i] + sizeof(fake_flash) - 1));
        CHECK(!erases && !programs);
        CHECK(flashslot_write(FLASHOP_FEATURES, to, windows[i], 16));     // less than a page: copied to RAM first
        CHECK(erases == 1 && programs == 1);
    }
    CHECK(!flashlayout_in_flash((uintptr_t)ram));
    CHECK(flashslot_write(FLASHOP_FEATURES, to, ram, sizeof(ram)));
}

TEST(erased) {
    setup();
    CHECK(!set(1, "a key"));
    CHECK(!set(1, "another"));
    featstore_erase();
    for (size_t i = 0; i < sizeof(fake_flash); i++)
        if (fake_flash[i] != 0xff)
            CHECK(!"something was left");
    IS(1, "none");
    CHECK(!lost);
}

// A setting that is on or off, and the only one there is: off takes its field out.
TEST(the_only_field_taken_out) {
    static const uint16_t tags[] = {FEATREC_HTTPD_ON, FEATREC_CONSOLE_UART};
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
        setup();
        CHECK(!set(tags[i], "\x01"));
        IS(tags[i], "\x01");
        CHECK(!set(tags[i], ""));
        IS(tags[i], "none");
        CHECK(!lost);
        CHECK(!set(tags[i], "\x01"));           // and on again
        IS(tags[i], "\x01");
    }
}

TEST(refused) {
    setup();
    CHECK(!set(1, "a key"));
    held = "crypto";
    CHECK(strstr(set(1, "b"), "health check"));
    held = NULL;
    static char big[FEATREC_MAX + 1];
    memset(big, 'x', FEATREC_MAX);
    CHECK(strstr(set(10, big), "full"));
    IS(1, "a key");
}

// One slot damaged: the other is used, and the damaged one written next.
TEST(a_damaged_slot) {
    setup();
    CHECK(!set(1, "first"));
    CHECK(!set(1, "second"));
    fake_flash[FLASHLAYOUT_FEATURES_OFFSET(1) + 30] ^= 4;
    IS(1, "first");
    CHECK(!set(1, "third"));
    IS(1, "third");
    fake_flash[FLASHLAYOUT_FEATURES_OFFSET(1) + 30] ^= 4;
    IS(1, "first");
    fake_flash[FLASHLAYOUT_FEATURES_OFFSET(0) + 30] ^= 4;
    IS(1, "none");                                      // both
    CHECK(!set(1, "again"));
    IS(1, "again");
}

// --- flashslot.c, which the configuration is written through too -----------------------------------

TEST(sector_writes) {
    static uint8_t data[FLASH_SECTOR_SIZE + 1];
    static const size_t lens[] = {0, 1, 255, 256, 257, 4095, 4096};
    setup();
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7 + 1);
    for (unsigned k = 0; k < sizeof(lens) / sizeof(lens[0]); k++) {
        memset(fake_flash, 0, sizeof(fake_flash));
        erases = programs = 0;
        CHECK(flashslot_write(FLASHOP_FEATURES, FLASH_SECTOR_SIZE, lens[k] ? data : NULL, lens[k]));
        CHECK_EQ(erases, 1);
        CHECK_MEM(fake_flash + FLASH_SECTOR_SIZE, data, lens[k]);
        for (size_t i = lens[k]; i < FLASH_SECTOR_SIZE; i++)
            if (fake_flash[FLASH_SECTOR_SIZE + i] != 0xff)
                CHECK(!"the rest isn't erased");
        CHECK_EQ(fake_flash[FLASH_SECTOR_SIZE - 1] | fake_flash[2 * FLASH_SECTOR_SIZE], 0);
    }
    erases = 0;
    CHECK(!flashslot_write(FLASHOP_FEATURES, 0, data, sizeof(data)));
    CHECK(!flashslot_write(FLASHOP_FEATURES, 0, fake_flash + FLASH_SECTOR_SIZE, 256));    // a page read from flash
    CHECK_EQ(erases, 0);
}

TEST_MAIN(RUN(each_keeps_the_others); RUN(held_while_firmware_is_on_trial); RUN(no_memory_loses_nothing); RUN(another_owner);
          RUN(erased); RUN(the_only_field_taken_out); RUN(refused); RUN(source_in_flash); RUN(a_damaged_slot); RUN(sector_writes);)
