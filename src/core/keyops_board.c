// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See keyops_board.h. THIS FILE PROGRAMS ONE-TIME-PROGRAMMABLE MEMORY.

#include "core/keyops_board.h"

#include <stdio.h>
#include <string.h>

#include "hardware/regs/addressmap.h"
#include "hardware/regs/otp_data.h"
#include "pico/bootrom.h"
#include "pico/unique_id.h"

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/wolfcrypt/hash.h>

#include "core/keyadd.h"
#include "core/keyburn.h"
#include "core/otpread.h"
#include "core/settings.h"
#include "core/slot.h"
#include "core/statecheck.h"
#include "core/wdog.h"

_Static_assert(KEYBURN_FLAGS_ROW == OTP_DATA_BOOT_FLAGS1_ROW &&
               KEYBURN_VALID(0) == 1u << OTP_DATA_BOOT_FLAGS1_KEY_VALID_LSB &&
               KEYBURN_INVALID(0) == 1u << OTP_DATA_BOOT_FLAGS1_KEY_INVALID_LSB &&
               KEYBURN_KEY_ROW(0, 0) == OTP_DATA_BOOTKEY0_0_ROW &&
               KEYBURN_KEY_ROW(3, 15) == OTP_DATA_BOOTKEY3_15_ROW, "the rows of the boot keys");

// --- OTP ---------------------------------------------------------------------------------------------

static keyburn_job_t job;               // what `program` may write
static bool armed;                      // only while an operation runs

// The one place OTP is programmed.
static bool program(unsigned row, bool ecc, uint32_t value) {
    if (!armed || !keyburn_allowed(&job, row, otpread_raw(row), value))
        return false;
    otp_cmd_t cmd = { .flags = row | OTP_CMD_WRITE_BITS | (ecc ? OTP_CMD_ECC_BITS : 0) };
    if (ecc) {
        uint16_t v = (uint16_t)value;
        return rom_func_otp_access((uint8_t *)&v, sizeof(v), cmd) == BOOTROM_OK;
    }
    uint32_t v = value & 0xffffffu;
    return rom_func_otp_access((uint8_t *)&v, sizeof(v), cmd) == BOOTROM_OK;
}

static uint32_t rd_raw(void *ctx, unsigned row) { (void)ctx; return otpread_raw(row); }
static uint16_t rd_ecc(void *ctx, unsigned row) { (void)ctx; return otpread_ecc(row); }
static bool wr_ecc(void *ctx, unsigned row, uint16_t v) { (void)ctx; return program(row, true, v); }
static bool wr_raw(void *ctx, unsigned row, uint32_t v) { (void)ctx; return program(row, false, v); }
static void tick(void *ctx) { (void)ctx; wdog_feed(); }
static const keyburn_ops_t otp_ops = { NULL, rd_raw, rd_ecc, wr_ecc, wr_raw, tick };

// --- what the board says -------------------------------------------------------------------------------

// The hash of the key an image is signed with.
static bool image_key(const uint8_t *image, size_t len, uint8_t hash[BOOTKEY_HASH_LEN]) {
    const uint8_t *pubkey;
    return bootkey_image_pubkey(image, len, &pubkey) == BOOTKEY_IMAGE_SIGNED &&
           wc_Sha256Hash(pubkey, BOOTKEY_PUBKEY_LEN, hash) == 0;
}

static bool running_key(uint8_t hash[BOOTKEY_HASH_LEN]) {
    size_t len;
    const uint8_t *image = slot_running_image(XIP_BASE, &len);
    return image_key(image, len, hash);
}

const char *keyops_refused(keymode_req_t req) {
    otpread_status_t st;
    otpread_status(&st);
    if (!st.secure_boot)
        return "only on a board with secure boot on";
    if (!settings_console_has_password())
        return "set a console password first (`passwd`)";
    if (req.what != KEYMODE_REVOKE)
        return NULL;
    uint8_t running[BOOTKEY_HASH_LEN];
    if (!running_key(running))
        return "the key of the running firmware can't be determined";
    keyburn_result_t r = keyburn_revoke_check(&otp_ops, req.arg, running);
    return r == KEYBURN_OK ? NULL : keyburn_text(r);
}

// --- both --------------------------------------------------------------------------------------------------

static char title[24], text[420], answer[9];
static uint8_t new_hash[BOOTKEY_HASH_LEN], own_hash[BOOTKEY_HASH_LEN];
static keyadd_t given;
#define QUESTION "Type the first 8 digits of that key's hash to go on: "

static bool tell(void (*write)(const char *), keyburn_result_t r) {
    write("\n");
    write(r == KEYBURN_OK ? "Written and read back: done" : keyburn_text(r));
    write(".\n");
    return r == KEYBURN_OK;
}

// --- bootkey revoke -----------------------------------------------------------------------------------------

static unsigned revoke_slot;

#if SOS_BOARD_PLUS2
// Can firmware still be put on over USB? Not if its boot loader is off for good, or can't be told.
static bool usb_loader_on(void) {
    uint32_t f[3];
    const uint32_t off = OTP_DATA_BOOT_FLAGS0_DISABLE_BOOTSEL_USB_PICOBOOT_IFC_BITS |
                         OTP_DATA_BOOT_FLAGS0_DISABLE_BOOTSEL_USB_MSD_IFC_BITS;
    for (unsigned i = 0; i < 3; i++) {
        f[i] = otpread_raw(OTP_DATA_BOOT_FLAGS0_ROW + i);
        if (f[i] == 0xffffffffu)
            return false;
    }
    return (bootkey_vote(f, 3, 2) & off) != off;
}
#endif

static const char *revoke_prepare(void) {
    const char *why = keyops_refused((keymode_req_t){ KEYMODE_REVOKE, revoke_slot });
    bootkey_otp_t otp;
    if (why)
        return why;
    if (!running_key(own_hash) || !otpread_bootkeys(&otp))
        return keyburn_text(KEYBURN_UNREADABLE);
    char hex[KEYADD_HEX];
    keyadd_hex(otp.slot[revoke_slot], hex);
    const char *other = "";
#if SOS_BOARD_PLUS2
    slot_id_t run = slot_running(), at = run == SLOT_A ? SLOT_B : run == SLOT_B ? SLOT_A : SLOT_NONE;
    uint8_t h[BOOTKEY_HASH_LEN];
    if (at != SLOT_NONE && image_key(slot_bytes(at), SLOT_SIZE, h) &&
        !memcmp(h, otp.slot[revoke_slot], BOOTKEY_HASH_LEN)) {
        if (!usb_loader_on())
            return "the firmware in the other update slot is signed with that key, and with the USB boot "
                   "loader off it is the only way back: replace it with an update first";
        other = "The firmware kept in the other update slot is signed with it and won't start either.\n";
    }
#endif
    snprintf(text, sizeof(text), "This revokes boot key slot %u FOR GOOD:\n  %s\n"
             "Firmware signed with that key never starts on this board again, and the slot can't be "
             "used again.\n%s", revoke_slot, hex, other);
    memcpy(answer, hex, 8);
    return NULL;
}

static bool revoke_run(void (*write)(const char *)) {
    job = (keyburn_job_t){ .add = false, .slot = revoke_slot };
    armed = true;
    keyburn_result_t r = keyburn_revoke(&otp_ops, revoke_slot, own_hash);
    armed = false;
    return tell(write, r);
}

static const keymode_op_t revoke_op = {
    .title = title, .prepare = revoke_prepare,
    .text = text, .question = QUESTION, .answer = answer, .run = revoke_run,
};

// --- bootkey add --------------------------------------------------------------------------------------------

static const char *const add_prompts[] = {
    "New public key: ", "Proof, signed with the new key: ",
    "Approving public key: ", "Approval, signed with that key: ",
};

static const char *add_take(unsigned i, const char *line) {
    bool ok = i == 0 ? keyadd_pubkey(line, given.key) : i == 1 ? keyadd_sig(line, given.proof)
            : i == 2 ? keyadd_pubkey(line, given.approver) : keyadd_sig(line, given.approval);
    return ok ? NULL : i % 2 ? "that isn't a signature in base64" : "that isn't a secp256k1 public key in base64";
}

static unsigned add_slot;

static const char *add_prepare(void) {
    const char *why = keyops_refused((keymode_req_t){ KEYMODE_ADD, 0 });
    bootkey_otp_t otp;
    if (why)
        return why;
    if (!otpread_bootkeys(&otp))
        return keyburn_text(KEYBURN_UNREADABLE);
    char serial[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    pico_get_unique_board_id_string(serial, sizeof(serial));
    keyadd_result_t a = keyadd_check(&given, serial, &otp, new_hash);
    if (a != KEYADD_OK)
        return keyadd_result_text(a);
    if (statecheck_dev_key(new_hash))
        return "that is a public development key: anyone can sign with it";
    keyburn_result_t r = keyburn_add_check(&otp_ops, new_hash, &add_slot);
    if (r != KEYBURN_OK)
        return keyburn_text(r);
    char hex[KEYADD_HEX];
    keyadd_hex(new_hash, hex);
    snprintf(text, sizeof(text), "Both signatures are right. This puts the new key into boot key slot %u FOR GOOD:\n"
             "  %s\nCompare it with the hash written down where the key was made.\n", add_slot, hex);
    memcpy(answer, hex, 8);
    return NULL;
}

static bool add_run(void (*write)(const char *)) {
    unsigned slot;
    job = (keyburn_job_t){ .add = true, .slot = add_slot };
    armed = true;
    keyburn_result_t r = keyburn_add(&otp_ops, new_hash, &slot);
    armed = false;
    return tell(write, r);
}

static const keymode_op_t add_op = {
    .title = title,
    .intro = "Paste each as one line of base64.\n",
    .prompts = add_prompts, .inputs = sizeof(add_prompts) / sizeof(add_prompts[0]), .take = add_take,
    .prepare = add_prepare, .text = text, .question = QUESTION, .answer = answer, .run = add_run,
};

// --- a try, in test builds --------------------------------------------------------------------------------------

#ifdef SOS_TEST_COMMANDS
static bool try_run(void (*write)(const char *)) {
    write("This is where it would write. Nothing was written.\n");
    return true;
}
static const keymode_op_t try_op = {
    .title = "a try (test build)", .text = "This goes through every step and writes nothing.\n",
    .question = "Type 'yes' to go on: ", .answer = "yes", .run = try_run,
};
#endif

const keymode_op_t *keyops_find(keymode_req_t req) {
    switch (req.what) {
    case KEYMODE_ADD:
        snprintf(title, sizeof(title), "bootkey add");
        return &add_op;
    case KEYMODE_REVOKE:
        revoke_slot = req.arg;
        snprintf(title, sizeof(title), "bootkey revoke %u", req.arg);
        return &revoke_op;
#ifdef SOS_TEST_COMMANDS
    case KEYMODE_TRY:
        return &try_op;
#endif
    default:
        return NULL;
    }
}

uint64_t keyops_pages(keymode_req_t req) {
    const uint64_t flags = 1ull << (KEYBURN_FLAGS_ROW / 64), keys = 1ull << (KEYBURN_KEY_ROW(0, 0) / 64);
    return req.what == KEYMODE_ADD ? flags | keys : req.what == KEYMODE_REVOKE ? flags : 0;
}
