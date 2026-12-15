# lib/sdcard: SOS's copy of the SD card library's driver

The SPI driver of carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico, at the commit `UPSTREAM` names, with
only the files SOS builds or includes (docs/design/sd-vendor.md §2). Paths below this directory
are upstream's below its `src/`. Licence: the library's `LICENSE` (Apache-2.0); `sd_card_spi.c`
says it borrows from Mbed's `SDBlockDevice` (Apache-2.0), and `src/crc.c` that it is partially
derived from crcany (zlib license).

Left out: the SDIO driver and its PIO program, its headers and `dma_interrupts.c` (cut in
phase 3, below), `crash.c`, `FatFsSd.cpp` and the C++ wrappers,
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

### `sd_driver/SPI/sd_card_spi.c`: a multi-block read never takes in the card's last sector

On dev-3's card (SDU1), a multi-block read (CMD18) that ends at the last sector gets all its
data, but the card's read-ahead runs past the end and its stop (CMD12) answers "parameter
error" (R1 0x40). `sd_read_blocks()` takes that as a failed read and retries it, and from then
on the card answers reads near its end without sending data (2 s timeouts each) until it is
started again (#1293, traced byte by byte on dev-3). `sd_read_blocks()` now reads such a request
as two: the sectors before the last as one, then the last alone, so the read-ahead never passes
the end. `tests/test_sd_read_end.c` runs the changed function against a card that behaves so.
Upstream has the same path; remove this entry when a release avoids it.

### `sd_driver/SPI/sd_card_spi.c`: the card's last sector can be written

`sd_write_blocks()` refused a write whose end reached the card's size (`end_address >=
sectors`), so the last sector could never be written: `sd probe` found it on dev-3, the driver
answering `SD_BLOCK_DEVICE_ERROR_PARAMETER` (4) without asking the card. The check is now `>`, as
`in_sd_read_blocks()`'s is. `tests/test_sd_write_retry.c` (`the_last_sector_is_written`) writes
the last sector alone and at the end of a run. Upstream has the same line; remove this entry when
a release fixes it.

### SPI only: the SDIO paths are cut

Phase 3 of docs/design/sd-vendor.md (#1192). SOS's slot is on SPI (`src/files/sdcard.c`) and the
SDIO driver was never built; these are the pieces of it the SPI build still compiled or
included. Keep this entry for as long as the copy is SPI only: an update from upstream brings
them back and must cut them again.

- **`sd_driver/sd_card.h`:** `SD_IF_SDIO`, the `sd_sdio_if_t` configuration, the `sdio_if_p`
  member (`spi_if_p` is no longer in a union) and `sd_allocation_unit()`'s declaration are cut,
  with the includes of `SDIO/rp2040_sdio.h` and `hardware/pio.h`. It now declares `sd_card_t`
  ahead itself, before including `SPI/sd_card_spi.h`, which had that from `rp2040_sdio.h`.
- **`sd_driver/sd_card.c`:** the `SD_IF_SDIO` case in `sd_init_driver()`, `sd_allocation_unit()`
  (it returned `false` for an SPI card, which can't read the full SD Status; nothing called it)
  and the include of `SDIO/SdioCard.h` are cut.
- **`sd_driver/sd_timeouts.c`, `include/sd_timeouts.h`:** the seven SDIO timeouts are cut.
- **Deleted:** `sd_driver/SDIO/SdioCard.h`, `sd_driver/SDIO/rp2040_sdio.h`, and
  `sd_driver/dma_interrupts.c` and `.h`, whose handler served only SDIO cards and whose
  `dma_irq_add_handler()` only the SDIO driver called.

`src/files/sd_stubs.c` loses the two SDIO names it supplied (`sd_sdio_ctor()`,
`rp2040_sdio_get_sd_status()`). Upstream's C23 fix (`3702c66`) was to three prototypes in
`SdioCard.h`, so it has nothing left to fix here.

### `sd_card_t` holds no FATFS

Phase 2 of docs/design/ext4.md (#1198, decision Q3 (a)): the FatFs volume belongs to SOS's FatFs
backend (`src/fs/fs_fat_vol.c`, its own static `FATFS`), not to the card. `sd_driver/sd_card.h`
loses `sd_card_t`'s `FATFS fatfs` member, which only `src/files/sdcard.c` used: nothing in the
library reads it. Keep this entry while the member is cut: an update from upstream brings it
back.
