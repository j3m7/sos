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

#include "core/core1_mpu.h"
#include "core/memguard.h"
#include "core/clocks.h"
#include "core/core1.h"
#include "core/core1_tick.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loophold.h"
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
#include "files/sdcard_shred.h"
#include "core/random.h"
#include "files/sdcrypt.h"
#include "fs/ext4_card.h"
#include "fs/ext4_format.h"
#include "fs/fs_ext4.h"
#include "fs/fs_vol.h"
#include "shell/progline.h"
#include "shell/shell.h"
#include "test.h"

#include "card_model.h"
uint64_t shell_now_us(void) { return time_us_64(); }

bool pins_claim(unsigned pin, const char *owner) { (void)pin; (void)owner; return true; }
void pins_release(unsigned pin) { (void)pin; }
const char *pins_owner(unsigned pin) { (void)pin; return NULL; }

bool flash_safe_execute_core_init(void) { return true; }
void multicore_reset_core1(void) {}
void core1_tick_off(void) {}
void core1_mpu_own(void) {}
void core1_mem_give(core1_mem_t *m) { (void)m; }
bool memguard_holds(void) { return true; }
void multicore_launch_core1_with_stack(void (*entry)(void), uint32_t *stack, size_t size) {
    (void)entry; (void)stack; (void)size;
}
static bool core1_answers;              // false: core 1 can't be had
bool multicore_lockout_ready(void) {
    if (!core1_answers)
        host_sleep_us(1000);            // core1_ready() waits for it by the clock
    return core1_answers;
}
uint64_t get_rand_64(void) { return 4; }
uint32_t get_rand_32(void) { return 4; }

// --- the heap ----------------------------------------------------------------------------------------

void *heap_alloc(heap_tag_t tag, size_t n) { (void)tag; return malloc(n); }
void *heap_alloc_in(heap_tag_t tag, heap_class_t cls, size_t n) { (void)tag; (void)cls; return malloc(n); }
static void *zallocs[8];                // the last ones: a card job is among them (format_start())
static size_t zalloc_size[8];
static unsigned n_zallocs;
static bool no_job_memory;              // no memory for a card job
void *heap_zalloc_in(heap_tag_t tag, heap_class_t cls, size_t n) {
    (void)tag; (void)cls;
    if (no_job_memory)
        return NULL;
    void *p = calloc(1, n);
    zalloc_size[n_zallocs % 8] = n;
    zallocs[n_zallocs++ % 8] = p;
    return p;
}
void *heap_alloc_reserved_in(heap_tag_t tag, heap_class_t cls, size_t n) { (void)tag; (void)cls; return malloc(n); }
void *heap_alloc_reserved(heap_tag_t tag, size_t n) { (void)tag; return malloc(n); }
void heap_release(heap_tag_t tag, void *p) {
    (void)tag;
    for (unsigned i = 0; i < 8; i++)
        if (zallocs[i] == p)
            zallocs[i] = NULL;
    free(p);
}
bool heap_pool_ready(heap_pool_t pool) { return pool == HEAP_POOL_SRAM || psram; }
heap_pool_t heap_pool_of(const void *p) {
    return in_test_psram(p, 1) ? HEAP_POOL_PSRAM : HEAP_POOL_SRAM;
}

// --- the board's key for cards, its settings and its health ------------------------------------------

static uint8_t board_card_key[CARDKEY_LEN] = "this board's key for its cards!";
bool cardkey_possible(void) { return true; }
const char *cardkey_ensure(void) { return NULL; }
bool cardkey_owner_ready(void) { return true; }
bool cardkey_owners_id(uint8_t out[CARDKEY_OWNERS_ID_LEN]) { memset(out, 7, CARDKEY_OWNERS_ID_LEN); return true; }
cardkey_result_t cardkey_load(uint8_t out[CARDKEY_LEN]) {
    memcpy(out, board_card_key, CARDKEY_LEN);
    return CARDKEY_OK;
}
static sos_config_t config;
#include "../settings_stub.h"
bool settings_has_owner_secret(void) { return true; }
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
static bool unmount_writes;             // as lwext4's does: an open group's commit, the journal's end
void fs_unmount(void) {
    static uint8_t out[512];
    if (fs_is_mounted && unmount_writes)
        sdcard_volume_write(SB_SECTOR + 50, 1, out);
    fs_is_mounted = false;
}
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
uint32_t fs_ext4_group_wait_ms(void) { return UINT32_MAX; }
fs_err_t fs_background(bool *more) { *more = false; return FS_OK; }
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
        cfg.read_as = READ_NO_TOKEN;
        cfg.bad[cfg.n_bad++] = SB_SECTOR + 100;
        for (unsigned i = 1; i <= 3; i++)
            owners_failed += !sdcard_volume_read(SB_SECTOR + 100 * i, 1, block);
    }
    return FS_OWNERS_OURS;
}
fs_err_t owners_unread(void) { return FS_OK; }
owners_adopt_result_t owners_adopt_lost(const fs_cred_t *who, const uint8_t *ours,
                                        const owners_user_t *users, unsigned n,
                                        owners_cron_off_fn cron_off, stage_say_fn say, void *arg,
                                        owners_adopt_report_t *rep) {
    (void)who; (void)ours; (void)users; (void)n; (void)cron_off; (void)say; (void)arg; (void)rep;
    return OWNERS_ADOPT_FAILED;
}
owners_adopt_result_t owners_adopt_lost_show(const fs_cred_t *who, const uint8_t *ours,
                                             stage_say_fn say, void *arg) {
    (void)who; (void)ours; (void)say; (void)arg;
    return OWNERS_ADOPT_FAILED;
}
uint32_t files_card(void) { return 0; }
bool files_card_changed(uint32_t card) { (void)card; return false; }
bool files_busy(void) { return false; }
int files_holders(void) { return 0; }
const fs_cred_t FS_SYSTEM;
// The format: the superblock fs_mount() looks for, over what the card held there.
static unsigned format_dies_after;      // so many writes, the card then silent (0: it lives)
static bool format_comes_back;          // but for writes in the middle of what lwext4 lets go of
static fs_err_t format_volume(void *work, size_t work_len, fs_why_t *why) {
    (void)work; (void)work_len;
    static uint8_t blocks[4096];
    for (unsigned i = 0; format_dies_after && i < format_dies_after + 66; i++) {
        cfg.silent = i >= format_dies_after;    // and lwext4 lets go of its 64 blocks all the same
        if (format_comes_back && i > format_dies_after && i < format_dies_after + 50)
            cfg.silent = false;
        CHECK_EQ(sdcard_volume_write(SB_SECTOR + 1000 + 8 * i, 8, blocks), !cfg.silent);
    }
    if (format_dies_after) {
        *why = (fs_why_t){ "the card failed a read or write", 5 };
        return FS_IO;
    }
    static uint8_t sb[512];
    memset(sb, 0, sizeof(sb));
    sb[SB_MAGIC_AT] = 0x53;
    sb[SB_MAGIC_AT + 1] = 0xef;
    return sdcard_volume_write(SB_SECTOR, 1, sb) ? FS_OK : FS_IO;
}
const fs_backend_t fs_ext4_backend = { .no_card = { "no card", 19 }, .format = format_volume };
size_t fs_heap_growth(size_t pool_taken) { (void)pool_taken; return 0; }
fs_ext4_mount_info_t fs_ext4_mount_info(void) { return (fs_ext4_mount_info_t){ 0 }; }
fs_time_t fs_now(void) { return fs_time_s(0); }
fs_card_t fs_card_id(void) { return fs_is_mounted ? 1 : 0; }
const char *fs_strerror(fs_err_t e) { (void)e; return "an error"; }
const fs_cred_t *files_cred_own(uint16_t uid) { (void)uid; return &FS_SYSTEM; }
const char *clocks_mhz(char *out, size_t cap, uint32_t khz) {
    snprintf(out, cap, "%u.%u MHz", (unsigned)(khz / 1000), (unsigned)(khz % 1000 / 100));
    return out;
}

uint32_t clocks_divided(uint32_t source_khz, unsigned divider) { return source_khz / divider; }
unsigned clocks_spi_divider(uint32_t source_khz, uint32_t want_khz) {
    return (source_khz + want_khz - 1) / want_khz;
}

// --- the shell and the log ---------------------------------------------------------------------------

static char shown[4096];               // what was printed since a test emptied it
void shell_printf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    char line[512];
    vsnprintf(line, sizeof(line), fmt, ap);
    trace("    shell| %s", line);
    va_end(ap);
    size_t n = strlen(shown);
    snprintf(shown + n, sizeof(shown) - n, "%s", line);
}
static char told[1024];                 // the messages
void shell_eprintf(shell_t *sh, const char *fmt, ...) {
    (void)sh;
    va_list ap;
    va_start(ap, fmt);
    char line[512];
    vsnprintf(line, sizeof(line), fmt, ap);
    trace("    shell| %s", line);
    va_end(ap);
    size_t n = strlen(told);
    snprintf(told + n, sizeof(told) - n, "%s", line);
}
void shell_write(shell_t *sh, const char *buf, size_t len) { (void)sh; (void)buf; (void)len; }
static void (*while_asked)(void);       // what happens while the question waits
static bool say_no, session_ends;
static bool dies_asked;                 // the card stops answering while the question waits
void shell_ask(shell_t *sh, const char *prompt, bool secret, shell_answer_fn answer, void *arg) {
    (void)prompt; (void)secret;
    char yes[] = "yes", no[] = "no";    // `sd format`'s question, and card_job_ask()'s
    if (dies_asked)
        cfg.silent = true;
    if (while_asked)
        while_asked();
    answer(sh, session_ends ? NULL : say_no ? no : yes, arg);
}
const void *shell_job_owner(shell_t *sh) { return sh; }
static unsigned line_failed;
void shell_job_failed(shell_t *sh) { (void)sh; line_failed++; }
bool shell_question_taken(shell_t *sh, const char *cmd, const shell_answer_fn *fns, unsigned n) {
    (void)sh; (void)cmd; (void)fns; (void)n;
    return false;
}
void shell_log_change(const shell_t *sh, const char *fmt, ...) { (void)sh; (void)fmt; }
static shell_job_fn job_step;           // the shell's job, for the test to run
void shell_run_job(shell_t *sh, shell_job_fn step, void *arg) { (void)sh; (void)arg; job_step = step; }
void progline_clear(progline_t *p, shell_t *sh) { (void)p; (void)sh; }
fs_err_t stage_make_layout(const fs_cred_t *who, char *where, size_t cap) {
    (void)who; (void)where; (void)cap;
    return FS_OK;
}
fs_err_t owners_write(const uint8_t id[OWNERS_ID_LEN]) { (void)id; return FS_OK; }
void progline_start(progline_t *p, shell_t *sh, bool want) { (void)p; (void)sh; (void)want; }
void shell_job_wait_event(shell_t *sh, uint32_t classes, uint64_t until_us) { (void)sh; (void)classes; (void)until_us; }
bool shell_refused_on_trial(shell_t *sh, const char *what) { (void)sh; (void)what; return false; }
void shell_refuse_root(shell_t *sh, const char *what) { (void)sh; (void)what; }
bool shell_require_root(shell_t *sh) { (void)sh; return true; }
bool shell_change_failed(shell_t *sh, const char *why) { (void)sh; return why != NULL; }
static unsigned given_up;               // log lines that say so
static unsigned read_lines, more_lines, kept_lines;     // and of reads that failed
static unsigned write_lines;            // of writes that failed, one by one
static char held_line[512];             // and the one for the rest
void log_vmsg(int priority, const char *fmt, va_list ap) {
    (void)priority;
    char line[512];
    vsnprintf(line, sizeof(line), fmt, ap);
    trace("    t=%9.1f ms  log: %s\n", t_ms(), line);
    given_up += strstr(line, "not waited for") != NULL;
    read_lines += strstr(line, "sd: reading ") != NULL;
    more_lines += strstr(line, "more reads fail") != NULL;
    kept_lines += strstr(line, "kept mounted") != NULL;
    write_lines += strstr(line, "sd: writing ") != NULL;
    if (strstr(line, "more write"))
        snprintf(held_line, sizeof(held_line), "%s", line);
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
    bool excused;                       // the call's time doesn't count as holding the main loop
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
    loophold_begin(&sos_loophold, 0);
    if (by == BY_BOOT)
        result.mounted = sdcard_mount(NULL);
    else if (by == BY_RETRY)
        result.mounted = sdcard_mount_retry();
    else {
        sdcard_poll();
        result.mounted = sdcard_mounted();
    }
    result.call_ms = t_ms();
    result.excused = sos_loophold.expected && !sos_loophold.fault;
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
    CHECK(result.excused);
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
    // (60 ms on top: after each of six reads the driver waits until the card is quiet, 10 ms.)
    CHECK(held < 30 * 2060 + 3 * 5000);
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

// A card that didn't answer, taken out of a socket with card detect: the retry says there is none, and is
// done with the slow one (cron_port_mount() asks both).
TEST(a_slow_card_taken_out_is_no_card) {
    bad_card(READ_NO_TOKEN);
    run(BY_DETECT);
    CHECK(!result.mounted && sdcard_last_mount_slow());
    detect_level = true;
    pass_top();
    sdcard_poll();
    host_sleep_us(60000);
    pass_top();
    sdcard_poll();
    CHECK(!sdcard_mount_retry());
    CHECK(sdcard_last_mount_no_card() && !sdcard_last_mount_slow());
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
    CHECK(result.mounted && !result.excused);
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
// A buffer in PSRAM (SFTP's file data, ext4's cache blocks) never reaches the card's DMA: writes and
// reads of it go through SRAM, whatever their length and wherever in PSRAM they begin.
static void psram_goes_through_sram(void) {
    enum { MAX = 65 };                          // over the SRAM buffers' size, and not a multiple
    static uint8_t pool[(MAX + 2) * 512], want[MAX * 512];
    static const uint32_t counts[] = { 1, 2, 3, 4, 5, 7, 8, 9, MAX };
    static const size_t offs[] = { 0, 4, 333 };
    psram = pool;
    psram_len = sizeof(pool);
    run(BY_BOOT);
    CHECK(result.mounted);
    uint8_t fill = 1;
    for (unsigned c = 0; c < sizeof(counts) / sizeof(counts[0]); c++)
        for (unsigned o = 0; o < sizeof(offs) / sizeof(offs[0]); o++) {
            size_t len = counts[c] * 512u;
            for (size_t i = 0; i < len; i++)
                want[i] = (uint8_t)(i * 7 + i / 512 + fill);
            fill++;
            memset(pool, 0, sizeof(pool));
            memcpy(pool + offs[o], want, len);
            CHECK(sdcard_volume_write(SB_SECTOR + 1000, counts[c], pool + offs[o]));
            CHECK(sdcard_volume_sync());
            CHECK(!memcmp(pool + offs[o], want, len));      // only read
            memset(pool, 0, sizeof(pool));
            CHECK(sdcard_volume_read(SB_SECTOR + 1000, counts[c], pool + offs[o]));
            CHECK(!memcmp(pool + offs[o], want, len));
        }                                       // (main() checks the transfers' addresses)
}
TEST(psram_goes_through_sram_on_a_plain_card) { plain_card(); psram_goes_through_sram(); }
TEST(psram_goes_through_sram_on_an_encrypted_card) { encrypted_card(); psram_goes_through_sram(); }

// The layer's memory has the board's write buffer: 4 sectors, on the Plus 2 W 8 (tests/CMakeLists.txt).
TEST(an_encrypted_cards_buffer_has_the_boards_size) {
    encrypted_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    unsigned found = 0;
    for (unsigned i = 0; i < 8; i++)
        found += zallocs[i] && zalloc_size[i] == sizeof(sdcrypt_t) + TEST_CRYPT_SECTORS * 512u;
    CHECK_EQ(found, 1);
}
// A write to an encrypted card is one write command whatever its length, though it's encrypted a
// chunk at a time: no single sector is left over for the end.
TEST(an_encrypted_write_of_any_length_is_one_command) {
    static uint8_t out[33 * 512], in[33 * 512];
    encrypted_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    for (uint32_t n = 1; n <= 33; n++) {
        for (size_t i = 0; i < n * 512u; i++)
            out[i] = (uint8_t)(i * 3 + i / 512 + n);
        unsigned before = sd.writes;
        CHECK(sdcard_volume_write(SB_SECTOR + 1000, n, out));
        CHECK_EQ(sd.writes - before, 1);
        CHECK(sdcard_volume_sync());
        CHECK(sdcard_volume_read(SB_SECTOR + 1000, n, in));
        CHECK(!memcmp(in, out, n * 512u));
    }
}
// And a long one goes on with the command of the one before it.
TEST(a_long_encrypted_write_is_one_command) {
    enum { SECTORS = 64 };
    static uint8_t out[SECTORS * 512], in[SECTORS * 512];
    encrypted_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    for (size_t i = 0; i < sizeof(out); i++)
        out[i] = (uint8_t)(i * 5 + i / 512);
    unsigned before = sd.writes;
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, SECTORS / 2, out));
    CHECK(sdcard_volume_write(SB_SECTOR + 1000 + SECTORS / 2, SECTORS / 2, out + sizeof(out) / 2));
    CHECK_EQ(sd.writes - before, 1);
    CHECK(sdcard_volume_sync());
    CHECK(sdcard_volume_read(SB_SECTOR + 1000, SECTORS, in));
    CHECK(!memcmp(in, out, sizeof(in)));
}

// Constants, in flash on the board: a block of zeros at the end of an archive, or in a hole.
TEST(a_constant_goes_through_sram_on_a_plain_card) {
    static const uint8_t zeros[1024], text[512] = "not all zeros";
    static uint8_t in[1536];
    plain_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    memset(in, 0xa5, sizeof(in));
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, 3, in));
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, 2, zeros));
    CHECK(sdcard_volume_write(SB_SECTOR + 1002, 1, text));
    CHECK(sdcard_volume_sync());
    CHECK(sdcard_volume_read(SB_SECTOR + 1000, 3, in));
    CHECK(!memcmp(in, zeros, 1024));
    CHECK(!memcmp(in + 1024, text, 512));
}
TEST(a_short_wait_on_a_card_that_sends_no_data) { short_wait_on(READ_NO_TOKEN); }
TEST(a_short_wait_on_a_card_busy_for_good) { short_wait_on(READ_BUSY); }

// --- a card that is mounted: one pass of the main loop -----------------------------------------------

static void loop_pass(void) {           // src/main.c, the top of each pass
    pass_top();
    sdcard_pass_begin();
}
static void mounted_card(void) {
    plain_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    loop_pass();
}
static uint8_t io[8 * 512];

// Many reads in one pass, each of a block that can't be read, after `work_ms` of other work.
static void pass_of_bad_reads(read_as_t as, uint32_t work_ms) {
    mounted_card();
    cfg.read_as = as;
    cfg.all_bad = true;
    host_sleep_us(work_ms * 1000ull);
    for (uint32_t i = 0; i < 30; i++)
        CHECK(!sdcard_volume_read(SB_SECTOR + 800 + 8 * i, 8, io));
    trace("  the pass: %.1f ms\n", ms_of(longest_unfed_ns));
    CHECK(!expired);
    CHECK(sdcard_put_off());            // the log files and the background wait for the next pass
    loop_pass();
    CHECK(!sdcard_put_off());
}
TEST(a_pass_of_reads_without_data) { pass_of_bad_reads(READ_NO_TOKEN, 0); }
TEST(a_pass_of_reads_without_data_late_in_the_pass) { pass_of_bad_reads(READ_NO_TOKEN, 5000); }
TEST(a_pass_on_a_card_busy_for_good) { pass_of_bad_reads(READ_BUSY, 0); }

// Not one read of a pass is cut before a card had its usual time: three tries of 2 s.
TEST(the_first_bad_read_of_a_pass_has_all_its_tries) {
    mounted_card();
    cfg.read_as = READ_NO_TOKEN;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 800;
    unsigned before = sd.reads;
    t0_ns = now_ns;
    CHECK(!sdcard_volume_read(SB_SECTOR + 800, 8, io));
    CHECK_EQ(sd.reads - before, 3);
    CHECK(t_ms() > 5900 && t_ms() < 6100);
    // What works, works in the rest of that pass: a read, and a write slow to finish.
    CHECK(sdcard_volume_read(SB_SECTOR + 900, 8, io));
    cfg.stop_busy_ms = 400;
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, 2, io));
    CHECK(sdcard_volume_sync());
    CHECK(!expired);
}

// A card's failed read and failed sync count as holding the main loop, also in work that may take long.
TEST(what_fails_is_not_excused) {
    mounted_card();
    loophold_begin(&sos_loophold, 0);
    CHECK(sdcard_volume_read(SB_SECTOR + 900, 8, io) && sdcard_volume_write(SB_SECTOR + 1000, 2, io));
    CHECK(sdcard_volume_sync());
    CHECK(!sos_loophold.fault);
    cfg.read_as = READ_NO_TOKEN;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 800;
    CHECK(!sdcard_volume_read(SB_SECTOR + 800, 8, io));
    CHECK(sos_loophold.fault);
    loop_pass();
    loophold_begin(&sos_loophold, 0);
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, 2, io));
    cfg.stop_busy_ms = 60000;
    CHECK(!sdcard_volume_sync());
    CHECK(sos_loophold.fault);
}

// The log's line on a held main loop says how much of it was the card: its reads, writes and syncs, one
// that fails above 25 MHz with what the card is asked after it, and not core 1's.
TEST(the_cards_time_is_in_the_held_line) {
    char line[LOOPHOLD_LINE];
    mounted_card();
    loop_pass();
    loophold_begin(&sos_loophold, (uint32_t)time_us_64());
    cfg.slow_ms = 300;
    CHECK(sdcard_volume_read(SB_SECTOR + 800, 8, io));
    cfg.slow_ms = 0;
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, 2, io));
    cfg.stop_busy_ms = 1900;
    CHECK(sdcard_volume_sync());
    CHECK(sos_loophold.part_card.calls >= 3);
    CHECK(sos_loophold.part_card.max_us >= 1900000 && sos_loophold.part_card.max_us < 2000000);
    CHECK(sos_loophold.part_card.us >= sos_loophold.part_card.max_us + 300000);
    CHECK(loophold_end(&sos_loophold, (uint32_t)time_us_64()));
    CHECK(loophold_line(&sos_loophold, 0, line));
    CHECK(strstr(line, "; card: ") && strstr(line, "longest 1.9 s"));

    loop_pass();                        // a sync that fails
    loophold_begin(&sos_loophold, (uint32_t)time_us_64());
    cfg.stop_busy_ms = 0;
    CHECK(sdcard_volume_write(SB_SECTOR + 1000, 2, io));
    cfg.stop_busy_ms = 60000;
    spi_set_baudrate(NULL, 37500000);
    uint32_t before = sos_loophold.part_card.us;
    t0_ns = now_ns;
    CHECK(!sdcard_volume_sync());
    CHECK(sos_loophold.part_card.us - before + 1 >= (now_ns - t0_ns) / 1000);     // all of it, to the microsecond

    loophold_begin(&sos_loophold, (uint32_t)time_us_64());
    host_core = 1;
    sdcard_volume_read(SB_SECTOR + 800, 8, io);
    host_core = 0;
    CHECK_EQ(sos_loophold.part_card.calls, 0);
}

// A command that holds one pass and feeds the watchdog itself: a bad place, however often it is met,
// doesn't cost the good ones their time.
TEST(a_long_command_keeps_its_time) {
    mounted_card();
    cfg.read_as = READ_NO_TOKEN;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 800;
    for (int i = 0; i < 8; i++) {
        CHECK(!sdcard_volume_read(SB_SECTOR + 800, 8, io));
        CHECK(sdcard_volume_read(SB_SECTOR + 900, 8, io));
        cfg.stop_busy_ms = 400;
        CHECK(sdcard_volume_write(SB_SECTOR + 1000, 2, io));
        CHECK(sdcard_volume_sync());
        wdog_feed();
    }
    CHECK(!expired);
}
// Core 1 isn't under the watchdog: a card job's reads have all their tries, however many fail.
TEST(core_1_has_no_limit) {
    mounted_card();
    cfg.read_as = READ_NO_TOKEN;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 800;
    host_core = 1;
    for (int i = 0; i < 3; i++) {
        t0_ns = now_ns;
        CHECK(!sdcard_volume_read(SB_SECTOR + 800, 8, io));
        CHECK(t_ms() > 5900);
    }
    host_core = 0;
    wdog_feed();
    CHECK(!sdcard_put_off());
}
// Nor does a card that stalls now and then, and works at the next try, use up a long command's time.
TEST(a_long_command_on_a_card_that_stalls) {
    mounted_card();
    cfg.stall_every = 6;
    cfg.stall_ms = 2500;
    for (uint32_t i = 0; i < 80; i++) {
        CHECK(sdcard_volume_read(SB_SECTOR + 800 + 8 * i, 8, io));
        wdog_feed();
    }
    CHECK(!expired);
}

// A card that says that it can't read a sector isn't waited for.
TEST(a_card_that_says_so_is_not_waited_for) {
    mounted_card();
    cfg.read_as = READ_ERROR_TOKEN;
    cfg.error_ms = 90;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 802;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 1000;
    unsigned before = sd.reads;
    t0_ns = now_ns;
    CHECK(!sdcard_volume_read(SB_SECTOR + 800, 8, io));
    CHECK(!sdcard_volume_read(SB_SECTOR + 1000, 1, io));
    CHECK_EQ(sd.reads - before, 2 * 3);
    CHECK(t_ms() < 800);
    CHECK(!sdcard_put_off());
    sdcard_poll();
    CHECK(sdcard_mounted());
    CHECK_EQ(kept_lines, 0);            // it answered: nobody asks whether it is still there
}
// One that takes a second to say it, for many sectors in one pass, has the pass's limit.
TEST(a_card_slow_to_say_so) {
    mounted_card();
    cfg.read_as = READ_ERROR_TOKEN;
    cfg.error_ms = 1000;
    cfg.all_bad = true;
    for (uint32_t i = 0; i < 30; i++)
        CHECK(!sdcard_volume_read(SB_SECTOR + 800 + 8 * i, 8, io));
    CHECK(!expired);
}

// A slow card that works is never given up: neither its reads nor its writes, however late in the
// pass.
TEST(a_slow_card_is_not_cut) {
    mounted_card();
    cfg.slow_ms = 300;
    for (uint32_t i = 0; i < 8; i++)
        CHECK(sdcard_volume_read(SB_SECTOR + 800 + 8 * i, 8, io));
    cfg.slow_ms = 0;
    loop_pass();
    cfg.stop_busy_ms = 1900;
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(sdcard_volume_write(SB_SECTOR + 800, 2, io));
        CHECK(sdcard_volume_sync());
    }
    CHECK(!sdcard_put_off());
    loop_pass();
    cfg.stop_busy_ms = 400;
    host_sleep_us(6800 * 1000);
    CHECK(sdcard_volume_write(SB_SECTOR + 800, 2, io));
    CHECK(sdcard_volume_sync());
    CHECK(!expired);
}

// The log says each place once, eight at most, and again after the next mount.
TEST(a_bad_place_is_logged_once) {
    mounted_card();
    cfg.read_as = READ_NO_TOKEN;
    cfg.all_bad = true;
    for (int i = 0; i < 5; i++) {
        loop_pass();
        CHECK(!sdcard_volume_read(SB_SECTOR + 800, 8, io));
        sdcard_poll();
    }
    CHECK(sdcard_mounted());
    CHECK_EQ(read_lines, 1);
    CHECK_EQ(kept_lines, 1);
    for (uint32_t i = 0; i < 12; i++) {
        loop_pass();
        CHECK(!sdcard_volume_read(SB_SECTOR + 800 + 8 * i, 8, io));
    }
    CHECK_EQ(read_lines, 8);
    CHECK_EQ(more_lines, 1);
    sdcard_count_mount();
    loop_pass();
    CHECK(!sdcard_volume_read(SB_SECTOR + 800, 8, io));
    CHECK_EQ(read_lines, 9);
}

// --- sd format -----------------------------------------------------------------------------------

// Refused at its last check, core 1 not to be had, the card is what it was: not a write.
static void format_refused(bool encrypted) {
    if (encrypted)
        encrypted_card();
    else
        plain_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    uint8_t *before = malloc((size_t)CARD_SECTORS * 512);
    memcpy(before, disk, (size_t)CARD_SECTORS * 512);
    unsigned writes = sd.writes;
    static const shell_io_t io_console = {.name = "console", .console = true};
    static shell_t sh = {.io = &io_console};
    char args[] = "format";
    core1_answers = false;
    loop_pass();
    sdcard_command(&sh, args);
    CHECK(strstr(told, "not formatted: core 1 didn't start") != NULL);
    CHECK_EQ(sd.writes, writes);
    CHECK(!memcmp(before, disk, (size_t)CARD_SECTORS * 512));
    free(before);
    CHECK(!expired);
    run(BY_RETRY);                      // and the next retry mounts it again
    CHECK(result.mounted);
}
TEST(a_refused_format_leaves_a_plain_card) { format_refused(false); }
TEST(a_refused_format_leaves_an_encrypted_card) { format_refused(true); }

// --- shred (src/files/sdcard_shred.c) -------------------------------------------------------------------

static unsigned rng = 1;
bool random_bytes(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    while (len--)
        *out++ = (uint8_t)((rng = rng * 1103515245u + 12345u) >> 16);
    return true;
}
static void quiet(const char *text) { (void)text; }

// Every sector but the encrypted card's own holds something to find.
static void fill(void) {
    for (uint32_t s = 0; s < CARD_SECTORS; s++)
        if (s != 0 && s != SDCRYPT_BACKUP && s != SDCRYPT_OFFSET && s != SDCRYPT_OFFSET + SB_SECTOR && s != SB_SECTOR)
            memcpy(disk + (size_t)s * 512 + 100, "a secret", 8);
}
static unsigned secrets(void) {
    unsigned n = 0;
    for (uint32_t s = 0; s < CARD_SECTORS; s++)
        n += !memcmp(disk + (size_t)s * 512 + 100, "a secret", 8);
    return n;
}
static bool is_empty(uint32_t s) {
    for (unsigned i = 0; i < 512; i++)
        if (disk[(size_t)s * 512 + i] != 0 && disk[(size_t)s * 512 + i] != 0xff)
            return false;
    return true;
}

// `sd format <words>` on a card in use, answered 'yes': its job, which core 1 has yet to run.
// NULL: refused before core 1 had it.
static const shell_io_t format_io = {.name = "console", .console = true};
static shell_t format_sh = {.io = &format_io};
static card_job_t *format_start(const char *words) {
    run(BY_BOOT);
    CHECK(result.mounted);
    char args[64];
    snprintf(args, sizeof(args), "format %s", words);
    core1_answers = true;
    n_zallocs = 0;
    job_step = NULL;
    told[0] = '\0';
    loop_pass();
    sdcard_command(&format_sh, args);
    if (!job_step)
        return NULL;
    card_job_t *job = NULL;
    for (unsigned i = 0; i < n_zallocs && i < 8 && !job; i++)
        if (zallocs[i] && &((card_job_t *)zallocs[i])->ops->kind == core1_kind())
            job = zallocs[i];
    CHECK(job != NULL);
    return job;
}
static void format_on_core_1(card_job_t *job) {
    host_core = 1;
    card_job_task(job);
    host_core = 0;
    core1_task.state = CORE1_DONE;
}
// The same, its job run to the end. False: refused before core 1 had it.
static bool format_run_on(const char *words) {
    card_job_t *job = format_start(words);
    if (!job)
        return false;
    format_on_core_1(job);
    loop_pass();
    CHECK(!job_step(&format_sh, NULL, false));
    CHECK(!expired);
    return true;
}

static void format_with_erase(const char *words, bool encrypted) {
    fill();
    CHECK(format_run_on(words));
    CHECK(!strstr(told, "not formatted"));
    CHECK_EQ(secrets(), 0);
    CHECK_EQ(sd.erases, CARD_SECTORS / 8192);
    CHECK(sdcard_mounted());
    CHECK_EQ(is_empty(SDCRYPT_BACKUP), !encrypted);
    CHECK_EQ(!memcmp(disk, disk + (size_t)SDCRYPT_BACKUP * 512, 512), encrypted);
    CHECK_EQ(disk[510] == 0x55 && disk[511] == 0xaa, !encrypted);
    run(BY_BOOT);                       // and after a restart, with the key from its header
    CHECK(result.mounted);
}
TEST(a_format_with_erase_leaves_nothing_on_a_plain_card) {
    plain_card();
    format_with_erase("plain erase", false);
}
TEST(a_format_with_erase_leaves_nothing_on_an_encrypted_card) {
    encrypted_card();
    format_with_erase("erase", true);
}

TEST(a_format_without_erase_leaves_old_data) {
    plain_card();
    fill();
    CHECK(format_run_on("plain"));
    CHECK(sdcard_mounted());
    CHECK_EQ(sd.erases, 0);
    CHECK(secrets() > 1000);
}

// An erase that leaves every so many sectors (1: that does nothing): said, and no volume made.
static void format_after_a_bad_erase(unsigned keeps) {
    plain_card();
    fill();
    cfg.erase_keeps = keeps;
    CHECK(format_run_on("plain erase"));
    CHECK(strstr(told, "not formatted: sector ") && strstr(told, "isn't empty after the erase"));
    CHECK(!sdcard_mounted());
    CHECK(secrets() > 1000);
}
TEST(a_format_is_refused_when_the_erase_did_nothing) { format_after_a_bad_erase(1); }
TEST(a_format_is_refused_when_the_erase_left_data) { format_after_a_bad_erase(3); }

// The other ways it ends before the format: each said for what it is, and no volume made.
static void format_stops(const char *words, const char *said) {
    CHECK(format_run_on(words));
    CHECK(strstr(told, said) != NULL);
    if (!strstr(told, said))
        printf("told: %s\n", told);
    CHECK(!sdcard_mounted());
}
// A card that stops answering part way: the format says where, and `sd` still does, with the card
// unmounted and after a mount that finds it as silent, and after one that works.
static bool sd_info_says(const char *text) {
    static const shell_io_t io_console = {.name = "console", .console = true};
    static shell_t sh = {.io = &io_console};
    char args[] = "info";
    shown[0] = '\0';
    loop_pass();
    sdcard_command(&sh, args);
    if (!strstr(shown, text))
        printf("shown: %s\nnot in it: %s\n", shown, text);
    return strstr(shown, text) != NULL;
}
TEST(a_format_says_where_the_card_stopped) {
    plain_card();
    format_dies_after = 100;
    char where[96];
    snprintf(where, sizeof(where), "the card didn't answer at sector %u, ", SB_SECTOR + 1000 + 800);
    format_stops("plain", where);
    CHECK_EQ(write_lines, SDFAIL_WRITES_SAID);
    CHECK(strstr(held_line, "sd: 62 more writes failed, in sectors ") != NULL);
    snprintf(where, sizeof(where), "failed: writing 8 sectors at %u: the card didn't answer (128)\n",
             SB_SECTOR + 1000 + 800);
    CHECK(sd_info_says("unmounted by hand"));
    CHECK(sd_info_says(where));
    CHECK(sd_info_says("the first of 66 failures"));
    CHECK(sd_info_says(", in sd format, at 25.0 MHz"));
    CHECK(sd_info_says("since boot 66 failed"));
    static const shell_io_t io_console = {.name = "console", .console = true};
    static shell_t sh = {.io = &io_console};
    char args[] = "mount";
    loop_pass();
    sdcard_command(&sh, args);
    CHECK(!sdcard_mounted());
    CHECK(sd_info_says(where));
    plain_card();                       // its power cut and back
    cfg.silent = false;
    run(BY_BOOT);
    CHECK(result.mounted);
    CHECK(sd_info_says(where));
}
// What fails in a card job is something new, though the job only reads (`sd scan`): not counted to a
// write that failed before it.
TEST(a_job_has_its_own_first_failure) {
    mounted_card();
    cfg.silent = true;
    CHECK(!sdcard_volume_write(SB_SECTOR + 2000, 8, io));
    loop_pass();
    sdcard_poll();
    CHECK(!sdcard_mounted());
    cfg.silent = false;
    card_power_on();
    static const core1_kind_t kind;
    uint64_t sectors;
    char why[96];
    CHECK(sdcard_hold_begin(SDCARD_HOLD_RAW, "sd scan", &kind, &sectors, why, sizeof(why)));
    cfg.read_as = READ_NO_TOKEN;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 800;
    loop_pass();
    CHECK(!sdcard_hold_read_raw(SB_SECTOR + 800, 1, io));
    sdcard_counters_t c;
    sdcard_counters(&c);
    CHECK_EQ(c.failed.op, SDFAIL_READ);
    CHECK_EQ(c.failed.sector, SB_SECTOR + 800);
    CHECK(c.failed.who && !strcmp(c.failed.who, "sd scan"));
    sdcard_hold_end();
}
// --- a job that asks first (card_job_ask()) ------------------------------------------------------

static void ask_run(card_job_t *j) { (void)j; }
static const card_job_ops_t ask_ops = {.kind = CARD_JOB_KIND("sd try"), .name = "sd try",
                                       .mode = SDCARD_HOLD_VOLUME, .run = ask_run};
static unsigned prepares;
static card_job_t *ask_prepare(shell_t *sh, const void *how) {
    prepares++;
    CHECK_EQ(*(const uint32_t *)how, 0x12345678);
    return card_job_begin(sh, &ask_ops, 16);
}
static bool taken_while_asked;
static void take_and_give(void) {               // another command, on another shell
    static const core1_kind_t kind;
    uint64_t sectors;
    char why[96];
    taken_while_asked = sdcard_hold_begin(SDCARD_HOLD_RAW, "sd scan", &kind, &sectors, why, sizeof(why));
    if (taken_while_asked)
        sdcard_hold_end();
}
static void swap_the_card(void) {
    card_cid[9]++;
    card_power_on();
}
static void mount_the_card(void) {              // `sd mount`: a job leaves the card unmounted
    char args[] = "mount";
    sdcard_command(&format_sh, args);
    CHECK(sdcard_mounted());
}

static void ask_first(void (*meanwhile)(void), bool no) {
    static const card_job_ask_t ask = {.prepare = ask_prepare, .question = "Try? Type 'yes': ",
                                       .going = "trying", .not = "not tried"};
    const uint32_t how = 0x12345678;
    plain_card();
    core1_answers = true;
    prepares = 0;
    job_step = NULL;
    told[0] = shown[0] = '\0';
    line_failed = 0;
    while_asked = meanwhile;
    say_no = no;
    card_job_t *j = ask_prepare(&format_sh, &how);
    CHECK(j != NULL);
    card_job_ask(&format_sh, j, &ask, &how, sizeof(how));
    while_asked = NULL;
    say_no = false;
}
TEST(a_question_leaves_the_card_to_others) {
    ask_first(take_and_give, false);
    CHECK(taken_while_asked);
    CHECK_EQ(prepares, 2);
    CHECK(job_step != NULL && strstr(shown, "trying") != NULL);
    CHECK_EQ(line_failed, 0);
}
TEST(a_question_answered_no_starts_nothing) {
    ask_first(NULL, true);
    CHECK_EQ(prepares, 1);
    CHECK(job_step == NULL && strstr(told, "not tried") != NULL);
    CHECK_EQ(line_failed, 1);
    take_and_give();
    CHECK(taken_while_asked);
}
TEST(a_question_whose_session_ends) {
    session_ends = true;                        // Ctrl-C as well
    ask_first(NULL, false);
    session_ends = false;
    CHECK(job_step == NULL && strstr(told, "not tried") != NULL);
    CHECK_EQ(line_failed, 1);
    take_and_give();
    CHECK(taken_while_asked);
}
TEST(a_question_is_for_the_card_it_was_asked_about) {
    ask_first(swap_the_card, false);
    CHECK(job_step == NULL);
    CHECK(strstr(told, "sd try: not started: the card has changed since the question: ask again") != NULL);
    take_and_give();                            // the hold was given back
    CHECK(taken_while_asked);
}
static void mount_and_unmount(void) {
    mount_the_card();
    CHECK(sdcard_unmount_by_hand("sd unmount"));
    CHECK(!sdcard_mounted());
}
static void end_the_job(void) {                 // core 1 is done with it
    core1_task.state = CORE1_DONE;
    CHECK(job_step != NULL && !job_step(&format_sh, NULL, false));
    job_step = NULL;
}
static void run_a_job(void) {                   // to its end, as a format of another shell's
    const uint32_t how = 0x12345678;
    card_job_t *j = ask_prepare(&format_sh, &how);
    CHECK(j != NULL);
    card_job_run(&format_sh, j);
    end_the_job();
}
TEST(a_question_is_too_old_for_the_same_card) {
    static void (*const since[])(void) = {mount_and_unmount, run_a_job};
    for (int i = 0; i < 2; i++) {
        ask_first(since[i], false);
        CHECK(job_step == NULL);
        CHECK(strstr(told, "sd try: not started: the card has changed since the question: ask again") != NULL);
        take_and_give();
        CHECK(taken_while_asked);
        ask_first(NULL, false);                 // asked again
        end_the_job();
    }
}
TEST(a_question_about_a_card_mounted_since) {
    ask_first(mount_the_card, false);
    CHECK(job_step == NULL && strstr(told, "mounted") != NULL);
    CHECK(sdcard_mounted());
}

// A locked card changed for a good one without `sd unmount`, on a board without card detect: `sd
// mount` starts the card again, and the refusal before it says so.
TEST(sd_mount_looks_at_a_refused_card_again) {
    encrypted_card();
    board_card_key[0] ^= 1;
    card_power_on();
    told[0] = '\0';
    CHECK(!sdcard_mount(&format_sh));
    CHECK(strstr(told, "(if another card was put in: `sd mount`)") != NULL);
    board_card_key[0] ^= 1;
    plain_card();
    card_power_on();
    sd.unstarted = true;
    char args[] = "mount";
    sdcard_command(&format_sh, args);
    CHECK(sdcard_mounted());
}

// With card detect a card changed is noticed, so the refusal has no such hint.
TEST(a_refusal_with_card_detect) {
    encrypted_card();
    board_card_key[0] ^= 1;
    run(BY_DETECT);
    CHECK(!result.mounted);
    told[0] = '\0';
    CHECK(!sdcard_mount(&format_sh));
    CHECK(strstr(told, "`sd format` erases it for use here\n") != NULL);
    board_card_key[0] ^= 1;
}

// An erase that never ends: the advice is one that works with no card detect, and `sd mount` sends
// the card nothing.
TEST(an_erase_that_never_ends_asks_for_the_power) {
    plain_card();
    fill();
    cfg.erase_busy_ms = 1000 * 1000;
    format_stops("plain erase",
                 "not formatted: the card is still busy with an erase: power the board off and on");
    CHECK(sdcard_erase_stuck());
    for (int raw = 0; raw < 2; raw++) {         // a job says so too, not "no card"
        static const core1_kind_t kind;
        uint64_t sectors;
        char why[96];
        CHECK(!sdcard_hold_begin(raw ? SDCARD_HOLD_RAW : SDCARD_HOLD_VOLUME, "sd scan", &kind, &sectors, why, sizeof(why)));
        CHECK(!strcmp(why, "the card is still busy with an erase: power the board off and on"));
    }
    unsigned cmds = sd.cmds;
    char args[] = "mount";
    shown[0] = '\0';
    sdcard_command(&format_sh, args);
    CHECK(strstr(shown, "still busy with an erase: power the board off and on") != NULL);
    CHECK_EQ(sd.cmds, cmds);
}
// The write that ended the format is named, though some after it worked.
TEST(a_format_names_the_write_that_ended_it) {
    plain_card();
    format_dies_after = 100;
    format_comes_back = true;
    char where[96];
    snprintf(where, sizeof(where), "the card didn't answer at sector %u, ", SB_SECTOR + 1000 + 800);
    format_stops("plain", where);
}
// A card that fails a write, and then starts but gives no data: the retry of every minute, and `sd`
// itself, leave the first failure as it was. A mount that works ends the run.
TEST(a_retry_keeps_the_first_failure) {
    mounted_card();
    cfg.silent = true;
    CHECK(!sdcard_volume_write(SB_SECTOR + 1000, 8, io));
    loop_pass();
    sdcard_poll();
    CHECK(!sdcard_mounted());
    cfg.silent = false;
    card_power_on();
    cfg.read_as = READ_NO_TOKEN;
    cfg.all_bad = true;
    host_sleep_us(60000000);
    run(BY_RETRY);
    CHECK(!result.mounted);
    char where[96];
    snprintf(where, sizeof(where), "failed: writing 8 sectors at %u: ", SB_SECTOR + 1000);
    CHECK(sd_info_says(where));
    cfg.all_bad = false;
    run(BY_BOOT);
    CHECK(result.mounted);
    CHECK(sd_info_says(where));
    cfg.all_bad = true;
    loop_pass();
    CHECK(!sdcard_volume_read(SB_SECTOR + 800, 8, io));
    sdcard_counters_t c;
    sdcard_counters(&c);
    CHECK_EQ(c.failed.op, SDFAIL_READ);
    CHECK_EQ(c.failed.sector, SB_SECTOR + 800);
}
// A card taken out to be looked at: the unmount's writes, to an empty socket, don't take the place of
// what failed first, and what the next card fails isn't counted to this one.
TEST(a_card_taken_out_keeps_its_first_failure) {
    plain_card();
    run(BY_DETECT);
    CHECK(result.mounted);
    cfg.read_as = READ_NO_TOKEN;
    cfg.bad[cfg.n_bad++] = SB_SECTOR + 800;
    loop_pass();
    CHECK(!sdcard_volume_read(SB_SECTOR + 800, 1, io));
    unmount_writes = true;
    cfg.silent = true;
    detect_level = true;
    loop_pass();
    sdcard_poll();
    host_sleep_us(60000);
    loop_pass();
    sdcard_poll();
    CHECK(!sdcard_mounted());
    sdcard_counters_t c;
    sdcard_counters(&c);
    CHECK_EQ(c.since_boot.failed_writes, 1);
    CHECK_EQ(c.failed.op, SDFAIL_READ);
    CHECK_EQ(c.failed.sector, SB_SECTOR + 800);
    CHECK(c.failed.over);
}
// On core 0, the writes held back are told of a second after the last, or as the card is
// started again.
TEST(failed_writes_are_said_together) {
    mounted_card();
    cfg.silent = true;
    for (unsigned i = 0; i < 10; i++)
        CHECK(!sdcard_volume_write(SB_SECTOR + 1000 + 8 * i, 8, io));
    CHECK_EQ(write_lines, SDFAIL_WRITES_SAID);
    CHECK_EQ(held_line[0], '\0');
    host_sleep_us(1100000);
    loop_pass();
    sdcard_poll();
    CHECK(strstr(held_line, "sd: 6 more writes failed, in sectors ") != NULL);
    held_line[0] = '\0';
    cfg.silent = false;
    card_power_on();
    run(BY_BOOT);
    CHECK(result.mounted);
    cfg.silent = true;
    for (unsigned i = 0; i < SDFAIL_WRITES_SAID + 1; i++)
        CHECK(!sdcard_volume_write(SB_SECTOR + 1000 + 8 * i, 8, io));
    loop_pass();
    sdcard_poll();                      // dropped, and within the second
    CHECK(!sdcard_mounted());
    CHECK_EQ(held_line[0], '\0');
    cfg.silent = false;
    card_power_on();
    run(BY_BOOT);                       // started again
    CHECK(strstr(held_line, "sd: 1 more write failed, in sectors ") != NULL);
}
TEST(a_format_stops_when_an_erase_is_refused) {
    plain_card();
    fill();
    cfg.erase_refused = 3;
    format_stops("plain erase", "not formatted: the card failed to erase a part of itself");
    CHECK_EQ(sd.erases, 10);            // two that work, then eight in a row
}
TEST(a_format_stops_when_an_erase_is_late) {
    plain_card();
    fill();
    cfg.erase_busy_ms = 40000;          // past its time, within SD_ERASE_BUSY_LIMIT_MS
    format_stops("plain erase", "not formatted: the card took longer to erase than it says it may");
    CHECK_EQ(sd.erases, 1);
}
TEST(a_format_stops_at_a_sector_it_cannot_read) {
    plain_card();
    fill();
    cfg.read_as = READ_NO_TOKEN;
    cfg.bad[cfg.n_bad++] = CARD_SECTORS - 1;
    format_stops("plain erase", "can't be read after the erase");
}
// `config reset` during the erase, in the middle and in its last piece.
static unsigned reset_at;
static void config_reset(void) {
    if (sd.erases == reset_at)
        sdcard_owner_gone();
}
static void reset_in_an_erase(unsigned at) {
    encrypted_card();
    fill();
    reset_at = at;
    cfg.on_erase = config_reset;
    format_stops("erase", "not formatted: stopped");
    CHECK_EQ(sd.erases, at);
}
TEST(a_format_stops_at_a_config_reset) { reset_in_an_erase(5); }
TEST(a_format_stops_at_a_config_reset_in_the_last_piece) { reset_in_an_erase(CARD_SECTORS / 8192); }

TEST(a_format_with_erase_needs_an_erase_command) {
    encrypted_card();
    fill();
    cfg.no_erase = true;
    uint8_t *before = malloc((size_t)CARD_SECTORS * 512);
    memcpy(before, disk, (size_t)CARD_SECTORS * 512);
    CHECK(!format_run_on("erase"));
    CHECK(strstr(told, "not formatted: the card has no erase command") != NULL);
    CHECK(!memcmp(before, disk, (size_t)CARD_SECTORS * 512));
    free(before);
    run(BY_RETRY);
    CHECK(result.mounted);
}

// A Ctrl-C lets the format go on without its shell: the card is held until it ends (`clocks sd`
// is refused), then given back by the main loop, whichever way it ended.
static void clock_is_refused(bool refused) {
    static shell_t other = {.io = &format_io};
    told[0] = '\0';
    loop_pass();
    sdcard_clock_set(&other, 200);
    if (refused)
        CHECK(strstr(told, "the card is in use by sd format: it can't be stopped") != NULL);
    else
        CHECK_EQ(told[0], '\0');
}
typedef enum { ENDS_LATER, ENDED_ALREADY, FAILS } format_end_t;
static void cancelled_format(const char *words, format_end_t end) {
    card_job_t *job = format_start(words);
    CHECK(job != NULL);
    if (!job)
        return;
    core1_row_t r;                      // `ps`
    CHECK(core1_row(0, &r) && r.id >= 100 && !r.uid && r.shell == &format_sh && r.line && !strncmp(r.what, "sd format, ", 11) &&
          !r.name_at && r.name_len == 9);
    const char *goes_on = card_job_kill(r.id);          // `kill`: not part way
    CHECK(goes_on && !strcmp(goes_on, "it can't be stopped part way") && !core1_task.stop);
    if (end == ENDED_ALREADY)
        format_on_core_1(job);
    CHECK(!job_step(&format_sh, NULL, true));
    CHECK(end == ENDED_ALREADY || (core1_row(0, &r) && !r.shell && !r.line));   // let go of, and it goes on
    CHECK(strstr(told, "sd format can't be stopped part way") != NULL);
    card_job_poll();
    if (end != ENDED_ALREADY) {
        clock_is_refused(true);
        if (end == FAILS)
            sdcard_owner_gone();            // `config reset`
        format_on_core_1(job);
        loop_pass();
        card_job_poll();
    }
    CHECK(card_job_name() == NULL);
    CHECK(core1_kind() == NULL);
    CHECK_EQ(sdcard_mounted(), end != FAILS);
    clock_is_refused(false);
    CHECK_EQ(sdcard_mounted(), end != FAILS);
    CHECK(!expired);
}
TEST(a_cancelled_format_of_a_plain_card_goes_on) {
    plain_card();
    cancelled_format("plain", ENDS_LATER);
}
TEST(a_cancelled_format_of_an_encrypted_card_goes_on) {
    encrypted_card();
    cancelled_format("", ENDS_LATER);
}
TEST(a_cancelled_format_with_erase_goes_on) {
    encrypted_card();
    cancelled_format("erase", ENDS_LATER);
}
TEST(a_format_cancelled_as_it_ends_gives_the_card_back) {
    encrypted_card();
    cancelled_format("", ENDED_ALREADY);
}
TEST(a_cancelled_format_that_fails_gives_the_card_back) {
    encrypted_card();
    cancelled_format("", FAILS);
}

// Refused as its job begins, before anything is written: the card is as it was. The next retry
// mounts it again, or it stays unmounted by the command that unmounted it.
static void format_refused_at_its_start(bool no_memory, bool by_hand) {
    encrypted_card();
    run(BY_BOOT);
    CHECK(result.mounted);
    if (by_hand)
        CHECK(sdcard_unmount_by_hand("sd unmount"));
    char args[] = "format";
    core1_answers = true;
    job_step = NULL;
    loop_pass();
    no_job_memory = no_memory;
    dies_asked = !no_memory;
    sdcard_command(&format_sh, args);
    no_job_memory = dies_asked = cfg.silent = false;
    CHECK(job_step == NULL);
    CHECK(strstr(told, no_memory ? "not enough memory for sd format" : "no card") != NULL);
    CHECK(card_job_name() == NULL);
    run(BY_RETRY);
    CHECK_EQ(result.mounted, !by_hand);
    if (by_hand) {
        CHECK(!sdcard_mount(&format_sh));
        CHECK(strstr(told, "the card was unmounted by 'sd unmount'") != NULL);
    }
}
TEST(a_format_without_memory_leaves_the_card) { format_refused_at_its_start(true, false); }
TEST(a_format_without_memory_leaves_a_card_unmounted_by_hand) { format_refused_at_its_start(true, true); }
TEST(a_format_of_a_card_that_stops_answering_leaves_it) { format_refused_at_its_start(false, false); }
TEST(a_format_of_a_card_that_stops_answering_leaves_it_unmounted_by_hand) {
    format_refused_at_its_start(false, true);
}

TEST(shred_takes_a_mounted_encrypted_card) {
    encrypted_card();
    fill();
    run(BY_BOOT);
    CHECK(result.mounted);
    pass_top();
    CHECK(sdcard_shred_headers());
    CHECK(ms_of(longest_unfed_ns) < (double)WATCHDOG_MS);
    CHECK(is_empty(0) && is_empty(SDCRYPT_BACKUP));
    CHECK(!sdcard_mounted());
    CHECK(secrets() > 1000);            // the rest is for after the restart

    plain_card();                       // a plain card has no header: taken, and left for later
    card_power_on();
    CHECK(!sdcard_shred_headers());
    CHECK(!is_empty(0));
}

TEST(shred_erases_a_card) {
    for (unsigned k = 0; k < 2; k++) {
        if (k)
            encrypted_card();
        else
            plain_card();
        fill();
        card_power_on();
        pass_top();
        CHECK_EQ(sdcard_shred(false, quiet), SHRED_CARD_DONE);
        CHECK(ms_of(longest_unfed_ns) < (double)WATCHDOG_MS);
        CHECK_EQ(secrets(), 0);
        CHECK(is_empty(0) && is_empty(SDCRYPT_BACKUP) && is_empty(CARD_SECTORS - 1));
        CHECK_EQ(sd.erases, CARD_SECTORS / 8192);
    }
}

// Even on a card whose erase does nothing.
TEST(shred_full_overwrites_first) {
    plain_card();
    fill();
    cfg.erase_keeps = 1;
    card_power_on();
    pass_top();
    CHECK_EQ(sdcard_shred(true, quiet), SHRED_CARD_DONE);
    CHECK(ms_of(longest_unfed_ns) < (double)WATCHDOG_MS);
    CHECK_EQ(secrets(), 0);
    CHECK(is_empty(0) && !is_empty(1) && !is_empty(CARD_SECTORS - 1));      // random bytes
}

TEST(shred_says_what_an_erase_left) {
    plain_card();
    fill();
    cfg.erase_keeps = 3;
    card_power_on();
    pass_top();
    CHECK_EQ(sdcard_shred(false, quiet), SHRED_CARD_LEFT);
}

// The card was busy when the board restarted, and stays so for 12 seconds.
TEST(shred_waits_for_a_busy_card) {
    plain_card();
    fill();
    card_power_on();
    sd.busy_until_ns = now_ns + 12000000000ull;
    pass_top();
    CHECK_EQ(sdcard_shred(false, quiet), SHRED_CARD_DONE);
    CHECK(ms_of(longest_unfed_ns) < (double)WATCHDOG_MS);
    CHECK_EQ(secrets(), 0);
}

TEST(shred_without_a_card_or_an_erase) {
    plain_card();
    fill();
    cfg.no_erase = true;
    card_power_on();
    pass_top();
    CHECK_EQ(sdcard_shred(false, quiet), SHRED_CARD_FAILED);
    CHECK(is_empty(0));

    cfg.silent = true;
    card_power_on();
    pass_top();
    CHECK_EQ(sdcard_shred(false, quiet), SHRED_CARD_NONE);
    CHECK(ms_of(longest_unfed_ns) < (double)WATCHDOG_MS);
}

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
    RUN(a_slow_card_taken_out_is_no_card);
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
    RUN(a_pass_of_reads_without_data);
    RUN(a_pass_of_reads_without_data_late_in_the_pass);
    RUN(a_pass_on_a_card_busy_for_good);
    RUN(the_first_bad_read_of_a_pass_has_all_its_tries);
    RUN(what_fails_is_not_excused);
    RUN(the_cards_time_is_in_the_held_line);
    RUN(a_long_command_keeps_its_time);
    RUN(core_1_has_no_limit);
    RUN(a_long_command_on_a_card_that_stalls);
    RUN(a_card_that_says_so_is_not_waited_for);
    RUN(a_card_slow_to_say_so);
    RUN(a_slow_card_is_not_cut);
    RUN(a_bad_place_is_logged_once);
    RUN(a_refused_format_leaves_a_plain_card);
    RUN(a_refused_format_leaves_an_encrypted_card);
    RUN(a_format_with_erase_leaves_nothing_on_a_plain_card);
    RUN(a_format_with_erase_leaves_nothing_on_an_encrypted_card);
    RUN(a_format_without_erase_leaves_old_data);
    RUN(a_format_is_refused_when_the_erase_did_nothing);
    RUN(a_format_is_refused_when_the_erase_left_data);
    RUN(a_format_with_erase_needs_an_erase_command);
    RUN(a_format_says_where_the_card_stopped);
    RUN(a_job_has_its_own_first_failure);
    RUN(a_question_leaves_the_card_to_others);
    RUN(a_question_answered_no_starts_nothing);
    RUN(a_question_whose_session_ends);
    RUN(a_refusal_with_card_detect);
    RUN(a_question_is_for_the_card_it_was_asked_about);
    RUN(a_question_is_too_old_for_the_same_card);
    RUN(a_question_about_a_card_mounted_since);
    RUN(sd_mount_looks_at_a_refused_card_again);
    RUN(an_erase_that_never_ends_asks_for_the_power);
    RUN(a_format_names_the_write_that_ended_it);
    RUN(a_retry_keeps_the_first_failure);
    RUN(a_card_taken_out_keeps_its_first_failure);
    RUN(failed_writes_are_said_together);
    RUN(a_format_stops_when_an_erase_is_refused);
    RUN(a_format_stops_when_an_erase_is_late);
    RUN(a_format_stops_at_a_sector_it_cannot_read);
    RUN(a_format_stops_at_a_config_reset);
    RUN(a_format_stops_at_a_config_reset_in_the_last_piece);
    RUN(a_cancelled_format_of_a_plain_card_goes_on);
    RUN(a_cancelled_format_of_an_encrypted_card_goes_on);
    RUN(a_cancelled_format_with_erase_goes_on);
    RUN(a_format_cancelled_as_it_ends_gives_the_card_back);
    RUN(a_cancelled_format_that_fails_gives_the_card_back);
    RUN(a_format_without_memory_leaves_the_card);
    RUN(a_format_without_memory_leaves_a_card_unmounted_by_hand);
    RUN(a_format_of_a_card_that_stops_answering_leaves_it);
    RUN(a_format_of_a_card_that_stops_answering_leaves_it_unmounted_by_hand);
    RUN(psram_goes_through_sram_on_a_plain_card);
    RUN(psram_goes_through_sram_on_an_encrypted_card);
    RUN(an_encrypted_cards_buffer_has_the_boards_size);
    RUN(an_encrypted_write_of_any_length_is_one_command);
    RUN(a_long_encrypted_write_is_one_command);
    RUN(a_constant_goes_through_sram_on_a_plain_card);
    RUN(shred_takes_a_mounted_encrypted_card);
    RUN(shred_erases_a_card);
    RUN(shred_full_overwrites_first);
    RUN(shred_says_what_an_erase_left);
    RUN(shred_waits_for_a_busy_card);
    RUN(shred_without_a_card_or_an_erase);
    if (test_unknown_names())
        return 2;
    CHECK_EQ(slow_transfers, 0);                // in every case: DMA from and to SRAM only
    printf("%d checks, %d failed\n", test_checks, test_failures);
    return test_failures ? 1 : 0;
}
