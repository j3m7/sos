# Boards

Schematics of boards SOS runs on or was evaluated for, one directory each (the PiCowbell
Adalogger's is in [../peripherals/](../peripherals/)). Each machine's `boards.conf` lists the
boards it flashes, with their keys and slots; what follows is the development boards' types and
what a board's hardware changes mean for SOS.

## Board types

`boards.conf`'s `board` field says what each board is (`tools/board/boards.sh`; docs/development.md,
"Boards and board slots"): `flash.sh` refuses an image built for another type, and
`provision.sh` takes the flash size from it.

| Board | Type (`board =`) | Flash | Notes |
|---|---|---|---|
| dev-1 | `pico2_w` (default) | 4 MB | Pico 2 W + PiCowbell Adalogger; secure boot on |
| dev-2 | `pico2_w` (default) | 4 MB | Pico 2 W + PiCowbell Adalogger; unsecured: never write its OTP |
| dev-3 | `pimoroni_pico_plus2_w_rp2350` | 16 MB | Pimoroni Pico Plus 2 W (RP2350B, A4), serial `0952B42A617AA974`, with an Adalogger's card and RTC since 2026-12-06 ([docs/design/board-plus2w.md](../design/board-plus2w.md)); unsecured: never write its OTP. **Retired 2026-12-29**: no longer in `boards.conf` |

dev-3 was the only Pico Plus 2 W, so no board runs the `plus2w` presets now. To build one:
`just build plus2w-release` (`build-plus2w-release/sos.bin`). The board type's schematic is in
[pimoroni_pico_plus2/](pimoroni_pico_plus2/).

The planned base for development, with a battery, is the Adafruit Proto Tripler PiCowbell:
[adafruit_proto_tripler/](adafruit_proto_tripler/README.md).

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
