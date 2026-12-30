# Clocks: one command for all of them: design note

Status (2026-12-22): **decided and built**, all three steps of §9. The user took all of §2's
decisions as recommended on 2026-12-22. The figures in §3 are from test builds on dev-3 (a Pico
Plus 2 W), at the stock 1.10 V.

## 1. The problem

Clocks are set in four places, and no command shows them together:

- the system clock is the SDK's default, 150 MHz, fixed when the image is built;
- the SD card's clock is a constant in `sdcard.c`, and `sd speed` changes it until the reboot;
- the PSRAM's comes from the SDK's rule (at most 133 MHz, which is over the chip's limit at 3.3 V);
- the Wi-Fi chip's bus is the SDK's divider of 2, right only at 150 MHz.

They depend on each other: a new system clock moves the other three. So one module should own
them, with one command to read and set them: `clocks`.

## 2. Decisions

| # | Question | Decision |
|---|---|---|
| 1 | What can be set | `sys`, `sd`, `psram`, `wifi`. The rest are shown only (§4) |
| 2 | Which system clocks | A fixed list, 150, 200 and 218 MHz, on the Plus 2 W; 150 only on the Pico 2 W until it is tested. The voltage stays at 1.10 V and can't be set |
| 3 | When a new system clock takes effect | At the next boot, not while running (§6) |
| 4 | If the board fails at a new system clock | It goes back to 150 MHz by itself, until the clock is set again (§7) |
| 5 | Is the SD clock saved | Yes. Over 25 MHz it is allowed with a warning; an error that had to be retried puts the card back to 25 MHz until the next boot or `clocks sd` |
| 6 | `sd speed` | Removed: `clocks sd` replaces it. `sd` still shows the card's clock |

## 3. What was measured

| | 150 MHz | 200 MHz | 218 MHz |
|---|---|---|---|
| PSRAM | 75 MHz | 100 MHz | 109 MHz, its limit at 3.3 V |
| Flash (the boot ROM's divider, 3; since 2026-12-29 the Plus 2 W has 2, §10) | 50 MHz | 66.7 MHz | 72.7 MHz |
| Wi-Fi bus, divider | 37.5 MHz, 2 | 33.3 MHz, 3 | 36.3 MHz, 3 |
| SD card, asked for 25 MHz | 25 MHz | 25 MHz | 21.8 MHz |
| PSRAM pattern, 3 runs of 7 MB | ok | ok | ok |
| Smoke | not run | 116 of 116 | 116 of 116 (SD at 36.3 MHz) |

At 218 MHz with the SD card at 36.3 MHz: 167 MB of card traffic with no error or retry, and 15 of
15 data checks matched (one card, 8 GB). No run was longer than about 12 minutes: a soak is owed
before a faster system clock is offered in a release (docs/testing.md, "Soaks").

## 4. The command

```
clocks                      every clock: asked for, set, measured, limit
clocks <name> <MHz>         set one and save it (root)
clocks <name> default       back to the default (root)
clocks default              all of them (root)
```

An example, at 218 MHz (the values illustrate the layout):

```
clock   asked    actual      limit    from
sys     218      218.0 MHz   150      crystal, PLL
psram   default  109.0 MHz   109      sys / 2
flash   -        109.0 MHz   133      sys / 2
sd      37       36.3 MHz    25       peri / 6     over the SD standard's limit
wifi    default  36.3 MHz    50       sys / 6
peri    -        218.0 MHz            sys
usb     -        48.0 MHz    fixed    USB PLL
adc     -        48.0 MHz    fixed    USB PLL
ref     -        12.0 MHz    fixed    crystal
```

`sys`, `peri`, `usb` and `adc` are measured with the frequency counter, as the `clocks` health
check does; the others are worked out from the divider in the hardware.

- `sd`, `psram` and `wifi` take the most MHz wanted. The divider is the smallest that doesn't pass
  it, and the answer says what it came to: "sd: 36.3 MHz (asked for 37)".
- `psram` over 109 and `wifi` over 50 are refused: those are limits of parts every board has,
  and a wrong value loses memory or the network. Lower values are for testing.
- Shown only: `usb` and `adc` must be 48 MHz; `ref` is the crystal; `peri` follows `sys`; `flash`
  is set at boot and again after every flash write (§10), and has margin at 218 MHz. `hstx` isn't
  used.

## 5. Defaults

| Clock | Default |
|---|---|
| `sys` | 150 MHz |
| `psram` | at most 109 MHz (was 133: no change at 150 MHz, where both give 75) |
| `wifi` | at most 40 MHz: divider 2 at 150 MHz, 3 at 200 and 218 |
| `sd` | at most 25 MHz |

A board that sets nothing runs exactly as today.

## 6. Where it happens

A new module, `core/clocks.c` (the arithmetic, tested on the host) and `core/clocks_board.c` (the
hardware):

1. **Boot** starts at 150 MHz, as now: the settings aren't readable yet.
2. **Right after `settings_init()`**, `clocks_boot()` switches: the system PLL and `clk_peri`, then
   the UART console's baud rate, then the PSRAM's timing. This is before the glitch detector is
   armed, which could take the switch for an attack, and before Wi-Fi and the card start. The PSRAM
   is slowed first, to a timing that holds at every clock on the way; it already holds the heap
   pool. The RTC's I2C bus, set up earlier, gets its 100 kHz again, and the TRNG the same time
   between two samples as at 150 MHz, where its entropy was measured. Then the `clocks`, `psram` and
   `trng` checks run again: one that fails ends the trial there.
3. **Wi-Fi's divider** is given to the driver before it starts (`CYW43_PIO_CLOCK_DIV_DYNAMIC`).
4. **`clocks sd`** acts at once, by mounting the card again. The way back to 25 MHz is in `sdcard.c`,
   around the driver's calls: a read or write over 25 MHz that failed or was retried, on a card that
   still answers, changes the SPI divider before the next one; a card that answered at 400 kHz and
   didn't start at the clock asked for is started once more at 25. `sys`, `psram` and
   `wifi` are saved and wait for a reboot, and the command says so.

Not switching `sys` while running is what keeps this small: otherwise the card, Wi-Fi, core 1 and
the glitch detector would all have to stop and start around it.

## 7. Going back by itself

A board that can't run at its saved clock must not need a cable to recover. No register can carry
that alone: the `powman` scratch registers survive a watchdog or glitch detector reset, but not a
brownout, the reset button or a power cycle (RP2350 datasheet, table 560), and a clock that browns
the supply out would then fail for ever. So the setting itself says how far it has been proven, in
flash:

| State saved with `sys` | At boot |
|---|---|
| `new`: just set | save `tried`, then switch: this run is the trial |
| `tried`: a trial began and never passed | stay at 150 MHz, and say so |
| `good`: a trial passed | switch |

- **A trial passes** after 180 s up, the glitch detector's own measure of a stable run, if the Wi-Fi
  chip has started by then: `good` is saved. Any reset before that, whatever its cause, leaves `tried`.
- **If the chip hasn't started** after 180 s at any clock but 150 MHz, in a trial or on a `good` one,
  after the retries `net/wifi.c` makes, `tried` is saved and the board resets, and so comes back at 150 MHz: it would otherwise run on with no
  way in but the console. A network that can't be joined isn't counted, as that is seldom the clock.
- **`reboot` or `poweroff` during a trial** saves `new` again: asked for, so not a failure. After a
  plain `poweroff` the board may run on; that run is no longer judged, and the next boot is the trial.
- **`tried` stays**, across reboots and power cycles, until `clocks sys` is given again. `clocks`
  ("218 MHz failed"), the `clocks` check of `health` (WARN) and the log show it. The first boot after
  the failure also logs why, from the marker below.
- **A `good` clock that starts to fail** (a hotter room, a weaker supply): a marker in `powman`
  scratch register 6, written before the switch and cleared after 180 s, or by `reboot` or `poweroff`. A boot that
  finds it after a watchdog, fault or glitch detector reset stays at 150 MHz, saves `tried`, and logs
  why. A reset by the debugger or the USB loader doesn't count. A brownout isn't caught here.

That is two flash writes for each change of `sys`, and none at an ordinary boot. Register 6 is the
SDK's `pico_low_power`'s, which SOS doesn't link.

What this can't catch: a clock that is only slightly too fast, which corrupts data without a
reset. The fixed list, tested in advance, is the guard against that.

## 8. The record

Tag 39 is `sd`, 40 to 42 are `sys`, `psram` and `wifi` (38 is retired):

| Field | Stored as | Bytes |
|---|---|---|
| `sys` | u8: its place in the list, and its state (§7) | 5 |
| `psram`, `wifi` | u8 each: whole MHz, 0 for the default | 10 |
| `sd` | u16: tenths of a MHz, 0 for the default | 6 |

The longest record was 3,999 of 4,032 bytes before these, and is 4,020 with them. 12 stay
free. The next setting after this needs room made first, most simply from the 1,024
bytes kept for unknown fields. No schema bump: older firmware carries the fields, as it did for
groups.

## 9. Steps

1. **`clocks`, reading only**, and the module with its arithmetic. No clock changes.
2. **`sd`**: `clocks sd`, saved, with the way back to 25 MHz. `sd speed` goes, and with it its uses in
   `tools/board/card-bench.py`, the man pages, the health texts and the tests.
3. **`sys`, `psram`, `wifi`**: the switch at boot and the way back, tested on dev-3 by making a trial
   boot fail on purpose. Then the soak.

## 10. The flash's clock and read mode

The boot ROM leaves the flash at the system clock over 3, with a command byte (8 clocks) before each read
that doesn't follow the last. **A Plus 2 W image sets up its own mode at boot:** the system clock over 2, and no
command byte ("continuous read"). At 218 MHz that is 109 MHz, of the chip's 133. The Pico 2 W keeps the boot ROM's.

- **The code** is `config/flash/boot2_plus2w.S`: the SDK's `boot2_w25q080.S` with two changes, a longer rest between
  reads and a more careful write of the chip's status register. `PICO_EMBED_XIP_SETUP` makes it run at start.
- **The chip rests between two reads** for half a clock of its bus and two system clocks, 13.8 ns at 218 MHz. It
  needs 10 (tSHSL1, Winbond W25Q128JV-DTR data sheet, revision C). The SDK's own setup gives it 4.6 there.
- **At boot** the start-up code runs it from RAM, before `main()` and before the clocks are set. The divider is the same at
  every system clock on the list, so the switch (§6) doesn't touch it.
- **After every flash write** the SDK runs it again, from its copy in RAM (`boot2_copyout`, filled
  before `memguard_boot()` protects it). The flash commands of the ROM work in the plain mode, which `flash_exit_xip()` goes
  back to first. Confirming an update (ota.md §7) puts the registers back as well.
- **A reset** needs nothing: the boot ROM takes the flash out of the mode before it reads.

**Measured on 2026-12-29** (dev-4, one board, at room temperature; 218 MHz; main at 77d326623 with and
without it, each in three link orders, the mean of the three medians):

| | Boot ROM's mode | This one |
|---|---|---|
| Random read of 4 bytes, cached, the loop's own 130 ns included | 674 ns | 412 ns |
| The same from PSRAM | 438 ns | 434 ns |
| 1 MB in order | 29.6 MB/s | 41.7 MB/s |
| `ls -l` of 1,000 files | 1.17 s | 0.85 s |
| `ls` of them | 0.86 s | 0.68 s |
| Lua, a string script | 1.19 s | 0.94 s |
| Lua, a table script | 0.70 s | 0.55 s |
| Lua, a float loop | 0.69 s | 0.61 s |
| `sha256sum` of 2 MB | 1.61 s | 1.43 s |

It was faster in every order. 2 MB of the image, read past the cache 48 times in each of the images,
was the same every time. Times from before and after this can't be compared.

**How much room the receive delay has** (`RXDELAY`, in half system clocks): 200,000 random reads with each value.
0 to 3 read right at 150 MHz, 1 to 4 at 218. It is 2, which has a step on both sides at both.

**With updates,** on the same board: `update install` from an image in the boot ROM's mode to one in this and
between two in this, `update back` to the first, and one that never joined Wi-Fi and was given up. The mode, the reads,
the settings and the card were right after each. Not tested: a start from power off, a hot or cold board, a second one.

**To turn it off,** build with `-DSOS_FAST_FLASH=OFF`. `clocks` shows which one runs: `sys / 2` or `sys / 3`.
