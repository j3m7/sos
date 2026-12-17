// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// microSD card on the PiCowbell Adalogger (exploratory). The slot is wired to SPI0:
// GPIO18 SCK, GPIO19 MOSI, GPIO16 MISO, GPIO17 CS. The socket's card-detect switch reaches
// GPIO15 only if the board's SJ1 solder jumper is closed (open from the factory), so it is used
// only when the configuration names the pin (sd_card_detect, #191); see "card detect" below.
//
// Driver and FAT/exFAT filesystem: carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico (lib/sdcard, lib/fatfs).

#include "files/sdcard.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/spi.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

#include "hw_config.h"
#include "my_debug.h"
#include "sd_card.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/random.h>

#include "core/cardpaths.h"
#include "core/core1.h"
#include "core/decimal.h"
#include "shell/pin_cmd.h"
#include "time/tzshow.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/pins.h"
#include "core/settings.h"
#include "core/wdog.h"
#include "files/files.h"
#include "files/path.h"
#include "files/card_job.h"
#include "files/cardkey.h"
#include "fs/fs_fat.h"
#include "fs/fs_vol.h"
#include "files/cardid.h"
#include "files/fsck.h"
#include "files/fsck_check.h"
#include "files/fsck_plan.h"
#include "files/fsck_repair.h"
#include "files/readahead.h"
#ifdef SOS_FS_EXT4
#include "files/bounce.h"
#include "fs/ext4_card.h"
#include "fs/fs_ext4.h"
#include "fs/ext4_format.h"
#endif
#if SOS_HAVE_DIRTABLE
#include "fs/fat/dirtable_board.h"
#endif
#include "files/stage.h"
#include "files/sd_probe.h"
#include "files/sd_scan.h"
#include "files/sdcrypt.h"
#ifdef SOS_TEST_COMMANDS
#include "core/fault.h"
#include "files/sdfault.h"
#endif
#if SOS_HAVE_FSOPS
#include "files/fsops.h"
#endif

// --- hardware configuration (called by the library) ------------------------------------------

static spi_t spi = {
    .hw_inst = spi0,
    .sck_gpio = PINS_SD_SCK,            // core/pins.h: the pins `pin` and the settings refuse
    .mosi_gpio = PINS_SD_MOSI,
    .miso_gpio = PINS_SD_MISO,
    // 25 MHz: the SD spec's maximum in SPI mode. Measured with a 64 GB SDXC card: about
    // 2.2 MB/s write, 1.75 MB/s read (12.5 MHz: 1.2 / 1.0). 37.5 MHz also worked on that card
    // (3.1 / 2.3 MB/s) but is out of spec; 75 MHz fails card init. `sd speed` changes it.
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

// While formatting (one long FatFs call), feed the watchdog from each block write: the main loop
// doesn't run until it returns, but every completed write is progress.
static bool formatting;
static block_dev_err_t (*lib_write_blocks)(sd_card_t *, const uint8_t *, uint32_t, uint32_t);
static block_dev_err_t (*lib_read_blocks)(sd_card_t *, uint8_t *, uint32_t, uint32_t);
static uint32_t (*lib_get_num_sectors)(sd_card_t *);

static readahead_t ra;                  // the layer's read-ahead (#1007), below

// The driver's sync: closes a multi-block write it left open (CMD25) and waits for the card. A
// write the layer was told worked may only be on the card once this succeeds (#247, #494), and
// the read-ahead already holds its new sectors: if the sync fails, the card may still have the
// old ones, so the held copies are dropped and the next read asks the card.
static block_dev_err_t card_sync(sd_card_t *c) {
    block_dev_err_t r = c->sync(c);
    if (r != SD_BLOCK_DEVICE_ERROR_NONE)
        readahead_drop(&ra);
    return r;
}

// The card's size, from what init stored: it can't change while the card stays initialized, and
// asking the card again isn't safe. The driver leaves a multi-block write (CMD25) open between
// calls so that contiguous writes can go on; its size query (CMD9) doesn't close it first, so a
// query right after a long write (f_mkfs asks again at the end of a format, after writing the
// FATs) lands inside the open write, and the card rejects the next write with nonsense status
// bits (issue #247: FAT32 formats failed with 1572). Only without a stored size is the card asked,
// after closing any open write.
static uint32_t get_num_sectors_cached(sd_card_t *c) {
    if (c->state.sectors)
        return c->state.sectors;
    card_sync(c);
    return lib_get_num_sectors(c);
}

bool sdcard_sync(void) {
    return card_sync(&card) == SD_BLOCK_DEVICE_ERROR_NONE;
}

// Long calls (freecount_get(), sdcard.h): every block read is progress, so it feeds the watchdog.
static bool long_call;              // set on core 0; core 1 never feeds the watchdog

bool sdcard_long_call(bool on) {
    bool was = long_call;
    long_call = on;
    return was;
}

// The card through the driver itself, as the library's FatFs glue does it (lib/sdcard/src/
// glue.c), so these say nothing to FatFs: the status (card detect read first), initialization
// (the driver set up first), and the volume's sectors through the block hooks, decrypted or
// encrypted on an encrypted card.
static bool driver_init(void);

static DSTATUS card_status(void) {
    sd_card_detect(&card);                  // fast: a GPIO read
    return card.state.m_Status;
}

static DSTATUS card_initialize(void) {
    if (!driver_init())
        return STA_NOINIT;
    DSTATUS st = card_status();
    if (st & STA_NODISK)
        return st;
    return card.init(&card);
}

static bool card_read(uint8_t *buf, uint32_t sector, uint32_t count) {
    return card.read_blocks(&card, buf, sector, count) == SD_BLOCK_DEVICE_ERROR_NONE;
}

static bool card_write(const uint8_t *buf, uint32_t sector, uint32_t count) {
    return card.write_blocks(&card, buf, sector, count) == SD_BLOCK_DEVICE_ERROR_NONE;
}

static struct { uint32_t writes, reads, sectors, last_sector, last_count; } io_stats;

#ifdef SOS_FS_EXT4
// `sd format`'s card job while its task runs on core 1: every block it writes is its progress
// and its heartbeat (format_wrote(), with the format below).
static card_job_t *volatile format_job;
static void format_wrote(uint32_t count);
#endif

// A card that stopped answering (pulled out, or dead): the block hooks set this on the driver's
// "not there" errors, and the dead mount is dropped at the next safe point (settle_lost(): not
// inside a FatFs call), so the quiet once-a-minute retry, or the next file command, mounts the
// card afresh when it answers again (#191). A CRC or write error alone doesn't count: those are
// errors on a card that is there.
static bool card_lost;

static int detect_gpio = -1;                // card detect's pin (below); -1: not used
static bool detect_present;                 // its debounced state: a card in the socket

// Card detect is on and says the socket is empty: nothing to initialize or mount (#451).
static bool detect_says_empty(void) {
    return detect_gpio >= 0 && !detect_present;
}

static void note_failure(block_dev_err_t r) {
    if (detect_gpio >= 0)
        return;                             // the switch says whether the card is there
    if (r & (SD_BLOCK_DEVICE_ERROR_NO_RESPONSE | SD_BLOCK_DEVICE_ERROR_NO_DEVICE |
             SD_BLOCK_DEVICE_ERROR_NO_INIT))
        card_lost = true;
}

static block_dev_err_t read_blocks_logged(sd_card_t *c, uint8_t *buf, uint32_t sector,
                                          uint32_t count) {
    block_dev_err_t r = lib_read_blocks(c, buf, sector, count);
    io_stats.reads++;
    if (r == SD_BLOCK_DEVICE_ERROR_NONE) {
        SDSTAT_COUNT(sectors_read, count);
    } else {
        SDSTAT_COUNT(failed_reads, 1);
        sdstat.last_error = (int)r;
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR,
               "sd: reading %lu sectors at %lu failed (%d)", (unsigned long)count,
               (unsigned long)sector, (int)r);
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
#if SOS_HAVE_FSOPS
    // The removal trace saw a MISMATCH (files/fsops.h): the card keeps what it has, for reading.
    // Not a card failure: no log line per write, no remount.
    if (fsops_latched()) {
        SDSTAT_COUNT(failed_writes, 1);
        sdstat.last_error = SD_BLOCK_DEVICE_ERROR_WRITE_PROTECTED;
        return SD_BLOCK_DEVICE_ERROR_WRITE_PROTECTED;
    }
#endif
#ifdef SOS_TEST_COMMANDS
    sdfault_action_t fault = sdfault_write();      // `sd fault`: test builds only
    if (fault != SDFAULT_PASS) {
        block_dev_err_t f = fault_fire(c, fault, sector, count);
        SDSTAT_COUNT(failed_writes, 1);     // as FatFs sees it
        sdstat.last_error = (int)f;
        return f;
    }
#endif
    block_dev_err_t r = lib_write_blocks(c, buf, sector, count);
    io_stats.writes++;
    io_stats.sectors += count;
    io_stats.last_sector = sector;
    io_stats.last_count = count;
    if ((formatting || long_call) && get_core_num() == 0)
        wdog_feed();                        // core 0's: a card job on core 1 doesn't feed it
#ifdef SOS_FS_EXT4
    if (format_job && get_core_num() == 1)
        format_wrote(count);
#endif
    if (r == SD_BLOCK_DEVICE_ERROR_NONE) {
        SDSTAT_COUNT(sectors_written, count);
    } else {
        SDSTAT_COUNT(failed_writes, 1);
        sdstat.last_error = (int)r;
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR,
               "sd: writing %lu sectors at %lu failed (%d)", (unsigned long)count,
               (unsigned long)sector, (int)r);
        note_failure(r);
    }
    return r;
}

// --- encryption (see files/sdcrypt.h) ----------------------------------------------------------
//
// Between FatFs and the driver: on an encrypted card, FatFs's sector n is the card's sector
// n + SDCRYPT_OFFSET, decrypted after reading and encrypted before writing. The kind of card is
// found at each mount (detect()).

static enum {
    KIND_UNKNOWN,           // not mounted since the card was (re)initialized
    KIND_PLAIN,
    KIND_ENCRYPTED,         // the layer is on
    KIND_LOCKED,            // encrypted, but this board's card key doesn't open it (or there is none)
    KIND_UNSUPPORTED,       // encrypted in a format this firmware doesn't know
} card_kind;
static uint8_t card_id[SDCRYPT_ID_LEN];

// The layer's working memory, 7.5 KB, on the heap (HEAP_FILES) only while it's needed: for the
// moment it takes to look at a card's header, and from then on if the card is encrypted, until
// it is unmounted, taken out or reformatted. A board with a plain card, or none, doesn't hold
// it. KIND_ENCRYPTED implies it is there.
typedef struct {
    sdcrypt_t crypt;
    uint8_t buf[8 * SDCRYPT_SECTOR];        // sectors encrypted before writing; header sectors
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
// answered. Reads while unmounted (`sd check`) go a sector at a time, as before.

static uint32_t mount_generation;   // counts mounts, for sdcard_generation()
static int ra_kind = -1;            // the card_kind and mount `ra` holds sectors of
static uint32_t ra_generation;
static block_dev_err_t ra_err;      // the last fetch's error, for read_ahead()

#ifdef SOS_FS_EXT4
// A plain card's SRAM buffer for the ext4 backend's PSRAM buffers (sdcard_volume_read()), from
// the mount on a board with PSRAM until the layer's memory goes (crypt_off()). An encrypted card
// uses the layer's own (cs->buf).
#define VOL_BOUNCE 4096u
static uint8_t *vol_bounce;
#endif

static void ra_off(void) {
    if (ra.buf)
        sdcrypt_wipe(ra.buf, READAHEAD_BYTES);  // decrypted sectors, on an encrypted card
    heap_release(HEAP_FILES, ra.buf);
    readahead_init(&ra);
    ra_kind = -1;
#ifdef SOS_FS_EXT4
    heap_release(HEAP_FILES, vol_bounce);       // a plain card's sectors: nothing secret
    vol_bounce = NULL;
#endif
}

// The card was mounted: the buffer, taken now rather than at the first scan so it doesn't pin the
// middle of the heap later. Without the memory, reads go a sector at a time.
static void ra_mounted(void) {
    if (!ra.buf)    // DMA target (psram.md §3.2)
        ra.buf = heap_alloc_reserved_in(HEAP_FILES, HEAP_INTERNAL, READAHEAD_BYTES);
}

#ifdef SOS_FS_EXT4
static bool in_psram(const void *p) {
    return heap_pool_ready(HEAP_POOL_PSRAM) && heap_pool_of(p) == HEAP_POOL_PSRAM;
}

// The SRAM buffer a PSRAM buffer goes through, and its sectors; NULL when there is none.
static uint8_t *vol_sram(uint32_t *sectors) {
    if (card_kind == KIND_ENCRYPTED && cs) {
        *sectors = sizeof(cs->buf) / SDCRYPT_SECTOR;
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

#endif

static void crypt_off(void) {
    ra_off();
    fs_card_event(FS_CARD_OFF);         // dirtable §5.4: every path that remounts or rewrites passes here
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

// A read through the read-ahead: FatFs's every read, and under ext4 the single-sector ones of a
// mounted card (read_blocks_layer()). Under ext4 it is its own function, not inlined, so that
// the reads that go straight to the card don't carry its frame; under FatFs every read comes
// here, and it is part of read_blocks_layer() as it was.
#ifdef SOS_FS_EXT4
__attribute__((noinline))
#endif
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
    // `sd fault read`: the nth read request FatFs (or `sd check`) makes fails, as asked, whether
    // or not the read-ahead holds it, and the card isn't read: what the caller sees (health.md
    // §9.9). The read-ahead isn't touched, so the reads after it behave as they would have.
    if (sdfault_read()) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: fault: reading %lu sectors at %lu failed "
               "on purpose, the card not read (sd fault)", (unsigned long)count,
               (unsigned long)sector);
        SDSTAT_COUNT(failed_reads, 1);
        sdstat.last_error = (int)SD_BLOCK_DEVICE_ERROR_CRC;
        return SD_BLOCK_DEVICE_ERROR_CRC;
    }
#endif
#ifdef SOS_FS_EXT4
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
    if ((long_call || formatting) && get_core_num() == 0)
        wdog_feed();                        // lwext4's format reads as well as writes
    return r;
#else
    block_dev_err_t r = read_ahead(c, buf, sector, count);
    if (long_call && get_core_num() == 0)
        wdog_feed();                        // a long call: progress (sdcard_long_call())
    return r;
#endif
}

// The volume's sectors, encrypted on an encrypted card.
static block_dev_err_t write_volume(sd_card_t *c, const uint8_t *buf, uint32_t sector,
                                    uint32_t count) {
    if (card_kind != KIND_ENCRYPTED)
        return write_blocks_fed(c, buf, sector, count);
    // The caller's buffer (FatFs's window, or the caller's data) must not change: encrypt into
    // cs->buf, a chunk at a time.
    const uint32_t chunk = sizeof(cs->buf) / SDCRYPT_SECTOR;
    while (count) {
        uint32_t n = count < chunk ? count : chunk;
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
// The kind of the card the last mount attempt refused for not being exFAT ("FAT32", ...), or
// NULL: `sd info` names it. Cleared at every mount attempt.
static const char *refused_kind;
// The mounted volume's kind ("exFAT"), as the mount said: `sd info` and the health state.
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
// initialized. Fills `info` on SDCRYPT_OK; *from_backup says the backup opened it.
static int open_card(sdcrypt_info_t *info, bool *from_backup) {
    uint8_t *primary = cs->buf, *backup = cs->buf + SDCRYPT_SECTOR;
    // An unreadable sector 0 is what the backup header is for (#561): it can still open the
    // card, and repair_after_mount() writes sector 0 again from it.
    bool have_primary = read_blocks_logged(&card, primary, 0, 1) == SD_BLOCK_DEVICE_ERROR_NONE;
    bool have_backup = read_blocks_logged(&card, backup, SDCRYPT_BACKUP, 1) ==
                       SD_BLOCK_DEVICE_ERROR_NONE;
    if (!have_primary && !have_backup) {
        memset(info, 0, sizeof(*info));
        return SDCRYPT_PLAIN;   // unreadable: FatFs will say so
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
        no_memory("not enough memory to look at the card (7.5 KB): free some and try again",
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
    // init runs on every card_initialize() and every FatFs disk_initialize() (its remounts),
    // also when the card is already up: detect only on a real initialization (or if the kind
    // was forgotten), so a locked card is logged once per insertion rather than at every try.
    bool was_up = !(c->state.m_Status & STA_NOINIT);
    if (!was_up) {
        refused_logged = false;             // another card, perhaps: its refusal is logged again
        // A real initialisation: the `sd-bus` window starts again, with this one's own errors.
        memset(&sdstat.since_init, 0, sizeof(sdstat.since_init));
        sdstat.inits++;
        sdstat.init_at_s = (uint32_t)(time_us_64() / 1000000);
    }
    sdstat_initialising = true;
    DSTATUS st = lib_init(c);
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

// `sd check` is running (docs/design/sd-check.md §2): nothing else may reach the card, so
// nothing mounts it, and the other `sd` commands refuse. Set from the check's start to its end
// (check_end()).
static bool checking;
#define CHECKING_MSG "the card is being checked (sd check)"
// Why the card can't be reached now that `checking` is set: CHECKING_MSG, or the card job's
// hold (card-jobs.md §5.6). Below the hold.
static const char *busy_msg(void);
// "<job> running" while a card job holds the card, else NULL.
static const char *hold_busy(void);
// The configuration was erased during the check (sdcard_owner_gone()): the layer is off, so the
// check would read ciphertext. Tested before every step.
static bool check_stop;
// The check is `sd check fix`'s (design §10.3): it may write, and it logs as "sd: check fix:".
static bool check_fix;
static void check_orphaned(void);

typedef enum {
    CARD_READY,         // initialized; the layer matches the card (plain, or encrypted and open)
    CARD_NONE,          // no card (initialization failed)
    CARD_REFUSED,       // locked or unsupported: kind_why says why (told to `sh` when there is one)
} card_open_t;

// Initialize the card if it isn't and find its kind, with the retries a mount gets: a card
// locked for lack of a key is looked at again once there is one, one locked for lack of memory
// is tried again, and one whose kind was forgotten is detected again. Afterwards card_read()
// reads the volume (decrypted on an encrypted card). Used by mount() and by `sd check`.
static card_open_t card_open(shell_t *sh) {
    if (detect_says_empty())
        return CARD_NONE;                   // no init attempt, no driver error lines (#451)
    if (card_initialize() & STA_NOINIT)
        return CARD_NONE;
    if (card_kind == KIND_LOCKED && locked_without_key) {
        // The board has been set up since (it has an owner secret now): the answer, or at
        // least the reason, may be different.
        uint8_t key[CARDKEY_LEN];
        if (cardkey_load(key) != CARDKEY_NONE)     // or no memory now: detect() says so
            card_kind = KIND_UNKNOWN;
        sdcrypt_wipe(key, sizeof(key));
    }
    if (card_kind == KIND_LOCKED && locked_no_memory)
        card_kind = KIND_UNKNOWN;           // there may be memory now
    if (card_kind == KIND_UNKNOWN)          // initialized earlier, kind forgotten since
        detect();
    if (card_kind == KIND_LOCKED || card_kind == KIND_UNSUPPORTED) {
        if (sh && locked_no_memory)
            shell_eprintf(sh, "sd: %s\n", kind_why);
        else if (sh)
            shell_eprintf(sh, "sd: %s; `sd format` erases it for use here\n", kind_why);
        return CARD_REFUSED;
    }
    return CARD_READY;
}

static uint64_t last_mount_us;          // when the last mount attempt ended

uint64_t sdcard_last_mount_us(void) {
    return last_mount_us;
}

static bool last_mount_no_card;         // the last mount found no card (sdcard_last_mount_no_card)

// Set by `sd unmount` (the card is about to come out) and by the end of `sd check`. While it is
// set nothing mounts the card: not a file command, SFTP, Lua, mail, TLS or the log writer (#766).
// Cleared only by an act on the card in the socket: `sd mount`, a card put in (card
// detect), or a confirmed `sd format`.
static bool unmounted_by_hand;
// What set it, for the refusal: "sd unmount", "sd check" or "sd check fix".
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

#ifdef SOS_FS_EXT4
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

// What the ext4 backend counts, logged from the poll, each once per mount when it starts (the
// layer never writes the log, §4.6): read-only after an error, the cache dropped unwritten while
// read-only, a long removal held back, a group of calls lost with the error (decision 45: the
// calls had returned, and a commit made by the poll has no caller to tell). Looked at before a
// lost card is settled, so a card that went read-only as it was pulled out still says so.
static void ext4_logs(void) {
    static fs_card_t seen;                  // the mount the flags below are for
    static bool ro_logged, drained_logged, held_logged, lost_logged;
    fs_card_t now = fs_card_id();           // 0 while unmounted: the last mount's state stays
    if (now && now != seen) {
        seen = now;
        ro_logged = drained_logged = held_logged = lost_logged = false;
    }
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
    if (!card.state.mounted || checking || formatting)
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
            next_us = now + (wait < 5000000u ? wait : 5000000u);
            loop_due(next_us);
        }
    }
    uint32_t group_ms = fs_ext4_group_wait_ms();
    if (group_ms != UINT32_MAX)
        loop_due(now + (uint64_t)(group_ms ? group_ms : 1) * 1000u);
}
#endif

// A volume the backend refused (FS_MOUNT_REFUSED), with the backend's words for it: the mount's
// message, and `sd info`'s volume line.
#ifdef SOS_FS_EXT4
// ext4 of another shape than `sd format` makes (fs/ext4_shape.h, docs/design/ext4.md §5.5):
// what differs, and the way out.
#define REFUSED_FMT "sd: the card's ext4 volume isn't one SOS makes (%s): 'sd format' on the " \
                    "console erases and formats it"
#define REFUSED_INFO "volume: ext4 (not used: %s)\n"
#else
#define REFUSED_FMT CARDFS_REFUSED_FMT         // exFAT only (fs/fat/cardfs.h)
#define REFUSED_INFO "volume: %s (not used: exFAT only)\n"
#endif

static bool mount(shell_t *sh) {
    if (card.state.mounted)
        return true;
    if (checking)                           // the callers say so (sdcard_mount(), the commands)
        return false;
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
        return false;
    }
    // No card: no fs_mount(), so that no volume is left for a later path call (SFTP, Lua, a
    // cleanup) to mount a card put in meanwhile behind SOS's back: no sweep, no new
    // generation, `mounted` false (#445 review). Said as a mount would (fs_no_card()).
    fs_why_t why = { 0 };
    const char *kind = "", *refusal = "";
    fs_mount_t m = FS_MOUNT_FAILED;
#ifdef SOS_FS_EXT4
    ext4_card_group_apply(settings());          // write grouping, as the configuration has it
#endif
    if (open == CARD_NONE)
        fs_no_card(&why);
#ifdef SOS_FS_EXT4
    else if (!vol_open())
        why = (fs_why_t){ "not enough memory for the card's buffer (4 KB)", ENOMEM };
    else if (ext4_card_attach(&why)) {          // the device, over the volume opened above
        // A recovery inside the mount is one long call: every block read or written feeds the
        // watchdog until it returns (docs/design/ext4.md §5.5).
        bool was_long = long_call;
        long_call = true;
        m = fs_mount(&why, &kind, &refusal);
        long_call = was_long;
    }
    if (m == FS_MOUNTED) {
        sdcard_count_mount();                   // sdcard_generation(): `card` health's
    } else {
        heap_release(HEAP_FILES, vol_bounce);   // only a mounted card keeps it
        vol_bounce = NULL;
    }
#else
    else
        m = fs_mount(&why, &kind, &refusal);
#endif
    last_mount_us = time_us_64();
    last_mount_no_card = open == CARD_NONE || (m == FS_MOUNT_FAILED && detect_says_empty());
    uint32_t ms = (uint32_t)((last_mount_us - t0) / 1000);
    if (m == FS_MOUNT_FAILED && detect_says_empty()) {
        // The switch already said so: no init was tried, so nothing failed (#451).
        if (sh)
            shell_eprintf(sh, "sd: no card in the socket (card detect)\n");
        return false;
    }
    if (m == FS_MOUNT_FAILED) {                     // the backend let the failed volume go
        if (sh)
            shell_eprintf(sh, "mount failed: %s (%d) after %lu ms\n", why.words, why.code,
                         (unsigned long)ms);
        else if (!quiet)
            sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING,
                   "sd: mount failed: %s (%d)", why.words, why.code);
        return false;
    }
    if (m == FS_MOUNT_REFUSED) {
        // Let go by the backend, so no later path call can mount it behind SOS's back (as for
        // no card above), and the key forgotten: an encrypted card's layer isn't kept for a
        // card that isn't used. Nothing was written: a mount only reads.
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
    card.state.mounted = true;                      // counted by the backend: sdcard_count_mount()
    mounted_kind = kind;
    ra_mounted();
    if (card_kind == KIND_ENCRYPTED)
        repair_after_mount();
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
           "sd: mounted %s%s in %lu ms", mounted_kind,
           card_kind == KIND_ENCRYPTED ? " (encrypted)" : "", (unsigned long)ms);
    // Settle and empty the staging directories (docs/design/fs-layout.md §4): a few small files
    // at most, before anything can stage a new one. Part of the mount, so a long call too: over
    // ext4 each rename or removal is a journal transaction of several block writes.
    bool was_long = long_call;
    long_call = true;
    unsigned left = stage_sweep(&FS_SYSTEM, sweep_say, NULL);  // as the records say: the firmware's
    long_call = was_long;
    if (left)
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: staged files left in place; see above");
    return true;
}

static void cmd_info(shell_t *sh) {
    if (unmounted_by_hand && !card.state.mounted) {
        shell_printf(sh, "card:   unmounted by hand ('sd mount' mounts it again)\n");
        return;
    }
    if (!mount(sh)) {
        say_card(sh, CARD_SAY_INFO, false);     // a card that can't be opened, named (#663)
        if (refused_kind)                       // and why it isn't used (exfat-only.md §3.2)
            shell_printf(sh, REFUSED_INFO, refused_kind);
        return;
    }
    fs_volume_t vol;
    fs_why_t why = { 0 };
    fs_err_t err = fs_volume(&vol, FS_VOLUME_FREE, &why);
    uint64_t card_mb = (uint64_t)card.state.sectors * 512 / (1024 * 1024);
    shell_printf(sh, "card:   %s, %llu MB, SPI clock %lu kHz\n", card_type(),
                 (unsigned long long)card_mb, (unsigned long)(spi_get_baudrate(spi.hw_inst) / 1000));
    say_card(sh, CARD_SAY_INFO, true);
    const sdcard_ctr_t *i = &sdstat.since_init, *b = &sdstat.since_boot;
    unsigned long i_failed = (unsigned long)i->failed_reads + i->failed_writes;
    unsigned long i_retried = (unsigned long)i->crc + i->cmd + i->write;
    unsigned long b_failed = (unsigned long)b->failed_reads + b->failed_writes;
    unsigned long b_retried = (unsigned long)b->crc + b->cmd + b->write;
    shell_printf(sh, "errors: since init %lu failed, %lu retried, %lu timeouts; since boot %lu "
                     "failed, %lu retried, %lu timeouts (health state-dump: by kind)\n",
                 i_failed, i_retried, (unsigned long)i->timeout, b_failed, b_retried,
                 (unsigned long)b->timeout);
    if (card_kind == KIND_ENCRYPTED) {
        char id[2 * SDCRYPT_ID_LEN + 1];
        hex(id, card_id, SDCRYPT_ID_LEN);
        shell_printf(sh, "crypt:  XTS-AES-128, card id %s\n", id);
    } else {
        shell_printf(sh, "crypt:  none (a plain card)\n");
    }
    if (err != FS_OK) {
        shell_printf(sh, "free:   f_getfree failed: %s\n", why.words);
        return;
    }
#ifdef SOS_FS_EXT4
    const char *unit = "block";
#else
    const char *unit = "cluster";
#endif
    shell_printf(sh, "volume: %s, %llu MB, %llu MB free, %s %llu bytes\n", vol.kind,
                 (unsigned long long)(vol.total >> 20), (unsigned long long)(vol.free_bytes >> 20),
                 unit, (unsigned long long)vol.unit);
#ifdef SOS_FS_EXT4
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
#endif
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

// "test file dated ...". Its own frame: the stat (288 bytes) is on the stack only while the
// date is read, not under the rest of test_run()'s calls.
static void __attribute__((noinline)) say_test_date(shell_t *sh, const fs_cred_t *who,
                                                     const char *name) {
    fs_stat_t st;
    if (fs_stat(who, name, &st) == FS_OK) {
        char date[TZSHOW_LEN];
        if (fs_dated(st.mtime))
            tzshow(st.mtime, TZSHOW_DATE_TIME, date, sizeof(date));
        else                                // no clock: FAT's date 0, as FatFs gave it
            tzshow_fat(0, 0, TZSHOW_DATE_TIME, date, sizeof(date));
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
                 wus / 1000, kb * 1000000ull / wus, worst / 1000);
    shell_printf(sh, "read  %u KB: %llu ms (%llu KB/s), data %s\n", kb, rus / 1000,
                 kb * 1000000ull / rus, ok ? "verified" : "MISMATCH");
}

static void cmd_test(shell_t *sh, const char *size_kb, const char *keep) {
    int blocks = size_kb ? atoi(size_kb) / 4 : 64;     // default 256 KB
    if (blocks < 1 || blocks > 16384 || (keep && strcmp(keep, "keep"))) {
        shell_eprintf(sh, "usage: sd test [KB [keep]], 4 to 65536 KB; keep leaves " CARD_SD_TEST_FILE "\n");
        shell_job_failed(sh);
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
    // DMA target: f_read's and f_write's buffer (psram.md §3.2)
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
    shell_eprintf(sh, "files are open (%d holder%s: a file command, an SFTP transfer, a script's "
                      "read, mail or a write being saved); wait for it to end\n", files_holders(),
                  files_holders() == 1 ? "" : "s");
    shell_job_failed(sh);
    return true;
}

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
// written yet (f_unmount doesn't sync), so a card that is still there is kept (#445 review).
// Outside any FatFs call. With card detect on, block errors don't come here: the pin decides.
static void settle_lost(void) {
    if (!card_lost || checking || formatting)
        return;
    card_lost = false;
    if (!card.state.mounted)
        return;
    card_sync(&card);
    if (card.sd_test_com(&card)) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: a read or write failed but the card "
               "answers: kept mounted");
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
    fs_card_event(FS_CARD_POLL);        // between the card's calls: pressure, idle release
#ifdef SOS_FS_EXT4
    ext4_logs();
#endif
    settle_lost();
#ifdef SOS_FS_EXT4
    ext4_background();
#endif
    if (detect_gpio < 0 || checking || formatting)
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
        drop_card("card taken out");
        card_lost = false;
        return;
    }
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: card put in");
    // After `sd unmount` (or `sd check`), a card put in is the hand asking for it again. It may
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
    check_orphaned();
    if (checking)
        return false;
    settle_lost();
    if (unmounted_by_hand || card.state.mounted)
        return card.state.mounted;
    if (detect_says_empty()) {
        last_mount_no_card = true;
        return false;                       // the switch says there's no card: don't try
    }
    quiet = true;
    bool ok = driver_init() && mount(NULL);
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
}

// The messages are a stderr's (shell_eprintf()), and a refusal fails the command
// (shell_job_failed()): a command that can't reach the card feeds nothing to a pipe after it.
static bool mount_card(shell_t *sh) {
    check_orphaned();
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

// --- SPI clock -----------------------------------------------------------------------------------

// Set the clock used after card initialization (the driver starts at 400 kHz) and reinitialize the
// card so it takes effect. The SPI divider gives clk_peri (150 MHz) / even numbers; the actual
// rate is shown by `sd`.
static void cmd_speed(shell_t *sh, const char *mhz) {
    if (!mhz) {
        shell_printf(sh, "SPI clock: %lu kHz set, %lu kHz actual\n",
                     (unsigned long)(spi.baud_rate / 1000),
                     (unsigned long)(spi_get_baudrate(spi.hw_inst) / 1000));
        return;
    }
    // No C library float parsing: newlib's is core 1's (Lua), core/decimal.h (#512).
    uint32_t khz;
    if (!decimal_milli(mhz, 75000, &khz) || khz < 1000) {
        shell_eprintf(sh, "usage: sd speed [MHz], 1 to 75\n");
        shell_job_failed(sh);
        return;
    }
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd speed");
        return;
    }
    if (files_in_use(sh))
        return;
    shell_log_change(sh, "sd: SPI clock set to %lu kHz (the card is mounted again at it)",
                     (unsigned long)khz);
    fs_unmount();
    card.state.mounted = false;
    crypt_off();
    card.state.m_Status |= STA_NOINIT;      // next mount initializes the card at the new rate
    card.state.sectors = 0;                 // and stores its size again
    spi.baud_rate = (uint)khz * 1000u;
    if (unmounted_by_hand) {                // set, but the card stays unmounted (#766)
        shell_printf(sh, "SPI clock: %lu kHz from the next mount ('sd mount')\n",
                     (unsigned long)(spi.baud_rate / 1000));
        return;
    }
    if (mount(sh))
        shell_printf(sh, "SPI clock: %lu kHz (asked for %lu)\n",
                     (unsigned long)(spi_get_baudrate(spi.hw_inst) / 1000),
                     (unsigned long)(spi.baud_rate / 1000));
}

// --- format --------------------------------------------------------------------------------------


static bool format_plain;                   // no encryption
static uint8_t format_cid[CARDID_LEN];      // the card the question showed (#559)

// Start an encrypted card: a new random data key and card id in a header at sector 0 and its
// backup, then turn the layer on, so f_mkfs writes the volume encrypted.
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
        shell_printf(sh, "format refused: health check %s failed (see `health`); nothing was "
                         "written\n", held);
        return false;
    }
    // The first encrypted card on a board that was never set up makes the owner secret (and
    // saves the configuration to hold it).
    cardkey_result_t k = CARDKEY_NONE;
    if (!cardkey_ensure() || (k = cardkey_load(wrap)) != CARDKEY_OK) {
        if (k == CARDKEY_NO_MEMORY)
            shell_printf(sh, "format failed: out of memory\n");
        else if (settings_save_refused())
            shell_printf(sh, "format failed: " SETTINGS_REFUSED_FMT, settings_save_refused());
        else if (cardkey_possible() && !settings_has_owner_secret())
            shell_printf(sh, "format failed: the configuration can't be saved, so there is no "
                             "stored owner key to encrypt the card with (see dmesg); nothing "
                             "was written\n");
        else
            shell_printf(sh, "format failed: no key to encrypt the card with (see dmesg)\n");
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
    // The layer is off while formatting (crypt_off() in on_format_confirm): get its memory.
    if (ok && !crypt_alloc()) {
        sdcrypt_wipe(key, sizeof(key));
        sdcrypt_wipe(wrap, sizeof(wrap));
        shell_printf(sh, "format failed: out of memory\n");
        return false;
    }
    uint8_t *header = ok ? cs->buf : NULL;
    int built = ok ? sdcrypt_header_build(header, wrap, id, nonce, key) : SDCRYPT_FAILED;
    if (built == SDCRYPT_NO_MEMORY) {
        sdcrypt_wipe(key, sizeof(key));
        sdcrypt_wipe(wrap, sizeof(wrap));
        shell_printf(sh, "format failed: out of memory\n");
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
        shell_printf(sh, "format failed: couldn't write the encryption header\n");
        return false;
    }
    memcpy(card_id, id, sizeof(card_id));
    card_kind = KIND_ENCRYPTED;
    return true;
}

// A plain card: no layer, and no header copy left behind (f_mkfs overwrites sector 0, not the
// backup at 4096, which would otherwise make the card look encrypted again).
static bool start_plain(shell_t *sh) {
    // The card was looked at before the format, which turns the layer on for an encrypted
    // one: turn it off and forget that card's key now (KIND_ENCRYPTED must not outlive it).
    crypt_off();
    uint8_t zero[SDCRYPT_SECTOR] = {0};
    if (write_blocks_fed(&card, zero, SDCRYPT_BACKUP, 1) != SD_BLOCK_DEVICE_ERROR_NONE) {
        shell_printf(sh, "format failed: couldn't write the card\n");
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

#ifdef SOS_FS_EXT4
// --- `sd format` as a card job (docs/design/card-jobs.md §9, phase 3 in §11; #1303) ------------
//
// Core 0: the question and its `yes`, the hold (the card initialized afresh, its CID compared
// with the question's), the encryption header and its new key, shown at once; then the task.
// Core 1: the partition table and ext4_mkfs(), through the ext4 backend's own calls, which the
// hold opens to this task only (vol_closed()). Core 0 again, when it ends: the mount and the
// layout's directories. The file layer is never entered from core 1 (its entry pair is no lock
// yet, src/fs/fs.c): the backend's format is called straight, and the layer's own records start
// again on core 0 before the mount (fs_unmount()), as fs_format() would have.

// About what ext4_mkfs() writes with ext4_format_default, in sectors: the inode tables (256
// bytes an inode) and a block and an inode bitmap per group of 8 x block_size blocks. Not the
// journal: lwext4 allocates its blocks and writes only its superblock (on dev-3's 8 GB card,
// 8.6 MB written against 8.4 MB estimated this way). Only the progress line's total: a block
// written past it raises it (format_wrote()).
static uint64_t format_estimate(uint64_t sectors) {
    const ext4_format_params_t *p = &ext4_format_default;
    uint64_t bytes = sectors * 512u;
    uint64_t inodes = bytes / p->bytes_per_inode;
    if (inodes < p->min_inodes)
        inodes = p->min_inodes;
    uint64_t group = 8ull * p->block_size * p->block_size;
    uint64_t groups = (bytes + group - 1) / group;
    uint64_t est = inodes * 256u + groups * 2u * p->block_size;
    return est / 512u;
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

// Core 1: ext4_mkfs() and its partition, the summary for the frame.
static void format_run(card_job_t *job) {
    uint64_t t0 = time_us_64();
    memset(&io_stats, 0, sizeof(io_stats));
    fs_why_t why = { 0 };
    // The partition table, written here; then ext4 inside the partition (docs/design/ext4.md
    // §5.6).
    fs_err_t err = ext4_card_format_prepare(&why) ? fs_ext4_backend.format(NULL, 0, &why) : FS_IO;
    format_job = NULL;
    uint32_t ms = (uint32_t)((time_us_64() - t0) / 1000);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_INFO,
           "sd: format did %lu reads, %lu writes (%lu sectors), last write %lu+%lu",
           (unsigned long)io_stats.reads, (unsigned long)io_stats.writes,
           (unsigned long)io_stats.sectors, (unsigned long)io_stats.last_sector,
           (unsigned long)io_stats.last_count);
    if (err != FS_OK) {
        const char *words = why.words ? why.words : fs_strerror(err);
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
    if (failed) {
        if (sh)
            shell_printf(sh, "the card stays unmounted: format it again, or 'sd mount' it\n");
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
    if (mount(sh)) {
        // The layout's directories (docs/design/fs-layout.md §5): /sys and /var with the
        // stores' places, the staging directories and the inbox, so nothing waits for a
        // console mkdir. A fixed list: the firmware's to make (FS_SYSTEM).
        char where[STAGE_WHERE_MAX];
        fs_err_t lr = stage_make_layout(&FS_SYSTEM, where, sizeof(where));
        if (lr != FS_OK)
            sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: making the layout after a format failed: "
                   "%s: %s", where[0] ? where : "?", fs_strerror(lr));
        if (sh) {
            if (lr == FS_OK)
                shell_printf(sh, "made /sys and /var (the layout SOS keeps its data in)\n");
            else
                shell_printf(sh, "making /sys and /var failed: %s: %s\n", where[0] ? where : "?",
                             lr == FS_EXIST ? "a file is in the way" : fs_strerror(lr));
            cmd_info(sh);
        }
    }
    long_call = was_long;
}

static const card_job_ops_t format_ops = {
    .kind = CARD_JOB_KIND("sd format"),
    .name = "sd format",
    .mode = SDCARD_HOLD_FORMAT,
    .unit = "sectors",
    .unit_bytes = 512,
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
static void format_abandon(card_job_t *job, bool by_hand) {
    card_job_abandon(job);
    unmounted_by_hand = by_hand;
}

// Core 0, from the answer `yes`, with nothing holding the card or its files.
static void format_as_job(shell_t *sh) {
    const char *busy = format_busy();
    if (busy) {
        shell_eprintf(sh, "not formatted: %s\n", busy);
        shell_job_failed(sh);
        return;
    }
    bool by_hand = unmounted_by_hand;
    fs_unmount();
    card.state.mounted = false;
    crypt_off();
    // The hold initializes the card again for real, so its CID is read again: card detect
    // sleeps while the question waits, and the card may have been swapped (#559).
    card_job_t *job = card_job_begin(sh, &format_ops, 0);
    if (!job)
        return;
    if (!cardid_same(format_cid, (const uint8_t *)&card.state.CID)) {
        format_abandon(job, by_hand);
        shell_eprintf(sh, "not formatted: the card changed since the question (put the card "
                          "shown back, or run sd format again)\n");
        shell_job_failed(sh);
        return;
    }
    if (!(format_plain ? start_plain(sh) : start_encrypted(sh))) {
        format_abandon(job, by_hand);
        shell_job_failed(sh);
        return;
    }
    ext4_card_group_apply(settings());
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: formatting the card as %s%s",
           fs_format_kind(), format_plain ? "" : ", encrypted");
    job->total = format_estimate(job->sectors);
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
#endif

static void format_answered(shell_t *sh, const char *answer) {
    if (!answer || strcmp(answer, "yes")) {
        shell_printf(sh, "not formatted\n");
        return;
    }
    if (checking) {
        shell_eprintf(sh, "%s\n", busy_msg());
        shell_job_failed(sh);
        return;
    }
    if (files_in_use(sh))
        return;
#ifdef SOS_FS_EXT4
    format_as_job(sh);
#else
    // DMA target: the format's work buffer (psram.md §3.2).
    size_t work_len = fs_format_work();
    void *work = work_len ? heap_alloc_in(HEAP_FILES, HEAP_INTERNAL, work_len) : NULL;
    if (work_len && !work) {
        shell_printf(sh, "not formatted: out of memory\n");
        return;
    }
    fs_unmount();
    card.state.mounted = false;
    crypt_off();
    // Initialized again for real, so its CID is read again: card detect sleeps while the
    // question waits, and the card may have been swapped (#559).
    card.state.m_Status |= STA_NOINIT;
    card.state.sectors = 0;
    if (!(card_initialize() & STA_NOINIT) &&
        !cardid_same(format_cid, (const uint8_t *)&card.state.CID)) {
        shell_eprintf(sh, "not formatted: the card changed since the question (put the card "
                          "shown back, or run sd format again)\n");
        shell_job_failed(sh);
        heap_release(HEAP_FILES, work);
        return;
    }
    if ((card_status() & STA_NOINIT) ||
        !(format_plain ? start_plain(sh) : start_encrypted(sh))) {
        if (card_status() & STA_NOINIT)
            shell_printf(sh, "format failed: no card\n");
        crypt_off();
        heap_release(HEAP_FILES, work);
        return;
    }
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: formatting the card as %s%s",
           fs_format_kind(), format_plain ? "" : ", encrypted");

    shell_log_change(sh, "sd: format started, the card is being erased (%s%s)", fs_format_kind(),
                     format_plain ? "" : ", encrypted");
    uint64_t t0 = time_us_64();
    memset(&io_stats, 0, sizeof(io_stats));
    formatting = true;
    fs_why_t why = { 0 };
    fs_err_t err = fs_format(work, work_len, &why);    // a new partition table, one partition
    formatting = false;
    uint32_t ms = (uint32_t)((time_us_64() - t0) / 1000);
    heap_release(HEAP_FILES, work);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_INFO,
           "sd: format did %lu reads, %lu writes (%lu sectors), last write %lu+%lu",
           (unsigned long)io_stats.reads, (unsigned long)io_stats.writes,
           (unsigned long)io_stats.sectors, (unsigned long)io_stats.last_sector,
           (unsigned long)io_stats.last_count);
    crypt_off();                            // mount() finds the card's kind again
    if (err != FS_OK) {
        sdcrypt_wipe(new_key, sizeof(new_key));
        // The backend's own words (FatFs's text for f_mkfs()'s result).
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR,
               "sd: format failed: %s (%d) after %lu ms", why.words, why.code,
               (unsigned long)ms);
        shell_printf(sh, "format failed: %s\n", why.words);
        return;
    }
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE,
           "sd: formatted as %s in %lu ms", fs_format_kind(), (unsigned long)ms);
    unmounted_by_hand = false;              // a confirmed format mounts the card it made (#766)
    // The mount and the layout's directories below are the format's too: one main-loop pass, so
    // every block read and write feeds the watchdog, as the format's did. Over ext4 a mkdir is
    // about 18 block writes, 0.4 to 0.9 s a mkdir on dev-3's card just after a format, and the
    // layout makes 16 directories: there they took longer than SOS_WATCHDOG_MS.
    bool was_long = long_call;
    long_call = true;
    if (mount(sh)) {
        shell_printf(sh, "formatted in %lu.%lu s\n", (unsigned long)(ms / 1000),
                     (unsigned long)(ms % 1000 / 100));
        // The layout's directories (docs/design/fs-layout.md §5): /sys and /var with the
        // stores' places, the staging directories and the inbox, so nothing waits for a
        // console mkdir.
        // A fixed list: the firmware's to make (FS_SYSTEM).
        char where[STAGE_WHERE_MAX];
        fs_err_t lr = stage_make_layout(&FS_SYSTEM, where, sizeof(where));
        if (lr == FS_OK)
            shell_printf(sh, "made /sys and /var (the layout SOS keeps its data in)\n");
        else
            shell_printf(sh, "making /sys and /var failed: %s: %s\n", where[0] ? where : "?",
                         lr == FS_EXIST ? "a file is in the way" : fs_strerror(lr));
        cmd_info(sh);
    }
    long_call = was_long;
    if (!format_plain)
        show_new_key(sh);
#endif
}

// The answer to `sd format`'s question. On a card unmounted by hand the question initialized
// the card to name it, and detect() opened an encrypted one with its key: unless the card was
// formatted (and mounted, which clears the flag), it is left as `sd unmount` leaves it (#885).
// Not while `sd check` owns the card.
static void on_format_confirm(shell_t *sh, char *answer, void *arg) {
    (void)arg;
    format_answered(sh, answer);
    if (unmounted_by_hand && !card.state.mounted && !checking)
        forget_card();
}

static void cmd_format(shell_t *sh, const char *mode, const char *extra) {
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, "sd format");           // `&&` doesn't go on (#542)
        return;
    }
    if (files_in_use(sh))
        return;
#ifdef SOS_FS_EXT4
    const char *busy = format_busy();   // refused before the question, not after its `yes`
    if (busy) {
        shell_eprintf(sh, "%s\n", busy);
        shell_job_failed(sh);
        return;
    }
#endif
    // `format_plain` and `format_cid` wait for the 'yes': one asker (users.md §8.1), or a second
    // `sd format` would change what the first one's 'yes' erases and how it formats.
    static const shell_answer_fn asking[] = {on_format_confirm};
    if (shell_question_taken(sh, "sd format", SHELL_QUESTIONS(asking)))
        return;
    format_plain = mode && !strcmp(mode, "plain");
    if ((mode && !format_plain) || extra) {
        shell_printf(sh, "usage: sd format [plain]\n");
        return;
    }
    if (!format_plain && !cardkey_possible()) {
        shell_printf(sh, "this board's root secret can't be used (see `rootsecret`), so the card "
                         "can't be encrypted: use `sd format plain`\n");
        return;
    }
    // Asked again in start_encrypted(), which is where it counts; here so a refusal comes
    // before the card is looked at and the question asked.
    const char *held = format_plain ? NULL
                                    : health_gate(HEALTH_GATE_KEYS | HEALTH_GATE_CRYPTO);
    if (held) {
        sd_log(SOS_LOG_DAEMON | SOS_LOG_ERR, "sd: encrypted format refused: health check %s "
               "failed", held);
        shell_printf(sh, "the card can't be encrypted now: health check %s failed (see `health`; "
                         "`sd format plain` isn't refused)\n", held);
        return;
    }

    // Make sure there's a card, and show what's on it now. A card unmounted by hand isn't
    // mounted for the question (#766): only initialized, to name it; a "yes" mounts it.
    if (unmounted_by_hand && !card.state.mounted) {
        if (card_initialize() & STA_NOINIT) {
            shell_printf(sh, "no card\n");
            return;
        }
        shell_printf(sh, "(unmounted by hand: the card is mounted once it is formatted)\n");
        say_card(sh, CARD_SAY_INFO, false);
    } else if (card.state.mounted || mount(sh))
        cmd_info(sh);
    else if (!card.state.sectors) {
        shell_printf(sh, "no card\n");
        return;
    }
    // The card shown is the one the answer formats (#559).
    memcpy(format_cid, &card.state.CID, CARDID_LEN);
#ifdef SOS_FS_EXT4
    // Before the question, so a card too small is refused before anything is written: the
    // partition starts at 4 MB and holds 64 MB at least (ext4_part_table()), and an encrypted
    // card's volume starts past its 4 MB header area.
    {
        uint64_t raw = get_num_sectors_cached(&card);
        uint64_t off = format_plain ? 0 : SDCRYPT_OFFSET;
        if (raw < off + EXT4_PART_START + EXT4_PART_MIN) {
            shell_printf(sh, "not formatted: the card is too small: ext4 needs %lu MB plain, "
                             "%lu MB encrypted\n",
                         (unsigned long)((EXT4_PART_START + EXT4_PART_MIN) / 2048),
                         (unsigned long)((SDCRYPT_OFFSET + EXT4_PART_START + EXT4_PART_MIN) / 2048));
            return;
        }
    }
#endif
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
#ifdef SOS_FS_EXT4
        shell_printf(sh, "The card's key is shown once, as the format starts: store it\n");
#else
        shell_printf(sh, "The card's key is shown once, when the format finishes: store it\n");
#endif
        shell_printf(sh, "offline for recovery. It's the only way to read the card after this\n");
        shell_printf(sh, "board's configuration is erased (`config reset`) or provisioned again:\n");
        shell_printf(sh, "either locks the cards the board encrypted before.\n");
        shell_printf(sh, "Files from before stay on the card unencrypted\n");
        shell_printf(sh, "until new data overwrites them: for a card that held private files\n");
        shell_printf(sh, "unencrypted, use a new card instead.\n");
    }
#ifdef SOS_FS_EXT4
    shell_printf(sh, "It runs on core 1; Ctrl-C gives the prompt back but doesn't stop it.\n");
#else
    shell_printf(sh, "SSH sessions pause until it's done.\n");
#endif
    say_card(sh, CARD_SAY_ASK, false);          // which card, even one that can't be opened (#663)
    shell_ask(sh, "Erase the card? Type 'yes': ", false, on_format_confirm, NULL);
}

// --- check (sd check, sd check fix) ------------------------------------------------------------
//
// docs/design/sd-check.md has the design. The check runs only on an unmounted card, as a shell
// job, with the `checking` flag set throughout: nothing mounts the card meanwhile (sdcard_mount(),
// sdcard_mount_retry(), mount()) and the other `sd` commands refuse. The checker (files/fsck.c)
// reads the volume through the layer (card_read(), decrypted on an encrypted card) and never
// writes. Every way it ends goes through check_end(), which leaves the card as `sd unmount` does.
//
// `sd check fix` (design §10.3) is the same job around files/fsck_repair.h: the check, then the
// plan and the question, then on `yes` the job again, for the repair and the final check. While
// the question waits the job has ended but its memory is kept (fix_asking) and `checking` stays
// set: the answer (on_fix_confirm()) goes on or ends through check_end(), and a question the
// console drops unanswered (it locked itself) is ended by check_orphaned(). Repair writes one
// sector at a time through the layer (card_write(): encrypted on an encrypted card, and through
// `sd fault`'s hook in test builds), and stops at the first that fails.

#define CHECK_STEP_US     20000             // work per job step, as files.c's STEP_US
#define CHECK_WINDOW_MAX  (16 * 1024)       // cluster window (design §6.2), halved down to MIN
#define CHECK_WINDOW_MIN  (4 * 1024)
#define CHECK_BUDGET_MAX  1024              // sector reads (and writes) per step at most
#define CHECK_ROOM        1024              // output room wanted before a step (report lines)
#define CHECK_LOCKED      "the configuration was erased (the card is locked now)"
#define CHECK_NO_WORSE    "the card is no worse than before (sd check shows what is left)"

#define CHECK_HEALTH_STEP_US 6000          // the `sd-check` health check's steps: under 10 ms

typedef struct {
    shell_t *sh;                // for the report lines; NULL for the health check (counted only)
    fsck_t *f;                  // sd check: in `mem`
    fsck_repair_t *r;           // sd check fix: in `mem` (and `f` is NULL)
    uint32_t budget;            // sectors per step, adjusted toward target_us
    uint32_t target_us;         // CHECK_STEP_US, or CHECK_HEALTH_STEP_US
    uint32_t pass_shown;        // last pass told to the shell
    fsck_phase_t phase_shown;   // sd check fix: the run whose passes are shown
    fsck_phase_t ran;           // sd check fix: the phase the last step ran in
    uint32_t written;           // sd check fix: sectors written (a failed write isn't)
    uint8_t cid[CARDID_LEN];    // the card checked: the repair writes only to it (#559)
    size_t mem_len;             // bytes in `mem`: the checker's state and the cluster window
    const char *not_exfat;      // a FAT volume found ("FAT32", ...): refused (exfat-only.md §7, 2)
    uint8_t mem[];
} check_job_t;

// `sd check fix` waiting for its `yes`: the job, kept for the answer.
static check_job_t *fix_asking;

static const char *check_tag(void) {
    return check_fix ? "check fix" : "check";
}

static const fsck_result_t *check_result(const check_job_t *j) {
    return j->r ? fsck_repair_result(j->r) : fsck_result(j->f);
}

static bool check_read(void *ctx, uint64_t lba, uint32_t count, uint8_t *buf) {
    (void)ctx;
    if (count == 0 || lba > UINT32_MAX - count)     // the driver takes 32-bit sector numbers
        return false;
    return card_read(buf, (uint32_t)lba, count);
}

// Repair's writes, one sector each (fsck_repair.h). A failed write stops the repair.
static bool check_write(void *ctx, uint64_t lba, uint32_t count, const uint8_t *buf) {
    check_job_t *j = ctx;
    if (count != 1 || lba > UINT32_MAX - count || !card_write(buf, (uint32_t)lba, 1))
        return false;
    j->written++;
    return true;
}

// One problem or note. Names come from the card: control characters (escape sequences) don't
// reach the terminal.
static void check_report(void *ctx, const char *line) {
    check_job_t *j = ctx;
    if (!j->sh)
        return;                         // the health check: fsck counts them; sd check lists them
    char out[FSCK_LINE_MAX + 1];
    size_t n = 0;
    for (; line[n] && n < FSCK_LINE_MAX; n++)
        out[n] = (unsigned char)line[n] < 0x20 || line[n] == 0x7f ? '?' : line[n];
    out[n++] = '\n';
    shell_write(j->sh, out, n);
}

// The header line (design §7) once the volume is known, then a line per pass when there are
// several. For sd check fix, a header for the repair and the final check too (a second, one-pass
// repair run shows nothing).
static void check_progress(check_job_t *j) {
    const fsck_result_t *res = check_result(j);
    fsck_phase_t phase = j->r ? fsck_repair_phase(j->r) : FSCK_PHASE_CHECK;
    if (phase != FSCK_PHASE_CHECK && phase != FSCK_PHASE_REPAIR && phase != FSCK_PHASE_FINAL)
        return;
    if (!res->passes)
        return;
    if (phase != j->phase_shown) {
        j->phase_shown = phase;
        j->pass_shown = 0;
    }
    if (res->pass <= j->pass_shown)
        return;
    if (!j->pass_shown) {
        uint64_t tenths = res->volume_sectors * 10 / (2 * 1024 * 1024);     // GB, one decimal
        uint32_t ckb = res->cluster_bytes / 1024;
        const char *es = res->passes == 1 ? "" : "es";
        char head[128];
        if (phase == FSCK_PHASE_REPAIR)
            snprintf(head, sizeof(head), "repairing (%lu pass%s)", (unsigned long)res->passes, es);
        else if (phase == FSCK_PHASE_FINAL)
            snprintf(head, sizeof(head), "checking again (%lu pass%s)",
                     (unsigned long)res->passes, es);
        else
            snprintf(head, sizeof(head),
                     "checking exFAT, %llu.%llu GB, %lu clusters of %lu %s, %s (%lu pass%s)",
                     (unsigned long long)(tenths / 10), (unsigned long long)(tenths % 10),
                     (unsigned long)res->clusters,
                     (unsigned long)(ckb ? ckb : res->cluster_bytes), ckb ? "KB" : "bytes",
                     card_kind == KIND_ENCRYPTED ? "encrypted" : "not encrypted",
                     (unsigned long)res->passes, es);
        if (j->sh)
            shell_printf(j->sh, "%s\n", head);
        // Logged too: with the last line's entry it times the check (dmesg), and it reaches the
        // log files once the card is mounted again.
        sd_log(SOS_LOG_DAEMON | SOS_LOG_INFO, "sd: %s: %s", check_tag(), head);
    }
    if (res->passes > 1 && j->sh)
        shell_eprintf(j->sh, "pass %lu/%lu\n", (unsigned long)res->pass,
                     (unsigned long)res->passes);
    j->pass_shown = res->pass;
}

// Every end of a check, before or during the job: finished, Ctrl-C (or the session ended),
// stopped by config reset, refused after `checking` was set, or (sd check fix) not confirmed.
// Frees the job, then leaves the card as `sd unmount` does (design §2.5): the key forgotten,
// reinitialized at the next mount, and no quiet remount by the log writer (whoever checked the
// card may be about to take it out). Prints (to `sh` if there is one) and logs the last line.
// Returns false, for the job's step to return.
// `ok`: the line is the result (output); else it says why there is none (a message, and the
// command failed). check_end() and check_done() below pick one.
static bool check_finish(shell_t *sh, check_job_t *j, bool ok, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
#define check_end(sh, j, ...)  check_finish(sh, j, false, __VA_ARGS__)
#define check_done(sh, j, ...) check_finish(sh, j, true, __VA_ARGS__)

static bool check_finish(shell_t *sh, check_job_t *j, bool ok, const char *fmt, ...) {
    // Formatted first: the arguments may point into the job's memory (the checker's summary or
    // why), which is wiped and freed below.
    char line[FSCK_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (j) {
        // The driver can leave a multi-block write open between calls: finish it before the
        // card may be taken out. If that fails, the last sectors written may not be on the card,
        // whatever the repair said (#494).
        if (j->written && !(card.state.m_Status & STA_NOINIT) &&
            card_sync(&card) != SD_BLOCK_DEVICE_ERROR_NONE) {
            size_t n = strlen(line);
            snprintf(line + n, sizeof(line) - n, "; but the card refused the last write (its "
                     "final sync failed): run sd check again");
            ok = false;
        }
        size_t len = sizeof(*j) + j->mem_len;
        sdcrypt_wipe(j, len);               // sectors of the decrypted volume
        heap_release(HEAP_FILES, j);
    }
    fix_asking = NULL;
    forget_card();                          // the card may be taken out now
    checking = false;
    check_stop = false;
    unmounted_by_hand = true;
    by_hand_cause = check_fix ? "sd check fix" : "sd check";
    if (sh && ok) {
        shell_printf(sh, "%s\n", line);
    } else if (sh) {
        shell_eprintf(sh, "%s\n", line);
        shell_job_failed(sh);
    }
    if (sh)                                 // nothing else mounts it now (#766)
        shell_printf(sh, "the card stays unmounted: 'sd mount' mounts it again\n");
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: %s: %s", check_tag(), line);
    check_fix = false;
    return false;
}

// sd check fix stopped between steps (Ctrl-C, the session ended, config reset): what it had
// written decides what is said.
static bool fix_stop(shell_t *sh, check_job_t *j, const char *why) {
    fsck_phase_t phase = fsck_repair_phase(j->r);
    unsigned long w = j->written;
    if (phase == FSCK_PHASE_CHECK || phase == FSCK_PHASE_PLAN)
        return check_end(sh, j, "%s; nothing written", why);
    if (phase == FSCK_PHASE_FINAL)
        return check_end(sh, j, "%s in the final check; the repair is done (%lu sector%s "
                         "written), sd check checks again", why, w, w == 1 ? "" : "s");
    return check_end(sh, j, "%s after %lu sector%s written; " CHECK_NO_WORSE, why, w,
                     w == 1 ? "" : "s");
}

static void on_fix_confirm(shell_t *sh, char *answer, void *arg);

static void plan_line(void *ctx, const char *s) {
    shell_printf(ctx, "%s\n", s);
}

// The check is done (FSCK_PLAN): its summary, the plan, and the question, which ends the job
// with `checking` still set.
static bool fix_plan(shell_t *sh, check_job_t *j) {
    if (!shell_job_room(sh, CHECK_ROOM))
        return true;                        // the plan waits for room (the next step is free)
    const fsck_result_t *chk = fsck_repair_check(j->r);
    const fsck_plan_t *p = fsck_repair_plan(j->r);
    shell_printf(sh, "%s\n", chk->summary);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: check fix: %s", chk->summary);
    fsck_plan_show(p, chk->cluster_bytes, chk->problems > 0, plan_line, sh);
    char brief[2 * FSCK_PLAN_LINE_MAX];
    fsck_plan_brief(p, brief, sizeof(brief));
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: check fix: plan: %s", brief);
    if (!fsck_plan_writes(p))
        return check_done(sh, j, "nothing to repair");
    shell_printf(sh, "Ctrl-C stops the repair: wherever it stops, the card is no worse than "
                     "before.\n");
    say_card(sh, CARD_SAY_ASK, true);           // the card the answer repairs (#663)
    // Input typed during the check would answer the question before the plan was read: drop it,
    // as the pager drops what was typed before it.
    if (!shell_in_background(sh)) {    // a background job's input is the foreground's (jobs.md)
        sdcrypt_wipe(sh->ahead.buf, sh->ahead.len);
        sh->ahead.len = 0;
    }
    fix_asking = j;
    shell_ask(sh, "Repair the card? Type 'yes': ", false, on_fix_confirm, j);
    return false;
}

// sd check fix's job finished a step with something other than FSCK_MORE.
static bool fix_next(shell_t *sh, check_job_t *j, int r) {
    if (r == FSCK_PLAN)
        return fix_plan(sh, j);
    unsigned long w = j->written;
    if (r == FSCK_FAILED) {
        const char *why = fsck_repair_why(j->r) ? fsck_repair_why(j->r) : "?";
        if (j->ran == FSCK_PHASE_CHECK)     // as sd check's
            return check_end(sh, j, "%s: %s",
                             fsck_repair_result(j->r)->passes ? "failed" : "not checked", why);
        if (j->ran == FSCK_PHASE_FINAL)
            return check_end(sh, j, "the repair is done (%lu sector%s written), but the final "
                             "check failed: %s", w, w == 1 ? "" : "s", why);
        shell_eprintf(sh, "%lu sector%s written before it stopped\n", w, w == 1 ? "" : "s");
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: check fix: %lu sector%s written before it "
               "stopped", w, w == 1 ? "" : "s");
        return check_end(sh, j, "stopped: %s; " CHECK_NO_WORSE, why);
    }
    // FSCK_DONE: what was written, anything left to repair (there shouldn't be), the final check.
    char line[2 * FSCK_PLAN_LINE_MAX];
    fsck_done_line(fsck_repair_done(j->r), fsck_repair_check(j->r)->cluster_bytes, (uint32_t)w,
                   line, sizeof(line));
    shell_printf(sh, "repaired: %s\n", line);
    sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: check fix: repaired: %s", line);
    const fsck_plan_t *left = fsck_repair_left(j->r);
    if (fsck_plan_writes(left)) {
        fsck_plan_brief(left, line, sizeof(line));
        shell_printf(sh, "still to repair: %s (run sd check fix again)\n", line);
        sd_log(SOS_LOG_DAEMON | SOS_LOG_WARNING, "sd: check fix: still to repair: %s", line);
    }
    return check_done(sh, j, "after repair: %s", fsck_repair_result(j->r)->summary);
}

// One step of the checker (or repair), its budget adapted toward the job's target: doubled under
// half of it, halved over one and a half times it. Then the progress lines.
static int check_work(check_job_t *j) {
    uint64_t t0 = time_us_64();
    int r;
    if (j->r) {
        j->ran = fsck_repair_phase(j->r);
        r = fsck_repair_step(j->r, j->budget);
    } else {
        r = fsck_step(j->f, j->budget);
    }
    // SOS uses exFAT cards only: fsck refuses a FAT volume as soon as it finds it, before a
    // first pass is announced (and before `sd check fix` can plan anything for it).
    const fsck_result_t *found = j->r ? fsck_repair_result(j->r) : fsck_result(j->f);
    if (found->not_exfat) {
        j->not_exfat = found->not_exfat;
        return FSCK_FAILED;
    }
    uint64_t us = time_us_64() - t0;
    if (us < j->target_us / 2 && j->budget < CHECK_BUDGET_MAX)
        j->budget *= 2;
    else if (us > j->target_us * 3 / 2 && j->budget > 1)
        j->budget /= 2;
    check_progress(j);
    return r;
}

static bool check_step(shell_t *sh, void *arg, bool cancel) {
    check_job_t *j = arg;
    if (cancel)
        return j->r ? fix_stop(sh, j, "stopped") : check_end(sh, j, "stopped");
    if (check_stop)     // before any read or write: the layer is off (sdcard_owner_gone())
        return j->r ? fix_stop(sh, j, "stopped: " CHECK_LOCKED)
                    : check_end(sh, j, "stopped: " CHECK_LOCKED);
    if (!shell_job_room(sh, CHECK_ROOM))
        return true;                        // wait for the terminal to take the report lines
    int r = check_work(j);
    if (r == FSCK_MORE)
        return true;
    if (j->not_exfat)
        return check_end(sh, j, CARDFS_REFUSED_FMT, j->not_exfat);
    if (j->r)
        return fix_next(sh, j, r);
    const fsck_result_t *res = fsck_result(j->f);
    char line[FSCK_LINE_MAX + 64];      // the fragments line holds a path
    if (r == FSCK_DONE) {
        fsck_fragments_line(j->f, line, sizeof(line));   // before the result line (#694)
        shell_write(sh, line, strlen(line));        // whole: may pass SHELL_PRINTF_MAX
        shell_write(sh, "\n", 1);
        return check_done(sh, j, "%s", res->summary);
    }
    // before the passes began (no volume, a boot sector refused): nothing checked
    snprintf(line, sizeof(line), "%s: %s", res->passes ? "failed" : "not checked",
             res->why ? res->why : "?");
    return check_end(sh, j, "%s", line);
}

// The answer to sd check fix's question. Anything but `yes` (Ctrl-C too) ends it unrepaired.
static void on_fix_confirm(shell_t *sh, char *answer, void *arg) {
    check_job_t *j = arg;
    if (!j || j != fix_asking)              // that check has already ended: nothing left to do
        return;
    fix_asking = NULL;
    if (check_stop) {                       // config reset while it waited: the layer is off
        check_end(sh, j, "not repaired: " CHECK_LOCKED);
        return;
    }
    if (!answer || strcmp(answer, "yes")) {
        check_end(sh, j, "not repaired");
        return;
    }
    // The plan is for the card checked; card detect slept while the question waited, so make
    // sure it's still that card before anything is written (#559): the driver's own
    // initialization reads the CID again (lib_init, not the layer's: the card's kind and key are
    // as the check found them, and a different card is refused anyway).
    card.state.m_Status |= STA_NOINIT;
    if ((lib_init(&card) & STA_NOINIT) || !cardid_same(j->cid, (const uint8_t *)&card.state.CID)) {
        check_end(sh, j, "not repaired: the card changed since the question");
        return;
    }
    fsck_repair_confirm(j->r);
    j->budget = 8;                          // writes are slower than reads: adapt again
    shell_run_job(sh, check_step, j);
}

// The console dropped sd check fix's question without answering it (it locked itself, which
// ends what runs on it), so on_fix_confirm() won't run: end the check here, or `checking` would
// stay set. Called wherever the card is wanted next: the sd commands, mounts, the log writer's
// retry. The question may wait in the foreground or in a stopped background job (`sd check fix
// &`, or Ctrl-Z and `bg`: jobs.md §3.4); either way it is still pending, and the job is the
// question's until it is answered.
static void check_orphaned(void) {
    if (fix_asking && !shell_question_pending(fix_asking->sh, on_fix_confirm))
        check_end(NULL, fix_asking, "not repaired: the question went unanswered");
}

// The check couldn't start: `why` gets the reason, and check_end() says "not checked: <why>"
// (to the shell, if there is one) and leaves the card as `sd unmount` does.
static check_job_t *check_refused(shell_t *sh, check_job_t *j, char *why, size_t why_len,
                                  const char *reason) {
    snprintf(why, why_len, "%s", reason);
    check_end(sh, j, "not checked: %s", why);
    return NULL;
}

// The check's memory comes from HEAP_FILES (fsck_check_alloc()).
static void *check_zalloc(size_t n) {
    // DMA target: the card's sectors; wiped (psram.md §3.2, §3.3)
    return heap_zalloc_in(HEAP_FILES, HEAP_INTERNAL, n);
}

// Start a check (or repair) of the unmounted card: `checking` set, the card opened as a mount
// opens it, the memory and the checker. NULL if it couldn't, with the reason in `why`, the card
// already left as `sd unmount` leaves it. `sh` NULL: the `sd-check` health check (no report
// lines, shorter steps). The caller has checked the card isn't mounted.
static check_job_t *check_begin(shell_t *sh, bool fix, char *why, size_t why_len) {
    checking = true;
    check_stop = false;
    check_fix = fix;
    // Nothing left mounted for a path call to reach the card through while the check runs (no
    // card access).
    fs_unmount();
    card_open_t open = card_open(NULL);
    if (open == CARD_NONE)
        return check_refused(sh, NULL, why, why_len, "no card");
    if (open == CARD_REFUSED) {
        if (sh)
            say_card(sh, CARD_SAY_ASK, false);  // which card was refused (#663)
        return check_refused(sh, NULL, why, why_len,
                             kind_why ? kind_why : "the card can't be read");
    }
    uint64_t sectors = get_num_sectors_layer(&card);
    if (!sectors)
        return check_refused(sh, NULL, why, why_len, "the card's size can't be read");
    // fsck_new() and fsck_repair_new() align `mem` to 8 bytes.
    size_t state = (fix ? fsck_repair_state_size() : fsck_state_size()) + 8;
    size_t window;
    check_job_t *j = fsck_check_alloc(check_zalloc, sizeof(*j) + state, CHECK_WINDOW_MAX,
                                      CHECK_WINDOW_MIN, &window, fix, why, why_len);
    if (!j) {
        check_end(sh, NULL, "%s", why);
        return NULL;
    }
    j->sh = sh;
    memcpy(j->cid, &card.state.CID, CARDID_LEN);
    j->budget = 8;
    j->target_us = sh ? CHECK_STEP_US : CHECK_HEALTH_STEP_US;
    j->mem_len = state + window;
    fsck_io_t io = {
        .read = check_read, .report = check_report, .write = fix ? check_write : NULL, .ctx = j,
        .sectors = sectors,
        .upcase = fs_fat_name_fold,     // FatFs's own case folding, for exFAT's name hashes
    };
    if (fix)
        j->r = fsck_repair_new(&io, j->mem, j->mem_len);
    else
        j->f = fsck_new(&io, j->mem, j->mem_len);
    if (!j->f && !j->r)
        return check_refused(sh, j, why, why_len, "the checker couldn't start");
    return j;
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

void sdcard_say_held(shell_t *sh) {
    say_card(sh, CARD_SAY_ASK, false);
}

static void cmd_check(shell_t *sh, const char *arg, const char *arg2) {
    bool fix = arg && !strcmp(arg, "fix");
    // Root's in both builds (man sd): over exFAT it shuts every other user out of the card until
    // it ends, and over ext4 it mounts a card that is not mounted.
    if (!shell_is_root(sh)) {
        shell_refuse_root(sh, fix ? "sd check fix" : "sd check");
        return;
    }
#ifdef SOS_FS_EXT4
    // Over ext4 it reports what the mount found (docs/design/ext4.md §7): the journal replayed
    // or not, read-only after an error or not, and the superblock's error flag. Repair is a
    // computer's e2fsck until an on-board check comes, as a card job on core 1
    // (docs/design/card-jobs.md): `fix` stays in the usage for it.
    if (arg && !strcmp(arg, "fix") && !arg2) {
        shell_eprintf(sh, "sd check: 'fix' isn't implemented over ext4 yet: until then, repair a "
                          "plain card with e2fsck on a computer\n");
        shell_job_failed(sh);
        return;
    }
    if (arg || arg2) {
        shell_eprintf(sh, "usage: sd check [fix]\n");
        shell_job_failed(sh);
        return;
    }
    if (unmounted_by_hand && !card.state.mounted) {
        shell_printf(sh, "card:   unmounted by hand ('sd mount' mounts it again)\n");
        shell_job_failed(sh);
        return;
    }
    if (!mount(sh)) {                           // the mount's own refusal or failure, said
        say_card(sh, CARD_SAY_INFO, false);
        if (refused_kind)
            shell_printf(sh, REFUSED_INFO, refused_kind);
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
    if (ro != FS_EXT4_WRITABLE || mi.error_flag)
        shell_job_failed(sh);
    return;
#endif
    if ((arg && !fix) || arg2) {
        shell_eprintf(sh, "usage: sd check [fix]\n");
        shell_job_failed(sh);
        return;
    }
    if (card.state.mounted) {
        shell_eprintf(sh, "the card is mounted: run 'sd unmount' first\n");
        shell_job_failed(sh);
        return;
    }
    if (files_in_use(sh))
        return;
    if (fix)
        shell_log_change(sh, "sd: check fix: repairs asked");
    char why[FSCK_LINE_MAX];
    check_job_t *j = check_begin(sh, fix, why, sizeof(why));
    if (j)
        shell_run_job(sh, check_step, j);
}

#ifdef SOS_FS_EXT4
// --- the ext4 backend's volume (files/sdcard.h, fs/ext4_card.h, docs/design/ext4.md §5.3) -------

// While `checking` the volume is closed, but to `sd format`'s job on core 1 under its hold.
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
#endif

#ifdef SOS_EXT4_TEST
// --- the ext4 test command's card (fs/ext4_board.h, docs/design/ext4.md §9) ---------------------
//
// The unmounted card, opened as `sd check` opens it, with `checking` set so that nothing mounts
// it meanwhile; lwext4 reads and writes the volume through the layer (decrypted and encrypted
// on an encrypted card, and through `sd fault`'s hook). Ending leaves the card as `sd check`
// does: unmounted by hand, its key forgotten.

bool sdcard_ext4_test_begin(uint64_t *sectors, char *why, size_t why_len) {
    if (card.state.mounted) {
        snprintf(why, why_len, "the card is mounted: run 'sd unmount' first");
        return false;
    }
    if (checking || formatting) {
        snprintf(why, why_len, "%s", checking ? "the card is in use (sd check or ext4)"
                                              : "card being formatted");
        return false;
    }
    checking = true;
    fs_unmount();                               // nothing left for a path call to mount
    card_open_t open = card_open(NULL);
    *sectors = open == CARD_READY ? get_num_sectors_layer(&card) : 0;
    if (*sectors)
        return true;
    snprintf(why, why_len, "%s", open == CARD_NONE ? "no card"
                                 : open == CARD_REFUSED && kind_why ? kind_why
                                 : "the card's size can't be read");
    sdcard_ext4_test_end();
    return false;
}

bool sdcard_ext4_test_read(uint64_t lba, uint32_t count, uint8_t *buf) {
    if (!checking || count == 0 || lba > UINT32_MAX - count)
        return false;
    return card_read(buf, (uint32_t)lba, count);
}

bool sdcard_ext4_test_write(uint64_t lba, uint32_t count, const uint8_t *buf) {
    if (!checking || count == 0 || lba > UINT32_MAX - count)
        return false;
    return card_write(buf, (uint32_t)lba, count);
}

bool sdcard_ext4_test_sync(void) {
    return !(card.state.m_Status & STA_NOINIT) && card_sync(&card) == SD_BLOCK_DEVICE_ERROR_NONE;
}

void sdcard_ext4_test_end(void) {
    if (!(card.state.m_Status & STA_NOINIT))
        card_sync(&card);
    forget_card();
    checking = false;
    unmounted_by_hand = true;
    by_hand_cause = "ext4";
}
#endif

// --- the `sd-check` health check (docs/design/health.md §9.7) ------------------------------------

// The check `health full` runs: the same job as `sd check`, without a shell.
static check_job_t *health_check_job;

sdcard_check_start_t sdcard_check_health_begin(char *why, size_t why_len) {
    check_orphaned();
    why[0] = '\0';
#ifdef SOS_FS_EXT4
    snprintf(why, why_len, "not in the ext4 build yet");    // exFAT's checker (cmd_check())
    return SDCARD_CHECK_NOT_OPENED;
#endif
    if (checking || formatting) {
        const char *job = hold_busy();
        snprintf(why, why_len, "%s", job ? job : checking ? "sd check running"
                                                          : "card being formatted");
        return SDCARD_CHECK_BUSY;
    }
    if (card.state.mounted)
        return SDCARD_CHECK_MOUNTED;
    // Only a card unmounted by hand: check_end() leaves the card marked so (no quiet remount by
    // the log writer), which a health check mustn't do to a card that wasn't.
    if (!unmounted_by_hand)
        return SDCARD_CHECK_NOT_BY_HAND;
    health_check_job = check_begin(NULL, false, why, why_len);
    return health_check_job ? SDCARD_CHECK_STARTED : SDCARD_CHECK_NOT_OPENED;
}

int sdcard_check_health_step(bool cancel, fsck_result_t *res, bool *encrypted) {
    check_job_t *j = health_check_job;
    if (!j)
        return SDCARD_CHECK_ENDED;
    if (cancel) {
        health_check_job = NULL;
        check_end(NULL, j, "stopped");
        return SDCARD_CHECK_ENDED;
    }
    int r = check_stop ? FSCK_FAILED : check_work(j);
    if (r == FSCK_MORE)
        return FSCK_MORE;
    *res = *fsck_result(j->f);              // the strings it points at are constants
    *encrypted = card_kind == KIND_ENCRYPTED;
    health_check_job = NULL;
    if (j->not_exfat) {
        static char why[64];                // res->why outlives the job's memory: core 0 only
        snprintf(why, sizeof(why), "the card is %s; SOS uses exFAT cards only", j->not_exfat);
        res->why = why;
        res->passes = 0;
        check_end(NULL, j, CARDFS_REFUSED_FMT, j->not_exfat);
        return FSCK_FAILED;
    }
    if (check_stop) {                       // the layer is off (sdcard_owner_gone())
        res->why = CHECK_LOCKED;
        check_end(NULL, j, "stopped: " CHECK_LOCKED);
        return FSCK_FAILED;
    }
    if (r == FSCK_DONE)
        check_end(NULL, j, "%s", res->summary);
    else
        check_end(NULL, j, "%s: %s", res->passes ? "failed" : "not checked",
                  res->why ? res->why : "?");
    return r;
}

// --- a card job's hold (docs/design/card-jobs.md §5.1, §5.4, §5.5) ---------------------------
//
// The unmounted card for a card job on core 1, with `checking` set so that nothing mounts it and
// the other `sd` commands refuse. Begun and ended on core 0; read and written from core 1 in
// between, while core 0 leaves the card alone. Beside the ext4 test's calls above: ext4 folds
// those into this hold.

static volatile bool holding;           // sdcard_hold_begin() to sdcard_hold_end()
// sdcard_owner_gone() during the hold: no more reads or writes, and the layer turned off at the
// end. Set on core 0, read on core 1; kept after the end, for the job's last words, until the next
// hold begins.
static volatile bool hold_stop;
static const core1_kind_t *hold_task;   // the task on core 1 that the hold is for (or NULL)
static sdcard_hold_mode_t hold_mode;
static uint32_t hold_raw_sectors;       // the card's own size
static uint32_t hold_volume_sectors;    // the volume's: Volume mode only, 0 in Raw mode
static const char *hold_who;            // for the card's "unmounted by" (BY_HAND_FMT)

// "<job> running": the `card` health check's busy, and the `sd-check` check's (card-jobs.md
// §5.6). Core 0 only.
static const char *hold_busy(void) {
    static char busy[48];
    if (!holding || !hold_who)
        return NULL;
    snprintf(busy, sizeof(busy), "%s running", hold_who);
    return busy;
}

static const char *busy_msg(void) {
    static char msg[48];
    if (!holding || !hold_who)
        return CHECKING_MSG;
    snprintf(msg, sizeof(msg), "the card is in use by %s", hold_who);
    return msg;
}

bool sdcard_hold_begin(sdcard_hold_mode_t mode, const char *who, const core1_kind_t *task,
                       uint64_t *sectors, char *why, size_t why_len) {
    *sectors = 0;
    if (!holding)
        hold_stop = false;                      // the last hold's, a refused begin's too
    check_orphaned();
    if (card.state.mounted) {
        snprintf(why, why_len, "the card is mounted: run 'sd unmount' first");
        return false;
    }
    if (checking || formatting) {
        snprintf(why, why_len, "%s", checking ? "the card is in use" : "card being formatted");
        return false;
    }
    checking = true;
    holding = true;
    hold_mode = mode;
    hold_task = task;
    hold_who = who;
    hold_raw_sectors = hold_volume_sectors = 0;
    fs_unmount();                               // nothing left for a path call to mount
    // Initialized again for real, so a card swapped since it was last up (no card detect, a
    // refused mount) is read afresh: its size, its CID. A multi-block write the driver left open
    // is closed first.
    if (!(card.state.m_Status & STA_NOINIT))
        card_sync(&card);
    forget_card();
    const char *no = NULL;
    if (mode == SDCARD_HOLD_VOLUME) {
        card_open_t open = card_open(NULL);
        if (open == CARD_READY) {
            hold_volume_sectors = get_num_sectors_layer(&card);
            hold_raw_sectors = get_num_sectors_cached(&card);
        }
        no = open == CARD_NONE ? "no card"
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
        no = up ? "the card's size can't be read" : "no card";
        *sectors = hold_raw_sectors;
    }
    if (*sectors)
        return true;
    snprintf(why, why_len, "%s", no);
    sdcard_hold_end();
    return false;
}

#ifdef SOS_FS_EXT4
static bool vol_closed(void) {
    return checking && !(holding && hold_mode == SDCARD_HOLD_FORMAT && !hold_stop &&
                         get_core_num() == 1);
}
#endif

// count sectors from lba lie within `limit`, and the hold still reads and writes.
static bool hold_reaches(uint64_t lba, uint32_t count, uint32_t limit) {
    return holding && !hold_stop && count && lba <= limit && count <= limit - lba;
}

bool sdcard_hold_read_raw(uint64_t lba, uint32_t count, uint8_t *buf) {
    return hold_reaches(lba, count, hold_raw_sectors) &&
           read_blocks_logged(&card, buf, (uint32_t)lba, count) == SD_BLOCK_DEVICE_ERROR_NONE;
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

bool sdcard_hold_stopped(void) {
    return hold_stop;
}

void sdcard_hold_end(void) {
    if (!holding)
        return;
    if (!(card.state.m_Status & STA_NOINIT))
        card_sync(&card);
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
    // A check reads through the layer turned off below: it stops before its next step.
    if (checking)
        check_stop = true;
    if (card.state.mounted)
        fs_unmount();
    card.state.mounted = false;
    crypt_off();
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
        // FatFs's sync does, so the card has finished programming and isn't left mid-transfer,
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
    if (!f->counting) {
        if (!read_at)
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

// `sd fault [fail <N>|reboot <N>|read <N>|off]`.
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
            shell_printf(sh, "usage: sd fault read <N>  (N: 1 to %lu, counting card reads from "
                             "now)\n", (unsigned long)SDFAULT_MAX_N);
            return;
        }
        shell_printf(sh, "armed: card read %lu from now fails, the card not read\n",
                     (unsigned long)n);
        sd_log(SOS_LOG_DAEMON | SOS_LOG_NOTICE, "sd: fault: read armed at card read %lu "
               "(test command)", (unsigned long)n);
        return;
    }
    sdfault_mode_t mode = !what ? SDFAULT_OFF
                        : !strcmp(what, "fail") ? SDFAULT_FAIL
                        : !strcmp(what, "reboot") ? SDFAULT_REBOOT : SDFAULT_OFF;
    if (mode == SDFAULT_OFF || extra || !fault_count(count, &n) || !sdfault_arm(mode, n)) {
        shell_printf(sh, "usage: sd fault [fail <N>|reboot <N>|read <N>|off]  (N: 1 to %lu, "
                         "counting card writes, or reads, from now)\n",
                     (unsigned long)SDFAULT_MAX_N);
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
#if SOS_HAVE_DIRTABLE
#define SD_USAGE_FAULT "|fault [fail N|reboot N|read N|off]|rbench [N|dir PATH]|dirtable [on|off|stats]"
#else
#define SD_USAGE_FAULT "|fault [fail N|reboot N|read N|off]|rbench [N|dir PATH]"
#endif

// --- `sd rbench`: where a directory sector's read time goes (#357 option 1), test builds only ---
//
// Reads only. Times the same sectors read one per card command (CMD17) and k per command (CMD18 +
// CMD12), on the card alone and decrypted (read_volume(): the layer's read without its read-ahead,
// #1007, so the rows measure the card and decryption as #357 did); then decryption alone.
// `sd rbench dir PATH` times a real lookup scan: fs_stat() of a name that isn't in PATH, which
// reads the whole directory through the file layer, FatFs and the full block layer, read-ahead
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
    // `dir` as the file commands take it: against the shell's working directory (FatFs's own
    // relative paths went from the root, where SOS's FatFs always stood).
    static const char missing[] = "/rbench-no-such-name-7f3a";
    char path[256];                         // as FatFs's longest name, FF_MAX_LFN + 1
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
            shell_job_failed(sh);
            return;
        }
        rbench_dir(sh, arg2);
        return;
    }
    uint32_t n = arg ? (uint32_t)strtoul(arg, NULL, 10) : 256;
    if (arg2 || n < RBENCH_MAX_K || n > 4096 || n % RBENCH_MAX_K) {
        shell_eprintf(sh, "usage: sd rbench [N]  (N sectors, a multiple of %d up to 4096; "
                          "default 256) | sd rbench dir <path>\n", RBENCH_MAX_K);
        shell_job_failed(sh);
        return;
    }
    // Contiguous sectors starting at the root directory's first sector. The root directory is
    // one cluster (64 sectors with 32 KB clusters), so most of them are other data: the timing
    // is the same, but the numbers aren't of directory sectors only.
    uint32_t start = fs_fat_root_sector();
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
    shell_printf(sh, "%lu sectors from %lu (root directory), %s card, SPI %lu kHz\n",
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
            shell_job_failed(sh);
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
        settings()->sd_card_detect = off ? 0 : (uint8_t)(g + 1);
        shell_save_settings(sh);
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

#ifdef SOS_FS_EXT4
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

static void cmd_group(shell_t *sh, const char *what, const char *value) {
    if (!what) {
        group_show(sh);
        return;
    }
    // The four as they would be: 0 in a field means unset, the board's default.
    sos_config_t *c = settings();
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
        shell_job_failed(sh);
        return;
    }
    if (!shell_require_root(sh))
        return;
    c->ext4_group_mode = (uint8_t)mode;
    c->ext4_group_kb = (uint16_t)kb;
    c->ext4_group_ms = (uint16_t)ms;
    c->ext4_group_blocks = (uint8_t)blocks;
    shell_save_settings(sh);
    fs_ext4_group_t g = ext4_card_group(c);
    shell_log_change(sh, "config: sd group: mode %s, %lu KB, %lu ms, %lu blocks",
                     group_mode_word(g.mode), (unsigned long)g.kb, (unsigned long)g.ms,
                     (unsigned long)g.blocks);
    // In force from the next call that writes; a group open under the old settings ends at its
    // next limit or sync.
    ext4_card_group_apply(c);
    group_show(sh);
}
#endif

#ifdef SOS_FS_EXT4
#define SD_USAGE_GROUP "|group"
#else
#define SD_USAGE_GROUP ""
#endif

void sdcard_command(shell_t *sh, char *args) {
    char *sub = args ? strtok(args, " ") : NULL;
    char *arg = sub ? strtok(NULL, " ") : NULL;
    char *arg2 = arg ? strtok(NULL, " ") : NULL;
#if SOS_HAVE_FSOPS
    // RAM only: readable whatever the card's state (prealloc writes: after the checks below).
    if (sub && !strcmp(sub, "fsops") && !(arg && !strcmp(arg, "prealloc"))) {
        fsops_command(sh, arg, arg2);
        return;
    }
#endif
    check_orphaned();
    if (checking) {
        // `sd` and `sd info` while a card job runs: its progress, from RAM (card-jobs.md §5.6).
        char progress[CARD_JOB_LINE];
        if ((!sub || !strcmp(sub, "info")) && !arg && card_job_progress(progress, sizeof(progress))) {
            shell_printf(sh, "in use: %s\n", progress);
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
    else if (!strcmp(sub, "speed"))
        cmd_speed(sh, arg);
    else if (!strcmp(sub, "format"))
        cmd_format(sh, arg, arg2);
    else if (!strcmp(sub, "check"))
        cmd_check(sh, arg, arg2);
    else if (!strcmp(sub, "scan"))
        cmd_scan(sh, arg, arg2, strtok(NULL, " ") != NULL);
    else if (!strcmp(sub, "probe"))
        cmd_probe(sh, arg, arg2 != NULL);
    else if (!strcmp(sub, "detect"))
        cmd_detect(sh, arg);
#ifdef SOS_FS_EXT4
    else if (!strcmp(sub, "group"))
        cmd_group(sh, arg, arg2);
#endif
#ifdef SOS_TEST_COMMANDS
    else if (!strcmp(sub, "fault"))
        cmd_fault(sh, arg, arg2);
    else if (!strcmp(sub, "rbench"))
        cmd_rbench(sh, arg, arg2);
#if SOS_HAVE_DIRTABLE
    else if (!strcmp(sub, "dirtable"))
        dirtable_board_command(sh, arg);
#endif
#if SOS_HAVE_FSOPS
    else if (!strcmp(sub, "fsops"))         // `sd fsops prealloc <MB>`
        fsops_command(sh, arg, arg2);
#endif
#endif
    else if (!strcmp(sub, "mount")) {
        // The way back after `sd unmount` (#766): only a person at the device asks for it.
        if (!shell_is_root(sh)) {
            shell_refuse_root(sh, "sd mount");
            return;
        }
        unmounted_by_hand = false;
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
        sdcard_unmount_by_hand("sd unmount");   // no quiet remount under the hand
        shell_printf(sh, "unmounted; safe to remove the card\n");
    } else {
        shell_eprintf(sh, "usage: sd [info|test [KB [keep]]|speed [MHz]|format [plain]|"
                          "mount|unmount|check [fix]|scan [<from> [<count>]]|probe [full]|detect"
                          SD_USAGE_GROUP SD_USAGE_FAULT "]\n");
        shell_job_failed(sh);
    }
}

// --- sync, poweroff, reboot ---------------------------------------------------------------------

const char *sdcard_commit(void) {
    if (!card.state.mounted || checking || formatting)
        return NULL;                        // nothing of the file system's is held back
    fs_err_t err = fs_sync_all();
    return err == FS_OK ? NULL : fs_strerror(err);
}

bool sdcard_read_only(void) {
#ifdef SOS_FS_EXT4
    return card.state.mounted && !checking && !formatting &&
           fs_ext4_read_only() != FS_EXT4_WRITABLE;
#else
    return false;
#endif
}

const char *sdcard_busy(void) {
    return hold_busy() ? hold_busy()
         : checking ? "sd check running"
         : formatting ? "card being formatted" : NULL;
}

void sdcard_unmount_by_hand(const char *cause) {
    unmounted_by_hand = true;               // no quiet remount (sdcard_mount_retry())
    by_hand_cause = cause;
    card_lost = false;
    drop_card(cause);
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
    out->khz_set = spi.baud_rate / 1000;
    // The SPI block's divider, once the driver has set it up (a block still in reset isn't read);
    // after a failed initialisation, the clock asked for.
    out->khz = sdstat.inits && !sdstat.last_init_failed ? spi_get_baudrate(spi.hw_inst) / 1000
                                                  : out->khz_set;
}

void sdcard_health_state(sdcard_health_t *out) {
    out->mounted = card.state.mounted;
    out->encrypted = card_kind == KIND_ENCRYPTED;
    // Locked because the key doesn't open it: not for lack of a key yet (a board not set up)
    // or of memory, which mount() looks at again.
    out->locked = card_kind == KIND_LOCKED && !locked_without_key && !locked_no_memory;
    out->fs = card.state.mounted ? mounted_kind : NULL;
    out->busy = hold_busy() ? hold_busy()
              : checking ? "sd check running"
              : formatting ? "card being formatted"
              : unmounted_by_hand ? "card unmounted by hand" : NULL;
    out->generation = mount_generation;
}
