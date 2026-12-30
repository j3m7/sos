// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See secure_board.h.

#include "core/secure_board.h"

#include <stdio.h>
#include <string.h>

#include "hardware/regs/addressmap.h"
#include "hardware/regs/otp_data.h"
#include "pico/unique_id.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/random.h>

#include "core/health.h"
#include "core/imgcheck.h"
#include "core/keyadd.h"
#include "core/log.h"
#include "core/otpread.h"
#include "core/otpwrite.h"
#include "core/rootsource.h"
#include "core/secureburn.h"
#include "core/settings.h"
#include "core/slot.h"
#include "core/statecheck.h"
#include "core/wdog.h"

_Static_assert(OTP_DATA_CRIT1_ROW == 0x40 && OTP_DATA_BOOT_FLAGS0_ROW == 0x48 &&
               OTP_DATA_CRIT1_SECURE_BOOT_ENABLE_BITS == 1u << 0 &&
               OTP_DATA_CRIT1_DEBUG_DISABLE_BITS == 1u << 2 &&
               OTP_DATA_BOOT_FLAGS0_DISABLE_WATCHDOG_SCRATCH_BITS == 1u << 16 &&
               SECURE_LOCK1_ROW(0) == OTP_DATA_PAGE0_LOCK1_ROW &&
               SECURE_LOCK1_ROW(1) == OTP_DATA_PAGE1_LOCK1_ROW &&
               SECURE_LOCK1_ROW(62) == OTP_DATA_PAGE62_LOCK1_ROW, "the rows of core/secureburn.c");

static secure_job_t job;
static bool in_key_mode;                // the root secret's pages are open, on a board that is

bool secure_board_on_already(void) {
    otpread_status_t st;
    otpread_status(&st);
    return st.secure_boot;
}

uint64_t secure_board_pages(void) {
    // The lock words are in 62 and 63; an A2's boot ROM asks those pages' locks before it writes one.
    uint64_t pages = 1ull << 1 | 1ull << 2 | 1ull << 3 | 1ull << 62 | 1ull << 63;
    for (unsigned i = 0; i < ROOTOTP_PAGES && !secure_board_on_already(); i++)
        pages |= 1ull << (ROOTOTP_FIRST_PAGE + i);
    return pages;
}

// --- the root secret ------------------------------------------------------------------------------------

static bool rd_careful(void *ctx, unsigned row, unsigned count, uint16_t *out) {
    (void)ctx;
    for (unsigned i = 0; i < count; i++) {      // unguarded: a bad row is a failed write, not a fault
        if (otpread_raw(row + i) == 0xffffffffu)
            return false;
        out[i] = otpread_ecc(row + i);
    }
    return true;
}
static uint32_t rd_raw(void *ctx, unsigned row) { (void)ctx; return otpread_raw(row); }
static uint16_t rd_ecc(void *ctx, unsigned row) { (void)ctx; return otpread_ecc(row); }
static uint32_t rd_lock1(void *ctx, unsigned page) { (void)ctx; return otpread_raw(SECURE_LOCK1_ROW(page)); }
static bool wr_ecc(void *ctx, unsigned row, uint16_t v) { (void)ctx; return otpwrite_ecc(row, v); }
static bool wr_raw(void *ctx, unsigned row, uint32_t v) { (void)ctx; return otpwrite_raw(row, v); }
static bool wr_lock1(void *ctx, unsigned page, uint32_t v) { (void)ctx; return otpwrite_raw(SECURE_LOCK1_ROW(page), v); }
static void feed(void *ctx) { (void)ctx; wdog_feed(); }
// Key mode saw the button held before it called run(): it may be let go of since.
static bool present(void *ctx) { (void)ctx; return true; }

static bool get_random(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    if (health_keys_ready(HEALTH_GATE_KEYS))
        return false;
    WC_RNG rng;
    if (wc_InitRng(&rng) != 0)
        return false;
    int rc = wc_RNG_GenerateBlock(&rng, out, (word32)len);
    wc_FreeRng(&rng);
    return rc == 0;
}

const rootburn_ops_t secure_board_root_ops = {
    NULL, { NULL, rd_raw, rd_ecc, rd_careful, rd_lock1 },
    wr_ecc, wr_raw, wr_lock1, feed, get_random, present,
};

static bool root_live(void) { return in_key_mode && !job.on_already; }

static bool root_ok(void *ctx) {
    (void)ctx;
    if (root_live()) {
        unsigned i;
        uint8_t secret[ROOTOTP_SECRET_LEN];
        bool ok = roototp_find(&secure_board_root_ops.reader, &i) == ROOTOTP_FOUND &&
                  roototp_read(&secure_board_root_ops.reader, i, secret) && roototp_locks_ok(&secure_board_root_ops.reader, i, NULL);
        wc_ForceZero(secret, sizeof(secret));
        return ok;
    }
    bool secret_ok, locks_ok;           // its page is closed by now: as the start found it
    unsigned page;
    rootsource_otp_detail(&secret_ok, &locks_ok, &page);
    return rootsource() == ROOTSRC_OTP && secret_ok && locks_ok;
}

static bool root_can(void *ctx) {
    (void)ctx;
    unsigned i;
    roototp_find_t f = root_live() ? roototp_find(&secure_board_root_ops.reader, &i) : rootsource_otp_found();
    return f == ROOTOTP_NONE_YET || f == ROOTOTP_FOUND;
}

// --- the rest of secureburn's board ------------------------------------------------------------------------

static bool image_ok(void *ctx, const uint8_t key[BOOTKEY_HASH_LEN]) {
    (void)ctx;
    if (!in_key_mode)
        return true;                    // secure_board_refused() says so
    size_t len;
    uint8_t found[BOOTKEY_HASH_LEN];
    const uint8_t *image = slot_running_image(XIP_NOCACHE_NOALLOC_BASE, &len);
    return imgcheck(image, len, XIP_BASE, wdog_feed, found) == IMGCHECK_OK &&
           !memcmp(found, key, BOOTKEY_HASH_LEN);
}

static secure_step_t now_step;
static unsigned now_slot;
static bool fence(unsigned row, uint32_t old, uint32_t bits) {
    return secure_allowed(now_step, now_slot, row, old, bits);
}
static void step(void *ctx, secure_step_t s, unsigned slot) {
    (void)ctx;
    now_step = s;
    now_slot = slot;
}

static void (*out)(const char *);
static void say(const char *s) {
    if (out)
        out(s);
}

static secure_ops_t ops = {
    .root = &secure_board_root_ops, .root_ok = root_ok, .root_can = root_can, .image_ok = image_ok, .step = step, .say = say,
};

// What can be told of the board and its firmware without the person. NULL, or why not.
static const char *find_out(void) {
    size_t len;
    const uint8_t *pubkey, *image = slot_running_image(XIP_BASE, &len);
    ops.otp = otpwrite_ops;
    job.on_already = secure_board_on_already();
#ifdef SOS_UPDATE_INSTALL
    job.has_update = true;
#endif
    if (bootkey_image_pubkey(image, len, &pubkey) != BOOTKEY_IMAGE_SIGNED ||
        wc_Sha256Hash(pubkey, BOOTKEY_PUBKEY_LEN, job.key) != 0)
        return "the running firmware isn't signed";
#ifndef SOS_TEST_COMMANDS
    if (statecheck_dev_key(job.key))
        return "the running firmware is signed with a public development key: anyone can sign with it";
#endif
    if (job.on_already && !settings_console_has_password())
        return "set a console password first (`passwd`)";
    return NULL;
}

const char *secure_board_refused(void) {
    const char *why = find_out();
    if (why)
        return why;
    // The spare isn't known yet; without it a slot that holds it would look like a stranger's.
    if (!job.on_already)
        return NULL;
    if (!secure_missing(&ops, &job))
        return "nothing is missing: this board is secured";
    return secure_refused(&ops, &job);
}

void secure_board_plan(void (*line)(void *arg, const char *step, const char *state), void *arg) {
    static const char *const words[] = { "done", "to do", NULL, "IN THE WAY: something else is there" };
    (void)find_out();
    for (unsigned s = 0; s < SECURE_STEPS; s++) {
        const char *w = words[secure_state(&ops, &job, (secure_step_t)s)];
        if (s == SECURE_SPARE && !job.on_already)
            w = "if you give one";
        if (w)
            line(arg, secure_step_text((secure_step_t)s), w);
    }
}

// --- key mode -----------------------------------------------------------------------------------------------

static char serial[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
_Static_assert(BOOTKEY_PUBKEY_LEN <= KEYMODE_INPUTS, "the spare key, in key mode's memory");

static const char *take(unsigned i, const char *line, uint8_t *spare_pub) {
    if (i == 0) {
        job.has_spare = false;
        (void)find_out();               // prepare() says it if something is wrong
        if (!strcmp(line, "none"))
            return keymode_enough;
        if (!keyadd_pubkey(line, spare_pub))
            return "that isn't a secp256k1 public key in base64, nor `none`";
        if (wc_Sha256Hash(spare_pub, BOOTKEY_PUBKEY_LEN, job.spare) != 0)
            return "no memory to hash it";
        if (!memcmp(job.spare, job.key, BOOTKEY_HASH_LEN))
            return "that is the running firmware's own key";
#ifndef SOS_TEST_COMMANDS
        if (statecheck_dev_key(job.spare))
            return "that is a public development key: anyone can sign with it";
#endif
        return NULL;
    }
    uint8_t sig[64];
    if (!keyadd_sig(line, sig))
        return "that isn't a signature in base64";
    if (keyadd_proof(spare_pub, sig, serial) != KEYADD_OK)
        return keyadd_result_text(KEYADD_BAD_PROOF);
    job.has_spare = true;
    return NULL;
}

static void add(char *text, const char *a, const char *b, const char *c) {
    size_t n = strlen(text);
    snprintf(text + n, KEYMODE_TEXT - n, "%s%s%s", a, b, c);
}

static const char *prepare(char *text, const uint8_t *inputs) {
    (void)inputs;
    const char *why = find_out();
    if (!why)
        why = secure_refused(&ops, &job);
    if (why)
        return why;
    if (!secure_missing(&ops, &job))
        return "nothing is missing: this board is secured";
    text[0] = '\0';
    if (!job.on_already) {
        char hex[KEYADD_HEX];
        keyadd_hex(job.key, hex);
        add(text, "Compare these with the hashes written down where the keys were made. If one differs, stop.\n"
            "  this firmware's key: ", hex, "\n");
        if (job.has_spare) {
            keyadd_hex(job.spare, hex);
            add(text, "  the spare key:       ", hex, "\n");
        } else {
            add(text, "NO SPARE KEY. If this one is lost, this board never gets new firmware. If it leaks, there "
                "is\nno other to change to.\n", "", "");
        }
        if (settings_has_owner_secret() && !root_ok(NULL))
            add(text, "THIS BOARD IS SET UP. Its settings, its SSH host key and the cards it encrypted don't open "
                "afterwards.\n", "", "");
    }
    add(text, "This is written FOR GOOD:\n", "", "");
    for (unsigned s = 0; s < SECURE_STEPS; s++)
        if (secure_state(&ops, &job, (secure_step_t)s) == SECURE_TODO)
            add(text, "  - ", secure_step_text((secure_step_t)s), "\n");
    add(text, "Don't unplug the board until it says so. If it is cut short all the same, run `secure` again at "
        "once.\n", "", "");
    return NULL;
}

static bool run(void (*write)(const char *)) {
    secure_step_t at;
    out = write;
    write("\n");
    otpwrite_open(fence);
    const char *why = secure_run(&ops, &job, &at);
    otpwrite_close();
    out = NULL;
    if (why) {
        write("\nStopped at: ");
        write(secure_step_text(at));
        write("\n");
        write(why);
        write(".\nWhat was done stays. Find out why before you run it again, on this board or another.\n");
        return false;
    }
    write(job.on_already ? "Everything was read back: nothing is missing now.\n"
                         : "Everything was read back: this board is secured. Run `setup` now: until it has a "
                           "password,\nwhoever has the console can make it theirs.\n");
    return true;
}

static const char *const prompts[] = { "Spare public key, or none: ", "Proof, signed with the spare key: " };

#define QUESTION "Type this board's serial to go on: "
static const keymode_op_t full_op = {
    .title = "secure", .intro = "The spare key first: a line of base64 each, or the word none.\n",
    .prompts = prompts, .inputs = 2, .take = take, .prepare = prepare,
    .question = QUESTION, .answer = serial, .run = run,
};
static const keymode_op_t missing_op = {
    .title = "secure: what is missing", .prepare = prepare,
    .question = QUESTION, .answer = serial, .run = run,
};

const keymode_op_t *secure_board_op(void) {
    // Asked early in the start too, before there are settings or crypto: prepare() does the checks.
    in_key_mode = true;
    pico_get_unique_board_id_string(serial, sizeof(serial));
    return secure_board_on_already() ? &missing_op : &full_op;
}
