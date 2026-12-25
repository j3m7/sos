// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// A mounted card with one block that can't be read: the real log writer (src/core/logfile.c,
// logfile_fat.c) over the real file layer, lwext4 and the SD driver whole, on the card model
// (card_model.h). Each block that the log's passes read after a start is made unreadable in turn, and
// the board is started on it twice: no pass goes the watchdog's time without a feed, however the card
// fails, and the log says at most once that its files stopped. Writes to the card always work here;
// what follows a failed read in the same pass, and the rest of the main loop, has test_sd_mount.c.
//
// As in src/main.c, a pass begins with the feed and sd_wait_turn(). Stand-ins: sdcard.c between the
// driver and the file system (it has test_sd_mount.c), and the clock.

#include "fs_mem_ext4.c"        // the RAM disk, its image, the backend mounted over it

#include "card_model.h"
#include "core/log.h"
#include "core/logfile.h"
#include "core/logfile_fat.h"
#include "test.h"

#define BLOCK 4096u
#define PASS_MS 7000u                   // CARD_PASS_MS, src/files/sdcard.c
_Static_assert(CARD_SECTORS * 512u == IMAGE_BYTES, "the model's card is the image");

// --- the driver under the file system ------------------------------------------------------------

static spi_t spi = { .hw_inst = spi0, .sck_gpio = PINS_SD_SCK, .mosi_gpio = PINS_SD_MOSI,
                     .miso_gpio = PINS_SD_MISO, .baud_rate = 25000 * 1000 };
static sd_spi_if_t spi_if = { .spi = &spi, .ss_gpio = PINS_SD_CS };
static sd_card_t the_card = { .type = SD_IF_SPI, .spi_if_p = &spi_if };
static sd_card_t *const card = &the_card;
#pragma GCC diagnostic push             // as in sdcard.c: hw_config.h's isn't a prototype
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
size_t sd_get_num(void) { return 1; }
#pragma GCC diagnostic pop
sd_card_t *sd_get_by_num(size_t num) { return num == 0 ? &the_card : NULL; }

static bool by_driver;                  // else the RAM disk's own, for the setup
static bool tracing;
static uint8_t seen[IMAGE_BYTES / BLOCK];
static int (*ram_read)(struct ext4_blockdev *, void *, uint64_t, uint32_t);
static int (*ram_write)(struct ext4_blockdev *, const void *, uint64_t, uint32_t);

// The driver's error lines (my_debug.h), which sdcard.c puts into the log.
int error_message_printf(const char *func, int line, const char *fmt, ...) {
    (void)func; (void)line; (void)fmt;
    return 0;
}

uint32_t sd_wait_unfed_hook(void) { return wdog_unfed_ms(); }

static int card_bread(struct ext4_blockdev *bd, void *buf, uint64_t sector, uint32_t count) {
    if (tracing)
        for (uint64_t s = sector; s < sector + count; s++)
            seen[s * 512 / BLOCK] = 1;
    if (!by_driver)
        return ram_read(bd, buf, sector, count);
    return card->read_blocks(card, buf, (uint32_t)sector, count) == SD_BLOCK_DEVICE_ERROR_NONE
               ? EOK : EIO;
}
static int card_bwrite(struct ext4_blockdev *bd, const void *buf, uint64_t sector, uint32_t count) {
    if (!by_driver)
        return ram_write(bd, buf, sector, count);
    return card->write_blocks(card, buf, (uint32_t)sector, count) == SD_BLOCK_DEVICE_ERROR_NONE
               ? EOK : EIO;
}

// --- the log's hooks -----------------------------------------------------------------------------

static uint32_t generation;
static uint64_t h_now(void) { return time_us_64(); }
static bool h_irq(void) { return false; }
static uint32_t h_lock(void) { return 0; }
static void h_unlock(uint32_t s) { (void)s; }
static void h_write(const char *s, size_t n) { (void)s; (void)n; }
static void h_nop(void) {}
static const log_hooks_t log_h = { h_now, h_irq, h_lock, h_unlock, h_write, h_nop, h_nop, NULL };
static bool h_wall(int64_t *us) { *us = 1798000000000000 + (int64_t)time_us_64(); return true; }
static bool h_ready(void) { return true; }
static uint32_t h_generation(void) { return generation; }
static void h_boot(char *buf, size_t len) { snprintf(buf, len, "SOS test"); }
static void h_retry(void) {}
static const logfile_hooks_t file_h = {
    h_now, h_wall, h_ready, h_generation, logfile_fat_append, h_boot, h_retry,
    logfile_fat_rotate_file, logfile_fat_load_rotated, logfile_fat_save_rotated, NULL,
    logfile_fat_temporary,
};

// A start: nothing kept in memory, the card as it is, mounted from the image (a mount's own limit has
// test_sd_mount.c).
static void start_board(void) {
    bool was = by_driver;
    by_driver = false;
    fs_ext4_backend.unmount();
    mount_or_die();
    by_driver = was;
    generation++;
    log_init(&log_h);
    log_set_deferred(true);
    log_set_history_level(SOS_LOG_INFO);
    logfile_init(&file_h);
    logfile_set_level(SOS_LOG_INFO);
    logfile_set_rotation(7, 0);
}

static void passes(unsigned n) {
    for (unsigned i = 0; i < n; i++) {
        for (int idle = 0; idle < 10; idle++) {     // the loop sleeps 100 ms at most
            host_sleep_us(100000);
            wdog_feed();
        }
        sd_wait_turn(PASS_MS);
        if (i % 3 == 0)
            log_msg(SOS_LOG_AUTH | SOS_LOG_WARNING, "a line %u of a usual length for a file", i);
        logfile_poll();
        bool more = false;
        if (sd_wait_turn_failed() < 1000)       // sdcard_put_off()
            fs_ext4_backend.background(&more);
        fs_ext4_backend.call_done();
    }
}

static unsigned count_stopped(void) {
    unsigned n = 0;
    char line[LOG_LINE_MAX + 40];
    uint32_t cursor = 0;
    while (log_history_next(&cursor, line, sizeof(line), NULL))
        n += strstr(line, "log files stopped") != NULL;
    return n;
}

static void every_block(read_as_t as, uint32_t error_ms) {
    fs_mem_reset();
    fs_init(&fs_mem_backend);
    static struct ext4_blockdev_iface iface;
    iface = *rd.bd.bdif;
    ram_read = iface.bread;
    ram_write = iface.bwrite;
    iface.bread = card_bread;
    iface.bwrite = card_bwrite;
    rd.bd.bdif = &iface;
    disk = rd.image;
    CHECK(sd_init_driver());
    // Earlier starts' logs on it, and what the next one reads.
    for (int i = 0; i < 2; i++) {
        start_board();
        passes(40);
    }
    fs_sync_all();
    fs_ext4_backend.unmount();
    uint8_t *before = malloc(IMAGE_BYTES);
    memcpy(before, rd.image, IMAGE_BYTES);
    mounted_now = false;
    start_board();
    tracing = true;
    passes(10);
    tracing = false;

    unsigned blocks = 0, hit = 0;
    for (uint32_t b = 0; b < sizeof(seen); b++) {
        if (!seen[b])
            continue;
        blocks++;
        by_driver = false;
        fs_ext4_backend.unmount();
        memcpy(rd.image, before, IMAGE_BYTES);
        for (int start = 0; start < 2; start++) {
            memset(&cfg, 0, sizeof(cfg));
            card_power_on();
            memset(&spi_if.state, 0, sizeof(spi_if.state));     // the driver's, after a restart
            wdog_feed();
            sd_wait_turn(PASS_MS);
            card->state.m_Status |= STA_NOINIT;
            CHECK(!(card->init(card) & STA_NOINIT));
            start_board();
            cfg.read_as = as;
            cfg.error_ms = error_ms;
            cfg.n_bad = 1;
            cfg.bad[0] = b * (BLOCK / 512) + 3;
            by_driver = true;
            wdog_feed();
            expired = false;
            longest_unfed_ns = 0;
            unsigned bad_reads = sd.bad_reads;
            passes(10);
            by_driver = false;
            CHECK(!expired);
            CHECK(count_stopped() <= 1);
            hit += sd.bad_reads != bad_reads;
            trace("block %u, start %d: the longest pass %.0f ms\n", b, start,
                  ms_of(longest_unfed_ns));
            cfg.n_bad = 0;
        }
    }
    CHECK(blocks >= 8);
    CHECK(hit >= blocks);
    free(before);
    by_driver = false;
    fs_ext4_backend.unmount();
    started = false;                    // the image was cut off mid-way on purpose: no e2fsck of it
}

TEST(no_data) { every_block(READ_NO_TOKEN, 0); }
TEST(an_error_at_once) { every_block(READ_ERROR_TOKEN, 100); }
TEST(busy_for_good) { every_block(READ_BUSY, 0); }

int main(int argc, char **argv) {
    if (test_args(argc, argv))
        return 2;
    RUN(no_data);
    RUN(an_error_at_once);
    RUN(busy_for_good);
    if (test_unknown_names())
        return 2;
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
