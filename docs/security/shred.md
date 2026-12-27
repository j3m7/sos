# `shred`: destroy the data on a board

Status (2026-12-27): **draft for the user to decide. Nothing is built.** It belongs with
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
| 2 | What confirms it | *Recommended:* the board's serial, typed. No button and no password, since a remote root has neither |
| 3 | The root secret in OTP | *Recommended:* overwritten. New boards then leave its page's Secure lock open in OTP (§5) |
| 4 | The firmware | *Recommended:* stays, with the trusted boot keys. It holds no data, and the board can be set up again |
| 5 | The card | *Recommended:* its headers and an erase of the whole card always; overwriting every sector, which takes hours, only with `shred full` |
| 6 | A secured board afterwards | *Recommended:* `shred` makes it a new root secret, so that it can be set up again (§5). *Open:* an option `--lock` that leaves it without one, for a stolen board |
| 7 | Stopping it | *Recommended:* not possible once the serial is typed. A power cut only delays it |

## 3. The command

- **`shred plan`** changes nothing. It lists what would be destroyed, what can't be, and about how long it takes.
- **`shred`** and **`shred full`** print the same list, then ask for the board's serial.

```text
root@sos# shred
This destroys, for good:
  settings, passwords, keys, users, the SSH host key and the history
  the root secret in OTP page 4 (a new one is made; the board can be shredded once more after this)
  the SD card: 59.5 GB, encrypted (erased; 'shred full' also overwrites it, about 9 hours)
Not reached: cards that aren't in the slot, and copies made earlier.
The board leaves the network and doesn't come back until it is set up on its console.
Type this board's serial to start:
```

- **A login only:** refused from a script, a cron task, `sh`, a pipe or a background job.
- **Nothing holds it up:** an open editor, another root's question or a card job is ended. A card job that can't be
  stopped, such as an erase under way, is waited for at most 2 seconds; the card is then left to step 6.
- **On an update's trial** it first keeps the running image, as `update keep` does, and refuses if that
  fails: on trial no store can be written, and the restart would go back to older firmware that may not know of `shred`.
- **A closed connection doesn't stop it** once the serial is in.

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
7. On a Plus 2 W, flash 0x810000 to 0x812fff, the update area's copies and record. **Nothing else outside the
   stores is erased:** the partition table is at the start of flash, and without it the board doesn't start.
8. The history once more, as each start wrote to it.
9. On a secured board, the new root secret (§5). It comes last, so once it is there all else is done.
10. The record is replaced by the report of each step, which holds no data, and the board restarts.

The console shows the steps and the LED has a pattern of its own. The report is shown there until the
board is set up. **A remote root sees steps 1 to 4 only:** the network's settings are gone by
then. The rest can be checked only at the board.

**Resuming.** Each step can be done again without harm. At every start a valid record (§5) sends the board back to
step 1's erase. If the card is gone by then, the report says so.

## 5. The root secret

Everything SOS seals comes from the root secret, so destroying it ends every copy of the flash made
earlier too. OTP bits can't be cleared, but they can all be set. `shred` writes 0xffffff, raw, over
the **marker first**, then the secret, its chaff and its check, and reads them back. With the marker gone the page no longer counts as
holding a secret. So after a power cut no start reads half-written rows through the guarded alias, which
would fault, again and again.

- **The page must be writable by Secure code.** Today the burn locks it Secure read-only for good
  (`ROOTBURN_LOCK_BYTE`), and nothing can then overwrite it. Recommended for new boards: that lock stays open in OTP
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
next blank page, by the burn's own rules. It opens nothing from before. The board then waits for `setup`, and whoever is
at its console first can set it up; they get none of the old data, and it runs only firmware signed with the trusted keys.

- **There are three pages.** `secure` uses one, so a board can be shredded twice and used again. A power cut
  while the new secret is written costs a page.
- **With no blank page left, `shred` locks the board for good.** It says so, and asks for the word `LOCK` as well
  as the serial.
- With `--lock`, step 9 is left out: the same end, by choice.

**A forged record does nothing on a secured board.** Someone with a cable can write flash. So the record carries an HMAC
under a key derived from the root secret, checked at the start before anything acts on it: before the settings are
read or repaired and before the history is written. Until that is decided only the soft locks of pages 4 to 6 are held
back; if the record is wrong, they are set and it is erased.

- Once the marker is no longer as it was burned, the secret can't be read and the check isn't asked for:
  that page was already being shredded.
- Once the new secret exists, the old record no longer fits it, and is erased. By then nothing was left to do.
- **An open board** has no such protection after step 1, since its key was in flash. A forged record there can
  erase the settings, which a cable can do anyway, and the card.
- **Where the secret survives (dev-1),** a record copied from an interrupted shred could be used again later.

## 6. The card

| Card | After `shred` | After `shred full` |
|---|---|---|
| Encrypted | Its headers are overwritten. An old copy inside the card opens nothing without the owner and root secrets. Whoever wrote down the key shown at `sd format` could still decrypt anything the erase left | The same, with everything the card lets us reach overwritten |
| Plain | Erased. **The card may keep old data** where only its controller sees it, and a cheap one may not erase at all | Overwritten, except the blocks the card holds in reserve |

A memory card can't be made to prove that it forgot. For data that matters: use an encrypted card, destroy
the written key with it, and destroy a plain card by hand.

## 7. What it can't do

- Reach cards that aren't in the slot, backups, mail on its server, or copies of files.
- Withdraw what others trust. Afterwards, change the Wi-Fi password, and remove the board's keys from the machines,
  WireGuard peers and mail accounts that accept them.
- Prove itself to someone far away (§4).
- Stop someone who cuts the power in the first half second. Whatever is left then goes at the next start, unless
  they never start the board and read the flash chip instead.

## 8. What it costs

- **A stolen root key can now destroy the board's data** and take it off the network until somebody goes there. Until
  now such a key couldn't reset a board ([design.md](design.md#who-may-change-what-root-and-the-console-usersmd)). List
  root's keys with that in mind.
- **It is the one command that writes OTP without somebody at the board.** What it may write is only the
  root secret's page, the next blank one, and those pages' locks. K §4's table gets that row.
- **A sector of flash** for the record, 4 KB less for the image.
- There is no way back, and no undo in the first seconds either.

## 9. To confirm

1. The boot ROM accepts a raw write of 0xffffff over rows written with error correction.
2. The record's place: a tenth sector from the end of flash (`FLASHLAYOUT_LOWEST_OFFSET` moves down). Whether the
   Pico 2 W's largest image still fits. Older firmware doesn't know the record: a board put back on it mid-way
   doesn't resume.
3. How long the card's erase takes, and whether real cards read back empty: tried so far on a model
   only (ext4.md §5.8).
4. That nothing writes a setting or a log line after step 2.
5. What a power cut in the middle of an OTP write leaves in a row.

## 10. Testing

- **On the host:** all steps over models of flash, OTP and card, with the power cut after every write
  and erase, then a restart. At the end none of the original secrets may be found in any of them. Also a
  forged record, a board with a locked page, no blank page, no card, a busy card, and a card pulled half way. A secured
  board must end with a console that `setup` runs on, unless it was told to lock.
- **On an open board,** with a card that may be lost: from the console, and over SSH. It loses its settings, so it
  needs the user's yes.
- **On dev-1,** last, after K's tests: everything but overwriting the secret, which its burned lock prevents.
  Its page 6 is still blank: with the new lock byte a second secret could be tried there, if the
  firmware is told to pass over page 5. To be decided with the test.

## 11. Steps

1. The new page state and lock byte, before any new board is burned.
2. The flash and card part, from a login, with the record and resuming. Refused on a secured board until 3.
3. The OTP part with the new secret, once key mode exists.
4. `shred full`.
