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
| 6 | Stopping it | *Recommended:* not possible once the serial is typed. A power cut only delays it |

## 3. The command

- **`shred plan`** changes nothing. It lists what would be destroyed, what can't be, and about how long it takes.
- **`shred`** and **`shred full`** print the same list, then ask for the board's serial.

```text
root@sos# shred
This destroys, for good:
  settings, passwords, keys, users, the SSH host key and the history
  the root secret in OTP page 4
  the SD card: 59.5 GB, encrypted (erased; 'shred full' also overwrites it, about 9 hours)
Not reached: cards that aren't in the slot, and copies made earlier.
The board leaves the network and doesn't come back until it is set up on its console.
Type this board's serial to start:
```

- **A login only:** refused from a script, a cron task, `sh`, a pipe or a background job.
- **Nothing holds it up:** an update on trial, a card job, an open editor or another root's question is ended, not waited for.
- **A closed connection doesn't stop it** once the serial is in.

## 4. What it destroys, in order

What opens the most goes first, so that being cut off early still destroys nearly everything.

**At once, in the running system.** A flash sector takes about 50 ms to erase
([ota.md](../design/ota.md) §4), so this is about half a second and a few card writes:

1. The flash root secret's sector is erased, and a **shred record** written in its place. On an open board that
   is the root secret gone; on a secured one the sector was empty. From here every start goes on with the shred.
2. Both copies of the identity record (owner secret, console password, SSH host key), then of the
   system and network records, the wrong-password count and the history. No setting can be saved any more.
3. The card is taken from whatever uses it, its key forgotten, and on an encrypted card both headers (sectors 0 and 4096)
   overwritten.
4. The caller is told what is done, for at most 2 seconds, and the board restarts. Destroying comes first: a dead
   connection can't delay it.

**After the restart,** with the console only, as in key mode (K §4), but asking nothing:

5. The root secret's OTP page (§5).
6. The PSRAM and the unused SRAM are filled with zeros: a restart doesn't clear them.
7. The update area's copies and record, and flash outside the two firmware slots.
8. The whole card with the card's erase command, minutes at most; then sectors spread over it are read
   back and the report says how many still held something. With `full`, every sector is overwritten first with
   random bytes.
9. The record is changed to "done", with the result of each step, and the board restarts, as new.

The console shows the steps and the LED has a pattern of its own. The report is shown there until the
board is set up. **A remote root sees steps 1 to 4 only:** the network's settings are gone by
then. The rest can be checked only at the board.

**Resuming.** Each step can be done again without harm. At every start a record that isn't "done" sends the
board back to step 2. If the card is gone by then, the report says so.

## 5. The root secret

Everything SOS seals comes from the root secret, so destroying it ends every copy of the flash made
earlier too. OTP bits can't be cleared, but they can all be set: `shred` writes 0xffffff, raw, over the secret, its chaff,
its check and its marker, in that order, and reads them back.

- **The page must be writable by Secure code.** Today the burn locks it Secure read-only for good
  (`ROOTBURN_LOCK_BYTE`), and nothing can then overwrite it. Recommended for new boards: that lock stays open in OTP
  (byte 0x3c, not 0x3d), still inaccessible to the bootloader and to Non-secure code, and guarded by the
  soft locks of K §3. Once shredded, the page is locked read-only.
- **What that gives up:** code that gets past the soft locks could destroy the secret. It couldn't read it
  any more easily than now.
- **A board burned before, dev-1 among them, keeps its secret.** `shred plan` says so. The owner secret in
  flash is still destroyed, and the cards' key needs both. What stays open: someone with an earlier copy of
  the flash who also gets the secret out of the chip.
- **A new state for a page:** all of those rows set means shredded, and it is passed over like a
  spent one. Today it would count as damaged and end the search (`core/roototp.h`).
- **A secured board needs a new secret afterwards.** `secure` makes one in the next page. For that it has
  to run on a board that has secure boot but no root secret (K §5 refuses that now). With three pages, a board can be
  shredded and used again twice.

**The record can't be forged to destroy the secret.** Someone with a cable can write flash. So the record
carries an HMAC under a key derived from the root secret at boot. Step 5 checks it first, and leaves the
secret alone if it is wrong. Once the secret is partly overwritten the check can't pass any more, and isn't
asked for: a page that is partly 0xffffff was already being shredded.

## 6. The card

| Card | After `shred` | After `shred full` |
|---|---|---|
| Encrypted | Its data key is gone from the card. Whoever wrote down the key shown at `sd format` could still decrypt anything the erase left | The same, with everything the card lets us reach overwritten |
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
  root secret's page and that page's lock. K §4's table gets that row.
- There is no way back, and no undo in the first seconds either.

## 9. To confirm

1. The boot ROM accepts a raw write of 0xffffff over rows written with error correction.
2. The record's place: the flash root secret's sector (`FLASHLAYOUT_ROOT_OFFSET`). Older firmware has to take it
   for damage, and not make a new secret over it.
3. How long the card's erase takes, and whether real cards read back empty: tried so far on a model
   only (ext4.md §5.8).
4. That nothing writes a setting, a log line or a history record after step 2.

## 10. Testing

- **On the host:** all steps over models of flash, OTP and card, with the power cut after every write
  and erase, then a restart. At the end none of the original secrets may be found in any of them. Also a
  forged record, a board with a locked page, no card, and a card pulled half way.
- **On an open board,** with a card that may be lost: from the console, and over SSH. It loses its settings, so it
  needs the user's yes.
- **On dev-1,** last, after K's tests: everything but overwriting the secret, which its burned lock prevents.
  Its page 6 is still blank: with the new lock byte a second secret could be tried there, if the
  firmware is told to pass over page 5. To be decided with the test.

## 11. Steps

1. The new page state and lock byte, before any new board is burned.
2. The flash and card part, from a login, with the record and resuming.
3. The OTP part, once key mode exists.
4. `shred full`.
