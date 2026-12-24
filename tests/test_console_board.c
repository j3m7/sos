// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Unit tests for src/shell/console_board.c: the room the console offers, when its wake comes, what
// a terminal that closes leaves behind, and that the UART isn't touched while it is off.

#include "core/loopwake.h"
#include "hardware/gpio.h"
#include "hardware/uart.h"
#include "pico/stdio.h"
#include "pico/stdio_uart.h"
#include "pico/stdio_usb.h"
#include "pico/time.h"
#include "shell/console_uart.h"
#include "shell/login.h"
#include "test.h"
#include "tusb.h"

static uint32_t queued;                 // bytes in the transmit buffer
static bool dtr;
static uint64_t now_ms = 5000;
static uint32_t woken;
uint32_t tud_cdc_write_available(void) { return CFG_TUD_CDC_TX_BUFSIZE - queued; }
bool tud_cdc_write_clear(void) {
    queued = 0;
    return true;
}
bool stdio_usb_init(void) { return true; }
bool stdio_usb_connected(void) { return dtr; }
uint64_t time_us_64(void) { return now_ms * 1000; }
void loop_wake(uint32_t classes) { woken |= classes; }

static bool uart_up;
static int uart_looks, deinits;
static void uart_callback(void (*fn)(void *), void *param) {
    (void)param;
    CHECK(uart_up && !fn);              // taken away before the reset
}
stdio_driver_t stdio_uart = {uart_callback};
void stdio_set_chars_available_callback(void (*fn)(void *), void *param) {
    (void)param;
    CHECK(fn != NULL);
}
void stdio_uart_init(void) { uart_up = true; }
void stdio_uart_deinit(void) { uart_up = false; }
void uart_tx_wait_blocking(int uart) {
    (void)uart;
    CHECK(uart_up);
}
bool uart_is_readable(int uart) {
    (void)uart;
    CHECK(uart_up);
    uart_looks++;
    return true;
}
void gpio_deinit(unsigned pin) {
    CHECK(pin <= 1);
    deinits++;
}

static void line(bool on) {
    dtr = on;
    tud_cdc_line_state_cb(0, on, false);
}
// A packet of 64 bytes goes out: TinyUSB took it from the buffer before, and says so now.
static uint32_t sent(void) {
    woken = 0;
    queued -= queued < 64 ? queued : 64;
    tud_cdc_tx_complete_cb(0);
    return woken;
}
static void input(void *p) { (void)p; }

TEST(no_terminal_since_boot_takes_everything) {
    console_board_init(input);
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
}

TEST(room_until_full_then_from_half) {
    line(true);
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
    queued = 700;
    CHECK_EQ(console_usb_space(NULL), 324);
    queued = 800;
    CHECK_EQ(console_usb_space(NULL), 0);
    queued = 700;                               // draining: not yet
    CHECK_EQ(console_usb_space(NULL), 0);
    queued = 512;
    CHECK_EQ(console_usb_space(NULL), 512);
    queued = 700;                               // and filling again
    CHECK_EQ(console_usb_space(NULL), 324);
    queued = CFG_TUD_CDC_TX_BUFSIZE;
    CHECK_EQ(console_usb_space(NULL), 0);
}

TEST(wakes_at_half_and_until_empty) {
    queued = CFG_TUD_CDC_TX_BUFSIZE;
    CHECK_EQ(console_usb_space(NULL), 0);
    while (queued > CFG_TUD_CDC_TX_BUFSIZE / 2 + 64)
        CHECK_EQ(sent(), 0);
    CHECK_EQ(sent(), WAKE_CONSOLE_ROOM);
    while (queued)                      // a job that needs all of it isn't left waiting
        CHECK_EQ(sent(), WAKE_CONSOLE_ROOM);
    CHECK_EQ(sent(), 0);                // and then nobody waits
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
    CHECK_EQ(sent(), 0);
}

TEST(closing_empties_the_buffer) {
    queued = 900;
    woken = 0;
    line(false);
    CHECK(queued == 0 && woken == WAKE_CONSOLE_ROOM);
    CHECK_EQ(console_usb_space(NULL), 0);       // until the console locks and holds the job
    now_ms += LOGIN_DISCONNECT_MS;
    CHECK_EQ(console_usb_space(NULL), 0);
    queued = 30;                                // the rest of a write the closing cut
    line(true);
    CHECK_EQ(queued, 0);
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
    queued = 700;
    tud_cdc_line_state_cb(0, true, true);       // RTS alone: the same terminal
    CHECK_EQ(queued, 700);
    line(false);
    CHECK_EQ(console_usb_space(NULL), 0);       // the two seconds start when a job looks
    now_ms += 2 * LOGIN_DISCONNECT_MS + 1;      // no password set, so it never locks
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
    now_ms += 0x80000000u;                      // 25 days on
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
}

// A pulled cable or a sleeping host: not connected, and no callback says so.
TEST(unplugged_waits_too) {
    line(true);
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
    dtr = false;
    CHECK_EQ(console_usb_space(NULL), 0);
    now_ms += LOGIN_DISCONNECT_MS;
    CHECK_EQ(console_usb_space(NULL), 0);
    now_ms += LOGIN_DISCONNECT_MS;
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
    // The next host: its terminal is a new one, though the last was never seen to close.
    console_usb_mounted();
    queued = 30;
    line(true);
    CHECK_EQ(queued, 0);
    line(false);
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);      // nothing was looking: nothing to keep
}

TEST(uart_is_left_alone_while_off) {
    CHECK(!console_uart_running() && !console_uart_typed() && !uart_looks);
    console_uart_stop();
    CHECK_EQ(deinits, 0);
    console_uart_start();
    CHECK(console_uart_running() && uart_up && console_uart_typed());
    line(true);
    queued = CFG_TUD_CDC_TX_BUFSIZE;            // a USB terminal that stopped reading
    CHECK_EQ(console_usb_space(NULL), SHELL_ROOM_MAX);
    console_uart_stop();
    CHECK(!uart_up && deinits == 2 && !console_uart_typed());
    CHECK_EQ(uart_looks, 1);
}

TEST_MAIN(
    RUN(no_terminal_since_boot_takes_everything);
    RUN(room_until_full_then_from_half);
    RUN(wakes_at_half_and_until_empty);
    RUN(closing_empties_the_buffer);
    RUN(unplugged_waits_too);
    RUN(uart_is_left_alone_while_off);
)
