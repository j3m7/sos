// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// The pin owners (see pins.h).

#include "core/pins.h"

#include <stddef.h>
#include <string.h>

static const struct {
    unsigned char pin;
    const char *owner;
} reserved[] = {
    {PINS_UART_TX, "console (UART TX)"},
    {PINS_UART_RX, "console (UART RX)"},
    {PINS_RTC_SDA, "RTC (I2C SDA)"},
    {PINS_RTC_SCL, "RTC (I2C SCL)"},
    {PINS_SD_MISO, "SD card (SPI MISO)"},
    {PINS_SD_CS, "SD card (SPI CS)"},
    {PINS_SD_SCK, "SD card (SPI SCK)"},
    {PINS_SD_MOSI, "SD card (SPI MOSI)"},
    // The board's own, not on the header: the Pico 2 W's Wi-Fi chip (CYW43_DEFAULT_PIN_WL_*), or
    // the plain Pico 2's PICO_SMPS_MODE_PIN, PICO_VBUS_PIN, PICO_DEFAULT_LED_PIN, PICO_VSYS_PIN.
    {PINS_BOARD_23, "board (Wi-Fi power; Pico 2: regulator mode)"},
    {PINS_BOARD_24, "board (Wi-Fi data; Pico 2: USB sense)"},
    {PINS_BOARD_25, "board (Wi-Fi select; Pico 2: LED)"},
#if SOS_BOARD_PLUS2
    {PINS_BOARD_29, "board (Wi-Fi clock)"},
    {PINS_PLUS2_GP26_ADC, "board (header GP26 through 1k)"},
    {PINS_PLUS2_GP27_ADC, "board (header GP27 through 1k)"},
    {PINS_PLUS2_GP28_ADC, "board (header GP28 through 1k)"},
    {PINS_PLUS2_VSYS, "board (VSYS sense)"},
    {PINS_PLUS2_BUTTON, "board (user/BOOTSEL button)"},
    {PINS_PLUS2_PSRAM_CS, "board (PSRAM select)"},
#else
    {PINS_BOARD_29, "board (Wi-Fi clock, VSYS sense)"},
#endif
};

static const char *claimed[PINS_MAX];

const char *pins_reserved(unsigned pin) {
    for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++)
        if (reserved[i].pin == pin)
            return reserved[i].owner;
    return NULL;
}

bool pins_claim(unsigned pin, const char *owner) {
    if (pin >= PINS_MAX || !owner || pins_reserved(pin))
        return false;
    if (claimed[pin] && claimed[pin] != owner && strcmp(claimed[pin], owner) != 0)
        return false;
    claimed[pin] = owner;
    return true;
}

void pins_release(unsigned pin) {
    if (pin < PINS_MAX)
        claimed[pin] = NULL;
}

const char *pins_owner(unsigned pin) {
    const char *r = pins_reserved(pin);
    if (r)
        return r;
    return pin < PINS_MAX ? claimed[pin] : NULL;
}
