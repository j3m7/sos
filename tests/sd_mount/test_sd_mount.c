// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// How long a card can hold the board in a mount: src/files/sdcard.c, src/fs/ext4_card.c and the SD
// driver whole (sd_card_spi.c, sd_spi.c, sd_card.c), over a card model that sees every byte of the
// SPI and a clock that moves only by those bytes' time and by sleeps. So the times are the driver's
// own waits, by its own millis(). Each case gives the card one fault, or none, and mounts it as the
// board does: at boot, at the log writer's retry, when card detect sees it put in.
//
// Checked in every case: core 0 never goes 8 s (the watchdog) without a feed, and the call ends in
// the time a card is given (CARD_WAIT_MS), with some for the rest of the start. A card that works,
// however slow and however long its journal's recovery, mounts as before.
//
// Stand-ins: the DMA transfer (the same bytes one at a time), fs_mount() (reads the volume's first
// sector and its superblock, and as many blocks more as a case's recovery has; no writes), the
// owners' step (nothing, or failing reads), the heap, the card key, the settings, the shell and the log. Anything else stops the test (stubs_generic.c).
//
// One case per run, as sdcard.c's and the driver's state is static: tests/CMakeLists.txt gives each
// its own ctest. SD_MOUNT_TRACE=1 in the environment prints what happens, with a line per command.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "pico/stdlib.h"
#include "hw_config.h"
#include "sd_card.h"
#include "crc.h"

#include "core/clocks.h"
#include "core/core1.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/memlimit.h"
#include "core/pins.h"
#include "core/settings.h"
#include "core/wdog.h"
#include "core/fullcheck_board.h"
#include "files/card_job.h"
#include "files/cardkey.h"
#include "files/files.h"
#include "files/owners.h"
#include "files/sdcard.h"
#include "files/sdcrypt.h"
#include "fs/ext4_card.h"
#include "fs/ext4_format.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"
#include "shell/progline.h"
#include "shell/shell.h"
#include "test.h"

#define WATCHDOG_MS 8000u               // SOS_WATCHDOG_MS, CMakeLists.txt:730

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
uint64_t shell_now_us(void) { return time_us_64(); }
void host_sleep_us(uint64_t us) { advance_ns(us * 1000); }

void wdog_feed(void) {
    feeds++;
    if (!quiet_feeds)
        trace("    t=%9.1f ms  wdog_feed()  (%.1f ms after the one before)\n", t_ms(),
               ms_of(now_ns - last_feed_ns));
    last_feed_ns = now_ns;
}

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
    uint32_t slow_ms;                   // a card that is ready, and sends each data token, only
                                        // this long after each command (an emulator's choice)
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
    unsigned cmds, reads, writes;       // commands taken; CMD17s; CMD24s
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
    } else if (index == 17) {
        if (arg >= CARD_SECTORS) {
            fprintf(stderr, "the card: a read past the card's end (%lu)\n", (unsigned long)arg);
            abort();
        }
        sd.reads++;
        r_byte(0x00);
        read_as_t as = is_bad(arg) ? cfg.read_as : READ_GOOD;
        if (as == READ_GOOD) {
            sd.out_from_ns = now_ns + slow_ns;
            if (cfg.stall_every && sd.reads % cfg.stall_every == 0)
                sd.out_from_ns += (uint64_t)cfg.stall_ms * 1000000ull;
            out_byte(0xFF);
            out_byte(0xFF);
            out_block(disk + (size_t)arg * 512, 512);
        } else if (as == READ_ERROR_TOKEN) {
            out_byte(0xFF);
            out_byte(0x04);
            snprintf(doing, sizeof(doing), "CMD17(%lu) answered, then a data error token and no "
                     "data: the driver waits for a start token", (unsigned long)arg);
        } else if (as == READ_NO_TOKEN) {
            snprintf(doing, sizeof(doing), "CMD17(%lu) answered, no data sent: the driver waits "
                     "for a start token", (unsigned long)arg);
        } else {
            sd.stuck = true;            // DO low from the byte after the R1, for good
            snprintf(doing, sizeof(doing), "CMD17(%lu) answered, then the card holds DO low",
                     (unsigned long)arg);
        }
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
void spi_transfer_start(spi_t *spi_p, const uint8_t *tx, uint8_t *rx, size_t length) {
    (void)spi_p;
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

bool pins_claim(unsigned pin, const char *owner) { (void)pin; (void)owner; return true; }
void pins_release(unsigned pin) { (void)pin; }
const char *pins_owner(unsigned pin) { (void)pin; return NULL; }

bool flash_safe_execute_core_init(void) { return true; }
void multicore_reset_core1(void) {}
void multicore_launch_core1_with_stack(void (*entry)(void), uint32_t *stack, size_t size) {
    (void)entry; (void)stack; (void)size;
}
bool multicore_lockout_ready(void) { return false; }
uint64_t get_rand_64(void) { return 4; }
uint32_t get_rand_32(void) { return 4; }

// --- the heap ----------------------------------------------------------------------------------------

void *heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n) { (void)tag; (void)cls; return malloc(n); }
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) { (void)tag; (void)cls; return calloc(1, n); }
void *heap_alloc_reserved_in(heap_tag_t tag, heap_class_t cls, size_t n) { (void)tag; (void)cls; return malloc(n); }
void *heap_alloc_reserved(heap_tag_t tag, size_t n) { (void)tag; return malloc(n); }
void heap_release(heap_tag_t tag, void *p) { (void)tag; free(p); }
bool heap_pool_ready(heap_pool_t pool) { return pool == HEAP_POOL_SRAM; }
heap_pool_t heap_pool_of(const void *p) { (void)p; return HEAP_POOL_SRAM; }

// --- the board's key for cards, its settings and its health ------------------------------------------

static const uint8_t board_card_key[CARDKEY_LEN] = "this board's key for its cards!";
bool cardkey_possible(void) { return true; }
bool cardkey_ensure(void) { return true; }
bool cardkey_owner_ready(void) { return true; }
bool cardkey_owners_id(uint8_t out[CARDKEY_OWNERS_ID_LEN]) { memset(out, 7, CARDKEY_OWNERS_ID_LEN); return true; }
cardkey_result_t cardkey_load(uint8_t out[CARDKEY_LEN]) {
    memcpy(out, board_card_key, CARDKEY_LEN);
    return CARDKEY_OK;
}
static sos_config_t config;
sos_config_t *settings(void) { return &config; }
bool settings_has_owner_secret(void) { return true; }
const char *settings_save_refused(void) { return NULL; }
const char *health_gate(uint32_t gate) { (void)gate; return NULL; }
const char *health_keys_ready(uint32_t gates) { (void)gates; return NULL; }
void loop_due(uint64_t at_us) { (void)at_us; }
void loop_wake(uint32_t classes) { (void)classes; }
void fullcheck_sd_card(const uint8_t cid[16]) { (void)cid; }
void fullcheck_sd_set(const fullcheck_sd_t *last) { (void)last; }

// --- the file system ---------------------------------------------------------------------------------
//
// ext4_card_attach() is the real one (src/fs/ext4_card.c): it reads the volume's sector 0 and
// hands the device to the backend, which here only takes note. fs_mount() stands for the
// backend's mount: it reads the volume's sector 0 and the superblock's sector through
// sdcard.c, inside mount()'s long_call.

#define SB_SECTOR (EXT4_PART_START + 2u)        // the superblock, 1024 bytes into the partition
#define SB_MAGIC_AT 0x38                        // s_magic within it

static bool fs_is_mounted;
static unsigned recovery_blocks;        // read by fs_mount() besides
static unsigned attached;
void fs_ext4_attach(const fs_ext4_device_t *dev) { (void)dev; attached++; }
void fs_ext4_group_set(const fs_ext4_group_t *g) { (void)g; }

fs_mount_t fs_mount(fs_why_t *why, const char **kind, const char **refusal) {
    uint8_t first[512], sb[512];
    *refusal = "";
    trace("    t=%9.1f ms  fs_mount() begins: long_call is set from here\n", t_ms());
    bool ok = sdcard_volume_read(0, 1, first) && sdcard_volume_read(SB_SECTOR, 1, sb);
    static uint8_t block[512];
    for (unsigned i = 0; ok && i < recovery_blocks; i++)
        ok = sdcard_volume_read(SB_SECTOR + 8 + i, 1, block);
    if (!ok) {
        *why = (fs_why_t){ "the volume can't be read", 5 };
        return FS_MOUNT_FAILED;
    }
    if (!(first[510] == 0x55 && first[511] == 0xaa && sb[SB_MAGIC_AT] == 0x53 &&
          sb[SB_MAGIC_AT + 1] == 0xef)) {
        *why = (fs_why_t){ "no ext4 volume", 22 };
        return FS_MOUNT_FAILED;
    }
    *kind = "ext4";
    fs_is_mounted = true;
    return FS_MOUNTED;
}
void fs_unmount(void) { fs_is_mounted = false; }
void fs_card_event(fs_card_event_t e) { (void)e; }
void fs_no_card(fs_why_t *why) { *why = (fs_why_t){ "no card", 19 }; }
const char *fs_format_kind(void) { return "ext4"; }
fs_err_t fs_volume(fs_volume_t *v, unsigned flags, fs_why_t *why) {
    (void)flags; (void)why;
    memset(v, 0, sizeof(*v));
    return FS_OK;
}
fs_owners_t fs_card_owners(void) { return FS_OWNERS_OURS; }
fs_ext4_ro_t fs_ext4_read_only(void) { return FS_EXT4_WRITABLE; }
fs_ext4_group_t fs_ext4_group_get(void) { return (fs_ext4_group_t){ 0 }; }
bool fs_ext4_group_late(void) { return false; }
fs_ext4_group_stats_t fs_ext4_group_stats(void) { return (fs_ext4_group_stats_t){ 0 }; }
bool fs_ext4_drained(void) { return false; }
uint32_t fs_ext4_dropped(void) { return 0; }
uint32_t fs_ext4_removal_refused(void) { return 0; }
static bool dies_mounted;               // the card stops answering once it is mounted
static bool owners_bad_block;           // or one block of what the owners' step reads is bad
static unsigned owners_failed;          // how many of that step's reads failed then
fs_owners_t owners_mount(const uint8_t *ours, const owners_user_t *users, unsigned n,
                         stage_say_fn say, void *arg) {
    (void)ours; (void)users; (void)n; (void)say; (void)arg;
    if (dies_mounted) {                 // the homes and the sweep: many reads, each failing
        static uint8_t block[512];
        cfg.read_as = READ_NO_TOKEN;
        cfg.all_bad = true;
        for (unsigned i = 0; i < 20; i++)
            sdcard_volume_read(SB_SECTOR + 8 + i, 1, block);
    }
    if (owners_bad_block) {
        static uint8_t block[512];
        cfg.read_as = READ_ERROR_TOKEN;
        cfg.bad[cfg.n_bad++] = SB_SECTOR + 100;
        for (unsigned i = 1; i <= 3; i++)
            owners_failed += !sdcard_volume_read(SB_SECTOR + 100 * i, 1, block);
    }
    return FS_OWNERS_OURS;
}
bool files_busy(void) { return false; }
int files_holders(void) { return 0; }
const fs_cred_t FS_SYSTEM;
const fs_backend_t fs_ext4_backend = { .no_card = { "no card", 19 } };
size_t fs_heap_growth(size_t pool_taken) { (void)pool_taken; return 0; }
fs_ext4_mount_info_t fs_ext4_mount_info(void) { return (fs_ext4_mount_info_t){ 0 }; }
fs_card_t fs_card_id(void) { return fs_is_mounted ? 1 : 0; }
const char *fs_strerror(fs_err_t e) { (void)e; return "an error"; }
const fs_cred_t *files_cred_own(uint16_t uid) { (void)uid; return &FS_SYSTEM; }
const char *clocks_mhz(char *out, size_t cap, uint32_t khz) {
    snprintf(out, cap, "%u.%u MHz", (unsigned)(khz / 1000), (unsigned)(khz % 1000 / 100));
    return out;
}

// --- the shell and the log ---------------------------------------------------------------------------

void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    char line[512];
    vsnprintf(line, sizeof(line), fmt, ap);
    trace("    shell| %s", line);
    va_end(ap);
}
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    char line[512];
    vsnprintf(line, sizeof(line), fmt, ap);
    trace("    shell| %s", line);
    va_end(ap);
}
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    (void)sh; (void)prompt; (void)secret; (void)answer; (void)arg;
}
void shell_job_failed(shell_t *sh) { (void)sh; }
bool shell_question_taken(shell_t *sh, const char *cmd, const shell_answer_fn *fns, unsigned n) {
    (void)sh; (void)cmd; (void)fns; (void)n;
    return false;
}
void shell_log_change(const shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)step; (void)arg; }
void progline_start(progline_t *p, shell_t *sh, bool want) { (void)p; (void)sh; (void)want; }
void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until_us) { (void)sh; (void)classes; (void)until_us; }
void shell_refuse_root(shell_t *sh, const char *what) { (void)sh; (void)what; }
bool shell_refused_on_trial(shell_t *sh, const char *what) { (void)sh; (void)what; return false; }
bool shell_require_root(shell_t *sh) { (void)sh; return true; }
void shell_save_settings(shell_t *sh) { (void)sh; }
static unsigned given_up;               // log lines that say so
void log_vmsg(int priority, const char *fmt, va_list ap) {
    (void)priority;
    char line[512];
    vsnprintf(line, sizeof(line), fmt, ap);
    trace("    t=%9.1f ms  log: %s\n", t_ms(), line);
    given_up += strstr(line, "not waited for") != NULL;
}
void log_msg(int priority, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_vmsg(priority, fmt, ap);
    va_end(ap);
}

// --- the cards ---------------------------------------------------------------------------------------

// A plain card with a volume the stand-in fs_mount() takes: a partition table's signature in
// sector 0 and the ext4 magic where the superblock is.
static void plain_card(void) {
    memset(disk, 0, (size_t)CARD_SECTORS * 512);
    disk[510] = 0x55;
    disk[511] = 0xaa;
    disk[(size_t)SB_SECTOR * 512 + SB_MAGIC_AT] = 0x53;
    disk[(size_t)SB_SECTOR * 512 + SB_MAGIC_AT + 1] = 0xef;
}

// A card this board encrypted: the header at sectors 0 and 4096, the volume from sector 8192.
static void encrypted_card(void) {
    static const uint8_t id[SDCRYPT_ID_LEN] = "A-CARD-ID-00000";
    static const uint8_t data_key[SDCRYPT_KEY_LEN] = "the data key of the the card.";
    uint8_t nonce[SDCRYPT_NONCE_LEN] = "a nonce....";
    uint8_t header[SDCRYPT_SECTOR], first[512], sb[512], out[512];
    memset(disk, 0, (size_t)CARD_SECTORS * 512);
    CHECK_EQ(sdcrypt_header_build(header, board_card_key, id, nonce, data_key), SDCRYPT_OK);
    memcpy(disk, header, 512);
    memcpy(disk + (size_t)SDCRYPT_BACKUP * 512, header, 512);
    sdcrypt_t c;
    memset(&c, 0, sizeof(c));
    CHECK(sdcrypt_start(&c, data_key));
    memset(first, 0, 512);
    first[510] = 0x55;
    first[511] = 0xaa;
    memset(sb, 0, 512);
    sb[SB_MAGIC_AT] = 0x53;
    sb[SB_MAGIC_AT + 1] = 0xef;
    CHECK(sdcrypt_encrypt(&c, out, first, 0, 1));
    memcpy(disk + (size_t)SDCRYPT_OFFSET * 512, out, 512);
    CHECK(sdcrypt_encrypt(&c, out, sb, SB_SECTOR, 1));
    memcpy(disk + (size_t)(SDCRYPT_OFFSET + SB_SECTOR) * 512, out, 512);
    sdcrypt_stop(&c);
}

// --- the calls under test ----------------------------------------------------------------------------

typedef enum {
    BY_BOOT,        // logfile_start(), from main() before the loop:
                    // sdcard_mount(NULL)
    BY_RETRY,       // the log writer's retry_mount hook, every
                    // LOGFILE_RETRY_MS (60 s) from logfile_poll(): sdcard_mount_retry()
    BY_DETECT,      // sdcard_poll() from the main loop, when card detect says a card went in
} by_t;

static struct {
    bool mounted;
    double call_ms, longest_unfed_ms, expired_at_ms;
    unsigned feeds;
} result;

static void pass_top(void) {            // src/main.c, the top of each main-loop pass
    quiet_feeds = true;
    wdog_feed();
    quiet_feeds = false;
    feeds = 0;
    longest_unfed_ns = 0;
    expired = false;
}

static void run(by_t by) {
    if (by == BY_DETECT) {
        // Boot with the socket empty, then a card goes in: two passes see the pin change, the
        // second one 50 ms (DETECT_STABLE_US) after the first.
        detect_level = true;
        sdcard_detect_setup((int)DETECT_GPIO);
        pass_top();
        sdcard_poll();
        detect_level = false;
        pass_top();
        sdcard_poll();
        host_sleep_us(60000);
    }
    card_power_on();
    trace("  the main loop feeds the watchdog at the top of its pass (t=0), then calls %s\n",
           by == BY_BOOT ? "sdcard_mount(NULL), as logfile_start() does at boot"
           : by == BY_RETRY ? "sdcard_mount_retry(), the log writer's once-a-minute retry"
           : "sdcard_poll(), which sees the card put in");
    pass_top();
    t0_ns = now_ns;
    if (by == BY_BOOT)
        result.mounted = sdcard_mount(NULL);
    else if (by == BY_RETRY)
        result.mounted = sdcard_mount_retry();
    else {
        sdcard_poll();
        result.mounted = sdcard_mounted();
    }
    result.call_ms = t_ms();
    result.longest_unfed_ms = ms_of(longest_unfed_ns);
    result.feeds = feeds;
    result.expired_at_ms = expired ? ms_of(expired_at_ns - t0_ns) : 0;
    trace("    t=%9.1f ms  the call returns: %s\n", t_ms(),
           result.mounted ? "mounted" : "not mounted");
    trace("  RESULT: the call held core 0 for %.1f ms; wdog_feed() was called %u time(s) inside "
           "it;\n          the longest stretch without a feed was %.1f ms (the watchdog: %u ms); "
           "the card took %u commands: %u reads, %u writes\n",
           result.call_ms, result.feeds, result.longest_unfed_ms, WATCHDOG_MS, sd.cmds, sd.reads,
           sd.writes);
    if (expired)
        trace("  RESULT: THE WATCHDOG WOULD HAVE RESET THE BOARD %.1f ms into the call (%s)\n",
               result.expired_at_ms, expired_in);
}

static void setup(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!disk)
        disk = mmap(NULL, (size_t)CARD_SECTORS * 512, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(&cfg, 0, sizeof(cfg));
    card_power_on();
    last_feed_ns = now_ns;
}

// The property every case checks: one call from the main loop never goes WATCHDOG_MS without a feed.
#define CHECK_NO_RESET() CHECK(result.longest_unfed_ms < (double)WATCHDOG_MS)
// A card given up: in the 7 s it is given, and up to 2 s of a start before that.
#define CHECK_GIVEN_UP() do { \
        CHECK(!result.mounted); \
        CHECK_NO_RESET(); \
        CHECK(result.call_ms < 9000); \
    } while (0)

// The card's reads that fail, all or some, as the model's read_as.
static void bad_card(read_as_t as) {
    plain_card();
    cfg.read_as = as;
    cfg.all_bad = true;
}

TEST(a_good_card_mounts_in_milliseconds) {
    plain_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    CHECK(attached == 1);
    CHECK(result.feeds >= 2);           // the reads inside fs_mount()
    CHECK(result.call_ms < 100);
    CHECK_EQ(given_up, 0);
}

TEST(an_encrypted_card_mounts_in_milliseconds) {
    encrypted_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    CHECK(result.call_ms < 100);
    CHECK_EQ(given_up, 0);
}

// A card that starts, answers each read and sends no data.
TEST(no_data_at_boot) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    CHECK_GIVEN_UP();
    CHECK_EQ(given_up, 1);              // and the log says so
}

TEST(no_data_at_the_retry_is_quiet_and_a_later_one_mounts) {
    bad_card(READ_NO_TOKEN);
    run(BY_RETRY);
    CHECK_GIVEN_UP();
    CHECK_EQ(given_up, 0);
    cfg.all_bad = false;                // it answers again: nothing of the limit is left over
    run(BY_RETRY);
    CHECK(result.mounted);
    CHECK_NO_RESET();
    CHECK(result.call_ms < 1000);
}

// While a card that failed stays in, the retry of each minute gives it 2 s, and 7 s every 10 minutes.
TEST(the_retries_of_a_failed_card_are_short) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    CHECK_GIVEN_UP();
    unsigned full = 0;
    double held = 0;
    for (int minute = 1; minute <= 30; minute++) {
        host_sleep_us(60 * 1000000ull);
        run(BY_RETRY);
        CHECK_GIVEN_UP();
        CHECK(result.call_ms < 2100 || result.call_ms > 6900);
        full += result.call_ms > 6900;
        held += result.call_ms;
    }
    CHECK(full >= 2 && full <= 3);
    CHECK(held < 30 * 2000 + 3 * 5100);
    CHECK_EQ(given_up, 1);              // the retries stay quiet
}

// The next retry mounts a card that works again: a plain and an encrypted one, one that needs as
// long to start as it may, one with a journal to replay, none cut by the 2 s.
static void works_again(uint32_t late_ms, unsigned blocks) {
    CHECK_GIVEN_UP();
    cfg.all_bad = false;
    cfg.slow_ms = late_ms;
    recovery_blocks = blocks;
    host_sleep_us(60 * 1000000ull);
    run(BY_RETRY);
    CHECK(result.mounted);
    CHECK_NO_RESET();
}

TEST(a_short_retry_mounts_a_plain_card) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    works_again(0, 0);
}

TEST(a_short_retry_mounts_an_encrypted_card) {
    encrypted_card();
    cfg.read_as = READ_NO_TOKEN;
    cfg.all_bad = true;
    run(BY_BOOT);
    works_again(0, 0);
}

TEST(a_short_retry_does_not_cut_a_recovery) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    works_again(50, 1200);
    CHECK(result.call_ms > 60000);
}

// Once the volume is mounted, the owners' step isn't cut by the 2 s: it would not be tried again.
TEST(a_short_retry_gives_the_owners_step_the_whole_time) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    owners_bad_block = true;            // given up after some seconds; the next ones are read
    works_again(0, 0);
    CHECK(result.call_ms > 4000);       // longer than the 2 s would have allowed
    CHECK_EQ(owners_failed, 1);
    CHECK_EQ(given_up, 1);              // the boot's
}

// A card too slow for the 2 s waits for the retry with all 7 s, or for `sd mount`, which has them
// at once.
TEST(a_slow_card_mounts_within_ten_minutes) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    CHECK_GIVEN_UP();
    cfg.all_bad = false;
    cfg.slow_ms = 300;
    int minutes = 0;
    do {
        host_sleep_us(60 * 1000000ull);
        run(BY_RETRY);
        CHECK_NO_RESET();
    } while (!result.mounted && ++minutes < 20);
    CHECK(minutes > 0 && minutes <= 10);
}

TEST(sd_mount_by_hand_has_the_whole_time) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    CHECK_GIVEN_UP();
    cfg.all_bad = false;
    cfg.slow_ms = 300;
    host_sleep_us(1000000);
    run(BY_BOOT);                       // sdcard_mount(), as the command
    CHECK(result.mounted);
}

// The card is taken out for a retry: the one put in then has all 7 s.
TEST(after_an_empty_socket_a_retry_has_the_whole_time) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    CHECK_GIVEN_UP();
    cfg.silent = true;
    host_sleep_us(60 * 1000000ull);
    run(BY_RETRY);
    CHECK(!result.mounted && result.call_ms < 1000);
    cfg.silent = false;
    cfg.all_bad = false;
    cfg.slow_ms = 300;
    host_sleep_us(60 * 1000000ull);
    run(BY_RETRY);
    CHECK(result.mounted);
}

// An encrypted card whose first sectors couldn't be read isn't taken for a plain one: once it
// answers, the next try finds what it is.
TEST(an_encrypted_card_is_known_again_once_it_answers) {
    encrypted_card();
    cfg.read_as = READ_NO_TOKEN;
    cfg.all_bad = true;
    run(BY_BOOT);
    CHECK_GIVEN_UP();
    cfg.all_bad = false;
    pass_top();
    CHECK(sdcard_mount_retry());
    sdcard_info_t info;
    CHECK(sdcard_info(&info) && info.encrypted);
}

TEST(no_data_when_put_in) {
    bad_card(READ_NO_TOKEN);
    run(BY_DETECT);
    CHECK_GIVEN_UP();
}

// One bad sector of a plain card, read twice: the good one between them gives it no new time.
TEST(sector_0_of_a_plain_card) {
    plain_card();
    cfg.read_as = READ_ERROR_TOKEN;
    cfg.bad[cfg.n_bad++] = 0;
    run(BY_BOOT);
    CHECK_GIVEN_UP();
}

// The same sector of an encrypted card: the backup header opens it, and the mount puts it right.
TEST(sector_0_of_an_encrypted_card) {
    encrypted_card();
    cfg.read_as = READ_ERROR_TOKEN;
    cfg.bad[cfg.n_bad++] = 0;
    run(BY_BOOT);
    CHECK(result.mounted);
    CHECK_NO_RESET();
    CHECK(sd.writes >= 1);
}

// A card that gives each failed read up after one try (its answer to the CMD12).
TEST(no_data_and_no_stop) {
    bad_card(READ_NO_TOKEN);
    cfg.cmd12_r1 = 0x04;
    run(BY_BOOT);
    CHECK_GIVEN_UP();
}

TEST(busy_for_good_after_a_read) {
    bad_card(READ_BUSY);
    run(BY_BOOT);
    CHECK_GIVEN_UP();
}

TEST(do_held_low_from_the_start) {
    plain_card();
    cfg.do_low = true;
    run(BY_BOOT);
    CHECK_GIVEN_UP();
}

TEST(no_answer_at_all) {
    plain_card();
    cfg.silent = true;
    run(BY_BOOT);
    CHECK_GIVEN_UP();
    CHECK(result.call_ms < 1000);
    CHECK_EQ(given_up, 0);              // no card, or as none
}

// Every answer just under the driver's 2 s. No card takes that; before the limit it reset the board.
TEST(everything_1900_ms_late) {
    plain_card();
    cfg.slow_ms = 1900;
    run(BY_BOOT);
    CHECK_GIVEN_UP();
}

// A card slower than the SD specification lets one be (100 ms a read, 250 ms busy), but working.
TEST(everything_300_ms_late_mounts) {
    plain_card();
    cfg.slow_ms = 300;
    run(BY_BOOT);
    CHECK(result.mounted);
    CHECK_NO_RESET();
    CHECK_EQ(given_up, 0);
}

// A recovery of the journal goes on for as long as its blocks get through: here over a minute,
// each block read taking a twentieth of a second.
TEST(a_long_recovery_is_not_cut) {
    plain_card();
    cfg.slow_ms = 50;
    recovery_blocks = 1200;
    run(BY_BOOT);
    CHECK(result.mounted);
    CHECK(result.call_ms > 60000);
    CHECK_NO_RESET();
    CHECK(result.longest_unfed_ms < 2000);
    CHECK_EQ(given_up, 0);
}

// Nor one on a card that is late at times: 1.2 s, every hundredth read.
TEST(a_long_recovery_with_stalls_is_not_cut) {
    plain_card();
    cfg.stall_every = 100;
    cfg.stall_ms = 1200;
    recovery_blocks = 1200;
    run(BY_BOOT);
    CHECK(result.mounted);
    CHECK(result.call_ms > 12000);
    CHECK_NO_RESET();
    CHECK_EQ(given_up, 0);
}

// The card dies after the volume is mounted, in the owners' step: ended in time too, and said.
TEST(the_card_dies_in_the_owners_step) {
    plain_card();
    dies_mounted = true;
    run(BY_BOOT);
    CHECK_NO_RESET();
    CHECK(result.call_ms < 9000);
    CHECK_EQ(given_up, 1);
}

// A card job's start of the card, and its command's look at it from core 0, have the same limit; the
// job's own waits on core 1 have none.
static bool hold(sdcard_hold_mode_t mode, const char **why) {
    static char words[96];
    bad_card(READ_NO_TOKEN);
    CHECK(!sdcard_mount(NULL));
    pass_top();
    t0_ns = now_ns;
    uint64_t sectors;
    bool ok = sdcard_hold_begin(mode, "sd job", NULL, &sectors, words, sizeof(words));
    CHECK(ms_of(longest_unfed_ns) < (double)WATCHDOG_MS);
    CHECK(t_ms() < 9000);
    *why = words;
    return ok;
}

TEST(a_job_on_the_volume_of_a_failed_card_is_refused_in_time) {
    const char *why;
    CHECK(!hold(SDCARD_HOLD_VOLUME, &why));
    CHECK(strstr(why, "first sectors") != NULL);
}

TEST(a_raw_job_on_a_failed_card_begins_in_time) {
    const char *why;
    static uint8_t block[512];
    CHECK(hold(SDCARD_HOLD_RAW, &why));     // its size is known: the job says what it can't read
    for (int i = 0; i < 3; i++)
        CHECK(!sdcard_hold_read_raw(100, 1, block));
    CHECK(ms_of(longest_unfed_ns) < (double)WATCHDOG_MS);
    unsigned fed = feeds;
    host_core = 1;
    t0_ns = now_ns;
    CHECK(!sdcard_hold_read_raw(100, 1, block));
    CHECK(t_ms() > 5000);                   // three tries of 2 s
    CHECK_EQ(feeds, fed);
    host_core = 0;
    sdcard_hold_end();
}

// A failed card taken out and another put in, on a board without card detect: the next try starts
// it. (A card just powered answers nothing before its CMD0.)
TEST(another_card_put_in_after_a_failed_one_mounts) {
    bad_card(READ_NO_TOKEN);
    run(BY_BOOT);
    CHECK_GIVEN_UP();
    memset(&cfg, 0, sizeof(cfg));
    card_power_on();
    sd.unstarted = true;
    pass_top();
    CHECK(sdcard_mount_retry());
}

// A block of it that can't be read ends it, in the time a card is given.
TEST(a_recovery_that_meets_a_bad_block) {
    plain_card();
    recovery_blocks = 800;
    cfg.read_as = READ_BUSY;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 8 + 500;
    run(BY_BOOT);
    CHECK_GIVEN_UP();
}

// The message at a login (src/files/motd.c) from a card that failed after its mount: some reads, each
// failing, in about a second altogether.
static void short_wait_on(read_as_t as) {
    plain_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    cfg.read_as = as;
    cfg.all_bad = true;
    pass_top();
    t0_ns = now_ns;
    static uint8_t buf[512];
    sdcard_short_wait_begin();
    for (uint32_t i = 0; i < 4; i++)
        CHECK(!sdcard_volume_read(SB_SECTOR + 100 * (i + 1), 1, buf));
    sdcard_short_wait_end();
    CHECK(t_ms() < 1500);
    CHECK(!expired);
    CHECK_EQ(given_up, 1);              // and the log says so
}
// A write the driver left open (an upload going on at the login) on a card slow to finish it: the
// short wait isn't the write's, which has the driver's usual time and is not taken for failed.
TEST(a_short_wait_does_not_cut_an_open_write) {
    plain_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    static uint8_t out[1024], in[512];
    memset(out, 0xa5, sizeof(out));
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, 2, out));
    CHECK(sd.multi);                    // open
    cfg.stop_busy_ms = 1500;
    pass_top();
    sdcard_short_wait_begin();
    CHECK(sdcard_volume_read(SB_SECTOR + 1001, 1, in));
    sdcard_short_wait_end();
    CHECK(!expired);
    CHECK(!sd.multi);
    CHECK(!memcmp(in, out, sizeof(in)));
    CHECK(sdcard_volume_sync());
    CHECK(sdcard_volume_write(SB_SECTOR + 1002, 2, out));
    CHECK(sdcard_volume_sync());
    CHECK_EQ(given_up, 0);
}
// ... and on one that never finishes it: no reset.
TEST(a_short_wait_after_a_write_that_never_ends) {
    plain_card();
    run(BY_BOOT);
    static uint8_t buf[1024];
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, 2, buf));
    cfg.stop_busy_ms = 3600 * 1000;
    pass_top();
    t0_ns = now_ns;
    sdcard_short_wait_begin();
    CHECK(!sdcard_volume_read(SB_SECTOR + 1001, 1, buf));
    sdcard_short_wait_end();
    trace("  held for %.1f ms\n", t_ms());
    CHECK(!expired);
}
TEST(a_short_wait_on_a_card_that_sends_no_data) { short_wait_on(READ_NO_TOKEN); }
TEST(a_short_wait_on_a_card_busy_for_good) { short_wait_on(READ_BUSY); }

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    if (argc != 2) {
        fprintf(stderr, "one case per run: %s <case>\n", argv[0]);
        return 2;
    }
    setup();
    RUN(a_good_card_mounts_in_milliseconds);
    RUN(an_encrypted_card_mounts_in_milliseconds);
    RUN(no_data_at_boot);
    RUN(no_data_at_the_retry_is_quiet_and_a_later_one_mounts);
    RUN(an_encrypted_card_is_known_again_once_it_answers);
    RUN(the_retries_of_a_failed_card_are_short);
    RUN(a_short_retry_mounts_a_plain_card);
    RUN(a_short_retry_mounts_an_encrypted_card);
    RUN(a_short_retry_does_not_cut_a_recovery);
    RUN(a_short_retry_gives_the_owners_step_the_whole_time);
    RUN(a_slow_card_mounts_within_ten_minutes);
    RUN(sd_mount_by_hand_has_the_whole_time);
    RUN(after_an_empty_socket_a_retry_has_the_whole_time);
    RUN(no_data_when_put_in);
    RUN(sector_0_of_a_plain_card);
    RUN(sector_0_of_an_encrypted_card);
    RUN(no_data_and_no_stop);
    RUN(busy_for_good_after_a_read);
    RUN(do_held_low_from_the_start);
    RUN(no_answer_at_all);
    RUN(everything_1900_ms_late);
    RUN(everything_300_ms_late_mounts);
    RUN(a_long_recovery_is_not_cut);
    RUN(a_long_recovery_with_stalls_is_not_cut);
    RUN(the_card_dies_in_the_owners_step);
    RUN(a_job_on_the_volume_of_a_failed_card_is_refused_in_time);
    RUN(a_raw_job_on_a_failed_card_begins_in_time);
    RUN(another_card_put_in_after_a_failed_one_mounts);
    RUN(a_recovery_that_meets_a_bad_block);
    RUN(a_short_wait_does_not_cut_an_open_write);
    RUN(a_short_wait_after_a_write_that_never_ends);
    RUN(a_short_wait_on_a_card_that_sends_no_data);
    RUN(a_short_wait_on_a_card_busy_for_good);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
