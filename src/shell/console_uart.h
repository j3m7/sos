// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The console's two ports (#1259).
//
// USB: the output waits in TinyUSB's transmit buffer (CFG_TUD_CDC_TX_BUFSIZE, CMakeLists.txt), which
// its interrupt sends, so a write that fits holds the main loop for no longer than the copy.
// console_usb_space() is the room jobs size their output by.
//
// UART0 (GP0/GP1): the same console on two pins, for a debug probe or a carrier board. Off unless
// `console uart on` was saved: it has no buffer, so with it on every byte printed holds the main loop
// for the wire's 87 us. The pins are the console's either way (core/pins.h).

#ifndef SOS_CONSOLE_UART_H
#define SOS_CONSOLE_UART_H

#include <stdbool.h>

#include "shell/shell.h"

// --- the setting and `console` (console_cmd.c, host tested) ----------------------------------------

// Once at boot, after featstore_init() and clocks_boot() (the baud rate comes from its clock):
// starts the UART if the setting says so.
void console_uart_boot(void);

extern const shell_cmd_t console_commands[];

void console_help(shell_t *sh);

// --- the hardware (console_board.c) ----------------------------------------------------------------

// Start stdio on the ports that are always there (USB), with `input` called when a key was typed.
void console_board_init(void (*input)(void *));

void console_uart_start(void);
void console_uart_stop(void);           // what was printed goes out first
bool console_uart_running(void);
bool console_uart_typed(void);          // a byte came that the console hasn't read

// Bytes the console takes now without waiting for USB (shell_io_t.write_space), and the wake class
// that comes when there is more.
int console_usb_space(void *ctx);
uint32_t console_usb_wake(void *ctx);
void console_usb_mounted(void);         // from tud_mount_cb() (main.c)

#endif
