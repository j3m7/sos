// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// microSD card on the PiCowbell Adalogger (exploratory).

#ifndef SOS_SDCARD_H
#define SOS_SDCARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "core/core1.h"
#include "files/fsck.h"
#include "files/sdstat.h"
#include "shell/shell.h"

// `sd [info|test [KB [keep]]|speed [MHz]|format [plain]|mount|unmount|check [fix]|group ...]`;
// test, speed <MHz>, format, mount, unmount, check and a change with group need an admin channel. While `sd check` or
// `sd check fix` runs (docs/design/sd-check.md), its question included, the others refuse.
void sdcard_command(shell_t *sh, char *args);

// Mount the card if it isn't yet (initializing the driver first). Says why on failure: to `sh`,
// or in the log when `sh` is NULL. Never while `sd check` runs, nor after `sd unmount` (or the
// end of `sd check`) until `sd mount`, a card put in (card detect) or a format (#766): false,
// without touching the card (saying why to `sh`).
bool sdcard_mount(shell_t *sh);

// Mount the card if it isn't, quietly (no log lines if there's none): for retrying every so
// often (the log files do). Not after `sd unmount` or `sd check`, until `sd mount`: the card may
// be on its way out. Not during `sd check` either. True if a card
// is mounted.
bool sdcard_mount_retry(void);

// Is a card mounted now? Never mounts one.
bool sdcard_mounted(void);

// For the FatFs backend's disk glue (src/fs/fat/disk_ioctl.c): the driver's sync, which closes
// a multi-block write it left open and waits for the card. False if it failed: a write said to
// have worked may not be on the card (#494).
bool sdcard_sync(void);

// What the card's file system holds back goes to the card (fs_sync_all(): over ext4 the open
// group of writes, docs/design/ext4.md §16): the `sync` command, and `reboot` and `poweroff`
// before they go on. Never mounts. NULL when it is there, or when there was nothing to do (no
// card mounted, or a check or a format has the card); else why not, in words.
const char *sdcard_commit(void);

// The mounted card takes no more writes until the next mount: over ext4, after an error (`sd
// info` says which). What it hadn't committed by then is lost, and waiting won't change that:
// `poweroff` goes on to unmount it. Never true over FatFs.
bool sdcard_read_only(void);

// What has the card and can't be waited out in seconds ("sd check running", "card being
// formatted", "<card job> running"), else NULL: `poweroff` refuses then.
const char *sdcard_busy(void);

// Unmounts the card as `sd unmount` does: the key forgotten, and no quiet remount until `sd
// mount`, a card put in or a reboot. `cause` (a constant string: "sd unmount", "poweroff") is
// what the log line and a later refused mount say. The caller has looked at files_busy() and
// sdcard_busy().
void sdcard_unmount_by_hand(const char *cause);

// While on, every block read feeds the watchdog: for one call that reads the card for longer
// than the watchdog allows but makes progress all along (f_getfree() counting free space).
// Core 0 only. Returns what it was, for the caller to put back: long calls nest.
bool sdcard_long_call(bool on);

// Card detect (#191): watch the socket's switch on `gpio` (0..29, active low with the internal
// pull-up), or -1 for none. Called once at boot from the configuration (sd_card_detect).
void sdcard_detect_setup(int gpio);

// The card-detect GPIO in use, or -1 if none.
int sdcard_detect_gpio(void);

// From the main loop, each pass: drops a mount whose card stopped answering, and with card
// detect, drops the mount when the card is taken out and mounts it when one is put in (also
// after `sd unmount`: a card put in is asked for). A pin read and a comparison when nothing changed.
void sdcard_poll(void);


// When the last mount attempt ended (time since boot, us; 0: none yet), whoever asked and
// however it ended: the log writer's quiet retry waits a minute after it (core/logfile.h).
uint64_t sdcard_last_mount_us(void);

// Did the last mount attempt find no card at all (none answered, or card detect says the socket is
// empty), rather than a card that failed? For callers that stay quiet without a card (autorun).
bool sdcard_last_mount_no_card(void);

// What `sd info` shows, as values (for Lua's sos.sd.info()). Mounts the card if it can; false
// (and *info zeroed) if there's no card or it won't mount. total and free are the volume's bytes;
// free_ok is false if counting the free space failed.
typedef struct {
    const char *card;           // "SDHC/SDXC", ...
    uint64_t card_bytes;
    bool encrypted;
    const char *fs;             // "exFAT" (only exFAT mounts)
    uint64_t total, free;
    uint32_t cluster;
    bool free_ok;
} sdcard_info_t;
bool sdcard_info(sdcard_info_t *info);
// Changes every time a card is mounted (the same card again too).
uint32_t sdcard_generation(void);
// The file layer's backend counts a mount (fs/fs_fat_vol.c), before the layer reads the card id
// (fs_backend.h: mount() moves card_id() on before it returns).
void sdcard_count_mount(void);

// What the `card` health check needs to know before it touches the card (it never mounts one):
// whether a card is mounted and what it is, and whether anything else owns the card now. Reads
// state only; touches neither the card nor the driver.
typedef struct {
    bool mounted;
    bool encrypted;             // mounted through the encryption layer
    bool locked;                // an encrypted card is in and this board's key doesn't open it
    const char *fs;             // "exFAT" (mounted)
    const char *busy;           // NULL, or why the card belongs to something else now:
                                // "sd check running", "card being formatted",
                                // "card unmounted by hand"
    uint32_t generation;        // sdcard_generation()
} sdcard_health_t;
void sdcard_health_state(sdcard_health_t *out);

// The card's bus, counted for the `sd-bus` health check (docs/design/health.md §9.9). From
// sdcard.c's own wrappers around the driver (sectors moved, reads and writes that failed after the
// driver's retries, initialisations) and from the driver's report lines (the retried errors:
// CRC, commands, refused blocks, timeouts), counted by function (core/countcheck_names.h). Reads
// RAM and the SPI block's divider: never touches the card or the driver, never mounts, so it is
// safe while `sd check` or a format runs.
void sdcard_counters(sdcard_counters_t *out);

// The `sd-check` health check (docs/design/health.md §9.7): `sd check`'s job without a shell, its
// report lines counted but not printed, its steps aimed at 6 ms. It starts only on a card that
// was unmounted by hand (`sd unmount`, or an earlier `sd check`) and never unmounts one; it ends
// as `sd check` ends, the card left unmounted and its key forgotten, the summary logged.
typedef enum {
    SDCARD_CHECK_STARTED,
    SDCARD_CHECK_MOUNTED,               // the card is mounted
    SDCARD_CHECK_NOT_BY_HAND,           // not mounted, but not unmounted by hand either
    SDCARD_CHECK_BUSY,                  // `sd check` or a format owns the card: why
    SDCARD_CHECK_NOT_OPENED,            // no card, refused, no memory: why
} sdcard_check_start_t;
sdcard_check_start_t sdcard_check_health_begin(char *why, size_t why_len);

// One step: FSCK_MORE, or FSCK_DONE / FSCK_FAILED with the checker's result copied to *res (and
// whether the card is encrypted); SDCARD_CHECK_ENDED after a cancel (or with no check running).
#define SDCARD_CHECK_ENDED (-1)
int sdcard_check_health_step(bool cancel, fsck_result_t *res, bool *encrypted);

// The card's log lines from core 1 (docs/design/card-jobs.md §5.4): log_msg() isn't safe there,
// so while a card job runs on core 1 its lines (the driver's errors, a failed read) go to `sink`,
// whole and formatted (most begin "sd: "), with the priority log_msg() would have had. Set on
// core 0 before the job starts, and NULL after it ends; without a sink, core 1's lines are
// dropped and counted. Lines from core 0 go to log_msg() as always.
typedef void (*sdcard_log_sink_t)(int priority, const char *line);
void sdcard_log_core1(sdcard_log_sink_t sink);
uint32_t sdcard_log_core1_dropped(void);   // since boot

// After the configuration was erased: an encrypted card is unmounted and its key forgotten (the
// owner secret it was opened with no longer exists). A running `sd check` on it stops. While a
// card job holds the card, the job is asked to stop and the key is forgotten at the hold's end.
void sdcard_owner_gone(void);

// --- a card job's hold (docs/design/card-jobs.md §5.1, §5.4) ---
//
// The unmounted card, held from mounts and from the other `sd` commands until _end(), which
// leaves it as `sd check` does: unmounted by hand (by `who`, a constant string such as "sd
// scan"), its key forgotten. Begin and end on core 0; read, write and sync from the card job on
// core 1 in between, the task of kind `task` (core/core1.h; NULL for a holder on core 0). End
// the hold only once that task has ended. Sectors are 512 bytes; buffers must be in SRAM (the
// driver's DMA doesn't reach PSRAM). The card is initialized afresh at every begin. begin:
// false with why (mounted, in use, no card, refused in Volume mode).
//
// Core 1 may use it only with sd_log() in place (its log lines) and no `sd fault` armed (it
// would fire there): the card job's frame checks the second before it starts (card-jobs.md §5.1).
typedef enum {
    SDCARD_HOLD_RAW,        // the card started, its kind not used, no key held: the _raw() calls
    SDCARD_HOLD_VOLUME,     // opened as `sd check` opens it: _read(), _write(), and _read_raw()
    // Started as in Raw mode, for `sd format` (ext4 build): core 0 writes the card's kind (the
    // header, its new key) inside the hold, then the job on core 1 reaches the volume through
    // sdcard_volume_*() (the ext4 backend's own calls), which refuse everyone else while held.
    SDCARD_HOLD_FORMAT,
} sdcard_hold_mode_t;
// *sectors: the view's size, the card's own in Raw and Format mode, the volume's in Volume mode.
bool sdcard_hold_begin(sdcard_hold_mode_t mode, const char *who, const core1_kind_t *task,
                       uint64_t *sectors, char *why, size_t why_len);
// The card's own sectors, header included: no decryption, no read-ahead.
bool sdcard_hold_read_raw(uint64_t lba, uint32_t count, uint8_t *buf);
bool sdcard_hold_write_raw(uint64_t lba, uint32_t count, const uint8_t *buf);
// The held card's one line before a question ("The card: <id>, <size>."), as `sd format` shows
// it. Core 0.
void sdcard_say_held(shell_t *sh);
// The volume's sectors, as the file system sees them: past the header and decrypted (or
// encrypted) on an encrypted card. Volume mode only.
bool sdcard_hold_read(uint64_t lba, uint32_t count, uint8_t *buf);
bool sdcard_hold_write(uint64_t lba, uint32_t count, const uint8_t *buf);
bool sdcard_hold_sync(void);            // the driver's open multi-block write finished
// sdcard_owner_gone() ran during the hold: every read and write fails from then on, and the
// task of kind `task` was asked to stop. Still true after _end(), until the next begin (even a
// refused one).
bool sdcard_hold_stopped(void);
void sdcard_hold_end(void);

#ifdef SOS_FS_EXT4
// The card's volume for the ext4 backend (fs/ext4_card.h, docs/design/ext4.md §5.3): the
// layer's sectors, as the file system sees them (past the header, decrypted and encrypted on an
// encrypted card), through `sd fault`'s hooks and the counters, by 512-byte sector. Core 0, while
// the card is open for a mount, mounted, or being formatted; refused while a check or a card job
// holds it. A buffer in PSRAM goes through SRAM (files/bounce.h): the layer's own buffer on an
// encrypted card, a 4 KB one taken at mount on a plain card on a board with PSRAM. False on any
// error, sectors outside the volume included.
uint64_t sdcard_volume_sectors(void);
bool sdcard_volume_read(uint64_t lba, uint32_t count, void *buf);
bool sdcard_volume_write(uint64_t lba, uint32_t count, const void *buf);
bool sdcard_volume_sync(void);          // the driver's open multi-block write finished
#endif

#ifdef SOS_EXT4_TEST
// The ext4 test command's card (fs/ext4_board.h, docs/design/ext4.md §9): the unmounted card,
// opened as `sd check` opens it and held from mounts until _end(), which leaves it unmounted by
// hand, its key forgotten. The volume (the layer's sectors, decrypted on an encrypted card) is
// read and written by 512-byte sector. begin: false with why (mounted, busy, no card, refused).
bool sdcard_ext4_test_begin(uint64_t *sectors, char *why, size_t why_len);
bool sdcard_ext4_test_read(uint64_t lba, uint32_t count, uint8_t *buf);
bool sdcard_ext4_test_write(uint64_t lba, uint32_t count, const uint8_t *buf);
bool sdcard_ext4_test_sync(void);       // the driver's open multi-block write finished
void sdcard_ext4_test_end(void);
#endif

#endif
