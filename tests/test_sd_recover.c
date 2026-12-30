// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// What the SD driver does after a block of a write is abandoned part way (#1118: the DMA didn't
// complete, and the card stayed deaf until its power was cut). The library's sd_card_spi.c and
// sd_spi.c are compiled whole, as the firmware has them, against a card at the other end of the
// SPI: every byte the driver clocks goes to card_byte(), which answers as the SD specification's
// SPI mode does.
//
// The card's part that matters here is what it does inside a write (CMD24, CMD25). After the
// command it waits for a token; after a start token it takes the next 514 bytes as the block and
// its CRC16, whatever they are: commands sent then are data. Between the blocks of a CMD25 it
// takes a start token, a Stop Tran token or CMD12. That it ignores every other command there, CMD0
// too, and that it stays there with its chip select high, are assumptions: the worst case, and
// what the card in #1118 looked like. Cards differ in what ends a CMD25 after a refused block, so
// the runs are made with a card that takes both ways, one that takes only the token and one that
// takes only CMD12.
//
// And what it does after a read that went wrong: a card in a multi-block read (CMD18) sends block
// after block until it gets a CMD12 with a good CRC7, and passes over everything else. A block's
// DMA here runs from its start until it is waited for: a byte the driver sends meanwhile gets in
// among the transfer's own, as in the SPI's FIFO.

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "test.h"

#include "sd_card.h"
#include "crc.h"
#include "sd_spi.h"

DSTATUS sd_card_spi_init(sd_card_t *sd_card_p);

// --- the card --------------------------------------------------------------------------------------

#define SECTORS 65536u
#define HELD 64u                        // sectors kept, from HELD_AT
#define HELD_AT 100u

enum { IDLE_CMD, AWAIT_TOKEN, IN_BLOCK };
enum { ENDS_BOTH, ENDS_TOKEN, ENDS_CMD12 };

static struct {
    int ends;                           // what ends a CMD25: ENDS_*
    bool deaf;                          // answers nothing at all
    int state;
    bool multi, crc_on, idle, app;
    uint32_t addr, kept;
    uint8_t frame[6], block[514];
    unsigned nframe, nblock;
    uint8_t out[1000];
    unsigned nout, at;
    uint32_t busy;                      // bytes of busy still to give
    uint32_t polled;                    // bytes of busy given in a row
    uint32_t refuse_busy;               // busy after every refused block
    uint32_t accept_busy;               // busy after block accept_busy_at of the run
    int accept_busy_at;
    uint32_t each_busy;                 // busy after every other accepted block (0: 6 bytes)
    uint8_t stop_status;                // R2's second byte once an open CMD25 is stopped
    uint8_t status;                     // what CMD13 says next: cleared when read
    uint32_t stop_busy;                 // busy after a stop token (0: 5 bytes)
    uint8_t data[HELD][512];
    bool written[HELD];
    unsigned refused, accepted, cmd12s, cmd0s;
    int refuse_at;                      // refuse this block of the run (-1: none)
    unsigned refuse_every;              // and every one of this many (0: none)
    unsigned blocks;                    // blocks the card has seen the end of
    // After a block's DMA is cut: the bytes of 0xFF up to the next byte that isn't one.
    bool counting_ones;
    unsigned ones;
} c;

// A read: the blocks the card sends for CMD17 and CMD18, and what goes wrong with them.
static struct {
    bool on, multi, last;               // last: the block that is on its way ends it
    uint32_t gap, wait;                 // bytes of 0xFF before a block, and still to come of them
    uint32_t late;                      // the same before the next CSD or SD Status, once
    unsigned block;                     // blocks sent, all reads together
    unsigned bad_at, bad_n;             // of them, blocks bad_at and so on, bad_n of them, have
    int bad_byte;                       // a bit turned in this byte (-1: the token)
    uint8_t token;                      // or this sent in place of the block, and nothing after it
    unsigned deaf_stops;                // CMD12s that get to the card spoiled
    unsigned c17, c18, passed;          // commands taken, commands passed over
    uint8_t misread;                    // what the next one's answer arrives as (0: as it is)
} rd;

static bool cs = true;
static uint64_t now_us;
static uint32_t byte_us;

static void say(const uint8_t *p, unsigned n) {
    if (c.at == c.nout)
        c.at = c.nout = 0;
    memcpy(c.out + c.nout, p, n);
    c.nout += n;
}
static void say1(uint8_t b) {
    say(&b, 1);
}
static void say_block(const uint8_t *p, unsigned n) {
    say1(0xFF);
    say1(0xFE);
    say(p, n);
    uint16_t crc = crc16(p, (int)n);
    say1((uint8_t)(crc >> 8));
    say1((uint8_t)crc);
}

static void next_block(void) {
    CHECK(c.addr >= HELD_AT);
    uint8_t b[1 + 514];
    b[0] = 0xFE;
    memcpy(b + 1, c.data[(c.addr - HELD_AT) % HELD], 512); // (what comes later doesn't matter)
    uint16_t crc = crc16(b + 1, 512);
    b[513] = (uint8_t)(crc >> 8);
    b[514] = (uint8_t)crc;
    c.addr++;
    const bool bad = rd.block >= rd.bad_at && rd.block < rd.bad_at + rd.bad_n;
    rd.block++;
    rd.wait = rd.gap;
    if (bad && rd.token) {
        say1(rd.token);
        c.addr = 0;                     // nothing more until the stop
    } else {
        if (bad)
            b[1 + rd.bad_byte] ^= 0x10;
        say(b, sizeof(b));
    }
    rd.last = !rd.multi;
}
static void send_from(uint32_t sector, bool multi, uint32_t gap) {
    c.addr = sector;
    rd.multi = multi;
    rd.wait = gap;
    rd.last = false;
    rd.on = true;
}

static void command(void) {
    unsigned cmd = c.frame[0] & 0x3F;
    uint32_t arg = (uint32_t)c.frame[1] << 24 | (uint32_t)c.frame[2] << 16 |
                   (uint32_t)c.frame[3] << 8 | c.frame[4];
    bool app = c.app;
    c.app = false;
    if (c.state == AWAIT_TOKEN) {
        if (cmd != 12 || !c.multi || c.ends == ENDS_TOKEN)
            return;
        c.cmd12s++;
        c.state = IDLE_CMD;
        say((const uint8_t[]){0xFF, 0xFF, 0x00}, 3);    // the stuff byte, then R1b
        c.busy = 4;
        return;
    }
    const bool spoiled = cmd == 12 && rd.deaf_stops && rd.deaf_stops--;
    if (rd.on) {
        if (cmd != 12 || spoiled || c.frame[5] != (uint8_t)(crc7(c.frame, 5) << 1 | 1)) {
            rd.passed++;
            return;
        }
        rd.on = false;
        c.at = c.nout = 0;
        say((const uint8_t[]){0xFF, 0xFF, 0x00}, 3);    // the stuff byte, then R1b
        c.busy = 4;
        return;
    }
    say1(0xFF);
    uint8_t r1 = c.idle ? 1 : 0;
    if (rd.misread && (cmd == 17 || cmd == 18)) {
        r1 = rd.misread;
        rd.misread = 0;
    }
    uint8_t reg[16] = {0};
    switch (cmd) {
    case 0:
        c.cmd0s++;
        c.idle = true;
        c.crc_on = false;
        say1(1);
        return;
    case 8:
        say1(r1);
        say((const uint8_t[]){0, 0, 1, 0xAA}, 4);
        return;
    case 58:
        say1(r1);
        say((const uint8_t[]){0x40, 0x30, 0, 0}, 4);     // bit 31 left out: UBSan, sd_cmd()'s shift
        return;
    case 59:
        c.crc_on = arg & 1;
        say1(r1);
        return;
    case 55:
        c.app = true;
        say1(r1);
        return;
    case 41:
        c.idle = false;
        say1(0);
        return;
    case 9:                             // CSD version 2: C_SIZE counts 512 KB
        reg[0] = 0x40;
        reg[9] = (uint8_t)(SECTORS / 1024 - 1);
        say1(r1);
        if (rd.late) {                  // (what it sends then doesn't matter)
            send_from(HELD_AT, false, rd.late);
            rd.late = 0;
            return;
        }
        say_block(reg, 16);
        return;
    case 10:
        say1(r1);
        say_block(reg, 16);
        return;
    case 12:
        say1(0x04);                     // nothing to stop
        say1(0x04);
        return;
    case 13:
        say1(r1);
        say1(c.status);
        c.status = 0;
        if (app && rd.late) {
            send_from(HELD_AT, false, rd.late);
            rd.late = 0;
        }
        return;
    case 16:
    case 42:
        say1(r1);
        return;
    case 17:
    case 18:
        *(cmd == 17 ? &rd.c17 : &rd.c18) += 1;
        say1(r1);
        send_from(arg, cmd == 18, rd.gap);
        return;
    case 22:
        CHECK(app);
        say1(r1);
        say_block((const uint8_t[]){(uint8_t)(c.kept >> 24), (uint8_t)(c.kept >> 16),
                                    (uint8_t)(c.kept >> 8), (uint8_t)c.kept}, 4);
        return;
    case 24:
    case 25:
        say1(r1);
        c.multi = cmd == 25;
        c.addr = arg;
        c.kept = 0;
        c.state = AWAIT_TOKEN;
        return;
    default:
        say1(0x04);
    }
}

static void block_done(void) {
    c.state = c.multi ? AWAIT_TOKEN : IDLE_CMD;
    c.nframe = 0;
    uint16_t crc = (uint16_t)(c.block[512] << 8 | c.block[513]);
    bool good = !c.crc_on || crc == crc16(c.block, 512);
    if ((int)c.blocks++ == c.refuse_at || (c.refuse_every && c.blocks % c.refuse_every == 0))
        good = false;
    if (!good) {
        c.refused++;
        say1(0xEB);
        c.busy = c.refuse_busy;
        return;
    }
    c.accepted++;
    CHECK(c.addr >= HELD_AT && c.addr < HELD_AT + HELD);
    memcpy(c.data[c.addr - HELD_AT], c.block, 512);
    c.written[c.addr - HELD_AT] = true;
    c.addr++;
    c.kept++;
    say1(0xE5);
    c.busy = (int)c.blocks - 1 == c.accept_busy_at ? c.accept_busy
             : c.each_busy ? c.each_busy : 6;
}

// One byte each way.
static uint8_t card_byte(uint8_t in) {
    now_us += byte_us;
    if (c.counting_ones && in == 0xFF)
        c.ones++;
    else
        c.counting_ones = false;
    if (cs || c.deaf)
        return 0xFF;                    // not selected: the card's part keeps its place
    uint8_t out = 0xFF;
    bool busy = false;
    if (rd.on && c.at == c.nout && c.addr) {
        if (rd.wait)
            rd.wait--;
        else
            next_block();
    }
    if (c.at < c.nout) {
        out = c.out[c.at++];
        if (rd.last && c.at == c.nout)
            rd.on = rd.last = false;
    } else if (c.busy) {
        c.busy--;
        // A long wait goes by 1,000 bytes' time at once; a fill or a command sent to a busy card is
        // shorter than this, and takes its own time.
        if (++c.polled > 2000 && c.busy > 10000) {
            c.busy -= 1000;
            now_us += 1000u * byte_us;
        }
        busy = true;
        out = 0x00;
    }
    if (!busy)
        c.polled = 0;
    if (c.state == IN_BLOCK) {
        c.block[c.nblock++] = in;
        if (c.nblock == sizeof(c.block))
            block_done();
        return out;
    }
    if (busy)
        return out;
    if (c.nframe) {
        c.frame[c.nframe++] = in;
        if (c.nframe == 6) {
            c.nframe = 0;
            if (!rd.on)
                c.at = c.nout = 0;
            command();
        }
    } else if (c.state == AWAIT_TOKEN && in == (c.multi ? 0xFC : 0xFE)) {
        c.state = IN_BLOCK;
        c.nblock = 0;
    } else if (c.state == AWAIT_TOKEN && c.multi && in == 0xFD) {
        if (c.ends != ENDS_CMD12) {
            c.state = IDLE_CMD;
            c.busy = c.stop_busy ? c.stop_busy : 5;
            c.status = c.stop_status;
            c.stop_status = 0;
        }
    } else if ((in & 0xC0) == 0x40) {
        c.frame[c.nframe++] = in;
    }
    return out;
}

// --- the SPI, as the SDK and my_spi.c give it ----------------------------------------------------------

uint64_t time_us_64(void) {
    return now_us;
}
void gpio_put(uint pin, bool v) {
    (void)pin;
    cs = v;
    c.nframe = 0;
}
bool gpio_get(uint pin) {
    (void)pin;
    return cs;
}
uint spi_set_baudrate(spi_inst_t *spi, uint hz) {
    (void)spi;
    byte_us = hz >= 8000000 ? 1 : 8000000 / hz;
    return hz;
}
// The DMA block transfer. Block `cut_at` of the run (counted from 0, blocks sent only) is
// abandoned after `cut_bytes` of its bytes, as spi_transfer_wait_complete() does at its timeout.
static int cut_at, cut_times;
static unsigned cut_bytes, sent;
static struct { const uint8_t *tx; uint8_t *rx; size_t n, done; bool running; } dma;
static unsigned intruded;               // bytes sent into a running transfer

static void dma_run(size_t upto) {
    for (; dma.done < upto && dma.done < dma.n; dma.done++) {
        uint8_t in = card_byte(dma.tx ? dma.tx[dma.done] : 0xFF);
        if (dma.rx)
            dma.rx[dma.done] = in;
    }
}
// One byte from the CPU. The SDK's calls wait for the SPI to be idle after the byte: for the end of
// a transfer that runs.
static uint8_t cpu_byte(uint8_t out) {
    if (!dma.running)
        return card_byte(out);
    intruded++;
    dma_run(dma.done + 80);
    uint8_t in = card_byte(out);
    dma_run(dma.n);
    dma.running = false;
    return in;
}
int spi_write_blocking(spi_inst_t *spi, const uint8_t *src, size_t len) {
    (void)spi;
    for (size_t i = 0; i < len; i++)
        (void)cpu_byte(src[i]);
    return (int)len;
}
int spi_read_blocking(spi_inst_t *spi, uint8_t repeated, uint8_t *dst, size_t len) {
    (void)spi;
    for (size_t i = 0; i < len; i++)
        dst[i] = cpu_byte(repeated);
    return (int)len;
}
int spi_write_read_blocking(spi_inst_t *spi, const uint8_t *src, uint8_t *dst, size_t len) {
    (void)spi;
    for (size_t i = 0; i < len; i++)
        dst[i] = cpu_byte(src[i]);
    return (int)len;
}

void spi_transfer_start(spi_t *spi, const uint8_t *tx, uint8_t *rx, size_t n) {
    (void)spi;
    dma.tx = tx;
    dma.rx = rx;
    dma.n = n;
    dma.done = 0;
    dma.running = true;
}
bool spi_transfer_wait_complete(spi_t *spi, uint32_t timeout_ms) {
    (void)spi;
    CHECK(dma.running);
    size_t n = dma.n;
    bool cut = false;
    if (dma.tx && n == 512) {
        cut = cut_at >= 0 && (int)sent >= cut_at && (int)sent < cut_at + cut_times;
        sent++;
        if (cut) {
            n = cut_bytes;
            now_us += timeout_ms * 1000u;
        }
    }
    dma_run(n);
    dma.running = false;
    if (cut) {
        c.counting_ones = true;
        c.ones = 0;
    }
    return !cut;
}
bool spi_transfer(spi_t *spi, const uint8_t *tx, uint8_t *rx, size_t n) {
    spi_transfer_start(spi, tx, rx, n);
    return spi_transfer_wait_complete(spi, 4);
}
uint32_t calculate_transfer_time_ms(spi_t *spi, uint32_t bytes) {
    (void)spi;
    (void)bytes;
    return 4;
}

// --- the rest of the library -----------------------------------------------------------------------

static unsigned said, said_abandoned;
int error_message_printf(const char *func, int line, const char *fmt, ...) {
    (void)line;
    (void)fmt;
    said++;
    if (!strcmp(func, "finish_abandoned_block"))
        said_abandoned++;
    return 0;
}
int debug_message_printf(const char *func, int line, const char *fmt, ...) {
    (void)func;
    (void)line;
    (void)fmt;
    return 0;
}
void my_assert_func(const char *file, int line, const char *func, const char *pred) {
    fprintf(stderr, "%s:%d %s: %s\n", file, line, func, pred);
    abort();
}
void sd_lock(sd_card_t *sd) { (void)sd; }
void sd_unlock(sd_card_t *sd) { (void)sd; }
bool sd_is_locked(sd_card_t *sd) { (void)sd; return true; }
bool sd_card_detect(sd_card_t *sd) { (void)sd; return true; }
char const *sd_get_drive_prefix(sd_card_t *sd) { (void)sd; return "0:"; }

// --- runs ------------------------------------------------------------------------------------------

static spi_inst_t hw;
static spi_t spi = {.hw_inst = &hw, .baud_rate = 25000000};
static sd_spi_if_t sif = {.spi = &spi, .ss_gpio = 1};
static sd_card_t sd = {.type = SD_IF_SPI, .spi_if_p = &sif};

// The board starts: nothing is known of the card, which is as it was.
static bool board_starts(void) {
    memset(&sif.state, 0, sizeof(sif.state));
    memset(&sd.state, 0, sizeof(sd.state));
    cs = true;
    sd.state.m_Status = STA_NOINIT;
    sd_spi_ctor(&sd);
    return !(sd.init(&sd) & STA_NOINIT);
}

static void fresh(int ends) {
    memset(&c, 0, sizeof(c));
    memset(&rd, 0, sizeof(rd));
    rd.gap = 1;
    dma.running = false;
    intruded = 0;
    c.ends = ends;
    c.refuse_at = c.accept_busy_at = -1;
    memset(c.data, '.', sizeof(c.data));
    cut_at = -1;
    cut_times = 1;
    cut_bytes = 512;
    CHECK(board_starts());
    CHECK_EQ(sd.state.sectors, SECTORS);
    CHECK(c.crc_on);
    sent = c.blocks = 0;
    said = said_abandoned = 0;
}

static block_dev_err_t put(uint32_t at, uint32_t n, uint8_t fill) {
    uint8_t *buf = malloc(n * 512);
    if (!buf)
        abort();
    for (uint32_t i = 0; i < n * 512; i++)
        buf[i] = (uint8_t)(fill + i / 512 + i % 251);
    block_dev_err_t r = sd.write_blocks(&sd, buf, at, n);
    free(buf);
    return r;
}
static bool holds(uint32_t at, uint32_t n, uint8_t fill) {
    for (uint32_t i = 0; i < n * 512; i++)
        if (c.data[at - HELD_AT + i / 512][i % 512] != (uint8_t)(fill + i / 512 + i % 251))
            return false;
    return true;
}
// Every sector outside at..at+n-1 is as it was made.
static bool only(uint32_t at, uint32_t n) {
    for (uint32_t s = 0; s < HELD; s++)
        if (c.written[s] && (s + HELD_AT < at || s + HELD_AT >= at + n))
            return false;
    return true;
}
static bool answers(void) {
    uint8_t buf[512];
    return sd.sync(&sd) == SD_BLOCK_DEVICE_ERROR_NONE &&
           sd.read_blocks(&sd, buf, HELD_AT, 1) == SD_BLOCK_DEVICE_ERROR_NONE;
}

static const unsigned cuts[] = {0, 1, 255, 505, 511, 512};
#define NCUTS (sizeof(cuts) / sizeof(cuts[0]))

TEST(writes_without_faults) {
    fresh(ENDS_BOTH);
    CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(put(112, 4, 9), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK_EQ(put(130, 1, 3), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(104, 8, 1) && holds(112, 4, 9) && holds(130, 1, 3));
    CHECK(answers());
    CHECK_EQ(said, 0);
}

// #1118: one block of a CMD25 abandoned, at every place of the block, on every kind of card. The
// write goes on from that block and ends well; the card answers.
TEST(a_block_abandoned_in_a_multi_block_write) {
    for (int ends = ENDS_BOTH; ends <= ENDS_CMD12; ends++)
        for (unsigned k = 0; k < NCUTS; k++)
            for (int at = 0; at < 8; at += at == 0 ? 3 : 4) {
                fresh(ends);
                cut_at = at;
                cut_bytes = cuts[k];
                CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
                CHECK(holds(104, 8, 1));
                CHECK(only(104, 8));
                CHECK_EQ(c.refused, 1);         // the abandoned block, never kept
                if (ends != ENDS_CMD12)         // (that card's writes can't end otherwise)
                    CHECK(answers());
                CHECK_EQ(said_abandoned, 1);    // what `sd` counts
            }
}

TEST(a_block_abandoned_in_a_continued_write) {
    fresh(ENDS_BOTH);
    cut_at = 8 + 2;
    cut_bytes = 300;
    CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(sif.state.ongoing_mlt_blk_wrt);
    CHECK_EQ(put(112, 8, 50), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(104, 8, 1) && holds(112, 8, 50));
    CHECK(answers());
}

// Every try abandoned: the write fails, and the card still answers and takes the next one.
TEST(every_try_abandoned_leaves_a_card_that_answers) {
    for (unsigned k = 0; k < NCUTS; k++) {
        fresh(ENDS_BOTH);
        cut_at = 0;
        cut_times = 1000;
        cut_bytes = cuts[k];
        CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_WRITE);
        CHECK(only(104, 8));
        CHECK_EQ(c.accepted, 0);
        cut_at = -1;
        CHECK(answers());
        CHECK_EQ(put(104, 8, 7), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(holds(104, 8, 7));
    }
}

TEST(a_block_abandoned_in_a_single_block_write) {
    for (unsigned k = 0; k < NCUTS; k++) {
        fresh(ENDS_BOTH);
        cut_at = 0;
        cut_bytes = cuts[k];
        CHECK_EQ(put(104, 1, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(holds(104, 1, 1));
        CHECK(answers());
        fresh(ENDS_BOTH);
        cut_at = 0;
        cut_times = 1000;
        cut_bytes = cuts[k];
        CHECK_EQ(put(104, 1, 1), SD_BLOCK_DEVICE_ERROR_WRITE);
        CHECK_EQ(c.accepted, 0);
        cut_at = -1;
        CHECK(answers());
    }
}

// A whole block the card refuses (a bad CRC on the wire): sent again, single or not, and a
// write is never said to have worked without it.
TEST(a_refused_block_is_sent_again) {
    for (unsigned n = 1; n <= 8; n += 7) {
        fresh(ENDS_BOTH);
        c.refuse_at = (int)n - 1;
        CHECK_EQ(put(104, n, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(holds(104, n, 1));
        CHECK(answers());
    }
}

// A card with its CRC check off takes the filled-up block as good. The driver doesn't count it:
// that sector is written again.
TEST(an_abandoned_block_a_card_without_crc_keeps_is_sent_again) {
    for (unsigned k = 0; k < NCUTS; k++) {
        fresh(ENDS_BOTH);
        c.crc_on = false;
        cut_at = 3;
        cut_bytes = cuts[k];
        CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(holds(104, 8, 1));
        CHECK(only(104, 8));
        CHECK(answers());
    }
}

// The board resets inside a write; the card, still powered, doesn't. The next start gets through.
TEST(a_board_reset_inside_a_write) {
    for (int ends = ENDS_BOTH; ends <= ENDS_CMD12; ends++)
        for (unsigned k = 0; k <= NCUTS; k++) {
            fresh(ends);
            c.multi = true;
            c.addr = 104;
            c.state = AWAIT_TOKEN;              // between two blocks
            if (k < NCUTS) {                    // inside one
                c.state = IN_BLOCK;
                c.nblock = cuts[k];
                memset(c.block, 0xA5, sizeof(c.block));
            }
            CHECK(board_starts());
            CHECK_EQ(c.accepted, 0);
            CHECK(answers());
        }
}

// A card that is stuck busy, or gone, after the abandoned block: the write ends inside core 0's
// watchdog (8 s).
TEST(a_card_that_does_not_come_back_is_given_up_in_time) {
    fresh(ENDS_BOTH);
    cut_at = 3;
    c.refuse_busy = 0xFFFFFFFFu;
    uint64_t t0 = now_us;
    CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
    CHECK(now_us - t0 < 6500000);
    fresh(ENDS_BOTH);
    c.deaf = true;
    t0 = now_us;
    CHECK(put(104, 8, 1) != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(now_us - t0 < 6500000);
    t0 = now_us;
    CHECK(!board_starts());                     // an empty socket's start stays short
    CHECK(now_us - t0 < 100000);
}

// The longest a write may take whose first block goes wrong: core 0's watchdog is at 8 s.
#define LIMIT_US 5100000u

// An open CMD25 whose blocks the card then failed to program: it says so once, to the CMD13 after
// the stop token. The write that closes it reports that, single or not, and isn't tried again
// over it.
TEST(an_open_writes_error_is_reported_by_the_write_that_closes_it) {
    for (unsigned n = 1; n <= 4; n += 3) {
        fresh(ENDS_BOTH);
        CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(sif.state.ongoing_mlt_blk_wrt);
        c.stop_status = 0x04;                   // R2: a general error
        CHECK_EQ(put(130, n, 3), SD_BLOCK_DEVICE_ERROR_WRITE);
        CHECK_EQ(put(130, n, 5), SD_BLOCK_DEVICE_ERROR_WRITE);  // nor may a retry hide it
        CHECK(only(104, 8));
    }
}

// Closed by a read, or by the question about erases: neither fails for it, and every write and sync
// after it does, until the caller clears it (a new mount) or the card is started again.
TEST(an_open_writes_error_is_kept_for_the_writes_and_syncs_after_it) {
    uint8_t buf[2 * 512];
    sd_erase_info_t info;
    for (int way = 0; way < 6; way++) {
        fresh(ENDS_BOTH);
        CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(sif.state.ongoing_mlt_blk_wrt);
        c.stop_status = 0x04;                   // R2: a general error
        if (way < 3)
            CHECK_EQ(sd.read_blocks(&sd, buf, 120, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        else
            sd.erase_info(&sd, &info);
        CHECK(!sif.state.ongoing_mlt_blk_wrt);
        CHECK_EQ(sd.read_blocks(&sd, buf, 121, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        if (way % 3 == 0) {
            CHECK_EQ(sd.sync(&sd), SD_BLOCK_DEVICE_ERROR_WRITE);
        } else {
            unsigned n = way % 3 == 1 ? 1 : 4;
            CHECK_EQ(put(130, n, 3), SD_BLOCK_DEVICE_ERROR_WRITE);
            CHECK(only(104, 8));                // and wasn't begun
        }
        CHECK_EQ(sd.sync(&sd), SD_BLOCK_DEVICE_ERROR_WRITE);
        CHECK_EQ(sd.read_blocks(&sd, buf, 104, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        sif.state.lost_write = 0;
        CHECK_EQ(put(130, 4, 5), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK_EQ(sd.sync(&sd), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(holds(130, 4, 5));
    }
    fresh(ENDS_BOTH);                           // a card started again owes nothing
    CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
    c.stop_status = 0x04;
    CHECK_EQ(sd.read_blocks(&sd, buf, 120, 1), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(sif.state.lost_write);
    sd.state.m_Status |= STA_NOINIT;
    CHECK(!(sd.init(&sd) & STA_NOINIT));
    CHECK_EQ(sd.sync(&sd), SD_BLOCK_DEVICE_ERROR_NONE);
}

// A write that goes on in the open CMD25, a block of it refused, and a card so slow with the stop
// that its status can't be read: whether the first call's blocks are there is unknown, and stays an
// error.
TEST(an_open_writes_unread_status_is_kept) {
    uint8_t buf[512];
    fresh(ENDS_BOTH);
    CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
    c.stop_status = 0x04;
    c.refuse_at = 9;                            // the 2nd of the second call
    c.stop_busy = 6000000;
    CHECK(put(112, 4, 2) & SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
    CHECK(!sif.state.ongoing_mlt_blk_wrt);
    c.busy = c.stop_busy = 0;
    c.refuse_at = -1;
    CHECK_EQ(sd.read_blocks(&sd, buf, 104, 1), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(put(112, 4, 2) != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(sd.sync(&sd) != SD_BLOCK_DEVICE_ERROR_NONE);
}

// The same error in a write that goes on in the open CMD25 and has a block refused: the card's
// count (ACMD22) says what it kept, and the retry goes on from there.
TEST(a_refused_block_with_a_status_error_goes_on_by_the_cards_count) {
    fresh(ENDS_BOTH);
    c.refuse_at = 3;
    c.stop_status = 0x04;
    CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(104, 8, 1));
}

// A block the card took and is slow to program: written once, and no failure up to the 4 s
// that the two waits give it.
TEST(a_slow_accepted_single_block_is_written_once) {
    for (unsigned ms = 2500; ms <= 3900; ms += 700) {
        fresh(ENDS_BOTH);
        c.accept_busy_at = 0;
        c.accept_busy = ms * 1000;
        uint64_t t0 = now_us;
        CHECK_EQ(put(130, 1, 3), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(now_us - t0 < ms * 1000 + 100000);
        CHECK_EQ(c.accepted, 1);
        CHECK(holds(130, 1, 3));
    }
    // Busy for longer than that: a failure, still written once.
    fresh(ENDS_BOTH);
    c.accept_busy_at = 0;
    c.accept_busy = 10000000;
    uint64_t t0 = now_us;
    CHECK(put(130, 1, 3) != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(now_us - t0 < LIMIT_US);
    CHECK_EQ(c.accepted, 1);
}

TEST(a_slow_accepted_block_in_a_multi_block_write) {
    for (unsigned ms = 2500; ms <= 3900; ms += 700) {
        fresh(ENDS_BOTH);
        c.accept_busy_at = 3;
        c.accept_busy = ms * 1000;
        uint64_t t0 = now_us;
        CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(now_us - t0 < LIMIT_US);
        CHECK_EQ(c.accepted, 8);                // none sent twice
        CHECK(holds(104, 8, 1));
        CHECK(answers());
    }
}

// Slow and then stuck, at every step: one limit for the whole of it, the retries included.
TEST(a_failing_write_has_one_time_limit) {
    for (unsigned ms = 0; ms <= 5000; ms += 100)
        for (int k = 0; k < 4; k++) {
            fresh(ENDS_BOTH);
            unsigned n = k == 3 ? 1 : 8;
            c.refuse_busy = ms * 1000;
            c.stop_busy = k == 0 ? 0xFFFFFFFFu : 0;
            if (k == 2)
                cut_at = 0, cut_times = 1000;   // refused every time
            else if (k != 3)
                c.refuse_at = 0;
            if (k == 3) {                       // a single block, after an open write to close
                CHECK_EQ(put(140, 8, 9), SD_BLOCK_DEVICE_ERROR_NONE);
                c.refuse_at = 8;
                cut_at = 9;
                cut_times = 1000;
            }
            uint64_t t0 = now_us;
            block_dev_err_t r = put(104, n, 1);
            CHECK(now_us - t0 < LIMIT_US);
            if (k == 0)
                CHECK(r != SD_BLOCK_DEVICE_ERROR_NONE);
            if (r == SD_BLOCK_DEVICE_ERROR_NONE)
                CHECK(holds(104, n, 1));
        }
}

// The limit is for the recovery: once a block has got through, a card that is slow and well has the
// time it had before.
TEST(a_slow_card_that_refused_one_block_gets_its_time) {
    for (unsigned at = 0; at < 8; at++) {
        fresh(ENDS_BOTH);
        c.each_busy = 800000;
        c.refuse_at = (int)at;
        uint64_t t0 = now_us;
        CHECK_EQ(put(104, 8, 1), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(now_us - t0 < 6600000);
        CHECK_EQ(c.accepted, 8);
        CHECK(holds(104, 8, 1));
        CHECK(answers());
    }
}

// But the recoveries of one call share one allowance, however often a block gets through between
// them. A block that is taken and then sticks after a recovery is seen 2 s later: 7 s.
TEST(the_recoveries_of_a_call_share_one_limit) {
    for (unsigned ms = 0; ms <= 5000; ms += 100) {
        fresh(ENDS_BOTH);
        c.refuse_every = 2;
        c.refuse_busy = ms * 1000;
        uint64_t t0 = now_us;
        (void)put(104, 32, 1);
        CHECK(now_us - t0 < 5100000);
        for (unsigned at = 1; at <= 4; at++) {
            fresh(ENDS_BOTH);
            c.refuse_at = 0;
            c.refuse_busy = ms * 1000;
            c.accept_busy_at = (int)at;
            c.accept_busy = 0xFFFFFFFFu;
            t0 = now_us;
            CHECK(put(104, 8, 1) != SD_BLOCK_DEVICE_ERROR_NONE);
            CHECK(now_us - t0 < 7100000);
        }
    }
}

// The longest for one block: a stop of the open write that takes nearly all its two waits, and then
// a block that doesn't end. The failure is seen late, and gets 1 s more.
TEST(the_longest_single_block_write) {
    fresh(ENDS_BOTH);
    CHECK_EQ(put(140, 8, 9), SD_BLOCK_DEVICE_ERROR_NONE);
    c.stop_busy = 3900000;
    c.accept_busy_at = 8;
    c.accept_busy = 0xFFFFFFFFu;
    uint64_t t0 = now_us;
    CHECK(put(104, 1, 1) != SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(now_us - t0 > 5900000 && now_us - t0 < 7000000);
}

// A card busy past the first waits is left inside its CMD25, since a stop token sent to a busy
// card is lost. It is still owed one, and gets it from the next call once it is ready.
TEST(a_card_busy_for_long_is_stopped_by_the_next_call) {
    fresh(ENDS_BOTH);
    c.refuse_at = 3;
    c.refuse_busy = 20000000;
    CHECK(put(104, 8, 1) != SD_BLOCK_DEVICE_ERROR_NONE);
    uint64_t t0 = now_us;
    CHECK(sd.sync(&sd) != SD_BLOCK_DEVICE_ERROR_NONE);  // still busy
    CHECK(sd.sd_test_com(&sd));         // busy is there: SOS keeps the mount
    CHECK(now_us - t0 < 1000000);       // SOS asks both in one pass of its loop
    uint8_t buf[2 * 512];
    for (uint32_t n = 1; n <= 2; n++) {
        t0 = now_us;
        CHECK(sd.read_blocks(&sd, buf, HELD_AT, n) != SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(now_us - t0 < 300000);
    }
    c.busy = 0;
    CHECK_EQ(put(104, 8, 7), SD_BLOCK_DEVICE_ERROR_NONE);
    CHECK(holds(104, 8, 7));
    CHECK(answers());
    // Started again instead: nothing is owed to a card that was reset.
    fresh(ENDS_BOTH);
    c.refuse_at = 3;
    c.refuse_busy = 20000000;
    CHECK(put(104, 8, 1) != SD_BLOCK_DEVICE_ERROR_NONE);
    c.busy = 0;
    sd.state.m_Status |= STA_NOINIT;
    CHECK(!(sd.init(&sd) & STA_NOINIT));
    CHECK(!sif.state.ongoing_mlt_blk_wrt);
    CHECK(answers());
}

// The board resets inside a CMD24's block.
TEST(a_board_reset_inside_a_single_block_write) {
    for (unsigned k = 0; k < NCUTS; k++) {
        fresh(ENDS_BOTH);
        c.multi = false;
        c.addr = 104;
        c.state = IN_BLOCK;
        c.nblock = cuts[k];
        memset(c.block, 0xA5, sizeof(c.block));
        CHECK(board_starts());
        CHECK_EQ(c.accepted, 0);
        CHECK(answers());
    }
}

// The abandoned block is ended by ones alone: enough for a whole block and its CRC, and few more.
TEST(an_abandoned_block_is_filled_with_ones) {
    for (unsigned k = 0; k < NCUTS; k++)
        for (unsigned n = 1; n <= 8; n += 7) {
            fresh(ENDS_BOTH);
            cut_at = 0;
            cut_bytes = cuts[k];
            CHECK_EQ(put(104, n, 1), SD_BLOCK_DEVICE_ERROR_NONE);
            CHECK(c.ones >= 512 + 2 + 8);
            CHECK(c.ones <= 512 + 2 + 8 + 8);
        }
}

// --- reads that go wrong ---------------------------------------------------------------------------

static uint32_t rnd = 1;
static uint8_t rbuf[8 * 512];
enum { ZEROS, NUMBERED, RANDOM };

// A fresh card whose sectors hold: zeros, but for a number at the end (an answer read out of them
// says that all is well); their number; or anything.
static void fresh_read(int what, uint32_t gap) {
    fresh(ENDS_BOTH);
    rd.gap = gap;
    for (unsigned s = 0; s < HELD; s++)
        for (unsigned i = 0; i < 512; i++) {
            rnd = rnd * 1103515245u + 12345u;
            c.data[s][i] = what == RANDOM ? (uint8_t)(rnd >> 16)
                           : what == NUMBERED || i >= 500 ? (uint8_t)(0x80 + s) : 0;
        }
}
static block_dev_err_t get(uint32_t at, uint32_t n) {
    memset(rbuf, 0xEE, sizeof(rbuf));
    return sd.read_blocks(&sd, rbuf, at, n);
}
static bool got(uint32_t at, uint32_t n) {
    return !memcmp(rbuf, c.data[at - HELD_AT], n * 512);
}
// No transfer runs, nothing was sent into one, and the card isn't sending. Then it reads and writes.
static bool quiet_and_well(void) {
    if (dma.running || intruded || rd.on)
        return false;
    rd.bad_n = 0;
    return get(130, 1) == SD_BLOCK_DEVICE_ERROR_NONE && got(130, 1) &&
           get(120, 3) == SD_BLOCK_DEVICE_ERROR_NONE && got(120, 3) &&
           put(140, 2, 7) == SD_BLOCK_DEVICE_ERROR_NONE && holds(140, 2, 7) &&
           sd.sync(&sd) == SD_BLOCK_DEVICE_ERROR_NONE && !intruded && !rd.on;
}

static const uint32_t gaps[] = {1, 2, 4, 64, 600, 5000};
#define NGAPS (sizeof(gaps) / sizeof(gaps[0]))

// A bit turned on the way in any one block of a read: read again, and right. In every try: an
// error, after three.
TEST(a_block_that_comes_spoiled_is_read_again) {
    for (int what = ZEROS; what <= RANDOM; what++)
        for (unsigned g = 0; g < NGAPS; g++)
            for (unsigned n = 1; n <= 8; n += n == 1 ? 1 : 6)
                for (unsigned at = 0; at < n; at++)
                    for (int always = 0; always <= 1; always++) {
                        fresh_read(what, gaps[g]);
                        rd.bad_at = at;
                        rd.bad_byte = (int)((at * 73 + g) % 514);
                        rd.bad_n = always ? 40 : 1;
                        CHECK_EQ(get(104, n), always ? SD_BLOCK_DEVICE_ERROR_CRC
                                                     : SD_BLOCK_DEVICE_ERROR_NONE);
                        CHECK(always || got(104, n));
                        CHECK_EQ(n == 1 ? rd.c17 : rd.c18, always ? 3 : 2);
                        CHECK_EQ(rd.passed, 0);
                        CHECK(quiet_and_well());
                    }
}

// The start token spoiled: the driver looks for one in the data. Whatever it finds, a read that is
// said to have worked has the right data, and the card is idle after it.
TEST(a_spoiled_token_never_gives_wrong_data) {
    for (unsigned t = 0; t < 300; t++) {
        fresh_read(RANDOM, gaps[t % NGAPS]);
        const unsigned n = t % 2 ? 8 : 1;
        rd.bad_at = t % n;
        rd.bad_n = 1;
        rd.bad_byte = -1;
        if (get(104, n) == SD_BLOCK_DEVICE_ERROR_NONE)
            CHECK(got(104, n));
        CHECK(quiet_and_well());
    }
}

// A data error token: every one of them ends the wait, and the read is tried again.
TEST(a_data_error_token_is_tried_again) {
    for (unsigned token = 1; token <= 0x0F; token++)
        for (unsigned n = 1; n <= 8; n += 7)
            for (int always = 0; always <= 1; always++) {
                fresh_read(NUMBERED, 1);
                rd.bad_at = n / 2;
                rd.bad_n = always ? 40 : 1;
                rd.token = (uint8_t)token;
                const uint64_t t0 = now_us;
                CHECK_EQ(get(104, n), always ? SD_BLOCK_DEVICE_ERROR_READ
                                             : SD_BLOCK_DEVICE_ERROR_NONE);
                CHECK(now_us - t0 < 100000);
                CHECK_EQ(n == 1 ? rd.c17 : rd.c18, always ? 3 : 2);
                CHECK(always || got(104, n));
                CHECK(quiet_and_well());
            }
}

// The stop gets lost as well. Its answer is then a byte of the data, 0 in some of these sectors.
TEST(a_lost_stop_is_sent_again) {
    for (int what = ZEROS; what <= RANDOM; what++)
        for (unsigned g = 0; g < NGAPS; g++)
            for (unsigned k = 0; k < 4; k++) {
                const unsigned lost = 1 + k % 2;
                fresh_read(what, gaps[g]);
                rd.bad_at = k < 2 ? 2 : 7;      // inside, and the last block
                rd.bad_n = 1;
                rd.deaf_stops = lost;
                CHECK_EQ(get(104, 8), SD_BLOCK_DEVICE_ERROR_NONE);
                CHECK(got(104, 8));
                CHECK(quiet_and_well());
            }
}

// A card that doesn't take the stop is sent nothing else, by any call, and none of them takes its
// data for an answer. Once it takes it, all is well.
TEST(a_card_that_goes_on_sending_gets_no_other_command) {
    for (int what = ZEROS; what <= RANDOM; what++)
        for (unsigned g = 0; g < NGAPS; g++) {
            fresh_read(what, gaps[g]);
            rd.bad_n = 1;
            rd.deaf_stops = 1000;
            CHECK_EQ(get(104, 8), SD_BLOCK_DEVICE_ERROR_CRC);
            CHECK(rd.on);
            const uint64_t t0 = now_us;
            sd_erase_info_t info;
            CHECK_EQ(get(130, 1), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
            CHECK_EQ(get(120, 2), SD_BLOCK_DEVICE_ERROR_NO_RESPONSE);
            CHECK(put(110, 1, 1) != SD_BLOCK_DEVICE_ERROR_NONE);
            CHECK(put(110, 3, 1) != SD_BLOCK_DEVICE_ERROR_NONE);
            sd.erase_info(&sd, &info);
            CHECK(sd.erase(&sd, 110, 1, NULL, SD_ERASE_PLAIN) != SD_BLOCK_DEVICE_ERROR_NONE);
            CHECK_EQ(sd.sync(&sd), SD_BLOCK_DEVICE_ERROR_NONE);     // no write is owed to it
            CHECK(now_us - t0 < 100000);
            CHECK(sd.sd_test_com(&sd));                             // it is there
            CHECK(rd.on);
            CHECK_EQ(rd.passed + rd.deaf_stops, 1000);              // CMD12s only
            CHECK(only(0, 0));
            rd.deaf_stops = 0;
            CHECK_EQ(get(130, 1), SD_BLOCK_DEVICE_ERROR_NONE);
            CHECK(got(130, 1));
            CHECK(quiet_and_well());
        }
}

// The board starts it again: the mark goes with that.
TEST(a_card_left_sending_can_be_started_again) {
    fresh_read(ZEROS, 1);
    rd.bad_n = 1;
    rd.deaf_stops = 1000;
    CHECK_EQ(get(104, 8), SD_BLOCK_DEVICE_ERROR_CRC);
    CHECK(sif.state.open_read);
    rd.deaf_stops = 0;
    sd.state.m_Status |= STA_NOINIT;
    CHECK(!(sd.init(&sd) & STA_NOINIT));
    CHECK(!sif.state.open_read);
    CHECK(quiet_and_well());
}

// A register whose data come only once the driver has given up: the card is stopped before.
TEST(late_data_of_a_register_are_stopped) {
    for (int csd = 0; csd <= 1; csd++) {
        fresh_read(NUMBERED, 1);
        rd.late = 2100000;                      // 2.1 s
        sd_erase_info_t info;
        if (csd)
            CHECK_EQ(sd.get_num_sectors(&sd), 0);
        else
            sd.erase_info(&sd, &info);
        CHECK_EQ(rd.late, 0);
        CHECK(!rd.on);
        CHECK(quiet_and_well());
    }
}

// The answer to CMD17 or CMD18 is misread as an error, and the card sends: it is stopped.
TEST(a_misread_answer_leaves_no_card_sending) {
    for (unsigned n = 1; n <= 8; n += 7) {
        fresh_read(RANDOM, 1);
        rd.misread = 0x08;                      // CRC error
        CHECK_EQ(get(104, n), SD_BLOCK_DEVICE_ERROR_NONE);
        CHECK(got(104, n));
        CHECK(quiet_and_well());
    }
}

TEST_MAIN(
    RUN(an_open_writes_error_is_reported_by_the_write_that_closes_it);
    RUN(an_open_writes_unread_status_is_kept);
    RUN(an_open_writes_error_is_kept_for_the_writes_and_syncs_after_it);
    RUN(a_refused_block_with_a_status_error_goes_on_by_the_cards_count);
    RUN(a_slow_accepted_single_block_is_written_once);
    RUN(a_slow_accepted_block_in_a_multi_block_write);
    RUN(a_failing_write_has_one_time_limit);
    RUN(a_slow_card_that_refused_one_block_gets_its_time);
    RUN(the_recoveries_of_a_call_share_one_limit);
    RUN(the_longest_single_block_write);
    RUN(a_card_busy_for_long_is_stopped_by_the_next_call);
    RUN(a_board_reset_inside_a_single_block_write);
    RUN(an_abandoned_block_is_filled_with_ones);
    RUN(writes_without_faults);
    RUN(a_block_abandoned_in_a_multi_block_write);
    RUN(a_block_abandoned_in_a_continued_write);
    RUN(every_try_abandoned_leaves_a_card_that_answers);
    RUN(a_block_abandoned_in_a_single_block_write);
    RUN(a_refused_block_is_sent_again);
    RUN(an_abandoned_block_a_card_without_crc_keeps_is_sent_again);
    RUN(a_board_reset_inside_a_write);
    RUN(a_card_that_does_not_come_back_is_given_up_in_time);
    RUN(a_block_that_comes_spoiled_is_read_again);
    RUN(a_spoiled_token_never_gives_wrong_data);
    RUN(a_data_error_token_is_tried_again);
    RUN(a_lost_stop_is_sent_again);
    RUN(a_card_that_goes_on_sending_gets_no_other_command);
    RUN(a_card_left_sending_can_be_started_again);
    RUN(late_data_of_a_register_are_stopped);
    RUN(a_misread_answer_leaves_no_card_sending);
)
