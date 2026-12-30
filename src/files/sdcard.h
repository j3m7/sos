// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// microSD card on the PiCowbell Adalogger (exploratory).

#ifndef SOS_SDCARD_H
#define SOS_SDCARD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "fs/fs.h"

#include "core/core1.h"
#include "files/sdstat.h"
#include "files/vendor_read.h"
#include "shell/shell.h"

// `sd [info|test [KB [keep]]|speed [MHz]|format [plain] [erase]|mount|unmount|check [fix]|group ...]`;
// test, speed <MHz>, format, mount, unmount, check and a change with group need a root shell.
// While a card job holds the card (docs/design/card-jobs.md §5.6), the others refuse.
void sdcard_command(shell_t *sh, char *args);
// `clocks sd`: the most the card's SPI clock may be, in tenths of a MHz (0: the default), saved, and
// the card mounted again at it. Root's; says what came of it.
void sdcard_clock_set(shell_t *sh, unsigned tenths);

// Mount the card if it isn't yet (initializing the driver first). Says why on failure: to `sh`,
// or in the log when `sh` is NULL. Never while a card job holds the card, nor after `sd unmount`
// (or the end of a card job) until `sd mount`, a card put in (card detect) or a format (#766):
// false, without touching the card (saying why to `sh`).
bool sdcard_mount(shell_t *sh);

// Mount the card if it isn't, quietly (no log lines if there's none): for retrying every so
// often (the log files do). Not after `sd unmount` or a card job, until `sd mount`: the card may
// be on its way out. Not during a card job either. A card that kept the last try waiting is given 2 s
// here, and the 7 s of any other mount only every 10 minutes. True if a card is mounted.
bool sdcard_mount_retry(void);

// `user add` has made a user: their home and staging directory on the card mounted now, if it is
// adopted (files/owners.h): FS_OK; FS_NOCARD with none, or one not adopted (the next mount makes
// them), or the failure. Never mounts one.
fs_err_t sdcard_owners_user_added(uint16_t uid, const char *name);

// Is a card mounted now? Never mounts one.
bool sdcard_mounted(void);

// Around a short read of the mounted card that nobody asked for (the message at a login): a card
// that has failed keeps the caller about a second in all, not the driver's 2 s a wait and three
// tries. Reads cut so fail as usual. A write still open is finished first, in its usual time.
// Core 0, from the main loop; nothing else in between.
void sdcard_short_wait_begin(void);
void sdcard_short_wait_end(void);

// What the card's file system holds back goes to the card (fs_sync_all(): over ext4 the open
// group of writes, docs/design/ext4.md §16): the `sync` command, and `reboot` and `poweroff`
// before they go on. Never mounts. NULL when it is there, or when there was nothing to do (no
// card mounted, or a card job has the card); else why not, in words.
const char *sdcard_commit(void);

// The mounted card takes no more writes until the next mount, after an error (`sd info` says
// which). What it hadn't committed by then is lost, and waiting won't change that: `poweroff`
// goes on to unmount it.
bool sdcard_read_only(void);

// What has the card and can't be waited out in seconds ("<card job> running", `sd format`
// among them), else NULL: `poweroff` refuses then.
const char *sdcard_busy(void);

// Unmounts the card as `sd unmount` does: the key forgotten, and no quiet remount until `sd
// mount`, a card put in or a reboot. `cause` (a constant string: "sd unmount", "poweroff") is
// what the log line and a later refused mount say. The caller has looked at files_busy() and
// sdcard_busy(). False if the card failed a write of the unmount, or one before it that it had taken:
// it is unmounted all the same, and the last changes may be missing (the log says so).
bool sdcard_unmount_by_hand(const char *cause);

// Card detect (#191): watch the socket's switch on `gpio` (0..29, active low with the internal
// pull-up), or -1 for none. Called once at boot from the configuration (sd_card_detect).
void sdcard_detect_setup(int gpio);

// The card-detect GPIO in use, or -1 if none.
int sdcard_detect_gpio(void);

// From the main loop, each pass: drops a mount whose card stopped answering, and with card
// detect, drops the mount when the card is taken out and mounts it when one is put in (also
// after `sd unmount`: a card put in is asked for). A pin read and a comparison when nothing changed.
void sdcard_poll(void);

// The top of a main-loop pass, after its wdog_feed(): from here the card's failed waits in this
// pass, whoever makes them, end before the watchdog would (CARD_PASS_MS).
void sdcard_pass_begin(void);
// Has a failing card kept this pass waiting already? Then the work of SOS's own that can wait (the
// log files, the file system's in the background) is for the next pass, with its whole time, and
// the loop doesn't sleep before it.
bool sdcard_put_off(void);


// When the last mount attempt ended (time since boot, us; 0: none yet), whoever asked and
// however it ended: the log writer's quiet retry waits a minute after it (core/logfile.h).
uint64_t sdcard_last_mount_us(void);

// Did the last mount attempt find no card at all (none answered, or card detect says the socket is
// empty), rather than a card that failed? For callers that stay quiet without a card (autorun).
bool sdcard_last_mount_no_card(void);

// Did the last mount attempt end only after a wait? Then a card may be in, a slow or a failing one, whatever
// sdcard_last_mount_no_card() says: with no card nothing is waited for.
bool sdcard_last_mount_slow(void);

// Nothing but a command mounts the card now: after `sd unmount` or a card job, and during one.
bool sdcard_kept_unmounted(void);

// What `sd info` shows, as values (for Lua's sos.sd.info()). Mounts the card if it can; false
// (and *info zeroed) if there's no card or it won't mount. total and free are the volume's bytes;
// free_ok is false if counting the free space failed.
typedef struct {
    const char *card;           // "SDHC/SDXC", ...
    uint64_t card_bytes;
    bool encrypted;
    const char *fs;             // "ext4"
    uint64_t total, free;
    uint32_t cluster;
    bool free_ok;
} sdcard_info_t;
bool sdcard_info(sdcard_info_t *info);
// Changes every time a card is mounted (the same card again too).
uint32_t sdcard_generation(void);
// Counts a mount (sdcard.c, as the ext4 backend's mount succeeds), before the layer reads the
// card id (fs_backend.h: mount() moves card_id() on before it returns).
void sdcard_count_mount(void);

// What the `card` health check needs to know before it touches the card (it never mounts one):
// whether a card is mounted and what it is, and whether anything else owns the card now. Reads
// state only; touches neither the card nor the driver.
typedef struct {
    bool mounted;
    bool encrypted;             // mounted through the encryption layer
    bool locked;                // an encrypted card is in and this board's key doesn't open it
    const char *fs;             // "ext4" (mounted)
    const char *busy;           // NULL, or why the card belongs to something else now:
                                // "<card job> running", "card unmounted by hand"
    uint32_t generation;        // sdcard_generation()
} sdcard_health_t;
void sdcard_health_state(sdcard_health_t *out);

// The card's bus, counted for the `sd-bus` health check (docs/design/health.md §9.9). From
// sdcard.c's own wrappers around the driver (sectors moved, reads and writes that failed after the
// driver's retries, initialisations) and from the driver's report lines (the retried errors:
// CRC, commands, refused blocks, timeouts), counted by function (core/countcheck_names.h). Reads
// RAM and the SPI block's divider: never touches the card or the driver, never mounts, so it is
// safe while a card job or a format runs.
void sdcard_counters(sdcard_counters_t *out);

// The card's log lines from core 1 (docs/design/card-jobs.md §5.4): log_msg() isn't safe there,
// so while a card job runs on core 1 its lines (the driver's errors, a failed read) go to `sink`,
// whole and formatted (most begin "sd: "), with the priority log_msg() would have had. Set on
// core 0 before the job starts, and NULL after it ends; without a sink, core 1's lines are
// dropped and counted. Lines from core 0 go to log_msg() as always.
typedef void (*sdcard_log_sink_t)(int priority, const char *line);
void sdcard_log_core1(sdcard_log_sink_t sink);
uint32_t sdcard_log_core1_dropped(void);   // since boot

// After the configuration was erased: an encrypted card is unmounted and its key forgotten (the
// owner secret it was opened with no longer exists). While a card job holds the card, the job is
// asked to stop and the key is forgotten at the hold's end.
void sdcard_owner_gone(void);

// --- a card job's hold (docs/design/card-jobs.md §5.1, §5.4) ---
//
// The unmounted card, held from mounts and from the other `sd` commands until _end(), which
// leaves it as `sd unmount` does: unmounted by hand (by `who`, a constant string such as "sd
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
    SDCARD_HOLD_VOLUME,     // opened as a mount opens it: _read(), _write(), and _read_raw()
    // Started as in Raw mode, for `sd format`: core 0 writes the card's kind (the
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

// The card's erase (`sd trim`, files/sd_trim.h), from core 1. In any hold, what the
// card says of its erase: has_erase, whether it has an erase command class; ssr_ok, whether its
// SD Status was read (the rest of the card's own timing is the driver's); discard and fule, what
// the card advertises of the SD 5.0 discard and full-user-area erase (usable in SD mode only);
// au_sectors, its allocation unit in sectors (0: it doesn't say); volume_offset, the card's sector of volume sector 0 (the encryption header's size, 0 on a
// plain card). False when the card can't be asked.
typedef struct {
    bool has_erase, ssr_ok, discard, fule;
    uint32_t au_sectors;
    uint32_t volume_offset;
} sdcard_erase_info_t;
bool sdcard_hold_erase_info(sdcard_erase_info_t *info);
// Erases `count` sectors from the volume's sector `lba` (CMD32, CMD33, CMD38, the wait and the
// status), as the volume sees them: on an encrypted card the card's sectors are the header's
// size on, so the header, its backup at SDCRYPT_BACKUP and the partition table (the volume's
// sector 0 is the table, which the caller leaves out) are never named by a volume sector.
// `kind`: what CMD38 asks (the values of the driver's sd_erase_kind_t). Over SPI only PLAIN works:
// DISCARD isn't supported through SPI, so the others fail, FAILED, with nothing sent; an SD-mode
// driver, when there is one, takes them. Volume mode only. What the erased sectors read as afterwards is the card's (0x00 or 0xFF on a plain card,
// garbage on an encrypted one).
typedef enum {
    SDCARD_ERASE_PLAIN = 0,             // erase
    SDCARD_ERASE_DISCARD = 1,           // discard (SD 5.0): not over SPI
    SDCARD_ERASE_FULE = 2,              // full user area logical erase (SD 5.0): not over SPI
} sdcard_erase_kind_t;
typedef enum {
    SDCARD_ERASE_OK,
    SDCARD_ERASE_FAILED,                // this range wasn't erased (or lies outside the volume)
    // The card outlasted its erase time, even if it finished later, or never finished: stop
    // erasing. A card that never finished is marked lost, with nothing sent to it (no CMD0, at
    // the hold's end or after it) until it is powered off: sdcard_erase_stuck().
    SDCARD_ERASE_ABORT,
} sdcard_erase_t;
sdcard_erase_t sdcard_hold_erase(uint64_t lba, uint32_t count, sdcard_erase_kind_t kind);
// The same in a Raw or Format-mode hold, by the card's own sectors, header and all, and with a
// plain erase: for `shred` and `sd format erase` (files/card_erase.h).
sdcard_erase_t sdcard_hold_erase_raw(uint64_t first, uint32_t count);
// For `shred`: the card let go of by whatever has it, a card job on core 1 too (2 seconds at most), and
// its key forgotten. False if core 1 didn't stop. The board must be restarted afterwards.
bool sdcard_shred_take(void);
// An erase never finished (see above): the card isn't initialized again until card detect sees it
// taken out or the board starts again, so its own state isn't reset under an erase. Without card detect
// nothing tells that a card was out. A reset of the board leaves the card its power, and the erase may
// go on: so people are told to power the board off. Said with SDCARD_ERASE_STUCK_WORDS (files/sdfail.h).
bool sdcard_erase_stuck(void);
// sdcard_owner_gone() ran during the hold: every read and write fails from then on, and the
// task of kind `task` was asked to stop. Still true after _end(), until the next begin (even a
// refused one).
bool sdcard_hold_stopped(void);
void sdcard_hold_end(void);

// `sd bench` (files/sd_bench.h), in a Volume-mode hold. The held card as its start read it, for the
// result line: its CID (the raw register, 16 bytes, files/cardid.h), its size in sectors (the
// whole card, an encryption header included), the SPI clock it runs at in kHz (the SPI block's
// divider, as the `sd-bus` counters show it), and whether it is encrypted. False when the card
// isn't up.
typedef struct {
    uint8_t cid[16];
    uint64_t raw_sectors;
    uint32_t khz;
    bool encrypted;
    uint32_t volume_offset;             // the card's sector of volume sector 0: past the header
                                        // on an encrypted card (SDCRYPT_OFFSET), else 0
} sdcard_hold_card_t;
bool sdcard_hold_card(sdcard_hold_card_t *c);
// The driver's ACMD23 hint (sd_card_t.pre_erase_blocks, lib/sdcard/SOS-CHANGES.md): not 0, and
// each multi-block write that begins a transfer says the card it covers that many blocks first.
// 0 turns it off, as every hold's begin and end do. From core 1, in a hold.
void sdcard_hold_pre_erase(uint32_t blocks);

// `sd health` (files/sd_health.h, the rest in files/vendor_read.h), in a Raw-mode hold, from core
// 1: the card's CMD56 (GEN_CMD) read, 512 bytes into `buf` (SRAM) with `arg` (bit 0 must be 1: a
// read; no CMD56 write is ever sent). Nothing is sent for an argument with bit 0 clear, a bus
// with no such read, a stopped hold (`config reset`), a card left by an erase that never
// finished, or a card that isn't up (each its own result). Over SPI a card that doesn't have the
// command answers illegal command, nothing, no data or bad data; none of these counts as an
// error of the card (no counter, no health warning, not marked lost): it was asked something it
// may not answer. After a failure that was sent, `info->usable` says whether the card still
// reads sector 0 (read through the library, uncounted); if not, it is marked not initialized (as
// forget_card() leaves every hold's end, which also does it), so the next mount sends CMD0. Nothing
// starts the card again here, on core 1.
// `unstick` (`sd health --unstick`, opt-in) asks for the driver's last resort for a card that
// answered and sent no data: one block with a wrong CRC16 (vendor_read.h); never the default.
sdcard_vendor_t sdcard_hold_vendor_read(uint32_t arg, uint8_t *buf, bool unstick,
                                        sdcard_vendor_info_t *info);

// The card's volume for the ext4 backend (fs/ext4_card.h, docs/design/ext4.md §5.3): the
// layer's sectors, as the file system sees them (past the header, decrypted and encrypted on an
// encrypted card), through `sd fault`'s hooks and the counters, by 512-byte sector. Core 0, while
// the card is open for a mount, mounted, or being formatted; refused while a card job holds it.
// A buffer in PSRAM goes through SRAM (files/bounce.h): the layer's own buffer on an
// encrypted card, a 4 KB one taken at mount on a plain card on a board with PSRAM. False on any
// error, sectors outside the volume included.
uint64_t sdcard_volume_sectors(void);
bool sdcard_volume_read(uint64_t lba, uint32_t count, void *buf);
bool sdcard_volume_write(uint64_t lba, uint32_t count, const void *buf);
bool sdcard_volume_sync(void);          // the driver's open multi-block write finished

#endif
