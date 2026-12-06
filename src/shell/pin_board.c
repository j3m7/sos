// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `pin`'s hardware (shell/pin_cmd.h): the RP2350's GPIO through the SDK.

#include "shell/pin_cmd.h"

#include "core/pins.h"
#include "hardware/gpio.h"
#include "hardware/structs/pads_bank0.h"
#include "pico/time.h"

_Static_assert(GPIO_FUNC_SIO == PIN_FUNC_SIO, "pin_cmd.h's function numbers are the SDK's");
_Static_assert(GPIO_FUNC_NULL == PIN_FUNC_NULL, "pin_cmd.h's function numbers are the SDK's");
_Static_assert(NUM_BANK0_GPIOS <= 64, "pin_cmd.c keeps one bit per pin in 64");

// core/pins.h's reserved pins are this board's (the table is plain numbers, for host tools too).
#if LIB_PICO_STDIO_UART && defined(PICO_DEFAULT_UART_TX_PIN)
_Static_assert(PICO_DEFAULT_UART_TX_PIN == PINS_UART_TX && PICO_DEFAULT_UART_RX_PIN == PINS_UART_RX,
               "core/pins.h: the UART console's pins");
#endif
#if defined(CYW43_DEFAULT_PIN_WL_REG_ON)
_Static_assert(CYW43_DEFAULT_PIN_WL_REG_ON == PINS_BOARD_23 &&
               CYW43_DEFAULT_PIN_WL_DATA_OUT == PINS_BOARD_24 &&
               CYW43_DEFAULT_PIN_WL_CS == PINS_BOARD_25 && CYW43_DEFAULT_PIN_WL_CLOCK == PINS_BOARD_29,
               "core/pins.h: the Wi-Fi chip's pins");
#endif
#if defined(PICO_SMPS_MODE_PIN)
_Static_assert(PICO_SMPS_MODE_PIN == PINS_BOARD_23, "core/pins.h: the regulator's mode pin");
#endif
#if defined(PICO_VBUS_PIN)
_Static_assert(PICO_VBUS_PIN == PINS_BOARD_24, "core/pins.h: the USB sense pin");
#endif
#if defined(PICO_DEFAULT_LED_PIN)
_Static_assert(PICO_DEFAULT_LED_PIN == PINS_BOARD_25, "core/pins.h: the LED");
#endif
#if defined(PICO_VSYS_PIN)
_Static_assert(PICO_VSYS_PIN == PINS_BOARD_VSYS, "core/pins.h: the VSYS sense pin");
#endif
#if defined(PICO_PSRAM_CS_PIN)
_Static_assert(SOS_BOARD_PLUS2 && PICO_PSRAM_CS_PIN == PINS_PLUS2_PSRAM_CS,
               "core/pins.h: the PSRAM's select pin (a board with PSRAM that isn't the Plus 2 W?)");
#endif
// The family cmake/board.cmake chose is the board header's (its own pin names say which).
#if SOS_BOARD_PLUS2 != defined(PIMORONI_PICO_PLUS2_W_PSRAM_CS_PIN)
#error "cmake/board.cmake: SOS_BOARD_PLUS2 doesn't match the SDK's board header"
#endif

static void board_read(unsigned pin, pin_state_t *st) {
    st->func = (unsigned)gpio_get_function(pin);
    st->out = gpio_is_dir_out(pin);
    st->out_level = gpio_get_out_level(pin);
    st->pull_up = gpio_is_pulled_up(pin);
    st->pull_down = gpio_is_pulled_down(pin);
    uint32_t pad = pads_bank0_hw->io[pin];
    st->input = (pad & PADS_BANK0_GPIO0_IE_BITS) && !(pad & PADS_BANK0_GPIO0_ISO_BITS);
    st->level = gpio_get(pin);
}

// gpio_init(): SIO, input, output latch 0, the pad's isolation cleared.
static void board_set_input(unsigned pin, pin_pull_t pull) {
    gpio_init(pin);
    gpio_set_pulls(pin, pull == PIN_PULL_UP, pull == PIN_PULL_DOWN);
}

static void board_set_output(unsigned pin, bool level) {
    gpio_init(pin);
    gpio_disable_pulls(pin);
    gpio_put(pin, level);
    gpio_set_dir(pin, GPIO_OUT);
}

static uint64_t board_now_ms(void) {
    return time_us_64() / 1000;
}

static const pin_hw_t board_hw = {
    .count = NUM_BANK0_GPIOS,
    .read = board_read,
    .set_input = board_set_input,
    .set_output = board_set_output,
    .now_ms = board_now_ms,
};

void pin_board_init(void) {
    pin_hw_set(&board_hw);
}
