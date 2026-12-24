# Updating the firmware over the network: design note

Status (2026-12-23): **design only, nothing is built, and nothing here has been tried on a
board.** It rests on the code (main f589f70b), Pico SDK and picotool 2.3.1, and the RP2350
datasheet. A figure marked *estimate* hasn't been measured. §10 lists what an experiment has to
settle before the rest is built, §12 the questions for the user.

## 1. The problem

A board gets new firmware only over USB: `tools/flash.sh`, or a `.uf2` copied in BOOTSEL mode. A
board on a shelf has to be fetched. `update` should install an image that is on the board's card,
and a bad image must not leave a board that needs a cable.

**Out of scope:**

- **The Pico 2 W** (the user, 2026-12-23). Two slots in its 4 MB leave 2,024 KB each at most, and
  its release image is 2,109 KB. Leaving out mail (1,924 KB) or building for size (1,807 KB)
  would fit, but build options and features are in flux. It stays on USB. Nothing here stops it
  from joining later: the code is the same, only the slots' size differs.
- **Downloading.** Releases publish no image while the Wi-Fi driver's license is open
  ([build-targets.md](build-targets.md) §6), so there is nothing to download yet. The image
  arrives by SFTP, or by `fetch` from a server of your own.
- **Rollback protection in OTP** ([decision 8](../security/decisions.md)). No step here writes OTP.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | Which boards | **Taken (user, 2026-12-23):** the Pico Plus 2 W only |
| 2 | How | This note's: two slots and the boot ROM's "try before you buy"; no bootloader of our own |
| 3 | Slot size | This note's: 4 MB each (§3) |
| 4 | Who may update | This note's: root |
| 5 | What confirms a new image | Open, §12 question 1 |
| 6 | Whose signature is accepted | Open, §12 question 2 |

## 3. Flash layout

A partition table with an A/B pair. The stores stay where they are, counted from the end of flash
(`src/core/flashlayout.h`), so a board keeps its settings, host key and root secret.

| Offset | Size | What |
|---|---|---|
| `0x000000` | 64 KB | the partition table (its two 4 KB places), the rest unused |
| `0x010000` | 4 MB | slot A |
| `0x410000` | 4 MB | slot B |
| `0x810000` | 7.9 MB | free |
| `0xff7000` | 36 KB | the nine stores, as today |

The Plus 2 W's release image is 2,116 KB (v0.2.0), about half a slot. The ROM maps a slot of up to
4 MB with one address register, and the free space stays in one piece for something else
([board-plus2w.md](board-plus2w.md) §10, question 6).

The unpartitioned space keeps read and write permission for the bootloader: `tools/provision.sh`
writes a configuration there.

## 4. How an update runs

1. `update install <file>` checks what it can from the file: its size, that it is an image for
   this board and carrier (§7), and its signature's key (§8).
2. It erases the **first** sector of the idle slot. From here that slot can't start.
3. It writes everything but the first sector, a sector per pass of the main loop, setting the
   trial flag on the way (§5).
4. It reads the slot back from flash and checks the image's hash and signature over what is
   there, not over the file, which could have changed meanwhile.
5. It writes the first sector last. A power cut before this leaves the old image as it was.
6. It restarts with the ROM's `FLASH_UPDATE` boot type, naming the slot. The ROM starts the new
   image once, on trial.
7. The new image confirms itself (§6). If it doesn't, the next reset, whatever caused it, starts
   the old one.

**Time.** 530 sectors at 44 to 50 ms an erase (measured on configuration saves, psram.md §8) is
about 25 s, and programming adds up to 9 s at about 1 ms a page (*estimate*). Interrupts are off
for one sector's erase at a time, as in a configuration save now. The SDK erases 64 KB blocks
when it is given that much at once, which is faster overall but holds interrupts off longer: the
sectors are erased one by one.

**Memory.** Two 4 KB buffers on the heap (the sector being written, and the first sector held
back), in SRAM: `flashop.c` refuses to program from anywhere else. Not the stack.

## 5. One image for USB and for updates

An image with the trial flag needs a `FLASH_UPDATE` boot, so an image for USB must not have it.
Two builds aren't needed: picotool clears the flag before it hashes or signs
(`bintool.cpp:667-674`, and the same when it verifies, `:996-1003`), so the signature is good
with the flag set or clear. It has to be so, since the ROM clears the flag in flash on
confirmation and the signature must still hold. So `update` sets the flag itself, bit 15 of the
flags in the last image definition, and the same signed `sos.bin` serves both.

SOS hashes its own image too, for `health full`'s `image` check. It must clear the flag in what it
hashes, or the check fails during a trial.

## 6. The trial

The ROM starts a trial image with the watchdog set to 16.7 s, but `wdog_start()` replaces that
with SOS's own 8 s and the main loop feeds it. So the ROM's limit is gone as soon as SOS is up,
and **SOS needs a deadline of its own**: when it passes unconfirmed, the board restarts, into the
old image. Crashes and hangs need nothing new, since every reset goes back.

**Confirming** (recommended, §12 question 1): on its own, once all of this holds:

- the boot's health checks passed and the configuration loaded;
- 60 s have gone by in the main loop;
- if Wi-Fi is set up and SSH has a key: the board has joined and sshd listens.

The deadline is 5 minutes. The cost: an update while the access point is down is undone, and has
to be started again. `update keep` confirms by hand, `update back` gives up at once.

**No settings are saved during a trial.** `settings_init()` saves an older record again in the
new schema at boot, which leaves the old one in the other slot, and a second save replaces that.
The old image could then find nothing it can read. So during a trial `settings_save()` and the
feature store refuse with "on trial: run 'update keep' first", and the upgrade save is done after
confirmation. The other stores are safe: older firmware doesn't touch a newer history format.
What an image writes to the card isn't covered: a release that changes a format there says so.

**After confirmation.** The datasheet has the ROM erase the first sector of the other slot, in one
place always (§5.1.17), in another only for a downgrade (§5.4.8.4). SOS images carry no version
number, so what the ROM does with two equal ones has to be tried (§10). So as not to depend on
it, SOS keeps a copy of the old slot's first sector in the free space before it confirms.
`update back` later puts it back and starts that slot, on trial like any other image. It warns
that an older image may not read settings saved since.

**What a failed trial leaves behind.** The fault record is in watchdog scratch 0 to 3, the
reboot's parameters in 4 to 7, so the old image finds the crash. A panic's text already prints as
"message from another build". A fault's addresses must be said to be the failed image's, or
someone looks them up in the wrong listing. The log says which version was tried and why it was
undone.

## 7. What changes in SOS

- **Reads of the stores.** `settings.c`, `featstore.c`, `keysector.c`, `rootflash.c`,
  `failflash.c` and `history_board.c` read flash at `XIP_BASE + offset`. Started from a slot, the
  ROM maps only that slot there, and an access beyond it is a bus fault: the board wouldn't boot.
  They read through the untranslated window (`0x1c000000`) instead, by one helper in
  `flashlayout.h`. Without a partition table that address reads the same bytes, so this step goes
  to both boards and can be merged and tested alone. Erases and programs take physical offsets
  already.
- **"Does the image reach my store?"** Each store compares `__flash_binary_end` with its own
  offset. In a slot the question is whether the image fits its slot; `cmake/image-fits.cmake`
  gets that limit for the Plus.
- **What the image says it is.** A record like `SOS-VERSION=`, `SOS-BOARD=<board>/<carrier>`, for
  `update` to look for. An image for a Pico 2 W is refused.
- **Confirming.** The ROM's `explicit_buy()` writes flash, so it goes through `flashop_run()`.
  The SDK's wrapper for it only stops the other core: unlike `flash_range_erase()`, it neither
  writes the cache back nor sets up the PSRAM again. Unhandled, **that would lose what is in the
  PSRAM**, or the PSRAM itself until the next flash write. Confirming cleans the cache first and
  runs the PSRAM's setup after.
- **`update`**, root only:

  | Command | Does |
  |---|---|
  | `update` | the running slot and version, what the other slot holds, the trial and its time left |
  | `update install <file>` | §4 |
  | `update keep` | confirms now |
  | `update back` | starts the other slot's image |

  Started from an image outside a slot (an older layout), it says that the board must be flashed
  over USB once.

## 8. Signatures

With secure boot the ROM starts only an image signed with a key in OTP. Without it the ROM checks
the hash at most, and anyone who can put a file in front of root could have it installed. So
`update` checks the image's own signature (secp256k1 over the SHA-256) on every board:

- **secure boot on:** the key's hash must be in a usable boot key slot, as `bootkey` checks now;
- **secure boot off** (recommended, §12 question 2): the key must be the one the running image is
  signed with. The first image, over USB, decides; there is nothing to configure;
- **an unsigned running image:** `update` accepts an image whose hash is right, and says that
  nothing vouches for it.

This needs wolfCrypt's Koblitz curves, off today (`HAVE_ECC_KOBLITZ`); their size and the time of
a check are to be measured. A second, Ed25519 signature beside the image would avoid that, but it
is one more file to make, copy and lose.

The parser reads a file from outside. `bootkey.c` has a fuzzer (`tests/fuzz_bootkey.c`); what is
added for the signature and the trial flag joins it.

## 9. Building and flashing over USB

- **`tools/flash.sh`** writes `sos.bin` at the start of flash, over the partition table. For the
  Plus it writes the table, the image to slot A, and blanks slot B's first sector, so that the
  image just flashed is the one that starts. `picotool` must keep reaching a running board
  (`-f`).
- **Moving a board over** is that one USB flash. Settings, host key and root secret stay.
- **Going back** to firmware from before this: flashing it at the start of flash overwrites the
  table, and the stores are still in place.
- **`.uf2`:** the ROM puts one in the slot that isn't in use. Signed builds' `.uf2` also has the
  RP2350-E10 block at `0x10ffff00`, which lies in the last store's sector (the host key's first
  copy; the second is `-7`). That is so today, and not new here; whether the ROM writes it on an
  A4 is worth a look.
- **The table** is hashed. Signing it matters only with an OTP flag we don't set.

## 10. To try first

On dev-3, before step 2 is written, with a small test image and not SOS:

1. Two images with equal versions: which one starts after confirmation and a power cycle? Is the
   other slot's first sector erased? Does putting it back work?
2. The power cut during confirmation. The ROM erases and rewrites the sector with the flag, and
   may erase the other slot's: is there a moment with no image that starts? The ROM's source is
   public and answers the order; the window is about 100 ms (*estimate*). If there is one, a cut
   in it needs USB, and `man update` says so.
3. The PSRAM's contents across `explicit_buy()`, with §7's handling.
4. `picotool load -f` and `provision.sh` on a board with a partition table.

`rom_reboot()` never restarts with a delay of 0 (RP2350-E30): always pass one.

dev-3 is an A4 without secure boot. A signed image refused by the ROM can't be tried on it, and
dev-1, which has secure boot, is a Pico 2 W. The ROM's part of §8 stays untested until there is a
secured Plus.

## 11. Steps

Each is a pull request that leaves `main` working.

| # | What | Done when |
|---|---|---|
| 0 | §10's experiments | answers are in this note |
| 1 | the stores read through the untranslated window | both boards keep their settings and host key |
| 2 | the partition table, `flash.sh`, the size limit, `update` (status only) | dev-3 runs from slot A, and from slot B, with its settings; smoke passes |
| 3 | `update install`: checks, writing, signature | a good image starts; host tests cut the power after every erase and program; the fuzzer is clean |
| 4 | the trial: deadline, `keep`, `back`, held saves | on dev-3: a good image confirms, one that hangs, one that crashes and one that never joins Wi-Fi all go back |

Steps 2 to 4 are merged together or behind a build option: between 3 and 4 an update would have
no way back.

## 12. Questions for the user

1. **What confirms a new image?** Recommended: on its own, by §6's rule. The alternative is only
   `update keep`, typed by someone who has logged in: it proves a person can still get in, but an
   update nobody confirms within the deadline is undone.
2. **Without secure boot, whose signature?** Recommended: the running image's key. The alternative
   is a list of keys in the settings: a key could be changed without USB, at the price of one
   more secret-adjacent setting to look after.
3. **Does an update need the console?** Recommended: no, root over SSH is enough, since a board
   out of reach is the reason for all this. It does mean that whoever has root's SSH key can
   replace the firmware on an unsecured board, if they also have the signing key.
