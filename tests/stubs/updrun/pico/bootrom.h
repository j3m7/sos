// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Host-test stand-in for the Pico SDK header (tests/test_updrun.c).
#pragma once

#include <stdbool.h>
#include <stdint.h>
typedef void (*rom_connect_internal_flash_fn)(void);
typedef void (*rom_flash_exit_xip_fn)(void);
typedef int (*rom_explicit_buy_fn)(uint8_t *buffer, uint32_t size);
typedef struct { uint8_t tbyb_and_update_info; } boot_info_t;
enum { ROM_FUNC_CONNECT_INTERNAL_FLASH, ROM_FUNC_FLASH_EXIT_XIP, ROM_FUNC_EXPLICIT_BUY };
void *rom_func_lookup(uint32_t code);
bool rom_get_boot_info(boot_info_t *info);
