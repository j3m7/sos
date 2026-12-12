# lib/sdcard: SOS's copy of the SD card library's driver

The SPI driver of carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico, at the commit `UPSTREAM` names, with
only the files SOS builds or includes (docs/design/sd-vendor.md §2). Paths below this directory
are upstream's below its `src/`. Licence: the library's `LICENSE` (Apache-2.0); `SdioCard.h` is
MIT (from SdFat), `sd_card_spi.c` says it borrows from Mbed's `SDBlockDevice` (Apache-2.0), and
`src/crc.c` that it is partially derived from crcany (zlib license).

Left out: the SDIO driver and its PIO program, `crash.c`, `FatFsSd.cpp` and the C++ wrappers,
`ff_stdio.c` and `file_stream.c` (nothing in the image used them), and the `SdFat`,
`ZuluSCSI-firmware`, `mbed-os`, `examples` and `documents` trees. FatFs is in `lib/fatfs`.

To update from upstream, see docs/design/sd-vendor.md §4.

## Changes

Each change is marked in the code with `Changed by SOS` and this file's name.

### `sd_driver/SPI/sd_card_spi.c`: a failed multi-block write resumes where the card stopped

The same change as upstream PR #118 (issue #117), which upstream hasn't merged. Remove this entry
when a release has it.

When a block of a multi-block write (CMD25) fails, `send_all_blocks()` stops the transfer and
asks the card how many blocks it kept (ACMD22), and `sd_write_blocks()` retries the rest.
Upstream sets the count left from the card's answer but leaves the buffer and the block address
where the driver stopped. With the change, the retry goes on from where the card stopped: blocks
the card kept beyond those the driver saw accepted are skipped, buffer and address moving on with
them. An answer below what the driver saw accepted, or past the end of the request, ends the
retries and the write fails. `tests/test_sd_write_retry.c` runs the changed functions against a
card model.

The file's debug lines print `__LINE__` (compiled in for the `sd-bus` health counter,
CMakeLists.txt), so a change that adds or removes lines changes the image's code.
