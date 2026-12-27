// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// See otpwrite.h. THIS FILE PROGRAMS ONE-TIME-PROGRAMMABLE MEMORY.

#include "core/otpwrite.h"

#include <stddef.h>

#include "pico/bootrom.h"

#include "core/glitchdet.h"
#include "core/otpread.h"
#include "core/settings.h"
#include "core/wdog.h"

static otpwrite_fence_t allowed;        // NULL: nothing is

void otpwrite_open(otpwrite_fence_t fence) {
    glitchdet_apply(0);
    allowed = fence;
}

void otpwrite_close(void) {
    allowed = NULL;
    glitchdet_apply(config_glitch_mode(settings()->glitch_detector));
}

bool otpwrite_raw(unsigned row, uint32_t bits) {
    bits &= 0xffffffu;
    if (!allowed || !allowed(row, otpread_raw(row), bits))
        return false;
    otp_cmd_t cmd = { .flags = row | OTP_CMD_WRITE_BITS };
    return rom_func_otp_access((uint8_t *)&bits, sizeof(bits), cmd) == BOOTROM_OK;
}

bool otpwrite_ecc(unsigned row, uint16_t value) {
    if (!allowed || !allowed(row, otpread_raw(row), 0xffffffu))
        return false;
    otp_cmd_t cmd = { .flags = row | OTP_CMD_WRITE_BITS | OTP_CMD_ECC_BITS };
    return rom_func_otp_access((uint8_t *)&value, sizeof(value), cmd) == BOOTROM_OK;
}

static uint32_t rd_raw(void *ctx, unsigned row) { (void)ctx; return otpread_raw(row); }
static uint16_t rd_ecc(void *ctx, unsigned row) { (void)ctx; return otpread_ecc(row); }
static bool wr_ecc(void *ctx, unsigned row, uint16_t v) { (void)ctx; return otpwrite_ecc(row, v); }
static bool wr_raw(void *ctx, unsigned row, uint32_t v) { (void)ctx; return otpwrite_raw(row, v); }
static void tick(void *ctx) { (void)ctx; wdog_feed(); }
const keyburn_ops_t otpwrite_ops = { NULL, rd_raw, rd_ecc, wr_ecc, wr_raw, tick };
