# lib/sdcard: SOS's copy of the SD card library's driver

The SPI driver of carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico, at the commit `UPSTREAM` names, with
only the files SOS builds or includes (docs/design/sd-vendor.md §2). Paths below this directory
are upstream's below its `src/`. Licence: the library's `LICENSE` (Apache-2.0); `sd_card_spi.c`
says it borrows from Mbed's `SDBlockDevice` (Apache-2.0), and `src/crc.c` that it is partially
derived from crcany (zlib license).

Left out: the SDIO driver and its PIO program, its headers and `dma_interrupts.c` (cut in
phase 3, below), `crash.c`, `FatFsSd.cpp` and the C++ wrappers,
`ff_stdio.c` and `file_stream.c` (nothing in the image used them), FatFs (`ff15`) and its glue
(`glue.c`, `f_util.c`, `my_rtc.c`, deleted with FatFs, below), and the `SdFat`,
`ZuluSCSI-firmware`, `mbed-os`, `examples` and `documents` trees.

To update from upstream, see docs/design/sd-vendor.md §4.

## Changes

Each change is marked in the code with `Changed by SOS` and this file's name.

### `sd_driver/SPI/sd_card_spi.c`: erase (`sd trim`)

Added, SOS's own (upstream has no erase): `sd_card_t` gains `erase_info()` and `erase()`, set in
`sd_spi_ctor()` with the other methods, and `include/sd_erase.h` the `sd_erase_info_t` they fill
(and `SD_ERASE_FALLBACK_MS`, 30 s). They are used by `sd trim` (docs/design/ext4.md §5.8).

- **`erase_info()`** reads the CSD's command classes (class 5 is erase) and the SD Status
  (ACMD13, 64 bytes): AU_SIZE (bits 431:428, in sectors by the specification's table),
  ERASE_SIZE (423:408), ERASE_TIMEOUT (407:402) and ERASE_OFFSET (401:400): the AU and the
  timing, and DISCARD_SUPPORT (bit 313) and FULE_SUPPORT (bit 312), what the card advertises
  (the bit positions are from the SD 5.x specification as remembered, not yet checked against a
  card; they are only reported, by `sd trim` and `sd info`). A card without class 5 has no erase; a card whose status can't be read has the
  class but no figures.
- **`erase()`** takes a kind (`sd_erase_kind_t` in `sd_erase.h`: `SD_ERASE_PLAIN` 0,
  `SD_ERASE_DISCARD` 1, `SD_ERASE_FULE` 2: CMD38's argument). The SPI driver does PLAIN only: the
  SD Physical Layer Specification v6.00 (4.3.5.2) says DISCARD is "not supported through SPI
  interface", so a card may do nothing with it. The other kinds are refused with
  `SD_BLOCK_DEVICE_ERROR_NOT_ON_SPI` before anything is sent (not a command, not a byte clocked),
  a place for an SD-mode (4-bit) driver's erase to land. The call sends CMD32 (first sector),
  CMD33 (last) and CMD38, then waits for the busy line and asks CMD13. The card must be SDHC or SDXC (block addresses):
  the driver never inits an SDSC card, and the call refuses one. An open multi-block write is
  stopped first.
- **A card still busy after its time** isn't given up on at once: the wait goes on up to
  `SD_ERASE_BUSY_LIMIT_MS` (10 minutes), the hook feeding the heartbeat. A card that comes ready
  then returns `SD_BLOCK_DEVICE_ERROR_ERASE_LATE` (added to `sd_card_constants.h`: it finished,
  and the caller stops erasing); one that doesn't, `SD_BLOCK_DEVICE_ERROR_ERASE_BUSY`. After
  that the caller must send the card nothing and never CMD0, which would reset a pending erase:
  `src/files/sdcard.c` marks the card not initialized and refuses to initialize it until the
  board has started again or card detect saw it taken out. The user is told to switch the board off:
  a reset alone leaves the card its power.
- **The wait** is the card's own figures, twice over, plus a second (ERASE_OFFSET + the units of
  ERASE_SIZE AUs to cover the range, times ERASE_TIMEOUT), at least 3 s and at most 120 s;
  `SD_ERASE_FALLBACK_MS` when the status gave none. `sd_cmd()`'s own 2 s wait for the busy line
  is too short for CMD38 and is left as it is: `erase_wait()` polls the line itself.
- **`sd_erase_busy_hook()`**, a weak function called about every 100 ms while waiting, which
  `src/files/sdcard.c` overrides to feed core 1's heartbeat (or core 0's watchdog).

`tests/test_sd_erase.c` runs the new functions against a card model, cut out of this file by
`tests/CMakeLists.txt` as for the other tests here. The erase's range checks, wait and the
card that stays busy are tested there; no real card's behaviour is: what an erased block reads as is the
card's choice.

The file's debug lines print `__LINE__`, so the insertion moves them (the `sd-bus` counter,
CMakeLists.txt).

### `sd_driver/SPI/sd_card_spi.c`: a vendor read with CMD56 (`sd health`)

Added, SOS's own: `sd_card_t` gains `read_vendor()`, set in `sd_spi_ctor()` with the other
methods. It sends CMD56 (GEN_CMD) with the caller's argument and reads the 512-byte block the
card answers with, as a single-block read does: R1, the start token, the data and its CRC16
(when the driver checks them), through `sd_cmd()` and `read_bytes()`. `*r1` gives the card's R1
(0xFF when it gave none). CMD56's bit 0 is its direction: 1 reads, 0 writes a block to the
card, where a vendor command may change it. Only reads are sent: an argument with bit 0 clear is
refused with `SD_BLOCK_DEVICE_ERROR_REFUSED` (added to `sd_card_constants.h`: refused before
anything was sent) before anything is sent (no command, no bus taken), as is a card that isn't
initialized; every other error, `_PARAMETER` too, is the card's, after something was sent. A card without the command answers illegal command
(`_UNSUPPORTED`) or nothing (`_NO_RESPONSE`) and is left as it was; when the answer was taken
and the data didn't come whole (no start token, a bad CRC) the call ends the data phase
(`sd_vendor_recover()`, #1489): CMD12, as a failed read's retry does; a card that still holds DO
after it is taken off the bus (CS high, 80 clocks, selected again); one that still does is
reset with CMD0 and marked not initialized, so that the next mount runs the init (which returns
early for a card the driver thinks is up). It sends nothing more, in no loop, and takes no
memory (core 1). An open multi-block write is stopped first.

`read_vendor()` takes a last argument, `sd_vendor_unstick_t *unstick` (in `sd_card_constants.h`),
NULL by default and given only by `sd health --unstick` (#1489). After a CMD56 that answered and
sent no start token, the call then sends the card one block of 0x00 with a CRC16 that is the
correct one XOR 0xFFFF (`sd_vendor_unstick()`: a card that may be waiting for the data of a
write rejects it, data response 0x0B), waits for its busy (bounded by `sd_command`), asks CMD13,
ends the data phase as above and sends CMD0 (up to 3 times, until idle); `*unstick` records the
raw data response, the R2 and CMD0's R1. A card that takes the block (0x05) has written it.
Unless `crc_on` is set and the card accepted CMD59 at its init (`crc_card_on`, cleared by every
CMD0 of the init) the call is refused (`_REFUSED`, `refused_no_crc`) before anything is sent,
since the wrong CRC would not be noticed. Not for a bad CRC, illegal command or no answer.
A driver for another bus (SD mode, #1471) sets its own `read_vendor()`; one that has none leaves
it NULL, and `sdcard_hold_vendor_read()` (`src/files/sdcard.c`) refuses then, nothing sent. That
call (its logic is `src/files/vendor_read.c`, host-tested) also checks, after a failure that
was sent, that the card reads sector 0, through the library's own read so that it isn't counted
as a failure; it never starts the card again (not for core 1): the hold's end leaves the card to
be initialized afresh at the next mount.
`tests/test_sd_vendor.c` runs the function against a card model, cut out of this file as for
the erase: the refusal (`_REFUSED`) of bit 0 clear, a good block, illegal command, no answer, no data, a bad
CRC, and the card working after each, and a card that holds DO after CMD12 (freed by the clocks,
by CMD0, or by nothing). The file's debug lines print `__LINE__`, so the insertion
moves them (the `sd-bus` counter, CMakeLists.txt).

`in_sd_go_idle_state()` (the CMD0 retries of every start of the card) gains one line: after a
CMD0 that got an answer other than idle (not "no response": the card is there, busy or in a
transfer) it waits up to 100 ms for DO to be released before the next try, where the ten tries
took about 10-20 ms in all (#1489). A card that holds DO low (or a socket whose MISO is pulled
low) took up to 0.9 s to give up with this (about 1.2 s with #1118's change, below).

### `sd_driver/SPI/sd_card_spi.c`, `my_spi.c`, `sd_card.h`: a block abandoned part way (#1118)

When a block's DMA doesn't complete, `spi_transfer_wait_complete()` stops it and `send_block()`
returned at once, with the card still inside the block: after the start token it takes the next
514 bytes as the data and its CRC16, whatever they are. The stop token and the commands that
followed went into the block, or came to a card still inside the write, which passes commands
over. The write failed with "no response" (128), and so did everything after it; the CMD0 of a
board reset was no better off, since the card keeps its power. Now:

- **The block is brought to its end.** `finish_abandoned_block()` logs it, and sends 522 bytes of
  0xFF one at a time, without the DMA. The CRC the card then has is wrong, so it refuses the block.
  The error line is counted with the refused blocks (`src/core/countcheck_names.h`), so `sd` and
  the `sd-bus` check show it. `my_spi.c` first empties what the stopped DMA left in the SPI
  (its FIFOs and the overrun flag), and keeps what it found in `spi_t.failed`, which the error line
  shows: the DMA still running or not, the address it read, the bytes left to send and to receive,
  both channels' CTRL registers, the SPI's status and raw interrupts. Nothing to send, some to
  receive and bit 0 of the last (overrun) is a receive FIFO that wasn't emptied in time.
- **The write is stopped so that the card answers.** `stop_failed_wr_tran()`, after any failed
  block of a CMD25: the Stop Tran token as before and, if CMD13 then gets no answer, CMD12, which
  the specification asks for after an error. A card that stays busy, or answers neither, ends the
  write with "no response" instead of more retries.
- **What goes wrong in a write has one time limit.** From a failed block until a block has got
  through again, every wait of `sd_write_blocks()` ends at the limit, those of the retries, ACMD22
  and CMD13 too, and no retry begins after it. (Each wait alone is up to 2 s, and together they came
  to 7.9 s; core 0's watchdog is at 8 s.) The allowance is 5 s less the time the call had run when
  it first failed, and 1 s at least. All the recoveries of a call share it, and the 2 s in which a
  later block was found stuck count too; nothing refills it. So:
  - the recoveries of a call whose first block fails end within 5 s of its start;
  - a block that then sticks after a recovery is found 2 s later: 7 s, the longest for a card that is
    otherwise quick;
  - a single block sent after an open write that took 3.9 s to stop: 6.9 s.

  Not limited: the time of blocks that the card takes, under 2 s each, before a failure or after a
  recovery. It comes on top, so a card that is slow with many blocks can make one call as long as
  it could before, past 8 s too. So can a slow stop of an open write with two stuck blocks after
  it (8.9 s).
- **A stop that a busy card can't take is still owed.** A stop token sent to a busy card is lost,
  and the card would stay inside the write. `stop_wr_tran()` now waits for the card first; if it
  stays busy, the write stays marked as open, at an address no write continues, and the next call
  of any kind sends the stop. Those calls wait 250 ms, not 2 s, and a read gives up then, without
  its CMD12 and its retries.
- **An open write is stopped once, before any try.** `sd_write_blocks()` does it, where the tries
  did: the card says once (CMD13) that it failed to program a block of the earlier write, and a
  retry then found nothing wrong. The call now returns that error and writes nothing.
  `sd_read_blocks()` and `sd_erase_info_get()` stop it once too (`stop_open_write()`), and don't fail
  for it.
- **An error the card reports for a write that was reported as done is kept.** It is in the interface
  state's `lost_write`, and every write and sync fails with it until the card is started again or
  the caller clears it, as SOS does at a mount. A single report wasn't enough: the caller takes it
  for the failure of the write it is making (lwext4 then writes that block again, later), and the
  one that was lost stays unknown. Before, a read closed the write without a word. A card that stays
  busy so long after the stop (about 4 s) that its status can't be read counts as one that failed:
  what it kept is unknown. After a
  refused block, if the status has an error and ACMD22 gives no count, there is no retry either.
- **The retry goes on from the abandoned block.** If the card kept it (one that doesn't check
  CRCs, or the 1 in 65,536 whose CRC fits), ACMD22's count is cut back so that it is written again.
- **A single-block write (CMD24) no longer drops `send_block()`'s result.** It returned what CMD13
  said, and a card that refused a block says nothing about it there, so the write was reported
  as done with the sector unchanged. It is now sent again, up to three tries, and then fails with a
  write error. Only a block that the card refused, or that didn't reach it whole, is sent again: one
  it took and is slow with (over 2 s) is waited for by CMD13, 2 s more, and a status error is
  returned as it is.
- **The start of a card gets one out of a write the board was reset in.** `in_sd_go_idle_state()`,
  when the first CMD0 isn't answered with idle, sends the same 522 bytes and CMD12, and after the
  second the Stop Tran token. This adds about 11 ms to a start with no card in the socket, and up
  to 0.3 s with DO held low (then about 1.2 s in all). Not covered: a reset in the few
  microseconds between a CMD24's answer and its start token, which only a block of data would end.

`tests/test_sd_recover.c` compiles `sd_card_spi.c` and `sd_spi.c` whole and runs them against a
card that sees every byte of the SPI: blocks abandoned at six places, in cards that end a write by
the token, by CMD12 or by both, a board reset inside a write, status errors that are read once,
and cards that stay busy, with the time each call takes. That the card passes over every
other command there, CMD0 too, is the model's assumption (it fits what #1118 saw), not something
measured. `my_spi.c`'s part is not tested on the host.

### `sd_driver/SPI/sd_card_spi.c`, `sd_card_spi.h`: a limit on what a card may keep a caller waiting

Added, SOS's own: `sd_wait_budget(ms)`, `sd_wait_raise(ms)`, `sd_wait_progress()` and
`sd_wait_spent()`. The driver's waits
are 2 s each, with up to three tries, and add up: a card that starts and then sends no data held
core 0 for 12 to 36 s in one mount, past the watchdog's 8 s. While a budget is set, `wait_limit()`
(the limit of #1118's failed writes) also ends `sd_wait_ready()`, `sd_wait_token()` and the ACMD41
loop of the start at what is left of two bounds, both of `ms`: the time since the last
`sd_wait_progress()`, and the sum of the waits that failed (`wait_done()`). The waits of a card that
works cost nothing, however many. With the budget spent, a wait still reads one byte, so every
call ends soon and with its usual error. With no budget set (`sd_wait_budget(0)`), nothing changes.
Only `card_wait_begin()` in `src/files/sdcard.c` sets one (`CARD_WAIT_MS`, 7 s), on core 0: for a
mount, and for the start of a card for a card job or `sd format`; and 1 s for the message at a login
(`sdcard_short_wait_begin()`).
`tests/sd_mount/test_sd_mount.c` mounts failed, slow and good cards through the whole driver.

Without a budget, `sd_wait_turn(ms)` limits the waits that fail in one turn of the caller's loop
(SOS: a pass of the main loop, `CARD_PASS_MS`, 7 s, `sdcard_pass_begin()`). They are over when the
watchdog was last fed `ms` ago (`sd_wait_unfed_hook()`, a weak function: without it, or on core 1
under a card job, nothing is limited). A command that feeds it itself has the whole time again after
each feed. While none has failed since then each wait has its usual 2 s, so the first read that fails keeps its three tries. After one, the last
second is kept for waits as long as the SD specification lets a card that works take: 100 ms for a
read's data (`SD_WAIT_DATA_MS`), 500 ms of busy after a write (`SD_WAIT_BUSY_MS`; SDXC's, SDHC has
250 ms). So the card still serves the rest of the turn if it can. A turn in which no wait failed cuts
none under those times, however late. `sd_wait_turn_failed()` says how long the failed ones took.
`tests/sd_mount/test_sd_badblock.c` runs the log writer over a card with one bad block.

### `sd_driver/SPI/sd_card_spi.c`, `sd_card_constants.h`: a data error token ends the wait

A card that can't read a sector may send a data error token (`0000xxxx`, not 0) in place of the start
token, and no data after it. `sd_wait_token()` passed over it and waited its 2 s out, on each of the
three tries. It now returns at once, with `SD_BLOCK_DEVICE_ERROR_READ` (added); the tries stay three.
The time until the token counts as a failed wait. The debug line is the same one, so it is counted
as before (`timeout`, docs/design/health.md §9.9). Not reported upstream.

### `sd_driver/SPI/sd_card_spi.c`, `sd_card.h`: a read that failed ends with the card idle

Upstream checks a block's CRC16 while the DMA brings the next block, and on a mismatch returned
at once, the DMA still running. The CMD12 sent next got in among the transfer's bytes, so the card
passed over it and went on sending. What came after (the retry, or the next read, write or status
command) was passed over too, and could take the card's data for its answer: a read could return
other sectors as good. Also, `sd_read_blocks()` tried again only if the card answered CMD12 with no
error. A card that isn't sending any more (after a CMD17, or a CMD18 stopped before its last
block's CRC was checked) answers "illegal command", so one bad CRC there failed the read.

- The mismatch is returned once the running transfer has ended.
- `open_read` (`sd_spi_if_state_t`) says that the card may be sending: from CMD17 or CMD18 until the
  block has come, or the stop was taken. CMD12 is sent only then, by `stop_open_read()`. Its
  answer isn't trusted, since it may be a byte of the data: the card must then be quiet for
  10 ms (`SD_QUIET_MS`), and for as long as one block takes, or the stop is sent again, three times in
  all. Only failed reads pay for this. Two cases are left, in which the next read can still take
  the card's data for its own: the stop is lost and the card then pauses for longer than that; and
  the stop that ends a good read is lost, which isn't looked at.
- A read is tried again, three times in all, after a bad CRC or a data error token. After any other
  error it is, as before, only if the card took the stop, so a card that sends nothing has no more 2 s waits.
- A card that takes none of the stops is left marked. `sd_cmd()` then sends it one before anything
  else, waits at most 250 ms (`SD_OWED_STOP_MS`), and sends nothing more if it is still sending. A
  start of the card (CMD0) clears the mark. `sd_spi_test_com()` says of such a card that it is there.
- `read_answer()`, for the data that a command answers with (CSD, CID, SD Status, ACMD22), stops a
  card whose data didn't come in time, and that may still send them. The vendor read has its
  own way (`sd_vendor_recover()`).

`tests/test_sd_recover.c` spoils blocks, tokens, answers and stops in a card that sends until it is
stopped, with a DMA that runs until it is waited for. `sd_block_read_hook()`, weak, is called with
each block read before its CRC is checked: `sd fault spoil`, test builds only. Not reported
upstream; remove this entry when a release has the same.

### `sd_driver/SPI/sd_card_spi.c`: a block cut short on purpose (`sd fault cut`, test builds)

`send_block()` calls `sd_block_cut_hook()` once the block's DMA has started: true makes the wait
for the DMA time out at once, so the transfer is stopped where it is, as one that doesn't complete
is. `sd_block_cut_done()` then says whether the DMA was still running, before the driver does
anything about it. Both are weak functions that only a test build defines (`src/files/sdcard.c`
with `SOS_TEST_COMMANDS`). It is the way to make #1118's failure on a board.

`stop_open_write()` calls `sd_stop_fail_hook()`, weak too, once it has stopped a write (`sd fault
stop`): true makes it a write that the card said it failed.

### `sd_driver/SPI/sd_card_spi.c`: ACMD23 before a multi-block write (`sd bench`)

Upstream never sends ACMD23 (SET_WR_BLK_ERASE_COUNT), which tells the card how many blocks the
next multi-block write will cover so it can prepare them. `sd_card_t` gains `pre_erase_blocks`
(`sd_card.h`): 0, the default, changes nothing; otherwise `in_sd_write_blocks()` sends
`pre_erase_send()` (CMD55, ACMD23 with the count, at most `SD_PRE_ERASE_MAX` = 23 bits) just
before the CMD25 that begins a transfer. A write that continues an open CMD25 sends nothing, and
a single-block write (CMD24) is never preceded by it. A write retried after a failed block begins
a new CMD25 at the rest, and the count is then the hint less the blocks of that write already
got to the card, so it names the blocks still to come. The answer is not checked: it is a hint, and
a card that refuses it (illegal command) still gets the write. Only `sd bench` sets it, to measure
multi-block writes with and without it (docs/design/card-jobs.md); `src/files/sdcard.c` clears it
at every hold's begin and end. `tests/test_sd_erase.c` runs `in_sd_write_blocks()` and the helper
against a card model, cut out of this file as for the erase.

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

### No FatFs: the status bits in a header of the driver's own

docs/design/ext4.md §17, step 6 (#1352): SOS deleted FatFs (`lib/fatfs`), and the driver used
only a few of its names. Keep this entry for as long as SOS builds no FatFs: an update from
upstream brings the includes back.

- **Added: `include/sd_status.h`**, SOS's own file under the library's `LICENSE`: `DSTATUS`
  (`uint8_t`, as FatFs's `BYTE`), `STA_NOINIT` (0x01) and `STA_NODISK` (0x02), the names and
  values of FatFs's `diskio.h`. `STA_PROTECT` isn't there: nothing sets or reads it.
- **`sd_driver/sd_card.h`** includes it in place of `ff.h` and `diskio.h`, and
  `sd_card_state_t`'s `drive_prefix` is always 4 bytes (FatFs's `FF_STR_VOLUME_ID` was 0).
- **`sd_driver/sd_card.c`** includes it in place of `diskio.h`, and keeps only the numeric drive
  prefix (`"0:"`) of `FF_STR_VOLUME_ID` 0: `sd_get_by_drive_prefix()` loses its `VolumeStr`
  search, `sd_set_drive_prefix()` its other two forms.
- **`sd_driver/SPI/sd_card_spi.c`** includes it in place of `diskio.h`, on the same line, so no
  `__LINE__` its debug lines print moves.
- **`include/hw_config.h`** loses `VolumeStr`'s declaration; **`sd_driver/sd_card_constants.h`**'s
  commented-out copy of the bits points at `sd_status.h`.
- **Deleted:** `src/glue.c` (FatFs's `disk_*()` calls on the driver: `src/files/sdcard.c` calls
  the driver itself), `src/f_util.c` and `include/f_util.h` (FatFs helpers nothing called), and
  `src/my_rtc.c` and `include/my_rtc.h`: FatFs's `get_fattime()`, and a `time()` that replaced
  the C library's and read the always-on timer. SOS had its own such `time()` in
  `src/time/timesync.c` until #1782; now `time()` is the C library's.

### The fill byte isn't among the code in RAM

docs/design/core0-mpu.md §7: no DMA channel may read or write the code in RAM (`src/core/dmaguard.h`).
Keep this for as long as that holds: with upstream's line every read from the card fails.

- **`sd_driver/SPI/my_spi.c`**, `spi_transfer_start()`: `dummy`, what the DMA sends while it reads, goes
  from `.time_critical.` to `.data.spi_fill`, so it is still in RAM, and is no longer `const`.
