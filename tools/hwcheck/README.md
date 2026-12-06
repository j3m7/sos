# hwcheck: a hardware check for the Pimoroni Pico Plus 2 W

A small Pico SDK program, outside SOS's build, that checks a Pimoroni Pico Plus 2 W (RP2350B,
16 MB flash, 8 MB PSRAM, RM2 Wi-Fi) before SOS runs on it. It was written for dev-3 (#1051). It
reports over USB serial, one line per check, then a `RESULT:` line. It is built twice:

- **`hwcheck`** loads into RAM only, so its flash test erases and writes every byte of the
  flash, and **leaves all of it erased**: whatever the board held is gone, and the board starts
  in BOOTSEL at its next power-up.
- **`hwcheck_park`** is the same checks as an image in flash, the board's resting firmware until
  SOS runs on it. A board with an empty flash sits in BOOTSEL after every power cycle, and a
  second BOOTSEL device on the bus made other boards' loads hang (2026-12-05); a parked board
  starts hwcheck_park instead. Its passes write nothing to the flash unless one asks for the
  flash write test (`f`), and that test covers 1 MB to 16 MB only: the image, in the first MB,
  stays (checked by a hash before and after). Its banner says all this.

Nothing here writes OTP: the chip's unique id is read, never set.

## What it checks

| Part | Checks |
|---|---|
| chip | package (QFN80 = RP2350B), revision (A4 expected), unique id, clocks |
| PSRAM | the SDK's setup step by step, with the raw ID bytes; the size by aliasing; walking ones and zeros; every word holding its own address (written uncached, read cached); a pseudo-random fill of all 8 MB (written cached, read uncached and cached); byte and halfword writes; MB/s |
| flash | JEDEC id and SFDP size; erase all 16 MB and check it; a marker at every 1 MB, read back at its own place (a smaller part that aliases fails here); program all 16 MB with an address-dependent pattern, read back through the uncached and the cached XIP windows and by direct SPI reads; erase it all again; KB/s and MB/s |
| Wi-Fi | the RM2 starts; a scan finds access points (counts, strongest signal and channels only: the output names no network, since it is posted in an issue) |

The park image also drives the board's LED (on the RM2, so through its driver): **a slow blink
(1 Hz) while it waits for a request, a fast blink (4 Hz) while a pass runs, on after a FAIL**
until the next request. It holds the driver off around every flash command, so the LED pauses
for a moment during the flash checks. The RAM-only image leaves the LED off.

Each pass uses new patterns, so data left from an earlier pass can't pass for this one. The
setup of the PSRAM follows the SDK's published sequence (pico-sdk 2.3.1,
`src/rp2_common/hardware_psram/psram.c`: `psram_detect_size()`, `psram_configure_params()`,
`psram_reinitialize()`); `hwcheck_psram.c` says how.

The flash rates are in the boot ROM's plain serial read mode, not the fast mode a normal flash
boot sets up, so read them as a check that the flash answers, not as its speed.

## Build

You need the Pico SDK (2.3.1 or later) and picotool. From the top of the SOS checkout:

```
tools/build-dir.sh build-hwcheck
cmake -S tools/hwcheck -B build-hwcheck -G Ninja -DPICO_SDK_PATH=<the SDK>
cmake --build build-hwcheck
```

Expect `build-hwcheck/hwcheck.elf` and `build-hwcheck/hwcheck_park.bin`, with no warnings.
`picotool info build-hwcheck/hwcheck.elf` says `binary start: 0x20000000` (RAM);
`picotool info -a build-hwcheck/hwcheck_park.bin` says `binary start: 0x10000000` (flash), with
the hash and the signature `verified`. The park image is signed with the published dev key
(`keys/dev-INSECURE-1.pem`; `-DHWCHECK_SIGN_KEY=` for another), because `tools/flash.sh` takes
only images signed with a key the board accepts.

## Run

Name the board by its serial number in every command. **Only one board may be in BOOTSEL on the
USB bus while you load or flash.**

1. Plug the board in. Its flash is empty or erased, so it comes up in BOOTSEL. Check that it is
   the board you mean and the only one in BOOTSEL:

   ```
   picotool info --ser <serial>
   lsusb | grep 2e8a:000f
   ```

   Expect the board's details from the first, and exactly one line from the second. If there
   are two, stop: wait until the other board has left BOOTSEL.

2. Load hwcheck into RAM and start it, straight away:

   ```
   picotool load -x --ser <serial> build-hwcheck/hwcheck.elf
   ```

   Expect `Loading into RAM` and the board leaving BOOTSEL: it appears as a USB serial port,
   `/dev/serial/by-id/usb-Raspberry_Pi_Pico_<serial>-if00`. If picotool refuses a RAM image,
   copy `build-hwcheck/hwcheck.uf2` to the board's `RP2350` drive instead.

3. Run it and keep the output:

   ```
   tools/hwcheck/run.py --serial <serial> --log hwcheck.log
   tools/hwcheck/run.py --serial <serial> --passes 10 --log hwcheck.log
   ```

   The banner says `RAM-ONLY IMAGE`. One pass takes a few minutes, most of it the flash erase
   and program. Expect lines starting `PASS` and `info:`, then `RESULT: PASS (pass 1: ...
   checks, 0 failed, ...)`; with several passes, a `SUMMARY:` line at the end. run.py exits 0 on
   PASS, 1 on FAIL, 2 if the board stopped answering for 10 minutes. Any terminal works too:
   Enter runs one pass, a number and Enter runs that many.

   Any `FAIL` line: stop, keep the log and the board as it is (don't unplug it), and report the
   lines on the issue. The `info:` line after a FAIL gives the first address that differed.

4. Park the board, straight after the run: put hwcheck_park in its flash, through the flash guard.

   ```
   lsusb | grep 2e8a:000f
   SOS_FLASH_SERIAL=<serial> tools/flash.sh build-hwcheck/hwcheck_park.bin
   ```

   The first must print nothing: the flash reboots the board into BOOTSEL for a moment, so no
   other board may be there. Expect `flash guard: signature verified`, then the load, then the
   board restarting. If the load hangs, don't retry: tell the others first.

5. Check the park image runs:

   ```
   tools/hwcheck/run.py --serial <serial> --log hwcheck.log
   ```

   Expect the banner `PARK IMAGE, in flash`, a pass with `info: flash write test not run`, and
   `RESULT: PASS`. The LED blinks slowly while it waits, fast during the pass. From then on the board starts hwcheck_park at every power-up and may stay
   plugged in. `run.py --flash` runs its flash write test (1 MB to 16 MB, the image kept). Run
   `--flash` only on a board whose RAM-only pass (step 3) found all 16 MB with no aliasing: on a
   smaller part that wraps, that test's erases and markers would land on the first MB and
   destroy the park image, leaving the board in BOOTSEL.

To run the full 16 MB test again later, go back to step 2 with the board in BOOTSEL
(`picotool reboot -u -f --ser <serial>`, one BOOTSEL device on the bus), and park it again after.
