# Boards

Schematics of boards SOS runs on or was evaluated for, one directory each (the PiCowbell
Adalogger's is in [../peripherals/](../peripherals/)). The boards themselves, by serial, are
listed in the developers' own registry, not here; what follows is what a board's hardware
changes mean for SOS.

## Hardware changes that need a setting

| Board | Change | Since | SOS setting |
|---|---|---|---|
| dev-1 (Pico 2 W + PiCowbell Adalogger, serial `F94525FD61D9A1CC`) | SJ1 closed: the SD socket's card-detect switch reaches GP15 | 2026-11-29 | `sd_card_detect = 15` (provisioning) or `sd detect 15` (console) |

- **SJ1 on the PiCowbell Adalogger** is open from the factory. Closed, it connects the socket's
  CARD_DETECT switch to GP15: shorted to ground with a card in, floating with none (the board
  has no pull-up; SOS uses the RP2350's). The firmware can't tell an open SJ1 from an empty
  socket, so card detect is a per-board setting (#191, `man sd`). A board with SJ1 closed
  keeps GP15 for it: nothing else (Lua's planned GPIO access, #40) may use the pin.

## Checking a Pimoroni Pico Plus 2 W

[tools/hwcheck/](../../tools/hwcheck/README.md) checks a Pico Plus 2 W's hardware before SOS
runs on it: the chip, all 16 MB of flash, the 8 MB PSRAM and the RM2 Wi-Fi (#1051). It runs from
RAM and **erases the whole flash**.
