// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SD library's vendor read (SOS's addition to lib/sdcard's sd_card_spi.c,
// lib/sdcard/SOS-CHANGES.md, for `sd health`), cut out of the sd_card_spi.c the firmware compiles
// (sd_vendor_fns.inc, made by tests/CMakeLists.txt) and run against a card model: CMD56 sent with
// the caller's argument only when its bit 0 (the read direction) is set, nothing at all sent for
// an argument with it clear, a good block, a card that answers illegal command, one that
// answers nothing, one that answers and sends no data, one whose data fails its CRC, and the
// card still working after each (a card that was left sending answers nothing until CMD12).

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "test.h"

// --- what the cut function uses, as the library declares it ------------------------------------

typedef enum {
    SD_BLOCK_DEVICE_ERROR_NONE = 0,
    SD_BLOCK_DEVICE_ERROR_UNSUPPORTED = 1 << 1,
    SD_BLOCK_DEVICE_ERROR_PARAMETER = 1 << 2,
    SD_BLOCK_DEVICE_ERROR_NO_RESPONSE = 1 << 7,
    SD_BLOCK_DEVICE_ERROR_CRC = 1 << 8,
    SD_BLOCK_DEVICE_ERROR_REFUSED = 1 << 14,
} block_dev_err_t;
typedef enum {
    CMD0_GO_IDLE_STATE = 0,
    CMD12_STOP_TRANSMISSION = 12,
    CMD17_READ_SINGLE_BLOCK = 17,
    CMD56_GEN_CMD = 56,
} cmdSupported;
enum { STA_NOINIT = 1, STA_NODISK = 2 };
typedef struct {
    bool ongoing_mlt_blk_wrt;
} sd_spi_if_state_t;
typedef struct {
    sd_spi_if_state_t state;
    void *spi;
} sd_spi_if_t;
typedef struct {
    sd_spi_if_t *spi_if_p;
    struct {
        unsigned m_Status;
    } state;
} sd_card_t;

// --- the card ------------------------------------------------------------------------------------

typedef enum {
    CARD_GOOD,          // R1 0x00 and a block
    CARD_ILLEGAL,       // R1 0x05: illegal command
    CARD_SILENT,        // no R1 at all
    CARD_NO_DATA,       // R1 0x00, then no start token
    CARD_BAD_CRC,       // R1 0x00, a block, a wrong CRC
    CARD_CMD_CRC,       // R1 0x09: the command's own CRC failed
} card_mode_t;

static struct {
    card_mode_t mode;
    bool sending;                       // left sending: answers nothing until CMD12
    unsigned acquires, releases;
    unsigned commands;                  // every command sent
    unsigned cmd56, cmd12, stops;
    uint32_t last_arg;
    uint8_t block[512];
    bool write_sent;                    // a CMD56 with bit 0 clear reached the card
    unsigned order[8];                  // the commands in the order sent
    block_dev_err_t stop_fails;         // what stopping an open write answers (0: it works)
    // A card that holds DO after the failed read, and what lets it go (0: nothing does).
    bool busy;
    enum { FREED_BY_NOTHING, FREED_BY_CMD12, FREED_BY_CLOCKS, FREED_BY_CMD0 } freed_by;
    unsigned cmd0, deselects, clocked;
} m;

static bool sd_wait_ready(sd_card_t *c, uint32_t timeout) {
    (void)c;
    (void)timeout;
    return !m.busy;
}
static void sd_spi_deselect(sd_card_t *c) {
    (void)c;
    m.deselects++;
}
static void sd_spi_select(sd_card_t *c) {
    (void)c;
}
static bool spi_transfer(void *spi, const uint8_t *tx, uint8_t *rx, size_t n) {
    (void)spi;
    (void)rx;
    CHECK_EQ(tx[0], 0xFF);                      // DI high
    m.clocked += n;
    if (m.busy && m.freed_by == FREED_BY_CLOCKS && m.deselects)
        m.busy = false;
    return true;
}

static void sd_acquire(sd_card_t *c) {
    (void)c;
    m.acquires++;
}
static void sd_release(sd_card_t *c) {
    (void)c;
    m.releases++;
}

static block_dev_err_t stop_wr_tran(sd_card_t *c) {
    m.stops++;
    c->spi_if_p->state.ongoing_mlt_blk_wrt = false;
    return m.stop_fails;
}

static block_dev_err_t sd_cmd(sd_card_t *c, const cmdSupported cmd, uint32_t arg, bool acmd,
                              uint32_t *resp) {
    (void)c;
    (void)acmd;
    if (m.commands < 8)
        m.order[m.commands] = (unsigned)cmd;
    m.commands++;
    uint32_t r1 = 0x00;
    block_dev_err_t err = SD_BLOCK_DEVICE_ERROR_NONE;
    if (cmd == CMD12_STOP_TRANSMISSION) {
        m.cmd12++;
        m.sending = false;
        if (m.freed_by == FREED_BY_CMD12)
            m.busy = false;
    } else if (cmd == CMD0_GO_IDLE_STATE) {
        m.cmd0++;
        m.sending = false;
        if (m.freed_by == FREED_BY_CMD0)
            m.busy = false;
    } else if (m.sending) {
        r1 = 0xFF;                      // a card still sending answers nothing
        err = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
    } else if (cmd == CMD56_GEN_CMD) {
        m.cmd56++;
        m.last_arg = arg;
        if (!(arg & 1u))
            m.write_sent = true;
        switch (m.mode) {
        case CARD_ILLEGAL:
            r1 = 0x05;
            err = SD_BLOCK_DEVICE_ERROR_UNSUPPORTED;
            break;
        case CARD_SILENT:
            r1 = 0xFF;
            err = SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;
            break;
        case CARD_CMD_CRC:
            r1 = 0x09;
            err = SD_BLOCK_DEVICE_ERROR_CRC;
            break;
        case CARD_NO_DATA:
        case CARD_BAD_CRC:
            m.sending = true;
            break;
        case CARD_GOOD:
            m.sending = true;
            break;
        }
    }
    if (resp)
        *resp = r1;
    return err;
}

static block_dev_err_t read_bytes(sd_card_t *c, uint8_t *buffer, uint32_t length) {
    (void)c;
    if (m.mode == CARD_NO_DATA)
        return SD_BLOCK_DEVICE_ERROR_NO_RESPONSE;   // no start token: the card is still sending
    memcpy(buffer, m.block, length);
    if (m.mode == CARD_BAD_CRC) {
        // The block came, with a wrong CRC: the card has finished sending.
        m.sending = false;
        return SD_BLOCK_DEVICE_ERROR_CRC;
    }
    m.sending = false;
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

#include "sd_vendor_fns.inc"

// --- the cases ---------------------------------------------------------------------------------

static sd_spi_if_t spi_if;
static sd_card_t sd = { .spi_if_p = &spi_if };

static void fresh(card_mode_t mode) {
    memset(&m, 0, sizeof m);
    memset(&spi_if, 0, sizeof spi_if);
    sd.state.m_Status = 0;
    m.mode = mode;
    for (unsigned i = 0; i < sizeof m.block; i++)
        m.block[i] = (uint8_t)(i * 7 + 3);
}

// Is the card usable: an ordinary command (CMD17's place) gets its answer.
static bool card_usable(void) {
    return sd_cmd(&sd, CMD17_READ_SINGLE_BLOCK, 0, false, NULL) == SD_BLOCK_DEVICE_ERROR_NONE;
}

TEST(an_argument_with_bit_0_clear_is_refused_and_nothing_is_sent) {
    static const uint32_t writes[] = {0x00000000u, 0x00000010u, 0x110005FAu, 0xFFFFFFFEu,
                                      0x53420000u, 0x00000020u};
    for (unsigned i = 0; i < sizeof writes / sizeof writes[0]; i++) {
        fresh(CARD_GOOD);
        uint8_t buf[512] = {0};
        uint32_t r1 = 0;
        CHECK_EQ(sd_read_vendor(&sd, writes[i], buf, &r1), SD_BLOCK_DEVICE_ERROR_REFUSED);
        CHECK_EQ(m.commands, 0);                // no command, so no CMD56 write
        CHECK(!m.write_sent);
        CHECK_EQ(m.acquires, 0);                // the bus not even taken
        CHECK_EQ(m.stops, 0);
        CHECK_EQ(r1, 0xFF);                     // no answer: the card wasn't asked
        CHECK_EQ(buf[0], 0);
    }
    // Even with a multi-block write open: not touched.
    fresh(CARD_GOOD);
    spi_if.state.ongoing_mlt_blk_wrt = true;
    uint8_t buf[512];
    CHECK_EQ(sd_read_vendor(&sd, 0x110005FAu, buf, NULL), SD_BLOCK_DEVICE_ERROR_REFUSED);
    CHECK(spi_if.state.ongoing_mlt_blk_wrt);
    CHECK_EQ(m.stops, 0);
    // And a NULL r1 is fine.
    fresh(CARD_GOOD);
    CHECK_EQ(sd_read_vendor(&sd, 0x0, buf, NULL), SD_BLOCK_DEVICE_ERROR_REFUSED);
}

TEST(a_good_block_is_read_with_the_callers_argument) {
    static const uint32_t reads[] = {0x00000001u, 0x110005FBu, 0x53420001u, 0xFFFFFFFFu};
    for (unsigned i = 0; i < sizeof reads / sizeof reads[0]; i++) {
        fresh(CARD_GOOD);
        uint8_t buf[512] = {0};
        uint32_t r1 = 0xAA;
        CHECK_EQ(sd_read_vendor(&sd, reads[i], buf, &r1), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(!memcmp(buf, m.block, 512));
        CHECK_EQ(r1, 0x00);
        CHECK_EQ(m.cmd56, 1);
        CHECK_EQ(m.last_arg, reads[i]);
        CHECK_EQ(m.commands, 1);                // CMD56 and nothing else
        CHECK_EQ(m.cmd12, 0);
        CHECK(!m.write_sent);
        CHECK_EQ(m.acquires, 1);
        CHECK_EQ(m.releases, 1);
        CHECK(card_usable());
    }
}

TEST(an_open_multi_block_write_ends_first) {
    fresh(CARD_GOOD);
    spi_if.state.ongoing_mlt_blk_wrt = true;
    uint8_t buf[512];
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(m.stops, 1);
    CHECK(!spi_if.state.ongoing_mlt_blk_wrt);
    CHECK_EQ(m.cmd56, 1);
}

// A stop of the open write that fails (here with a parameter error, as CMD13's R1 can say) is
// the card's, after something was sent: not the refusal, which sends nothing; the CMD56 isn't
// sent after it.
TEST(a_failed_stop_of_an_open_write_is_not_a_refusal) {
    fresh(CARD_GOOD);
    spi_if.state.ongoing_mlt_blk_wrt = true;
    m.stop_fails = SD_BLOCK_DEVICE_ERROR_PARAMETER;
    uint8_t buf[512];
    uint32_t r1 = 0;
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, &r1), SD_BLOCK_DEVICE_ERROR_PARAMETER);
    CHECK_EQ(m.stops, 1);
    CHECK_EQ(m.cmd56, 0);
    CHECK_EQ(m.acquires, m.releases);
}

TEST(a_card_that_isnt_up_is_refused_untouched) {
    fresh(CARD_GOOD);
    uint8_t buf[512];
    sd.state.m_Status = STA_NOINIT;
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_REFUSED);
    sd.state.m_Status = STA_NODISK;
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_REFUSED);
    CHECK_EQ(m.commands, 0);
    CHECK_EQ(m.acquires, 0);
}

TEST(a_card_that_answers_illegal_command_is_reported_and_left_as_it_was) {
    fresh(CARD_ILLEGAL);
    uint8_t buf[512];
    uint32_t r1 = 0;
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, &r1), SD_BLOCK_DEVICE_ERROR_UNSUPPORTED);
    CHECK_EQ(r1, 0x05);
    CHECK_EQ(m.commands, 1);                    // no data phase, so nothing to stop
    CHECK_EQ(m.cmd12, 0);
    CHECK_EQ(m.acquires, m.releases);
    CHECK(card_usable());
    fresh(CARD_GOOD);                           // and a card that has it works after one that hasn't
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, &r1), SD_BLOCK_DEVICE_ERROR_NONE);
}

TEST(a_card_that_answers_nothing_is_a_no_response) {
    fresh(CARD_SILENT);
    uint8_t buf[512];
    uint32_t r1 = 0;
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, &r1), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
    CHECK_EQ(r1, 0xFF);
    CHECK_EQ(m.cmd12, 0);
    CHECK_EQ(m.acquires, m.releases);
    CHECK(card_usable());
}

TEST(a_card_that_answers_and_sends_no_data_is_stopped_and_usable_after) {
    fresh(CARD_NO_DATA);
    uint8_t buf[512];
    uint32_t r1 = 0xAA;
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, &r1), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
    CHECK_EQ(r1, 0x00);                         // answered, so not "no answer"
    CHECK_EQ(m.cmd12, 1);                       // the card, left sending, is stopped
    CHECK(!m.sending);
    CHECK_EQ(m.acquires, m.releases);
    CHECK_EQ(m.order[0], CMD56_GEN_CMD);
    CHECK_EQ(m.order[1], CMD12_STOP_TRANSMISSION);
    CHECK(card_usable());
}

TEST(data_that_fails_its_crc_is_reported_and_the_card_usable_after) {
    fresh(CARD_BAD_CRC);
    uint8_t buf[512];
    uint32_t r1 = 0xAA;
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, &r1), SD_BLOCK_DEVICE_ERROR_CRC);
    CHECK_EQ(r1, 0x00);
    CHECK_EQ(m.cmd12, 1);
    CHECK_EQ(m.acquires, m.releases);
    CHECK(card_usable());
    // The command's own CRC error (R1 bit 3): a CRC error, with no data phase to stop.
    fresh(CARD_CMD_CRC);
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, &r1), SD_BLOCK_DEVICE_ERROR_CRC);
    CHECK_EQ(r1, 0x09);
    CHECK_EQ(m.cmd12, 0);
    CHECK(card_usable());
}

TEST(each_failure_leaves_the_next_read_working) {
    static const card_mode_t bad[] = {CARD_ILLEGAL, CARD_SILENT, CARD_NO_DATA, CARD_BAD_CRC,
                                      CARD_CMD_CRC};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        fresh(bad[i]);
        uint8_t buf[512];
        CHECK(sd_read_vendor(&sd, 1, buf, NULL) != SD_BLOCK_DEVICE_ERROR_NONE);
        m.mode = CARD_GOOD;                     // the same card, answering now
        memset(buf, 0, sizeof buf);
        CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(!memcmp(buf, m.block, 512));
        CHECK_EQ(m.acquires, m.releases);
    }
}

// A card that answered CMD56 and sent no data, and holds DO after CMD12: what it takes to let go.
static void wedge(int freed_by) {
    fresh(CARD_NO_DATA);
    m.busy = true;
    m.freed_by = freed_by;
}

TEST(a_card_that_lets_go_after_cmd12_is_not_reset) {
    wedge(FREED_BY_CMD12);
    uint8_t buf[512];
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
    CHECK_EQ(m.deselects, 0);                   // nothing beyond the stop
    CHECK_EQ(m.clocked, 0);
    CHECK_EQ(m.cmd0, 0);
    CHECK(!(sd.state.m_Status & STA_NOINIT));
    CHECK_EQ(m.acquires, m.releases);
}

TEST(a_card_that_holds_do_after_cmd12_is_taken_off_the_bus_with_clocks) {
    wedge(FREED_BY_CLOCKS);
    uint8_t buf[512];
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
    CHECK_EQ(m.cmd12, 1);
    CHECK_EQ(m.deselects, 1);
    CHECK(m.clocked >= 10);                     // 80 clocks or more, as at power-up
    CHECK(!m.busy);
    CHECK_EQ(m.cmd0, 0);                        // it let go: no reset
    CHECK(!(sd.state.m_Status & STA_NOINIT));
    CHECK_EQ(m.acquires, m.releases);
}

TEST(a_card_that_still_holds_do_is_reset_and_marked_not_initialized) {
    wedge(FREED_BY_CMD0);
    uint8_t buf[512];
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
    CHECK_EQ(m.cmd12, 1);
    CHECK_EQ(m.deselects, 1);
    CHECK_EQ(m.cmd0, 1);
    CHECK(!m.busy);
    CHECK(sd.state.m_Status & STA_NOINIT);      // the next mount runs the init
    CHECK_EQ(m.acquires, m.releases);
    // The same for data that fails its CRC.
    wedge(FREED_BY_CMD0);
    m.mode = CARD_BAD_CRC;
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_CRC);
    CHECK_EQ(m.cmd0, 1);
    CHECK(sd.state.m_Status & STA_NOINIT);
}

TEST(a_card_nothing_frees_is_still_reset_once_and_marked) {
    wedge(FREED_BY_NOTHING);
    uint8_t buf[512];
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
    CHECK_EQ(m.cmd0, 1);                        // no loop: a card that needs a reseat is left
    CHECK(sd.state.m_Status & STA_NOINIT);
    CHECK_EQ(m.acquires, m.releases);
}

TEST(a_card_that_gave_no_answer_or_said_illegal_is_not_touched_further) {
    fresh(CARD_ILLEGAL);
    m.busy = true;                              // would hold DO, but the command was refused
    uint8_t buf[512];
    CHECK_EQ(sd_read_vendor(&sd, 1, buf, NULL), SD_BLOCK_DEVICE_ERROR_UNSUPPORTED);
    CHECK_EQ(m.cmd12, 0);
    CHECK_EQ(m.cmd0, 0);
    CHECK_EQ(m.deselects, 0);
}

TEST_MAIN(
    RUN(an_argument_with_bit_0_clear_is_refused_and_nothing_is_sent);
    RUN(a_good_block_is_read_with_the_callers_argument);
    RUN(an_open_multi_block_write_ends_first);
    RUN(a_failed_stop_of_an_open_write_is_not_a_refusal);
    RUN(a_card_that_isnt_up_is_refused_untouched);
    RUN(a_card_that_answers_illegal_command_is_reported_and_left_as_it_was);
    RUN(a_card_that_answers_nothing_is_a_no_response);
    RUN(a_card_that_answers_and_sends_no_data_is_stopped_and_usable_after);
    RUN(data_that_fails_its_crc_is_reported_and_the_card_usable_after);
    RUN(each_failure_leaves_the_next_read_working);
    RUN(a_card_that_lets_go_after_cmd12_is_not_reset);
    RUN(a_card_that_holds_do_after_cmd12_is_taken_off_the_bus_with_clocks);
    RUN(a_card_that_still_holds_do_is_reset_and_marked_not_initialized);
    RUN(a_card_nothing_frees_is_still_reset_once_and_marked);
    RUN(a_card_that_gave_no_answer_or_said_illegal_is_not_touched_further);
)
