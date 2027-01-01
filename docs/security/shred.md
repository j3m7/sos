# `shred`: destroy the data on a board

Status (2026-12-27): **decided by the user (§2). Written, and in the release
builds since 2027-01-01 (`SOS_PERMANENT_COMMANDS`); no board has run it (§13, [#1814](https://github.com/j3m7/sos/issues/1814)).** It belongs with
[keys-on-the-board.md](keys-on-the-board.md) ("K" below), whose boot locks and key mode it uses, and is
to be tested with it on dev-1.

## 1. What it is for

A board is lost, sold, retired or about to be taken, and nothing on it may be readable afterwards, by
anyone, with any key. `config reset` doesn't do that: it leaves the root secret, the history and the
card, it isn't available over SSH, and a copy of the flash made earlier stays readable on the board.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | Who may run it | **Taken** (the user, 2026-12-27): any logged-in root, on the console or over SSH |
| 2 | What confirms it | **Taken** (the user, 2026-12-27): the console password, over SSH too, before any shred. No serial to type |
| 3 | The root secret in OTP | **Taken** (the user, 2026-12-27): overwritten. New boards leave its page's Secure lock open in OTP for that (§5) |
| 4 | The firmware | **Taken** (the user, 2026-12-27): stays, with the trusted boot keys. It holds no data, and the board can be set up again |
| 5 | The card | **Taken** (the user, 2026-12-27): its headers and an erase of the whole card always; overwriting every sector, which takes hours, only with `shred full` |
| 6 | The board afterwards | **Taken** (the user, 2026-12-27): usable: a secured board gets a new root secret, so that it can be set up again (§5) |
| 7 | Making the board unusable | **Taken** (the user, 2026-12-27): `shred lock` bricks it, for good (§6) |
| 8 | Stopping it | **Taken** (the user, 2026-12-27): not possible once the password is accepted. A power cut only delays it |

## 3. The command

| Command | Data | Card | Board afterwards |
|---|---|---|---|
| `shred plan` | nothing changes: it lists what would go, what can't, and about how long it takes | | |
| `shred` | destroyed | erased | empty, ready for `setup` |
| `shred lock` | destroyed | erased | **never starts again** |
| `shred full`, `shred lock full` | destroyed | every sector overwritten, then erased | as above |

```text
root@sos# shred lock
This destroys, for good:
  settings, passwords, keys, users, the SSH host key and the history
  the root secret in OTP page 4
  the SD card: 59.5 GB, encrypted (erased; 'full' also overwrites it, which takes hours)
  THE BOARD ITSELF: it will never start again, with any firmware
Not reached: cards that aren't in the slot, and copies made earlier.
It starts as soon as the password is right, and can't be stopped. Ctrl-C now leaves everything as it is.
Console password:
```

- **The password** is the console's. **Over SSH, wrong answers have a count of their own,** kept across restarts, with the
  same growing delay. After five, `shred` is refused over SSH until root logs in at the console with the right password. They never
  touch the console's own count and delay (#82): otherwise somebody with a stolen root key could keep the owner out of
  the console, where that key would be removed. On the console a wrong answer counts as at the login.
- **With no console password set, `shred` is refused** and says to set one (`setup` or `passwd`). The same if the saved
  settings can't be opened.
- **No blank page for a new root secret,** on a board that needs one (§5): `shred` is refused and points to `shred lock`.
  With one left, the list warns that a power cut at the very end could leave the board locked.
- **A self-check that forbids new keys,** on such a board: the same, until it passes.
- **A plain card gets a warning** before the password is asked for: it may keep old data after an erase, so use `full`, or
  destroy the card.
- **A login only:** refused from a script, a cron task, `sh`, a pipe or a background job.
- **Nothing holds it up:** an open editor, another root's question or a card job is ended. A card job that can't be
  stopped, such as an erase under way, is waited for at most 2 seconds; the card is then left to step 6.
- **On an update's trial,** once the password is accepted, it first keeps the running image, as `update keep` does, and refuses if that
  fails: on trial no store can be written, and the restart would go back to older firmware that may not know of `shred`.
- **A closed connection doesn't stop it** once the password is accepted.

## 4. What it destroys, in order

What opens the most goes first, so that being cut off early still destroys nearly everything.

**At once, in the running system.** A flash sector takes about 50 ms to erase
([ota.md](../design/ota.md) §4), so this is about half a second and a few card writes:

1. A **shred record** is written, in a flash sector of its own below the present stores. From here every
   start goes on with the shred. Then the flash root secret's sector is erased: on an open board that is
   the root secret gone.
2. Both copies of the identity record (owner secret, console password, SSH host key), then of the
   system and network records, the wrong-password count and the history. No store can be written any more.
3. The card is taken from whatever uses it and its key forgotten; on an encrypted card both headers (sectors 0 and
   4096) are overwritten.
4. The caller is told what is done, for at most 2 seconds, and the board restarts, without the usual flush of logs to the
   card. Destroying comes first: a dead connection can't delay it.

**After the restart,** with the console only, as in key mode (K §4), but asking nothing:

5. The root secret's OTP page (§5), and the PSRAM and unused SRAM filled with zeros: a restart doesn't
   clear them.
6. The card: its headers if step 3 couldn't, then all of it with the card's erase command, minutes at most. Sectors
   spread over it are read back, and the report says how many still held something. With `full`, every sector is overwritten first
   with random bytes.
7. On a Plus 2 W, flash 0x810000 to 0x812fff, the update area's copies and record. Also 0x9f0000 to 0xfeffff,
   the area for copies of programs' code (`SOS_CODE_IN_FLASH`), whether this build makes any or not: each sector that isn't blank, whatever it holds, up
   to 75 s for a full one. **Nothing else outside the
   stores is erased:** the partition table is at the start of flash, and without it the board doesn't start.
8. The history once more, as each start wrote to it.
9. On a secured board whose root secret was overwritten, the new one (§5). It comes last, so once it is there all else is done.
10. The record is replaced by the report of each step, which holds no data, and the board restarts.

`shred lock` does §6 in place of steps 9 and 10.

The console shows the steps and the LED has a pattern of its own. The report is shown there until the
board is set up. **A remote root sees steps 1 to 4 only:** the network's settings are gone by
then. The rest can be checked only at the board.

**Resuming.** Each step can be done again without harm. At every start a valid record (§5) sends the board back to
step 1's erase. If the card is gone by then, the report says so.

## 5. The root secret

Everything SOS seals comes from the root secret, so destroying it ends every copy of the flash made
earlier too. OTP bits can't be cleared, but they can all be set. `shred` writes 0xffffff, raw, over
the **marker first**, then the secret, its chaff and its check, and reads them back. It goes from the last page to the first. With the marker gone the page no longer counts as
holding a secret. So after a power cut no start reads half-written rows through the guarded alias, which
would fault, again and again.

- **The page must be writable by Secure code.** Today the burn locks it Secure read-only for good
  (`ROOTBURN_LOCK_BYTE`), and nothing can then overwrite it. On new boards that lock stays open in OTP
  (byte 0x3c, not 0x3d), still inaccessible to the bootloader and to Non-secure code, and guarded by the
  soft locks of K §3. Once shredded, the page is locked read-only.
- **What that gives up:** code that gets past the soft locks could destroy the secret. It couldn't read it
  any more easily than now.
- **A board burned before, dev-1 among them, keeps its secret.** `shred plan` says so. The owner secret in
  flash is still destroyed, and the cards' key needs both. What stays open: someone with an earlier copy of
  the flash who also gets the secret out of the chip.
- **A new state for a page:** all of those rows set, read raw, means shredded, and it is passed over like a
  spent one. Today it would count as damaged and end the search (`core/roototp.h`).

**A new secret, or the board is locked out.** A console-only board takes its root secret from OTP or not at all, and
without one its console stays locked: no `setup`, no way in. So step 9 burns a new, random one into the
next blank page, by the burn's own rules but without its BOOTSEL button. It opens nothing from before. The board then waits for `setup`, and whoever is
at its console first can set it up; they get none of the old data, and it runs only firmware signed with the trusted keys.

- **If it can't be made or written now,** and the next page is blank and can be used, the record stays, and the next start
  tries again. The console says so and why, every 10 s. That start erases the card in the slot again, whichever it is.
  Two faults in one page's marker, or an earlier page that can't be locked, end it: the console stays locked.
- **If the chip refuses the old secret's marker twice,** the rest of its page is overwritten all the same. The page then
  still counts as holding a secret, so no new one is written, and the board has no keys: the console says that not all
  is done and that the board can't be used again. It isn't tried again, as a cell that never takes would do so for ever.
- **There are three pages.** `secure` uses one, so a board can be shredded twice and used again.
- **A power cut while the new secret is written costs a page.** The next start overwrites what was written, so that the page
  is passed over, and uses the next. If that was the last one, the console stays locked, for good.
- **A board that keeps its old secret (dev-1) gets no new one,** and needs no blank page: the old one is still found first.
- **With no blank page left,** only `shred lock` runs.

**A forged record does nothing on a secured board.** Someone with a cable can write flash. So the record carries an HMAC,
over what was asked for (`lock`, `full`) too,
under a key derived from the root secret, checked at the start before anything acts on it: before the settings are
read or repaired and before the history is written. Until that is decided the soft locks of pages 4 to 6 are held
back, and page 1's if the record says `lock`. If the record is wrong, they are set and it is erased.

Which boards ask for the HMAC is decided from OTP, never from flash:

| Board | The record counts if |
|---|---|
| A secret in OTP | the HMAC is right |
| Console-only, no usable secret | the last page that isn't blank is shredded, or partly so, or is a new secret's that was cut short |
| Open, no secret in OTP | always. This is looked at before a flash root secret would be made anew |

- Once the new secret exists, the old record no longer fits it, and is erased. By then nothing was left to do.
- **On an open board** a forged record can erase the settings and the card, or brick the board; with a cable and
  `picotool` all but the card can be done anyway.
- **Between steps 5 and 9 the record can't be checked.** Someone who has the board then, and a cable, could turn a
  `shred` into a `shred lock`. There is no data left to gain.
- **Where the secret survives (dev-1),** a record copied from an interrupted shred could be used again later.
- **Code with full privileges in a normal boot** could make a valid record: the key is in RAM. It could then have the board
  destroyed, though it can't read anything more by it. This is an exception to what K §3 protects.

## 6. `shred lock`: the board never starts again

When all data is gone, it writes these OTP bits, each read back before the next:

| # | Write | Effect |
|---|---|---|
| 1 | `DISABLE_BOOTSEL_*`, all three | No USB or UART bootloader |
| 2 | `CRIT1.DEBUG_DISABLE` | No debug port |
| 3 | `KEY_INVALID` for all four boot key slots | No key is trusted, and none can be added |
| 4 | `CRIT1.SECURE_BOOT_ENABLE`, unless it is set | Only signed firmware starts, so with 3 none does |

Then, from code in RAM, it erases the whole flash, firmware and partition table included, and stops. At the next power-on
the chip finds nothing it may run.

- **It works on an open board too:** step 4 turns secure boot on for the first time, with no valid key.
- **Nothing brings the board back:** not a signing key, not `picotool`, not a debug probe. Only replacing the chip does. The
  card slot and the other parts are unharmed, and the card can be used again.
- **It also covers a secret that can't be overwritten** (dev-1): no code can run any more to read it. What is left is
  a laboratory, or a glitch attack on an A2 (E16).
- **A power cut** before the last write that counts (3 on a secured board, 4 on an open one) leaves a board that starts and
  goes on. After it the board is dead, and its flash may still hold the firmware, but no data. The ways in from
  outside are closed first, so no cut leaves a dead board that a probe or the bootloader can still get into.
- **It needs page 1 writable by Secure code,** which K §3 leaves it. K's rule that the key in use can't be revoked
  doesn't hold here: that is the purpose.

## 7. The card

| Card | After `shred` | After `shred full` |
|---|---|---|
| Encrypted | Its headers are overwritten. An old copy inside the card opens nothing without the owner and root secrets. Whoever wrote down the key shown at `sd format` could still decrypt anything the erase left | The same, with everything the card lets us reach overwritten |
| Plain | Erased. **The card may keep old data** where only its controller sees it, and a cheap one may not erase at all | Overwritten, except the blocks the card holds in reserve |

A memory card can't be made to prove that it forgot. For data that matters: use an encrypted card, destroy
the written key with it, and destroy a plain card by hand.

## 8. What it can't do

- Reach cards that aren't in the slot, backups, mail on its server, or copies of files.
- Withdraw what others trust. Afterwards, change the Wi-Fi password, and remove the board's keys from the machines,
  WireGuard peers and mail accounts that accept them.
- Prove itself to someone far away (§4).
- Stop someone who cuts the power in the first half second. Whatever is left then goes at the next start, unless
  they never start the board and read the flash chip instead.

## 9. What it costs

- **Root over SSH can destroy the board's data, or the board,** and until now needed to be at the console to reset it
  ([design.md](design.md#who-may-change-what-root-and-the-console-usersmd)). It takes a root key and the console password together.
- **The console password now matters away from the console:** someone with a root key gets five guesses at it over SSH.
- **It is the one command that writes OTP without somebody at the board.** What it may write is only the
  root secret's page, the next blank one and those pages' locks, and for `lock` the bits of §6. K §4's table gets those rows.
- **A sector of flash** for the record, 4 KB less for the image.
- There is no way back, and no undo in the first seconds either.

## 10. To confirm

1. The boot ROM accepts a raw write of 0xffffff over rows written with error correction.
2. The record's place: a tenth sector from the end of flash (`FLASHLAYOUT_LOWEST_OFFSET` moves down). Whether the
   Pico 2 W's largest image still fits. Older firmware doesn't know the record: a board put back on it mid-way
   doesn't resume.
3. How long the card's erase takes, and whether real cards read back empty: tried so far on a model
   only (ext4.md §5.8).
4. That nothing writes a setting or a log line after step 2.
5. That a chip with secure boot on and all four keys invalid starts nothing, from flash, RAM or OTP.
6. The password check for an SSH shell. `login.c` can't do it today: it answers "wrong" while the console is locked, and keeps one
   question and one check for the whole board. Each shell needs its own, one check at a time, and none may end another's.
7. What a power cut in the middle of an OTP write leaves in a row.

## 11. Testing

- **On the host:** all steps over models of flash, OTP and card, with the power cut after every write
  and erase, then a restart. At the end none of the original secrets may be found in any of them. Also a
  forged record, a board with a locked page, no blank page, no card, a busy card, and a card pulled half way. A secured
  board must end with a console that `setup` runs on, or with `lock` in a state the boot ROM starts nothing from. No password,
  a wrong one, and none set must change nothing. Wrong ones over SSH must leave the console's delay alone.
- **On an open board,** with a card that may be lost: from the console, and over SSH. It loses its settings, so it
  needs the user's yes.
- **On dev-1,** after K's tests: `shred` first, which can do everything there but overwrite the secret, as its burned lock
  prevents that. Then, as the very last test of all, `shred lock`, which ends the board. Its page 6
  is still blank: a new secret with the new lock byte could be burned there and shredded, in a test build that passes over page 5. To be decided with the test.

## 12. Steps

1. The new page state and lock byte, before any new board is burned.
2. The flash and card part, from a login, with the record and resuming. Refused on a secured board until 3.
3. The OTP part with the new secret, once key mode exists.
4. `shred lock`, then `full`.

## 13. As built, where it differs

- **No LED pattern:** the LED hangs on the Wi-Fi chip, which isn't started then.
- **The report** goes to the log (`dmesg`) at each start until the board has a console password. It says that
  some of the card still holds data, not how many sectors.
- **If `shred lock` can't complete,** the board stops, says what didn't take, and tries again at the next power-on.
- **A shredded page** is told by its marker row alone: nearly all bits set (20 of 24). With all rows asked for, one bit
  that never takes would have made the page count as damaged and locked the board out.
- **Any damaged marker** on a console-only board without a usable secret counts as a shred under way (§5).
- **A card that doesn't answer** is tried for 30 seconds: it may still be busy from before the restart.
- **Memory:** the PSRAM and the heap's SRAM are filled with zeros. The stacks and fixed variables are only overwritten by use.
