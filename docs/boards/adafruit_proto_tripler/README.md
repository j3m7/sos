# Adafruit Proto Tripler PiCowbell

[Product 5967](https://www.adafruit.com/product/5967): a base plate with three Pico positions
wired in parallel, a LiPo charger, an on/off switch, a reset button and a NeoPixel. Planned as
the development base: a Pico Plus 2 W in one position, the PiCowbell Adalogger in another, and a
2500 mAh LiPo battery. No display is planned.

**Status (2026-12-27): taken from the design files and datasheets; nothing here has been measured
on a board yet, and none of the [plan](#plan) is built.** Today SOS's `power` command shows VSYS and
whether USB power is present, nothing more.

Sources: [the Eagle schematic](Adafruit%20Proto%20Tripler%20PiCowbell.sch) (rev A; by Adafruit,
CC BY-SA 3.0, from [their repository](https://github.com/adafruit/Adafruit-Proto-Tripler-PiCowbell-PCB),
commit 6cd3732), [Adafruit's guide](https://learn.adafruit.com/adafruit-proto-tripler-picowbell),
and the [MCP73831 datasheet](https://ww1.microchip.com/downloads/en/DeviceDoc/MCP73831-Family-Data-Sheet-DS20001984H.pdf).

## Pins

| Pin | On the Tripler | With SOS |
|---|---|---|
| GP4, GP5 | STEMMA QT and EYESPI I2C; no pull-ups on the board | the Adalogger's RTC (I2C0), which has pull-ups; the fuel gauge in the plan |
| GP16, GP18, GP19 | EYESPI MISO, SCK, MOSI | the Adalogger's SD card (SPI0): a display would share the bus |
| GP17 | EYESPI SD card select | the Adalogger's SD card select: don't use a display's own card slot |
| GP15 | EYESPI touchscreen select | card detect, on an Adalogger with SJ1 closed ([../README.md](../README.md)) |
| GP20, GP21, GP22 | EYESPI DC, display select, interrupt | free |
| GP26 (AD0) | EYESPI backlight | free |
| GP27 (AD1) | nothing | free |
| GP28 (AD2) | NeoPixel data, with 22k to ground; both cut off by the "AD2" jumper | not driven today; the status light in the plan |

## The switch

The "Enable" slide switch has one job: turning the 3.3 V supply on and off. "Off" connects the
Pico's 3V3_EN pin to ground; "On" leaves the pin open, and the Pico's 100k resistor pulls it up to
VSYS. The switch's third contact is not connected.

| | On | Off |
|---|---|---|
| 3.3 V: the Pico, the Adalogger, the NeoPixel, STEMMA QT, EYESPI | on | **off** |
| VBUS and VSYS | live | **still live** |
| Charging from USB | yes | yes |
| The RTC | from 3.3 V | from the Adalogger's coin cell |

- **It is a power cut, not a shutdown request.** No GPIO sees the switch, so SOS gets no warning.
  Run `poweroff` first and wait for "safe to cut power". Without it the card is not damaged, but
  the last second or so of writes can be lost (`man poweroff`).
- **It doesn't disconnect the battery.** When off, a Pico Plus 2 W draws about 60 uA at 4.2 V:
  42 through the 100k pull-up and 19 through its VSYS divider (150k + 75k), by calculation.
  Unplug the battery for storage or soldering.
- **Switching it back on is a cold boot.** To restart only, use `reboot` or the RESET button (the
  RUN pin to ground).
- **It can't select a boot mode or be read by software** as the board is wired.

## Power and charging

- **Charger:** MCP73831T-2ACI, to 4.20 V. Two 4.7k resistors in parallel set about 425 mA
  (Adafruit says 500). A 2500 mAh battery takes roughly 6 to 7 hours.
- **Jumpers on the back**, both closed from the factory: "Cut for 250mA" halves the current (about
  213 mA) for batteries under 500 mAh; "Chg En" disconnects the charger from the battery, for
  cells that must not be charged.
- **On USB:** VSYS is USB less the Pico's diode. The battery is switched off from VSYS and charges.
- **On battery:** a P-MOSFET (DMG3415U) connects the battery to VSYS with almost no drop, so
  `power` shows approximately the battery's voltage. On USB it says nothing about the battery.
- **The Plus 2 W's regulator (AP7366) only steps down:** 3.3 V starts to sag when the battery nears
  3.4 V. The ADC's reference sags with it, so SOS's own voltage readings then come out too high.
- **LEDs:** orange is charging; green is full. Adafruit's guide says green with no battery too, but the
  charger's output floats then (its datasheet, Table 5-1), so don't rely on it. Without USB both are off.
- **Polarity:** the schematic shows no reverse-polarity protection. Check the battery's plug
  against the board's markings before connecting it.
- **Other power inputs:** no connector, only the solder holes.
  - **Never feed VS (VSYS) with a battery connected.** Without USB the MOSFET joins VSYS to the
    battery, so 5 V would reach it with no charge control: a fire risk.
  - VB (VBUS) takes regulated 5 V, 1 A or more, and works as USB power does, charging included.
    Never together with USB: it is wired straight to the Pico's USB connector.
  - 3.3V, also on STEMMA QT, is an output: don't feed it.

## Plan

Agreed 2026-12-27, for the Pico Plus 2 W. Steps 1 and 2 are firmware only; 3 and 4 need the fuel
gauge.

### 1. Shutdown button

The Plus 2 W's BOOTSEL button, which SOS can read on GPIO45. Not tied to the Tripler.

- Held for 3 seconds, it does what `poweroff --halt` does. The LED changes when the 3 seconds are
  up. A shorter press does nothing.
- When the LED blinks fast and evenly it is safe to slide the switch to Off. RESET boots again.
- If something is busy (a file open or a script or program running after 10 s, a format, a card job), or
  the card didn't take its last writes, it refuses, as `poweroff` does, and the LED shows it.
- Let go before a reset or before power comes back: held then, it starts the USB boot mode.
- All of its feedback is on the Pico's green LED, so it works without the Tripler.
- Test: long presses during heavy flash, PSRAM and card activity. The button also pulls the flash
  chip's select line low, through a diode and 1k.

### 2. NeoPixel status light

On GP28, for power and shutdown only; the Pico's green LED keeps its blink codes. A per-board
setting, off by default (such as `led pixel 28`), which reserves the pin. Low brightness. It runs from
3.3 V, which may be under the LED's rated minimum: check its colours, and what it draws when dark.

| Light | Meaning | Needs step |
|---|---|---|
| off | normal, on battery | |
| dim blue | normal, on USB | |
| pulsing white | shutting down | 1 |
| steady green, brighter than "charged" | halted: safe to slide the switch | 1 |
| three red flashes | shutdown refused: something is busy | 1 |
| amber | charging | 3 |
| dim green | charged | 3 |
| slow red blink | battery low | 4 |

### 3. Fuel gauge

[Adafruit 5580](https://www.adafruit.com/product/5580) (MAX17048), I2C address 0x36, between the
battery and the Tripler's JST connector, and on STEMMA QT. It also needs a
[JST PH jumper cable](https://www.adafruit.com/product/4714) and a STEMMA QT cable. Check the
polarity of the battery and of the cable against both boards.

- SOS looks for it at boot; no setting. Without one, nothing changes.
- `power` shows the voltage, the percentage and the state, such as `battery 3.92 V, 71%, charging`.
- Charging: USB present and the level rising. Charged: USB present, near 100 % and no longer
  rising. This can lag; the Tripler's own LEDs show the charger's exact state.
- It only measures: it can't disconnect the battery, and it draws a little from it with the switch Off.

### 4. Low battery

On battery only:

- **20 %:** a log line, `power` and `health` say so, and the light blinks red slowly.
- **3.5 V for 30 seconds:** a clean shutdown, then the lowest practical power state. Files still
  open after 10 s are closed: the battery won't wait. The 30 seconds keep a Wi-Fi dip from
  triggering it.
- **USB comes back:** SOS restarts by itself. VSYS shows USB even with Wi-Fi off.
- **Power-on with a flat battery and no USB:** it stops early in boot, before mounting the card.

With the switch still On, the halted board keeps drawing current from the SD card, the NeoPixel and
the rest of 3.3 V. At a guessed 2 mA, the 5 % or so left at 3.5 V lasts two to three days, but
only in a low-power state SOS doesn't have yet: today's halt keeps the chip awake and would likely last only hours.
Measure both. Use a battery with a built-in protection circuit.

### Along the way

The `supply` health check can warn falsely for about a minute after USB comes back: it compares the
lowest VSYS since its last run, a battery reading, with the limit for USB.

## To measure on the board

- [ ] The current with the switch off.
- [ ] The current when halted with the switch on.
- [ ] VSYS and 3.3 V against the battery's voltage, down to 3.5 V.

## Optional later: a safe slide switch

Not planned; it makes the slide switch itself start a clean shutdown. A paper design, not tried.

**The cut:** the top-side trace from the switch's "Off" leg to the ground strip beside it, 0.4 mm wide
with about 1.5 mm exposed, under the "E" of "Enable". The nearest other copper on top is the GP17 via (the
SD card's select) in the "O" of "Off": only about 0.7 mm away, edge to edge; GP17 also runs on the back of the board there.
Afterwards the leg must not connect to ground. A solder bridge restores it.

| Part (BSS138 or similar) | Drain | Source | Gate |
|---|---|---|---|
| Q1 | the switch's "Off" leg | GND | VSYS through 1M |
| Q2 | Q1's gate | GND | HOLD (a free GPIO, such as GP10), with 8.2k to GND (100k isn't enough on A2 chips: erratum E9) |
| Q3 | SENSE (such as GP11, internal pull-up) | GND | the switch's third contact, with 1M to GND |

- SOS sets HOLD high early in boot. Switched off, SENSE goes high and the power stays on until SOS
  has shut down and sets HOLD low.
- With HOLD low (no SOS support, BOOTSEL, a reset) the switch cuts power at once, as today. If SOS
  hangs: switch to Off, then RESET.
- It can't turn the power off while the switch is On. That needs a latch powered from VSYS, not
  designed yet; it would also let the shutdown button and a low battery turn the board fully off.

**Not a supercapacitor:** "Off" disables the regulator, so one on VSYS doesn't help. One on 3.3 V has
about 0.5 V to give, so 10 s at 150 mA takes about 3 F, with inrush limiting and reverse blocking.
The battery already holds the energy; only the enable signal has to wait.

**No bare voltage taps.** Wiring the battery or the green LED to GP26 or GP27 through resistors, instead of
the fuel gauge, feeds current into the chip's unpowered pins when the switch is Off (the LED's only with USB in). On the Plus
2 W those header pins also reach GPIO40 and GPIO41, which allow only 0.5 V above their supply (RP2350
datasheet, absolute maximum ratings). Each tap would need a MOSFET that disconnects it when 3.3 V is
off, as the Plus 2 W has for VSYS. Never connect the charger's STAT pin directly: it goes to about 5 V.
