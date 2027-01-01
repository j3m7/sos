// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez

#include "core/updrun.h"

#include <stdio.h>
#include <string.h>

#include "pico.h"
#include "boot/bootrom_constants.h"
#include "hardware/flash.h"
#include "hardware/structs/pads_qspi.h"
#include "hardware/structs/qmi.h"
#include "hardware/xip_cache.h"
#include "pico/bootrom.h"
#include "pico/stdlib.h"

#include "core/flashlayout.h"
#include "core/flashop.h"
#include "core/flashslot.h"
#include "core/health.h"
#include "core/heaptag.h"
#include "core/log.h"
#include "core/loopwake.h"
#include "core/resetwhy.h"
#include "core/setrecords.h"
#include "core/settings.h"
#include "core/updimg.h"
#include "core/version.h"
#include "core/wdog.h"
#include "net/wifi.h"
#include "net/wifi_ap.h"
#include "ssh/hostkey.h"
#include "ssh/sshd.h"

#define SECTOR FLASH_SECTOR_SIZE
#define RETRY_MS 10000u                 // after a confirmation that couldn't be done

_Static_assert(SLOT_B_OFFSET + SLOT_SIZE <= UPDRUN_FIRST_OFFSET, "kept outside the slots");
_Static_assert(UPDRUN_RECORD_OFFSET + SECTOR <= FLASHLAYOUT_LOWEST_OFFSET, "and the stores");
_Static_assert(UPDIMG_HEAD == SECTOR, "an image's head is a sector");

static bool on_trial;
static bool damaged;                    // confirming left the sector wrong: only this run is left
static uint32_t flag_at;                // the byte with the running image's flag, in flash
static uint64_t loop_from_us;           // when the main loop started
static uint64_t try_again_us;
static uint8_t had;                     // UPDTRIAL_HAD_*, on trial

bool updrun_on_trial(void) { return on_trial; }
bool updrun_damaged(void) { return damaged; }

const char *updrun_no_restart(void) {
    return damaged ? "the firmware in flash is damaged, and a restart might find none: flash the "
                     "board over USB" : NULL;
}

static uint32_t offset_of(slot_id_t slot) {
    return slot == SLOT_B ? SLOT_B_OFFSET : SLOT_A_OFFSET;
}

// --- the record ---------------------------------------------------------------------------------

bool updrun_record(updtrial_record_t *r) {
    uint8_t raw[UPDTRIAL_RECORD_LEN];
    memcpy(raw, flashlayout_ptr(UPDRUN_RECORD_OFFSET), sizeof(raw));
    return updtrial_decode(raw, r);
}

static bool record_write(const updtrial_record_t *r) {
    uint8_t raw[UPDTRIAL_RECORD_LEN];
    updtrial_encode(r, raw);
    if (flashslot_write(FLASHOP_UPDATE, UPDRUN_RECORD_OFFSET, raw, sizeof(raw)) &&
        !memcmp(flashlayout_ptr(UPDRUN_RECORD_OFFSET), raw, sizeof(raw)))
        return true;
    log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "update: its record couldn't be written");
    return false;
}

static void record_outcome(updtrial_outcome_t outcome, const char *reason) {
    updtrial_record_t r;
    if (!updrun_record(&r)) {
        memset(&r, 0, sizeof(r));
        snprintf(r.version, sizeof(r.version), "%s", sos_version);
    }
    r.slot = slot_running() == SLOT_B;
    r.outcome = outcome;
    r.reported = false;
    snprintf(r.reason, sizeof(r.reason), "%s", reason);
    record_write(&r);
}

bool updrun_forget_kept(void) {
    return flashslot_write(FLASHOP_UPDATE, UPDRUN_FIRST_OFFSET, NULL, 0) &&
           flashslot_write(FLASHOP_UPDATE, UPDRUN_FLAG_OFFSET, NULL, 0);
}

// --- boot ---------------------------------------------------------------------------------------

void updrun_boot(void) {
    slot_id_t at = slot_running();
    if (at != SLOT_A && at != SLOT_B)
        return;
    // Its flag says that the next boot won't start it. The boot ROM says the same another way: it
    // still has something to confirm.
    boot_info_t boot;
    uint32_t block = updimg_last_block(slot_bytes(at), SLOT_SIZE);
    flag_at = block ? offset_of(at) + block + UPDIMG_FLAG_IN : 0;
    on_trial = (flag_at && (*flashlayout_ptr(flag_at) & UPDIMG_FLAG)) ||
               (rom_get_boot_info(&boot) &&
                (boot.tbyb_and_update_info & BOOT_TBYB_AND_UPDATE_FLAG_BUY_PENDING));
    flashop_hold(on_trial);
    if (on_trial)
        log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "update: this firmware is on trial in slot %c: kept "
                "once it has proved itself, or given up after %u minutes", at == SLOT_B ? 'B' : 'A',
                (unsigned)(UPDTRIAL_DEADLINE_MS / 60000u));
    updtrial_record_t r;
    had = on_trial && updrun_record(&r) ? r.had : 0;
    if (!on_trial && updrun_record(&r) && updtrial_undone(&r, at == SLOT_B)) {
        // Without a reason of its own, the image stopped: the reset's is the answer.
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "update: SOS %s was undone (%s%s); this is the "
                "firmware from before", r.version, r.reason[0] ? "" : "last reset: ",
                r.reason[0] ? r.reason : resetwhy_text());
        if (!r.reason[0])
            snprintf(r.reason, sizeof(r.reason), "%s", resetwhy_text());
        r.reported = true;
        record_write(&r);
    }
}

// The settings were there and can't be used. Not known for now (no memory, say) is another matter;
// without the identity the system record can't be tried at all, and that one is lost.
static bool unread(void) {
    setrec_status_t id = settings_record(SETREC_IDENTITY, NULL);
    return !settings_readable() && id != SETREC_UNTRIED &&
           (id != SETREC_OK || settings_record(SETREC_SYSTEM, NULL) != SETREC_UNTRIED);
}

// Settings that the image before couldn't read either are no fault of this one's.
static bool config_read(void) {
    return settings_readable() || (had & UPDTRIAL_HAD_UNREAD);
}

// Does the running image find less than `had` says: no owner secret, or no network record that can be
// used? Nobody may keep such an image, by hand neither: what it saves would be another owner's.
static bool lost_config(void) {
    return (had & UPDTRIAL_HAD_CONFIG) && (!config_read() || !settings_has_owner_secret());
}

static bool lost_network(void) {
    return (had & UPDTRIAL_HAD_NETWORK) && settings_record(SETREC_NETWORK, NULL) != SETREC_OK;
}

// --- confirming ---------------------------------------------------------------------------------

void __real_flash_range_program(uint32_t flash_offs, const uint8_t *data, size_t count);

typedef struct {
    rom_connect_internal_flash_fn connect;
    rom_flash_exit_xip_fn exit_xip;
    rom_explicit_buy_fn buy;
    uint32_t sector;                    // the one with the flag, in flash
    const void *want;                   // how it must read afterwards
    uint8_t *work;                      // the ROM's
    int rc;
    unsigned repairs;
    bool right;
} confirm_t;

#define REPAIRS_MAX 3u

static bool __no_inline_not_in_flash_func(reads_right)(const confirm_t *c) {
    const volatile uint32_t *is = (const volatile uint32_t *)
                                  (XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE + c->sector);
    const volatile uint32_t *want = c->want;
    for (unsigned i = 0; i < SECTOR / 4; i++)
        if (is[i] != want[i])
            return false;
    return true;
}

// The boot ROM's explicit_buy(), as docs/design/ota.md §7 has it. The sector it rewrites may hold
// code, so nothing in flash is run, or read but to compare, until it reads right: this and all it
// calls until then is in RAM or in the ROM, and so are the stack and both buffers. The PSRAM is away
// too. Interrupts are off and core 1 is stopped (core/flashop.h).
static void __no_inline_not_in_flash_func(confirm)(void *param) {
    confirm_t *c = param;
    uint32_t pads[count_of(pads_qspi_hw->io)];
    xip_cache_clean_all();              // what the PSRAM hasn't been given yet
    for (unsigned i = 0; i < count_of(pads); i++)
        pads[i] = pads_qspi_hw->io[i];
    uint32_t timing = qmi_hw->m[0].timing, rfmt = qmi_hw->m[0].rfmt, rcmd = qmi_hw->m[0].rcmd;
#ifdef SOS_CODE_IN_FLASH
    uint32_t code[2] = { qmi_hw->atrans[2], qmi_hw->atrans[3] };       // core/codeflash.c: core 1 may be in there
#endif
    __compiler_memory_barrier();
    // Both also empty the QMI's receive queue. With the byte that the SDK's PSRAM setup leaves in
    // it, the ROM reads each flash status one late, and programs a flash that is still erasing.
    c->connect();
    c->exit_xip();
    c->rc = c->buy(c->work, SECTOR);
    flash_start_xip();                  // flushes the cache; sets the PSRAM up again
    for (unsigned i = 0; i < count_of(pads); i++)
        pads_qspi_hw->io[i] = pads[i];
    qmi_hw->m[0].timing = timing;
    qmi_hw->m[0].rfmt = rfmt;
    qmi_hw->m[0].rcmd = rcmd;
#ifdef SOS_CODE_IN_FLASH
    qmi_hw->atrans[2] = code[0];
    qmi_hw->atrans[3] = code[1];
#endif
    __compiler_memory_barrier();
    (void)*(const volatile uint32_t *)XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE;
    // What it returned says nothing about the sector.
    while (!(c->right = reads_right(c)) && c->repairs < REPAIRS_MAX) {
        c->repairs++;
        flash_range_erase(c->sector, SECTOR);
        __real_flash_range_program(c->sector, c->want, SECTOR);
    }
    wdog_rearm();                       // the ROM turned it off. In flash: if the sector is still
                                        // wrong there is nothing better left to do
}

// The other slot's first sector, which the ROM may erase in confirming, for `update back`.
static bool keep_first(const uint8_t *other, uint8_t *buf) {
    if (!updrun_forget_kept())
        return false;
    memcpy(buf, other, SECTOR);
    return flashslot_write(FLASHOP_UPDATE, UPDRUN_FIRST_OFFSET, buf, SECTOR) &&
           !memcmp(flashlayout_ptr(UPDRUN_FIRST_OFFSET), buf, SECTOR);
}

static bool in_sram(const uint8_t *p) {
    return flashop_source_in_ram((uintptr_t)p, SECTOR, SRAM_BASE, SRAM_END);
}

static const char *keep_with(uint8_t *want, uint8_t *work) {
    slot_id_t at = slot_running(), other = at == SLOT_A ? SLOT_B : SLOT_A;
    if (!keep_first(slot_bytes(other), work))
        log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "update: the older firmware's first sector couldn't "
                "be copied: 'update back' won't work");
    confirm_t c = {
        .connect = (rom_connect_internal_flash_fn)rom_func_lookup(ROM_FUNC_CONNECT_INTERNAL_FLASH),
        .exit_xip = (rom_flash_exit_xip_fn)rom_func_lookup(ROM_FUNC_FLASH_EXIT_XIP),
        .buy = (rom_explicit_buy_fn)rom_func_lookup(ROM_FUNC_EXPLICIT_BUY),
        .sector = flag_at / SECTOR * SECTOR,
        .want = want,
        .work = work,
    };
    if (!c.connect || !c.exit_xip || !c.buy)
        return "the boot ROM can't do it";
    memcpy(want, flashlayout_ptr(c.sector), SECTOR);
    want[flag_at - c.sector] &= (uint8_t)~UPDIMG_FLAG;
    if (!flashop_run(FLASHOP_UPDATE, confirm, &c) && !c.right)
        return "flash couldn't be written";
    if (c.rc || c.repairs || !c.right)
        log_msg(SOS_LOG_KERN | (c.right ? SOS_LOG_WARNING : SOS_LOG_ERR), "update: the boot ROM's "
                "confirmation gave %d; the sector was written again %u times and is %s", c.rc,
                c.repairs, c.right ? "right" : "WRONG: don't restart, flash the board over USB");
    if (!c.right) {
        damaged = true;                 // read again it would give a wrong copy: not tried again
        return "the image's last sector is damaged";
    }
    // Of two images that can both start, slot A's does. So A's must not be left when it is B's that
    // was kept: the ROM has erased its first sector, unless it had lost track of that.
    if (at == SLOT_B && updimg_last_block(slot_bytes(SLOT_A), SLOT_SIZE) &&
        !flashslot_write(FLASHOP_UPDATE, SLOT_A_OFFSET, NULL, 0))
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "update: slot A couldn't be emptied: the next start is "
                "from there");
    return NULL;
}

const char *updrun_keep(const char *how) {
    if (!on_trial)
        return "nothing is on trial";
    if (damaged)
        return "the image's last sector is damaged: flash the board over USB";
    if (!flag_at)
        return "this image's trial flag can't be found";
    if (lost_config() || lost_network())
        return "this firmware can't read the settings the one before had; 'update back' returns to it";
    // The ROM and the flash's programming take these in SRAM only.
    uint8_t *want = heap_alloc(HEAP_FILES, SECTOR), *work = heap_alloc(HEAP_FILES, SECTOR);
    const char *err = want && work && in_sram(want) && in_sram(work) ? keep_with(want, work)
                                                                     : "out of memory";
    heap_release(HEAP_FILES, want);
    heap_release(HEAP_FILES, work);
    if (err) {
        log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "update: this firmware couldn't be confirmed: %s", err);
        return err;
    }
    on_trial = false;
    flashop_hold(false);
    record_outcome(UPDTRIAL_KEPT, "");
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "update: SOS %s is kept (%s)", sos_version, how);
    settings_after_trial();
    hostkey_after_trial();
    return NULL;
}

// --- the trial ----------------------------------------------------------------------------------

static updtrial_state_t state(void) {
    const sos_config_t *c = settings();
    updtrial_state_t s = {
        .up_ms = loop_from_us ? (time_us_64() - loop_from_us) / 1000u : 0,
        .health_ok = true,
        .config_ok = config_read() && !lost_config(),
        .network_ok = !lost_network(),
        .ssh_wanted = c->key_count || (had & UPDTRIAL_HAD_SSH),
        .ssh_listening = sshd_running(),
    };
    updtrial_wifi(&s, wifi_ap_on() && !wifi_ap_alone(), had & UPDTRIAL_HAD_WIFI, c->wifi[0].ssid[0] != '\0',
                  wifi_ap_on(), wifi_up(), wifi_network());
    for (unsigned i = 0; i < health_count(); i++) {
        const health_entry_t *e = health_entry(i);
        if (e->check->tier == HEALTH_BOOT && e->result.status == HEALTH_FAIL)
            s.health_ok = false;
    }
    return s;
}

unsigned updrun_time_left_s(const char **waits_for) {
    updtrial_state_t s = state();
    *waits_for = updtrial_waits_for(&s);
    return s.up_ms >= UPDTRIAL_DEADLINE_MS ? 0 : (unsigned)((UPDTRIAL_DEADLINE_MS - s.up_ms) / 1000u);
}

void updrun_give_up(const char *why) {
    log_msg(SOS_LOG_KERN | SOS_LOG_WARNING, "update: SOS %s is given up (%s): restarting into the "
            "firmware from before", sos_version, why);
    record_outcome(UPDTRIAL_GIVEN_UP, why);
    wdog_reboot();
}

void updrun_poll(void) {
    if (!on_trial || damaged)           // damaged: a restart might find nothing to start
        return;
    uint64_t now = time_us_64();
    if (!loop_from_us)
        loop_from_us = now;
    updtrial_state_t s = state();
    switch (updtrial_judge(&s)) {
    case UPDTRIAL_KEEP:
        if (now >= try_again_us && updrun_keep("it proved itself"))
            try_again_us = now + RETRY_MS * 1000u;
        if (on_trial && !damaged && s.up_ms >= UPDTRIAL_DEADLINE_MS)
            updrun_give_up("it couldn't be confirmed");
        break;
    case UPDTRIAL_GIVE_UP: {
        char why[sizeof(((updtrial_record_t *)0)->reason)];
        snprintf(why, sizeof(why), "still waiting for %s", updtrial_waits_for(&s));
        updrun_give_up(why);
    }
    case UPDTRIAL_WAIT:
        loop_due(loop_from_us +
                 1000ull * (s.up_ms < UPDTRIAL_KEEP_MS ? UPDTRIAL_KEEP_MS : UPDTRIAL_DEADLINE_MS));
        break;
    }
}

void updrun_start(slot_id_t slot, const char *version) {
    updtrial_record_t r = {.outcome = UPDTRIAL_STARTED, .slot = slot == SLOT_B};
    const sos_config_t *c = settings();
    // Also while `wifi ap set join on` still waits for this restart.
    bool joined = wifi_ap_on() ? wifi_up() : c->wifi[0].ssid[0] != '\0';
    r.had = (uint8_t)((settings_has_owner_secret() ? UPDTRIAL_HAD_CONFIG : 0u) |
                      (unread() ? UPDTRIAL_HAD_UNREAD : 0u) |
                      (joined ? UPDTRIAL_HAD_WIFI : 0u) |
                      (c->key_count ? UPDTRIAL_HAD_SSH : 0u) |
                      (settings_record(SETREC_NETWORK, NULL) == SETREC_OK ? UPDTRIAL_HAD_NETWORK
                                                                          : 0u));
    snprintf(r.version, sizeof(r.version), "%s", version);
    if (!record_write(&r))              // the trial would not know what this image had
        return;
    log_msg(SOS_LOG_KERN | SOS_LOG_NOTICE, "update: restarting into SOS %s in slot %c, on trial",
            version, slot == SLOT_B ? 'B' : 'A');
    wdog_reboot_update(offset_of(slot));
    log_msg(SOS_LOG_KERN | SOS_LOG_ERR, "update: the boot ROM refused the restart");
}
