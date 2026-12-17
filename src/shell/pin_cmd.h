// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// `pin`: read and set the board's GPIO pins, in a root shell (#442; man/pin.txt). Modelled
// on Raspberry Pi's pinctrl (one line per pin) and libgpiod (an owner per pin, from
// core/pins.h). Digital only: function, direction, pull, level. A pin with an owner is shown but
// never changed. Pins the console's shell changed go back to input with no pull when the console
// locks (pin_release_all), so a forgotten output doesn't stay driven; one root set over SSH stays
// as set. One watcher at a time: a second `pin <n> watch` is refused, naming who has it.
//
// The hardware is behind pin_hw_t (shell/pin_board.c on the board, a fake in the host tests).

#ifndef SOS_PIN_CMD_H
#define SOS_PIN_CMD_H

#include <stdbool.h>
#include <stdint.h>

#include "shell/shell.h"

typedef enum { PIN_PULL_NONE, PIN_PULL_UP, PIN_PULL_DOWN } pin_pull_t;

// The RP2350's function numbers (GPIO_FUNC_* in the SDK; checked in pin_board.c).
#define PIN_FUNC_SIO  5
#define PIN_FUNC_NULL 0x1f

typedef struct {
    unsigned func;              // the function select: PIN_FUNC_SIO, PIN_FUNC_NULL, ...
    bool out;                   // the SIO output driver is on
    bool out_level;             // the level it drives
    bool pull_up, pull_down;
    bool input;                 // the pad's input is on and not isolated: `level` means something
    bool level;                 // the level the pad reads
} pin_state_t;

typedef struct {
    unsigned count;                                     // pins: 30 (RP2350A) or 48 (RP2350B)
    void (*read)(unsigned pin, pin_state_t *st);
    void (*set_input)(unsigned pin, pin_pull_t pull);   // SIO, input, that pull
    void (*set_output)(unsigned pin, bool level);       // SIO, output at that level, no pull
    uint64_t (*now_ms)(void);
} pin_hw_t;

// At boot (pin_board.c), or a test's fake. Without one, `pin` says there are no pins.
void pin_hw_set(const pin_hw_t *hw);

// The board's pin_hw_t (shell/pin_board.c): once at boot.
void pin_board_init(void);

// `pin [<n> [in [up|down|none] | out 0|1 | toggle | watch]]`.
void pin_command(shell_t *sh, char *args);

// The console locked (logout, the idle or disconnect lock): every pin the console's shell changed
// goes back to input with no pull.
void pin_release_all(void);

// Pins the command changed, one bit each (tests).
uint64_t pin_changed_mask(void);

#endif
