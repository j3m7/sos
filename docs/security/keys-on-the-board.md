# Securing a board from its own console: design change

Status (2026-12-27): **written, all but `secure usb-off`, and not in everyday firmware yet.** Every boot locks OTP (§3).
Key mode and the commands are only in builds with `-DSOS_PERMANENT_COMMANDS=ON`, until their permanent writes have
been tried on a board that may be lost; host tests cover them so far
([#1814](https://github.com/j3m7/sos/issues/1814)). No runbook uses them yet. It will
replace [decision 12](decisions.md#12-code-that-writes-otp) and change the production column of
decisions 1 to 4 and 11. How things work today is in [design.md](design.md).

## 1. The problem

- **A leaked signing key can't be revoked from the board.** The remedy in the
  [production runbook](production-runbook.md) is a `picotool` write of `BOOT_FLAGS1.KEY_INVALID`
  over USB. Once the pages are locked as proposed in decision 11, `picotool` can't make that write
  either; only a signed image made for the purpose could, and there is none.
- **A lost or revoked key can't be replaced.** The plan marks slots 2 and 3 invalid.
- **Securing a board is long and done by hand:** two images, and permanent writes typed one at a
  time, where a wrong key hash leaves a dead board.

The aim: root, at the board, decides which keys it trusts, with nothing but a terminal. One signed
release image secures an open board and looks after its keys afterwards.

## 2. Decisions

Taken by the user on 2026-12-26 (the second half of row 9 on 2026-12-27), for a production board:

| # | Question | Answer |
|---|---|---|
| 1 | Who may revoke a boot key | Root, permanently, without another computer's tools (§7) |
| 2 | Who may add one | Root, with the approval of a key the board already trusts (§6) |
| 3 | Which image writes OTP | The release image, in key mode only (§4). The burn image goes |
| 4 | Slots 2 and 3 | Left blank, for keys added later |
| 5 | The key pages | Read-only to the USB bootloader for good; open to Secure code in OTP, and locked by SOS at every normal boot (§3) |
| 6 | Checking the key's fingerprint | Always. The board can't do it for you (§5) |
| 7 | A board with one key | Allowed, with a warning |
| 8 | Debug port (decision 1) | Off for good |
| 9 | USB bootloader (decision 2) | Kept by `secure`. With firmware that has `update`, root may turn it off for good later, as a choice of its own (§9) |
| 10 | `DISABLE_WATCHDOG_SCRATCH` (decision 3) | Not set by firmware that has `update`, which needs what it turns off (§8). Set by firmware without: such a board can never have `update` afterwards |
| 13 | What decides both (2026-12-27) | Whether the build has `update`, not the board. Only the Plus 2 W's has it today; a smaller Pico 2 W build with it is planned for the permanent tests |
| 11 | A board that already has secure boot (2026-12-27) | `secure` adds the steps that are missing, and nothing else (§5) |
| 12 | The root secret's page (2026-12-27) | Its Secure lock stays open in OTP on new boards, so that `shred` can overwrite it ([shred.md](shred.md) §5) |

**Added 2026-12-27, not written yet:** `secure` also arms the glitch detector in OTP (decision 5), before step 7 of §5
closes page 1; and a production board's chip is an A4.

## 3. Locks: what replaces decision 12

Decision 12 keeps OTP writing code out of everyday firmware, so that a bug can't reach OTP. Here
the hardware refuses the write instead. Each OTP page has a lock for Secure code and one for the
bootloader, in OTP for good, and an `SW_LOCK` register that tightens the lock until OTP is next reset.

- **Every normal boot** sets `SW_LOCK` to Secure read-only on every page, before any record is
  read from flash and before USB input, the network or core 1 start. The root secret's page still
  goes on to inaccessible, as today. Reads work as before, so `bootkey`, `version` and `health` don't change.
- **All pages, not only the keys':** a page's lock also guards its own lock word (datasheet §13.5.4), so
  a bug can't shut a page for good either.
- **It also sets `BOOTDIS.NEXT`,** in the OTP and the POWMAN registers. A reset of OTP reopens soft
  locks, and Secure code could combine one with a boot vector to run before SOS locks them again.
  `BOOTDIS` makes the boot ROM ignore such vectors; the datasheet gives it for this purpose.
- **SOS reads the registers back.** If a lock didn't take, it logs an error and `health` fails.
- **In OTP,** `secure` makes pages 1, 2 and 3 bootloader read-only and leaves their Secure lock open.
  That is what lets key mode write and `picotool` not. Page 0 is read-only from the factory and
  can't be locked further. Lock word 62 is made bootloader read-only too: on an A2, erratum E15
  makes the boot ROM apply it to the lock words of pages 0 to 31.

**How far this goes.** Against a bug that writes where it shouldn't, `SW_LOCK` is enough. Against an
attacker who runs code with full privileges, it needs `BOOTDIS` too. Tried on dev-3, an A4 (§11,
item 1): a restart into code in RAM is refused with it and works without it, and `update` isn't disturbed.
`update` works with it on an A2 as well (dev-2, a Pico 2 W with secure boot off).

**One exception:** code with full privileges could ask for a `shred`, and so for a boot that destroys the board's data or
the board ([shred.md](shred.md) §5). It can't use that to read a secret or add a key.

**Firmware that is signed but doesn't set the locks** gets around all of it. Any release from before
this change is such firmware, and rollback protection is off (decision 8). So a production board's
key must never have signed an older release, or the burn image.

## 4. Key mode

Key mode is a boot in which the console is the only way in and the locks of §3 are held back. It
isn't "console-only setup" ([decision 9](decisions.md#9-settings-from-a-file-over-usb)), which is a
permanent marker.

1. Root types `secure`, `secure usb-off`, `bootkey add` or `bootkey revoke <slot>` on the console. Over SSH they are
   refused, as `setup` is.
2. The board keeps a one-time request and restarts. The request names the command and slot, nothing
   else; it is cleared when read, and doesn't survive a power cut.
3. The board starts without Wi-Fi, SSH, the web server, cron, scripts, native programs, core 1 or
   the card. Only the pages this command writes stay unlocked: 1 and 2 for `bootkey add`, 1 for
   `bootkey revoke` and `secure usb-off`. For `secure`, 1 to 6, 62 and 63: the lock words lie in the last two, and an A2's
   boot ROM looks at the locks of those pages when it writes one (erratum E15). With secure boot on already, 4 to 6 stay locked. For `secure` on an open board the root secret's page isn't made
   inaccessible at the end of boot either, or an interrupted run couldn't see how far it got.
4. It asks for root's password if one is set, counting wrong ones as the login does (#82). It shows what
   it will write, and asks for the confirmation of §5 to §7 or §9.
5. It asks for the BOOTSEL button to be held, as `rootsecret burn` does. The button is asked for
   only now: held during the restart, it would start the bootloader.
6. It writes, reads back, says what it did, and restarts, once the button is let go: held during the
   restart it would start the bootloader. With nothing typed for 5 minutes, after five wrong passwords or after
   Ctrl-C, it restarts having written nothing.

It answers on USB only, not on the UART console, where a terminal that goes away can't be noticed. How it ended,
and how many passwords were wrong, is in the log of the next start.

It has a loop of its own, not the shell, so none of the shell's commands exist in it. A terminal that goes away and comes
back is asked for the password again.

**The request is not a permission.** Whoever plants one takes the board off the network for 5
minutes, no more.

**The button is what a computer can't fake.** The console runs over USB, so a compromised computer
can type the commands and learn the password. It can also show false text: use one you trust.

**The password and the button don't stop someone who has the board.** With a cable they can erase
the settings, and with them the password, and set their own. So neither may be all that guards a
command that could open the board's secrets: that is why `bootkey add` needs more (§6).

**The writer has a list of rows per command,** as `rootburn_board.c` has, and refuses every other:

| Command | May write |
|---|---|
| `bootkey add` | One blank slot's rows; `KEY_VALID` for that slot; `KEY_INVALID` for a slot that went wrong |
| `bootkey revoke` | `KEY_INVALID` for the slot named |
| `secure usb-off` | The three `DISABLE_BOOTSEL_*` bits of `BOOT_FLAGS0` |
| `secure` | The rows of §5; with secure boot on, only those of steps 4 to 7 |

## 5. `secure`: an open board becomes a secured one

`secure plan` works in a normal boot, writes nothing, and lists every step as done, to do, or in the
way. By then the root secret's page can't be read, so for that step it reports what boot found.

**On a board that already has secure boot,** as dev-1, secured by hand, `secure` adds what is missing of steps 4 to 7 and
nothing else: never a key (`bootkey add` asks for an approval, §6) nor a root secret. It asks for root's password and the
button, and shows the missing steps instead of fingerprints. It refuses if the running image's key isn't valid in OTP or if there is no
root secret in OTP, and says so if nothing is missing. A development key is refused here too, but for a test build
(`SOS_TEST_COMMANDS`), which dev-1 needs.

**It comes before `setup`.** Moving the root secret to OTP changes every derived key, so settings,
SSH host key and encrypted cards made before it no longer open. On a board that has settings it
says so and asks for the password.

**The board checks** that:

- the running image is signed, and the signature verifies over the image in flash;
- its key isn't one of the public development keys in `keys/`;
- no slot holds a valid key other than the image's and the spare given: one that someone put there before;
- each hash, read back from OTP, equals the one computed from the key.

**You check the fingerprints.** `secure` shows the running image's key hash and the spare's. Compare
them with those written down where the keys were made, then type the board's serial. The board can't do
this: an image an attacker signed also verifies against its own key. For the same reason the first
image must be flashed from a machine you trust, since a false one could imitate all of this.

**The spare key** goes in during the same run, with the proof of §6. Without one, `secure` warns that
losing the only key means no new firmware ever, and that a leak leaves nothing to change to.

The writes, in order. Each is read back before the next:

| # | Write | Runbook step |
|---|---|---|
| 1 | The root secret, with its chaff, marker and locks (`rootburn_run()`, with the Secure lock left open: byte 0x3c) | 3.2 |
| 2 | The key hashes into slots 0 and 1 | 4.1 |
| 3 | `KEY_VALID` for the slots written | 4.2 |
| 4 | Firmware without `update` only: `BOOT_FLAGS0.DISABLE_WATCHDOG_SCRATCH` | 4.4 |
| 5 | The console-only marker | 4.6a |
| 6 | `CRIT1.DEBUG_DISABLE` | 4.6 |
| 7 | Bootloader read-only for pages 1, 2 and 3, and lock word 62 | 4.8 |
| 8 | `CRIT1.SECURE_BOOT_ENABLE`, after checking once more that the image verifies and that the slot with its key's hash is valid and not invalid | 4.7 |

- **Step 4.3 goes:** slots 2 and 3 stay blank. Step 7 is then not optional: with a blank slot and an
  open page 2, anyone with a cable can add a key of their own.
- **Secure boot is last,** so until then a mistake leaves a board that still starts.
- **What isn't here can't be added over USB later.** After step 7 `picotool` can't write page 1, and
  `secure` adds only its own steps. Turning the bootloader off has its command (§9); rollback
  protection (8) would need one in a later release, and so would the glitch detector bit (decision 5) on a board
  secured without it.
- **Practise getting back through BOOTSEL first** (4.6b), as the run doesn't stop for it.

**If the run is cut short,** run `secure` again. It reads what is there: a step that is complete is
passed over, one that is partly written and can be completed is completed (OTP bits only go from 0
to 1), and anything else stops the run with its row. A key slot that can't be completed is marked
invalid and the next is used. The root secret keeps its own rules ([design.md](design.md#writing-it-the-burn-image-87)):

- a failed write is a stop for a person to look into, never a retry;
- a power cut leaves the page spent and **not yet locked**. The next run locks it before anything else;
  don't leave the board alone until then;
- a power cut during the marker's write can leave it damaged. That board can't be secured any more.

**Afterwards** the board starts into `setup`, with the network off until root has a password. Until
then, whoever has the console can make the board theirs, so do it straight away.

## 6. `bootkey add`: trust another key

**Why root alone can't add a key.** Whoever has the board and a cable can become root: copy the
flash, erase the settings, set a password. If root could add a key, they would add theirs, run their
own firmware, read the root secret and open the copy. So the board also asks for the **approval** of
a key it already trusts. Nobody gains by that who couldn't sign firmware for it before.

It also asks for a **proof** that somebody holds the new key's private half, so that a mistyped hash or
a key nobody has can't take a slot. Both are signatures over the same line of text, made on the
offline machine, beforehand if you like:

```sh
HASH=$(openssl ec -in sos-boot2.pem -pubout -outform DER | tail -c 64 | sha256sum | cut -d' ' -f1)
printf 'SOS: board %s may trust boot key %s\n' "$SERIAL" "$HASH" > add.txt
openssl ec -in sos-boot2.pem -pubout -outform DER | base64 -w0       # the new public key
openssl dgst -sha256 -sign sos-boot2.pem add.txt | base64 -w0        # the proof: the new key
openssl ec -in sos-boot1.pem -pubout -outform DER | base64 -w0       # the approving public key
openssl dgst -sha256 -sign sos-boot1.pem add.txt | base64 -w0        # the approval: a trusted key
```

The approving public key is needed because OTP holds only hashes of keys. Each is pasted at the prompt as one line. The board makes the text itself, from its serial and the
key it was given. The text has no random part: used again, it can only add the same key to the same
board, which is refused as already there. The check is `k256_verify()`, which `update install` uses,
plus a small parser for the two DER forms.

- The approving key's hash must be in a slot that is valid and not invalid.
- It refuses a development key, a key already in a slot (revoked ones too), and a board with no blank slot.
- **After a power cut,** run it again with the same key. A slot marked neither valid nor invalid is
  completed if each of its rows is blank, partly written towards this hash, or equal to it. Proof and
  approval are asked for again.
- It shows the fingerprint; you type its first 8 digits.
- It writes the hash, reads it back, and only then sets `KEY_VALID`.
- It works on a secured board that has a root password.

`secure` takes the spare key with the proof only: the board is still open, and you compare both
fingerprints.

**Four slots are all a board ever has.** Two are used by `secure`, so two can be added later. A
revoked slot can't be used again. If the only valid key is lost, no key can be added.

## 7. `bootkey revoke <slot>`: stop trusting a key

It sets the slot's `KEY_INVALID` bit in the three copies of `BOOT_FLAGS1` (two of three count). It
refuses unless:

- secure boot is on, and the running image is signed with a **different** key that is valid, so the
  last good key and the key in use can't be revoked;
- the slot holds a key: a blank slot can't be revoked, so blank slots can't be used up this way;
- the running image is confirmed, not on an update's trial. The image to fall back to may be signed
  with the key being revoked;
- you type the first 8 digits of the key's hash.

It says when the other firmware slot holds an image signed with that key: it won't start any more.
Installing the current release again replaces it. With the USB bootloader off (§9) it refuses until
that is done, since the other slot is then the only way back.

**When a key leaks**

| Step | Slot 0 | Slot 1 | Slot 2 |
|---|---|---|---|
| Before | valid, in use | valid, spare | blank |
| Install a release signed with key 1, restart, confirm it | valid | valid, in use | blank |
| `bootkey revoke 0` | revoked | in use | blank |
| `bootkey add` a new spare, approved by key 1 | revoked | in use | valid, spare |

Revoke first, then add: the leaked key works until it is revoked, and it could approve a key too. So
look at `bootkey` afterwards, and revoke any key you don't know. For a key that is lost, not
leaked, the order is the same and there is no hurry.

**Someone who has the board can revoke too,** by erasing the settings and becoming root. They can't
revoke the key of the image that is running, but with a cable they choose that image:

- with only images signed by the key in use, they can destroy the spare;
- if they have any image signed with the spare, they can run that and revoke the owner's main key. **So
  the spare signs no image until it is needed.**

Either way the board still starts and no secret is given away. That is the price of letting root
revoke without an approval.

**Revoking doesn't undo what was done with the key.** Firmware signed with it that already ran on the
board could read the root secret or write OTP. If that may have happened, the board isn't to be
trusted again.

**`bootkey` alone** shows the keys, as today, to any user and over SSH. New with these commands: it names the blank
slots, so that you see how many keys can still be added, and says which keys are public development keys. The
chip holds only fingerprints, so which one is the spare is written down where the keys are kept.

## 8. Flashing a secured board

Flash isn't locked by any of this. An image signed with any valid key can be installed; one with
another key is refused.

| | Over USB | `update install` |
|---|---|---|
| **Plus 2 W** | `picotool load -f`, `just flash`, or the BOOTSEL button | works |
| **Pico 2 W** | hold BOOTSEL while plugging in, then `picotool load` | there is none |
| **Wrong key** | written, but doesn't run | refused before anything is written |

**Why firmware with `update` leaves `DISABLE_WATCHDOG_SCRATCH` off.** The flag makes the boot ROM ignore every
special restart, and `update install` and `update back` start the new image with one (`FLASH_UPDATE`,
[ota.md](../design/ota.md)). Decision 3 was taken before there was an `update`. The cost: erratum E20
stays open on an A2, to someone who has the board and glitching equipment. An A2 has other
glitch attacks that nothing closes (E16, E24); an A4 has none of the four.

## 9. `secure usb-off`: no USB bootloader, for good

Optional, and only in firmware that has `update`: without it a board could never get new firmware again. That is the
Plus 2 W's today, and any Pico 2 W build that gets `update`. The
console isn't affected. The bootloader is the chip's own program; the console over the same cable is SOS's.

It sets `DISABLE_BOOTSEL_USB_PICOBOOT_IFC`, `DISABLE_BOOTSEL_USB_MSD_IFC` and `DISABLE_BOOTSEL_UART_BOOT`,
in all three copies of `BOOT_FLAGS0`, and reads them back. Run again after a power cut, it completes them.

**What it buys**

- Nobody can erase, copy or replace the flash with a cable alone; they have to get at the flash chip.
- It closes errata E20 and E21 on an A2, which go through the bootloader, and `update` keeps working.

**What it costs**

- `update install` is the only way to change the firmware, and it reads the image from the SD card. A board
  whose card or card slot fails keeps its firmware for ever.
- **A release whose `update` or card support is broken ends updates for good:** the trial confirms it all
  the same, since it tests neither ([ota.md](../design/ota.md) §6).
- **If no slot starts, the board is dead.** After an update into slot B is confirmed, slot A is erased,
  so every other update leaves one image and nothing to go back to. Confirming also has a moment in
  which no slot starts until SOS repairs a sector (ota.md §7); a power cut there can't be put right over USB any more.
- A forgotten console password can't be got around by erasing the settings. Root over SSH still works
  with a key on the board, but `passwd` is refused there.

It refuses unless:

- the board is secured, has a root password, and runs firmware with `update`;
- the running image is confirmed, not on trial;
- both slots hold an image whose signature verifies, with a key that is valid and not invalid;
- neither has its trial flag set: an update that was given up keeps the flag, and the boot ROM never
  starts such an image by itself;
- each image's `SOS-UPDATE` record names this board and carrier, at a level that can confirm itself;
- you type the board's serial.

Because of the erased slot A, that holds only while slot A runs after an update into it. So run it right
after such an update.

**Once the bits are set, SOS ignores requests to restart into the bootloader.** The SDK's USB console
does that for `picotool -f` and for a port opened at 1200 baud. With no bootloader the chip would stop
until its power is cycled, and any program on the connected computer could cause it.

**Use it late:** once updates have worked on that board, one to a release signed with the spare among
them. That image exists from then on, so §7's caution about the spare applies: whoever can load it
can revoke the main key. After `usb-off` that takes `update` or the flash chip.

`bootkey add` still needs its approval: rewriting the flash chip erases the password as a cable did. The
BOOTSEL button still confirms key mode's commands, since SOS reads it itself. Held while the board starts, it
leaves the board stopped until it is started again without it.

## 10. What it costs

- **Adding a key takes a trip to the offline keys.** Root decides, but can't do it alone.
- **Someone who has the board can revoke a key for good,** the spare as a rule (§7).
- **Code that writes OTP is in every release image,** behind the locks of §3 instead of absent.
- **A permanent write now has a command,** so it has to be hard to do by accident: the restart, the
  typed serial or digits, and the button are for that.
- Flash and RAM: not measured.

## 11. To confirm before it is built on

Except for item 1, read in the datasheet or the SDK, not tried on a chip:

1. **`BOOTDIS` and `update`: they go together.** On dev-3 (RP2350 A4, ROM 4, 2026-12-27) every restart
   reopened the soft locks. With `BOOTDIS.NEXT` set, a watchdog restart to a vector in RAM was ignored and SOS
   started as usual; without it that code ran, with pages 1 and 62 open. `update install` started its
   image on trial with it set, although the datasheet's boot sequence (§5.2) reads as if it wouldn't. The same
   day `update` worked with it on dev-2, an A2, with secure boot off. Not tried: a restart to a vector in RAM on an A2, and a
   boot vector in the POWMAN registers.
2. With a page bootloader read-only and its Secure lock open in OTP, Secure code can still program it,
   and `picotool` can't.
3. `SW_LOCK` at Secure read-only makes the boot ROM's `otp_access` fail for a write, and nothing SOS
   or the boot ROM does in a normal boot needs one.
4. The boot ROM accepts completing a partly written error-corrected row; if not, the slot is given up.
5. Where the request of §4 is kept. Watchdog scratch 0 to 3 are the fault record's and 4 to 7 the boot
   ROM's.
6. On a Pico 2 W, that step 4 leaves the fault record working (to-confirm 2 in
   [decisions.md](decisions.md#to-confirm)).
7. With the Secure lock open in OTP, the root secret's page can be overwritten in key mode and in no other boot. On
   dev-1 the lock is already burned.
8. Reading the BOOTSEL button while SOS runs: settled for a Plus 2 W. On dev-3 (2026-12-27) key mode saw it
   up, held and let go, and the board then started normally. On a Pico 2 W only the burn image's use of it is known.
9. After `secure usb-off`: `FLASH_UPDATE` restarts still work, and a start with the button held does no harm,
   and what the boot ROM does when asked for the bootloader.

## 12. Testing

- **On the host:** the steps of all four commands against the model of OTP that `rootburn` has, in
  which bits are never cleared, with a power cut after every single write and a second run after
  each. Also the refusals (an approval by a revoked or unknown key, or for another board or key; revoking a blank slot; each one
  of §9), the
  row lists, and the DER parser (a fuzz target).
- **On an open board, writing nothing:** the locks at boot, a refused write of 0, key mode's prompt,
  its timeout, and `secure plan`.
- **On dev-1, given up for it** (the user, 2026-12-27), once, together with a `shred` command that destroys
  all data on the board ([shred.md](shred.md), a draft). Permanent, so it starts only on the user's word.

What dev-1 can show. It is a Pico 2 W (A2) that already has a root secret, secure boot, and the two
public development keys in slots 0 and 1; slots 2 and 3 are blank:

| Part | On dev-1 |
|---|---|
| `bootkey add` into slots 2 and 3, with throwaway keys that aren't public | yes |
| `bootkey revoke`, and an image with the revoked key not running | yes |
| Page locks against `picotool`, with SOS still writing | yes, pages 1 and 2 (3 is locked already) |
| `shred`, then `shred lock`, the last test: the board never starts again ([shred.md](shred.md)) | yes, but for overwriting its root secret |
| `DISABLE_WATCHDOG_SCRATCH`, the console-only marker, debug off | yes, by `secure` finishing the board, in a test build |
| `secure` from a blank board, first write to last | **no** |
| `update install` from one key to another, and `secure usb-off` | **no,** its firmware has no `update`; a Pico 2 W build that has it could show both |

**A disposable board first** (the user, 2026-12-27): all of it in order on a blank Pico 2 W, with a build that has
`update` by leaving out other features. `secure`, `bootkey add` and `revoke`, signed updates, one signed with the revoked
key, `secure usb-off`, `shred`, `shred lock`. The writes to dev-1 wait for that. What it can't show is the Plus 2 W's own
build, flash and chip version: one last run on a spare Plus 2 W, before a production board is secured. Host tests also stand in for a power cut on real OTP.

## 13. Steps

1. The locks of §3 at every boot, with their `health` check. Useful by itself.
2. Key mode, with nothing in it but the prompt and its timeout.
3. `bootkey revoke` and `bootkey add`.
4. `secure` and `secure plan`; the burn image goes.
5. `secure usb-off`.
6. dev-1, with `shred`; then the production runbook written anew around `secure`.
