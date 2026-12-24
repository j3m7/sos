// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SD library's erase (SOS's addition to lib/sdcard's sd_card_spi.c, lib/sdcard/SOS-CHANGES.md,
// for `sd trim`), cut out of the sd_card_spi.c the firmware compiles (sd_erase_fns.inc, made by
// tests/CMakeLists.txt) and run against a card model: the SD Status's erase fields read from the
// bits the specification gives, the erase command class from the CSD, CMD32, CMD33 and CMD38 in
// order with block addresses, the wait for the card's busy line within the timeout the card's
// own figures give (or the fixed one), the heartbeat while waiting, CMD38's argument 1 only when
// the card says it takes it and the plain erase when it turns out not to.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "sd_erase.h"

#include "test.h"

// The weak hook is a plain function here: the cut code tests its address.
#pragma GCC diagnostic ignored "-Waddress"

// --- what the cut functions use, as the library declares it -----------------------------------

typedef enum {
    SD_BLOCK_DEVICE_ERROR_NONE = 0,
    SD_BLOCK_DEVICE_ERROR_UNSUPPORTED = 1 << 1,
    SD_BLOCK_DEVICE_ERROR_PARAMETER = 1 << 2,
    SD_BLOCK_DEVICE_ERROR_NO_RESPONSE = 1 << 7,
    SD_BLOCK_DEVICE_ERROR_ERASE = 1 << 9,
    SD_BLOCK_DEVICE_ERROR_ERASE_LATE = 1 << 11,
    SD_BLOCK_DEVICE_ERROR_ERASE_BUSY = 1 << 12,
    SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI = 1 << 13,
} block_dev_err_t;
typedef enum {
    CMD13_SEND_STATUS = 13,
    CMD32_ERASE_WR_BLK_START_ADDR = 32,
    CMD33_ERASE_WR_BLK_END_ADDR = 33,
    CMD38_ERASE = 38,
    ACMD13_SD_STATUS = 13,
} cmdSupported;
enum { STA_NOINIT = 1, STA_NODISK = 2 };
enum { SDCARD_V1 = 1, SDCARD_V2HC = 3 };
typedef struct {
    bool ongoing_mlt_blk_wrt;
} sd_spi_if_state_t;
typedef struct {
    sd_spi_if_state_t state;
} sd_spi_if_t;
typedef struct {
    sd_spi_if_t *spi_if_p;
    struct {
        unsigned m_Status;
        unsigned card_type;
        uint32_t sectors;
        uint8_t CSD[16];
    } state;
} sd_card_t;
#define DBG_PRINTF(...) ((void)0)

// --- the card ------------------------------------------------------------------------------------

#define SECTORS 100000u

static struct {
    uint32_t now_ms;                    // each byte clocked takes a millisecond
    uint32_t busy_ms;                   // how long CMD38 keeps the line low
    uint32_t busy_until;
    uint8_t ssr[64];
    bool ssr_fails;
    unsigned seq;                       // commands since the last CMD13 or start
    uint32_t start, end, arg;
    bool have_start, have_end;
    unsigned erases;
    uint32_t erase_args[8];
    unsigned commands;                  // every command sent, CMD13 and the rest
    bool status_bad;                    // CMD13 after an erase says "erase parameter"
    unsigned hooks;
    unsigned stops;
    block_dev_err_t cmd_error;          // answered to every command: 0 for none
} m;

static uint32_t millis(void) {
    return m.now_ms;
}

static void sd_acquire(sd_card_t *c) {
    (void)c;
}
static void sd_release(sd_card_t *c) {
    (void)c;
}

static block_dev_err_t stop_wr_tran(sd_card_t *c) {
    m.stops++;
    c->spi_if_p->state.ongoing_mlt_blk_wrt = false;
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t stop_open_write(sd_card_t *c) {
    return c->spi_if_p->state.ongoing_mlt_blk_wrt ? stop_wr_tran(c) : SD_BLOCK_DEVICE_ERROR_NONE;
}

void sd_erase_busy_hook(void) {
    m.hooks++;
}

static uint8_t sd_spi_write_read(sd_card_t *c, uint8_t v) {
    (void)c;
    (void)v;
    m.now_ms++;
    return m.now_ms >= m.busy_until ? 0xFF : 0x00;
}

static block_dev_err_t sd_cmd(sd_card_t *c, cmdSupported cmd, uint32_t arg, bool acmd,
                              uint32_t *resp) {
    (void)c;
    (void)resp;
    m.commands++;
    if (m.cmd_error)
        return m.cmd_error;
    if (cmd == CMD32_ERASE_WR_BLK_START_ADDR && !acmd) {
        m.start = arg;
        m.have_start = true;
        m.have_end = false;
    } else if (cmd == CMD33_ERASE_WR_BLK_END_ADDR && !acmd) {
        if (!m.have_start)
            return SD_BLOCK_DEVICE_ERROR_ERASE;
        m.end = arg;
        m.have_end = true;
    } else if (cmd == CMD38_ERASE && !acmd) {
        if (!m.have_start || !m.have_end)
            return SD_BLOCK_DEVICE_ERROR_ERASE;
        if (m.erases < 8)
            m.erase_args[m.erases] = arg;
        m.erases++;
        m.arg = arg;
        m.busy_until = m.now_ms + m.busy_ms;
        m.have_start = m.have_end = false;
    } else if (cmd == CMD13_SEND_STATUS && !acmd) {
        return m.status_bad ? SD_BLOCK_DEVICE_ERROR_ERASE : SD_BLOCK_DEVICE_ERROR_NONE;
    } else if (cmd == ACMD13_SD_STATUS && acmd) {
        return m.ssr_fails ? SD_BLOCK_DEVICE_ERROR_NO_RESPONSE : SD_BLOCK_DEVICE_ERROR_NONE;
    }
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t read_bytes(sd_card_t *c, uint8_t *buffer, uint32_t length) {
    (void)c;
    memcpy(buffer, m.ssr, length);
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

#include "sd_erase_fns.inc"

// --- the cases ---------------------------------------------------------------------------------

static sd_spi_if_t spi_if;
static sd_card_t sd = { .spi_if_p = &spi_if };

// Bits `hi` down to `lo` of the SD Status, set to v (bit 511 is the first byte's top bit).
static void set_bits(uint8_t *ssr, unsigned hi, unsigned lo, uint32_t v) {
    for (unsigned b = lo; b <= hi; b++) {
        uint8_t mask = (uint8_t)(1u << (b % 8));
        if ((v >> (b - lo)) & 1u)
            ssr[(511 - b) / 8] |= mask;
        else
            ssr[(511 - b) / 8] &= (uint8_t)~mask;
    }
}

static void fresh(void) {
    memset(&m, 0, sizeof m);
    memset(&spi_if, 0, sizeof spi_if);
    sd.state.m_Status = 0;
    sd.state.card_type = SDCARD_V2HC;
    sd.state.sectors = SECTORS;
    memset(sd.state.CSD, 0, sizeof sd.state.CSD);
    sd.state.CSD[4] = 0x5B;                 // CCC 0x5B5: classes 0, 2, 4, 5, 7, 8, 10
    sd.state.CSD[5] = 0x50;
    // AU 4 MB, 8 AUs per timeout, 3 s, offset 2 s.
    set_bits(m.ssr, 431, 428, 9);
    set_bits(m.ssr, 423, 408, 8);
    set_bits(m.ssr, 407, 402, 3);
    set_bits(m.ssr, 401, 400, 2);
}

TEST(the_sd_status_gives_the_cards_erase_figures) {
    fresh();
    sd_erase_info_t info;
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK(info.erase_class && info.ssr_ok);
    CHECK_EQ(info.au_sectors, 8192);
    CHECK_EQ(info.erase_size, 8);
    CHECK_EQ(info.erase_timeout, 3);
    CHECK_EQ(info.erase_offset, 2);
    // Another card: 16 KB AU, nothing given.
    memset(m.ssr, 0, sizeof m.ssr);
    set_bits(m.ssr, 431, 428, 1);
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK_EQ(info.au_sectors, 32);
    CHECK_EQ(info.erase_size, 0);
    // AU codes from the table's far end.
    set_bits(m.ssr, 431, 428, 0xF);
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK_EQ(info.au_sectors, 131072);
    set_bits(m.ssr, 431, 428, 0);
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK_EQ(info.au_sectors, 0);
}

TEST(a_card_without_the_erase_class_or_a_status_is_said_so) {
    fresh();
    sd_erase_info_t info;
    sd.state.CSD[5] = 0x10;                 // classes 0, 2, 4: no erase (class 5)
    sd.state.CSD[4] = 0x15;
    CHECK(!sd_erase_info_get(&sd, &info));
    CHECK(!info.erase_class);
    fresh();
    m.ssr_fails = true;
    CHECK(sd_erase_info_get(&sd, &info));   // the class is there; the figures aren't
    CHECK(info.erase_class && !info.ssr_ok);
    sd.state.m_Status = STA_NOINIT;
    CHECK(!sd_erase_info_get(&sd, &info));
}

TEST(an_erase_is_cmd32_cmd33_cmd38_with_block_addresses) {
    fresh();
    sd_erase_info_t info;
    CHECK(sd_erase_info_get(&sd, &info));
    m.busy_ms = 500;
    CHECK_EQ(sd_erase_blocks(&sd, 8192, 8192, &info, SD_ERASE_PLAIN),
             SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(m.start, 8192);
    CHECK_EQ(m.end, 8192 + 8192 - 1);
    CHECK_EQ(m.erases, 1);
    CHECK_EQ(m.erase_args[0], 0);
    CHECK(m.now_ms >= m.busy_until);        // it waited for the card
}

TEST(the_wait_is_the_cards_own_timing_twice_over) {
    fresh();
    sd_erase_info_t info;
    CHECK(sd_erase_info_get(&sd, &info));
    // 8192 sectors from an AU boundary: 2 AUs counted, one timeout unit: 2 + 3 = 5 s, twice, and
    // a second: 11 s.
    m.busy_ms = 10500;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_NONE);
    fresh();
    CHECK(sd_erase_info_get(&sd, &info));
    m.busy_ms = 12000;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_ERASE_LATE);
    // 32 MB: 9 AUs counted, two units: 2 + 6 = 8 s, 17 s.
    fresh();
    CHECK(sd_erase_info_get(&sd, &info));
    m.busy_ms = 16500;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 65536, &info, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_NONE);
}

TEST(a_card_that_gives_no_figures_gets_the_fixed_wait) {
    fresh();
    m.busy_ms = SD_ERASE_FALLBACK_MS - 1000;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_NONE);
    fresh();
    m.busy_ms = SD_ERASE_FALLBACK_MS + 1000;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_ERASE_LATE);
    sd_erase_info_t info = { .ssr_ok = true, .au_sectors = 8192 };   // a status with no timing
    fresh();
    m.busy_ms = SD_ERASE_FALLBACK_MS - 1000;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_NONE);
}

TEST(the_heartbeat_runs_while_the_card_is_busy) {
    fresh();
    m.busy_ms = 2000;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(m.hooks >= 15 && m.hooks <= 21);      // about every 100 ms
}

// DISCARD isn't supported through SPI (SD Physical Layer v6.00, 4.3.5.2): the SPI driver refuses
// the other kinds, even for a card that advertises them, before it sends a thing; a plain erase
// still works after.
TEST(the_spi_driver_refuses_discard_and_fule_and_sends_nothing) {
    fresh();
    set_bits(m.ssr, 313, 313, 1);               // DISCARD_SUPPORT
    set_bits(m.ssr, 312, 312, 1);               // FULE_SUPPORT
    sd_erase_info_t info;
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK(info.discard_support && info.fule_support);
    unsigned sent = m.commands;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_DISCARD),
             SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI);
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_FULE), SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI);
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, (sd_erase_kind_t)7), SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI);
    CHECK_EQ(m.commands, sent);                 // no command, so no CMD32/33/38
    CHECK_EQ(m.erases, 0);
    CHECK_EQ(m.stops, 0);
    CHECK_EQ(m.now_ms, 0);                      // not one byte clocked
    spi_if.state.ongoing_mlt_blk_wrt = true;    // not even an open write is touched
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_DISCARD),
             SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI);
    CHECK(spi_if.state.ongoing_mlt_blk_wrt);
    spi_if.state.ongoing_mlt_blk_wrt = false;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(m.erases, 1);
    CHECK_EQ(m.erase_args[0], 0);
}

TEST(the_sd_status_says_what_the_card_advertises) {
    fresh();
    sd_erase_info_t info;
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK(!info.discard_support && !info.fule_support);
    set_bits(m.ssr, 313, 313, 1);
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK(info.discard_support && !info.fule_support);
    set_bits(m.ssr, 313, 313, 0);
    set_bits(m.ssr, 312, 312, 1);
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK(!info.discard_support && info.fule_support);
    // The neighbouring bits aren't mistaken for them.
    memset(m.ssr, 0, sizeof m.ssr);
    set_bits(m.ssr, 314, 314, 1);
    set_bits(m.ssr, 311, 311, 1);
    CHECK(sd_erase_info_get(&sd, &info));
    CHECK(!info.discard_support && !info.fule_support);
}

// DO stays low past the card's own time: the erase isn't given up on at once (a card sent a
// command or reset in the middle of an erase may be corrupted): the wait goes on, then the card
// that finished is _LATE, and one that never does is _BUSY.
TEST(a_card_that_outlasts_its_time_gets_a_long_wait_and_is_then_called_stuck) {
    fresh();
    sd_erase_info_t info;
    CHECK(sd_erase_info_get(&sd, &info));
    m.busy_ms = 11000 + 60000;                  // past the 11 s the figures give, ready at 71 s
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_ERASE_LATE);
    CHECK(m.now_ms >= m.busy_until);            // it waited for the card
    CHECK(m.hooks > 500);                       // the heartbeat ran through it
    fresh();
    CHECK(sd_erase_info_get(&sd, &info));
    m.busy_ms = 4000000;                        // never, as far as the limit goes
    block_dev_err_t r = sd_erase_blocks(&sd, 0, 8192, &info, SD_ERASE_PLAIN);
    CHECK_EQ(r, SD_BLOCK_DEVICE_ERROR_ERASE_BUSY);
    CHECK(m.now_ms < 11000 + SD_ERASE_BUSY_LIMIT_MS + 5000);    // bounded
    CHECK(m.now_ms >= 11000 + SD_ERASE_BUSY_LIMIT_MS);
    CHECK(m.hooks > 5000);
    // ACMD13, CMD32, CMD33, CMD38 and nothing after: no CMD13, no stop, no reset.
    CHECK_EQ(m.commands, 4);
    CHECK_EQ(m.stops, 0);
}

TEST(a_status_that_says_the_erase_failed_is_an_error) {
    fresh();
    m.status_bad = true;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_ERASE);
    fresh();
    m.cmd_error = SD_BLOCK_DEVICE_ERROR_UNSUPPORTED;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_UNSUPPORTED);
}

TEST(ranges_outside_the_card_and_cards_that_cant_are_refused_untouched) {
    fresh();
    CHECK_EQ(sd_erase_blocks(&sd, 0, 0, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_PARAMETER);
    CHECK_EQ(sd_erase_blocks(&sd, SECTORS, 1, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_PARAMETER);
    CHECK_EQ(sd_erase_blocks(&sd, SECTORS - 1, 2, NULL, SD_ERASE_PLAIN),
             SD_BLOCK_DEVICE_ERROR_PARAMETER);
    CHECK_EQ(sd_erase_blocks(&sd, SECTORS - 1, 1, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(m.erases, 1);                  // the last sector's, the one
    sd.state.card_type = SDCARD_V1;         // byte addressing: refused
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_UNSUPPORTED);
    CHECK_EQ(m.erases, 1);
    sd.state.card_type = SDCARD_V2HC;
    sd.state.m_Status = STA_NOINIT;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_PARAMETER);
    CHECK_EQ(m.erases, 1);
}

TEST(an_open_multi_block_write_ends_first) {
    fresh();
    spi_if.state.ongoing_mlt_blk_wrt = true;
    CHECK_EQ(sd_erase_blocks(&sd, 0, 8192, NULL, SD_ERASE_PLAIN), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(m.stops, 1);
    CHECK(!spi_if.state.ongoing_mlt_blk_wrt);
}

TEST_MAIN(
    RUN(the_sd_status_gives_the_cards_erase_figures);
    RUN(a_card_without_the_erase_class_or_a_status_is_said_so);
    RUN(an_erase_is_cmd32_cmd33_cmd38_with_block_addresses);
    RUN(the_wait_is_the_cards_own_timing_twice_over);
    RUN(a_card_that_gives_no_figures_gets_the_fixed_wait);
    RUN(the_heartbeat_runs_while_the_card_is_busy);
    RUN(the_spi_driver_refuses_discard_and_fule_and_sends_nothing);
    RUN(the_sd_status_says_what_the_card_advertises);
    RUN(a_card_that_outlasts_its_time_gets_a_long_wait_and_is_then_called_stuck);
    RUN(a_status_that_says_the_erase_failed_is_an_error);
    RUN(ranges_outside_the_card_and_cards_that_cant_are_refused_untouched);
    RUN(an_open_multi_block_write_ends_first);
)
