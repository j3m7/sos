# Updating the firmware over the network: design note

Status (2026-12-24): **steps 1 to 4 of §11 are done and in `main`: `update install` writes an
image into the idle slot and starts it on trial, and `update keep` and `update back` work as §6
says.** All of it has run on dev-3 (§10). The note rests on the code (main
f589f70b), Pico SDK and picotool 2.3.1, the RP2350 datasheet, and the A4 boot ROM's source
(pico-bootrom-rp2350 c6cdb17; file names below are its). One independent review is folded in. A
figure marked *estimate* hasn't been measured. §10 has what was tried, and what is still open.

## 1. The problem

A board gets new firmware only over USB: `tools/flash.sh`, or a `.uf2` copied in BOOTSEL mode. A
board on a shelf has to be fetched. `update` should install an image that is on the board's card,
and a bad image must not leave a board that needs a cable.

**Out of scope:**

- **The Pico 2 W's normal images** (the user, 2026-12-23). Two slots in its 4 MB hold 2,016 KB each, and
  its release image is larger. It stays on USB, except for a build made for it (§3.1).
- **Downloading.** Releases publish no image while the Wi-Fi driver's license is open
  ([build-targets.md](build-targets.md) §6), so there is nothing to download yet. The image
  arrives by SFTP, or by `fetch` from a server of your own.
- **Rollback protection in OTP** ([decision 8](../security/decisions.md)). No step here writes OTP.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | Which boards | **Taken (user, 2026-12-23):** the Pico Plus 2 W only. **2026-12-27:** also the Pico 2 W, in a build without MAIL (§3.1) |
| 2 | How | This note's: two slots and the boot ROM's "try before you buy"; no bootloader of our own |
| 3 | Slot size | This note's: 4 MB each (§3); 2,016 KB on the Pico 2 W |
| 4 | Who may update | This note's: root |
| 5 | What confirms a new image | **Taken (user, 2026-12-23):** the image itself, once it is healthy (§6); `update keep` does it by hand |
| 6 | Whose signature counts without secure boot | **Taken (user, 2026-12-23):** the key the running image is signed with (§8) |
| 7 | Is the console needed | **Taken (user, 2026-12-23):** no, root over SSH is enough. Whoever has root's SSH key and the signing key can replace the firmware |

## 3. Flash layout

A partition table with an A/B pair. The stores stay where they are, counted from the end of flash
(`src/core/flashlayout.h`), so a board keeps its settings, host key and root secret.

| Offset | Size | What |
|---|---|---|
| `0x000000` | 64 KB | the partition table (its two 4 KB places), the rest unused |
| `0x010000` | 4 MB | slot A |
| `0x410000` | 4 MB | slot B |
| `0x810000` | 12 KB | copies of two of the old image's sectors, and the update record (§6) |
| `0x813000` | 1.9 MB | free |
| `0x9f0000` | 6 MB | copies of programs' code ([program-file.md](program-file.md) §8) |
| `0xff0000` | 24 KB | free |
| `0xff6000` | 40 KB | the ten stores, as today |

The Plus 2 W's release image is 2,116 KB (v0.2.0), about half a slot. The ROM maps a slot of up to
4 MB with one address register, and the space behind the slots stayed in one piece: programs' code is there now
([board-plus2w.md](board-plus2w.md) §10, question 6).

The unpartitioned space keeps read and write permission for the bootloader: `tools/provision.sh`
writes a configuration there.

### 3.1 The Pico 2 W

*Since 2026-12-30 this image isn't built or tested: too little room in its slots (#2058). The code stays.*

The preset `pico2w-ota` (`SOS_OTA=ON`) builds for size and leaves MAIL out: 1,925 KB on 2026-12-27, 1,965 KB
with the test commands. A build that doesn't fit its slot fails. Everything else is as on the Plus 2 W, with other
offsets (`src/core/slots_4mb.h`, `tools/slots-4mb.json`):

| Offset | Size | What |
|---|---|---|
| `0x000000` | 8 KB | the partition table's two places |
| `0x002000` | 2,016 KB | slot A |
| `0x1fa000` | 2,016 KB | slot B |
| `0x3f2000` | 12 KB | `update`'s three sectors (§6) |
| `0x3f5000` | 4 KB | free: the next store's |
| `0x3f6000` | 40 KB | the ten stores |

`tools/flash.sh` picks the layout by the image's update record. A normal Pico 2 W image has no record: it goes at the
start of flash, over the slots, and `update install` refuses it. **Run on dev-2 on 2026-12-27** (A2, open): from USB into slot A; a damaged image
and images for other boards refused; an update kept by itself after a minute and by hand; `update back`; a restart
during the trial, which went back to the older image; `health full` from a slot. An image takes about 30 s to
install, the restart included. Not run on a board with secure boot yet. One that has
`DISABLE_WATCHDOG_SCRATCH` set, as `secure` sets it from firmware without `update`, can't take updates.

## 4. How an update runs

1. `update install <file>` refuses during a trial (§6). It reads the whole file and checks it: that
   it is an image of our shape (§8) and its key one we accept, then its hash, that it is for this
   board and carrier and can confirm itself (§7), and its signature. Until here nothing is erased,
   so a wrong file costs nothing.
2. It marks the saved first sector (§6) invalid, then erases the **first** sector of the idle
   slot. From here that slot can't start.
3. It writes everything but the first sector, a sector per pass of the main loop, setting the
   trial flag on the way (§5). The first sector stays in RAM.
4. The file could have changed since it was checked. So it takes the hash again, over the sector in
   RAM and the rest as read back from flash, and compares it, the key and the signature with those
   it checked. It reads the trial flag back too: if it isn't set, `update` stops here. The hash
   can't tell, since it is taken with the flag clear, and the ROM would start such an image without
   a trial.
5. It writes the first sector last, and reads it back; if it is wrong it is erased again. A power
   cut before this leaves the slot empty and the running image as it was.
6. It lets go of the file and asks for the restart: the main loop closes the SSH sessions first
   (`core/restart.h`). Then it writes the update record, does what `wdog_reboot()` does before a restart (the clock's mark,
   the log, `fs_sync_for_reset()`), and restarts with the ROM's `FLASH_UPDATE` boot type, naming
   the slot. The ROM starts the new image once, on trial.
7. The new image confirms itself (§6). If it doesn't, the next reset, whatever caused it, starts
   the old one.

**Time.** 530 sectors at 44 to 50 ms an erase (measured on configuration saves, psram.md §8) is
about 25 s, and programming adds up to 9 s at about 1 ms a page (*estimate*). Interrupts are off
for one sector's erase at a time, as in a configuration save now. The SDK erases 64 KB blocks
when it is given that much at once, which is faster overall but holds interrupts off longer: the
sectors are erased one by one.

**Memory.** Two 4 KB buffers on the heap (the sector being written, and the first sector held
back), and two for confirming (§7). All in SRAM: `flashop.c` refuses to program from anywhere else,
but it doesn't see what the ROM's own calls are given. Not the stack.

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

**Confirming:** on its own, once all of this holds:

- the boot's health checks passed and the configuration loaded;
- 60 s have gone by in the main loop;
- if Wi-Fi is set up and SSH has a key: the board has joined and sshd listens.

"Set up" is what this image reads or what the one before had, which the update record says: an image
that finds no configuration where there was one isn't well.

The deadline is 5 minutes. The cost: an update while the access point is down is undone, and has
to be started again. `update keep` confirms by hand.

**During a trial the other slot is the only way back**, since the ROM never starts a trial image
in a normal boot (`varm_launch_image.c:213`). So:

- `update install` is refused, and nothing writes to the other slot;
- `update back` is only a restart;
- `poweroff --halt` is refused: `wdog_halt()` feeds the watchdog for ever and never gets to the
  deadline.

**What may be written during a trial.** The old image must find its stores as it left them. A
refusal in `settings_change()` isn't enough: `settings_init()` seals a plain record by another way,
`config reset` erases, and `hostkey_get()` and `rootsecret_ensure()` write at boot. So the rule sits under all of them, where flash is written (`core/flashop.c`),
and each store says who it is:

| Store | On trial |
|---|---|
| the settings, the SSH host key among them, and the root secret | refused. Commands say "on trial: run 'update keep' first"; what the boot wanted to save is used from RAM |
| wrong passwords, reset history | written. Older firmware leaves a newer history format alone, but takes a newer format of the count for none: a release that changes that loses the count if it is undone |
| the update record and the saved sector | written |

After confirmation what was held back is done: the sealing of a
provisioned record, the repair of a copy, and a missing host key. An image on trial
runs at 150 MHz, whatever `clocks sys` says: what became of a higher clock couldn't be saved, and
the old image would take the new one's crash for the clock's. The setting counts again from the next
start. A new host key can't be made on trial either, as it couldn't be stored: a board that needs one
goes back, or is kept by hand. Some commands are refused as a whole: the table below. What an image
writes to the card isn't covered: a release that changes a format there says so.

**The commands.** No setting can be changed on trial ([settings-store.md](settings-store.md) §6,
decision 4): the command says `not changed: new firmware is on trial: run 'update keep' first`, and
nothing has changed, neither in flash nor in use. Every save goes through `settings_change()`
or its two siblings, which ask first.

- **Turning off and taking away hold all the same,** until the restart: `key del`, `group leave`,
  `tls roots forget`, `glitch off`, `wg off`, `httpd off`. The command says that a restart brings
  it back: **what was revoked is trusted again then**, so repeat it once the image is kept.
- **A command that asks something first, or does more than save,** is refused before it starts, by the
  flag `SHELL_SAVES` beside `SHELL_ROOT` in the command tables: `user add` and `user del` (the home
  on the card, the uid), `group add` (files would keep a gid that is given out again), `tls roots
  add` and `approve`, `wg setup`, `key add`, `wifi set` and `add`, `passwd`. `setup` asks by
  itself. `tests/test_gates.c` lists every function that saves without the flag, with the reason.
- **Refused for reasons of their own,** as they save no setting: `config reset`, `rootsecret
  forget`, `rootsecret burn` (what the old image has sealed would never open again), `poweroff
  --halt` and `update install`. `sd format` is refused before its question only if the board has no
  owner secret yet: it would make one, for the card.
- **What works:** `timectl set` and `timectl floor reset`, as the history is written on trial, and
  whatever only writes to the card: `cron add`, `mail add` (sealed with the saved owner secret),
  `man install`, `timectl zone install`, files.

There is no command that provisions a board or restores a configuration: both go over USB.

**The ROM's part of confirming**, `explicit_buy()` (`varm_launch_image.c:147-189`), in order:

1. It turns the **watchdog off**, and nothing turns it on again: `wdog_feed()` only reloads it. SOS
   must call `watchdog_enable()` right after, whether the call worked or not, or the board runs
   without a watchdog until its next restart. It does so even with nothing to confirm, so SOS
   doesn't call it then.
2. It rewrites the sector that holds the trial flag, with the flag clear. A power cut here leaves
   the old image, whole.
3. It erases the other slot's first sector, if the choice at boot marked it.

So there is no moment without an image that starts, as long as the ROM's write in 2 is right (§7,
Confirming). A cut between 2 and 3 can start the old image
again, and the update is undone though it was confirmed.

**Which image starts later.** SOS images carry no version, so the two are equal, and the ROM treats
the slots differently (`varm_flash_boot.c:238-327`):

| Updated | At confirmation | Normal boots after |
|---|---|---|
| slot B | slot A's first sector is erased | B, the only one |
| slot A | nothing is erased | A, which wins a tie; B if A's hash or signature is bad |

**`update back`, after confirmation.** Before confirming, SOS copies the other slot's first sector
to `0x810000`. `update back` takes that copy and the slot's body for a file, checks its hash, which
is in the image itself, and the image as an install does (that it can confirm itself, §7, and
its signature, §8), and refuses if anything is wrong. An image flashed over USB may know nothing
of trials. Then it does what an install does, with the slot itself as the source: it erases the
first sector, rewrites the sector that holds the trial flag with the flag set, writes the first
sector from the copy, and restarts with `FLASH_UPDATE`.

The flag is in the last block, and that block may cross into another sector: in v0.2.0's Plus image
the flag is in the last sector but one. So the sector is found from the block, never taken as the
image's last. It holds code or data as well, so `update back` first copies it to `0x811000`: after
a power cut while it is rewritten, the next `update back` finds the slot's hash wrong and takes the
sector from there. Both copies are erased before an install writes the slot.

Restoring the first sector alone would not do: the flag is in the last block, and without it the
ROM would start the older image for good, with nothing to go back to. The running image stays
confirmed until the older one has confirmed itself. `update back` warns that an older image may
not read settings saved since. If it can't, it is given up like any other that lost them.

**An image that can't read the settings** isn't well, and isn't kept, by `update keep` neither. The
update record holds what the image before had: an owner secret, a network, a key, a network record
(filter, tunnel). Without the owner secret or the network record `update keep` refuses; Wi-Fi or keys
that are missing alone stop only the keeping by itself. Settings that the image before couldn't read
either (a damaged record) are no fault of this one, and stop neither.

**What a failed trial leaves behind.** The update record holds the version tried, its slot, and
what became of it: written before the restart, completed at confirmation, and by the deadline just
before it restarts. An image that runs from the other slot, and finds a record that doesn't say
"confirmed" and hasn't been reported, logs that the update was undone, with the record's reason or
else the reset's, and marks it reported. The fault record survives too: the ROM
uses watchdog scratch 2 and 3 for the restart's parameters, but before the new image starts. A
fault's addresses must be said to be the failed image's, or someone looks them up in the wrong
listing; a panic's text already prints as "message from another build". An image older than this
code says none of it.

## 7. What changes in SOS

- **Reads of the stores.** `settings.c`, `rootflash.c`, `failflash.c` and `history_board.c` read flash at `XIP_BASE + offset` before step 1 (§11). Started from a slot,
  the ROM maps only that slot there, and an access beyond it is a bus fault: the board wouldn't
  boot. Now they read through the untranslated window (`0x1c000000`), by `flashlayout_ptr()`
  (`flashlayout.h`). Without a partition table that address reads the same bytes, so this step goes
  to both boards and can be merged and tested alone. Erases and programs take physical offsets
  already.
- **"Does the image reach my store?"** Each store compares `__flash_binary_end` with its own
  offset. In a slot the question is whether the image fits its slot; `cmake/image-fits.cmake`
  gets that limit for the Plus.
- **The image's end.** `image_view()` (`fullcheck_board.c`), `bootkey` (`shell.c`) and
  `statecheck_board.c` read up to 4 KB past the image, cut at the flash's size. In a nearly full
  slot that faults: they cut at the slot's.
- **What the image says it is.** A record like `SOS-VERSION=`,
  `SOS-UPDATE=<board>/<carrier>/<level>` (`src/core/slot_board.c`), for `update` and `flash.sh` to
  look for. Level 0 reads its stores from a slot; level 1, from step 4 on, also confirms itself, and
  only that one can be installed on trial. An image for a Pico 2 W, or from before this, is refused.
- **Confirming** goes through `flashop_run()`, but not as the SDK's `rom_explicit_buy()` does it.
  **Called like that on a board with PSRAM, `explicit_buy()` returns 0 and leaves the new image
  broken** (§10): the sector with the trial flag stays erased or half written. The SDK's PSRAM setup
  (`psram_initialize_internal()`) sends its command and leaves the byte that comes back in the
  QMI's receive queue. The ROM then reads every flash status one byte late, doesn't wait for the
  erase, and programs a busy flash. So, from RAM, with interrupts off and core 1 stopped, as
  `flash_range_erase()` does it:

  1. copy the flag's sector to SRAM and clear the flag in the copy; clean the XIP cache (the
     PSRAM's unwritten lines);
  2. `connect_internal_flash()` and `flash_exit_xip()`, which empties the queue;
  3. `explicit_buy()`;
  4. `flash_start_xip()`, which flushes the cache (or the last block still reads with the flag set)
     and sets the PSRAM up again; then the QSPI pads and window 0's registers as they were;
  5. compare the sector with the copy and, if it is wrong, write it again from the copy;
  6. `watchdog_enable()`.

  **The ROM's return value says nothing about the sector**, so step 5 always runs. All six are one
  section: the sector may hold code, so nothing that lies in flash runs before it reads right. That
  rules out `memcmp()`, `psram_reinitialize()`, `watchdog_enable()` and SOS's wrapper around
  `flash_range_program()`: the compare is a loop of its own, and the repair calls the SDK's
  function, `__real_flash_range_program()`. The code, the stack and both 4 KB buffers (the copy, and
  the ROM's own) are in SRAM, as the PSRAM is away from step 2 to step 4. If the ROM's write went
  wrong in slot B, slot A may be erased already, and until step 5 is done no image starts. The rest
  of the image isn't written, and the ROM checked its hash at this start. If slot A still has a
  first sector after B was confirmed, SOS erases it, or A would start next. If the sector is still
  wrong after three tries, SOS says so and doesn't restart.
- **`update`**, root only:

  | Command | Does |
  |---|---|
  | `update` | the running slot and version, what the other slot holds, the trial and its time left |
  | `update install <file>` | §4; refused during a trial |
  | `update keep` | confirms now |
  | `update back` | on trial: restarts into the old image. Else: tries the other slot's image (§6) |

  Started from an image outside a slot (an older layout), it says that the board must be flashed
  over USB once.

## 8. Signatures

With secure boot the ROM starts only an image signed with a key in OTP. Without it the ROM checks
the hash at most, and anyone who can put a file in front of root could have it installed. So
`update` checks the image's own signature (secp256k1 over the SHA-256) on every board:

- **secure boot on:** the key's hash must be in a usable boot key slot, as `bootkey` checks now;
- **secure boot off:** the key must be the one the running image is signed with. The first image,
  over USB, decides; there is nothing to configure;
- **an unsigned running image:** `update` accepts an image whose hash is right, and says that
  nothing vouches for it.

The check is our own, `src/core/k256.c`, on wolfCrypt's big numbers. wolfCrypt has the curve too,
for about 2 KB, but only with `WOLFSSL_CUSTOM_CURVES`: TLS would then offer secp256k1, and accept
certificates that bring their own curve parameters, a known way to forge them. `k256.c` only checks,
so it handles no secrets, and the host tests compare it with OpenSSL. It takes at most 0.42 s on a Pico 2 W and
0.2 s on a Plus 2 W ([signing.md](signing.md) §9). `sign`, which makes such signatures on a board, uses
wolfCrypt's curve with a patch that keeps it out of TLS (§4 there), and `k256.c` checks what it made. A second, Ed25519 signature beside the image would avoid it, but it is one
more file to make, copy and lose.

**The signature must cover what runs.** It covers what the image's load map lists and the words of
the block its HASH_DEF counts. `bootkey_image_hash()` takes any ranges inside the file, and with
secure boot off the ROM also acts on items that aren't hashed: a second load map after the
HASH_DEF would win. A file could then hold a signed part taken from a real image, and other code
that starts. So `update` accepts one shape only, the one our build makes:

- a loop of two blocks: the first within the first 4 KB, the second the signed image definition,
  which ends the file;
- in the second, in this order: IMAGE_TYPE (with the extra security bit picotool sets when it
  signs), VECTOR_TABLE (the image's first byte), ENTRY_POINT (equal to the table's first two words),
  LOAD_MAP, HASH_DEF, SIGNATURE, HASH_VALUE. An unsigned build's has no table, entry or signature;
- the LOAD_MAP's one or two entries (flash, then the initialised data) follow each other from the
  image's first byte to the block, without a gap;
- HASH_DEF counts every word before SIGNATURE.

So the hash is the SHA-256 of the file's first bytes, up to SIGNATURE. `src/core/updimg.c` checks
this shape from the file's first and last bytes. Anything else is refused. `tools/features.sh` runs
this on every image it builds, so that a picotool that writes another shape is noticed.

The parser reads a file from outside. `bootkey.c` has a fuzzer (`tests/fuzz_bootkey.c`); what is
added for the signature, the shape and the trial flag joins it.

## 9. Building and flashing over USB

- **`tools/flash.sh`** writes `sos.bin` at the start of flash, over the partition table. For the
  Plus it writes the table, the image to slot A, and then blanks slot B's first sector and the
  copy of a first sector at `0x810000`, so that the image just flashed is the one that starts, and
  `update back` has nothing older to go to. `picotool` must keep reaching a running board (`-f`).
- **Moving a board over** is that one USB flash. Settings, host key and root secret stay.
- **Going back** to firmware from before this: load its `.bin` at the start of flash. That
  overwrites the table, and the stores are still in place.
- **No `.uf2` on a board with slots:** the table's partitions accept no family, so the ROM refuses
  one. If they did, it would put any `.uf2` in slot B and erase slot A's first sector at once, and
  firmware from before the slots, put there, faults at every boot. (On dev-3 `picotool load` refused
  one, and the board starts without a family; dragging the file to the USB drive wasn't tried.) A
  `.uf2` of the `absolute` family is still accepted; our build makes none, but its `.uf2` has one
  such block, for RP2350-E10, at `0x10ffff00`, in one copy of the network settings. An A3 or A4 skips it
  (datasheet D.2.1); an A2 would write it.
- **The table** is hashed. Signing it matters only with an OTP flag we don't set.

## 10. Tried on dev-3

On 2026-12-23, with a 62 KB test image that isn't SOS, in §3's layout, on an A4 without secure boot,
with the PSRAM set up as SOS does. The board's flash was saved before and put back after.

| Tried | Result |
|---|---|
| A trial that isn't confirmed | the ROM's watchdog (16.7 s) restarts the board, into the old slot |
| Confirming as the SDK does, PSRAM set up (three times) | broken: once the board hung with its watchdog off, and was in BOOTSEL after it was plugged in again (why wasn't looked into); twice `explicit_buy()` returned 0 with the flag's sector erased or mostly so, and the other slot not erased though the ROM's flags said it was. After one of the two the board was reset, and the old image started |
| The same, with only the receive queue emptied first | right, 154 ms |
| The same, with only the clock divider set | broken: it returned 0 with the sector erased |
| Confirming as in §7 (without the copy and the compare, and with the ROM's calls and `psram_reinitialize()` for step 4; core 1 in a loop in RAM, not stopped) | right each time, 57 ms into slot A, 99 ms into slot B (one erase more); a 64 KB pattern in the PSRAM intact |
| Which slot after | as §6's table: confirming B erases A; confirming A leaves B, and A starts |
| A hang after confirming, the watchdog on again | restarted, into the confirmed image |
| `update back`'s rewriting | right from B into A and from A into B |
| A reset at each stage of an install (4) and of going back (5) | the running image started every time |
| A reset at 8 moments inside `explicit_buy()`, into slot B | up to 54 ms the old image started, from 58 ms the new one; always one of them |
| `picotool load` at the start of flash, as `flash.sh` does | works, and overwrites the table; SOS starts |
| `provision.sh`'s load, with the table in place | works |

The resets were the chip's, not power cuts: the flash finished what it was doing. **Still open:** a
power cut inside `explicit_buy()` or in `update back`'s rewriting (one in an install was tried, below), putting the flag's
sector back from `0x811000`, B starting when A's hash is bad, `picotool load -p`, the A2, and secure
boot. dev-3 has none, and dev-1, which has, is a Pico 2 W: the ROM's part of §8 stays untested until
there is a secured Plus.

`rom_reboot()` never restarts with a delay of 0 (RP2350-E30): always pass one.

**SOS in the slots** (2026-12-23, image 627953d4, from main's layout and back to it):

| What | Result |
|---|---|
| the new `flash.sh` on a board without slots | runs from A; settings, users, keys and card as before |
| the same image in B alone, then in both | runs from B; with both, from A |
| from A and from B: `health full`, and a setting saved | image, config, root secret, host key, card and RAM pass; saved |
| `update` with both slots filled | 0.42 s |
| `picotool load` of a `.uf2` | refused, first sector of both slots unchanged |
| smoke, from A | 117 of 117 |
| the new `flash.sh` on a board with slots: both filled, then running from B alone | each time runs from A, B empty |
| `flash.sh` stopped after the load, before it blanks B, then run again | the board waits in BOOTSEL; the second run ends as usual |
| main's `flash.sh` and image over it | the old layout again; the root secret, host key and feature sectors identical to the backup |

Not tried: a Plus with secure boot, power lost during a flash or a load cut in the middle, a `.uf2` dragged to the USB drive.

**`update install` and the trial** (2026-12-24, image 10d4baba, over SSH, 218 MHz outside the trial, the
whole flash saved and verified before):

| What | Result |
|---|---|
| a good image, from A into B and from B into A | about 40 s to check, write and restart; SSH back 11 to 17 s after the start; kept after 63 s; the same settings and host key |
| `update keep`, then a restart | starts, at 218 MHz again |
| `update back` after keeping, from A and from B | the older image, on trial, kept |
| gone back from its trial: `update back`, `reboot`, a hang, a hard fault, no Wi-Fi (after 5 minutes) | each time the old image, with the right reason in `update` and the log |
| a hang after it was kept | the watchdog restarts into the kept image |
| refused: damaged, cut short, another key, for the Pico 2 W | 1 to 5 s, nothing written |
| the check of hash and signature | at most 5 s for the whole refused install; pings every 0.2 s went on |
| a setting saved, a second install, during the trial | refused, with the reason |
| Ctrl-C and a reset in the middle of writing | the running image as it was |
| the card pulled out, and the USB plug pulled, in the middle of writing | the running image as it was; the card's files intact |

Not tried: settings saved in a newer format after a trial, a host key made during one, two images of
different releases with different stores.

## 11. Steps

Each is a pull request that leaves `main` working.

| # | What | Done when |
|---|---|---|
| 0 | §10's experiments | done, 2026-12-23 |
| 1 | the stores read through the untranslated window | done, 2026-12-23: both boards keep their settings and host key |
| 2 | the partition table, `flash.sh`, the size limit, `update` (status only) | done, 2026-12-23: dev-3 runs from slot A, and from slot B, with its settings; smoke passes |
| 3 | `update install`: checks, writing, signature | done, 2026-12-24: a good image starts; host tests cut the power after every erase and program, and one has the last block cross a sector; the fuzzer is clean |
| 4 | the trial: deadline, `keep`, `back`, held saves, the update record | done, 2026-12-24, on dev-3: a good image confirms; one that hangs, one that crashes and one that never joins Wi-Fi all go back; a hang after confirming still restarts the board; the flag's sector reads back right after every confirmation; `back` works from both slots |

Steps 3 and 4 are merged together: between them an update would have no way back. Step 2 can go in before them: it installs nothing.
