# A second board: the Pimoroni Pico Plus 2 W (dev-3): design note

> **Since 2026-12-27 (#1185)** a build with a card has no built-in roots: only the approved file on
> the card is trusted, and a board without one trusts no server. Where this note speaks of built-in
> roots it describes the time before; [tls.md](../tls.md) is current.

Status (2026-12-16): built; the Plus 2 W is a supported board. The note was merged as #1054, after
the hardware check (#1052, `tools/hwcheck/`) passed on dev-3. Phase 1, the card-less image, is #1056
and its tools #1057 (with `smoke --no-card`); phase 2's tests and CI came with them and the features
matrix. Phases 2b and 3 were done through [build-targets.md](build-targets.md) rather than as
written in §9: a build names a board and a carrier (#1085, #1090), and FILES follows the carrier
(#1096). dev-3 has run with the Adalogger's card and RTC since 2026-12-06. Phase 4 is
[psram.md](psram.md). The user's answers to §10 are recorded in §10.1 as given on 2026-12-06;
answers 3, 4 and 8 there predate build-targets.md. Where this note and the code differ, the code is
the reference.

Goal: SOS on the Pimoroni Pico Plus 2 W, first **without an Adalogger**: an image that boots
to a shell on the USB console and over Wi-Fi/SSH, with the card and the RTC absent. Then tests
and CI, then an SD card and an RTC, then PSRAM. The user expects the Plus to become the main
board once A4 chips are the ones shipping, so this note treats it as a real target rather than
a one-off variant. Nothing here may close off a Plus with a card or with PSRAM in use.

The board: RP2350B (QFN80, GPIO0-GPIO47), 16 MB QSPI flash (Winbond W25Q128,
JEDEC `ef 40 18`), 8 MB PSRAM (APS6404L) on QMI chip select 1 at GPIO47, an RM2 module (the
CYW43439, as on the Pico 2 W), the user LED on the CYW43's GPIO 0. SDK board header:
`pico-sdk/src/boards/include/boards/pimoroni_pico_plus2_w_rp2350.h` (SDK 2.3.1). Schematic:
`docs/boards/pimoroni_pico_plus2/Pimoroni_Pico_Plus_2_W_Schematic.pdf`. dev-3 is serial
`0952B42A617AA974`, unsecured, and must stay that way: nothing in this note writes OTP.
Its chip is an A4. That holds for this one board: Plus 2 W boards come with an A2 or an A4, and
`version` says which.

## 1. What exists today

### 1.1 How the board is chosen

- `PICO_BOARD` is a cache variable, `pico2_w` by default (`CMakeLists.txt:4`). Any value is
  accepted. A board SOS doesn't know builds, and the build checks nothing about it.
- The features follow the board only through `PICO_CYW43_SUPPORTED`: NET defaults to ON when
  the board has the Wi-Fi chip (`cmake/features.cmake:54-58`, docs/design/build-features.md
  §4.8). The Plus header sets it (`pimoroni_pico_plus2_w_rp2350.h:18`), so NET, TLS, SSH and
  the rest come on as for the Pico 2 W.
- The flash size comes from the board header (`CMakeLists.txt:1084-1096`, falling back to
  4 MB), and goes to the image-fits check and to `provision`.
- The presets are all Pico 2 W or Pico 2 (`CMakePresets.json`; `"displayName": "Pico 2 W
  (Debug)"` at `:6`). `just build <preset>` builds in the preset's own `binaryDir`, read from
  CMakePresets.json by `tools/preset-dir.py`, as `cmake --preset` does.

**A trial build** (this note, 2026-12-06): `cmake --preset release -B build-plus2w
-DPICO_BOARD=pimoroni_pico_plus2_w_rp2350 -DSOS_SIGN_KEY=none` configures with every default
feature, and the build fails in one place only:

```
src/shell/pin_board.c:38:1: error: static assertion failed: "core/pins.h: the VSYS sense pin"
```

With that assertion disabled locally (not committed), the image links, and the image-fits
check reports `image: 1738 KB of 16356 KB before the flash stores at 0xff9000`. So the port
consists of fixing the board assumptions in §1.2, not of making the code build.

### 1.2 Every place that assumes the Pico 2 W or the Adalogger

| Where | Assumption | On the Plus 2 W |
|---|---|---|
| `CMakeLists.txt:4` | `PICO_BOARD` default `pico2_w` | set per preset (§4.1) |
| `CMakeLists.txt:690-703` | `SOS_RTC_LOAD_PF` 12.5 pF: the Adalogger's PCF8523 crystal | unused without an RTC; stays for phase 3 |
| `CMakeLists.txt:1070-1072` | `--abs-block` in the signed UF2 when `PICO_RP2350_A2_SUPPORTED` (RP2350-E10) | the Plus header also sets A2 support (`:102-105`); harmless on A4; kept (§6.3) |
| `CMakeLists.txt:1084` | flash 4 MB when the header can't be read | the header gives 16 MB |
| `src/core/pins.h:22-35` | fixed pins: UART 0/1, RTC I2C 4/5, SD SPI 16-19, board pins 23, 24, 25, 29 | the same header pins (§1.3); **29 is not VSYS** on the Plus, and 40-47 have owners SOS doesn't list |
| `src/core/pins.c:15-28` | owner texts: "Wi-Fi clock, VSYS sense" for GP29, "Pico 2: ..." for the others | VSYS sense is GPIO43; new rows for 40-43, 45, 47 (§3.2) |
| `src/shell/pin_board.c:18-39` | build-time checks that the board header matches `pins.h`; **`PICO_VSYS_PIN == 29`** | fails: the header says 43 (`:98-100`). This is the one build error |
| `src/shell/pin_board.c:70` | `pin` covers `NUM_BANK0_GPIOS` pins | 48 on the RP2350B (`platform_defs.h`), so `pin` reaches GPIO47, the PSRAM's chip select (§7) |
| `src/core/board.c:24-37` | LED on `CYW43_WL_GPIO_LED_PIN` when NET is on | the same: the Plus header defines it as 0 (`:143-145`) |
| `src/core/sensors_board.c:84-104` | VSYS shares its pin with the Wi-Fi clock (GP29), read under the CYW43 lock; USB power from the CYW43's GPIO 2 | VSYS on GPIO43 (ADC3, `ADC_BASE_PIN` 40) through its own divider (150k/75k, the same 1/3) and a FET that is always on (schematic p. 2); USB power from the RM2's GPIO 2, as on the Pico 2 W. The existing branch works, but the lock isn't needed, and a NET-off build reads nothing (§3.3) |
| `src/core/sensors_board.c:106-127` | the plain Pico 2's `PICO_VBUS_PIN` | not defined on the Plus: not taken |
| `src/time/rtc.h:4`, `rtc.c:15-17`, `:68-99` | PCF8523 on I2C0, GP4/GP5, found by its 10k pull-ups | no RTC. The Plus has no pull-ups on GP4/GP5 (its Qw/ST connector, X3, schematic p. 2, has none), so `rtc_init()` finds the bus floating and says `rtc: not found (no I2C pull-ups on GP4/GP5: Adalogger not attached?)` (`timesync.c:480-484`). That works as is |
| `src/files/sdcard.c:62-82` | SD card on SPI0, GP16-19, 25 MHz, no card-detect pin unless set | no socket: the pins float. See §5.1 |
| `src/files/sdcard.c:1041`, `src/core/config.h:44` | card detect on GPIO0-29 only | fine: the Adalogger's SJ1 goes to GP15 |
| `src/main.c:273`, `:318`, `:412` | card detect set up, log files started, card polled | runs with nothing there (§5) |
| `src/main.c:422`, `src/core/ledpat.c:20,29` | the LED shows "card" (3 short blinks) while no card is mounted | shown forever on a board with no socket (§5.1) |
| `src/core/logfile.h:51`, `logfile.c:286-293` | with no card mounted, a quiet mount every 60 s | an SPI init on floating pins every minute (§5.1) |
| `tools/provision.sh:37,47,127` | `-f` defaults to 4 MB; the record goes 3 sectors below that | wrong place on a 16 MB board unless `-f` is given; `ninja provision` passes the build's size, and `just provision <preset>` provisions from that preset's build (default `debug`, so `build/`) |
| `tools/flash.sh` (whole guard) | checks the key, the floor and the slot, **not the board type** | a Pico 2 W image would flash to dev-3, and the other way round (§6.2) |
| `tools/board/smoke.py:63-76`, `smoke.d/*.py` | a card (`sd`, `log`, `man`, `time zone`, the `/smoke` round trip, every module's scratch directory) | needs a card-less subset (§8.3) |
| `README.md:12`, `:74` | "4 MB of flash" | text only |

### 1.3 The Plus 2 W against the Pico 2 W

From the SDK headers and the schematic:

- **The header pins are the Pico's.** GP0-GP22 and GP26-GP28 are on the same header positions
  (schematic p. 2, header list). So a PiCowbell Adalogger fits and uses the same pins: SPI0 on
  16-19, I2C0 on 4/5, card detect on GP15 through SJ1. The differences are all off the header.
- **GPIO40-42 are wired to the header's GP26-28 through 1k** (resistor array RN2, schematic
  p. 1), so that those header pins also reach the RP2350B's ADC (ADC0-2). Each of those header
  pins therefore has two GPIOs. Driving GPIO26 and GPIO40 against each other passes current
  through 1k: not damaging, but wrong. SOS uses none of them today.
- **VSYS sense: GPIO43** (ADC3), not GP29. The CYW43 clock stays on GP29, as on the Pico 2 W.
- **User switch: GPIO45**, which is also BOOTSEL: the button pulls the flash chip select low
  through a diode (schematic p. 2, "Combined USB boot & user switch"). External 3.3k pull-up.
- **PSRAM chip select: GPIO47**, with a 100k pull-up to 3.3 V (R12), so the PSRAM stays
  deselected while nothing drives the pin.
- **Qw/ST connector (X3)** on GP4/GP5, with no pull-ups of its own: the same bus as the
  Adalogger's RTC once one is fitted.
- **CYW43 pins** 23, 24, 25, 29 as on the Pico 2 W (`pimoroni_pico_plus2_w_rp2350.h:110-137`),
  so `pin_board.c:22-27`'s check passes. No `CYW43_WL_GPIO_SMPS_PIN` (the RM2's GPIO 1 isn't
  connected); SOS doesn't use it.
- **USB power sense**: VBUS through a 10k/10k divider to the RM2's GPIO 2
  (`CYW43_WL_GPIO_VBUS_PIN` 2), as on the Pico 2 W.
- **Debug**: a JST-SH SWD connector (X2).

## 2. Goals and non-goals

Goals:
- Phase 1: a card-less image for the Plus 2 W that boots, opens the console on USB, joins
  Wi-Fi and serves SSH, with every security-core function of the Pico 2 W build (root secret,
  sealed configuration, console password, health checks, watchdog, glitch detector, fault
  record, reset history).
- One source tree. Board differences live in `*_board.c`, `board.h` and `pins`, chosen by
  `PICO_BOARD` (build-features.md decision 9), not in `#if PICO_BOARD` scattered through the
  code.
- The tools can't put the wrong board's image or configuration on a board.
- A later Plus with a card (phase 3) and with PSRAM (phase 4) needs no change to anything
  phase 1 stores.

Non-goals:
- PSRAM use (heap, buffers): §7 lists the constraints and points to psram.md, which is where
  it is designed and built.
- Making FILES an optional feature (build-features.md §4.7). The card-less image keeps the file
  code and has no card at run time (§5).
- An internal flash file system for card-less boards (§10, question 6).
- Secure boot or OTP on dev-3: none, ever.

## 3. Board support in the build

### 3.1 A board table in CMake

Decision: `cmake/board.cmake`, included next to `features.cmake` (after `pico_sdk_init()`),
knows the boards SOS supports and refuses any other `PICO_BOARD` at configure time:

| `PICO_BOARD` | Family |
|---|---|
| `pico2_w` | `pico2` |
| `pimoroni_pico_plus2_w_rp2350` | `plus2` |

It defines `SOS_BOARD_PLUS2` (0 or 1) on every source of the target, tested with `#if` as the
features are (build-features.md decision 4). This is not a feature: there is no
`SOS_FEATURE_PLUS2` (§4.8 there). The family decides the pin table and the sensor reads. Phase 1
adds no SD-slot column: that comes with §5.4, if the small switch is chosen.

Since build-targets phase 3 (build-targets.md §7) the network is always built, so every board has
the Wi-Fi chip: the plain Pico 2 left the table then, and the plain Pimoroni Pico Plus 2 (no W)
isn't a candidate.

### 3.2 Pins

- `pin_board.c`'s VSYS check compares `PICO_VSYS_PIN` with a per-family constant
  (`PINS_BOARD_VSYS`: 29 on `pico2`, 43 on `plus2`). This removes the build error.
- `pins.c`'s reserved table gains, under `#if SOS_BOARD_PLUS2`:
  - 40, 41, 42: "board (header GP26/27/28 through 1k)";
  - 43: "board (VSYS sense)";
  - 45: "board (user/BOOTSEL button)";
  - 47: "board (PSRAM select)".
  On the Plus, GP29's text becomes "board (Wi-Fi clock)". `pins.c` is plain C shared with the
  host tests and `mkconfig` (`tests/CMakeLists.txt:278-280`, `tools/host/mkconfig.c:222`): host
  builds define `SOS_BOARD_PLUS2=0`, and the pin tests run a second time with 1. The only host
  use of the table is the card-detect check, which accepts GPIO0-29 only (`config.c:111-113`),
  so the new rows (all above 29) never change a host tool's answer.
- Phase 1: the SD and RTC pins (GP4/5, GP16-19) stay reserved, as on the Pico 2 W. Phase 1
  changes no feature flags (§5.1), so the SD driver still drives GP16-19 at every mount retry
  and they can't be handed to `pin`.
- Later (§5.4): the user's decision is to free them on the card-less image (§10, question 8),
  for `pin`, Lua and the Qw/ST connector. *Done* through the carrier
  (build-targets.md §3, #1090 and #1096): with none, `pins.c` reserves neither the RTC's pins
  nor the card's. Of the two points this note left to that step, the RTC probe on GP4/5
  is settled (with no carrier `rtc_init()` isn't called, build-targets.md §3), and there is no
  saved `pin` setting to carry over to an image with the slot.

### 3.3 Sensors

Decision: a `plus2` branch in `sensors_board.c`: VSYS from GPIO43 (`adc_select_input(43 -
ADC_BASE_PIN)`) without the CYW43 lock, read whether or not the radio started and whether or
not NET is built; USB power from the RM2's GPIO 2 only when the radio is up, as today. The
divider is the same 1/3, so `SENSORS_VSYS_DIVIDER` stands. The temperature sensor is
`ADC_TEMPERATURE_CHANNEL_NUM` (8 on the RP2350B, 4 on the RP2350A; the SDK's macro already
follows the package). The `supply` and `chip-temp` checks' limits were set on dev-1 and are
kept; the phase 1 board run reads them on dev-3.

### 3.4 `version`

`version`'s board line names the board: `board: serial 0952B42A617AA974 (Pico Plus 2 W)`. The
smoke run's pattern (`board: serial [0-9A-F]{16}`, `smoke.py:54`) still matches. The chip line
already names the revision (`core/chipinfo.c`; "RP2350 A4 (revision 3, ROM 4)"); it gains the
package (QFN80 or QFN60, from `SYSINFO`), so a log or a bug report says which chip it was.

## 4. Flash layout

### 4.1 What is where

SOS has no partition table, no A/B image slots and no over-the-air update: one image from the
start of flash (`binary start: 0x10000000`), and seven 4 KB stores counted from the **end** of
flash (`src/core/flashlayout.h:8-32`, `FLASHLAYOUT_SECTOR_FROM_END(n)` =
`PICO_FLASH_SIZE_BYTES - n * 4 KB`):

(As it was then: since 2026-12 the settings are three records with a second copy each, in -1 to -3
and -7 to -9, and `src/core/flashlayout.h` has the list.)

| From the end | Store | Plus 2 W offset |
|---|---|---|
| -1 | SSH host key, first copy (`keysector.c`) | `0xfff000` |
| -2, -3 | configuration slots B and A (`settings.c`) | `0xffe000`, `0xffd000` |
| -4 | root secret, open boards (`rootflash.c`) | `0xffc000` |
| -5 | wrong console passwords (`failflash.c`) | `0xffb000` |
| -6 | reset history, RTC drift baseline, NTS time floor (`history_board.c`, `timesync.c:136-145`) | `0xffa000` |
| -7 | SSH host key, second copy | `0xff9000` |

Every store checks at boot that the image ends below its sector (`__flash_binary_end`, e.g.
`settings.c:274-276`), and the build fails when the `.bin` reaches the lowest store
(`cmake/image-fits.cmake`). Nothing else uses a fixed offset: the code that reads flash size
uses `PICO_FLASH_SIZE_BYTES` (`statecheck_board.c:134`, `fullcheck_board.c:260`,
`shell.c:262`, `health_board.c:184`). The XIP window for chip select 0 is 16 MB, so the last
store ends exactly at the end of the window; 24-bit addressing covers the W25Q128.

### 4.2 With 16 MB

Decision: **the layout stays counted from the end of flash.** A Plus image puts the stores at
`0xff9000`-`0xffffff`, and no source changes for it. The rule "a new store goes below the
lowest" (`flashlayout.h:17-18`) holds on every board. The alternative, pinning the stores at
the 4 MB mark on every board, would make the two boards' offsets equal but cap the image at
4 MB on a 16 MB part, and it changes nothing that matters: a board's image and its stores never
move between boards.

What must not move, once dev-3 has run SOS: the root secret's sector (-4). Everything else is
sealed under keys derived from it; an image that looks elsewhere (a 4 MB image on dev-3 looks
at `0x3fc000`) finds an erased sector, makes a **new** root secret there, and sees an
unprovisioned board. Nothing is lost (going back to the right image finds the old secret), but
it is a second identity on one board. §6.2 keeps that from happening by accident.

The 12 MB between the image (1.7 MB) and the stores is unused. It is the obvious place for
A/B image slots or an internal file system later (§10, question 6); neither is designed here.

The `flash` health check judges the JEDEC ID against the build's size
(`hwtest.c:175-199`): `ef 40 18` is 16 MB from Winbond, a PASS. A 16 MB image on a 4 MB chip
FAILs there.

### 4.3 dev-3's flash before the first SOS boot

hwcheck's RAM-only image left the whole flash erased, and the park image's write test, when it
was run, covered 1 MB to 16 MB (`tools/hwcheck/README.md` on branch `hwcheck`). Whether the top
seven sectors are erased now is not known for certain. The first boot shows it: an erased
board logs a new root secret and no configuration. Anything else (a store saying "newer
format", or "damaged") is the phase 1 run's stop condition (§9, phase 1).

## 5. The card-less build

### 5.1 The SD slot

FILES is not an option (build-features.md §4.7: "Until then FILES is always on"), and making it
one is the largest cascade in that note. The card can already be missing at run time, and most
of SOS copes (§5.2). What doesn't fit a board with no socket at all:

- With no card-detect pin, nothing says "no socket". `sdcard_mount_retry()` runs the SD driver's
  init on SPI0 every 60 s (`logfile.h:51`, `logfile_board.c:41`), on four floating pins. How
  long a failed init holds the main loop on floating lines has not been measured, nor how it
  compares with an empty Adalogger socket.
- The LED shows "card" for ever (`ledpat.c:16,29`), which hides the patterns below it.
- The `card`, `sd-bus` and `sd-check` checks say "no card mounted" (`statecheck.c:396-402`),
  which reads like a fault to be fixed.

Decision (user, 2026-12-06): **phase 1 changes no feature flags.** The Plus image is built with
the same features as the Pico 2 W's, and the runtime treats the board as an Adalogger with an
empty socket. The costs above are accepted for phase 1:

- the mount retry every 60 s on floating pins. Its cost is measured on dev-3 in phase 1 (§9):
  the main loop's longest pass (`load`) with and without the retry. A stall near the watchdog
  is a stop condition;
- the LED's "card" pattern, and `card`, `sd-bus` and `sd-check` reporting "no card mounted";
- GP16-19 driven by the SD driver, so they stay reserved (§3.2).

Two existing runtime settings stop the retry without a build change, for a session that needs
it quiet: `sd unmount` (no quiet remount until the next boot, `sdcard.c:1100`), or `sd detect
<pin>` on a pin that reads "no card" (`sdcard.c:1101-1104`), which takes that pin. Neither is
the default.

The build learning that the board has no card slot is a later step (§5.4).

A second option for the RTC isn't needed: `rtc_init()`'s pull-up test already finds no RTC on a
bare Plus in about 100 µs (`rtc.c:71-85`), and everything downstream handles `RTC_ABSENT`
(`timesync.c:222,266,526,572`). The wording "Adalogger not attached?" is right for the Plus too.

### 5.2 What a card-less board loses

| Function | Where its state lives | On dev-3, phase 1 |
|---|---|---|
| Log files `/sys/log/*` | card (`cardpaths.h:22`) | none: RAM log only (`log`, `dmesg`, `log history`) |
| Manual pages, `man install` | card `/sys/man`, `/var/man` | `man` fails: no card |
| Time zone database | card `/sys/tz` | `time zone <name>` and `time zone list` fail. A zone already saved stays in the configuration and local time works (build-features.md §3: `tzrule.c` is core) |
| Extra TLS roots | card `/var/conf/tls/roots.pem` | built-in roots only; `tls roots add` fails |
| Cron | card `/var/conf/cron.tab` (`cron.c:27`) | no tasks |
| Mail | card `/var/conf/mail`, `/var/mail` | `mail` fails at its first file |
| Lua | card `/var/lua`, `autorun.lua` | `lua -e` works for root only (its gate, `/sys/bin/lua`, is on the card: groups.md §5); scripts from files and `sos.sd` don't |
| SFTP, `tar`, `gzip`, `fetch` to a file, `>`/`tee`, `sha256sum <file>`, `edit` | card | fail with the message; pipes and `fetch` to the screen work |
| `sd check` (FSCK) | card | fails with the message |
| Encrypted cards | key from the root secret (`cardkey_init()`, `main.c:280`) | key still derived (cheap; phase 3 needs it unchanged) |
| Glitch detector | resets counted in the reset history (flash) and the RAM log | unchanged |
| Configuration, root secret, host key, password count, reset history, NTS time floor | flash (§4.1) | unchanged: **the security core needs no card** |

### 5.3 Time without an RTC

Decision: NTS only, as on any board whose RTC is missing today; nothing new. Each boot starts
with the clock unset:

- The first NTS key exchange accepts the server's certificate with dates unchecked
  (docs/time.md: "certificate dates not checked (clock not set)"); its keys serve that one
  sync. The time it gives must not be more than a day before the stored floor, which lives in
  the history sector (`timesync.c:136-145`, `:335`), so the floor still protects a card-less
  board.
- Until that sync, every other TLS connection (fetch, http, mail, `tls roots add`) is refused
  with "the clock isn't set" (docs/time.md), and so is anything that needs a date. Cron has no
  tasks anyway (§5.2).
- Log lines carry the uptime until then; the boot's history record has no wall time.
- With no network, `time set` on the console is the last resort (docs/time.md); `time sync
  sntp` too, unauthenticated.

So a card-less, RTC-less board always does the dates-unchecked exchange at boot. This is the
exposure docs/design/time-trust.md §2 names ("today that exposure exists only on a board with
no time at all"), and dev-3 is such a board at every boot. The floor bounds it from below; it
does not bound it from above. Accepted for phase 1; phase 3's RTC removes it. Noted as a risk
(§11).

### 5.4 Later: the build knows there is no card slot

*Done, the second way:* FILES follows the carrier ([build-targets.md](build-targets.md) §3, #1096),
and `SOS_BOARD_SD_SLOT` was never added. What follows is the choice as it stood.

Not in phase 1. Two ways, to be chosen when the step starts:

- **A small switch**, `SOS_BOARD_SD_SLOT` (ON/OFF, from the board table, §3.1): with it OFF,
  `sdcard.c`'s driver init and mount return at once with "this board has no SD card slot",
  without touching SPI0 or GP16-19; `sdcard_mount_retry()` does nothing; card detect is never
  set up; every command that needs the card fails with that message; the LED counts the card
  as fine (as it counts the network on a build without NET, `main.c:425`); `card`, `sd-bus` and
  `sd-check` SKIP. The file code stays in the image. A few dozen lines.
- **FILES as a real option**, build-features.md phase 6 (§4.7): the file code, FatFs and
  everything that needs files drop out of the image (about 47 KB of flash for `src/files`
  alone, and RAM). The largest cascade in that note, and the card-less Plus being a supported
  configuration (§10, question 2) is what makes it worth doing. It needs its own design, and
  starts by checking how each dependent feature behaves with no card.

Either one lets the SD and RTC pins be freed (§3.2).

## 6. Security on an unsecured A4 board

### 6.1 What runs differently

Nothing in SOS checks the chip revision: `chipinfo.c:11-27` only names it for `version`.
dev-2 (unsecured A2) is the precedent, and dev-3 follows it:

- **Root secret**: `rootsource_init()` (`main.c:265`, `rootsource.h`) looks in OTP, finds
  nothing, and since the board isn't console-only, makes and keeps the secret in flash sector -4
  at first boot (`rootflash.h`). Everything sealed (configuration, host key, console password
  verifier, card and mail keys) derives from it, as on dev-2.
- **OTP**: read only. `rootsource.h` "This firmware never writes OTP"; the burn image
  (`SOS_BURN_IMAGE`, `CMakeLists.txt:840-848`) is the only code that writes it, and it must
  never be built for or flashed to dev-3. The `otp` health check reads a blank OTP; dev-3's
  result should match dev-2's (not compared yet).
- **Secure boot**: off; the boot ROM runs any image. Images are still signed with the public
  development key, because dev-3's `boards.conf` section lists accepted keys and the flash
  guard refuses anything else (`tools/flash.sh`, "flash guard").
- **Console-only**: not set (no OTP marker).

### 6.2 The flash guard learns the board type

The SDK puts `PICO_BOARD` in every image's binary info (`standard_binary_info.c:46-48`);
`picotool info -a sos.elf` on the file prints `pico_board: pimoroni_pico_plus2_w_rp2350`
(checked on the trial build; no board involved).

Decision:
- `boards.conf` gains `board = <PICO_BOARD>` per section, default `pico2_w` when absent, so
  dev-1 and dev-2 need no edit. dev-3's section gets `board = pimoroni_pico_plus2_w_rp2350`.
- `board_check_image` (`tools/board/boards.sh`) refuses an image whose `pico_board` differs
  from the board's: exit 3, naming both. `-n` says it too.
- `provision.sh` takes the flash size from the board's type (`pico2_w` 4 MB, the Plus 16 MB)
  and refuses a `-f` that disagrees, so a `just provision` from `build/` can't write a 4 MB
  record to dev-3. `just provision`, `provision-check` and `flash` take the board's preset (or
  a build directory) as their first argument, as `just build` does: `just provision plus2w-release`.
- At run time, the `flash` boot check already FAILs a 16 MB image on a 4 MB chip
  (`hwtest.c:193-195`). It also gains the package: an RP2350B build on a QFN60 chip, or the
  other way round, is a FAIL naming both.

### 6.3 A2 against A4

From the datasheet's revision history (`docs/rp2350/rp2350-datasheet.pdf`, appendix C):

- **A3 fixed RP2350-E9** (the pull-down latching): "The pad circuit is modified to eliminate
  the erroneous leakage path". SOS works around E9 in three places: `rtc.c:68-70` (pull-up test
  first, at boot), `sdcard.c:1017` and `:2308` (card detect pulled up, not down), and `pin`'s
  "E9 suspect" mark (`pin_cmd.c:44-50`). All three are harmless on A4. Decision: keep them;
  `pin` drops its E9 mark on chips other than A2, since there it would warn about nothing.
- **A3 changed reset defaults** (ROSC drive-stage randomisation on; `clk_sys` starts from the
  ROSC) and **A4 changed only the boot ROM** (E18, E24's glitch mitigations, E25). The TRNG
  health check's settings were found on dev-1's A2 (#242), and the check gates key making
  (`health_board.c:343`, `HEALTH_GATE_KEYS`): a FAIL on A4 would leave dev-3 without a root
  secret. Not expected (the TRNG block is not listed as changed), but the phase 1 run checks it
  first.
- **Glitch detector**: armed by default at sensitivity 3, tuned on dev-1 (A2). Same hardware
  on A4 as far as the datasheet says; the phase 1 run watches its reset count (`glitch`).
- **`--abs-block`** (`CMakeLists.txt:1070`): the E10 workaround for A2 in signed UF2 files. The
  Plus header declares A2 support too (`:102-105`), and A4 ignores the extra block. Kept, so the
  UF2 path is the same on every board.

## 7. PSRAM: constraints for phase 1, and what psram.md built since

- **The SDK doesn't set it up unless asked.** `runtime_init_setup_psram()` is compiled only
  into `hardware_psram` (`psram.c:331-448`) and registered by
  `PICO_RUNTIME_INIT_FUNC_RUNTIME(..., PICO_RUNTIME_INIT_PSRAM)` there (`:446-447`). Phase 1 of
  this port didn't link it, so nothing touched QMI chip select 1 or GPIO47; the first image to do
  so was the `psram` measurements' test build (`-DSOS_PSRAM_TEST=ON`, [psram.md §8](psram.md)).
  **Since psram.md's phase 1a (#1119) every `plus2` image links it**, with
  `PICO_AUTO_DETECT_PSRAM_SIZE=1`: a board whose PSRAM doesn't answer gets a pool of 0 bytes and
  a boot log line, not a fault (psram.md §2). `SOS_PSRAM_TEST` now only adds the `psram` command.
- The board header still sets `PICO_PSRAM_SIZE_BYTES` 8 MB, so the SDK's linker script gets a
  `PSRAM` memory region at `0x11000000` (`pico_standard_link/CMakeLists.txt:310-316`). Nothing
  is placed in it: SOS has no `__in_psram` data, and its own linker overrides
  (`config/ld/`) don't touch the region. The trial build's map confirms it: `PSRAM 0x11000000
  0x00800000` is declared, and `.psram_load` and `.psram_noload` are both 0 bytes. Today the
  PSRAM pool (`core/psheap`, psram.md §4.6) owns `0x11000000-0x117fffff`; only it, the `psram`
  health checks and the `psram` test tool address the window (and its uncached mirror at
  `0x15000000`) directly. Everything else reaches PSRAM through the heap API (`heap_alloc_in()`,
  `heap_alloc_from()`, psram.md §4). Still no `__in_psram` data (psram.md §7, "Static data").
- **GPIO47 is reserved** in the pin table (§3.2) so that `pin` and, later, Lua's GPIO access
  (#40) and card-detect settings can't take it. On the bare board its 100k pull-up keeps the
  PSRAM deselected.
- Flash writes: SDK 2.3.1's flash erase and program clean the XIP cache first and, with
  `hardware_psram` linked, set the PSRAM up again after (`flash_rp2350_restore_qmi_cs1()` calls
  `psram_initialize_internal`, `flash.c:121-140`, `psram.c:301`), so `flashop.c`'s writes
  shouldn't break a configured PSRAM. The same holds for SOS's `flash_do_cmd()` (the JEDEC read,
  `health_board.c:166-171`). The cost and the check were measured in psram.md §8.1 (M3): about
  0.55 ms more per operation with dirty lines, and the PSRAM intact after every one.
- PSRAM use (the heap's bulk class, Lua's PSRAM mode, mail and file
  buffers) is a design of its own: [psram.md](psram.md). It is done, all its phases
  built (2026-12-19). Not TCP buffers: lwIP's pools stay in SRAM (psram.md §3.2).

## 8. Build, CI and tools

### 8.1 Presets and `just`

- Presets `plus2w` (Debug, `build-plus2w`) and `plus2w-release` (Release,
  `build-plus2w-release`): `PICO_BOARD=pimoroni_pico_plus2_w_rp2350`, with the same features as
  the Pico 2 W presets (§5.1). Display names say "Pico Plus 2 W".
- `just build` builds every preset in its own `binaryDir` (`tools/preset-dir.py`). Board
  passes use `just build plus2w-release` (board passes run on Release images).
- Builds of board images are signed with the development key, as for dev-1 and dev-2.

### 8.2 CI

- `tools/features.sh` gains `plus2w` and `plus2w-release` (the latter by `--features-of
  plus2w`, as `pico2-release` is) and `plus2w-minimal`. CI's six feature shards share them
  (`.github/workflows/ci.yml:136-161`): about one more minute of build time spread over the
  shards.
- Host tests: the pin table and `pin` with `SOS_BOARD_PLUS2=1`. (The card checks' "no SD card
  slot" texts come with §5.4.)
- Release: published images are those without the Wi-Fi driver (THIRD_PARTY.md, "cyw43-driver
  license: not in releases"; `release.yml:101-102`). A Plus image with Wi-Fi is never published.
  A `plus2w-offline` image could be (§10, question 5).

### 8.3 Board tools

- `boards.conf`: dev-3's section gets `board =` (§6.2) and `host =` (§10, question 1). It is
  `shared = no` today, so no slot lock applies.
- `smoke.py`: `--no-card` (or `card = no` in the board's section) skips the card's steps: `sd`,
  `log` (`files: writing`), `man`, `time zone`, the `/smoke` round trip and `fetch` to a file,
  and the modules whose scratch directory is on the card (all five in `smoke.d/` today: each
  sets `DIR`). The `time` step keeps its `^rtc: ` pattern: with no RTC, `time` prints `rtc:    not found`
  (`timesync.c:830`).
  Modules gain `NEEDS_CARD = True` so a new module says it.

## 9. Phases

1. **Card-less image** (one firmware PR, one tools PR; about 300-450 lines with docs):
   `cmake/board.cmake` (§3.1), no feature flag changes (§5.1), the pin table and its check (§3.2),
   the sensors branch (§3.3), `version` (§3.4), presets and `just build` (§8.1); the flash guard
   and `provision.sh` board checks (§6.2). Board run on dev-3 (by serial; one board in BOOTSEL at
   a time), with stop conditions:
   - flash `build-plus2w-release/sos.bin` through `tools/flash.sh`: `flash guard: signature
     verified` and the board type accepted;
   - first boot on the USB console: `health` with `trng` and `crypto` PASS (stop on a FAIL),
     `flash` PASS `JEDEC ef 40 18 (Winbond, 16 MB)`, `rootsecret` made in flash, no store
     reporting anything but erased (stop if one does, §4.3);
   - `setup` on the console (password, Wi-Fi), SSH login, `net`, `time sync` (NTS with dates
     unchecked once, then verified), `power` (VSYS about 5 V on USB), `temp`, `glitch` (0
     detector resets), `pin` listing 48 pins with 43, 45 and 47 owned, `sd` saying no card is
     mounted, the LED's pattern;
   - the mount retry's cost: `load`'s longest main-loop pass over an hour with the retry, then
     after `sd unmount` (no retry). Stop if a retry holds the loop for more than about 1 s;
   - smoke `--no-card`. No soak in the port for now (user, 2026-12-06).
2. **Tests and CI** (one PR, about 150-250 lines): features combinations, host tests, smoke
   `--no-card` and `NEEDS_CARD`, docs (README, docs/boards/README.md, docs/building.md).
   Could go with phase 1's tools PR.
2b. **No card slot in the build** (§5.4): the small switch or FILES as an option, then the
   freed SD and RTC pins (§3.2). Sized when it is chosen.
3. **SD card and RTC.** If it is the PiCowbell Adalogger: the same pins (§1.3), so the code
   change is none in phase 1's terms (or, after 2b, the slot on for the Plus, or a `plus2w-card`
   preset; §10, question 3)
   and SJ1 closed for card detect on GP15. The work is the board pass: the full feature review's
   card sections, `sd test` speeds against dev-1 (the AES-last link order, build-features.md
   §4.6). Board time, little code; no soak for now. Other hardware (the
   carrier board in `sos-board`, with an RV-8803 RTC, SD power switching and card detect) needs
   an RTC driver and its own pins: a design of its own.
4. **PSRAM**: a design note first (§7): [psram.md](psram.md). Done, all its
   phases built (2026-12-19); its status paragraph lists the pull requests.

Each phase is a PR (or two) reviewed by the Reviewer, board-tested on dev-3, merged by its
owner.

## 10. Questions for the user

1. **dev-3's SSH host name**: `sos3`? It goes in `boards.conf` (`host =`) and the board's own
   `hostname` setting.
2. **Is the card-less Plus a supported configuration long-term**, built in CI and kept working,
   or a bring-up step until phase 3? If long-term, FILES as a real option (build-features.md
   §4.7) becomes worth its cost, for RAM.
3. **Phase 3 hardware**: a PiCowbell Adalogger on the Plus's header (same pins, no new code), or
   the carrier board (RV-8803, SD power and card detect: new driver), or both in turn? And when
   the card comes, should the Plus's default become "with card" (and the card-less image a
   preset), or stay card-less by default?
4. **Default board**: when the Plus becomes the main board, should `PICO_BOARD` default to it
   and `just build` build it? (Not before phase 3, this note assumes.)
5. **Release**: publish a Plus image without Wi-Fi (`plus2w-offline`) with the next release,
   alongside `offline` and `pico2`?
6. **Internal storage**: a card-less board has 12 MB of free flash. Is a small internal file
   system (for `/var/conf`, cron, logs) wanted later, or is "no card, no files" the rule?
7. **Sharing dev-3**: it is `shared = no` now. Will other sessions run board passes on it
   (then `shared = yes` and the slot lock)?
8. **Free pins on the card-less image**: keep GP4/5 and GP16-19 reserved (this note's first choice,
   §3.2), or free them while there's no Adalogger, for `pin` and the Qw/ST connector?

### 10.1 Answers (user, 2026-12-06)

1. Host name: **`sos3`**.
2. The card-less Plus is **a supported configuration**: built in CI and kept working.
3. Phase 3 hardware: **open**, decided when phase 3 starts.
4. Default board: the Plus becomes the default **after phase 3**. No soak in the port for now
   (user, 2026-12-06); whether one comes before the switch is decided then.
5. Release: **no** Plus image without Wi-Fi.
6. Internal file system in the free flash: **not at this time**.
7. Sharing dev-3: **eventually**; `shared = no` until then.
8. Pins: **free** GP4/5 and GP16-19 on the card-less image, once the build knows there is no
   card slot (2b, §5.4); reserved in phase 1 (§3.2).
9. Phase 1 changes **no feature flags** (§5.1); the no-card-slot build is a later step (§5.4).

## 11. Risks

- **TRNG health check on A4.** It gates key making; tuned on A2. Checked first in the phase 1
  run (§6.3). If it fails, dev-3 has no root secret until the check is retuned.
- **Wrong image or record on a board.** Without §6.2, a Pico 2 W image on dev-3 makes a second
  root secret at the 4 MB mark, and a 4 MB provision record lands mid-flash. The guard and the
  provisioning check close the tool path; `picotool load` by hand still goes around them.
- **Time at every boot.** No RTC: every boot runs an NTS exchange with dates unchecked, and
  everything TLS waits for it (§5.3). Phase 3 ends it.
- **Glitch detector on A4**: tuned on A2; false resets would show in `glitch`. Checked in the
  phase 1 board run; with no soak, a slow rate of false resets may only show in later use.
- **Wi-Fi**: the RM2's antenna and placement differ from the Pico 2 W's. #750's stalls came
  from placement and channel noise; the phase 1 board run checks `wifi` and `net`.
- **GPIO40-42 tied to the header's GP26-28.** Harmless while SOS drives none of them; Lua's
  GPIO access (#40) must treat each pair as one pin.
- **PSRAM window.** The PSRAM pool (`core/psheap`) owns `0x11000000`; everything but it and
  its health checks goes through the heap API (§7, psram.md §4).
