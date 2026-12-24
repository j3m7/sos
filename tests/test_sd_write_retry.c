// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The SD library's multi-block write and its retry (SOS's change to lib/sdcard's
// sd_card_spi.c, lib/sdcard/SOS-CHANGES.md): send_all_blocks(), in_sd_write_blocks() and
// sd_write_blocks(), cut out of the sd_card_spi.c the firmware compiles
// (sd_write_fns.inc, made by tests/CMakeLists.txt), run against a card model: 512-byte sectors,
// a CMD25 that counts the blocks the card kept (what ACMD22 answers), and one fault per run.
// The caller's buffer is exactly the request, so the sanitizers catch a read past it. Also
// pre_erase_send() (SOS's ACMD23 before a CMD25, for `sd bench`): sent only when the card's
// `pre_erase_blocks` is set, only before a CMD25 that begins a transfer, with the count (at most
// 23 bits), and a card that refuses it still gets the write.

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "sd_erase.h"
#include "test.h"

// --- what the cut functions use, as the library declares it ---------------------------------

typedef enum {
    SD_BLOCK_DEVICE_ERROR_NONE = 0,
    SD_BLOCK_DEVICE_ERROR_UNSUPPORTED = 1,
    SD_BLOCK_DEVICE_ERROR_PARAMETER = 2,
    SD_BLOCK_DEVICE_ERROR_WRITE = 1 << 10,
    SD_BLOCK_DEVICE_ERROR_NO_RESPONSE = 1 << 7,
} block_dev_err_t;
typedef struct {
    struct {
        bool ongoing_mlt_blk_wrt;
        uint32_t cont_sector_wrt;
        uint32_t n_wrt_blks_reqd;
        bool block_abandoned, block_refused;
        int lost_write;
    } state;
} sd_spi_if_t;
typedef struct {
    sd_spi_if_t *spi_if_p;
    struct {
        int m_Status;
        uint32_t sectors;
    } state;
    uint32_t pre_erase_blocks;
} sd_card_t;
#define STA_NOINIT 1
#define STA_NODISK 2
#define SPI_START_BLK_MUL_WRITE 0xFC
#define CMD24_WRITE_BLOCK 24
#define CMD25_WRITE_MULTIPLE_BLOCK 25
#define ACMD23_SET_WR_BLK_ERASE_COUNT 23
#define DBG_PRINTF(...) ((void)0)        // its arguments too (sd_get_drive_prefix())
#define TRACE_PRINTF(...) ((void)0)
#define myASSERT(x) CHECK(x)
static struct {
    unsigned sd_command_retries;
} sd_timeouts = {3};
static const uint32_t sd_block_size = 512;
// The write's time limit: tests/test_sd_recover.c runs the real one.
static void write_time_start(void) {}
static void write_time_end(void) {}
static bool write_late(void) {
    return false;
}
static void sd_acquire(sd_card_t *c) {
    (void)c;
}
static void sd_release(sd_card_t *c) {
    (void)c;
}

// --- the card -----------------------------------------------------------------------------

#define SECTORS 64
static uint8_t card[SECTORS][512];
static bool written[SECTORS];
static uint32_t tr_addr, tr_kept;       // the open CMD25: the next sector, the blocks kept
static int sent_total;                  // blocks sent in the run

enum {
    F_NONE,
    F_KEPT,         // the card keeps the block, the driver sees a failure (a lost response)
    F_REJECTED,     // the card doesn't keep it, and ACMD22 answers what it kept
    F_SHORT,        // the card doesn't keep it, and ACMD22 answers one fewer than it kept
    F_ANSWER,       // the card doesn't keep it, and ACMD22 answers `answer`
    F_NO_ANSWER,    // the card doesn't keep it, and ACMD22 fails
};
static int fault_at, fault;
static uint32_t answer;
static int acmd22;                      // what the next ACMD22 does: F_* or F_NONE (the truth)

// The commands sent, in order: ACMD23 as 23 with its flag, CMD25 as 25; ACMD23's arguments.
static int sent_cmds[32];
static unsigned n_sent;
static uint32_t acmd23_args[32];
static bool acmd23_refused;             // the card answers ACMD23 with "illegal command"

static block_dev_err_t sd_cmd(sd_card_t *c, int cmd, uint32_t arg, bool a, uint32_t *r) {
    (void)c;
    (void)r;
    if (a && cmd == ACMD23_SET_WR_BLK_ERASE_COUNT) {
        if (n_sent < 32) {
            acmd23_args[n_sent] = arg;
            sent_cmds[n_sent++] = 1000 + cmd;
        }
        return acmd23_refused ? SD_BLOCK_DEVICE_ERROR_UNSUPPORTED : SD_BLOCK_DEVICE_ERROR_NONE;
    }
    if (cmd == CMD25_WRITE_MULTIPLE_BLOCK) {
        if (n_sent < 32)
            sent_cmds[n_sent++] = cmd;
        tr_addr = arg;
        tr_kept = 0;
    }
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t stop_wr_tran(sd_card_t *c) {
    c->spi_if_p->state.ongoing_mlt_blk_wrt = false;
    c->spi_if_p->state.n_wrt_blks_reqd = 0;
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t stop_open_write(sd_card_t *c) {
    return c->spi_if_p->state.ongoing_mlt_blk_wrt ? stop_wr_tran(c) : SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t stop_failed_wr_tran(sd_card_t *c) {
    return stop_wr_tran(c);             // (tests/test_sd_recover.c runs the real one)
}

static block_dev_err_t get_num_wr_blocks(sd_card_t *c, uint32_t *n) {
    (void)c;
    int how = acmd22;
    acmd22 = F_NONE;
    if (how == F_NO_ANSWER)
        return SD_BLOCK_DEVICE_ERROR_WRITE;
    *n = how == F_SHORT ? tr_kept - 1 : how == F_ANSWER ? answer : tr_kept;
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t send_block(sd_card_t *c, const uint8_t *buffer, uint8_t token,
                                  uint32_t length) {
    (void)c;
    (void)token;
    int me = sent_total++;
    uint8_t data[512];
    memcpy(data, buffer, length);       // as the DMA reads the source
    if (sent_total > 200)
        return SD_BLOCK_DEVICE_ERROR_WRITE;     // a runaway retry: stop it here
    if (me == fault_at && fault != F_KEPT && fault != F_NONE) {
        acmd22 = fault;
        return SD_BLOCK_DEVICE_ERROR_WRITE;
    }
    if (tr_addr < SECTORS) {
        memcpy(card[tr_addr], data, sizeof(data));
        written[tr_addr] = true;
    }
    tr_addr++;
    tr_kept++;
    return me == fault_at && fault == F_KEPT ? SD_BLOCK_DEVICE_ERROR_WRITE
                                             : SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t write_block(sd_card_t *c, const uint8_t *b, uint32_t a) {
    (void)c;
    memcpy(card[a], b, 512);
    written[a] = true;
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

#include "sd_write_fns.inc"

// --- runs ---------------------------------------------------------------------------------

static sd_spi_if_t sif;
static sd_card_t sd = {&sif, {0, SECTORS}, 0};

static void fresh(int at, int kind) {
    memset(card, '.', sizeof(card));
    memset(written, 0, sizeof(written));
    memset(&sif, 0, sizeof(sif));
    sent_total = 0;
    n_sent = 0;
    acmd23_refused = false;
    sd.pre_erase_blocks = 0;
    fault_at = at;
    fault = kind;
    acmd22 = F_NONE;
}

// Write `n` blocks at `start`, block i filled with `fill` + i, from a buffer of exactly n blocks.
static block_dev_err_t put(uint32_t start, uint32_t n, char fill) {
    uint8_t *buf = malloc(n * 512);
    if (!buf)
        abort();
    for (uint32_t i = 0; i < n; i++)
        memset(buf + i * 512, fill + (char)i, 512);
    block_dev_err_t st = sd_write_blocks(&sd, buf, start, n);
    free(buf);
    return st;
}

// Sectors start..start+n-1 hold fill + i; sectors outside every run given were never written.
static bool holds(uint32_t start, uint32_t n, char fill) {
    bool ok = true;
    for (uint32_t i = 0; i < n; i++)
        ok = ok && card[start + i][0] == fill + (char)i && card[start + i][511] == fill + (char)i;
    return ok;
}

static bool written_only(uint32_t start, uint32_t end) {
    for (uint32_t s = 0; s < SECTORS; s++)
        if ((s < start || s >= end) && written[s])
            return false;
    return true;
}

TEST(a_write_without_faults) {
    fresh(-1, F_NONE);
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK(written_only(10, 18));
}

// The card rejects block 3 and says it kept 3: the retry sends blocks 3-7 from block 3.
TEST(a_rejected_block_is_sent_again) {
    fresh(3, F_REJECTED);
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK(written_only(10, 18));
    CHECK_EQ(sent_total, 8 + 1);
}

// The card kept block 3 though the driver saw it fail: the retry goes on from block 4, and
// block 7, the last, is written.
TEST(a_block_the_card_kept_is_not_sent_again) {
    fresh(3, F_KEPT);
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK(written_only(10, 18));
    CHECK_EQ(sent_total, 8);
}

// The same within a continued CMD25: the second call of two contiguous ones.
TEST(a_kept_block_in_a_continued_write) {
    fresh(8 + 3, F_KEPT);
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(sif.state.ongoing_mlt_blk_wrt);
    CHECK_EQ(put(18, 8, 'A'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK(holds(18, 8, 'A'));
    CHECK(written_only(10, 26));
}

// A rejected block in the second call: the retry starts a new CMD25 at that block.
TEST(a_rejected_block_in_a_continued_write) {
    fresh(8 + 5, F_REJECTED);
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(put(18, 8, 'A'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK(holds(18, 8, 'A'));
    CHECK(written_only(10, 26));
}

// The card says it kept fewer than the driver saw accepted: the write fails, nothing past the
// request is sent or written.
TEST(a_count_below_what_was_accepted_fails_the_write) {
    fresh(3, F_SHORT);
    CHECK(put(10, 8, 'a') != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(written_only(10, 18));
    CHECK(sent_total <= 8);
}

// A count far past the request (here 0xFFFFFF00): the write fails, nothing past the request is
// sent or written.
TEST(a_count_past_the_request_fails_the_write) {
    fresh(3, F_ANSWER);
    answer = 0xFFFFFF00u;
    CHECK(put(10, 8, 'a') != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(written_only(10, 18));
    CHECK(sent_total <= 8);
    fresh(3, F_ANSWER);
    answer = 9;                                 // one more than requested
    CHECK(put(10, 8, 'a') != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(written_only(10, 18));
    CHECK(sent_total <= 8);
}

// No count from the card: the retry goes on from where the driver stopped.
TEST(no_count_retries_from_the_failed_block) {
    fresh(3, F_NO_ANSWER);
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK(written_only(10, 18));
}

// The card kept every block, the last one seen failing: nothing is left to send, and the
// write reports the failure it saw (as upstream's change does); the data is all there.
TEST(the_last_block_kept_but_seen_failing) {
    fresh(7, F_KEPT);
    CHECK(put(10, 8, 'a') != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK(written_only(10, 18));
    CHECK_EQ(sent_total, 8);
}

// The card's last sector is written, alone or at the end of a run; past it is refused
// (lib/sdcard/SOS-CHANGES.md: the end check was off by one).
TEST(the_last_sector_is_written) {
    fresh(-1, F_NONE);
    CHECK_EQ(put(SECTORS - 1, 1, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(SECTORS - 1, 1, 'a'));
    fresh(-1, F_NONE);
    CHECK_EQ(put(SECTORS - 8, 8, 'b'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(SECTORS - 8, 8, 'b'));
    CHECK(written_only(SECTORS - 8, SECTORS));
    fresh(-1, F_NONE);
    CHECK_EQ(put(SECTORS - 1, 2, 'c'), SD_BLOCK_DEVICE_ERROR_PARAMETER);
    CHECK_EQ(put(SECTORS, 1, 'c'), SD_BLOCK_DEVICE_ERROR_PARAMETER);
    CHECK(written_only(0, 0));
}

static unsigned acmd23_sent(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < n_sent; i++)
        n += sent_cmds[i] == 1000 + ACMD23_SET_WR_BLK_ERASE_COUNT;
    return n;
}

TEST(acmd23_is_never_sent_without_the_flag) {
    fresh(-1, F_NONE);
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(put(30, 8, 'b'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(put(5, 1, 'c'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(acmd23_sent(), 0);
    CHECK_EQ(n_sent, 2);                        // the two CMD25s, and nothing else
}

TEST(acmd23_comes_right_before_the_cmd25_that_begins_a_transfer_with_the_count) {
    fresh(-1, F_NONE);
    sd.pre_erase_blocks = 8;
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK_EQ(n_sent, 2);
    CHECK_EQ(sent_cmds[0], 1000 + ACMD23_SET_WR_BLK_ERASE_COUNT);
    CHECK_EQ(acmd23_args[0], 8);
    CHECK_EQ(sent_cmds[1], CMD25_WRITE_MULTIPLE_BLOCK);
    // A write that goes on in the open CMD25 sends nothing; one elsewhere begins a new transfer
    // and says it again.
    sd.pre_erase_blocks = 16;
    CHECK_EQ(put(18, 8, 'A'), SD_BLOCK_DEVICE_ERROR_NONE);      // contiguous: continued
    CHECK_EQ(n_sent, 2);
    CHECK_EQ(put(40, 8, 'b'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(n_sent, 4);
    CHECK_EQ(acmd23_args[2], 16);
    CHECK_EQ(sent_cmds[3], CMD25_WRITE_MULTIPLE_BLOCK);
    CHECK(holds(10, 8, 'a') && holds(18, 8, 'A') && holds(40, 8, 'b'));
}

TEST(a_single_block_write_is_not_preceded_by_acmd23) {
    fresh(-1, F_NONE);
    sd.pre_erase_blocks = 8;
    CHECK_EQ(put(10, 1, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(n_sent, 0);
    CHECK(holds(10, 1, 'a'));
}

// A block rejected part way: the retry begins a new CMD25 at the rest, and ACMD23 names the
// blocks still to come, not the original count.
TEST(acmd23_after_a_retry_counts_the_blocks_still_to_come) {
    fresh(3, F_REJECTED);                       // the card keeps 3 of the 8, the retry sends 5
    sd.pre_erase_blocks = 8;
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK_EQ(n_sent, 4);
    CHECK_EQ(sent_cmds[0], 1000 + ACMD23_SET_WR_BLK_ERASE_COUNT);
    CHECK_EQ(acmd23_args[0], 8);
    CHECK_EQ(sent_cmds[1], CMD25_WRITE_MULTIPLE_BLOCK);
    CHECK_EQ(sent_cmds[2], 1000 + ACMD23_SET_WR_BLK_ERASE_COUNT);
    CHECK_EQ(acmd23_args[2], 5);
    CHECK_EQ(sent_cmds[3], CMD25_WRITE_MULTIPLE_BLOCK);
    // A hint for a longer stream (100 blocks): 100, then 97.
    fresh(3, F_REJECTED);
    sd.pre_erase_blocks = 100;
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(acmd23_args[0], 100);
    CHECK_EQ(acmd23_args[2], 97);
    // A hint the first try already used up (4 blocks, 5 to go): the retry says nothing.
    fresh(3, F_REJECTED);
    sd.pre_erase_blocks = 3;
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(acmd23_sent(), 1);
    CHECK(holds(10, 8, 'a'));
}

TEST(the_count_is_at_most_23_bits_and_a_refusing_card_still_gets_the_write) {
    fresh(-1, F_NONE);
    sd.pre_erase_blocks = 0xFFFFFFFFu;
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(acmd23_args[0], SD_PRE_ERASE_MAX);
    CHECK_EQ(SD_PRE_ERASE_MAX, 0x7FFFFF);
    fresh(-1, F_NONE);
    sd.pre_erase_blocks = 8;
    acmd23_refused = true;
    CHECK_EQ(put(10, 8, 'a'), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(10, 8, 'a'));
    CHECK_EQ(acmd23_sent(), 1);
    CHECK_EQ(sent_cmds[1], CMD25_WRITE_MULTIPLE_BLOCK);
}

TEST_MAIN(
    RUN(a_write_without_faults);
    RUN(a_rejected_block_is_sent_again);
    RUN(a_block_the_card_kept_is_not_sent_again);
    RUN(a_kept_block_in_a_continued_write);
    RUN(a_rejected_block_in_a_continued_write);
    RUN(a_count_below_what_was_accepted_fails_the_write);
    RUN(a_count_past_the_request_fails_the_write);
    RUN(no_count_retries_from_the_failed_block);
    RUN(the_last_block_kept_but_seen_failing);
    RUN(the_last_sector_is_written);
    RUN(acmd23_is_never_sent_without_the_flag);
    RUN(acmd23_comes_right_before_the_cmd25_that_begins_a_transfer_with_the_count);
    RUN(a_single_block_write_is_not_preceded_by_acmd23);
    RUN(acmd23_after_a_retry_counts_the_blocks_still_to_come);
    RUN(the_count_is_at_most_23_bits_and_a_refusing_card_still_gets_the_write);
)
