// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// microSD card on the PiCowbell Adalogger (exploratory). The slot is wired to SPI0:
// GPIO18 SCK, GPIO19 MOSI, GPIO16 MISO, GPIO17 CS. The socket's card-detect switch reaches
// GPIO15 only if the board's SJ1 solder jumper is closed (open from the factory), so it is used
// only when the configuration names the pin (sd_card_detect, #191); see "card detect" below.
//
// Driver: carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico (lib/sdcard). The card's file system is ext4,
// through lwext4's backend over this file's volume calls (fs/ext4_card.h).

#include "files/sdcard.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/regs/addressmap.h"
#include "hardware/spi.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

#include "hw_config.h"
#include "my_debug.h"
#include "sd_card.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/random.h>

#include "core/cardpaths.h"
#include "core/clocks.h"
#include "core/core1.h"
#include "core/decimal.h"
#include "shell/pin_cmd.h"
#include "time/tzshow.h"
#include "core/fullcheck_board.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loophold.h"
#include "core/loopwake.h"
#include "core/pins.h"
#include "core/settings.h"
#include "core/wdog.h"
#include "files/files.h"
#include "files/path.h"
#include "files/card_erase.h"
#include "files/card_job.h"
#include "files/cardkey.h"
#include "fs/fs_vol.h"
#include "files/cardid.h"
#include "files/readahead.h"
#include "files/bounce.h"
#include "fs/ext4_card.h"
#include "fs/fs_ext4.h"
#include "fs/ext4_format.h"
#include "fs/ext4_mem.h"
#include "files/stage.h"
#include "files/owners.h"
#include "cron/cron.h"
#include "files/sd_probe.h"
#include "files/sd_bench.h"
#include "files/sd_trim.h"
#include "files/sd_health.h"
#include "files/sd_scan.h"
#include "files/sd_check.h"
#include "files/sdcrypt.h"
#include "files/sdfail.h"
#ifdef SOS_TEST_COMMANDS
#include "core/polltime.h"
#include "core/fault.h"
#include "files/sdfault.h"
#endif

// --- hardware configuration (called by the library) ------------------------------------------

static spi_t spi = {
    .hw_inst = spi0,
    .sck_gpio = PINS_SD_SCK,            // core/pins.h: the pins `pin` and the settings refuse
    .mosi_gpio = PINS_SD_MOSI,
    .miso_gpio = PINS_SD_MISO,
    // 25 MHz: the SD spec's maximum in SPI mode. Measured with a 64 GB SDXC card: about
    // 2.2 MB/s write, 1.75 MB/s read (12.5 MHz: 1.2 / 1.0). 37.5 MHz also worked on that card
    // (3.1 / 2.3 MB/s) but is out of spec; 75 MHz fails card init. `clocks sd` changes it.
    .baud_rate = 25000 * 1000,
};

static sd_spi_if_t spi_if = {
    .spi = &spi,
    .ss_gpio = PINS_SD_CS,
};

static sd_card_t card = {
    .type = SD_IF_SPI,
    .spi_if_p = &spi_if,
    .use_card_detect = false,
};

// hw_config.h declares sd_get_num() without (void), which isn't a prototype, and declaring it
// again is a redundant declaration: the warning is the library's, not this definition's.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
size_t sd_get_num(void) { return 1; }
#pragma GCC diagnostic pop
sd_card_t *sd_get_by_num(size_t num) { return num == 0 ? &card : NULL; }

// --- the log (docs/design/card-jobs.md §5.4) ----------------------------------------------------
//
// Every log line of this file goes through sd_log(): log_msg() isn't safe from core 1 (main.c),
// where a card job calls the driver. On core 0 a line goes to log_msg() as before. On core 1 it
// goes to the card job's sink (sdcard_log_core1()), or is dropped and counted when there is none.
// tools/lint-sd-log.py keeps the log's own calls out of the rest of the card's code.

static volatile sdcard_log_sink_t core1_sink;
static volatile uint32_t core1_dropped;

void sdcard_log_core1(sdcard_log_sink_t sink) {
    core1_sink = sink;
}

uint32_t sdcard_log_core1_dropped(void) {
    return core1_dropped;
}

// Core 1's part, kept out of sd_log() so that core 0's stack never holds its line: GCC reserves a
// function's whole frame on entry, whichever branch runs.
static __attribute__((noinline)) void sd_log_core1(int priority, const char *fmt, va_list args) {
    sdcard_log_sink_t sink = core1_sink;        // read once: core 0 may clear it meanwhile
    if (!sink) {
        core1_dropped++;
        return;
    }
    char line[256];                             // on core 1's stack (core/core1.h)
    vsnprintf(line, sizeof(line), fmt, args);
    sink(priority, line);
}

static void sd_log(int priority, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sd_log(int priority, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    if (get_core_num() == 0)
        log_vmsg(priority, fmt, args);
    else
        sd_log_core1(priority, fmt, args);
    va_end(args);
}

// The library's messages (weak hooks, silent by default) go to the system log (sd_log()), except
// during a quiet mount (sdcard_mount_retry()): a missing card would otherwise say so every minute.
static bool quiet;
void put_out_error_message(const char *s) {
    if (!quiet)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: %s", s);
}
void put_out_info_message(const char *s) {
    if (!quiet)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_INFO, "sd: %s", s);
}

// --- the bus's counters, for the `sd-bus` health check (docs/design/health.md §9.9) -------------

// The library's error lines (EMSG_PRINTF), replacing its weak version: counted by function
// (files/sdstat.h, a block the card refused), then handed to put_out_error_message() exactly as
// the weak version does, so the log reads as before phase 6. That path only stores the line in
// the RAM history (log_msg() is deferred from boot on; log_flush() prints it from the main loop)
// and never reaches the card or the log files' writer: the rule in sdstat.h. The library's
// debug lines are counted in sdstat.c and never logged.
int error_message_printf(const char *func, int line, const char *fmt, ...) {
    (void)line;
    sdstat_error_line(func);
    char buf[256];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    put_out_error_message(buf);
    return n;
}

static block_dev_err_t (*lib_write_blocks)(sd_card_t *, const uint8_t *, uint32_t, uint32_t);
static block_dev_err_t (*lib_read_blocks)(sd_card_t *, uint8_t *, uint32_t, uint32_t);
static uint32_t (*lib_get_num_sectors)(sd_card_t *);

static readahead_t ra;                  // the layer's read-ahead (#1007), below

// A call into the driver that began at `t0` ended: its time is counted for the log's line on a main loop that is held
// (core/loophold.h), and in test builds for `load polls` (core/polltime.h). Core 1's (a card job) is no main-loop time.
static void card_timed(uint64_t t0) {
    if (get_core_num() != 0)
        return;
    uint32_t us = (uint32_t)(time_us_64() - t0);
    loophold_card(&sos_loophold, us);
#ifdef SOS_TEST_COMMANDS
    polltime_card(&sos_polltime, us);
#endif
}

// --- the card's clock ----------------------------------------------------------------------------

static uint32_t clock_asked_khz(void) {
    return settings()->sd_clock ? settings()->sd_clock * 100u : CLOCKS_LIMIT_SD_KHZ;
}

// What a card is started at: the clock asked for, or 25 MHz since an error over it.
static uint32_t clock_khz(void) {
    return sdstat.slowed_from_khz ? CLOCKS_LIMIT_SD_KHZ : clock_asked_khz();
}

// What the bus runs at now is over the SD standard's 25 MHz.
static bool clock_is_over(void) {
    return spi_get_baudrate(spi.hw_inst) > CLOCKS_LIMIT_SD_KHZ * 1000u;
}

static void clock_slowed(uint32_t from_khz, const char *why) {
    sdstat.slowed_from_khz = from_khz;
    spi.baud_rate = CLOCKS_LIMIT_SD_KHZ * 1000u;
    sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: %s at %lu kHz, over the SD standard's 25 MHz: at "
           "25 MHz until the next boot or 'clocks sd'", why, (unsigned long)from_khz);
}

static uint32_t bus_errors(void) {
    const sdcard_ctr_t *b = &sdstat.since_boot;
    return b->crc + b->cmd + b->write + b->timeout;
}

// After a call of the driver's, over 25 MHz: did it have to retry, or fail? Then the clock is
// blamed, and the card runs at 25 from here on, until the next boot or `clocks sd`. Between two of
// the driver's calls, on the core that has the card, the bus is idle, and its divider can be
// changed without starting the card again.
//
// A call that failed says nothing by its code: a card that was taken out and one that can't keep up
// both give bad checksums or no answer. So the card is asked for its status, at 25 MHz: only one
// that answers was failed by the clock. No answer: the clock is left as it was, for the next card.
static void clock_judge(sd_card_t *c, uint32_t errors_before, block_dev_err_t r) {
    if ((r == SD_BLOCK_DEVICE_ERROR_NONE && bus_errors() == errors_before) || !clock_is_over() ||
        (c->state.m_Status & (STA_NOINIT | STA_NODISK)))
        return;
    uint32_t was = spi_get_baudrate(spi.hw_inst);
    spi_set_baudrate(spi.hw_inst, CLOCKS_LIMIT_SD_KHZ * 1000u);
    if (r != SD_BLOCK_DEVICE_ERROR_NONE) {
        if (c->spi_if_p->state.ongoing_mlt_blk_wrt)
            c->sync(c);                     // a status command inside an open write is refused (#247)
        DSTATUS st = c->state.m_Status;
        bool there = c->sd_test_com(c);
        c->state.m_Status = st;             // which it marks as not started, if it doesn't answer
        if (!there) {
            spi_set_baudrate(spi.hw_inst, was);
            return;
        }
    }
    clock_slowed(was / 1000, r != SD_BLOCK_DEVICE_ERROR_NONE ? "an error" : "a retried error");
}

static volatile bool holding;           // sdcard_hold_begin() to sdcard_hold_end()

// Writes and syncs that failed, for a caller that must know of one inside a longer call (an unmount,
// a format), whatever the file system made of it. One core at a time writes to the card.
static uint32_t write_failures;

// The driver fails every write and sync once the card has failed blocks of a write that was reported
// as done (lib/sdcard/SOS-CHANGES.md): a file system may take the error for this write's own and
// try again. A card job has no file system over it and judges the card by what each call says, so
// it is told of each loss once. (A format has lwext4: format_run() looks at write_failures.)
static void hold_told(sd_card_t *c, block_dev_err_t r) {
    if (holding && r != SD_BLOCK_DEVICE_ERROR_NONE)
        c->spi_if_p->state.lost_write = SD_BLOCK_DEVICE_ERROR_NONE;
}

// The card's failures, kept for `sd info` (files/sdfail.h): `khz` is the clock the call ran at.
static const char *hold_who;            // for the card's "unmounted by" (BY_HAND_FMT)
// Not inlined, and the next one: their frames are no part of a read's or a write's that works.
static __attribute__((noinline)) void note_first(sdfail_op_t op, uint32_t sector, uint32_t count,
                                                 block_dev_err_t r, uint32_t khz) {
    sdfail_note(&sdstat.failed, &(sdfail_t){
        .op = op, .code = (int)r, .sector = sector, .count = count, .khz = khz,
        .at_us = time_us_64(), .written = sdstat.since_init.sectors_written,
        .who = holding ? hold_who : NULL,
    });
}
_Static_assert(SD_BLOCK_DEVICE_ERROR_UNSUPPORTED == 1 << 1 &&
               SD_BLOCK_DEVICE_ERROR_PARAMETER == 1 << 2 && SD_BLOCK_DEVICE_ERROR_NO_INIT == 1 << 3 &&
               SD_BLOCK_DEVICE_ERROR_NO_DEVICE == 1 << 4 &&
               SD_BLOCK_DEVICE_ERROR_WRITE_PROTECTED == 1 << 5 &&
               SD_BLOCK_DEVICE_ERROR_NO_RESPONSE == 1 << 7 && SD_BLOCK_DEVICE_ERROR_CRC == 1 << 8 &&
               SD_BLOCK_DEVICE_ERROR_ERASE == 1 << 9 && SD_BLOCK_DEVICE_ERROR_WRITE == 1 << 10 &&
               SD_BLOCK_DEVICE_ERROR_ERASE_LATE == 1 << 11 &&
               SD_BLOCK_DEVICE_ERROR_ERASE_BUSY == 1 << 12 &&
               SD_BLOCK_DEVICE_ERROR_READ == 1 << 15, "sdfail_words()'s codes are the driver's");

// Writes that failed in a row: the first SDFAIL_WRITES_SAID are logged, the others counted, and told
// of in one line when a write works again, the card is started again or its job ends, or
// WRITES_SAID_US after the last one (sdcard_poll()).
#define WRITES_SAID_US 1000000u
static sdfail_writes_t failed_writes;
static uint64_t failed_write_us;        // the last one's time

static __attribute__((noinline)) void say_failed_write(uint32_t sector, uint32_t count,
                                                       block_dev_err_t r) {
    failed_write_us = time_us_64();
    if (sdfail_write_said(&failed_writes, sector, count))
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: writing %lu sectors at %lu failed (%d): %s",
               (unsigned long)count, (unsigned long)sector, (int)r, sdfail_words((int)r));
}

static void failed_writes_end(void) {
    if (failed_writes.held)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: %lu more write%s failed, in sectors %lu to %lu "
               "('sd info' keeps the first failure)", (unsigned long)failed_writes.held,
               failed_writes.held == 1 ? "" : "s",
               (unsigned long)failed_writes.from, (unsigned long)failed_writes.to);
    memset(&failed_writes, 0, sizeof(failed_writes));
}

// The driver's sync: closes a multi-block write it left open (CMD25) and waits for the card. A
// write the layer was told worked may only be on the card once this succeeds (#247, #494), and
// the read-ahead already holds its new sectors: if the sync fails, the card may still have the
// old ones, so the held copies are dropped and the next read asks the card.
static block_dev_err_t card_sync(sd_card_t *c) {
    uint64_t t0 = time_us_64();
    uint32_t khz = spi_get_baudrate(spi.hw_inst) / 1000;    // clock_judge() may slow it
    uint32_t errors = bus_errors();
    block_dev_err_t r = c->sync(c);
    clock_judge(c, errors, r);
    card_timed(t0);                         // with what clock_judge() asked the card, as for a read and a write
    hold_told(c, r);
    if (r != SD_BLOCK_DEVICE_ERROR_NONE) {
        write_failures++;
        if (get_core_num() == 0)
            loophold_fault(&sos_loophold);
        note_first(SDFAIL_SYNC, 0, 0, r, khz);
        readahead_drop(&ra);
    }
    return r;
}

// The card's size, from what init stored: it can't change while the card stays initialized, and
// asking the card again isn't safe. The driver leaves a multi-block write (CMD25) open between
// calls so that contiguous writes can go on; its size query (CMD9) doesn't close it first, so a
// query right after a long write (FatFs's f_mkfs asked again at the end of a format, after writing
// the FATs) lands inside the open write, and the card rejects the next write with nonsense status
// bits (issue #247: FAT32 formats failed with 1572). Only without a stored size is the card asked,
// after closing any open write.
static uint32_t get_num_sectors_cached(sd_card_t *c) {
    if (c->state.sectors)
        return c->state.sectors;
    card_sync(c);
    return lib_get_num_sectors(c);
}

// Long calls (a mount's recovery, the stage sweep, the layout after a format): every block read
// or written is progress, so it feeds the watchdog. In a mount only one that got through does
// (card_wait_progress()).
static bool long_call;              // set on core 0; core 1 never feeds the watchdog

// What a card may keep core 0 waiting while it is started, looked at and mounted (the driver's
// sd_wait_budget()): under the watchdog's 8 s, so that a card that has failed doesn't reset the
// board, at boot least of all, where the mount comes before SSH. The watchdog is fed at the
// beginning and for progress alone: the card started, or a read or write got through. So a long
// recovery on a card that works is never cut, and one that gives nothing is given up in time.
#define CARD_WAIT_MS 7000
// What the quiet retry of every minute gives a card that kept the last try waiting for longer
// (sdcard_mount_retry()). Only waits that end badly or without progress count, so a card that works
// again mounts in it: the SD specification gives a card 1 s to start, and 100 ms for a read. (One as
// slow at writing as it allows, 250 ms a block or more, could be cut in a journal's replay: nothing
// is lost, and the next try with CARD_WAIT_MS goes through.) Once the volume is mounted, what is
// left of the mount has CARD_WAIT_MS: a cut there would not be tried again.
#define CARD_RETRY_WAIT_MS 2000
// ... with the whole of CARD_WAIT_MS again this long after the last such try, for a slower card.
#define CARD_RETRY_FULL_US (10 * 60 * 1000000ull)
#if defined(SOS_WATCHDOG_MS) && SOS_WATCHDOG_MS
_Static_assert(CARD_WAIT_MS + 1000 <= SOS_WATCHDOG_MS, "a card given up before the watchdog");
#endif
static bool wait_limited;           // set and used on core 0 only
static uint32_t wait_ms;            // the limit now or last

static void card_wait_begin(uint32_t ms) {
    wait_limited = true;
    wait_ms = ms;
    sd_wait_budget(ms);
    wdog_feed();
}

static void card_wait_raise(void) {
    if (!wait_limited)
        return;
    if (!sd_wait_spent())               // else the log names the limit that ended a wait
        wait_ms = CARD_WAIT_MS;
    sd_wait_raise(CARD_WAIT_MS);
}

static void card_wait_progress(void) {
    if (get_core_num() != 0 || !wait_limited)
        return;
    sd_wait_progress();
    wdog_feed();
}

// The end of it: said and logged when the card used it up, though a mount may have come through
// (its last part, the owners' step, then met a card that no longer answers). False then.
static bool card_wait_end(shell_t *sh, bool log) {
    bool spent = sd_wait_spent();
    sd_wait_budget(0);
    wait_limited = false;
    if (!spent)
        return true;
    loophold_fault(&sos_loophold);
    if (sh)
        shell_eprintf(sh, "sd: the card kept the board waiting %u s: not waited for any longer\n",
                      (unsigned)(wait_ms / 1000));
    else if (log)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING,
               "sd: the card kept the board waiting %u s: not waited for any longer",
               (unsigned)(wait_ms / 1000));
    return false;
}

// sdcard_short_wait_begin(): over what the SD specification gives a card for a read (100 ms).
#define CARD_SHORT_WAIT_MS 1000

// Outside a mount: what the waits that fail may take of one main-loop pass, whichever calls they are
// in, by the watchdog's clock. A sector that can't be read takes up to 6 s (three tries of 2 s,
// less if the card says so itself), and one pass may read several. A card that works is never cut: only waits
// that fail count, and after one the others still get what the SD specification gives a card.
#define CARD_PASS_MS 7000
#if defined(SOS_WATCHDOG_MS) && SOS_WATCHDOG_MS
_Static_assert(CARD_PASS_MS + 1000 <= SOS_WATCHDOG_MS, "a card given up before the watchdog");
#endif
// So much of it gone: the pass has met a failing card (sdcard_put_off()).
#define CARD_PUT_OFF_MS 1000

// The driver's question: core 1, with a card job, isn't under the watchdog.
uint32_t sd_wait_unfed_hook(void) {
    return get_core_num() == 0 ? wdog_unfed_ms() : SD_WAIT_NO_LIMIT;
}

void sdcard_pass_begin(void) {
    sd_wait_turn(CARD_PASS_MS);
}

bool sdcard_put_off(void) {
    if (sd_wait_turn_failed() < CARD_PUT_OFF_MS)
        return false;
    loop_wake(WAKE_LOOP);
    return true;
}

void sdcard_short_wait_begin(void) {
    // First, with the driver's usual time: a write it left open. The read would stop it, and a stop
    // cut short counts as a write that failed, for a card that was only slow.
    card_sync(&card);
    card_wait_begin(CARD_SHORT_WAIT_MS);
}

void sdcard_short_wait_end(void) {
    card_wait_end(NULL, true);
}

// The card through the driver itself, as the library's glue did it (its glue.c, deleted with
// FatFs): the status (card detect read first), initialization (the driver set up first), and the
// volume's sectors through the block hooks, decrypted or encrypted on an encrypted card.
static bool driver_init(void);

static DSTATUS card_status(void) {
    sd_card_detect(&card);                  // fast: a GPIO read
    return card.state.m_Status;
}

// An erase that never finished (sdcard_hold_erase()): the card is left alone, not initialized
// again (CMD0 into a pending erase may corrupt it) until it is taken out or powered off.
static bool erase_stuck;

static DSTATUS card_initialize(void) {
    if (erase_stuck)
        return STA_NOINIT;
    if (!driver_init())
        return STA_NOINIT;
    DSTATUS st = card_status();
    if (st & STA_NODISK)
        return st;
    st = card.init(&card);
    if (!(st & STA_NOINIT)) {
        card_wait_progress();
        fullcheck_sd_card((const uint8_t *)&card.state.CID);
    }
    return st;
}

static bool card_read(uint8_t *buf, uint32_t sector, uint32_t count) {
    return card.read_blocks(&card, buf, sector, count) == SD_BLOCK_DEVICE_ERROR_NONE;
}

static bool card_write(const uint8_t *buf, uint32_t sector, uint32_t count) {
    return card.write_blocks(&card, buf, sector, count) == SD_BLOCK_DEVICE_ERROR_NONE;
}

static struct { uint32_t writes, reads, sectors, last_sector, last_count; } io_stats;

// `sd format`'s card job while its task runs on core 1: every block it writes is its progress
// and its heartbeat (format_wrote(), with the format below).
static card_job_t *volatile format_job;
static void format_wrote(uint32_t count);

// A card that stopped answering (pulled out, or dead): the block hooks set this on the driver's
// "not there" errors, and the dead mount is dropped at the next safe point (settle_lost(): not
// inside a file system call), so the quiet once-a-minute retry, or the next file command, mounts
// the card afresh when it answers again (#191). A CRC or write error alone doesn't count: those are
// errors on a card that is there.
static bool card_lost;

static int detect_gpio = -1;                // card detect's pin (below); -1: not used
static bool detect_present;                 // its debounced state: a card in the socket

// Card detect is on and says the socket is empty: nothing to initialize or mount (#451).
static bool detect_says_empty(void) {
    return detect_gpio >= 0 && !detect_present;
}

static void note_failure(block_dev_err_t r) {
    if (get_core_num() == 0)
        loophold_fault(&sos_loophold);      // a part of the main loop held by this isn't excused
    if (detect_gpio >= 0)
        return;                             // the switch says whether the card is there
    if (r & (SD_BLOCK_DEVICE_ERROR_NO_RESPONSE | SD_BLOCK_DEVICE_ERROR_NO_DEVICE |
             SD_BLOCK_DEVICE_ERROR_NO_INIT))
        card_lost = true;
}

// A read that failed goes into the log once: the same sectors read again and again (a scheduled
// task's file, a page asked for each minute) would fill it. Each is counted all the same (`sd info`,
// failed_reads). Kept for the first READS_SAID places since the last mount that worked; the ones
// after those are only counted, and one line says so.
#define READS_SAID 8
static struct {
    uint32_t at[READS_SAID];
    unsigned n;
    bool more;
    bool kept;                              // settle_lost()'s line
} reads_said;

static void say_failed_read(uint32_t sector, uint32_t count, block_dev_err_t r) {
    for (unsigned i = 0; i < reads_said.n; i++)
        if (reads_said.at[i] == sector)
            return;
    if (reads_said.n < READS_SAID) {
        reads_said.at[reads_said.n++] = sector;
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: reading %lu sectors at %lu failed (%d)%s",
               (unsigned long)count, (unsigned long)sector, (int)r,
               r == SD_BLOCK_DEVICE_ERROR_READ ? ": the card can't read them" : "");
    } else if (!reads_said.more) {
        reads_said.more = true;
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: more reads fail elsewhere on the card: from "
               "here they are only counted ('sd info')");
    }
}

static block_dev_err_t read_blocks_logged(sd_card_t *c, uint8_t *buf, uint32_t sector,
                                          uint32_t count) {
    uint64_t t0 = time_us_64();
    uint32_t errors = bus_errors(), khz = spi_get_baudrate(spi.hw_inst) / 1000;
    block_dev_err_t r = lib_read_blocks(c, buf, sector, count);
    clock_judge(c, errors, r);
    card_timed(t0);
    io_stats.reads++;
    if (r == SD_BLOCK_DEVICE_ERROR_NONE) {
        card_wait_progress();
        SDSTAT_COUNT(sectors_read, count);
        sdfail_worked(&sdstat.failed, SDFAIL_READ);
    } else {
        SDSTAT_COUNT(failed_reads, 1);
        sdstat.last_error = (int)r;
        note_first(SDFAIL_READ, sector, count, r, khz);
        say_failed_read(sector, count, r);
        note_failure(r);
    }
    return r;
}

#ifdef SOS_TEST_COMMANDS
static block_dev_err_t fault_fire(sd_card_t *c, sdfault_action_t a, uint32_t sector,
                                  uint32_t count);
#endif

static bool layer_writing;              // write_blocks_layer() is writing: it updates `ra` itself

static block_dev_err_t write_blocks_fed(sd_card_t *c, const uint8_t *buf, uint32_t sector,
                                        uint32_t count) {
    // A write from outside the layer (an encryption header, a format's first sectors): the
    // read-ahead can't tell which volume sectors it changed, so it forgets them all.
    if (!layer_writing)
        readahead_drop(&ra);
    // The card's DMA is given SRAM only: what lies below it in the address map, a constant in flash
    // (a block of zeros), is copied first, a sector at a time. PSRAM is below too, but has its own
    // buffer (sdcard_volume_write()).
    if ((uintptr_t)buf < SRAM_BASE) {
        static uint8_t sector_buf[SDCRYPT_SECTOR];
        for (uint32_t i = 0; i < count; i++) {
            memcpy(sector_buf, buf + i * SDCRYPT_SECTOR, sizeof(sector_buf));
            block_dev_err_t r = write_blocks_fed(c, sector_buf, sector + i, 1);
            if (r != SD_BLOCK_DEVICE_ERROR_NONE)
                return r;
        }
        return SD_BLOCK_DEVICE_ERROR_NONE;
    }
#ifdef SOS_TEST_COMMANDS
    sdfault_action_t fault = sdfault_write();      // `sd fault`: test builds only
    if (fault != SDFAULT_PASS) {
        block_dev_err_t f = fault_fire(c, fault, sector, count);
        write_failures++;
        SDSTAT_COUNT(failed_writes, 1);     // as the file system sees it
        sdstat.last_error = (int)f;
        note_first(SDFAIL_WRITE, sector, count, f, spi_get_baudrate(spi.hw_inst) / 1000);
        return f;
    }
#endif
    uint64_t t0 = time_us_64();
    uint32_t errors = bus_errors(), khz = spi_get_baudrate(spi.hw_inst) / 1000;
    block_dev_err_t r = lib_write_blocks(c, buf, sector, count);
    clock_judge(c, errors, r);
    hold_told(c, r);
    card_timed(t0);
    io_stats.writes++;
    io_stats.sectors += count;
    io_stats.last_sector = sector;
    io_stats.last_count = count;
    if (long_call && !wait_limited && get_core_num() == 0)
        wdog_feed();                        // core 0's: a card job on core 1 doesn't feed it
    if (format_job && get_core_num() == 1)
        format_wrote(count);
    if (r == SD_BLOCK_DEVICE_ERROR_NONE) {
        card_wait_progress();
        SDSTAT_COUNT(sectors_written, count);
        // Not in a format: lwext4 lets go of its blocks after the write that ended it, and one of
        // those may work.
        if (!format_job)
            sdfail_worked(&sdstat.failed, SDFAIL_WRITE);
        if (failed_writes.said)
            failed_writes_end();
    } else {
        write_failures++;
        SDSTAT_COUNT(failed_writes, 1);
        sdstat.last_error = (int)r;
        note_first(SDFAIL_WRITE, sector, count, r, khz);
        say_failed_write(sector, count, r);
        note_failure(r);
    }
    return r;
}

// --- encryption (see files/sdcrypt.h) ----------------------------------------------------------
//
// Between the file system and the driver: on an encrypted card, the volume's sector n is the
// card's sector n + SDCRYPT_OFFSET, decrypted after reading and encrypted before writing. The
// kind of card is found at each mount (detect()).

static enum {
    KIND_UNKNOWN,           // not mounted since the card was (re)initialized
    KIND_PLAIN,
    KIND_ENCRYPTED,         // the layer is on
    KIND_LOCKED,            // encrypted, but this board's card key doesn't open it (or there is none)
    KIND_UNSUPPORTED,       // encrypted in a format this firmware doesn't know
} card_kind;
static uint8_t card_id[SDCRYPT_ID_LEN];

// The sectors encrypted at a time before they are written. On the Plus 2 W a PSRAM buffer's reads
// go through the same buffer (vol_sram()), and each chunk of a read is a command of its own: 8, an
// ext4 block. The Pico 2 W has no PSRAM, so only writes use it, and the driver goes on with the
// same write command from chunk to chunk: 4, for 2 KB of SRAM less and long writes that
// take about 5 % longer (docs/design/ext4.md §5.3).
#if SOS_BOARD_PLUS2
#define CRYPT_SECTORS 8
#define CRYPT_STATE_KB "7.5"
#else
#define CRYPT_SECTORS 4
#define CRYPT_STATE_KB "5.5"
#endif
_Static_assert(CRYPT_SECTORS >= 2, "open_card() reads two headers into it, and the driver ends the "
               "write command at a chunk of one sector");

// The layer's working memory, CRYPT_STATE_KB, on the heap (HEAP_FILES) only while it's needed: for
// the moment it takes to look at a card's header, and from then on if the card is encrypted, until
// it is unmounted, taken out or reformatted. A board with a plain card, or none, doesn't hold
// it. KIND_ENCRYPTED implies it is there.
typedef struct {
    sdcrypt_t crypt;
    uint8_t buf[CRYPT_SECTORS * SDCRYPT_SECTOR];    // sectors encrypted before writing; header sectors
} crypt_state_t;
static crypt_state_t *cs;

static bool crypt_alloc(void) {
    if (!cs)        // the card's key: secret (psram.md §3.3)
        cs = heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, sizeof(*cs));
    return cs != NULL;
}

static void crypt_free(void) {
    if (!cs)
        return;
    sdcrypt_stop(&cs->crypt);
    sdcrypt_wipe(cs, sizeof(*cs));          // it held the card's key
    heap_release(HEAP_FILES, cs);
    cs = NULL;
}

static bool repair_header;      // opened from the backup: rewrite sector 0 once the volume mounts

// --- read-ahead (files/readahead.h, #1007) ------------------------------------------------------
//
// Above decryption: it holds what the volume's sectors read as. Its 4 KB come from HEAP_FILES when
// the card is mounted (ra_mounted(), leaving the heap's reserve), and go back, wiped, with the
// layer's own memory (crypt_off(): unmount, card lost, format, a refused card). It starts over
// whenever the card's kind or the mount changes, so no other card's or mount's sectors are ever
// answered. Reads while unmounted (a card job's hold) go a sector at a time, as before.

static uint32_t mount_generation;   // counts mounts, for sdcard_generation()
static int ra_kind = -1;            // the card_kind and mount `ra` holds sectors of
static uint32_t ra_generation;
static block_dev_err_t ra_err;      // the last fetch's error, for read_ahead()

// A plain card's SRAM buffer for the ext4 backend's PSRAM buffers (sdcard_volume_read()), from
// the mount on a board with PSRAM until the layer's memory goes (crypt_off()). An encrypted card
// uses the layer's own (cs->buf).
#define VOL_BOUNCE 4096u
static uint8_t *vol_bounce;

static void ra_off(void) {
    if (ra.buf)
        sdcrypt_wipe(ra.buf, READAHEAD_BYTES);  // decrypted sectors, on an encrypted card
    heap_release(HEAP_FILES, ra.buf);
    readahead_init(&ra);
    ra_kind = -1;
    heap_release(HEAP_FILES, vol_bounce);       // a plain card's sectors: nothing secret
    vol_bounce = NULL;
}

// The card was mounted: the buffer, taken now rather than at the first scan so it doesn't pin the
// middle of the heap later. Without the memory, reads go a sector at a time.
static void ra_mounted(void) {
    if (!ra.buf)    // DMA target (psram.md §3.2)
        ra.buf = heap_alloc_reserved_in(HEAP_FILES, HEAP_INTERNAL, READAHEAD_BYTES);
}

static bool in_psram(const void *p) {
    return heap_pool_ready(HEAP_POOL_PSRAM) && heap_pool_of(p) == HEAP_POOL_PSRAM;
}

// The SRAM buffer a PSRAM buffer goes through, and its sectors; NULL when there is none.
static uint8_t *vol_sram(uint32_t *sectors) {
    if (card_kind == KIND_ENCRYPTED && cs) {
        *sectors = CRYPT_SECTORS;
        return cs->buf;
    }
    *sectors = VOL_BOUNCE / BOUNCE_SECTOR;
    // Taken at mount (vol_open()); again here if the layer let it go since (a reinitialized
    // card turns the layer off and on), so that a mounted card isn't cut off from PSRAM.
    if (!vol_bounce)
        vol_bounce = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, VOL_BOUNCE);
    return vol_bounce;
}

// Taken before the backend mounts the card: a plain card on a board with PSRAM gets its SRAM
// buffer (DMA target, psram.md §3.2). False when there's no memory for it.
static bool vol_open(void) {
    if (card_kind == KIND_ENCRYPTED || !heap_pool_ready(HEAP_POOL_PSRAM) || vol_bounce)
        return true;
    vol_bounce = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, VOL_BOUNCE);
    return vol_bounce != NULL;
}

static void crypt_off(void) {
    ra_off();
    fs_card_event(FS_CARD_OFF);         // every path that remounts or rewrites passes here
    crypt_free();
    card_kind = KIND_UNKNOWN;
    repair_header = false;
}

// The volume's sectors, read from the card and decrypted on an encrypted card.
static block_dev_err_t read_volume(sd_card_t *c, uint8_t *buf, uint32_t sector, uint32_t count) {
    block_dev_err_t r;
    if (card_kind != KIND_ENCRYPTED) {
        r = read_blocks_logged(c, buf, sector, count);
    } else {
        r = read_blocks_logged(c, buf, sector + SDCRYPT_OFFSET, count);
        if (r == SD_BLOCK_DEVICE_ERROR_NONE && !sdcrypt_decrypt(&cs->crypt, buf, sector, count))
            r = SD_BLOCK_DEVICE_ERROR_UNSUPPORTED;
    }
    return r;
}

static bool ra_fetch(void *ctx, uint8_t *buf, uint32_t sector, uint32_t count) {
    ra_err = read_volume(ctx, buf, sector, count);
    return ra_err == SD_BLOCK_DEVICE_ERROR_NONE;
}

// A read through the read-ahead: the single-sector ones of a mounted card (read_blocks_layer()).
// Its own function, not inlined, so that the reads that go straight to the card don't carry its
// frame.
__attribute__((noinline))
static block_dev_err_t read_ahead(sd_card_t *c, uint8_t *buf, uint32_t sector, uint32_t count) {
    if (ra_kind != (int)card_kind || ra_generation != mount_generation) {
        readahead_drop(&ra);
        ra.failed = false;                  // a new mount tries read-ahead again
        ra_kind = (int)card_kind;
        ra_generation = mount_generation;
    }
    uint32_t off = card_kind == KIND_ENCRYPTED ? SDCRYPT_OFFSET : 0;
    ra.limit = c->state.sectors > off ? c->state.sectors - off : 0;
    ra_err = SD_BLOCK_DEVICE_ERROR_NONE;
    if (readahead_read(&ra, buf, sector, count, ra_fetch, c))
        return SD_BLOCK_DEVICE_ERROR_NONE;
    return ra_err != SD_BLOCK_DEVICE_ERROR_NONE ? ra_err : SD_BLOCK_DEVICE_ERROR_NO_DEVICE;
}

static block_dev_err_t read_blocks_layer(sd_card_t *c, uint8_t *buf, uint32_t sector,
                                         uint32_t count) {
    if (card_kind == KIND_LOCKED || card_kind == KIND_UNSUPPORTED)
        return SD_BLOCK_DEVICE_ERROR_NO_DEVICE;
#ifdef SOS_TEST_COMMANDS
    // `sd fault read`: the nth read request the file system makes fails, as asked, whether
    // or not the read-ahead holds it, and the card isn't read: what the caller sees (health.md
    // §9.9). The read-ahead isn't touched, so the reads after it behave as they would have.
    if (sdfault_read()) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: fault: reading %lu sectors at %lu failed "
               "on purpose, the card not read (sd fault)", (unsigned long)count,
               (unsigned long)sector);
        SDSTAT_COUNT(failed_reads, 1);
        sdstat.last_error = (int)SD_BLOCK_DEVICE_ERROR_CRC;
        note_first(SDFAIL_READ, sector, count, SD_BLOCK_DEVICE_ERROR_CRC,
                   spi_get_baudrate(spi.hw_inst) / 1000);
        clock_judge(c, bus_errors(), SD_BLOCK_DEVICE_ERROR_CRC);   // as the card's own would be
        return SD_BLOCK_DEVICE_ERROR_CRC;
    }
#endif
    // lwext4 reads metadata a block at a time through its cache: those reads, and every other
    // of more than a sector, go straight to the card, as deep as they were without read-ahead
    // (core 0's stack, docs/design/ext4.md §9.5). The read-ahead only ever acts on a request
    // for one sector (answering it, or reading up to 8 for it), so it misses nothing: a failed
    // read drops what it holds, as it would there. File data that isn't a whole block lwext4
    // reads in whole sectors, past its cache: a file read 512 bytes at a time is one sector per
    // call, in sequence, and those go through the read-ahead (decision §12, 49). It has its
    // buffer only while a card is mounted (ra_mounted()): the single-sector reads before that
    // (the mount's own, `sd format`'s, a card job's) go straight to the card too.
    block_dev_err_t r;
    if (count == 1 && ra.buf) {
        r = read_ahead(c, buf, sector, count);
    } else {
        r = read_volume(c, buf, sector, count);
        if (r != SD_BLOCK_DEVICE_ERROR_NONE)
            readahead_drop(&ra);
    }
    if (long_call && !wait_limited && get_core_num() == 0)
        wdog_feed();                        // a long call: progress
    return r;
}

// The volume's sectors, encrypted on an encrypted card.
static block_dev_err_t write_volume(sd_card_t *c, const uint8_t *buf, uint32_t sector,
                                    uint32_t count) {
    if (card_kind != KIND_ENCRYPTED)
        return write_blocks_fed(c, buf, sector, count);
    // The caller's buffer must not change: encrypt into
    // cs->buf, a chunk at a time.
    while (count) {
        uint32_t n = count < CRYPT_SECTORS ? count : CRYPT_SECTORS;
        if (count - n == 1 && n > 2)
            n--;                        // not one sector left over: it would be a command of its own
        if (!sdcrypt_encrypt(&cs->crypt, cs->buf, buf, sector, n))
            return SD_BLOCK_DEVICE_ERROR_UNSUPPORTED;
        block_dev_err_t r = write_blocks_fed(c, cs->buf, sector + SDCRYPT_OFFSET, n);
        if (r != SD_BLOCK_DEVICE_ERROR_NONE)
            return r;
        buf += n * SDCRYPT_SECTOR;
        sector += n;
        count -= n;
    }
    return SD_BLOCK_DEVICE_ERROR_NONE;
}

static block_dev_err_t write_blocks_layer(sd_card_t *c, const uint8_t *buf, uint32_t sector,
                                          uint32_t count) {
    if (card_kind == KIND_LOCKED || card_kind == KIND_UNSUPPORTED)
        return SD_BLOCK_DEVICE_ERROR_NO_DEVICE;
    layer_writing = true;
    block_dev_err_t r = write_volume(c, buf, sector, count);
    layer_writing = false;
    if (r == SD_BLOCK_DEVICE_ERROR_NONE)
        readahead_wrote(&ra, buf, sector, count);   // held copies read as the card does now
    else
        readahead_drop(&ra);                        // the card may hold the old or the new
    return r;
}

static uint32_t get_num_sectors_layer(sd_card_t *c) {
    uint32_t n = get_num_sectors_cached(c);
    if (card_kind == KIND_ENCRYPTED)
        return n > SDCRYPT_OFFSET ? n - SDCRYPT_OFFSET : 0;
    return n;
}

static void hex(char *out, const uint8_t *p, unsigned n) {
    for (unsigned i = 0; i < n; i++)
        snprintf(out + 2 * i, 3, "%02x", p[i]);
}

static const char *kind_why;    // why a locked or unsupported card can't be used
// Why the last mount attempt refused the card's volume (the backend's words, fs_mount()'s
// `refusal`), or NULL: `sd info` says it. Cleared at every mount attempt.
static const char *refused_kind;
// The mounted volume's kind ("ext4"), as the mount said: `sd info` and the health state.
static const char *mounted_kind = "";
// The refusal was logged since the card was last initialized for real: a mount without a shell
// (the log writer's retry, every minute) logs it once per card, not at every try.
static bool refused_logged;

// The card is locked because the board had no card key when it was looked at (no owner secret
// yet). That can change without the card changing: mount() looks again once there is one.
static bool locked_without_key;
// The card couldn't be looked at for lack of memory (crypt_alloc, or the cipher's state while
// opening its header): mount() looks again.
static bool locked_no_memory;

// Read the card's sector 0 and backup header (into cs->buf, which isn't in use outside a
// write; the caller has allocated it) and open them with this board's card key (sdcrypt_card_open has the rules). The card must be
// initialized. Fills `info` on SDCRYPT_OK; *from_backup says the backup opened it. CARD_UNREAD:
// neither sector could be read, so nothing is known of the card.
#define CARD_UNREAD (-1)
static int open_card(sdcrypt_info_t *info, bool *from_backup) {
    uint8_t *primary = cs->buf, *backup = cs->buf + SDCRYPT_SECTOR;
    // An unreadable sector 0 is what the backup header is for (#561): it can still open the
    // card, and repair_after_mount() writes sector 0 again from it.
    bool have_primary = read_blocks_logged(&card, primary, 0, 1) == SD_BLOCK_DEVICE_ERROR_NONE;
    bool have_backup = read_blocks_logged(&card, backup, SDCRYPT_BACKUP, 1) ==
                       SD_BLOCK_DEVICE_ERROR_NONE;
    if (!have_primary && !have_backup) {
        memset(info, 0, sizeof(*info));
        return CARD_UNREAD;
    }
    // The card key only for a header: a plain card is told apart without it.
    bool header = (have_primary && sdcrypt_is_header(primary)) ||
                  (have_backup && sdcrypt_is_header(backup));
    uint8_t key[CARDKEY_LEN] = {0};
    cardkey_result_t k = header ? cardkey_load(key) : CARDKEY_NONE;
    if (k == CARDKEY_NO_MEMORY) {
        memset(info, 0, sizeof(*info));
        return SDCRYPT_NO_MEMORY;
    }
    int r = sdcrypt_card_open(have_primary ? primary : NULL, have_backup ? backup : NULL,
                              k == CARDKEY_OK ? key : NULL, info, from_backup);
    sdcrypt_wipe(key, sizeof(key));
    return r;
}

// After a mount through the layer succeeded on a card opened from its backup header: the volume
// is really there, so sector 0 can be rewritten from the backup. (Not at detection: a card this
// device once encrypted and then reused elsewhere can keep an old backup at 4096, and its
// sector 0 must not be overwritten on that evidence alone.)
static void repair_after_mount(void) {
    if (!repair_header)
        return;
    repair_header = false;
    // Only after a mount through the layer, so the card is encrypted and cs is there.
    bool fixed = read_blocks_logged(&card, cs->buf, SDCRYPT_BACKUP, 1) == SD_BLOCK_DEVICE_ERROR_NONE &&
                 sdcrypt_is_header(cs->buf) &&
                 write_blocks_fed(&card, cs->buf, 0, 1) == SD_BLOCK_DEVICE_ERROR_NONE;
    sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING,
           "sd: the card's header was damaged; %s from its backup copy",
           fixed ? "rewrote it" : "using it (rewriting sector 0 failed)");
}

// A card that can't be looked at for lack of memory. Not known to be plain, so not usable as
// one: an encrypted card read without the layer looks like a card with no filesystem. Logged
// when it starts, not at every try: a mount is tried again while memory is short (by hand, or by
// anything that remounts on a timer).
static void no_memory(const char *why, bool *logged) {
    card_kind = KIND_LOCKED;
    locked_no_memory = true;
    kind_why = why;
    if (!*logged)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: %s", kind_why);
    *logged = true;
}

// Find out what kind of card this is, and turn the layer on for an encrypted one. Runs after
// every card initialization (init_layer), and at mount if the kind isn't known. A card that
// can't be used is logged once here; mount() tells the shell each time.
static void detect(void) {
    crypt_off();
    kind_why = NULL;
    repair_header = false;
    locked_without_key = false;
    locked_no_memory = false;
    static bool no_memory_logged;
    if (!crypt_alloc()) {
        no_memory("not enough memory to look at the card (" CRYPT_STATE_KB " KB): free some and try again",
                  &no_memory_logged);
        return;
    }
    sdcrypt_info_t info;
    bool from_backup;
    int r = open_card(&info, &from_backup);
    if (r == SDCRYPT_NO_MEMORY) {
        crypt_free();
        no_memory("not enough memory to open the card's header (1 KB): free some and try again",
                  &no_memory_logged);
        return;
    }
    no_memory_logged = false;
    if (r == CARD_UNREAD) {
        crypt_free();                       // KIND_UNKNOWN: looked at again at the next try
        return;
    }
    if (r == SDCRYPT_PLAIN) {
        card_kind = KIND_PLAIN;
    } else if (r == SDCRYPT_OK && sdcrypt_start(&cs->crypt, info.data_key)) {
        memcpy(card_id, info.card_id, sizeof(card_id));
        card_kind = KIND_ENCRYPTED;
        repair_header = from_backup;
    } else if (r == SDCRYPT_UNSUPPORTED) {
        card_kind = KIND_UNSUPPORTED;
        kind_why = "the card is encrypted in a format this firmware doesn't know";
    } else {
        card_kind = KIND_LOCKED;
        locked_without_key = r == SDCRYPT_NO_DEVKEY;
        kind_why = r == SDCRYPT_OLD_WRAP
            ? "the card was encrypted by older firmware, under a key this firmware doesn't use: "
              "reformat it (`sd format`), or read it on a PC with the key shown at its format"
            : r == SDCRYPT_NO_DEVKEY
            ? (cardkey_possible()
                   ? "the card is encrypted, and this board has no owner secret to open cards "
                     "with yet (it has not been set up)"
                   : "the card is encrypted, and this board has no key for cards (see `rootsecret`)")
            : "the card is encrypted under another board's key, or this board's configuration "
              "was erased since it was formatted (or both header copies are damaged)";
    }
    sdcrypt_wipe(&info, sizeof(info));
    if (card_kind != KIND_ENCRYPTED)
        crypt_free();                       // only an open encrypted card keeps the memory
    if (kind_why)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: %s", kind_why);
}

// Every card initialization finds the card's kind again, so the layer always matches the card
// that's in, however it was reinitialized (a mount, or the driver after an error).
static DSTATUS (*lib_init)(sd_card_t *);

static DSTATUS init_layer(sd_card_t *c) {
    // init runs on every card_initialize(), also when the card is already up: detect only on a
    // real initialization (or if the kind was forgotten), so a locked card is logged once per
    // insertion rather than at every try.
    bool was_up = !(c->state.m_Status & STA_NOINIT);
    if (!was_up) {
        refused_logged = false;             // another card, perhaps: its refusal is logged again
        // A real initialisation: the `sd-bus` window starts again, with this one's own errors.
        failed_writes_end();
        memset(&sdstat.since_init, 0, sizeof(sdstat.since_init));
        sdstat.inits++;
        sdstat.init_at_s = (uint32_t)(time_us_64() / 1000000);
        spi.baud_rate = clock_khz() * 1000u;
    }
    sdstat_initialising = true;
    DSTATUS st = lib_init(c);
    // The driver goes to the card's clock only once the card has answered at 400 kHz. A start that
    // failed after that, over 25 MHz, failed at the clock: once more, at 25. If that fails too it
    // wasn't the clock, and the next start tries the clock asked for again.
    if (!was_up && (st & STA_NOINIT) && !(st & STA_NODISK) && clock_is_over()) {
        uint32_t asked = spi.baud_rate, was = spi_get_baudrate(spi.hw_inst);
        spi.baud_rate = CLOCKS_LIMIT_SD_KHZ * 1000u;
        st = lib_init(c);
        spi.baud_rate = asked;
        if (!(st & STA_NOINIT))
            clock_slowed(was / 1000, "the card didn't start");
    }
    sdstat_initialising = false;
    if (!was_up) {
        sdstat.last_init_failed = (st & STA_NOINIT) != 0;
        if (sdstat.last_init_failed)
            sdstat.init_fails++;
        else
            sdstat.ever_ok = true;
    }
    if (st & STA_NOINIT) {
        crypt_off();
        c->state.sectors = 0;               // no card: its size isn't known (sd format's test)
    } else if (!was_up || card_kind == KIND_UNKNOWN)
        detect();
    return st;
}

static bool driver_init(void) {
    static bool ready;
    if (!ready && sd_init_driver()) {
        lib_write_blocks = card.write_blocks;   // set by sd_init_driver()
        card.write_blocks = write_blocks_layer;
        lib_read_blocks = card.read_blocks;
        card.read_blocks = read_blocks_layer;
        lib_get_num_sectors = card.get_num_sectors;
        card.get_num_sectors = get_num_sectors_layer;
        lib_init = card.init;
        card.init = init_layer;
        fs_card_event(FS_CARD_UP);
        ready = true;
    }
    return ready;
}

// --- shell command -----------------------------------------------------------------------------

static const char *card_type(void) {
    switch (card.state.card_type) {
    case SDCARD_V1:   return "SDSC (v1)";
    case SDCARD_V2:   return "SDSC (v2)";
    case SDCARD_V2HC: return "SDHC/SDXC";
    default:          return "unknown";
    }
}

// The card as its initialization read it: the CID, and the size from the CSD (state.sectors,
// the whole card, encryption header included). Neither needs the volume or the header, so a card
// that can't be opened has them too: the questions and `sd info` name the card by them (#663).
// Nothing if the card isn't initialized now. `how`: CARD_SAY_INFO for `sd info`'s lines,
// CARD_SAY_ASK for the one line before a question.
enum { CARD_SAY_INFO, CARD_SAY_ASK };

static void say_card(shell_t *sh, int how, bool opened) {
    if (!card.state.sectors)
        return;
    char id[CARDID_TEXT_MAX], size[CARDID_TEXT_MAX];
    cardid_text((const uint8_t *)&card.state.CID, id, sizeof(id));
    cardid_size_text(card.state.sectors, size, sizeof(size));
    if (how == CARD_SAY_ASK) {
        shell_printf(sh, "The card: %s, %s.\n", id, size);
        return;
    }
    if (!opened)                            // cmd_info's own card: line isn't shown then
        shell_printf(sh, "card:   %s, %s (not opened)\n", card_type(), size);
    shell_printf(sh, "id:     %s\n", id);
}

static void sweep_say(const char *line, void *arg) {
    (void)arg;
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: %s", line);
}

// The mount a format makes (format_after()): its owners' step waits for the layout.
static bool formatting;
static void owners_step(void);

// The card is held, unmounted, by a card job (sdcard_hold_begin()): nothing else may reach the
// card, so nothing mounts it, and the other `sd` commands refuse.
static bool checking;
// Why the card can't be reached now that `checking` is set: the card job's hold (card-jobs.md
// §5.6). Below the hold.
static const char *busy_msg(void);
// "<job> running" while a card job holds the card, else NULL.
static const char *hold_busy(void);

typedef enum {
    CARD_READY,         // initialized; the layer matches the card (plain, or encrypted and open),
                        // or is off for one whose first sectors can't be read (KIND_UNKNOWN)
    CARD_NONE,          // no card (initialization failed)
    CARD_REFUSED,       // locked or unsupported: kind_why says why (told to `sh` when there is one)
} card_open_t;

// Initialize the card if it isn't and find its kind, with the retries a mount gets: a card
// locked for lack of a key is looked at again once there is one, one locked for lack of memory
// is tried again, and one whose kind was forgotten is detected again. Afterwards card_read()
// reads the volume (decrypted on an encrypted card). Used by mount() and by a card job's hold in
// Volume mode.
static card_open_t card_open(shell_t *sh) {
    if (detect_says_empty())
        return CARD_NONE;                   // no init attempt, no driver error lines (#451)
    if (card_initialize() & STA_NOINIT)
        return CARD_NONE;
    bool again = false;                     // (an unknown kind was looked at just now)
    if (card_kind == KIND_LOCKED && locked_without_key) {
        // The board has been set up since (it has an owner secret now): the answer, or at
        // least the reason, may be different.
        uint8_t key[CARDKEY_LEN];
        again = cardkey_load(key) != CARDKEY_NONE; // or no memory now: detect() says so
        sdcrypt_wipe(key, sizeof(key));
    }
    if (card_kind == KIND_LOCKED && locked_no_memory)
        again = true;                       // there may be memory now
    if (again)
        detect();
    if (card_kind == KIND_LOCKED || card_kind == KIND_UNSUPPORTED) {
        if (sh && locked_no_memory)
            shell_eprintf(sh, "sd: %s\n", kind_why);
        else if (sh)
            shell_eprintf(sh, "sd: %s; `sd format` erases it for use here%s\n", kind_why,
                          detect_gpio < 0 ? " (if another card was put in: `sd mount`)" : "");
        return CARD_REFUSED;
    }
    return CARD_READY;
}

static uint64_t last_mount_us;          // when the last mount attempt ended

uint64_t sdcard_last_mount_us(void) {
    return last_mount_us;
}

static bool last_mount_no_card;         // the last mount found no card (sdcard_last_mount_no_card)

// Set by `sd unmount` (the card is about to come out) and by the end of a card job. While it is
// set nothing mounts the card: not a file command, SFTP, Lua, mail, TLS or the log writer (#766).
// Cleared only by an act on the card in the socket: `sd mount`, a card put in (card
// detect), or a confirmed `sd format`.
static bool unmounted_by_hand;
// What set it, for the refusal: "sd unmount", the card job ("sd scan", ...).
static const char *by_hand_cause = "sd unmount";
#define BY_HAND_FMT "the card was unmounted by '%s': 'sd mount' as root mounts " \
                    "it again"

// Leave the unmounted card as `sd unmount` does: its key forgotten, and initialized afresh at
// the next mount, so that a card reseated or swapped meanwhile is read again (its CID, its kind).
// The volume must already be let go (fs_unmount()) and `mounted` false.
static void forget_card(void) {
    crypt_off();
    card.state.m_Status |= STA_NOINIT;
    card.state.sectors = 0;
}

bool sdcard_last_mount_no_card(void) {
    return last_mount_no_card;
}

bool sdcard_kept_unmounted(void) {
    return unmounted_by_hand || checking;
}

// Why the card is read-only until the next mount (fs_ext4_read_only(); decisions 32 to 34): for
// `sd check`, `sd info` and the log line.
static const char *ro_words(fs_ext4_ro_t ro) {
    switch (ro) {
    case FS_EXT4_RO_WRITE_ERROR:     return "a write to the card failed";
    case FS_EXT4_RO_REFUSED_PARTWAY: return "out of memory partway through a change";
    case FS_EXT4_RO_DAMAGE:          return "damage found while changing the card";
    default:                         return "?";
    }
}

// What the ext4 backend counts, logged from the poll, each once per mount when it starts, but the
// wait for memory each time it begins (the
// layer never writes the log, §4.6): read-only after an error, the cache dropped unwritten while
// read-only, a long removal held back, a group of calls lost with the error (decision 45: the
// calls had returned, and a commit made by the poll has no caller to tell). Looked at before a
// lost card is settled, so a card that went read-only as it was pulled out still says so.
static void ext4_logs(void) {
    static fs_card_t seen;                  // the mount the flags below are for
    static bool ro_logged, drained_logged, held_logged, lost_logged, late_logged;
    fs_card_t now = fs_card_id();           // 0 while unmounted: the last mount's state stays
    if (now && now != seen) {
        seen = now;
        ro_logged = drained_logged = held_logged = lost_logged = late_logged = false;
    }
    bool late = fs_ext4_group_late();       // each time it begins, not once a mount
    if (late && !late_logged)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: the last writes wait for free memory to be "
               "committed; tried again until there is some");
    late_logged = late;
    fs_ext4_group_stats_t gs = fs_ext4_group_stats();
    if ((gs.lost_bytes || gs.lost_changes) && !lost_logged) {
        // A card goes read-only once per mount, so the loss is whole when it is first seen.
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: not saved: the last %llu KB written and %lu "
               "other change%s (files made, removed or renamed since the last commit)",
               (unsigned long long)((gs.lost_bytes + 1023) / 1024),
               (unsigned long)gs.lost_changes, gs.lost_changes == 1 ? "" : "s");
        lost_logged = true;
    }
    fs_ext4_ro_t ro = fs_ext4_read_only();
    if (ro != FS_EXT4_WRITABLE && !ro_logged) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: the card is read-only until the next mount: %s",
               ro_words(ro));
        ro_logged = true;
    }
    if (fs_ext4_drained() && !drained_logged) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: read-only card: %lu blocks of changes were "
               "dropped unwritten to make room for reads", (unsigned long)fs_ext4_dropped());
        drained_logged = true;
    }
    if (fs_ext4_removal_refused() > 0 && !held_logged) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: removing a long file in the background is "
               "held back (out of memory or a card error); it goes on when it can");
        held_logged = true;
    }
}

// A long file's removal goes on a step at a time (fs_background(), decision 29): a step every
// EXT4_STEP_US at most, however often the loop comes round, so the loop's other work runs
// between them. The backend's own back-off after a refusal counts these calls.
//
// The same call commits a group of writes that has reached its age (docs/design/ext4.md §16),
// and that doesn't wait for a removal's pace: between steps the group is committed by itself.
// While one is open the next pass comes no later than its age; one opened later in this pass
// is seen by the next, which the loop's cap brings within 100 ms.
#define EXT4_STEP_US 10000u

static void ext4_background(void) {
    static uint64_t next_us;
    if (!card.state.mounted || checking)
        return;
    uint64_t now = time_us_64();
    if (now < next_us) {
        loop_due(next_us);
        if (fs_ext4_group_wait_ms() == 0)
            (void)fs_sync_all();            // a failure is the read-only card's, logged above
    } else {
        bool more = false;
        fs_background(&more);
        if (more) {
            // Refused steps in a row wait longer, by time too (10 ms doubling, up to 5 s), so a
            // refusal that lasts (a bad sector, memory held) doesn't wake the loop 100 times a
            // second.
            uint32_t refused = fs_ext4_removal_refused();
            uint64_t wait = (uint64_t)EXT4_STEP_US << (refused < 9 ? refused : 9);
            if (wait > 5000000u)
                wait = 5000000u;
            // One that held the loop for long (a card that gives no answer) waits ten times that.
            uint64_t end = time_us_64();
            if (refused && end - now >= 1000000u)
                wait = 10 * (end - now);
            next_us = end + wait;
            loop_due(next_us);
        }
    }
    uint32_t group_ms = fs_ext4_group_wait_ms();
    if (group_ms != UINT32_MAX)
        loop_due(now + (uint64_t)(group_ms ? group_ms : 1) * 1000u);
}

// A volume the backend refused (FS_MOUNT_REFUSED), with the backend's words for it: the mount's
// message, and `sd info`'s volume line. ext4 of another shape than `sd format` makes
// (fs/ext4_shape.h, docs/design/ext4.md §5.5): what differs, and the way out.
#define REFUSED_FMT "sd: the card's ext4 volume isn't one SOS makes (%s): 'sd format' on the " \
                    "console erases and formats it"
#define REFUSED_INFO "volume: ext4 (not used: %s)\n"

static bool mount_in_time(shell_t *sh) {
    if (unmounted_by_hand) {
        if (sh)
            shell_eprintf(sh, BY_HAND_FMT "\n", by_hand_cause);
        return false;
    }
    uint64_t t0 = time_us_64();
    refused_kind = NULL;
    card_open_t open = card_open(sh);
    if (open == CARD_REFUSED) {
        last_mount_us = time_us_64();
        last_mount_no_card = false;         // there is one: not the last mount's answer
        return false;
    }
    // No card: no fs_mount(), so that no volume is left for a later path call (SFTP, Lua, a
    // cleanup) to mount a card put in meanwhile behind SOS's back: no sweep, no new
    // generation, `mounted` false (#445 review). Said as a mount would (fs_no_card()).
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    fs_mount_t m = FS_MOUNT_FAILED;
    ext4_card_group_apply(settings());          // write grouping, as the configuration has it
    if (open == CARD_NONE)
        fs_no_card(&why);
    else if (card_kind == KIND_UNKNOWN)         // plain or encrypted: not to be guessed
        why = (fs_why_t){ "the card's first sectors can't be read", EIO };
    else if (!vol_open())
        why = (fs_why_t){ "not enough memory for the card's buffer (4 KB)", ENOMEM };
    else if (ext4_card_attach(&why)) {          // the device, over the volume opened above
        // A recovery inside the mount is one long call: every block read or written feeds the
        // watchdog until it returns (docs/design/ext4.md §5.5; card_wait_progress()).
        card.spi_if_p->state.lost_write = SD_BLOCK_DEVICE_ERROR_NONE;   // a new mount writes
        bool was_long = long_call;
        long_call = true;
        m = fs_mount(&why, &kind, &refusal);
        long_call = was_long;
        if (m == FS_MOUNTED)
            loophold_expected(&sos_loophold);   // a long recovery is no fault; a failing card's wait is
    }
    if (m == FS_MOUNTED) {
        sdcard_count_mount();                   // sdcard_generation(): `card` health's
    } else {
        heap_release(HEAP_FILES, vol_bounce);   // only a mounted card keeps it
        vol_bounce = NULL;
    }
    last_mount_us = time_us_64();
    // A card that doesn't answer is none, unless something else says that there is one: a stuck
    // erase (sd trim), or the detect switch.
    bool there = erase_stuck || (sdcard_detect_gpio() >= 0 && !detect_says_empty());
    last_mount_no_card = (open == CARD_NONE && !there) ||
                         (m == FS_MOUNT_FAILED && detect_says_empty());
    if (last_mount_no_card)
        memset(&reads_said, 0, sizeof(reads_said));     // the next one is told of from the start
    uint32_t ms = (uint32_t)((last_mount_us - t0) / 1000);
    if (m == FS_MOUNT_FAILED && detect_says_empty()) {
        // The switch already said so: no init was tried, so nothing failed (#451).
        if (sh)
            shell_eprintf(sh, "sd: no card in the socket (card detect)\n");
        return false;
    }
    if (m == FS_MOUNT_FAILED && erase_stuck) {      // card_initialize() refused it (sd trim)
        if (sh)
            shell_eprintf(sh, "sd: the card is " SDCARD_ERASE_STUCK_WORDS "\n");
        return false;
    }
    if (m == FS_MOUNT_FAILED) {                     // the backend let the failed volume go
        if (sh)
            shell_eprintf(sh, "mount failed: %s (%d) after %lu ms\n", why.words, why.code,
                         (unsigned long)ms);
        else if (!quiet)
            sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                   "sd: mount failed: %s (%d)", why.words, why.code);
        if (why.code == EIO)                        // as in mount(): the next try starts the card
            card.state.m_Status |= STA_NOINIT;
        return false;
    }
    if (m == FS_MOUNT_REFUSED) {
        // Let go by the backend, so no later path call can mount it behind SOS's back (as for
        // no card above), and the key forgotten: an encrypted card's layer isn't kept for a
        // card that isn't used. Nothing was written, but for a journal replayed first.
        refused_kind = refusal;
        crypt_off();
        if (sh) {
            shell_eprintf(sh, REFUSED_FMT "\n", refused_kind);
        } else if (!refused_logged) {
            sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, REFUSED_FMT, refused_kind);
        }
        refused_logged = true;
        return false;
    }
    card.state.mounted = true;
    mounted_kind = kind;
    ra_mounted();
    if (card_kind == KIND_ENCRYPTED)
        repair_after_mount();
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
           "sd: mounted %s%s in %lu ms", mounted_kind,
           card_kind == KIND_ENCRYPTED ? " (encrypted)" : "", (unsigned long)ms);
    // Whose the card is, and on one that is this configuration's the repair, the homes and the
    // sweep (files/owners.h): before anything can stage a new file. Not for the card a format has
    // just made, which has no /sys/owners yet: format_after() does it once the layout is there.
    if (!formatting) {
        card_wait_raise();
        owners_step();
    }
    return true;
}

// A card that didn't mount and took longer than CARD_RETRY_WAIT_MS: when the quiet retry gives it
// all of CARD_WAIT_MS again. 0: at the next one (no such card).
static uint64_t full_try_at;

bool sdcard_last_mount_slow(void) {
    return full_try_at != 0;
}

// Mount the card if it isn't mounted, on core 0, in `ms` of waiting for it (CARD_WAIT_MS, but for
// the quiet retry).
static bool mount_within(shell_t *sh, uint32_t ms) {
    if (card.state.mounted)
        return true;
    if (checking)                           // the callers say so (sdcard_mount(), the commands)
        return false;                       // (and a card job's waits on core 1 have no limit)
    uint64_t t0 = time_us_64();
    card_wait_begin(ms);
    bool ok = mount_in_time(sh);
    // A card that didn't answer is started afresh at the next try: it may be another one by then,
    // which card detect would have told, on a board that has it.
    bool spent = !card_wait_end(sh, ok || !quiet);
    if (spent && !ok)
        card.state.m_Status |= STA_NOINIT;
    uint64_t now = time_us_64();
    if (ok || (!spent && now - t0 < CARD_RETRY_WAIT_MS * 1000ull))
        full_try_at = 0;                    // mounted, or said in no time what it is (no card)
    else if (ms == CARD_WAIT_MS)
        full_try_at = now + CARD_RETRY_FULL_US;
    return ok;
}

static bool mount(shell_t *sh) {
    return mount_within(sh, CARD_WAIT_MS);
}

// The card's owners (files/owners.h, docs/design/permissions.md §6), at every mount: the file
// layer told whether the card is adopted, and on one that is the layout put right, each user's
// home and staging directory made or put right, and the staging directories emptied. Part of the
// mount, so a long call too: over ext4 each change is a journal transaction of several block
// writes.
// This configuration's users, root aside, with their own credential records.
static unsigned owners_users(owners_user_t users[CONFIG_MAX_USERS]) {
    const sos_config_t *c = settings();
    unsigned n = 0;
    for (unsigned i = 0; i < c->user_count && n < CONFIG_MAX_USERS; i++)
        if (c->users[i].uid)
            users[n++] = (owners_user_t){ .uid = c->users[i].uid, .name = c->users[i].name,
                                          .cred = files_cred_own(c->users[i].uid) };
    return n;
}

static void owners_step(void) {
    uint8_t id[CARDKEY_OWNERS_ID_LEN];
    bool have = cardkey_owners_id(id);
    owners_user_t users[CONFIG_MAX_USERS];
    unsigned n = owners_users(users);
    bool was_long = long_call;
    long_call = true;
    loophold_expected(&sos_loophold);   // the sweep of what was left half-written
    owners_mount(have ? id : NULL, users, n, sweep_say, NULL);
    long_call = was_long;
}

fs_err_t sdcard_owners_user_added(uint16_t uid, const char *name) {
    if (!card.state.mounted || checking)
        return FS_NOCARD;
    owners_user_t u = { .uid = uid, .name = name, .cred = files_cred_own(uid) };
    bool was_long = long_call;
    long_call = true;
    loophold_expected(&sos_loophold);
    fs_err_t err = owners_user_add(&u, sweep_say, NULL);
    long_call = was_long;
    return err;
}

static bool files_in_use(shell_t *sh);

// A line of `sd adopt`'s report: to the person and to the log, where root's change is recorded
// (users.md §8.4).
static void adopt_say(const char *line, void *arg) {
    shell_t *sh = arg;
    shell_printf(sh, "%s\n", line);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: %s", line);
}

// `sd adopt` (docs/design/permissions.md §6), root's alone: a card whose /sys/owners names another
// configuration is taken for this one (files/owners.c, owners_adopt()). Not on a card without the
// file, which is copied off and formatted (§2.2). Long: each change is a journal transaction, so
// it runs as the mount's owners' step does.
static void adopt_now(shell_t *sh, bool lost);

// The answer to `sd adopt lost`'s question; `arg` is the card shown with it (files_card()).
static void adopt_answered(shell_t *sh, char *answer, void *arg) {
    if (!answer || strcmp(answer, "yes")) {
        shell_eprintf(sh, "not adopted\n");
        shell_job_failed(sh);
        return;
    }
    if (files_card_changed((uint32_t)(uintptr_t)arg)) {
        shell_eprintf(sh, "sd adopt: not done: the card has changed since the question: ask again\n");
        shell_job_failed(sh);
        return;
    }
    adopt_now(sh, true);
}

static void cmd_adopt(shell_t *sh, const char *extra) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd adopt");
        return;
    }
    if (extra && strcmp(extra, "lost")) {
        shell_eprintf(sh, "usage: sd adopt [lost]\n");
        shell_job_misused(sh);
        return;
    }
    if (!extra) {
        adopt_now(sh, false);
        return;
    }
    if (files_in_use(sh))
        return;
    if (!mount(sh)) {
        shell_eprintf(sh, "sd adopt: no card is mounted\n");
        shell_job_failed(sh);
        return;
    }
    uint8_t id[CARDKEY_OWNERS_ID_LEN];
    bool have = cardkey_owner_ready() && cardkey_owners_id(id);
    bool was_long = long_call;
    long_call = true;
    loophold_expected(&sos_loophold);
    owners_adopt_result_t r = owners_adopt_lost_show(files_cred(sh), have ? id : NULL, adopt_say, sh);
    long_call = was_long;
    if (r != OWNERS_ADOPT_DONE) {
        shell_job_failed(sh);
        return;
    }
    shell_ask(sh, "Take the card for this configuration? Type 'yes': ", false, adopt_answered,
              (void *)(uintptr_t)files_card());
}

// Root's: cmd_adopt() asked, and the layer's rule is owners_adopt()'s own.
static void adopt_now(shell_t *sh, bool lost) {
    if (files_in_use(sh))
        return;
    if (!mount(sh)) {
        shell_eprintf(sh, "sd adopt: no card is mounted\n");
        shell_job_failed(sh);
        return;
    }
    uint8_t id[CARDKEY_OWNERS_ID_LEN];
    bool have = cardkey_owner_ready() && cardkey_owners_id(id);
    owners_user_t users[CONFIG_MAX_USERS];
    unsigned n = owners_users(users);
    owners_adopt_report_t rep;
    bool was_long = long_call;
    long_call = true;
    loophold_expected(&sos_loophold);
    owners_adopt_result_t r = (lost ? owners_adopt_lost : owners_adopt)(
        files_cred(sh), have ? id : NULL, users, n, cron_switch_all_off, adopt_say, sh, &rep);
    long_call = was_long;
    if (r == OWNERS_ADOPT_DONE) {
        shell_log_change(sh, "sd: adopt: %u home%s kept, %u given to root (and %u other entries of "
                             "/home), %u scheduled entr%s "
                             "switched off, %u staging director%s emptied (%u files), %u "
                             "top-level entr%s not root's", rep.homes_kept,
                         rep.homes_kept == 1 ? "" : "s", rep.homes_taken, rep.home_files_taken,
                         rep.entries_off,
                         rep.entries_off == 1 ? "y" : "ies", rep.staging_emptied,
                         rep.staging_emptied == 1 ? "y" : "ies", rep.files_removed, rep.loose,
                         rep.loose == 1 ? "y" : "ies");
        shell_log_change(sh, "sd: adopt: %u mail director%s kept, %u given to root; %u scheduled "
                             "entr%s of users removed; %u runtime gate%s reset%s%s%s%s", rep.mail_kept,
                         rep.mail_kept == 1 ? "y" : "ies", rep.mail_taken, rep.entries_removed,
                         rep.entries_removed == 1 ? "y" : "ies", rep.gates_reset,
                         rep.gates_reset == 1 ? "" : "s", rep.boot_off ? "; the boot script switched off" : "",
                         rep.programs_closed ? "; /var/bin closed" : "", rep.libraries_closed ? "; /var/lib closed" : "",
                         rep.set_aside ? "; an unfinished change of a package set aside" : "");
        shell_printf(sh, "the card is adopted. Hand each home given to root out with chown -R "
                         "(or remove it), and mv each mail directory too,\n");
        shell_printf(sh, "look at the entries 'cron' lists before 'cron enable', and hand out or "
                         "remove what 'sd adopt' named at the top of the card\n");
        if (rep.programs_closed || rep.libraries_closed)
            shell_printf(sh, "%s%s%s closed to other users: what is there came with the card, and everybody could start it. "
                             "Look at it, or install the packages again; then 'chmod 755 %s%s%s'\n",
                         rep.programs_closed ? CARD_BIN : "", rep.programs_closed && rep.libraries_closed ? " and " : "",
                         rep.libraries_closed ? CARD_LIB : "", rep.programs_closed ? CARD_BIN : "",
                         rep.programs_closed && rep.libraries_closed ? " " : "", rep.libraries_closed ? CARD_LIB : "");
        if (rep.set_aside)
            shell_printf(sh, "a package's install, update or removal wasn't finished: it stays so, in " CARD_APPS " ('ls -a'). Install the "
                             "package again, then remove what was renamed\n");
        if (rep.boot_off)
            shell_printf(sh, "the boot script is off: look at %s and what it loads before 'chmod +x'\n", CARD_AUTORUN);
        return;
    }
    if (r != OWNERS_ADOPT_ALREADY)
        shell_log_change(sh, "sd: adopt refused or failed: homes given to root so far %u",
                         rep.homes_taken);
    shell_job_failed(sh);
}

// `sd info`'s line on the card's erase: what it advertises (its SD Status), which the SPI driver
// uses only in part (a plain erase: SD_ERASE_PLAIN).
static void say_erase(shell_t *sh) {
    sd_erase_info_t e;
    if (!card.erase_info || (card.state.m_Status & STA_NOINIT))
        return;
    if (!card.erase_info(&card, &e)) {
        shell_printf(sh, "erase:  none (the card has no erase command class)\n");
        return;
    }
    if (!e.ssr_ok) {
        shell_printf(sh, "erase:  the card's erase figures can't be read\n");
        return;
    }
    char unit[24];
    if (e.au_sectors)
        snprintf(unit, sizeof(unit), "%lu KB", (unsigned long)e.au_sectors / 2);
    else
        snprintf(unit, sizeof(unit), "not given");
    shell_printf(sh, "erase:  unit %s; the card advertises discard %s, FULE %s (SPI: plain "
                     "erase only)\n", unit, e.discard_support ? "yes" : "no",
                 e.fule_support ? "yes" : "no");
}

// The bus's errors, and the first of the last failures: from RAM, so for a card that isn't mounted,
// or answers no more, too.
static void say_errors(shell_t *sh) {
    sdcard_counters_t c;
    sdcard_counters(&c);
    const sdcard_ctr_t *i = &c.since_init, *b = &c.since_boot;
    unsigned long i_failed = (unsigned long)i->failed_reads + i->failed_writes;
    unsigned long i_retried = (unsigned long)i->crc + i->cmd + i->write;
    unsigned long b_failed = (unsigned long)b->failed_reads + b->failed_writes;
    unsigned long b_retried = (unsigned long)b->crc + b->cmd + b->write;
    shell_printf(sh, "errors: since init %lu failed, %lu retried, %lu timeouts; since boot %lu "
                     "failed, %lu retried, %lu timeouts\n",
                 i_failed, i_retried, (unsigned long)i->timeout, b_failed, b_retried,
                 (unsigned long)b->timeout);
    if (b_failed || b_retried)
        shell_printf(sh, "        since boot by kind: failed reads %lu, writes %lu; retried crc %lu, "
                         "commands %lu, writes %lu\n", (unsigned long)b->failed_reads,
                     (unsigned long)b->failed_writes, (unsigned long)b->crc, (unsigned long)b->cmd,
                     (unsigned long)b->write);
    if (!c.failed.in_a_row)
        return;
    char text[200];
    sdfail_what(&c.failed, text, sizeof(text));
    shell_printf(sh, "failed: %s\n", text);
    sdfail_when(&c.failed, time_us_64(), text, sizeof(text));
    shell_printf(sh, "        %s\n", text);
}

static void cmd_info(shell_t *sh) {
    if (erase_stuck) {                          // nothing is sent to it until it's powered off
        shell_printf(sh, "card:   " SDCARD_ERASE_STUCK_WORDS "\n");
        say_errors(sh);
        return;
    }
    if (unmounted_by_hand && !card.state.mounted) {
        shell_printf(sh, "card:   unmounted by hand ('sd mount' mounts it again)\n");
        say_errors(sh);
        return;
    }
    if (!mount(sh)) {
        say_card(sh, CARD_SAY_INFO, false);     // a card that can't be opened, named (#663)
        if (refused_kind)                       // and why it isn't used
            shell_printf(sh, REFUSED_INFO, refused_kind);
        say_errors(sh);
        return;
    }
    fs_volume_t vol;
    fs_why_t why = { 0 };
    fs_err_t err = fs_volume(&vol, FS_VOLUME_FREE, &why);
    uint64_t card_mb = (uint64_t)card.state.sectors * 512 / (1024 * 1024);
    shell_printf(sh, "card:   %s, %llu MB, SPI clock %lu kHz\n", card_type(),
                 (unsigned long long)card_mb, (unsigned long)(spi_get_baudrate(spi.hw_inst) / 1000));
    say_card(sh, CARD_SAY_INFO, true);
    say_errors(sh);
    say_erase(sh);
    if (card_kind == KIND_ENCRYPTED) {
        char id[2 * SDCRYPT_ID_LEN + 1];
        hex(id, card_id, SDCRYPT_ID_LEN);
        shell_printf(sh, "crypt:  XTS-AES-128, card id %s\n", id);
    } else {
        shell_printf(sh, "crypt:  none (a plain card)\n");
    }
    // Whose the card is (docs/design/permissions.md §6).
    fs_owners_t o = fs_card_owners();
    if (o == FS_OWNERS_OURS)
        shell_printf(sh, "owners: this configuration's (adopted)\n");
    else if (o == FS_OWNERS_OTHER && owners_unread() != FS_OK)
        shell_printf(sh, "owners: /sys/owners can't be read (%s): root's alone; 'sd unmount', "
                         "'sd mount'; if it stays so, 'sd adopt lost'\n",
                     fs_strerror(owners_unread()));
    else if (o == FS_OWNERS_NONE || o == FS_OWNERS_OTHER)
        shell_printf(sh, "owners: not adopted, root's alone, nothing runs from it: %s\n",
                     o == FS_OWNERS_NONE ? FS_OWNERS_NONE_WHY : FS_OWNERS_OTHER_WHY);
    if (err != FS_OK) {
        shell_printf(sh, "free:   can't read the free space: %s\n", why.words);
        return;
    }
    shell_printf(sh, "volume: %s, %llu MB, %llu MB free, block %llu bytes\n", vol.kind,
                 (unsigned long long)(vol.total >> 20), (unsigned long long)(vol.free_bytes >> 20),
                 (unsigned long long)vol.unit);
    fs_ext4_ro_t ro = fs_ext4_read_only();
    if (ro == FS_EXT4_WRITABLE)
        shell_printf(sh, "state:  writable\n");
    else
        shell_printf(sh, "state:  read-only until the next mount: %s\n", ro_words(ro));
    fs_ext4_group_t g = fs_ext4_group_get();
    if (g.mode == FS_EXT4_GROUP_OFF)
        shell_printf(sh, "writes: each call committed by itself ('sd group')\n");
    else
        shell_printf(sh, "writes: grouped, committed every %lu KB, %lu ms or %lu blocks, at a "
                         "sync%s ('sd group')\n", (unsigned long)g.kb, (unsigned long)g.ms,
                     (unsigned long)g.blocks,
                     g.mode == FS_EXT4_GROUP_CLOSE ? " and at a close" : "");
    // lwext4's own memory (fs/ext4_mem.h): what it holds of its budget, its small blocks now and
    // at most since boot, and the SRAM it may still take, which mail's admissions count (#1372).
    ext4_mem_stats_t m;
    ext4_mem_stats(&m);
    shell_printf(sh, "memory: %u KB held of a %u KB budget (small blocks %u KB, at most %u KB "
                     "since boot); may still take %u KB of SRAM\n",
                 (unsigned)((m.now + 1023) >> 10), (unsigned)(m.budget >> 10),
                 (unsigned)(((m.now > m.big_now ? m.now - m.big_now : 0) + 1023) >> 10),
                 (unsigned)((m.small_high + 1023) >> 10),
                 (unsigned)((fs_heap_growth(0) + 1023) >> 10));
    shell_printf(sh, "cache:  %lu of %lu records in use in their block; %lu made outside it since "
                     "boot\n", (unsigned long)m.records, (unsigned long)m.record_slots,
                 (unsigned long)m.records_over);
}

// Write then read back a test file, timing both. Feeds the watchdog between blocks.
// Test data: numbered text lines of 64 bytes ("0000123 " + letters + newline), so a kept test
// file can be checked after `cat` or `cp` (line n of the file is test_line(n)).
#define TEST_LINE 64

static void test_line(uint32_t n, char *line) {
    snprintf(line, 9, "%07lu ", (unsigned long)(n % 10000000));
    memset(line + 8, 'a' + (int)(n % 26), TEST_LINE - 9);
    line[TEST_LINE - 1] = '\n';
}

#define TEST_BLOCK 4096                 // written and read back at a time

// "test file dated ...". Its own frame: the stat (296 bytes) is on the stack only while the
// date is read, not under the rest of test_run()'s calls.
static void __attribute__((noinline)) say_test_date(shell_t *sh, const fs_cred_t *who,
                                                     const char *name) {
    fs_stat_t st;
    if (fs_stat(who, name, &st) == FS_OK) {
        char date[TZSHOW_LEN];
        tzshow(st.mtime.sec, TZSHOW_DATE_TIME, date, sizeof(date));
        shell_printf(sh, "test file dated %s\n", date);
    }
}

// The test itself, with `buf` (TEST_BLOCK bytes) from cmd_test(), through the file layer as
// `sh`.
static void test_run(shell_t *sh, uint32_t blocks, const char *keep, uint8_t *buf) {
    const uint32_t lines_per_block = TEST_BLOCK / TEST_LINE;
    const char *name = CARD_SD_TEST_FILE;
    const fs_cred_t *who = files_cred(sh);
    fs_file_t f;
    fs_err_t err = files_make_dirs(who, name, false);
    if (err == FS_OK)
        err = fs_open(&f, who, name, FS_O_WRITE | FS_O_CREATE | FS_O_TRUNC);
    if (err != FS_OK) {
        shell_eprintf(sh, "open for write: %s\n", fs_strerror(err));
        shell_job_failed(sh);
        return;
    }
    loophold_expected(&sos_loophold);           // a measurement, in one step
    uint64_t t0 = time_us_64(), worst = 0;
    for (uint32_t i = 0; i < blocks && err == FS_OK; i++) {
        for (uint32_t l = 0; l < lines_per_block; l++)
            test_line(i * lines_per_block + l, (char *)buf + l * TEST_LINE);
        size_t put;
        uint64_t b0 = time_us_64();
        err = fs_write(&f, buf, TEST_BLOCK, &put);    // short: FS_NOSPC
        if (time_us_64() - b0 > worst)
            worst = time_us_64() - b0;
        wdog_feed();
    }
    fs_err_t cr = fs_close(&f);
    if (err == FS_OK)
        err = cr;
    uint64_t wus = time_us_64() - t0;
    if (err != FS_OK) {
        shell_eprintf(sh, "write: %s\n", fs_strerror(err));
        shell_job_failed(sh);
        return;
    }
    err = fs_open(&f, who, name, FS_O_READ);
    t0 = time_us_64();
    bool ok = err == FS_OK;
    for (uint32_t i = 0; i < blocks && ok; i++) {
        size_t got;
        ok = fs_read(&f, buf, TEST_BLOCK, &got) == FS_OK && got == TEST_BLOCK;
        char line[TEST_LINE];
        for (uint32_t l = 0; ok && l < lines_per_block; l++) {
            test_line(i * lines_per_block + l, line);
            ok = !memcmp(buf + l * TEST_LINE, line, TEST_LINE);
        }
        wdog_feed();
    }
    uint64_t rus = time_us_64() - t0;
    if (err == FS_OK)
        fs_close(&f);
    say_test_date(sh, who, name);
    if (keep)
        shell_printf(sh, "kept %s\n", name);
    else
        fs_remove(who, name);
    unsigned kb = (unsigned)(blocks * TEST_BLOCK / 1024);
    shell_printf(sh, "write %u KB: %llu ms (%llu KB/s), slowest 4 KB write %llu ms\n", kb,
                 (unsigned long long)(wus / 1000), kb * 1000000ull / wus,
                 (unsigned long long)(worst / 1000));
    shell_printf(sh, "read  %u KB: %llu ms (%llu KB/s), data %s\n", kb,
                 (unsigned long long)(rus / 1000), kb * 1000000ull / rus, ok ? "verified" : "MISMATCH");
}

static void cmd_test(shell_t *sh, const char *size_kb, const char *keep) {
    int blocks = size_kb ? atoi(size_kb) / 4 : 64;     // default 256 KB
    if (blocks < 1 || blocks > 16384 || (keep && strcmp(keep, "keep"))) {
        shell_eprintf(sh, "usage: sd test [KB [keep]], 4 to 65536 KB; keep leaves " CARD_SD_TEST_FILE "\n");
        shell_job_misused(sh);
        return;
    }
    // One long call: SSH sessions and the console wait until it's done (up to minutes).
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd test");
        return;
    }
    if (!mount(sh)) {
        shell_job_failed(sh);
        return;
    }
    // The block is only needed while the test runs, so it isn't kept as a static buffer.
    // DMA target: fs_read()'s and fs_write()'s buffer (psram.md §3.2)
    uint8_t *buf = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, TEST_BLOCK);
    if (!buf) {
        shell_eprintf(sh, "sd test: out of memory\n");
        shell_job_failed(sh);
        return;
    }
    shell_log_change(sh, "sd: test asked (%d KB%s)", blocks * 4, keep ? ", kept" : "");
    test_run(sh, (uint32_t)blocks, keep, buf);
    heap_release(HEAP_FILES, buf);
}

// Formatting, unmounting or reinitializing the card would break file commands with open files.
static bool files_in_use(shell_t *sh) {
    if (!files_busy())
        return false;
    // The count shows a hold that is never given back (#849): it would stay above 0.
    shell_eprintf(sh, "files are open (%d holder%s: a file command, an SFTP transfer, a script "
                      "or program (ps, kill), mail or a write being saved); wait for it to end\n", files_holders(),
                  files_holders() == 1 ? "" : "s");
    shell_job_failed(sh);
    return true;
}

// The mounted volume let go, by a command: true if the card took everything, the unmount's own
// writes too. Said in the log if not; the caller tells the person.
static bool unmount_told(void) {
    if (!card.state.mounted)
        return true;
    uint32_t before = write_failures;
    bool was_ok = !sdcard_read_only();      // read-only after an error: the rest isn't written
    fs_unmount();
    bool ok = card_sync(&card) == SD_BLOCK_DEVICE_ERROR_NONE && write_failures == before && was_ok;
    if (!ok)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: the card failed writes before it was unmounted: "
               "the last changes may be missing");
    return ok;
}
#define UNMOUNT_LOST "sd: the card failed writes before it was unmounted: the last changes may be " \
                     "missing ('sd unmount', then 'sd check' as root checks the file " \
                     "system)\n"

// Forget the mounted card: what `sd unmount` does, without its flag (so the quiet retry may
// mount the card again). The key of an encrypted card is forgotten, and the next mount
// initializes the card afresh (a swapped card isn't the old one).
static void drop_card(const char *why) {
    bool was = card.state.mounted;
    fs_unmount();
    card.state.mounted = false;
    crypt_off();
    card.state.m_Status |= STA_NOINIT;
    card.state.sectors = 0;
    if (was)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: %s: unmounted", why);
}

// The block hooks saw a "not there" error: ask the card (CMD13, after closing any open
// multi-block write) and drop the mount only if it doesn't answer. The driver also returns "no
// response" for a read token that came late, and a drop loses whatever another job had not
// written yet (the unmount doesn't sync), so a card that is still there is kept (#445 review).
// Outside any file system call. With card detect on, block errors don't come here: the pin
// decides.
static void settle_lost(void) {
    if (!card_lost || checking)
        return;
    card_lost = false;
    if (!card.state.mounted)
        return;
    card_sync(&card);
    if (card.sd_test_com(&card)) {
        if (!reads_said.kept)
            sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: a read or write failed but the card "
                   "answers: kept mounted");
        reads_said.kept = true;
        return;
    }
    drop_card("the card stopped answering (taken out?)");
}

// --- card detect (#191) ----------------------------------------------------------------------
//
// The PiCowbell's socket has a switch that shorts CARD_DET to ground with a card in; with SJ1
// closed it reaches a GPIO (GPIO15). Nothing else drives it: with no card it floats, so the pin
// gets the internal pull-up and reads 1. (Not a pull-down: RP2350-E9 can hold a floating pad high
// against one, which is what a first measurement on dev-1 saw.) The firmware can't tell an open
// SJ1 from a socket without a card, so it is used only when the configuration names the pin.
// The pin is polled from the main loop and debounced; a change starts a mount or drops one.
#define DETECT_STABLE_US 50000              // the same reading this long counts as a change
// With a card in, the pin is looked at this often at least (it has no interrupt), so a card
// taken out is dropped soon; without one, at the loop's longest sleep.
#define DETECT_POLL_US 100000u

static bool detect_raw;
static uint64_t detect_raw_since;

static bool detect_read(void) {
    return !gpio_get((uint)detect_gpio);
}

int sdcard_detect_gpio(void) {
    return detect_gpio;
}

#define DETECT_OWNER "SD card detect"

void sdcard_detect_setup(int gpio) {
    if (detect_gpio >= 0 && detect_gpio != gpio)
        pins_release((unsigned)detect_gpio);
    // The configuration's checks keep SOS's fixed pins out; pins_claim() also refuses one that
    // another setting or feature holds (`pin` shows who).
    if (gpio < 0 || gpio > 29 || !pins_claim((unsigned)gpio, DETECT_OWNER)) {
        if (gpio >= 0)
            sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: card detect: GPIO%d is %s's; not used",
                   gpio, pins_owner((unsigned)gpio) ? pins_owner((unsigned)gpio) : "nobody");
        detect_gpio = -1;
        return;
    }
    detect_gpio = gpio;
    gpio_init((uint)gpio);
    gpio_set_dir((uint)gpio, GPIO_IN);
    gpio_pull_up((uint)gpio);
    busy_wait_us(100);                      // the pull-up charges the line
    detect_raw = detect_present = detect_read();
    detect_raw_since = time_us_64();
    sd_log(SOS_LOG_DAEMON | SOS_LOG_INFO, "sd: card detect on GPIO%d: card %s", gpio,
           detect_present ? "in" : "out");
}

void sdcard_poll(void) {
    fs_card_event(FS_CARD_POLL);        // between the card's calls
    ext4_logs();
    settle_lost();
    if (failed_writes.held && !holding) {
        if (time_us_64() - failed_write_us >= WRITES_SAID_US)
            failed_writes_end();
        else
            loop_due(failed_write_us + WRITES_SAID_US);
    }
    if (!sdcard_put_off())
        ext4_background();
    if (detect_gpio < 0 || checking)
        return;
    uint64_t now = time_us_64();
    bool raw = detect_read();
    if (raw != detect_raw) {
        detect_raw = raw;
        detect_raw_since = now;
        loop_due(now + DETECT_STABLE_US);
        return;
    }
    if (raw == detect_present || now - detect_raw_since < DETECT_STABLE_US) {
        if (raw != detect_present)
            loop_due(detect_raw_since + DETECT_STABLE_US);
        else if (detect_present)
            loop_due(now + DETECT_POLL_US);
        return;
    }
    detect_present = raw;
    if (!raw) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: card taken out");
        erase_stuck = false;                // out of the socket is powered off
        fullcheck_sd_set(NULL);             // the next card may be another
        drop_card("card taken out");
        // The next card's failures aren't this one's. Not before the unmount, whose last writes
        // find the socket empty: they would take the place of what failed first.
        sdstat.failed.over = true;
        card_lost = false;
        return;
    }
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: card put in");
    // After `sd unmount` (or a card job), a card put in is the hand asking for it again. It may
    // be another card than the one unmounted, so the line names the card it mounted (#872).
    bool by_hand = unmounted_by_hand;
    unmounted_by_hand = false;
    if (driver_init() && mount(NULL) && by_hand) {
        char id[CARDID_TEXT_MAX];
        cardid_text((const uint8_t *)&card.state.CID, id, sizeof(id));
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: card put in after sd unmount: mounted %s",
               id);
    }
}

bool sdcard_mount_retry(void) {
    if (checking)
        return false;
    settle_lost();
    if (unmounted_by_hand || card.state.mounted)
        return card.state.mounted;
    if (detect_says_empty()) {
        last_mount_no_card = true;
        full_try_at = 0;                    // whatever the last one did, it has gone
        return false;                       // the switch says there's no card: don't try
    }
    quiet = true;
    bool ok = driver_init() &&
              mount_within(NULL, time_us_64() < full_try_at ? CARD_RETRY_WAIT_MS : CARD_WAIT_MS);
    quiet = false;
    return ok;
}

bool sdcard_info(sdcard_info_t *info) {
    *info = (sdcard_info_t){0};
    if (!sdcard_mount(NULL))
        return false;
    fs_volume_t vol;
    bool free_ok = fs_volume(&vol, FS_VOLUME_FREE, NULL) == FS_OK;
    info->card = card_type();
    info->card_bytes = (uint64_t)card.state.sectors * 512;
    info->encrypted = card_kind == KIND_ENCRYPTED;
    info->fs = mounted_kind;
    if (free_ok) {
        info->total = vol.total;
        info->free = vol.free_bytes;
        info->cluster = vol.unit;
        info->free_ok = true;
    }
    return true;
}

bool sdcard_mounted(void) {
    return card.state.mounted;
}

uint32_t sdcard_generation(void) {
    return mount_generation;
}

void sdcard_count_mount(void) {
    mount_generation++;
    // What fails next is something new. A start alone doesn't say that: a card can answer it and give
    // no data, and the retry of every minute would put that in place of what failed first.
    sdstat.failed.over = true;
    memset(&reads_said, 0, sizeof(reads_said));     // it may be another card
}

// The messages are a stderr's (shell_eprintf()), and a refusal fails the command
// (shell_job_failed()): a command that can't reach the card feeds nothing to a pipe after it.
static bool mount_card(shell_t *sh) {
    if (checking) {
        if (sh)
            shell_eprintf(sh, "%s\n", busy_msg());
        return false;
    }
    settle_lost();
    if (!driver_init()) {
        if (sh)
            shell_eprintf(sh, "sd: driver init failed\n");
        return false;
    }
    return mount(sh);
}

bool sdcard_mount(shell_t *sh) {
    bool ok = mount_card(sh);
    if (!ok && sh)
        shell_job_failed(sh);
    return ok;
}

// --- SPI clock (`clocks sd`, docs/design/clocks.md) ----------------------------------------------

void sdcard_clock_set(shell_t *sh, unsigned tenths) {
    if (!shell_require_root(sh))
        return;
    if (checking) {                         // a card job holds the card
        shell_eprintf(sh, "%s\n", busy_msg());
        shell_job_failed(sh);
        return;
    }
    if (!driver_init()) {
        shell_eprintf(sh, "sd: driver init failed\n");
        shell_job_failed(sh);
        return;
    }
    if (files_in_use(sh))
        return;
    if (shell_change_failed(sh, settings_set(sd_clock, (uint16_t)tenths)))
        return;
    sdstat.slowed_from_khz = 0;             // asked for again: tried again
    char asked[CLOCKS_MHZ_MAX], now[CLOCKS_MHZ_MAX];
    clocks_mhz(asked, sizeof(asked), clock_asked_khz());
    shell_log_change(sh, "config: sd clock %s%s", asked, tenths ? "" : " (default)");
    uint32_t peri = clock_get_hz(clk_peri) / 1000;
    if (clocks_divided(peri, clocks_spi_divider(peri, clock_asked_khz())) > CLOCKS_LIMIT_SD_KHZ)
        shell_eprintf(sh, "warning: over the SD standard's 25 MHz: an error puts the card back to "
                          "25 MHz until the next boot\n");
    if (!unmount_told()) {
        shell_eprintf(sh, UNMOUNT_LOST);
        shell_job_failed(sh);
    }
    card.state.mounted = false;
    crypt_off();
    card.state.m_Status |= STA_NOINIT;      // the next mount starts the card at the new clock
    card.state.sectors = 0;                 // and stores its size again
    if (unmounted_by_hand) {                // the card stays unmounted (#766)
        shell_printf(sh, "sd: %s from the next mount ('sd mount')\n", asked);
        return;
    }
    if (!mount(sh)) {
        // Saved all the same. With no card there is nothing more to do; a card that is there and
        // didn't mount fails the command, as mount() has said why.
        shell_printf(sh, "sd: %s saved\n", asked);
        if (!last_mount_no_card)
            shell_job_failed(sh);
        return;
    }
    clocks_mhz(now, sizeof(now), spi_get_baudrate(spi.hw_inst) / 1000);
    shell_printf(sh, "sd: %s (asked for %s)%s\n", now, asked,
                 sdstat.slowed_from_khz ? ": slowed after errors" : "");
}

// --- format --------------------------------------------------------------------------------------


static bool format_plain;                   // no encryption
static bool format_erase;                   // what is on the card erased first (#1116)
static uint32_t format_inode_kb;            // `inodes <KB>`: one inode per this; 0 the default
static uint8_t format_cid[CARDID_LEN];      // the card the question showed (#559)

// Start an encrypted card: a new random data key and card id in a header at sector 0 and its
// backup, then turn the layer on, so the format writes the volume encrypted.
// The data key of a card being formatted, from start_encrypted() until show_new_key() shows and
// wipes it.
static uint8_t new_key[SDCRYPT_KEY_LEN];

static bool start_encrypted(shell_t *sh) {
    uint8_t id[SDCRYPT_ID_LEN], nonce[SDCRYPT_NONCE_LEN], key[SDCRYPT_KEY_LEN];
    uint8_t wrap[CARDKEY_LEN];
    // A new card id and data key are random numbers, and the card is encrypted under them:
    // refused, before anything is written, while a check holding either gate fails.
    const char *held = health_keys_ready(HEALTH_GATE_KEYS | HEALTH_GATE_CRYPTO);
    if (held) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: encrypted format refused: health check %s "
               "failed", held);
        shell_eprintf(sh, "format refused: health check %s failed (see `health`); nothing was "
                         "written\n", held);
        return false;
    }
    // The first encrypted card on a board that was never set up makes the owner secret (and
    // saves the configuration to hold it).
    cardkey_result_t k = CARDKEY_NONE;
    const char *why = cardkey_ensure();
    if (why || (k = cardkey_load(wrap)) != CARDKEY_OK) {
        if (k == CARDKEY_NO_MEMORY)
            shell_eprintf(sh, "format failed: out of memory\n");
        else if (cardkey_possible() && why)
            shell_eprintf(sh, "format failed: no stored owner key to encrypt the card with: %s; "
                              "nothing was written\n", why);
        else
            shell_eprintf(sh, "format failed: no key to encrypt the card with (see dmesg)\n");
        return false;
    }
    WC_RNG rng;
    bool ok = wc_InitRng(&rng) == 0;
    if (ok) {
        ok = wc_RNG_GenerateBlock(&rng, id, sizeof(id)) == 0 &&
             wc_RNG_GenerateBlock(&rng, nonce, sizeof(nonce)) == 0 &&
             wc_RNG_GenerateBlock(&rng, key, sizeof(key)) == 0;
        wc_FreeRng(&rng);
    }
    // The layer is off while formatting (crypt_off() in format_as_job()): get its memory.
    if (ok && !crypt_alloc()) {
        sdcrypt_wipe(key, sizeof(key));
        sdcrypt_wipe(wrap, sizeof(wrap));
        shell_eprintf(sh, "format failed: out of memory\n");
        return false;
    }
    uint8_t *header = ok ? cs->buf : NULL;
    int built = ok ? sdcrypt_header_build(header, wrap, id, nonce, key) : SDCRYPT_FAILED;
    if (built == SDCRYPT_NO_MEMORY) {
        sdcrypt_wipe(key, sizeof(key));
        sdcrypt_wipe(wrap, sizeof(wrap));
        shell_eprintf(sh, "format failed: out of memory\n");
        return false;
    }
    ok = built == SDCRYPT_OK &&
         write_blocks_fed(&card, header, 0, 1) == SD_BLOCK_DEVICE_ERROR_NONE &&
         write_blocks_fed(&card, header, SDCRYPT_BACKUP, 1) == SD_BLOCK_DEVICE_ERROR_NONE &&
         sdcrypt_start(&cs->crypt, key);
    if (ok)
        memcpy(new_key, key, sizeof(new_key));
    sdcrypt_wipe(key, sizeof(key));
    sdcrypt_wipe(wrap, sizeof(wrap));
    if (!ok) {
        shell_eprintf(sh, "format failed: couldn't write the encryption header\n");
        return false;
    }
    memcpy(card_id, id, sizeof(card_id));
    card_kind = KIND_ENCRYPTED;
    return true;
}

// A plain card: no layer, and no header copy left behind (the format overwrites sector 0, not the
// backup at 4096, which would otherwise make the card look encrypted again).
static bool start_plain(shell_t *sh) {
    // The card was looked at before the format, which turns the layer on for an encrypted
    // one: turn it off and forget that card's key now (KIND_ENCRYPTED must not outlive it).
    crypt_off();
    uint8_t zero[SDCRYPT_SECTOR] = {0};
    if (write_blocks_fed(&card, zero, SDCRYPT_BACKUP, 1) != SD_BLOCK_DEVICE_ERROR_NONE) {
        shell_eprintf(sh, "format failed: couldn't write the card\n");
        return false;
    }
    card_kind = KIND_PLAIN;
    return true;
}

// After an encrypted format, the one time the card's data key is shown: it's what a PC needs to
// read the card (or a replacement board, later) if this device is lost. Formatting is root's, on
// the console or over SSH (users.md §8.1), so root's SSH session is shown it too (it is also in
// that terminal's scrollback, and in a pipe or a detached shell's held output): the record says
// where it went. Shown once the header and file system are written, whether or not the mount
// that follows works, so a formatted card always had its key shown.
static void show_new_key(shell_t *sh) {
    char line[16 + 2 * SDCRYPT_KEY_LEN];
    shell_printf(sh, "\nStore this key for recovery. It's shown only now, and it's the only\n");
    shell_printf(sh, "way to read the card if this device is lost. Anyone with it can read\n");
    shell_printf(sh, "the card: keep it offline. On a PC: tools/host/sdcrypt.c, or cryptsetup.\n");
    hex(line, card_id, SDCRYPT_ID_LEN);
    shell_printf(sh, "card id:  %s\n", line);
    // The key is formatted here, not by shell_printf, so no copy is left in its stack buffer.
    memcpy(line, "data key: ", 10);
    hex(line + 10, new_key, SDCRYPT_KEY_LEN);
    size_t n = strlen(line);
    line[n++] = '\n';
    shell_write(sh, line, n);
    sdcrypt_wipe(line, sizeof(line));
    sdcrypt_wipe(new_key, sizeof(new_key));
    shell_log_change(sh, "sd: the new card's key was shown");
}

// --- `sd format` as a card job (docs/design/card-jobs.md §9, phase 3 in §11; #1303) ------------
//
// Core 0: the question and its `yes`, the hold (the card initialized afresh, its CID compared
// with the question's), the encryption header and its new key, shown at once; then the task.
// Core 1: the partition table and ext4_mkfs(), through the ext4 backend's own calls, which the
// hold opens to this task only (vol_closed()). Core 0 again, when it ends: the mount and the
// layout's directories. The file layer is never entered from core 1 (its entry pair is no lock
// yet, src/fs/fs.c): the backend's format is called straight, and the layer's own records start
// again on core 0 before the mount (fs_unmount()), as fs_format() would have.

// The format's parameters: this board's, with the ratio `sd format inodes <KB>` gave.
static ext4_format_params_t format_params(void) {
    ext4_format_params_t p = ext4_format_default;
    if (format_inode_kb)
        p.bytes_per_inode = format_inode_kb << 10;
    return p;
}

// About what ext4_mkfs() writes, in sectors: the inode tables and a block and an inode bitmap
// per group (ext4_format_geometry()). Not the journal: lwext4 allocates its blocks and writes
// only its superblock (on dev-3's 8 GB card, 8.6 MB written against 8.4 MB estimated this way).
// Only the progress line's total: a block written past it raises it (format_wrote()).
static uint64_t format_estimate(uint64_t sectors) {
    const ext4_format_params_t p = format_params();
    ext4_format_geometry_t g = ext4_format_geometry(&p, sectors * 512u);
    return (g.table_bytes + (uint64_t)g.groups * 2u * p.block_size) / 512u;
}

// Core 1, from write_blocks_fed(): the job's progress and heartbeat, a block at a time.
static void format_wrote(uint32_t count) {
    card_job_t *j = format_job;
    if (!j)
        return;
    uint64_t done = j->done + count;
    if (done > j->total)
        j->total = done;
    j->done = done;
    card_job_beat(j);
}

// `sd format erase` (#1116), core 1, the format's first pass: the whole card erased with its own
// command and looked at, before anything of the new volume is on it.
typedef struct {
    uint8_t header[SDCRYPT_SECTOR];     // first: DMA targets, word aligned
    uint8_t buf[SDCRYPT_SECTOR];
    uint32_t au_sectors;
} format_work_t;

static card_erased_t format_erase_piece(void *ctx, uint64_t first, uint32_t count) {
    (void)ctx;
    sdcard_erase_t r = sdcard_hold_erase_raw(first, count);
    return r == SDCARD_ERASE_OK      ? CARD_ERASED
           : r == SDCARD_ERASE_ABORT ? CARD_ERASE_LATE
                                     : CARD_ERASE_FAILED;
}
static bool format_read_one(void *ctx, uint64_t sector, uint8_t *buf) {
    (void)ctx;
    return sdcard_hold_read_raw(sector, 1, buf);
}
static void format_erase_beat(void *ctx, uint64_t done) {
    card_job_t *job = ctx;
    job->done = done;
    card_job_beat(job);
}

// NULL, or why the card isn't formatted. The encryption header start_encrypted() wrote is kept
// over the erase and written again after it.
static const char *format_erase_card(card_job_t *job) {
    static char why[96];
    format_work_t *w = job->work;
    const card_erase_io_t io = {.ctx = job, .erase = format_erase_piece, .read = format_read_one,
                                .beat = format_erase_beat};
    uint64_t t0 = time_us_64(), where;
    if (!format_plain && !sdcard_hold_read_raw(0, 1, w->header))
        return "the encryption header can't be read back";
    card_erased_t r = card_erase_all(&io, job->sectors, w->au_sectors);
    if (r == CARD_ERASE_LATE)
        return sdcard_erase_stuck() ? "the card is " SDCARD_ERASE_STUCK_WORDS
                                    : "the card took longer to erase than it says it may";
    if (r != CARD_ERASED)
        return sdcard_hold_stopped() ? "stopped" : "the card failed to erase a part of itself";
    card_empty_t empty = card_erase_check(&io, job->sectors, SDCRYPT_BACKUP, w->buf, &where);
    if (sdcard_hold_stopped())
        return "stopped";
    if (empty != CARD_EMPTY) {
        snprintf(why, sizeof(why), "sector %llu %s after the erase: old data may be left",
                 (unsigned long long)where, empty == CARD_NOT_EMPTY ? "isn't empty" : "can't be read");
        return why;
    }
    uint32_t ms = (uint32_t)((time_us_64() - t0) / 1000);
    card_job_say(job, "erased the card in %lu.%lu s; %u sectors spread over it read as empty",
                 (unsigned long)(ms / 1000), (unsigned long)(ms % 1000 / 100), CARD_ERASE_SAMPLES + 2);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: erased the card before the format in %lu ms",
           (unsigned long)ms);
    if (!format_plain && !(sdcard_hold_write_raw(0, 1, w->header) &&
                           sdcard_hold_write_raw(SDCRYPT_BACKUP, 1, w->header) && sdcard_hold_sync()))
        return "the encryption header can't be written";
    return NULL;
}

// Core 1: ext4_mkfs() and its partition, the summary for the frame.
static void format_run(card_job_t *job) {
    if (format_erase) {
        const char *no = format_erase_card(job);
        if (no) {
            format_job = NULL;
            sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: not formatted: %s", no);
            snprintf(job->summary, sizeof(job->summary), "not formatted: %s", no);
            job->failed = true;
            return;
        }
        job->done = 0;
        job->total = format_estimate(job->sectors);
        job->pass = 2;
    }
    uint64_t t0 = time_us_64();
    memset(&io_stats, 0, sizeof(io_stats));
    uint32_t failures = write_failures;
    fs_why_t why = { 0 };
    // The partition table, written here; then ext4 inside the partition (docs/design/ext4.md
    // §5.6).
    fs_err_t err = ext4_card_format_prepare(format_inode_kb, &why) ? fs_ext4_backend.format(NULL, 0, &why) : FS_IO;
    // ext4_mkfs() drops the results of its last writes, and of the sync that ends them.
    if (err == FS_OK && (!sdcard_volume_sync() || write_failures != failures)) {
        err = FS_IO;
        why = (fs_why_t){ "the card failed a write", EIO };
    }
    format_job = NULL;
    uint32_t ms = (uint32_t)((time_us_64() - t0) / 1000);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_INFO,
           "sd: format did %lu reads, %lu writes (%lu sectors), last write %lu+%lu",
           (unsigned long)io_stats.reads, (unsigned long)io_stats.writes,
           (unsigned long)io_stats.sectors, (unsigned long)io_stats.last_sector,
           (unsigned long)io_stats.last_count);
    failed_writes_end();
    if (err != FS_OK) {
        const char *words = why.words ? why.words : fs_strerror(err);
        // The card's own failure, when there was one since the format began: where and at what.
        char card_words[128];
        if (err == FS_IO && sdstat.failed.in_a_row && sdstat.failed.at_us >= t0) {
            sdfail_ended(&sdstat.failed, card_words, sizeof(card_words));
            words = card_words;
        }
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: format failed: %s (%d) after %lu ms", words,
               why.code, (unsigned long)ms);
        snprintf(job->summary, sizeof(job->summary), "format failed: %s", words);
        job->failed = true;
        return;
    }
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: formatted as %s in %lu ms", fs_format_kind(),
           (unsigned long)ms);
    snprintf(job->summary, sizeof(job->summary), "formatted in %lu.%lu s", (unsigned long)(ms / 1000),
             (unsigned long)(ms % 1000 / 100));
}

// Core 0, once the hold has ended: a confirmed format mounts the card it made (#766) and makes
// the layout. A failed one leaves the card unmounted by hand: nothing mounts half a format.
static void format_after(shell_t *sh, bool failed) {
    fullcheck_sd_set(NULL);                 // `sd check`'s last result was the old volume's
    if (failed) {
        if (sh)
            shell_eprintf(sh, "the card stays unmounted: format it again, or 'sd mount' it\n");
        return;
    }
    fs_unmount();                           // the layer's records start again (fs_format()'s end)
    unmounted_by_hand = false;
    // The mount and the layout's directories: one main-loop pass, so every block read and write
    // feeds the watchdog. Over ext4 a mkdir is about 18 block writes, 0.4 to 0.9 s a mkdir on
    // dev-3's card just after a format, and the layout makes 16 directories: there they took
    // longer than SOS_WATCHDOG_MS.
    bool was_long = long_call;
    long_call = true;
    formatting = true;
    loophold_expected(&sos_loophold);
    bool mounted = mount(sh);
    formatting = false;
    if (!mounted)
        loophold_fault(&sos_loophold);
    if (mounted) {
        // The layout's directories (docs/design/permissions.md §5): /home, /sys and /var with
        // the stores' places, the staging directories and the inbox, each root's at its mode,
        // so nothing waits for a console mkdir. A fixed list: the firmware's to make (FS_SYSTEM).
        // Then /sys/owners, the configuration's id (§6), and the mount's owners' step, which now
        // finds the card this configuration's and makes the users' homes.
        char where[STAGE_WHERE_MAX];
        fs_err_t lr = stage_make_layout(&FS_SYSTEM, where, sizeof(where));
        if (lr != FS_OK)
            sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: making the layout after a format failed: "
                   "%s: %s", where[0] ? where : "?", fs_strerror(lr));
        uint8_t id[CARDKEY_OWNERS_ID_LEN];
        fs_err_t ow = lr != FS_OK              ? lr
                      : !cardkey_owner_ready() || !cardkey_owners_id(id) ? FS_NOMEM
                                                                         : owners_write(id);
        if (lr == FS_OK && ow != FS_OK)
            sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: writing %s after a format failed: %s",
                   CARD_OWNERS, ow == FS_NOMEM ? "no configuration id (owner secret)"
                                               : fs_strerror(ow));
        owners_step();
        if (sh) {
            if (lr == FS_OK)
                shell_printf(sh, "made /home, /sys and /var (the layout SOS keeps its data in)\n");
            else
                shell_eprintf(sh, "making /sys and /var failed: %s: %s\n", where[0] ? where : "?",
                              lr == FS_EXIST ? "a file is in the way" : fs_strerror(lr));
            if (lr == FS_OK && ow != FS_OK)
                shell_eprintf(sh, "writing %s failed: the card is for root alone until it is "
                                  "formatted again\n", CARD_OWNERS);
            if (lr != FS_OK || ow != FS_OK)
                shell_job_failed_whole(sh);
            cmd_info(sh);
        }
    }
    long_call = was_long;
}

static const char *const format_passes[] = {"erasing", "formatting"};       // with `erase`
static const card_job_ops_t format_ops = {
    .kind = CARD_JOB_KIND("sd format"),
    .name = "sd format",
    .mode = SDCARD_HOLD_FORMAT,
    .unit = "sectors",
    .unit_bytes = 512,
    .pass_names = format_passes,
    .run = format_run,
    .no_stop = "sd format can't be stopped part way: it goes on, and 'dmesg' says how it ended",
    .after = format_after,
};

// Why a format can't run as a card job now (core 1 busy, a job holding the card), or NULL:
// asked before the question and again before the card is unmounted.
static const char *format_busy(void) {
    static char why[64];
    if (card_job_name())
        snprintf(why, sizeof(why), "the card is in use by %s", card_job_name());
    else if (core1_running())
        snprintf(why, sizeof(why), "core 1 is running %s: try again when it ends",
                 core1_task_name());
    else
        return NULL;
    return why;
}

// After a refusal that wrote nothing: the card as it was, for the quiet retry to mount again
// (the hold's end left it unmounted by hand).
typedef struct {
    bool by_hand;
    const char *cause;
} format_before_t;
static void format_put_back(const format_before_t *was) {
    unmounted_by_hand = was->by_hand;
    by_hand_cause = was->cause;
}
static void format_abandon(card_job_t *job, const format_before_t *was) {
    card_job_abandon(job);
    format_put_back(was);
}

// Core 0, from the answer `yes`, with nothing holding the card or its files.
static void format_as_job(shell_t *sh) {
    const char *busy = format_busy();
    if (busy) {
        shell_eprintf(sh, "not formatted: %s\n", busy);
        shell_job_failed(sh);
        return;
    }
    const format_before_t was = {unmounted_by_hand, by_hand_cause};
    fs_unmount();
    card.state.mounted = false;
    crypt_off();
    // The hold initializes the card again for real, so its CID is read again: card detect
    // sleeps while the question waits, and the card may have been swapped (#559).
    card_job_t *job = card_job_begin(sh, &format_ops, format_erase ? sizeof(format_work_t) : 0);
    if (!job) {                             // said why (no memory for it, no card): nothing written
        format_put_back(&was);
        return;
    }
    if (!cardid_same(format_cid, (const uint8_t *)&card.state.CID)) {
        format_abandon(job, &was);
        shell_eprintf(sh, "not formatted: the card changed since the question (put the card "
                          "shown back, or run sd format again)\n");
        shell_job_failed(sh);
        return;
    }
    // The last refusals come before the first write: from start_*() on, the card isn't what it was.
    const char *no = card_job_ready(job);
    if (no) {
        format_abandon(job, &was);
        shell_eprintf(sh, "not formatted: %s\n", no);
        shell_job_failed(sh);
        return;
    }
    if (format_erase) {
        sdcard_erase_info_t info;
        if (!sdcard_hold_erase_info(&info) || !info.has_erase) {
            format_abandon(job, &was);
            shell_eprintf(sh, "not formatted: the card has no erase command\n");
            shell_job_failed(sh);
            return;
        }
        ((format_work_t *)job->work)->au_sectors = info.au_sectors;
    }
    if (!(format_plain ? start_plain(sh) : start_encrypted(sh))) {
        format_abandon(job, &was);
        shell_job_failed(sh);
        return;
    }
    ext4_card_group_apply(settings());
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: formatting the card as %s%s%s",
           fs_format_kind(), format_plain ? "" : ", encrypted", format_erase ? ", erased first" : "");
    job->total = format_erase ? job->sectors : format_estimate(job->sectors);
    job->passes = format_erase ? 2 : 0;
    job->pass = format_erase ? 1 : 0;
    format_job = job;
    card_job_run(sh, job);
    if (!card_job_name()) {
        format_job = NULL;                  // refused at the start (said): nothing formatted
        sdcrypt_wipe(new_key, sizeof(new_key));
        return;
    }
    // Past the last refusal: the card is being erased, whatever happens to this shell now.
    shell_log_change(sh, "sd: format started, the card is being erased (%s%s)", fs_format_kind(),
                     format_plain ? "" : ", encrypted");
    // The key as the task starts, before the long part: a Ctrl-C lets the format go on without
    // this shell. Core 1 never reads new_key (the layer holds its own copy).
    if (!format_plain)
        show_new_key(sh);
}

static void format_answered(shell_t *sh, const char *answer) {
    if (!answer || strcmp(answer, "yes")) {
        shell_eprintf(sh, "not formatted\n");
        shell_job_failed(sh);                   // what follows on the line may count on it
        return;
    }
    if (checking) {
        shell_eprintf(sh, "%s\n", busy_msg());
        shell_job_failed(sh);
        return;
    }
    if (files_in_use(sh))
        return;
    format_as_job(sh);
}

// The answer to `sd format`'s question. On a card unmounted by hand the question initialized
// the card to name it, and detect() opened an encrypted one with its key: unless the card was
// formatted (and mounted, which clears the flag), it is left as `sd unmount` leaves it (#885).
// Not while a card job owns the card.
static void on_format_confirm(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    format_answered(sh, answer);
    if (unmounted_by_hand && !card.state.mounted && !checking)
        forget_card();
}

// `sd format`'s words after "format": [plain] [erase] [inodes <KB>], in that order. False for
// anything else; on true, format_plain, format_erase and format_inode_kb are set.
static bool format_words(const char *const w[], unsigned n) {
    unsigned i = 0;
    bool plain = i < n && !strcmp(w[i], "plain");
    if (plain)
        i++;
    bool erase = i < n && !strcmp(w[i], "erase");
    if (erase)
        i++;
    unsigned long kb = 0;
    if (i < n && !strcmp(w[i], "inodes")) {
        if (++i >= n)
            return false;
        char *end;
        kb = strtoul(w[i], &end, 10);
        if (!*w[i] || *end || strlen(w[i]) > 5 || kb < EXT4_INODE_RATIO_MIN_KB ||
            kb > EXT4_INODE_RATIO_MAX_KB)
            return false;
        i++;
    }
    if (i != n)
        return false;
    format_plain = plain;
    format_erase = erase;
    format_inode_kb = (uint32_t)kb;
    return true;
}

static void cmd_format(shell_t *sh, const char *const w[], unsigned n) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd format");           // `&&` doesn't go on (#542)
        return;
    }
    if (files_in_use(sh))
        return;
    const char *busy = format_busy();   // refused before the question, not after its `yes`
    if (busy) {
        shell_eprintf(sh, "%s\n", busy);
        shell_job_failed(sh);
        return;
    }
    // `format_plain`, `format_erase` and `format_cid` wait for the 'yes': one asker (users.md
    // §8.1), or a second `sd format` would change what the first one's 'yes' erases and how it formats.
    static const shell_answer_fn asking[] = {on_format_confirm};
    if (shell_question_taken(sh, "sd format", SHELL_QUESTIONS(asking)))
        return;
    if (!format_words(w, n)) {
        shell_eprintf(sh, "usage: sd format [plain] [erase] [inodes <KB>]  (one inode per %u to %u KB "
                          "of card, default %lu)\n", EXT4_INODE_RATIO_MIN_KB,
                      EXT4_INODE_RATIO_MAX_KB,
                      (unsigned long)(ext4_format_default.bytes_per_inode >> 10));
        shell_job_misused(sh);
        return;
    }
    // It would make one, for the card's key or its mark (/sys/owners), and couldn't save it. A plain
    // card can do without the mark, but on trial that would only have to be done again.
    if (!settings_has_owner_secret() &&
        (format_plain ? shell_refused_on_trial(sh, "sd format")
                      : shell_change_failed(sh, settings_may_save())))
        return;
    if (!format_plain && !cardkey_possible()) {
        shell_eprintf(sh, "this board's root secret can't be used (see `rootsecret`), so the card "
                          "can't be encrypted: use `sd format plain`\n");
        shell_job_failed(sh);
        return;
    }
    // Asked again in start_encrypted(), which is where it counts; here so a refusal comes
    // before the card is looked at and the question asked.
    const char *held = format_plain ? NULL
                                    : health_gate(HEALTH_GATE_KEYS | HEALTH_GATE_CRYPTO);
    if (held) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: encrypted format refused: health check %s "
               "failed", held);
        shell_eprintf(sh, "the card can't be encrypted now: health check %s failed (see `health`; "
                          "`sd format plain` isn't refused)\n", held);
        shell_job_failed(sh);
        return;
    }

    // Make sure there's a card, and show what's on it now. A card unmounted by hand isn't
    // mounted for the question (#766): only initialized, to name it; a "yes" mounts it.
    if (unmounted_by_hand && !card.state.mounted) {
        card_wait_begin(CARD_WAIT_MS);
        DSTATUS st = card_initialize();
        card_wait_end(sh, true);
        if (st & STA_NOINIT) {
            shell_eprintf(sh, "no card\n");
            shell_job_failed(sh);
            return;
        }
        shell_printf(sh, "(unmounted by hand: the card is mounted once it is formatted)\n");
        say_card(sh, CARD_SAY_INFO, false);
    } else if (card.state.mounted || mount(sh))
        cmd_info(sh);
    else if (!card.state.sectors) {
        shell_eprintf(sh, "no card\n");
        shell_job_failed(sh);
        return;
    }
    // The card shown is the one the answer formats (#559).
    memcpy(format_cid, &card.state.CID, CARDID_LEN);
    // Before the question, so a card too small is refused before anything is written: the
    // partition starts at 4 MB and holds 64 MB at least (ext4_part_table()), and an encrypted
    // card's volume starts past its 4 MB header area.
    {
        uint64_t raw = get_num_sectors_cached(&card);
        uint64_t off = format_plain ? 0 : SDCRYPT_OFFSET;
        if (raw < off + EXT4_PART_START + EXT4_PART_MIN) {
            shell_eprintf(sh, "not formatted: the card is too small: ext4 needs %lu MB plain, "
                              "%lu MB encrypted\n",
                          (unsigned long)((EXT4_PART_START + EXT4_PART_MIN) / 2048),
                          (unsigned long)((SDCRYPT_OFFSET + EXT4_PART_START + EXT4_PART_MIN) / 2048));
            shell_job_failed(sh);
            return;
        }
    }
    // One line per shell_printf (its buffer is 256 bytes). One-line prompt: log lines redraw
    // only the input line.
    if (format_plain) {
        shell_printf(sh, "This erases the whole card (all partitions) and formats it as "
                         "%s, not\n", fs_format_kind());
        shell_printf(sh, "encrypted: anyone with the card can read it.\n");
    } else {
        shell_printf(sh, "This erases the whole card (all partitions) and formats it as %s,\n",
                     fs_format_kind());
        shell_printf(sh, "encrypted with a new key that this device keeps. A PC can't read it.\n");
        shell_printf(sh, "The card's key is shown once, as the format starts: store it\n");
        shell_printf(sh, "offline for recovery. It's the only way to read the card after this\n");
        shell_printf(sh, "board's configuration is erased (`config reset`) or provisioned again:\n");
        shell_printf(sh, "either locks the cards the board encrypted before.\n");
    }
    if (format_erase) {
        shell_printf(sh, "What is on it is erased first, with the card's own erase command. That can\n");
        shell_printf(sh, "take minutes. The card may still keep old copies that only it can reach.\n");
    } else {
        shell_printf(sh, "Files from before stay on the card%s until new data overwrites\n",
                     format_plain ? "" : ", unencrypted if they were,");
        shell_printf(sh, "them: 'sd format %serase' erases them first.\n", format_plain ? "plain " : "");
    }
    {
        // The partition: the card less the encryption header and the 4 MB before it, as
        // ext4_part_table() lays it out (the size refusal above keeps this positive). The
        // count is the one the format makes (ext4_format_geometry()), and the inode tables are
        // most of what it writes, so their size says how long it takes.
        uint64_t raw = get_num_sectors_cached(&card);
        uint64_t part = raw - (format_plain ? 0 : SDCRYPT_OFFSET) - EXT4_PART_START;
        ext4_format_params_t p = format_params();
        ext4_format_geometry_t g = ext4_format_geometry(&p, part * 512u);
        char why[48];
        if (g.floored)
            snprintf(why, sizeof why, "the least SOS makes");
        else
            snprintf(why, sizeof why, "one per %lu KB%s", (unsigned long)(p.bytes_per_inode >> 10),
                     format_inode_kb ? "" : ", the default");
        shell_printf(sh, "Room for %llu files and directories (%s):\n",
                     (unsigned long long)g.inodes, why);
        shell_printf(sh, "%llu MB of inode tables, most of what the format writes.\n",
                     (unsigned long long)((g.table_bytes + (1u << 20) - 1) >> 20));
    }
    shell_printf(sh, "It runs on core 1; Ctrl-C gives the prompt back but doesn't stop it.\n");
    say_card(sh, CARD_SAY_ASK, false);          // which card, even one that can't be opened (#663)
    shell_ask(sh, "Erase the card? Type 'yes': ", false, on_format_confirm, NULL);
}

// `sd scan` (card-jobs.md §6): root's, as every card job (§13, 7); the rest is the frame's
// (files/card_job.c) and the scan's (files/sd_scan.c).
static void cmd_scan(shell_t *sh, const char *arg, const char *arg2, bool extra) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd scan");
        return;
    }
    if (files_in_use(sh))
        return;
    shell_log_change(sh, "sd: scan asked%s%s", arg ? " " : "", arg ? arg : "");
    sd_scan_command(sh, arg, arg2, extra);
}

// `sd probe [full]` (card-jobs.md §7): root's, as `sd scan`; the rest is the frame's and
// the probe's (files/sd_probe.c).
static void cmd_probe(shell_t *sh, const char *arg, bool extra) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd probe");
        return;
    }
    if (files_in_use(sh))
        return;
    shell_log_change(sh, "sd: probe asked%s%s", arg ? " " : "", arg ? arg : "");
    sd_probe_command(sh, arg, extra);
}

// `sd trim [dry]` (experimental): root's, as `sd scan`; the rest is the frame's and the trim's
// (files/sd_trim.c).
static void cmd_trim(shell_t *sh, const char *arg, bool extra) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd trim");
        return;
    }
    if (files_in_use(sh))
        return;
    shell_log_change(sh, "sd: trim asked%s%s", arg ? " " : "", arg ? arg : "");
    sd_trim_command(sh, arg, extra);
}

// `sd health [--unstick] [<hex arg>]` (experimental): root's, as `sd scan`; the rest is the frame's
// and the health read's (files/sd_health.c).
static void cmd_health(shell_t *sh, const char *const *words, unsigned n) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd health");
        return;
    }
    if (files_in_use(sh))
        return;
    shell_log_change(sh, "sd: health asked%s%s%s%s", n > 0 ? " " : "", n > 0 ? words[0] : "",
                     n > 1 ? " " : "", n > 1 ? words[1] : "");
    sd_health_command(sh, words, n);
}

// `sd bench [<MB>] [erase] [whole]` (experimental): root's, as `sd scan`; the rest is the frame's
// and the bench's (files/sd_bench.c).
static void cmd_bench(shell_t *sh, const char *const *words, unsigned n) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd bench");
        return;
    }
    if (files_in_use(sh))
        return;
    shell_log_change(sh, "sd: bench asked%s%s%s%s%s%s", n > 0 ? " " : "", n > 0 ? words[0] : "",
                     n > 1 ? " " : "", n > 1 ? words[1] : "", n > 2 ? " " : "",
                     n > 2 ? words[2] : "");
    sd_bench_command(sh, words, n);
}

void sdcard_say_held(shell_t *sh) {
    say_card(sh, CARD_SAY_ASK, false);
}

// --- check (sd check [force], sd check fix) ----------------------------------------------------

static void cmd_check(shell_t *sh, const char *arg, const char *arg2) {
    bool fix = arg && !strcmp(arg, "fix");
    // Root's (man sd): it mounts a card that is not mounted.
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, fix ? "sd check fix" : "sd check");
        return;
    }
    // On a card unmounted by hand, and with `force`: the file system's check, a card job on
    // core 1 (files/sd_check.c, docs/design/card-jobs.md §8). Otherwise it reports what the
    // mount found (docs/design/ext4.md §7): the journal replayed or not, read-only after an
    // error or not, and the superblock's error flag. Repair is a computer's e2fsck; `fix` stays
    // in the usage for one on the board.
    if (arg && !strcmp(arg, "fix") && !arg2) {
        shell_eprintf(sh, "sd check: 'fix' isn't implemented over ext4 yet: until then, repair a "
                          "plain card with e2fsck on a computer\n");
        shell_job_failed(sh);
        return;
    }
    bool force = arg && !strcmp(arg, "force") && !arg2;
    if (arg && !force) {
        shell_eprintf(sh, "usage: sd check [force|fix]\n");
        shell_job_misused(sh);
        return;
    }
    if (force || (unmounted_by_hand && !card.state.mounted)) {
        if (files_in_use(sh))
            return;
        shell_log_change(sh, "sd: check asked%s", force ? " force" : "");
        sd_check_command(sh, force);
        return;
    }
    if (!mount(sh)) {                           // the mount's own refusal or failure, said
        say_card(sh, CARD_SAY_INFO, false);
        if (refused_kind)
            shell_printf(sh, REFUSED_INFO, refused_kind);
        if (card_kind != KIND_LOCKED && card_kind != KIND_UNSUPPORTED &&
            card.state.sectors)                     // there is a card
            shell_eprintf(sh, "sd check: 'sd check force' checks an ext4 volume that can't be "
                              "mounted\n");
        shell_job_failed(sh);
        return;
    }
    fs_ext4_mount_info_t mi = fs_ext4_mount_info();
    fs_ext4_ro_t ro = fs_ext4_read_only();
    shell_printf(sh, "sd check: ext4, %s\n", mi.recovered
                 ? "mounted after replaying the journal (the board reset or the card came out "
                   "while writing)"
                 : "mounted clean");
    if (ro == FS_EXT4_WRITABLE)
        shell_printf(sh, "sd check: writable\n");
    else
        shell_printf(sh, "sd check: read-only until the next mount: %s\n", ro_words(ro));
    if (mi.error_flag)
        shell_printf(sh, "sd check: the volume's error flag is set: check a plain card with "
                         "e2fsck on a computer; an encrypted one has no repair but 'sd format'\n");
    shell_printf(sh, "sd check: this is the mount's state: 'sd unmount', then 'sd check' checks "
                     "the file system\n");
    if (ro != FS_EXT4_WRITABLE || mi.error_flag)
        shell_job_failed(sh);
}

// --- the ext4 backend's volume (files/sdcard.h, fs/ext4_card.h, docs/design/ext4.md §5.3) -------

// While a card job holds the card the volume is closed, but to `sd format`'s job on core 1.
static bool vol_closed(void);

static bool vol_reaches(uint64_t lba, uint32_t count) {
    if (vol_closed() || count == 0 || (card.state.m_Status & STA_NOINIT))
        return false;
    uint64_t n = get_num_sectors_layer(&card);
    return lba <= n && count <= n - lba;
}

static bool vol_read(void *ctx, uint8_t *buf, uint32_t sector, uint32_t count) {
    (void)ctx;
    return card_read(buf, sector, count);
}

static bool vol_write(void *ctx, const uint8_t *buf, uint32_t sector, uint32_t count) {
    (void)ctx;
    return card_write(buf, sector, count);
}

uint64_t sdcard_volume_sectors(void) {
    return vol_closed() || (card.state.m_Status & STA_NOINIT) ? 0 : get_num_sectors_layer(&card);
}

bool sdcard_volume_read(uint64_t lba, uint32_t count, void *buf) {
    if (!vol_reaches(lba, count))
        return false;
    if (!in_psram(buf))
        return card_read(buf, (uint32_t)lba, count);
    uint32_t n;
    uint8_t *sram = vol_sram(&n);
    // On an encrypted card the layer decrypts in the SRAM buffer, and the plaintext is copied out.
    return sram && bounce_read(buf, (uint32_t)lba, count, sram, n, vol_read, NULL);
}

bool sdcard_volume_write(uint64_t lba, uint32_t count, const void *buf) {
    if (!vol_reaches(lba, count))
        return false;
    // An encrypted card's sectors are encrypted into the layer's SRAM buffer and sent from there
    // (write_volume()): the caller's buffer is only read, wherever it is.
    if (!in_psram(buf) || card_kind == KIND_ENCRYPTED)
        return card_write(buf, (uint32_t)lba, count);
    uint32_t n;
    uint8_t *sram = vol_sram(&n);
    return sram && bounce_write(buf, (uint32_t)lba, count, sram, n, vol_write, NULL);
}

bool sdcard_volume_sync(void) {
    return !vol_closed() && !(card.state.m_Status & STA_NOINIT) &&
           card_sync(&card) == SD_BLOCK_DEVICE_ERROR_NONE;
}

// --- a card job's hold (docs/design/card-jobs.md §5.1, §5.4, §5.5) ---------------------------
//
// The unmounted card for a card job on core 1, with `checking` set so that nothing mounts it and
// the other `sd` commands refuse. Begun and ended on core 0; read and written from core 1 in
// between, while core 0 leaves the card alone.

// sdcard_owner_gone() during the hold: no more reads or writes, and the layer turned off at the
// end. Set on core 0, read on core 1; kept after the end, for the job's last words, until the next
// hold begins.
static volatile bool hold_stop;
static const core1_kind_t *hold_task;   // the task on core 1 that the hold is for (or NULL)
static sdcard_hold_mode_t hold_mode;
static uint32_t hold_raw_sectors;       // the card's own size
static uint32_t hold_volume_sectors;    // the volume's: Volume mode only, 0 in Raw mode
// What the card said of its erase (sdcard_hold_erase_info()): the driver's wait comes from it.
static sd_erase_info_t erase_cache;

// "<job> running": the `card` health check's busy, and `poweroff`'s (card-jobs.md §5.6).
// Core 0 only.
static const char *hold_busy(void) {
    static char busy[48];
    if (!holding || !hold_who)
        return NULL;
    snprintf(busy, sizeof(busy), "%s running", hold_who);
    return busy;
}

static const char *busy_msg(void) {
    static char msg[96];
    if (!holding || !hold_who)
        return "the card is in use";
    // A format goes on after a Ctrl-C (format_ops.no_stop), which can look like a stop.
    snprintf(msg, sizeof(msg), "the card is in use by %s%s", hold_who,
             hold_mode == SDCARD_HOLD_FORMAT ? ": it can't be stopped, 'sd' shows its progress" : "");
    return msg;
}

static const char *no_card(void) {
    return erase_stuck ? "the card is " SDCARD_ERASE_STUCK_WORDS : "no card";
}

bool sdcard_hold_begin(sdcard_hold_mode_t mode, const char *who, const core1_kind_t *task,
                       uint64_t *sectors, char *why, size_t why_len) {
    *sectors = 0;
    if (!holding)
        hold_stop = false;                      // the last hold's, a refused begin's too
    if (card.state.mounted) {
        snprintf(why, why_len, "the card is mounted: run 'sd unmount' first");
        return false;
    }
    if (checking) {
        snprintf(why, why_len, "the card is in use");
        return false;
    }
    checking = true;
    holding = true;
    hold_mode = mode;
    hold_task = task;
    hold_who = who;
    hold_raw_sectors = hold_volume_sectors = 0;
    memset(&erase_cache, 0, sizeof(erase_cache));
    card.pre_erase_blocks = 0;                  // `sd bench`'s ACMD23 hint, never left on
    fs_unmount();                               // nothing left for a path call to mount
    card_wait_begin(CARD_WAIT_MS);                          // over before core 1 has the card
    // Initialized again for real, so a card swapped since it was last up (no card detect, a
    // refused mount) is read afresh: its size, its CID. A multi-block write the driver left open
    // is closed first. (`shred` comes here before anything has started the driver.)
    if (card.sync && !(card.state.m_Status & STA_NOINIT))
        card_sync(&card);
    forget_card();
    const char *no = NULL;
    if (mode == SDCARD_HOLD_VOLUME) {
        card_open_t open = card_open(NULL);
        if (open == CARD_READY && card_kind != KIND_UNKNOWN) {
            hold_volume_sectors = get_num_sectors_layer(&card);
            hold_raw_sectors = get_num_sectors_cached(&card);
        }
        no = open == CARD_NONE ? no_card()
           : open == CARD_READY && card_kind == KIND_UNKNOWN
               ? "the card's first sectors can't be read"
           : open == CARD_REFUSED && kind_why ? kind_why : "the card's size can't be read";
        *sectors = hold_volume_sectors;
    } else {
        // Raw and Format mode. Started, its kind not used: a locked card, or another board's, is
        // read as it is. The start detects the kind (and may log a locked card's warning); the
        // layer is turned off straight after, so no key or layer memory is held through a long
        // job, and a `config reset` meanwhile leaves a Raw job alone (sdcard_owner_gone() finds
        // no key). A format then writes the kind it makes, its new key in the layer: a `config
        // reset` stops that one (hold_stop), and the format fails.
        bool up = !detect_says_empty() && !(card_initialize() & STA_NOINIT);
        if (up) {
            crypt_off();
            hold_raw_sectors = get_num_sectors_cached(&card);
        }
        no = up ? "the card's size can't be read" : no_card();
        *sectors = hold_raw_sectors;
    }
    card_wait_end(NULL, true);
    if (*sectors) {
        sdstat.failed.over = true;              // what fails in the job is something new
        return true;
    }
    snprintf(why, why_len, "%s", no);
    sdcard_hold_end();
    return false;
}

static bool vol_closed(void) {
    return checking && !(holding && hold_mode == SDCARD_HOLD_FORMAT && !hold_stop &&
                         get_core_num() == 1);
}

// count sectors from lba lie within `limit`, and the hold still reads and writes.
static bool hold_reaches(uint64_t lba, uint32_t count, uint32_t limit) {
    return holding && !hold_stop && count && lba <= limit && count <= limit - lba;
}

// Before a job goes to core 1, its command looks at the card from core 0 (`sd bench`), where a card
// that has stopped answering has the limit of a mount.
bool sdcard_hold_read_raw(uint64_t lba, uint32_t count, uint8_t *buf) {
    if (!hold_reaches(lba, count, hold_raw_sectors))
        return false;
    bool core0 = get_core_num() == 0;
    if (core0)
        card_wait_begin(CARD_WAIT_MS);
    bool ok = read_blocks_logged(&card, buf, (uint32_t)lba, count) == SD_BLOCK_DEVICE_ERROR_NONE;
    if (core0)
        card_wait_end(NULL, true);
    return ok;
}

bool sdcard_hold_read(uint64_t lba, uint32_t count, uint8_t *buf) {
    return hold_reaches(lba, count, hold_volume_sectors) && card_read(buf, (uint32_t)lba, count);
}

bool sdcard_hold_write_raw(uint64_t lba, uint32_t count, const uint8_t *buf) {
    return hold_reaches(lba, count, hold_raw_sectors) &&
           write_blocks_fed(&card, buf, (uint32_t)lba, count) == SD_BLOCK_DEVICE_ERROR_NONE;
}

bool sdcard_hold_write(uint64_t lba, uint32_t count, const uint8_t *buf) {
    return hold_reaches(lba, count, hold_volume_sectors) && card_write(buf, (uint32_t)lba, count);
}

bool sdcard_hold_sync(void) {
    return holding && !(card.state.m_Status & STA_NOINIT) &&
           card_sync(&card) == SD_BLOCK_DEVICE_ERROR_NONE;
}

// The driver's wait for an erase, from core 1: the heartbeat (the watchdog is core 0's).
void sd_erase_busy_hook(void) {
    if (get_core_num() == 1)
        core1_pulse.beats++;
    else
        wdog_feed();
}

bool sdcard_hold_erase_info(sdcard_erase_info_t *info) {
    *info = (sdcard_erase_info_t){0};
    memset(&erase_cache, 0, sizeof(erase_cache));
    if (!holding || hold_stop || !card.erase_info)
        return false;
    card_wait_begin(CARD_WAIT_MS);                          // core 0's: before the job starts
    bool has = card.erase_info(&card, &erase_cache);
    card_wait_end(NULL, true);
    info->has_erase = has;
    info->ssr_ok = erase_cache.ssr_ok;
    info->discard = erase_cache.ssr_ok && erase_cache.discard_support;
    info->fule = erase_cache.ssr_ok && erase_cache.fule_support;
    info->au_sectors = erase_cache.ssr_ok ? erase_cache.au_sectors : 0;
    info->volume_offset = card_kind == KIND_ENCRYPTED ? SDCRYPT_OFFSET : 0;
    return true;
}

bool sdcard_erase_stuck(void) {
    return erase_stuck;
}

_Static_assert((int)SDCARD_ERASE_PLAIN == (int)SD_ERASE_PLAIN &&
               (int)SDCARD_ERASE_DISCARD == (int)SD_ERASE_DISCARD &&
               (int)SDCARD_ERASE_FULE == (int)SD_ERASE_FULE, "the erase kinds are CMD38's arguments");

// Within the card, as the caller has seen to.
static sdcard_erase_t erase_sectors(uint64_t first, uint32_t count, sdcard_erase_kind_t kind) {
    readahead_drop(&ra);                        // the card's sectors change under it
    if (card_sync(&card) != SD_BLOCK_DEVICE_ERROR_NONE)
        return SDCARD_ERASE_FAILED;
    block_dev_err_t r = card.erase(&card, (uint32_t)first, count, &erase_cache,
                                   (sd_erase_kind_t)kind);
    if (r == SD_BLOCK_DEVICE_ERROR_NONE) {
        sdfail_worked(&sdstat.failed, SDFAIL_ERASE);
        return SDCARD_ERASE_OK;
    }
    if (r == SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI)
        return SDCARD_ERASE_FAILED;             // nothing was sent: not an error of the card
    SDSTAT_COUNT(failed_writes, 1);
    sdstat.last_error = (int)r;
    note_first(SDFAIL_ERASE, (uint32_t)first, count, r, spi_get_baudrate(spi.hw_inst) / 1000);
    if (r == SD_BLOCK_DEVICE_ERROR_ERASE_BUSY) {
        // Still busy after the card's time and the long wait after it. Nothing more is sent: the
        // card is marked not initialized (the driver refuses its calls) without the CMD0 that
        // the next initialization would send, and card_initialize() refuses until it is taken
        // out (below) or the board is reset.
        erase_stuck = true;
        card.state.m_Status |= STA_NOINIT;
        card.state.sectors = 0;
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: erasing %lu sectors at %lu: the card is " SDCARD_ERASE_STUCK_WORDS,
               (unsigned long)count, (unsigned long)first);
        return SDCARD_ERASE_ABORT;
    }
    if (r == SD_BLOCK_DEVICE_ERROR_ERASE_LATE) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: erasing %lu sectors at %lu took longer than "
               "the card's own time: stopped", (unsigned long)count, (unsigned long)first);
        return SDCARD_ERASE_ABORT;
    }
    sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: erasing %lu sectors at %lu failed (%d)",
           (unsigned long)count, (unsigned long)first, (int)r);
    note_failure(r);
    return SDCARD_ERASE_FAILED;
}

sdcard_erase_t sdcard_hold_erase(uint64_t lba, uint32_t count, sdcard_erase_kind_t kind) {
    if (hold_mode != SDCARD_HOLD_VOLUME || !card.erase ||
        !hold_reaches(lba, count, hold_volume_sectors))
        return SDCARD_ERASE_FAILED;
    // The card's sectors: the volume's from the header's end, so the header (sectors 0 to
    // SDCRYPT_OFFSET - 1, its backup at SDCRYPT_BACKUP among them) is out of reach of any `lba`.
    uint64_t first = lba + (card_kind == KIND_ENCRYPTED ? SDCRYPT_OFFSET : 0);
    if (first + count > hold_raw_sectors)
        return SDCARD_ERASE_FAILED;
    return erase_sectors(first, count, kind);
}

sdcard_erase_t sdcard_hold_erase_raw(uint64_t first, uint32_t count) {
    if (hold_mode == SDCARD_HOLD_VOLUME || !card.erase || !hold_reaches(first, count, hold_raw_sectors))
        return SDCARD_ERASE_FAILED;
    return erase_sectors(first, count, SDCARD_ERASE_PLAIN);
}

bool sdcard_hold_stopped(void) {
    return hold_stop;
}

bool sdcard_hold_card(sdcard_hold_card_t *c) {
    *c = (sdcard_hold_card_t){0};
    if (!holding || (card.state.m_Status & STA_NOINIT))
        return false;
    memcpy(c->cid, &card.state.CID, sizeof(c->cid));
    c->raw_sectors = hold_raw_sectors;
    c->encrypted = card_kind == KIND_ENCRYPTED;
    c->volume_offset = c->encrypted ? SDCRYPT_OFFSET : 0;
    sdcard_counters_t ctr;
    sdcard_counters(&ctr);
    c->khz = ctr.khz;
    return true;
}

void sdcard_hold_pre_erase(uint32_t blocks) {
    card.pre_erase_blocks = holding ? blocks : 0;
}

// `sd health`'s read (sdcard.h, files/vendor_read.h): the card's state and calls handed to it.
static int vendor_driver_read(void *ctx, uint32_t arg, uint8_t *buf, uint32_t *r1,
                              sdcard_unstick_t *unstick) {
    (void)ctx;
    sd_vendor_unstick_t u;
    memset(&u, 0, sizeof u);
    int r = (int)card.read_vendor(&card, arg, buf, r1, unstick ? &u : NULL);
    if (unstick)
        *unstick = (sdcard_unstick_t){.refused_no_crc = u.refused_no_crc, .sent = u.sent,
            .response = u.response, .busy_timeout = u.busy_timeout, .r2_valid = u.r2_valid,
            .r2 = u.r2, .cmd0_tried = u.cmd0_tried, .cmd0_r1 = u.cmd0_r1};
    return r;
}

// Sector 0 through the library's own read: not read_blocks_logged(), so a card that was asked
// what it may not know isn't counted as failing (sdstat, the log) or marked lost.
// The card stopped answering: the driver's init returns early for a card it thinks is up, so the
// next mount would send it nothing. The flags forget_card() sets, with no allocation.
static void vendor_not_init(void *ctx) {
    (void)ctx;
    card.state.m_Status |= STA_NOINIT;
    card.state.sectors = 0;
}

static bool vendor_card_reads(void *ctx, uint8_t *buf) {
    (void)ctx;
    return lib_read_blocks(&card, buf, 0, 1) == SD_BLOCK_DEVICE_ERROR_NONE;
}

sdcard_vendor_t sdcard_hold_vendor_read(uint32_t arg, uint8_t *buf, bool unstick,
                                        sdcard_vendor_info_t *info) {
    sdvendor_card_t c = {
        .holding = holding,
        .raw = hold_mode == SDCARD_HOLD_RAW,
        .stopped = hold_stop,
        .stuck = erase_stuck,
        .up = !(card.state.m_Status & STA_NOINIT),
        .unstick = unstick,
        .read = card.read_vendor ? vendor_driver_read : NULL,
        .probe = vendor_card_reads,
        .mark_not_init = vendor_not_init,
    };
    return sdvendor_read(&c, arg, buf, info);
}

void sdcard_hold_end(void) {
    if (!holding)
        return;
    card.pre_erase_blocks = 0;
    if (!(card.state.m_Status & STA_NOINIT) && card_sync(&card) != SD_BLOCK_DEVICE_ERROR_NONE)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: the card failed the last write of %s",
               hold_who ? hold_who : "a card job");
    failed_writes_end();
    forget_card();                              // crypt_off(), put off by sdcard_owner_gone()
    holding = false;
    hold_task = NULL;
    checking = false;
    unmounted_by_hand = true;
    by_hand_cause = hold_who ? hold_who : "a card job";
}

// --- owner change -------------------------------------------------------------------------------

// The configuration was erased (`config reset`): the owner secret is gone, so an encrypted
// card must not stay open under the old one. Unmounts it and forgets its key.
void sdcard_owner_gone(void) {
    if (card_kind != KIND_ENCRYPTED && card_kind != KIND_LOCKED)
        return;
    // A card job's hold: core 1 may be inside the cipher that crypt_off() frees. Its reads and
    // writes are refused from now, the task is asked to stop, and the layer goes off when the
    // hold ends (sdcard_hold_end()); the key stays in RAM until then, at most one driver call.
    // No wait: this runs inside `config reset`, next to a flash erase (card-jobs.md §5.4).
    if (holding) {
        hold_stop = true;
        if (hold_task && core1_kind() == hold_task)
            core1_stop();
        return;
    }
    if (card.state.mounted)
        fs_unmount();
    card.state.mounted = false;
    crypt_off();
}

bool sdcard_shred_take(void) {
    if (holding) {
        hold_stop = true;
        core1_stop();
        uint64_t from = time_us_64();
        while (core1_running() && time_us_64() - from < 2000000u) {
            wdog_feed();
            core1_poll();
        }
        if (core1_running())
            return false;
        sdcard_hold_end();
    }
    if (card.state.mounted)
        fs_unmount();
    card.state.mounted = false;
    crypt_off();
    checking = false;
    return true;
}

#ifdef SOS_TEST_COMMANDS
// --- `sd fault`: injected write faults, test builds only (files/sdfault.h) --------------------

// Write N of an armed fault, from write_blocks_fed() before the driver sees it. `sector` and
// `count` are the card's (on an encrypted card, past the header).
static block_dev_err_t fault_fire(sd_card_t *c, sdfault_action_t a, uint32_t sector,
                                  uint32_t count) {
    uint32_t n = sdfault_state()->writes;
    if (a == SDFAULT_DO_REBOOT) {
        // As after a power cut: every write before this one is on the card, this one and later
        // ones aren't. The driver can leave a multi-block write open between calls (CMD25
        // without its stop token, continued if the next write is contiguous): close it, as
        // a sync does, so the card has finished programming and isn't left mid-transfer,
        // still powered, across the reset. Each driver call waits for its own SPI transfers, so
        // nothing else is in flight. Nothing is logged: the log files are on this card. The
        // next boot says why it reset (fault_last()).
        card_sync(c);
        fault_test_reset(n);
    }
    sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING,
           "sd: fault: write %lu (%lu sectors at %lu) not written, failed on purpose (sd fault)",
           (unsigned long)n, (unsigned long)count, (unsigned long)sector);
    return SD_BLOCK_DEVICE_ERROR_WRITE;
}

// The driver's hooks (lib/sdcard's sd_card_spi.c), around each block it sends the card.
bool sd_block_cut_hook(void);
void sd_block_cut_done(bool was_cut);
bool sd_block_cut_hook(void) {
    return sdfault_cut();
}
void sd_block_cut_done(bool was_cut) {
    uint32_t at, blocks;
    bool reset;
    sdfault_cut_state(&at, &blocks, &reset);
    if (was_cut && reset)
        fault_test_reset_block(blocks); // the card stays powered, inside the block
    sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, was_cut
           ? "sd: fault: block %lu cut short on purpose (sd fault)"
           : "sd: fault: block %lu not cut: its transfer had ended; arm it again (sd fault)",
           (unsigned long)blocks);
}

// The driver's hook: it stopped a multi-block write.
bool sd_stop_fail_hook(void);
bool sd_stop_fail_hook(void) {
    if (!sdfault_stop())
        return false;
    uint32_t at, stops;
    sdfault_stop_state(&at, &stops);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: fault: the end of multi-block write %lu said to "
           "have failed, on purpose (sd fault)", (unsigned long)stops);
    return true;
}

// The driver's hook: a read got a block. Not logged: the log would fill with it, and the card's error
// counts say it.
void sd_block_read_hook(uint8_t *block);
void sd_block_read_hook(uint8_t *block) {
    if (sdfault_spoil())
        block[200] ^= 0x10;
}

static bool fault_count(const char *s, uint32_t *n) {
    size_t len = s ? strlen(s) : 0;
    if (!len || len > 9 || strspn(s, "0123456789") != len)
        return false;
    unsigned long v = strtoul(s, NULL, 10);
    if (v == 0 || v > SDFAULT_MAX_N)
        return false;
    *n = (uint32_t)v;
    return true;
}

static void fault_show(shell_t *sh) {
    const sdfault_state_t *f = sdfault_state();
    uint32_t read_at, reads;
    sdfault_read_state(&read_at, &reads);
    if (read_at)
        shell_printf(sh, "armed: read %lu fails; %lu since arming\n", (unsigned long)read_at,
                     (unsigned long)reads);
    uint32_t cut_at, blocks;
    bool reset;
    sdfault_cut_state(&cut_at, &blocks, &reset);
    if (cut_at)
        shell_printf(sh, "armed: block %lu cut short%s; %lu sent since arming\n",
                     (unsigned long)cut_at, reset ? ", then a reset" : "", (unsigned long)blocks);
    uint32_t stop_at, stops;
    sdfault_stop_state(&stop_at, &stops);
    if (stop_at)
        shell_printf(sh, "armed: the end of multi-block write %lu fails; %lu ended since arming\n",
                     (unsigned long)stop_at, (unsigned long)stops);
    uint32_t every, got, spoiled;
    sdfault_spoil_state(&every, &got, &spoiled);
    if (every)
        shell_printf(sh, "armed: every block %lu read is spoiled; %lu of %lu since arming\n",
                     (unsigned long)every, (unsigned long)spoiled, (unsigned long)got);
    if (!f->counting) {
        if (!read_at && !cut_at && !stop_at && !every)
            shell_printf(sh, "no fault armed\n");
        return;
    }
    if (f->armed != SDFAULT_OFF)
        shell_printf(sh, "armed: %s at write %lu; %lu since arming\n",
                     f->armed == SDFAULT_FAIL ? "fail" : "reboot", (unsigned long)f->at,
                     (unsigned long)f->writes);
    else    // a reboot that fired reset the board
        shell_printf(sh, "fired: write %lu failed; %lu since arming (later writes go through)\n",
                     (unsigned long)f->at, (unsigned long)f->writes);
}

// `sd fault [fail <N>|reboot <N>|read <N>|cut <N>|cut-reboot <N>|stop <N>|spoil <N>|off]`.
static void cmd_fault(shell_t *sh, const char *what, const char *count) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd fault");           // `&&` doesn't go on (#542)
        return;
    }
    uint32_t n = 0;
    bool extra = strtok(NULL, " ") != NULL;
    if (!what && !extra) {
        fault_show(sh);
        return;
    }
    if (what && !strcmp(what, "off") && !count && !extra) {
        sdfault_off();
        shell_printf(sh, "no fault armed\n");
        return;
    }
    if (what && !strcmp(what, "read") && !extra) {
        if (!fault_count(count, &n) || !sdfault_arm_read(n)) {
            shell_eprintf(sh, "usage: sd fault read <N>  (N: 1 to %lu, counting card reads from "
                              "now)\n", (unsigned long)SDFAULT_MAX_N);
            shell_job_misused(sh);
            return;
        }
        shell_printf(sh, "armed: card read %lu from now fails, the card not read\n",
                     (unsigned long)n);
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: fault: read armed at card read %lu "
               "(test command)", (unsigned long)n);
        return;
    }
    if (what && (!strcmp(what, "cut") || !strcmp(what, "cut-reboot")) && !extra) {
        bool reset = !strcmp(what, "cut-reboot");
        if (!fault_count(count, &n) || !sdfault_arm_cut(n, reset)) {
            shell_eprintf(sh, "usage: sd fault %s <N>  (N: 1 to %lu, counting blocks of 512 bytes "
                              "sent to the card from now)\n", what, (unsigned long)SDFAULT_MAX_N);
            shell_job_misused(sh);
            return;
        }
        shell_printf(sh, "armed: block %lu from now is cut short%s\n", (unsigned long)n,
                     reset ? ", and the board resets there" : "");
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: fault: %s armed at block %lu (test command)",
               what, (unsigned long)n);
        return;
    }
    if (what && !strcmp(what, "stop") && !extra) {
        if (!fault_count(count, &n) || !sdfault_arm_stop(n)) {
            shell_eprintf(sh, "usage: sd fault stop <N>  (N: 1 to %lu, counting multi-block writes "
                              "ended from now)\n", (unsigned long)SDFAULT_MAX_N);
            shell_job_misused(sh);
            return;
        }
        shell_printf(sh, "armed: the end of multi-block write %lu from now is said to have "
                         "failed\n", (unsigned long)n);
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: fault: stop armed at the end of multi-block "
               "write %lu (test command)", (unsigned long)n);
        return;
    }
    if (what && !strcmp(what, "spoil") && !extra) {
        if (!fault_count(count, &n) || !sdfault_arm_spoil(n)) {
            shell_eprintf(sh, "usage: sd fault spoil <N>  (N: 1 to %lu, every how many blocks of 512 "
                              "bytes read from the card)\n", (unsigned long)SDFAULT_MAX_N);
            shell_job_misused(sh);
            return;
        }
        shell_printf(sh, "armed: every block %lu read from now is spoiled, until 'sd fault off'\n",
                     (unsigned long)n);
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: fault: spoil armed for every block %lu read "
               "(test command)", (unsigned long)n);
        return;
    }
    sdfault_mode_t mode = !what ? SDFAULT_OFF
                        : !strcmp(what, "fail") ? SDFAULT_FAIL
                        : !strcmp(what, "reboot") ? SDFAULT_REBOOT : SDFAULT_OFF;
    if (mode == SDFAULT_OFF || extra || !fault_count(count, &n) || !sdfault_arm(mode, n)) {
        shell_eprintf(sh, "usage: sd fault [fail <N>|reboot <N>|read <N>|cut <N>|"
                          "cut-reboot <N>|stop <N>|spoil <N>|off]  "
                          "(N: 1 to %lu, counting card writes, reads, blocks or ends from now)\n",
                      (unsigned long)SDFAULT_MAX_N);
        shell_job_misused(sh);
        return;
    }
    if (mode == SDFAULT_FAIL)
        shell_printf(sh, "armed: card write %lu from now fails and isn't written; "
                         "later writes go through\n", (unsigned long)n);
    else
        shell_printf(sh, "armed: the board resets before card write %lu from now\n",
                     (unsigned long)n);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: fault: %s armed at card write %lu (test command)",
           what, (unsigned long)n);
}
#define SD_USAGE_FAULT "|fault [fail N|reboot N|read N|cut N|cut-reboot N|stop N|spoil N|off]|rbench [N|dir PATH]"

// --- `sd rbench`: where a directory sector's read time goes (#357 option 1), test builds only ---
//
// Reads only. Times the same sectors read one per card command (CMD17) and k per command (CMD18 +
// CMD12), on the card alone and decrypted (read_volume(): the layer's read without its read-ahead,
// #1007, so the rows measure the card and decryption as #357 did); then decryption alone.
// `sd rbench dir PATH` times a real lookup scan: fs_stat() of a name that isn't in PATH, which
// reads the whole directory through the file layer, ext4 and the full block layer, read-ahead
// included ("N sectors in M reads": M card commands). That is one call that can't feed the
// watchdog: PATH must be small enough to scan within SOS_WATCHDOG_MS (not a maildir with
// thousands of entries; #357).

#define RBENCH_MAX_K 64                     // sectors per command at most (32 KB buffer)

static uint64_t rbench_pass(uint8_t *buf, uint32_t start, uint32_t n, uint32_t k, bool layer,
                            bool *ok) {
    uint32_t raw_off = card_kind == KIND_ENCRYPTED ? SDCRYPT_OFFSET : 0;   // the same sectors
    uint64_t t0 = time_us_64();
    for (uint32_t s = 0; s < n && *ok; s += k) {
        block_dev_err_t r = layer ? read_volume(&card, buf, start + s, k)
                                  : read_blocks_logged(&card, buf, start + s + raw_off, k);
        *ok = r == SD_BLOCK_DEVICE_ERROR_NONE;
        wdog_feed();                        // 4096 commands can outlast SOS_WATCHDOG_MS
    }
    return time_us_64() - t0;
}

static void rbench_us_per_sector(shell_t *sh, uint64_t us, uint32_t n) {
    uint64_t ns = us * 1000 / n;            // per sector, in ns
    shell_printf(sh, "  %4llu.%03llu", ns / 1000000, (ns / 1000) % 1000);
}

static void rbench_dir(shell_t *sh, const char *dir) {
    // `dir` as the file commands take it: against the shell's working directory.
    static const char missing[] = "/rbench-no-such-name-7f3a";
    char path[256];
    bool ok = path_resolve(sh->cwd, dir, path, sizeof(path));
    size_t len = ok ? strlen(path) : 0;
    if (len && path[len - 1] == '/')
        len--;                              // the root: "/" + missing, not "//"
    if (!ok || len + sizeof(missing) > sizeof(path)) {
        shell_eprintf(sh, "sd rbench: path too long\n");
        shell_job_failed(sh);
        return;
    }
    memcpy(path + len, missing, sizeof(missing));
    const fs_cred_t *who = files_cred(sh);
    fs_stat_t st;
    for (int i = 0; i < 2; i++) {           // the second run: the same scan with the card warm
        uint64_t s0 = sdstat.since_boot.sectors_read;
        uint32_t c0 = io_stats.reads;
        uint64_t t0 = time_us_64();
        fs_err_t err = fs_stat(who, path, &st);
        uint64_t us = time_us_64() - t0;
        uint64_t sectors = sdstat.since_boot.sectors_read - s0;
        uint32_t cmds = io_stats.reads - c0;
        wdog_feed();
        if (err != FS_NOENT) {
            shell_eprintf(sh, "sd rbench: a lookup in %s gave \"%s\", not \"no such file\" (is it "
                              "a directory?)\n", dir, fs_strerror(err));
            shell_job_failed(sh);
            return;
        }
        shell_printf(sh, "dir scan %d: %llu sectors in %lu reads, %llu.%03llu ms", i + 1,
                     sectors, (unsigned long)cmds, us / 1000, us % 1000);
        if (sectors)
            shell_printf(sh, ", %llu.%03llu ms/sector", us / sectors / 1000,
                         us / sectors % 1000);
        shell_printf(sh, "\n");
    }
}

static void cmd_rbench(shell_t *sh, const char *arg, const char *arg2) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd rbench");
        return;
    }
    if (!mount(sh)) {
        shell_job_failed(sh);
        return;
    }
    shell_log_change(sh, "sd: rbench asked%s%.60s%s%.60s", arg ? " " : "", arg ? arg : "",
                     arg2 ? " " : "", arg2 ? arg2 : "");
    if (arg && !strcmp(arg, "dir")) {
        if (!arg2 || strtok(NULL, " ")) {
            shell_eprintf(sh, "usage: sd rbench dir <path>  (a directory small enough to scan "
                              "within the watchdog)\n");
            shell_job_misused(sh);
            return;
        }
        rbench_dir(sh, arg2);
        return;
    }
    uint32_t n = arg ? (uint32_t)strtoul(arg, NULL, 10) : 256;
    if (arg2 || n < RBENCH_MAX_K || n > 4096 || n % RBENCH_MAX_K) {
        shell_eprintf(sh, "usage: sd rbench [N]  (N sectors, a multiple of %d up to 4096; "
                          "default 256) | sd rbench dir <path>\n", RBENCH_MAX_K);
        shell_job_misused(sh);
        return;
    }
    // Contiguous sectors from the volume's first (FatFs's root directory sat there in the
    // measurements of #1005).
    uint32_t start = 0;
    uint32_t raw_off = card_kind == KIND_ENCRYPTED ? SDCRYPT_OFFSET : 0;
    if ((uint64_t)start + n + raw_off > card.state.sectors) {
        shell_eprintf(sh, "sd rbench: %lu sectors from %lu run past the card\n",
                      (unsigned long)n, (unsigned long)start);
        shell_job_failed(sh);
        return;
    }
    // DMA target: the card's reads; wiped (psram.md §3.2, §3.3)
    uint8_t *buf = heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, RBENCH_MAX_K * 512);
    if (!buf) {
        shell_eprintf(sh, "sd rbench: out of memory (needs %d KB)\n", RBENCH_MAX_K / 2);
        shell_job_failed(sh);
        return;
    }
    shell_printf(sh, "%lu sectors from %lu (the volume's start), %s card, SPI %lu kHz\n",
                 (unsigned long)n, (unsigned long)start,
                 card_kind == KIND_ENCRYPTED ? "encrypted" : "plain",
                 (unsigned long)(spi_get_baudrate(spi.hw_inst) / 1000));
    bool ok = true;
    rbench_pass(buf, start, n, 1, false, &ok);          // warm-up: the card's own caching
    shell_printf(sh, "ms per sector, by sectors per command:\n           ");
    static const uint8_t ks[] = {1, 2, 4, 8, 16, 32, 64};
    for (size_t i = 0; i < sizeof(ks); i++)
        shell_printf(sh, "  %8u", ks[i]);
    for (int layer = 0; layer < 2 && ok; layer++) {
        shell_printf(sh, "\n%-11s", layer ? "decrypting" : "card only");
        for (size_t i = 0; i < sizeof(ks) && ok; i++)
            rbench_us_per_sector(sh, rbench_pass(buf, start, n, ks[i], layer, &ok), n);
    }
    shell_printf(sh, "\n");
    if (ok && card_kind == KIND_ENCRYPTED) {
        uint64_t t0 = time_us_64();
        for (uint32_t s = 0; s < n && ok; s += RBENCH_MAX_K) {
            ok = sdcrypt_decrypt(&cs->crypt, buf, start + s, RBENCH_MAX_K);
            wdog_feed();
        }
        uint64_t us = time_us_64() - t0;
        shell_printf(sh, "decryption alone:");
        rbench_us_per_sector(sh, us, n);
        shell_printf(sh, "\n");
    }
    sdcrypt_wipe(buf, RBENCH_MAX_K * 512);  // decrypted card data
    heap_release(HEAP_FILES, buf);
    if (!ok) {
        shell_eprintf(sh, "sd rbench: a read failed (see the log)\n");
        shell_job_failed(sh);
    }
}
#else
#define SD_USAGE_FAULT ""
#endif

// --- dispatch ------------------------------------------------------------------------------------

// `sd detect`: the card-detect switch, as configured; `sd detect <gpio>|off` sets it (console).
// `sd detect raw` (console) reads the pin with the pull-down and then the pull-up, to check
// what a board's switch does: on a fresh boot with detect off, before anything pulled it up
// (RP2350-E9 can latch a floating pad high against a pull-down once it was high).
static void cmd_detect(shell_t *sh, const char *arg) {
    if (arg && !strcmp(arg, "raw")) {
        if (!shell_require_root(sh))
            return;
        unsigned g = detect_gpio >= 0 ? (unsigned)detect_gpio : 15;
        // Not a pin someone else is using (#560): `pin` driving it, or another feature's.
        const char *owner = pins_owner(g);
        if ((pin_changed_mask() & (1ull << g)) || (owner && strcmp(owner, DETECT_OWNER) != 0)) {
            shell_eprintf(sh, "not measured: GPIO%u is %s\n", g,
                          owner ? owner : "set by 'pin' (see 'pin')");
            shell_job_failed(sh);
            return;
        }
        // Card detect's own pin stays as it sets it up (input, pull-up); a free pin goes back
        // to its function and pulls.
        gpio_function_t func = gpio_get_function(g);
        bool pulled_up = gpio_is_pulled_up(g), pulled_down = gpio_is_pulled_down(g);
        gpio_init(g);
        gpio_set_dir(g, GPIO_IN);
        gpio_pull_down(g);
        busy_wait_us(1000);
        int down = gpio_get(g);
        gpio_pull_up(g);
        busy_wait_us(1000);
        int up = gpio_get(g);
        if (detect_gpio < 0) {
            gpio_set_pulls(g, pulled_up, pulled_down);
            gpio_set_function(g, func);
        }
        shell_printf(sh, "GPIO%u: %d with the pull-down, %d with the pull-up\n", g, down, up);
        return;
    }
    if (arg) {
        // `sd detect <gpio>|off`: a per-board setting (the firmware can't tell an open SJ1),
        // root's, as every setting that changes what the board does.
        bool off = !strcmp(arg, "off");
        unsigned long g = 0;
        bool bad = false;
        if (!off) {
            char *end;
            g = strtoul(arg, &end, 10);
            bad = !*arg || *end || g > CONFIG_SD_CARD_DETECT_MAX - 1;
        }
        if (bad) {
            shell_eprintf(sh, "usage: sd detect [<gpio>|off|raw]   the card-detect switch's GPIO "
                              "(15 on the PiCowbell with SJ1 closed)\n");
            shell_job_misused(sh);
            return;
        }
        const char *owner = off ? NULL : pins_owner((unsigned)g);
        if (owner && strcmp(owner, DETECT_OWNER) != 0) {
            shell_eprintf(sh, "not changed: GPIO%lu is %s's\n", g, owner);
            shell_job_failed(sh);
            return;
        }
        if (!off && (pin_changed_mask() & (1ull << g))) {
            // `pin` is driving it, and the console lock would put it back to no pull (#560).
            shell_eprintf(sh, "not changed: GPIO%lu was set by 'pin' (put it back with "
                              "'pin %lu in' first)\n", g, g);
            shell_job_failed(sh);
            return;
        }
        if (!shell_require_root(sh))
            return;
        if (shell_change_failed(sh, settings_set(sd_card_detect, off ? 0 : (uint8_t)(g + 1))))
            return;
        shell_log_change(sh, "config: sd card detect %s%s", off ? "off" : "GPIO",
                         off ? "" : arg);
        sdcard_detect_setup(off ? -1 : (int)g);
        if (off)
            shell_printf(sh, "card detect: off\n");
        else
            shell_printf(sh, "card detect: GPIO%lu, card %s\n", g, detect_present ? "in" : "out");
        return;
    }
    if (detect_gpio < 0) {
        shell_printf(sh, "card detect: off (no sd_card_detect in the configuration); a card "
                         "taken out is noticed at its next failed read or write\n");
        return;
    }
    shell_printf(sh, "card detect: GPIO%d, card %s (pin %d)\n", detect_gpio,
                 detect_present ? "in" : "out", gpio_get((uint)detect_gpio));
}

// `sd group`: write grouping over ext4 (docs/design/ext4.md §16, #1324). Calls share one journal
// commit, made at a limit (file data written, age, changed blocks held), at a sync, and in the
// "close" mode at the close of a written file. The four settings are the configuration's
// (decision 42): shown to any session, changed on the console, in force at once.
static const char *group_mode_word(fs_ext4_group_mode_t m) {
    return m == FS_EXT4_GROUP_OFF ? "off" : m == FS_EXT4_GROUP_CLOSE ? "close" : "sync";
}

static void group_show(shell_t *sh) {
    const sos_config_t *c = settings();
    fs_ext4_group_t g = ext4_card_group(c);
    static const char *const means[] = {
        "every call is committed by itself",
        "calls share a commit; the close of a written file commits",
        "calls share a commit; a close doesn't commit, a sync does",
    };
    shell_printf(sh, "mode:    %s%s: %s\n", group_mode_word(g.mode),
                 c->ext4_group_mode ? "" : " (default)", means[g.mode]);
    shell_printf(sh, "size:    %lu KB%s\n", (unsigned long)g.kb,
                 c->ext4_group_kb ? "" : " (default)");
    shell_printf(sh, "age:     %lu ms%s\n", (unsigned long)g.ms,
                 c->ext4_group_ms ? "" : " (default)");
    shell_printf(sh, "blocks:  %lu%s\n", (unsigned long)g.blocks,
                 c->ext4_group_blocks ? "" : " (default)");
    if (card.state.mounted)
        shell_printf(sh, "commits: %lu since the mount\n",
                     (unsigned long)fs_ext4_group_stats().commits);
}

// A limit's value: digits within the range, or "default" (0: unset). False for anything else.
static bool group_value(const char *s, unsigned min, unsigned max, unsigned *out) {
    if (!strcmp(s, "default")) {
        *out = 0;
        return true;
    }
    char *end;
    unsigned long v = strtoul(s, &end, 10);
    if (!*s || *end || strlen(s) > 6 || v < min || v > max)
        return false;
    *out = (unsigned)v;
    return true;
}

static const char *group_change(sos_config_t *cfg, void *arg) {
    const unsigned *four = arg;
    cfg->ext4_group_mode = (uint8_t)four[0];
    cfg->ext4_group_kb = (uint16_t)four[1];
    cfg->ext4_group_ms = (uint16_t)four[2];
    cfg->ext4_group_blocks = (uint8_t)four[3];
    return NULL;
}

static void cmd_group(shell_t *sh, const char *what, const char *value) {
    if (!what) {
        group_show(sh);
        return;
    }
    // The four as they would be: 0 in a field means unset, the board's default.
    const sos_config_t *c = settings();
    unsigned mode = c->ext4_group_mode, kb = c->ext4_group_kb, ms = c->ext4_group_ms,
             blocks = c->ext4_group_blocks;
    bool ok = false;
    if (!strcmp(what, "default") && !value) {
        mode = kb = ms = blocks = 0;
        ok = true;
    } else if (!value) {
        ;
    } else if (!strcmp(what, "mode")) {
        ok = true;
        if (!strcmp(value, "off"))
            mode = CONFIG_EXT4_GROUP_OFF;
        else if (!strcmp(value, "close"))
            mode = CONFIG_EXT4_GROUP_CLOSE;
        else if (!strcmp(value, "sync"))
            mode = CONFIG_EXT4_GROUP_SYNC;
        else if (!strcmp(value, "default"))
            mode = 0;
        else
            ok = false;
    } else if (!strcmp(what, "size")) {
        ok = group_value(value, CONFIG_EXT4_GROUP_KB_MIN, CONFIG_EXT4_GROUP_KB_MAX, &kb);
    } else if (!strcmp(what, "age")) {
        ok = group_value(value, CONFIG_EXT4_GROUP_MS_MIN, CONFIG_EXT4_GROUP_MS_MAX, &ms);
    } else if (!strcmp(what, "blocks")) {
        ok = group_value(value, CONFIG_EXT4_GROUP_BLOCKS_MIN, CONFIG_EXT4_GROUP_BLOCKS_MAX,
                         &blocks);
    }
    if (!ok) {
        shell_eprintf(sh, "usage: sd group [mode off|close|sync | size <KB, %u to %u> | "
                          "age <ms, %u to %u> | blocks <%u to %u> | default]   "
                          "('default' as a value: the board's)\n",
                      CONFIG_EXT4_GROUP_KB_MIN, CONFIG_EXT4_GROUP_KB_MAX, CONFIG_EXT4_GROUP_MS_MIN,
                      CONFIG_EXT4_GROUP_MS_MAX, CONFIG_EXT4_GROUP_BLOCKS_MIN,
                      CONFIG_EXT4_GROUP_BLOCKS_MAX);
        shell_job_misused(sh);
        return;
    }
    if (!shell_require_root(sh))
        return;
    unsigned four[] = {mode, kb, ms, blocks};
    if (shell_change_failed(sh, settings_change(group_change, four)))
        return;
    fs_ext4_group_t g = ext4_card_group(c);
    shell_log_change(sh, "config: sd group: mode %s, %lu KB, %lu ms, %lu blocks",
                     group_mode_word(g.mode), (unsigned long)g.kb, (unsigned long)g.ms,
                     (unsigned long)g.blocks);
    // In force from the next call that writes; a group open under the old settings ends at its
    // next limit or sync.
    ext4_card_group_apply(c);
    group_show(sh);
}

void sdcard_command(shell_t *sh, char *args) {
    char *sub = args ? strtok(args, " ") : NULL;
    char *arg = sub ? strtok(NULL, " ") : NULL;
    char *arg2 = arg ? strtok(NULL, " ") : NULL;
    if (checking) {
        // `sd` and `sd info` while a card job runs: its progress and the card's errors, from RAM
        // (card-jobs.md §5.6).
        char progress[CARD_JOB_LINE];
        if ((!sub || !strcmp(sub, "info")) && !arg && card_job_progress(progress, sizeof(progress))) {
            shell_printf(sh, "in use: %s\n", progress);
            say_errors(sh);
            return;
        }
        shell_eprintf(sh, "%s\n", busy_msg());
        shell_job_failed(sh);
        return;
    }
    if (!driver_init()) {
        shell_eprintf(sh, "sd: driver init failed\n");
        shell_job_failed(sh);
        return;
    }
    if (!sub || !strcmp(sub, "info"))
        cmd_info(sh);
    else if (!strcmp(sub, "test"))
        cmd_test(sh, arg, arg2);
    else if (!strcmp(sub, "format")) {
        // [plain] [erase] [inodes <KB>]: four words, and a fifth to refuse.
        const char *w[5] = { arg, arg2 };
        unsigned n = !arg ? 0 : !arg2 ? 1 : 2;
        while (n >= 2 && n < 5 && (w[n] = strtok(NULL, " ")) != NULL)
            n++;
        cmd_format(sh, w, n);
    }
    else if (!strcmp(sub, "adopt"))
        cmd_adopt(sh, arg);
    else if (!strcmp(sub, "check"))
        cmd_check(sh, arg, arg2);
    else if (!strcmp(sub, "scan"))
        cmd_scan(sh, arg, arg2, strtok(NULL, " ") != NULL);
    else if (!strcmp(sub, "probe"))
        cmd_probe(sh, arg, arg2 != NULL);
    else if (!strcmp(sub, "trim"))
        cmd_trim(sh, arg, arg2 != NULL);
    else if (!strcmp(sub, "health")) {
        // [--unstick] [<hex>]: two words, and a third to refuse.
        const char *w[3] = { arg, arg2 };
        unsigned n = !arg ? 0 : !arg2 ? 1 : 2;
        if (n == 2 && (w[2] = strtok(NULL, " ")) != NULL)
            n = 3;
        cmd_health(sh, w, n);
    }
    else if (!strcmp(sub, "bench")) {
        // [<MB>] [erase] [whole]: three words, and a fourth to refuse.
        const char *w[4] = { arg, arg2 };
        unsigned n = !arg ? 0 : !arg2 ? 1 : 2;
        while (n >= 2 && n < 4 && (w[n] = strtok(NULL, " ")) != NULL)
            n++;
        cmd_bench(sh, w, n);
    }
    else if (!strcmp(sub, "detect"))
        cmd_detect(sh, arg);
    else if (!strcmp(sub, "group"))
        cmd_group(sh, arg, arg2);
#ifdef SOS_TEST_COMMANDS
    else if (!strcmp(sub, "fault"))
        cmd_fault(sh, arg, arg2);
    else if (!strcmp(sub, "rbench"))
        cmd_rbench(sh, arg, arg2);
#endif
    else if (!strcmp(sub, "mount")) {
        // The way back after `sd unmount` (#766): only a person at the device asks for it.
        if (!shell_is_root(sh)) {
            shell_refuse_root(sh, "sd mount");
            return;
        }
        unmounted_by_hand = false;
        // A card that was refused is started again: it may be another one, which nothing tells
        // without card detect.
        if (!card.state.mounted)
            card.state.m_Status |= STA_NOINIT;
        shell_log_change(sh, "sd: mount asked");
        cmd_info(sh);                       // mounts it, and shows it (or why it didn't)
        if (!card.state.mounted)
            shell_job_failed(sh);
    } else if (!strcmp(sub, "unmount")) {
        if (files_in_use(sh))
            return;
        // It's for taking the card out, which needs someone at the device anyway; a session
        // could otherwise unmount it under everyone else.
        if (!shell_is_root(sh)) {
            shell_refuse_root(sh, "sd unmount");
            return;
        }
        shell_log_change(sh, "sd: unmount asked");
        if (!sdcard_unmount_by_hand("sd unmount")) {    // no quiet remount under the hand
            shell_eprintf(sh, UNMOUNT_LOST);
            shell_job_failed(sh);
        }
        shell_printf(sh, "unmounted; safe to remove the card\n");
    } else {
        shell_eprintf(sh, "usage: sd [info|test [KB [keep]]|format [plain] [erase]|"
                          "adopt [lost]|mount|unmount|check [force|fix]|scan [<from> [<count>]]|probe [full]|"
                          "trim [dry]|\n");
        shell_eprintf(sh, "          health [--unstick] [<hex>]|bench [<MB>] [erase] [whole]|"
                          "detect|group" SD_USAGE_FAULT "]\n");
        shell_job_misused(sh);
    }
}

// --- sync, poweroff, reboot ---------------------------------------------------------------------

const char *sdcard_commit(void) {
    if (!card.state.mounted || checking)
        return NULL;                        // nothing of the file system's is held back
    fs_err_t err = fs_sync_all();
    return err == FS_OK ? NULL : fs_strerror(err);
}

bool sdcard_read_only(void) {
    return card.state.mounted && !checking && fs_ext4_read_only() != FS_EXT4_WRITABLE;
}

const char *sdcard_busy(void) {
    return hold_busy();
}

bool sdcard_unmount_by_hand(const char *cause) {
    unmounted_by_hand = true;               // no quiet remount (sdcard_mount_retry())
    by_hand_cause = cause;
    card_lost = false;
    bool ok = unmount_told();
    drop_card(cause);
    return ok;
}

// --- for the `card` health check ----------------------------------------------------------------

// While a card job holds the card, core 1 adds to the counters as core 0 reads them: a 64-bit
// total can be half written, and since_init and since_boot are added to one after the other. Copy
// until two copies in a row agree (card-jobs.md §5.4): the counters only go up (an init's reset of
// since_init aside), so two equal copies mean nothing was written between them. A few tries are
// plenty, since a copy takes far less time than a block read; after 16, the last copy is returned
// as it is.
void sdcard_counters(sdcard_counters_t *out) {
    memcpy(out, &sdstat, sizeof(*out));
    for (int tries = 0; tries < 16; tries++) {
        sdcard_counters_t again;
        __compiler_memory_barrier();        // read sdstat afresh, not the copy above
        memcpy(&again, &sdstat, sizeof(again));
        if (memcmp(out, &again, sizeof(again)) == 0)
            break;
        memcpy(out, &again, sizeof(*out));
    }
    out->khz_set = clock_asked_khz();
    // The SPI block's divider, once the driver has set it up (a block still in reset isn't read);
    // after a failed initialisation, or before the first, the one a card would be started at.
    out->khz = sdstat.inits && !sdstat.last_init_failed ? spi_get_baudrate(spi.hw_inst) / 1000
                                                  : clock_khz();
}

void sdcard_health_state(sdcard_health_t *out) {
    out->mounted = card.state.mounted;
    out->encrypted = card_kind == KIND_ENCRYPTED;
    // Locked because the key doesn't open it: not for lack of a key yet (a board not set up)
    // or of memory, which mount() looks at again.
    out->locked = card_kind == KIND_LOCKED && !locked_without_key && !locked_no_memory;
    out->fs = card.state.mounted ? mounted_kind : NULL;
    out->busy = hold_busy() ? hold_busy()
              : unmounted_by_hand ? "card unmounted by hand" : NULL;
    out->generation = mount_generation;
}
