// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// For tests/test_console_board.c: the part of the SDK that src/shell/console_board.c uses.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#define CFG_TUD_CDC_TX_BUFSIZE 1024
uint32_t tud_cdc_write_available(void);
bool tud_cdc_write_clear(void);
void tud_cdc_tx_complete_cb(uint8_t itf);
void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts);
