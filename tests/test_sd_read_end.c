// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SD library's read entry, sd_read_blocks() (SOS's change to lib/sdcard's sd_card_spi.c,
// lib/sdcard/SOS-CHANGES.md, #1293), cut out of the sd_card_spi.c the firmware compiles
// (sd_read_fns.inc, made by tests/CMakeLists.txt), run against a card modelled on dev-3's SDU1:
// a multi-block read that takes in the last sector gets its data, but the stop answers
// "parameter error"; after that, reads near the end get no data until the card is started again.

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "test.h"

// --- what the cut function uses, as the library declares it -----------------------------------

typedef enum {
    SD_BLOCK_DEVICE_ERROR_NONE = 0,
    SD_BLOCK_DEVICE_ERROR_PARAMETER = 1 << 2,
    SD_BLOCK_DEVICE_ERROR_NO_RESPONSE = 1 << 7,
} block_dev_err_t;
typedef struct {
    struct {
        bool ongoing_mlt_blk_wrt;
    } state;
} sd_spi_if_t;
enum { STA_NOINIT = 1, STA_NODISK = 2 };
typedef struct {
    struct {
        unsigned m_Status;
        uint32_t sectors;
    } state;
    sd_spi_if_t *spi_if_p;
} sd_card_t;
typedef enum { CMD12_STOP_TRANSMISSION = 12 } cmdSupported;
#define TRACE_PRINTF(...) ((void)0)
static struct {
    unsigned sd_command_retries;
} sd_timeouts = {3};
static const uint32_t sd_block_size = 512;
static void sd_acquire(sd_card_t *c) {
    (void)c;
}
static void sd_release(sd_card_t *c) {
    (void)c;
}
static block_dev_err_t stop_open_write(sd_card_t *c) {  // none is open here (test_sd_recover.c)
    (void)c;
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

// --- the card ------------------------------------------------------------------------------------

#define SECTORS 1000
#define NEAR_END 64                     // reads this close to the end fail once it is wedged

static struct {
    bool wedged;
    unsigned reads, multi_with_last;
} card;

static block_dev_err_t sd_cmd(sd_card_t *c, cmdSupported cmd, uint32_t arg, bool acmd,
                              uint32_t *resp) {
    (void)c, (void)cmd, (void)arg, (void)acmd, (void)resp;
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

// Fills each block with its sector number's low byte.
static block_dev_err_t in_sd_read_blocks(sd_card_t *c, uint8_t *buf, uint32_t at, uint32_t n) {
    card.reads++;
    if (!n || at + n > c->state.sectors)
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;
    if (card.wedged && at + n + NEAR_END > c->state.sectors)
        return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    for (uint32_t i = 0; i < n; i++)
        memset(buf + i * 512, (uint8_t)(at + i), 512);
    if (n > 1 && at + n == c->state.sectors) {
        card.multi_with_last++;
        card.wedged = true;             // the data came, but the stop says "parameter error"
        return SD_BLOCK_DEVICE_ERROR_PARAMETER;
    }
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

#include "sd_read_fns.inc"

static sd_spi_if_t spi_if;              // no write open
static sd_card_t sd = {{0, SECTORS}, &spi_if};
static uint8_t buf[64 * 512];

static bool holds(uint32_t at, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (buf[i * 512] != (uint8_t)(at + i) || buf[i * 512 + 511] != (uint8_t)(at + i))
            return false;
    return true;
}

static void fresh(void) {
    memset(&card, 0, sizeof(card));
    memset(buf, 0xee, sizeof(buf));
}

TEST(a_read_that_ends_at_the_last_sector) {
    fresh();
    CHECK_EQ(sd_read_blocks(&sd, buf, SECTORS - 64, 64), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(SECTORS - 64, 64));
    CHECK_EQ(card.multi_with_last, 0u);
    CHECK_EQ(card.reads, 2u);               // 63, then the last alone
    CHECK(!card.wedged);
    CHECK_EQ(sd_read_blocks(&sd, buf, SECTORS - 2, 2), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(SECTORS - 2, 2));
    CHECK_EQ(sd_read_blocks(&sd, buf, SECTORS - 1, 1), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(SECTORS - 1, 1));
    CHECK(!card.wedged);
}

TEST(other_reads_are_one_read) {
    fresh();
    CHECK_EQ(sd_read_blocks(&sd, buf, 0, 64), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(0, 64));
    CHECK_EQ(sd_read_blocks(&sd, buf, SECTORS - 65, 64), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(SECTORS - 65, 64));
    CHECK_EQ(card.reads, 2u);
}

TEST(past_the_end_is_still_refused) {
    fresh();
    CHECK(sd_read_blocks(&sd, buf, SECTORS - 1, 2) != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(sd_read_blocks(&sd, buf, SECTORS, 1) != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(!card.wedged);
}

TEST_MAIN(
    RUN(a_read_that_ends_at_the_last_sector);
    RUN(other_reads_are_one_read);
    RUN(past_the_end_is_still_refused);
)
