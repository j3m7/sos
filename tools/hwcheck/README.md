# hwcheck: a hardware check for the Pimoroni Pico Plus 2 W

A small Pico SDK program, outside SOS's build, that checks a Pimoroni Pico Plus 2 W (RP2350B,
16 MB flash, 8 MB PSRAM, RM2 Wi-Fi) before SOS runs on it. It was written for dev-3 (#1051). It
loads into RAM only, so its flash test can erase and write every byte of the flash. It reports
over USB serial, one line per check, then a `RESULT:` line.

**It erases the whole flash.** Whatever the board held is gone, and the flash is left erased,
so the board starts in BOOTSEL until something is loaded again. Nothing here writes OTP: the
chip's unique id is read, never set.

## What it checks

| Part | Checks |
|---|---|
| chip | package (QFN80 = RP2350B), revision (A4 expected), unique id, clocks |
| PSRAM | the SDK's setup step by step, with the raw ID bytes; the size by aliasing; walking ones and zeros; every word holding its own address (written uncached, read cached); a pseudo-random fill of all 8 MB (written cached, read uncached and cached); byte and halfword writes; MB/s |
| flash | JEDEC id and SFDP size; erase all 16 MB and check it; a marker at every 1 MB, read back at its own place (a smaller part that aliases fails here); program all 16 MB with an address-dependent pattern, read back through the uncached and the cached XIP windows and by direct SPI reads; erase it all again; KB/s and MB/s |
| Wi-Fi | the RM2 starts; a scan finds access points (counts, strongest signal and channels only: the output names no network, since it is posted in an issue) |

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

Expect `build-hwcheck/hwcheck.elf`, with no warnings. `picotool info build-hwcheck/hwcheck.elf`
says `binary start: 0x20000000`: the image is in RAM.

## Run

Name the board by its serial number in every command. **Only one board may be in BOOTSEL on the
USB bus while you load:** two at once made loads hang (2026-12-05).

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

   One pass takes a few minutes, most of it the flash erase and program. Expect lines starting
   `PASS` and `info:`, then `RESULT: PASS (pass 1: ... checks, 0 failed, ...)`; with several
   passes, a `SUMMARY:` line at the end. run.py exits 0 on PASS, 1 on FAIL, 2 if the board
   stopped answering for 10 minutes. Any terminal works too: Enter runs one pass, a number and
   Enter runs that many.

4. Any `FAIL` line: stop, keep the log and the board as it is, and report the lines on the
   issue. The `info:` line after a FAIL gives the first address that differed.

hwcheck keeps running from RAM, waiting for the next request, until the board loses power.
While it runs, the board is a serial port, not a BOOTSEL device, so it doesn't block other
boards' loads. Unplugging it ends it; the board then comes back in BOOTSEL.
