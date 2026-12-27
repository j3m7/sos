// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A card that sees every byte of the SPI, under the SD driver whole (sd_card_spi.c, sd_spi.c,
// sd_card.c), a clock that moves only by those bytes' time and by sleeps, and the watchdog's: how
// long since its last feed. For test_sd_mount.c and test_sd_badblock.c, each of which includes it
// once (it defines the SDK's calls the driver makes).

#ifndef SOS_TEST_CARD_MODEL_H
#define SOS_TEST_CARD_MODEL_H

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/stdlib.h"
#include "crc.h"
#include "hw_config.h"
#include "sd_card.h"

#include "core/wdog.h"

#define WATCHDOG_MS 8000u               // SOS_WATCHDOG_MS, CMakeLists.txt

static void trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void trace(const char *fmt, ...) {
    if (!getenv("SD_MOUNT_TRACE"))
        return;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

// --- the clock and the watchdog -----------------------------------------------------------------

static uint64_t now_ns = 1000000000ull;         // 1 s after "boot"
static uint64_t last_feed_ns;                   // the last wdog_feed()
static uint64_t longest_unfed_ns;               // the longest stretch between two feeds so far
static unsigned feeds;                          // wdog_feed() calls since the case began
static bool expired;                            // WATCHDOG_MS passed without a feed
static uint64_t expired_at_ns;
static char expired_in[128];                    // what the driver was doing then
static bool quiet_feeds;

static char doing[128] = "nothing sent yet";    // the last command the card took, and the phase

static double ms_of(uint64_t ns) { return (double)ns / 1e6; }
static uint64_t t0_ns;                          // when the call under test began
static double t_ms(void) { return ms_of(now_ns - t0_ns); }

static void advance_ns(uint64_t ns) {
    now_ns += ns;
    uint64_t unfed = now_ns - last_feed_ns;
    if (unfed > longest_unfed_ns)
        longest_unfed_ns = unfed;
    if (!expired && unfed >= (uint64_t)WATCHDOG_MS * 1000000ull) {
        expired = true;
        expired_at_ns = now_ns;
        snprintf(expired_in, sizeof(expired_in), "%s", doing);
        trace("    t=%9.1f ms  ** %u ms since the last wdog_feed(): on the board the watchdog "
               "resets the chip HERE **\n                     (the driver: %s)\n",
               t_ms(), WATCHDOG_MS, doing);
    }
}

uint64_t time_us_64(void) { return now_ns / 1000; }
void host_sleep_us(uint64_t us) { advance_ns(us * 1000); }

void wdog_feed(void) {
    feeds++;
    if (!quiet_feeds)
        trace("    t=%9.1f ms  wdog_feed()  (%.1f ms after the one before)\n", t_ms(),
               ms_of(now_ns - last_feed_ns));
    last_feed_ns = now_ns;
}
uint32_t wdog_unfed_ms(void) { return (uint32_t)((now_ns - last_feed_ns) / 1000000); }

// --- the card -----------------------------------------------------------------------------------

#define CARD_SECTORS (96u * 2048u)      // 96 MB
static uint8_t *disk;

// How this case's card misbehaves.
typedef enum {
    READ_GOOD,              // R1 0x00, the start token 0xFE, 512 bytes, CRC16
    READ_NO_TOKEN,          // R1 0x00, then nothing (DO stays high): no start token ever
    READ_ERROR_TOKEN,       // R1 0x00, then a data error token (0x04: card ECC failed), no data
    READ_BUSY,              // R1 0x00, then DO held low until the card is powered off
} read_as_t;

static struct {
    bool silent;                        // answers nothing at all (DO high): as an empty socket
    bool do_low;                        // holds DO low from the start, whatever is sent
    read_as_t read_as;                  // what a CMD17 of a sector in bad[] gets
    uint32_t bad[4];                    // those sectors
    unsigned n_bad;
    bool all_bad;                       // every sector
    uint8_t cmd12_r1;                   // R1 for a CMD12 outside a multi-block read
    unsigned stall_every;               // each so many reads one's data comes stall_ms late
    uint32_t stall_ms;
    uint32_t error_ms;                  // READ_ERROR_TOKEN: the token comes this long after the R1
    uint32_t slow_ms;                   // a card that is ready, and sends each data token, only
                                        // this long after each command (an emulator's choice)
    uint32_t erase_keeps;               // an erase leaves each so many sectors as they were (0: none)
    bool no_erase;                      // no erase commands (its CSD says so)
    unsigned erase_refused;             // this erase and each after it is refused (0: none)
    uint32_t erase_busy_ms;             // an erase takes this long (0: 20 ms)
    void (*on_erase)(void);             // called as each erase starts
    uint32_t stop_busy_ms;              // a multi-block write's stop: busy this long after it
} cfg;

static struct {
    bool cs_low;
    uint baud;
    uint8_t cmd[6];
    unsigned n_cmd;
    bool app, idle, stuck;
    bool unstarted;                     // powered, and no CMD0 yet: answers nothing
    uint8_t r[8];                       // the answer to the command (N_CR, R1 and its bytes)
    unsigned r_n, r_i;
    uint8_t out[600];                   // then the data: token, bytes, CRC16
    unsigned out_n, out_i;
    uint64_t out_from_ns;               // out[] starts no sooner (slow_ms: the data token's wait)
    uint64_t low_until_ns;              // DO low until then (slow_ms: not ready yet)
    int wr;                             // a CMD24's data: 0 none, 1 waits for the token, 2 data
    uint32_t wr_sector;
    unsigned wr_n;
    uint8_t wr_buf[514];
    bool multi;                         // a CMD25 goes on: over deselects, until its stop token
    uint64_t busy_until_ns;             // DO low until then, deselected meanwhile or not
    bool reading;                       // a CMD18 goes on, until a CMD12 or a bad sector
    uint32_t rd_next;                   // its next sector
    uint32_t erase_from, erase_to;      // CMD32's and CMD33's
    unsigned erases;
    unsigned bad_reads;                 // sectors asked for that can't be read
    unsigned cmds, reads, writes;       // commands taken; CMD17s and CMD18s; CMD24s
} sd = { .baud = 100000 };

static const uint8_t card_cid[16] = { 0x03, 'S', 'D', 'M', 'N', 'T', 'A', 'U', 0x10, 1, 2, 3, 4,
                                      0x01, 0x8c, 0x55 };
static uint8_t card_csd[16];

static void card_power_on(void) {
    memset(&sd, 0, sizeof(sd));
    sd.baud = 100000;
    // CSD version 2: C_SIZE (bits 69:48) = sectors / 1024 - 1.
    uint32_t c_size = CARD_SECTORS / 1024 - 1;
    memset(card_csd, 0, sizeof(card_csd));
    card_csd[0] = 0x40;
    card_csd[4] = 0x5b;                 // CCC: classes 0, 2, 4, 5, 7, 8, 10 (bits 95:84)
    card_csd[5] = 0x59;                 // and READ_BL_LEN 9
    if (cfg.no_erase)                   // without class 5
        card_csd[4] = 0x59;
    card_csd[7] = (uint8_t)(c_size >> 16) & 0x3f;
    card_csd[8] = (uint8_t)(c_size >> 8);
    card_csd[9] = (uint8_t)c_size;
}

static void r_byte(uint8_t b) {
    if (sd.r_n < sizeof(sd.r))
        sd.r[sd.r_n++] = b;
}

static void out_byte(uint8_t b) {
    if (sd.out_n < sizeof(sd.out))
        sd.out[sd.out_n++] = b;
}

static void out_block(const uint8_t *data, unsigned n) {
    out_byte(0xFE);
    for (unsigned i = 0; i < n; i++)
        out_byte(data[i]);
    uint16_t crc = crc16(data, (int)n);
    out_byte((uint8_t)(crc >> 8));
    out_byte((uint8_t)crc);
}

static bool is_bad(uint32_t sector) {
    if (cfg.all_bad)
        return true;
    for (unsigned i = 0; i < cfg.n_bad; i++)
        if (cfg.bad[i] == sector)
            return true;
    return false;
}

// A sector's data, or what a bad one gets.
static void send_sector(unsigned cmd, uint32_t sector, uint64_t slow_ns) {
    read_as_t as = is_bad(sector) ? cfg.read_as : READ_GOOD;
    if (as == READ_GOOD) {
        sd.out_from_ns = now_ns + slow_ns;
        if (cfg.stall_every && sd.reads % cfg.stall_every == 0)
            sd.out_from_ns += (uint64_t)cfg.stall_ms * 1000000ull;
        out_byte(0xFF);
        out_byte(0xFF);
        out_block(disk + (size_t)sector * 512, 512);
        return;
    }
    sd.reading = false;
    sd.bad_reads++;
    if (as == READ_ERROR_TOKEN) {
        sd.out_from_ns = now_ns + (uint64_t)cfg.error_ms * 1000000ull;
        out_byte(0xFF);
        out_byte(0x04);
        snprintf(doing, sizeof(doing), "CMD%u(%lu) answered, then a data error token and no "
                 "data: the driver waits for a start token", cmd, (unsigned long)sector);
    } else if (as == READ_NO_TOKEN) {
        snprintf(doing, sizeof(doing), "CMD%u(%lu) answered, no data sent: the driver waits "
                 "for a start token", cmd, (unsigned long)sector);
    } else {
        sd.stuck = true;            // DO low from the byte after the R1, for good
        snprintf(doing, sizeof(doing), "CMD%u(%lu) answered, then the card holds DO low",
                 cmd, (unsigned long)sector);
    }
}

// The card has taken a whole command (6 bytes).
static void card_command(void) {
    unsigned index = sd.cmd[0] & 0x3f;
    uint32_t arg = (uint32_t)sd.cmd[1] << 24 | (uint32_t)sd.cmd[2] << 16 |
                   (uint32_t)sd.cmd[3] << 8 | sd.cmd[4];
    bool app = sd.app;
    sd.app = false;
    sd.cmds++;
    trace("    t=%9.1f ms  card: %sCMD%u(%lu)\n", t_ms(), app ? "A" : "", index,
          (unsigned long)arg);
    sd.r_n = sd.r_i = sd.out_n = sd.out_i = 0;
    sd.out_from_ns = 0;
    sd.reading = false;
    if (index == 0)
        sd.unstarted = false;
    if (sd.unstarted)
        return;
    if (cfg.silent || sd.stuck || cfg.do_low) {
        // No answer of its own: DO stays as exchange() has it.
        snprintf(doing, sizeof(doing), "%sCMD%u(%lu) sent to a card that %s", app ? "A" : "",
                 index, (unsigned long)arg, cfg.silent ? "answers nothing" : "holds DO low");
        return;
    }
    uint8_t r1 = sd.idle ? 0x01 : 0x00;
    uint64_t slow_ns = (uint64_t)cfg.slow_ms * 1000000ull;
    snprintf(doing, sizeof(doing), "%sCMD%u(%lu) sent and answered", app ? "A" : "", index,
             (unsigned long)arg);
    r_byte(0xFF);                       // one byte of N_CR
    if (index == 0) {
        sd.idle = true;
        r_byte(0x01);
    } else if (index == 8) {
        r_byte(r1); r_byte(0x00); r_byte(0x00); r_byte(0x01); r_byte((uint8_t)arg);
    } else if (index == 58) {
        r_byte(r1); r_byte(sd.idle ? 0x00 : 0xC0); r_byte(0xFF); r_byte(0x80); r_byte(0x00);
    } else if (index == 55) {
        sd.app = true;
        r_byte(r1);
    } else if (app && index == 41) {
        sd.idle = false;                // ready at the first ACMD41
        r_byte(0x00);
    } else if (index == 59 || index == 16 || (app && index == 42)) {
        r_byte(r1);
    } else if (index == 13) {
        r_byte(r1); r_byte(0x00);
        if (app) {                      // the SD Status: an allocation unit of 4 MB, 1 s for each 8
            uint8_t ssr[64] = { [10] = 0x90, [12] = 8, [13] = 1 << 2 };
            out_byte(0xFF);
            out_block(ssr, 64);
        }
    } else if (index == 32 || index == 33) {
        r_byte(r1);
        *(index == 32 ? &sd.erase_from : &sd.erase_to) = arg;
    } else if (index == 38 && !arg && sd.erase_from <= sd.erase_to && sd.erase_to < CARD_SECTORS) {
        sd.erases++;
        if (cfg.on_erase)
            cfg.on_erase();
        if (cfg.erase_refused && sd.erases >= cfg.erase_refused) {
            r_byte(r1 | 0x40);          // a parameter error
            return;
        }
        r_byte(r1);
        for (uint32_t s = sd.erase_from; s <= sd.erase_to; s++)
            if (!cfg.erase_keeps || s % cfg.erase_keeps)
                memset(disk + (size_t)s * 512, 0xFF, 512);
        sd.busy_until_ns = now_ns + (cfg.erase_busy_ms ? cfg.erase_busy_ms : 20) * 1000000ull;
    } else if (index == 9 || index == 10) {
        r_byte(r1);
        sd.out_from_ns = now_ns + slow_ns;
        out_byte(0xFF);
        out_block(index == 9 ? card_csd : card_cid, 16);
    } else if (index == 12) {
        r_byte(cfg.cmd12_r1);
    } else if (index == 24 && arg < CARD_SECTORS) {
        sd.writes++;
        r_byte(0x00);
        sd.wr = 1;
        sd.wr_sector = arg;
        sd.wr_n = 0;
    } else if (index == 25 && arg < CARD_SECTORS) {
        sd.writes++;
        r_byte(0x00);
        sd.multi = true;
        sd.wr_sector = arg;
    } else if (index == 17 || index == 18) {
        if (arg >= CARD_SECTORS) {
            fprintf(stderr, "the card: a read past the card's end (%lu)\n", (unsigned long)arg);
            abort();
        }
        sd.reads++;
        r_byte(0x00);
        sd.reading = index == 18;
        sd.rd_next = arg + 1;
        send_sector(index, arg, slow_ns);
    } else {
        fprintf(stderr, "the card: %sCMD%u isn't modelled (the path under test sends none)\n",
                app ? "A" : "", index);
        abort();
    }
    // slow_ms: not ready for the next command until that long after this one's answer (and
    // after its data, which itself began that long after the answer).
    sd.low_until_ns = cfg.slow_ms ? now_ns + slow_ns + (sd.out_n ? slow_ns : 0) : 0;
}

// One byte on the bus: 8 clocks at the baud rate, and 2 us for the code around it.
static uint8_t exchange(uint8_t tx) {
    advance_ns(8ull * 1000000000ull / sd.baud + 2000);
    if (!sd.cs_low)
        return 0xFF;                    // not selected: the card isn't on DO
    if (sd.reading && sd.out_i == sd.out_n && sd.rd_next < CARD_SECTORS) {      // CMD18: the next
        sd.out_n = sd.out_i = 0;
        send_sector(18, sd.rd_next++, 0);
    }
    uint8_t rx;
    if (cfg.silent)
        rx = 0xFF;
    else if (cfg.do_low)
        rx = 0x00;
    else if (sd.r_i < sd.r_n)
        rx = sd.r[sd.r_i++];
    else if (sd.stuck)
        rx = 0x00;
    else if (sd.out_i < sd.out_n)
        rx = now_ns >= sd.out_from_ns ? sd.out[sd.out_i++] : 0xFF;
    else if (now_ns < sd.low_until_ns || now_ns < sd.busy_until_ns)
        rx = 0x00;
    else
        rx = 0xFF;
    if (sd.wr == 1) {                   // a write's start token
        if (tx == 0xFE)
            sd.wr = 2;
    } else if (sd.wr == 2) {            // its 512 bytes and CRC16, then "data accepted"
        sd.wr_buf[sd.wr_n++] = tx;
        if (sd.wr_n == sizeof(sd.wr_buf)) {
            memcpy(disk + (size_t)sd.wr_sector * 512, sd.wr_buf, 512);
            sd.wr = 0;
            sd.wr_sector++;             // CMD25: the next block's
            sd.r_n = sd.r_i = 0;
            r_byte(0xE5);
        }
    } else if (sd.multi && !sd.n_cmd && tx == 0xFC) {   // CMD25: a block's start token
        sd.wr = 2;
        sd.wr_n = 0;
    } else if (sd.multi && !sd.n_cmd && tx == 0xFD) {   // and its stop token
        sd.multi = false;
        sd.busy_until_ns = now_ns + (uint64_t)cfg.stop_busy_ms * 1000000ull;
    } else if (sd.n_cmd || (tx & 0xC0) == 0x40) {
        sd.cmd[sd.n_cmd++] = tx;
        if (sd.n_cmd == 6) {
            sd.n_cmd = 0;
            card_command();
        }
    }
    return rx;
}

// --- the SDK's SPI and GPIO calls, and my_spi.c's transfer ----------------------------------------

#include "core/pins.h"

unsigned host_core;
spi_inst_t host_spi0;
static bool detect_level = true;        // the card detect pin: low with a card in
#define DETECT_GPIO 15u

uint spi_get_baudrate(const spi_inst_t *spi) { (void)spi; return sd.baud; }
uint spi_set_baudrate(spi_inst_t *spi, uint baudrate) { (void)spi; return sd.baud = baudrate; }
int spi_write_read_blocking(spi_inst_t *spi, const uint8_t *src, uint8_t *dst, size_t len) {
    (void)spi;
    for (size_t i = 0; i < len; i++)
        dst[i] = exchange(src[i]);
    return (int)len;
}
int spi_write_blocking(spi_inst_t *spi, const uint8_t *src, size_t len) {
    (void)spi;
    for (size_t i = 0; i < len; i++)
        exchange(src[i]);
    return (int)len;
}
int spi_read_blocking(spi_inst_t *spi, uint8_t repeated_tx_data, uint8_t *dst, size_t len) {
    (void)spi;
    for (size_t i = 0; i < len; i++)
        dst[i] = exchange(repeated_tx_data);
    return (int)len;
}
void gpio_put(uint gpio, bool value) {
    if (gpio == PINS_SD_CS) {
        sd.cs_low = !value;
        if (value) {
            sd.n_cmd = 0;               // a command cut short is forgotten
            sd.wr = 0;
            sd.low_until_ns = 0;        // (slow_ms: the emulator starts clean at each select)
        }
    }
}
bool gpio_get(uint gpio) {
    if (gpio == PINS_SD_CS)
        return !sd.cs_low;
    if (gpio == DETECT_GPIO)
        return detect_level;
    fprintf(stderr, "sd_mount: gpio_get(%u)\n", gpio);
    abort();
}

// lib/sdcard/sd_driver/SPI/my_spi.c drives the SPI block's DMA. Here the bytes go to the card one
// at a time, at once; the timeout arithmetic is that file's (calculate_transfer_time_ms()).
static uint8_t *psram;                  // a test's stand-in for the PSRAM pool, or NULL
static size_t psram_len;
static bool in_test_psram(const void *p, size_t n) {
    return psram && p && (uintptr_t)p < (uintptr_t)psram + psram_len &&
           (uintptr_t)p + n > (uintptr_t)psram;
}
// The program's code and constants, by the linker's symbols: in flash on the board.
extern const char __executable_start[], __data_start[];
static bool in_test_flash(const void *p) {
    return (uintptr_t)p >= (uintptr_t)__executable_start && (uintptr_t)p < (uintptr_t)__data_start;
}
static unsigned slow_transfers;         // DMA given an address outside SRAM: none is right (psram.md §3.2)
void spi_transfer_start(spi_t *spi_p, const uint8_t *tx, uint8_t *rx, size_t length) {
    (void)spi_p;
    slow_transfers += in_test_psram(tx, length) || in_test_psram(rx, length) || in_test_flash(tx) ||
                      in_test_flash(rx);
    for (size_t i = 0; i < length; i++) {
        uint8_t b = exchange(tx ? tx[i] : SPI_FILL_CHAR);
        if (rx)
            rx[i] = b;
    }
}
uint32_t calculate_transfer_time_ms(spi_t *spi_p, uint32_t bytes) {
    uint32_t total_bits = bytes * 8;
    uint32_t baud_rate = spi_get_baudrate(spi_p->hw_inst);
    float transfer_time_sec = (float)((double)total_bits / baud_rate);
    float transfer_time_ms = transfer_time_sec * 1000;
    transfer_time_ms *= 1.5f;
    transfer_time_ms += 4.0f;
    return (uint32_t)transfer_time_ms;
}
bool spi_transfer_wait_complete(spi_t *spi_p, uint32_t timeout_ms) {
    (void)spi_p; (void)timeout_ms;
    return true;
}
bool spi_transfer(spi_t *spi_p, const uint8_t *tx, uint8_t *rx, size_t length) {
    spi_transfer_start(spi_p, tx, rx, length);
    return true;
}
bool my_spi_init(spi_t *spi_p) {
    spi_p->initialized = true;
    return true;
}
// The library's own (src/my_debug.c, src/util.c aren't linked: nothing else of them is used).
void my_assert_func(const char *file, int line, const char *func, const char *pred) {
    fprintf(stderr, "SD library assertion: %s:%d %s: %s\n", file, line, func, pred);
    abort();
}

#endif
