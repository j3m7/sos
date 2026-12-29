// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The checks of stored state on the board (core/statecheck.h, docs/design/health.md §9.3): each
// step gathers what its check reads and hands it to statecheck.c's judging. They read only:
// nothing here writes flash, OTP or the card, or mounts a card.
//
// - config: each settings record through settings.c's store (the seal key it holds for saves; nothing
//   is derived again), one record per step: an AES-GCM open of up to 2.8 KB and two CRCs, a few
//   milliseconds. Two copies that are the same are opened once.
// - rootsecret: what rootsource_init() recorded at boot, the soft-lock register of the
//   secret's OTP page, and on an open board the in-place check of the flash record that
//   `rootsecret` runs. No OTP row is read.
// - otp: the named rows of statecheck.h only (CRIT1, BOOT_FLAGS1, the boot key slots), through
//   otpread.h's unguarded aliases, which can't write and don't fault; never the root secret's
//   pages. The running image's key hashed as `bootkey` does.
// - failcount: the sector in place.
// The hostkey and card checks are their subsystems' (ssh/hostkey_check.c, files/card_check.c;
// docs/design/build-features.md §4.3); the state dump still prints their lines in this order.

#include "core/statecheck.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "hardware/regs/otp_data.h"
#include "pico/stdlib.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include "core/consoleonly.h"
#include "core/failflash.h"
#include "core/heaptag.h"
#include "core/logfile.h"
#include "core/otplock.h"
#include "core/otpread.h"
#include "core/rootflash.h"
#include "core/rootsource.h"
#include "core/setrecords.h"
#include "core/settings.h"
#include "core/slot.h"
#include "ssh/hostkey_check.h"
#if SOS_HAVE_FILES
#include "files/card_check.h"
#endif

_Static_assert(STATECHECK_CRIT1_ROW == OTP_DATA_CRIT1_ROW &&
               STATECHECK_CRIT1_ROW + STATECHECK_CRIT1_COPIES - 1 == OTP_DATA_CRIT1_R7_ROW &&
               STATECHECK_FLAGS1_ROW == OTP_DATA_BOOT_FLAGS1_ROW &&
               STATECHECK_FLAGS1_ROW + STATECHECK_FLAGS1_COPIES - 1 == OTP_DATA_BOOT_FLAGS1_R2_ROW &&
               STATECHECK_BOOTKEY_ROW == OTP_DATA_BOOTKEY0_0_ROW &&
               STATECHECK_BOOTKEY_ROW + STATECHECK_BOOTKEY_ROWS - 1 == OTP_DATA_BOOTKEY3_15_ROW,
               "statecheck.h names the SDK's rows");
_Static_assert(STATECHECK_BOOTKEY_ROW + STATECHECK_BOOTKEY_ROWS <= ROOTOTP_ROW(0, 0),
               "the otp check stays below the root secret's pages");
_Static_assert(STATECHECK_SECURE_BOOT == OTP_DATA_CRIT1_SECURE_BOOT_ENABLE_BITS &&
               STATECHECK_SECURE_DEBUG_DISABLE == OTP_DATA_CRIT1_SECURE_DEBUG_DISABLE_BITS &&
               STATECHECK_DEBUG_DISABLE == OTP_DATA_CRIT1_DEBUG_DISABLE_BITS &&
               STATECHECK_CRIT1_FLAGS == (OTP_DATA_CRIT1_SECURE_BOOT_ENABLE_BITS |
                                          OTP_DATA_CRIT1_SECURE_DEBUG_DISABLE_BITS |
                                          OTP_DATA_CRIT1_DEBUG_DISABLE_BITS |
                                          OTP_DATA_CRIT1_BOOT_ARCH_BITS |
                                          OTP_DATA_CRIT1_GLITCH_DETECTOR_ENABLE_BITS |
                                          OTP_DATA_CRIT1_GLITCH_DETECTOR_SENS_BITS) &&
               STATECHECK_KEY_VALID == OTP_DATA_BOOT_FLAGS1_KEY_VALID_BITS &&
               STATECHECK_KEY_INVALID == OTP_DATA_BOOT_FLAGS1_KEY_INVALID_BITS,
               "statecheck.h names the SDK's bits");

// --- config ----------------------------------------------------------------------------------

// The records read so far, one for each step. One check runs at a time (health.c), so one copy does;
// *state points at the next while the check is part-way.
static statecheck_config_t config_seen;
static statecheck_record_t *const config_records[] = {&config_seen.identity, &config_seen.system,
                                                      &config_seen.network};
_Static_assert(SETREC_IDENTITY == 1 && SETREC_SYSTEM == 2 && SETREC_NETWORK == 3, "in that order");

health_step_t statecheck_config_step(void **state, bool cancel, health_result_t *out) {
    statecheck_record_t *const *at = (statecheck_record_t *const *)*state;
    unsigned i = at ? (unsigned)(at - config_records) : 0;
    *state = NULL;
    if (cancel)
        return HEALTH_DONE;
    if (i == 0) {
        memset(&config_seen, 0, sizeof(config_seen));
        config_seen.persistent = settings_persistent();
    }
    if (config_seen.persistent) {
        statecheck_record_t *r = config_records[i];
        r->status = settings_record_check(i + 1, &r->info);
        r->stuck = settings_record_stuck(i + 1);
        if (++i < count_of(config_records)) {
            *state = (void *)(uintptr_t)&config_records[i];
            return HEALTH_MORE;
        }
    }
    statecheck_judge_config(&config_seen, out);
    return HEALTH_DONE;
}

// --- rootsecret ------------------------------------------------------------------------------

static void root_gather(statecheck_root_t *r) {
    memset(r, 0, sizeof(*r));
    r->source = rootsource();
    r->found = rootsource_otp_found();
    r->page = ROOTOTP_FIRST_PAGE + rootsource_otp_index();
    rootsource_otp_detail(&r->secret_ok, &r->locks_ok, &r->open_page);
    r->soft_locked = rootsource_otp_soft_locked();
    r->console_only = consoleonly();
    if (r->source == ROOTSRC_FLASH) {
        r->flash_usable = rootflash_usable();
        r->flash_state = rootflash_state();
        r->flash_degraded = rootflash_degraded();
    }
}

health_step_t statecheck_root_step(void **state, bool cancel, health_result_t *out) {
    (void)state;
    if (!cancel) {
        statecheck_root_t r;
        root_gather(&r);
        statecheck_judge_root(&r, out);
    }
    return HEALTH_DONE;
}

// --- otp -------------------------------------------------------------------------------------

// The running image's boot key hash, as `bootkey` finds it.
static bool image_key_hash(uint8_t hash[BOOTKEY_HASH_LEN]) {
    size_t len;
    const uint8_t *image = slot_running_image(XIP_BASE, &len);
    const uint8_t *pubkey;
    return bootkey_image_pubkey(image, len, &pubkey) == BOOTKEY_IMAGE_SIGNED &&
           wc_Sha256Hash(pubkey, BOOTKEY_PUBKEY_LEN, hash) == 0;
}

// Only the rows statecheck.h names (all below 0x0c0), through the read aliases.
static void otp_gather(statecheck_otp_t *o) {
    memset(o, 0, sizeof(*o));
    otpread_status_t st;
    otpread_status(&st);
    o->latched = st.latched;
    for (unsigned i = 0; i < STATECHECK_CRIT1_COPIES; i++)
        o->crit1[i] = otpread_raw(STATECHECK_CRIT1_ROW + i);
    for (unsigned i = 0; i < STATECHECK_FLAGS1_COPIES; i++)
        o->flags1[i] = otpread_raw(STATECHECK_FLAGS1_ROW + i);
    for (unsigned i = 0; i < STATECHECK_BOOTKEY_ROWS; i++) {
        o->key_raw[i] = otpread_raw(STATECHECK_BOOTKEY_ROW + i);
        o->key_ecc[i] = otpread_ecc(STATECHECK_BOOTKEY_ROW + i);
    }
    o->image_signed = image_key_hash(o->image_hash);
    o->writable = !otplock_ok(&o->writable_page);
    o->skippable = !otplock_bootdis_ok();
#ifdef NDEBUG
    o->release = true;                  // the release and size presets (Release, MinSizeRel)
#endif
}

health_step_t statecheck_otp_step(void **state, bool cancel, health_result_t *out) {
    (void)state;
    if (!cancel) {
        static statecheck_otp_t o;      // 400 bytes: kept off the stack
        otp_gather(&o);
        statecheck_judge_otp(&o, out);
    }
    return HEALTH_DONE;
}

// --- failcount -------------------------------------------------------------------------------

static void failcount_gather(statecheck_failcount_t *f) {
    memset(f, 0, sizeof(*f));
    f->usable = failflash_usable();
    failcount_inspect(failflash_sector(), &f->info);
    f->count = failflash_count();
    f->sudo_count = failflash_sudo_count();
}

health_step_t statecheck_failcount_step(void **state, bool cancel, health_result_t *out) {
    (void)state;
    if (!cancel) {
        statecheck_failcount_t f;
        failcount_gather(&f);
        statecheck_judge_failcount(&f, out);
    }
    return HEALTH_DONE;
}

// --- health state-dump -----------------------------------------------------------------------

#ifdef SOS_TEST_COMMANDS
#define DUMP_LINE 256               // the shell wraps it (statecheck_wrap())

__attribute__((format(printf, 3, 4)))
static void dump(health_print_fn print, void *arg, const char *fmt, ...) {
    char line[DUMP_LINE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    print(arg, line);
}

static void dump_config(health_print_fn print, void *arg) {
    static const char *const name[] = {"identity", "system", "network"};
    static const char *const kind[] = {"empty", "damaged", "unopened", "untried", "newer", "plain",
                                       "good"};
    static const char *const status[] = {"ok", "never saved", "damaged", "newer", "untried"};
    _Static_assert(SETREC_COPY_GOOD + 1 == count_of(kind) && SETREC_UNTRIED + 1 == count_of(status),
                   "a name for each");
    if (!settings_persistent()) {
        dump(print, arg, "config: flash not usable (the image overlaps the settings)");
        return;
    }
    for (unsigned i = 0; i < count_of(name); i++) {
        setrec_info_t info;
        uint64_t t0 = time_us_64();
        setrec_status_t st = settings_record_check(i + 1, &info);
        unsigned us = (unsigned)(time_us_64() - t0);
        dump(print, arg, "config %s: %s, copy 1 %s, copy 2 %s, in use %d, rev %lu%s%s  (%u us)",
             name[i], status[st], kind[info.copy[0]], kind[info.copy[1]], info.use + 1,
             (unsigned long)info.seq, info.unequal ? ", unequal" : "",
             settings_record_stuck(i + 1) ? ", stuck" : "", us);
    }
}

static void dump_root(health_print_fn print, void *arg) {
    statecheck_root_t r;
    root_gather(&r);
    static const char *const src[] = {"OTP", "flash", "none"};
    static const char *const found[] = {"found", "none yet", "exhausted", "can't read",
                                        "bad marker"};
    dump(print, arg, "rootsecret: source %s; OTP: %s, page %u, secret ok %d, list locked %d "
         "(open page %u), soft lock %d; console-only %d",
         src[r.source], found[r.found], r.page, r.secret_ok, r.locks_ok, r.open_page,
         r.soft_locked, r.console_only);
    if (r.source == ROOTSRC_FLASH)
        dump(print, arg, "rootsecret: flash usable %d, state %d, degraded %d", r.flash_usable,
             r.flash_state, r.flash_degraded);
}

static void dump_otp(health_print_fn print, void *arg) {
    static statecheck_otp_t o;
    uint64_t t0 = time_us_64();
    otp_gather(&o);
    unsigned us = (unsigned)(time_us_64() - t0);
    dump(print, arg, "otp: latched CRITICAL 0x%08lx; read in %u us (rows 0x%03x-0x%03x, "
         "0x%03x-0x%03x, 0x%03x-0x%03x only)", (unsigned long)o.latched, us,
         STATECHECK_CRIT1_ROW, STATECHECK_CRIT1_ROW + STATECHECK_CRIT1_COPIES - 1,
         STATECHECK_FLAGS1_ROW, STATECHECK_FLAGS1_ROW + STATECHECK_FLAGS1_COPIES - 1,
         STATECHECK_BOOTKEY_ROW, STATECHECK_BOOTKEY_ROW + STATECHECK_BOOTKEY_ROWS - 1);
    char line[DUMP_LINE];
    int n = snprintf(line, sizeof(line), "otp: CRIT1");
    for (unsigned i = 0; i < STATECHECK_CRIT1_COPIES && n > 0 && (size_t)n < sizeof(line); i++)
        n += snprintf(line + n, sizeof(line) - (size_t)n, " %06lx", (unsigned long)o.crit1[i]);
    print(arg, line);
    dump(print, arg, "otp: BOOT_FLAGS1 %06lx %06lx %06lx", (unsigned long)o.flags1[0],
         (unsigned long)o.flags1[1], (unsigned long)o.flags1[2]);
    uint32_t flags = bootkey_vote(o.flags1, STATECHECK_FLAGS1_COPIES, 2);
    for (unsigned s = 0; s < BOOTKEY_SLOTS; s++) {
        uint8_t hash[BOOTKEY_HASH_LEN];
        bootkey_slot_hash(o.key_ecc + s * BOOTKEY_SLOT_ROWS, hash);
        unsigned bad = 0, corrected = 0, unreadable = 0;
        for (unsigned k = 0; k < BOOTKEY_SLOT_ROWS; k++) {
            unsigned i = s * BOOTKEY_SLOT_ROWS + k;
            statecheck_row_t rr = statecheck_otp_row(o.key_raw[i], o.key_ecc[i]);
            bad += rr == STATECHECK_ROW_ECC_MISMATCH;
            corrected += rr == STATECHECK_ROW_CORRECTED;
            unreadable += rr == STATECHECK_ROW_UNREADABLE;
        }
        unsigned dev = statecheck_dev_key(hash);
        dump(print, arg, "otp: slot %u %02x%02x%02x%02x%02x%02x%02x%02x.. valid %u invalid %u "
             "%s; rows: %u ECC mismatch, %u corrected, %u unreadable", s, hash[0], hash[1],
             hash[2], hash[3], hash[4], hash[5], hash[6], hash[7], (unsigned)(flags >> s & 1u),
             (unsigned)(flags >> (STATECHECK_KEY_INVALID_LSB + s) & 1u),
             dev == 1 ? "dev key 1" : dev == 2 ? "dev key 2" : "-", bad, corrected, unreadable);
    }
    dump(print, arg, "otp: image signed %d, key %02x%02x%02x%02x%02x%02x%02x%02x..; build %s",
         o.image_signed, o.image_hash[0], o.image_hash[1], o.image_hash[2], o.image_hash[3],
         o.image_hash[4], o.image_hash[5], o.image_hash[6], o.image_hash[7],
         o.release ? "release (NDEBUG)" : "debug");
}

static void dump_failcount(health_print_fn print, void *arg) {
    statecheck_failcount_t f;
    failcount_gather(&f);
    static const char *const st[] = {"no sector", "erased", "marker", "other"};
    dump(print, arg, "failcount: usable %d, sector %s, attempts %u, cleared %u, stray %d, "
         "cleared over %d; count (RAM included) %u of capacity %u; sudo: attempts %u, cleared %u, "
         "bad %d, count %u", f.usable, st[f.info.state],
         f.info.attempts, f.info.cleared, f.info.stray, f.info.cleared_over, f.count,
         (unsigned)FAILCOUNT_CAPACITY, f.info.sudo_attempts, f.info.sudo_cleared, f.info.sudo_bad,
         f.sudo_count);
}



void statecheck_board_dump(health_print_fn print, void *arg) {
    dump_config(print, arg);
    dump_root(print, arg);
    dump_otp(print, arg);
    dump_failcount(print, arg);
    hostkey_check_dump(print, arg);
#if SOS_HAVE_FILES
    card_check_dump(print, arg);
#endif
}
#endif
