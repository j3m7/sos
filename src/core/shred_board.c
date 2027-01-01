// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See shred_board.h.

#include "core/shred_board.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "hardware/flash.h"
#include "hardware/structs/watchdog.h"
#include "hardware/sync.h"
#include "hardware/watchdog.h"
#include "hardware/xip_cache.h"
#include "pico/stdlib.h"
#if SOS_BOARD_PLUS2
#include "hardware/psram.h"
#endif

#include "core/consoleonly.h"
#include "core/flashlayout.h"
#include "core/flashop.h"
#include "core/flashslot.h"
#include "core/health.h"
#include "core/history.h"
#include "core/keymode_board.h"
#include "core/keyprov.h"
#include "core/log.h"
#include "core/otplock.h"
#include "core/otpread.h"
#include "core/otpwrite.h"
#include "core/rootsource.h"
#include "core/secure_board.h"
#include "core/secureburn.h"
#include "core/setrecords.h"
#include "core/settings.h"
#include "core/shredrun.h"
#include "core/wdog.h"
#include "core/codeflash.h"
#ifdef SOS_UPDATE_INSTALL
#include "core/updrun.h"
#endif
#if SOS_HAVE_FILES
#include "files/sdcard_shred.h"
#include "fs/fs_ext4.h"
#endif

#define OFFSET     FLASHLAYOUT_SHRED_OFFSET
#define TRIES_PAGE 8u                   // of the sector: a bit cleared for each try over SSH

static bool pending;
static unsigned wanted;                 // its flags
static uint8_t key[SHREDREC_KEY_LEN];
static bool have_key;

static bool usable(void) {
    extern char __flash_binary_end;
    return (uintptr_t)&__flash_binary_end <= XIP_BASE + OFFSET;
}
static const uint8_t *sector(void) { return flashlayout_ptr(OFFSET); }

static bool sector_write(const void *data, size_t len) {
    return usable() && flashslot_write(FLASHOP_SHRED, OFFSET, data, len) &&
           (!len || !memcmp(sector(), data, len));
}

// --- the start --------------------------------------------------------------------------------------------

void shred_board_early(void) {
    uint8_t head[16];
    if (!usable())
        return;
    memcpy(head, sector(), sizeof(head));
    pending = shredrec_looks(head, &wanted);
}

bool shred_board_pending(void) { return pending; }

uint64_t shred_board_pages(void) {
    if (!pending)
        return 0;
    // The root secret's, the lock words' (secure_board_pages() says why both), and for `lock` the flags'.
    uint64_t pages = 1ull << 62 | 1ull << 63 | (wanted & SHRED_LOCK ? 1ull << 1 : 0);
    for (unsigned i = 0; i < ROOTOTP_PAGES; i++)
        pages |= 1ull << (ROOTOTP_FIRST_PAGE + i);
    return pages;
}

static void zero(uintptr_t from, uintptr_t to) {
    for (volatile uint32_t *p = (volatile uint32_t *)((from + 3u) & ~3u); (uintptr_t)(p + 1) <= to; p++) {
        *p = 0;
        if (!((uintptr_t)p & 0xffffu))
            wdog_feed();
    }
}

void shred_board_memory(void) {
    extern char __HeapLimit;
    zero((uintptr_t)sbrk(0), (uintptr_t)&__HeapLimit);
#if SOS_BOARD_PLUS2
    extern char __psram_end__;
    if (psram_is_available())
        zero((uintptr_t)&__psram_end__, XIP_BASE + 0x01000000u + psram_get_size());
    xip_cache_clean_all();              // the last of it to the chip
#endif
}

bool shred_board_decide(void) {
    have_key = keyprov_derive(KEYPROV_SHRED, key);
    if (!pending)
        return false;
    uint8_t rec[SHREDREC_LEN];
    memcpy(rec, sector(), sizeof(rec));
    shredrec_board_t b = { rootsource() == ROOTSRC_OTP, consoleonly(), have_key ? key : NULL };
    if (shredrec_counts(rec, &b, &secure_board_root_ops.reader))
        return true;
    pending = false;
    otplock_boot(keymode_wanted() ? keymode_pages() : 0);
    log_msg(SOS_LOG_AUTH | SOS_LOG_ERR, "shred: a record that this board didn't write was in flash: erased, "
                                        "nothing else was done");
    (void)sector_write(NULL, 0);
    return false;
}

// --- shredrun's board -----------------------------------------------------------------------------------------

static const shell_io_t *console;
static void say(const char *s) {
    if (console)
        console->write(NULL, s, (int)strlen(s));
}

static bool is_blank(uint32_t offset) {
    const uint8_t *p = flashlayout_ptr(offset);
    for (unsigned i = 0; i < FLASH_SECTOR_SIZE; i++)
        if (p[i] != 0xff)
            return false;
    return true;
}

static bool erase_at(uint32_t offset) {
    wdog_feed();
    return flashslot_write(FLASHOP_SHRED, offset, NULL, 0) && is_blank(offset);
}

// The copies of programs' code: by what is in the flash, not by any list. Up to 75 s. Also in an image that makes none: the one
// before it may have.
static bool erase_code(void) {
    bool all = true;
#if PICO_FLASH_SIZE_BYTES >= CODEFLASH_END
    for (uint32_t at = CODEFLASH_OFFSET; at < CODEFLASH_END; at += FLASH_SECTOR_SIZE) {
        wdog_feed();
        if (!is_blank(at) && !erase_at(at))
            all = false;
    }
#endif
    return all;
}

static bool both(unsigned id) {
    bool a = erase_at(FLASHLAYOUT_SECTOR_FROM_END(SETREC_SECTOR_FROM_END(id, 0)));
    return erase_at(FLASHLAYOUT_SECTOR_FROM_END(SETREC_SECTOR_FROM_END(id, 1))) && a;
}

static bool erase(void *ctx, shred_area_t area) {
    (void)ctx;
    switch (area) {
    case SHRED_ROOT:      return erase_at(FLASHLAYOUT_ROOT_OFFSET);
    case SHRED_IDENTITY:  return both(SETREC_IDENTITY);
    case SHRED_SYSTEM:    return both(SETREC_SYSTEM);
    case SHRED_NETWORK:   return both(SETREC_NETWORK);
    case SHRED_FAILCOUNT: return erase_at(FLASHLAYOUT_FAIL_OFFSET);
    case SHRED_HISTORY:   return erase_at(FLASHLAYOUT_HISTORY_OFFSET);
    case SHRED_UPDATE: {
        bool all = erase_code();
#ifdef SOS_UPDATE_INSTALL
        bool a = erase_at(UPDRUN_FIRST_OFFSET), b = erase_at(UPDRUN_FLAG_OFFSET);
        all = erase_at(UPDRUN_RECORD_OFFSET) && a && b && all;
#endif
        return all;
    }
    case SHRED_AREAS:     break;
    }
    return false;
}

static bool record(void *ctx, const uint8_t rec[SHREDREC_LEN]) { (void)ctx; return sector_write(rec, SHREDREC_LEN); }
static void memory(void *ctx) { (void)ctx; }    // shred_board_memory(), before anything used it
static bool is_console_only(void *ctx) { (void)ctx; return consoleonly(); }
static void set_fence(void *ctx, bool (*allowed)(unsigned, uint32_t, uint32_t)) { (void)ctx; otpwrite_open(allowed); }

static void card_headers(void *ctx) {
    (void)ctx;
#if SOS_HAVE_FILES
    (void)sdcard_shred_headers();       // finish() does them again
#endif
}
static shred_card_t card(void *ctx, bool full) {
    (void)ctx;
#if SOS_HAVE_FILES
    fs_init(&fs_ext4_backend);          // a hold asks it to let go of the card
    return sdcard_shred(full, say);
#else
    (void)full;
    return SHRED_CARD_NONE;
#endif
}

static const shredrun_ops_t ops = {
    NULL, record, erase, card_headers, card, memory, &secure_board_root_ops, &otpwrite_ops, set_fence,
    is_console_only, say,
};

// --- the end of a board -------------------------------------------------------------------------------------------

// From SRAM: the code it would return to is gone.
static void __attribute__((noreturn)) __no_inline_not_in_flash_func(erase_all)(void) {
    (void)save_and_disable_interrupts();
    for (uint32_t at = 0; at < PICO_FLASH_SIZE_BYTES; at += FLASH_BLOCK_SIZE) {
        watchdog_hw->load = 0xffffffu;
        flash_range_erase(at, FLASH_BLOCK_SIZE);
    }
    for (;;)
        watchdog_hw->load = 0xffffffu;
}

// --- the report -----------------------------------------------------------------------------------------------------

static const uint8_t report_magic[8] = { 'S', 'O', 'S', 's', 'h', 'r', 'd', 'R' };
typedef struct {
    uint8_t magic[8];
    uint8_t areas_failed, otp_shredded, secret_left, otp_failed, card, new_secret, locked_out, full;
} saved_t;
_Static_assert(sizeof(saved_t) == 16 && SHRED_AREAS <= 8, "one byte each");

static void report_save(const shred_report_t *r) {
    saved_t s = { .areas_failed = (uint8_t)r->areas_failed, .otp_shredded = (uint8_t)r->otp.shredded,
                  .secret_left = r->otp.secret_left, .otp_failed = (uint8_t)r->otp.failed,
                  .card = (uint8_t)r->card, .new_secret = r->new_secret, .locked_out = r->locked_out,
                  .full = !!(r->flags & SHRED_FULL) };
    memcpy(s.magic, report_magic, sizeof(s.magic));
    if (!sector_write(&s, sizeof(s)))
        (void)sector_write(NULL, 0);
}

void shred_board_report(void) {
    static const char *const cards[] = { "no card answered: IF ONE WAS IN, IT STILL HOLDS ITS DATA", "the card was erased",
                                         "PARTS OF THE CARD STILL HOLD DATA", "THE CARD COULDN'T BE ERASED" };
    saved_t s;
    if (!usable())
        return;
    memcpy(&s, sector(), sizeof(s));
    if (memcmp(s.magic, report_magic, sizeof(s.magic)) || settings_console_has_password())
        return;
    bool bad = s.areas_failed || s.secret_left || s.otp_failed || s.locked_out || s.card != SHRED_CARD_DONE;
    log_msg(SOS_LOG_AUTH | (bad ? SOS_LOG_ERR : SOS_LOG_NOTICE),
            "shred: this board was shredded: flash %s; root secret in OTP %s; %s%s%s",
            s.areas_failed ? "FAILED IN PART" : "erased",
            s.secret_left ? "STILL THERE" : s.otp_failed ? "overwritten but for some bits"
            : s.otp_shredded ? "overwritten" : "none",
            s.card < sizeof(cards) / sizeof(cards[0]) ? cards[s.card] : "?",
            s.full && s.card == SHRED_CARD_DONE ? ", every sector overwritten" : "",
            s.locked_out ? "; NO NEW ROOT SECRET COULD BE WRITTEN" : "");
}

// --- all of it ----------------------------------------------------------------------------------------------------------

void shred_board_restart(void) {
    watchdog_reboot(0, 0, 0);           // not wdog_reboot(): it would write the logs to the card
    for (;;)
        tight_loop_contents();
}

// Something didn't take that the next start may do: the record stays.
// Said again every 10 s, for a terminal that comes later.
static void __attribute__((noreturn)) wait_unplugged(const char *why, const char *text) {
    for (unsigned n = 0;; n++) {
        if (n % 1000 == 0) {
            say(why);
            say(text);
            say(" Unplug it and plug it in to try again. That\nerases the card in the slot again: put no "
                "other one in.\n");
        }
        wdog_feed();
        sleep_ms(10);
    }
}

void shred_board_finish(const shell_io_t *io) {
    shred_report_t r;
    console = io;
    flashop_hold(false);                // nothing is left that an older image needs
    say("\nSHRED: destroying what this board keeps. Don't unplug it.\n");
    shredrun_finish(&ops, wanted, &r);
    otpwrite_open(NULL);
    if (wanted & SHRED_LOCK) {
        if (!r.lock_failed) {
            say("This board is finished. Nothing brings it back.\n");
            sleep_ms(200);              // for the line to go out
            erase_all();
        }
        wait_unplugged(r.lock_failed, ".\nThe data is gone, but the board still starts.");
    }
    if (r.again) {
        char text[SHREDRUN_WAITING_MAX];
        shredrun_waiting(text, &r, health_gate(HEALTH_GATE_KEYS));
        wait_unplugged("", text);
    }
    report_save(&r);
    say(shredrun_ending(&r));
    sleep_ms(200);
    shred_board_restart();
}

// --- the command ----------------------------------------------------------------------------------------------------------

static unsigned blank_pages(void) {
    unsigned n = 0;
    for (unsigned i = 0; i < ROOTOTP_PAGES; i++)
        n += roototp_page(&secure_board_root_ops.reader, i) == ROOTOTP_BLANK;
    return n;
}

void shred_board_facts(shred_board_facts_t *f) {
    *f = (shred_board_facts_t){ .secret_page = -1 };
    if (rootsource() == ROOTSRC_OTP) {
        unsigned page = ROOTOTP_FIRST_PAGE + rootsource_otp_index();
        f->secret_page = (int)page;
        f->secret_stays = !roototp_secure_can_write(otpread_raw(SECURE_LOCK1_ROW(page)));
        f->last_page = consoleonly() && !f->secret_stays && blank_pages() == 1;
    }
}

const char *shred_board_refused(unsigned flags) {
    if (!usable())
        return "the firmware image reaches into the flash sector it needs";
    if (settings_console_password_unknown())
        return "the console password can't be checked on this board";
    if (!settings_console_has_password())
        return "set a console password first (`setup` or `passwd`, at the console)";
    if (!have_key)
        return "this board has no root secret";
    shred_board_facts_t f;
    shred_board_facts(&f);
    if (!(flags & SHRED_LOCK) && consoleonly() && !f.secret_stays && blank_pages() == 0)
        return "no OTP page is left for a new root secret, and without one the board is locked out: only "
               "`shred lock` runs";
    if (!(flags & SHRED_LOCK) && consoleonly() && !f.secret_stays && health_gate(HEALTH_GATE_KEYS))
        return "the board needs a new root secret afterwards, and can't make one: a self-check failed (see "
               "`health`). Only `shred lock` runs";
    return NULL;
}

bool shred_board_begin(unsigned flags) {
    uint8_t rec[SHREDREC_LEN];
    return have_key && shredrec_make(rec, flags, key) && shredrun_begin(&ops, rec);
}

unsigned shred_board_ssh_tries(void) {
    if (!usable())
        return SHRED_SSH_TRIES;
    uint8_t v = *(const volatile uint8_t *)(sector() + TRIES_PAGE * FLASH_PAGE_SIZE);
    return (unsigned)__builtin_popcount((uint8_t)~v);
}

static void program_tries(void *page) {
    flash_range_program(OFFSET + TRIES_PAGE * FLASH_PAGE_SIZE, page, FLASH_PAGE_SIZE);
}

bool shred_board_ssh_count(void) {
    uint8_t page[FLASH_PAGE_SIZE];
    unsigned n = shred_board_ssh_tries() + 1;
    memset(page, 0xff, sizeof(page));
    page[0] = n < 8 ? (uint8_t)(0xffu << n) : 0;
    return usable() && flashop_run(FLASHOP_SHRED, program_tries, page) && shred_board_ssh_tries() >= n;
}

void shred_board_ssh_clear(void) {
    if (usable() && !pending && shred_board_ssh_tries())
        (void)sector_write(NULL, 0);
}
