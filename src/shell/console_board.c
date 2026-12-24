// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The console's ports on the board, through the SDK's stdio (see console_uart.h).

#include "core/loopwake.h"
#include "core/pins.h"
#include "hardware/gpio.h"
#include "hardware/uart.h"
#include "pico/stdio.h"
#include "pico/stdio/driver.h"
#include "pico/stdio_uart.h"
#include "pico/stdio_usb.h"
#include "pico/time.h"
#include "shell/console_uart.h"
#include "shell/login.h"
#include "tusb.h"

// What every channel must offer when empty (shell.h).
_Static_assert(CFG_TUD_CDC_TX_BUFSIZE >= SHELL_ROOM_MAX, "an empty buffer offers SHELL_ROOM_MAX");

static void (*input_fn)(void *);
static bool uart_on;
static bool usb_open;                   // a terminal has the port (DTR); the callback's own
static volatile bool room_wanted;       // a job was offered less than SHELL_ROOM_MAX

void console_board_init(void (*input)(void *)) {
    input_fn = input;
    stdio_usb_init();                   // not stdio_init_all(), which starts the UART as well
    stdio_set_chars_available_callback(input, NULL);
}

// --- USB -------------------------------------------------------------------------------------------

int console_usb_space(void *ctx) {
    (void)ctx;
    if (uart_on)                        // its wire paces the output, whatever USB's reader does
        return SHELL_ROOM_MAX;
    // The terminal just went: a job waits until the console locks and holds it (console_hold.h), or
    // the terminal is back. Later, or with none since boot, what is printed goes nowhere, at once.
    // Seen here and not in a callback: a pulled cable or a sleeping host has none.
    static uint64_t wait_until_us;
    static bool was_open;
    if (!stdio_usb_connected()) {
        uint64_t now = time_us_64();
        if (was_open)
            wait_until_us = now + 2 * LOGIN_DISCONNECT_MS * 1000u;
        was_open = false;
        return now < wait_until_us ? 0 : SHELL_ROOM_MAX;
    }
    was_open = true;
    room_wanted = true;                 // before the look: room that comes after it wakes the loop
    // Filled, then half emptied, before more is asked for. A job goes on in its step while it has
    // room, and a packet leaves every millisecond or so: offered each packet's, it would hold the
    // loop for its whole step to write a few bytes at a time.
    static bool full;
    uint32_t room = tud_cdc_write_available();
    if (room < CFG_TUD_CDC_TX_BUFSIZE / 4)
        full = true;
    else if (room >= CFG_TUD_CDC_TX_BUFSIZE / 2)
        full = false;
    if (full)
        return 0;
    if (room < SHELL_ROOM_MAX)
        return (int)room;
    room_wanted = false;
    return SHELL_ROOM_MAX;
}

uint32_t console_usb_wake(void *ctx) {
    (void)ctx;
    return WAKE_CONSOLE_ROOM;
}

// TinyUSB's callbacks, from its task: the low-priority interrupt, or a write of the console's own.
// A packet went out. Once half the buffer is free, and again at each packet until a job that asked
// has all the room it can: few passes, as each writes what it is offered.
void tud_cdc_tx_complete_cb(uint8_t itf) {
    (void)itf;
    uint32_t room = tud_cdc_write_available();
    if (!room_wanted || room < CFG_TUD_CDC_TX_BUFSIZE / 2)
        return;
    if (room == CFG_TUD_CDC_TX_BUFSIZE)
        room_wanted = false;
    loop_wake(WAKE_CONSOLE_ROOM);
}

// A bus reset closes the port without saying so; the host configures the device after it.
void console_usb_mounted(void) {
    usb_open = false;
}

// The terminal opened or closed the port (DTR). What the last one didn't read must not be there for
// the next, who hasn't given the password: emptied at both ends, as a write cut by the closing goes
// on into the buffer. The packet already with the USB block (64 bytes at most) can't be taken back.
void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts) {
    (void)itf;
    (void)rts;
    if (dtr == usb_open)                // only RTS changed
        return;
    usb_open = dtr;
    tud_cdc_write_clear();
    loop_wake(WAKE_CONSOLE_ROOM);
}

// --- the UART --------------------------------------------------------------------------------------

void console_uart_start(void) {
    if (uart_on)
        return;
    stdio_uart_init();
    stdio_set_chars_available_callback(input_fn, NULL);     // the drivers that have it keep it
    uart_on = true;
}

void console_uart_stop(void) {
    if (!uart_on)
        return;
    uart_on = false;                    // first: nothing may look at it once it is in reset
    uart_tx_wait_blocking(uart_default);
    stdio_uart.set_chars_available_callback(NULL, NULL);
    stdio_uart_deinit();
    gpio_deinit(PINS_UART_TX);          // not left driven
    gpio_deinit(PINS_UART_RX);
}

bool console_uart_running(void) {
    return uart_on;
}

bool console_uart_typed(void) {
    return uart_on && uart_is_readable(uart_default);
}
