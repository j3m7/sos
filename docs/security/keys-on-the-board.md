# Securing a board from its own console: design change

Status (2026-12-26): **proposal. Nothing here is built, and no runbook uses it yet.** It would
replace [decision 12](decisions.md#12-code-that-writes-otp) and change the production column of
decisions 4 and 11. How things work today is in [design.md](design.md).

## 1. The problem

- **A leaked signing key can't be revoked from the board.** The remedy in the
  [production runbook](production-runbook.md) is a `picotool` write of `BOOT_FLAGS1.KEY_INVALID`
  over USB. Once the pages are locked as proposed in decision 11, `picotool` can't make that write
  either, so nothing could.
- **A lost or revoked key can't be replaced.** The plan marks slots 2 and 3 invalid.
- **Securing a board is long and done by hand:** two images, and permanent writes typed one at a
  time, where a wrong key hash leaves a dead board.

The aim: root, at the board, decides which keys it trusts, with nothing but a terminal. One signed
release image secures an open board and looks after its keys afterwards.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | Who may revoke a boot key | **Taken** (the user, 2026-12-26): root, permanently, without another computer's tools |
| 2 | Which image writes OTP | *Recommended:* the release image, in key mode only (§4). The burn image goes |
| 3 | Slots 2 and 3 | *Recommended:* left blank, for keys added later (§6) |
| 4 | OTP pages 0 to 3, 62 and 63 | *Recommended:* read-only to the USB bootloader for good, writable by Secure code in OTP, and locked by SOS at every normal boot (§3) |
| 5 | Checking the key's fingerprint | *Recommended:* always. The board can't do it for you (§5) |
| 6 | A board with one key | *Recommended:* allowed, with a warning |
| 7 | Debug port, USB bootloader, glitch detector bit | **Open:** decisions 1, 2 and 5. This draft turns debug off, keeps the bootloader and leaves the glitch bit alone |

## 3. Locks: what replaces decision 12

Decision 12 keeps OTP writing code out of everyday firmware, so that a bug can't reach OTP. Here
the hardware refuses the write instead. Each OTP page has a lock for Secure code and one for the
bootloader, in OTP for good, and an `SW_LOCK` register that tightens the lock until the next reset
and can't be loosened.

- **Every normal boot** sets `SW_LOCK` to Secure read-only on every page, before any record is
  read from flash and before USB input, the network or core 1 start. The root secret's page still
  goes on to inaccessible, as today. Reads work as before, so `bootkey`, `version` and `health` don't change.
- **All pages, not only the keys':** 62 and 63 hold the other pages' lock words, so a bug writing
  there could shut a key page for good.
- **SOS reads the registers back.** If a lock didn't take, it logs an error and `health` fails.
- **In OTP,** `secure` makes pages 0 to 3, 62 and 63 bootloader read-only and leaves their Secure
  lock open. That is what lets key mode write and `picotool` not.

What this doesn't stop: code that is signed but doesn't set the locks. Any release from before this
change is such code, and rollback protection is off (decision 8). So a production board's key must
never have signed an older release, or the burn image.

An attacker who runs code with full privileges in a normal boot can't write OTP: the lock holds
until a reset, and after one only signed code runs. They can ask for key mode, which gets them a
prompt (§4).

## 4. Key mode

Key mode is a boot in which the console is the only way in and the locks of §3 are held back. It
isn't "console-only setup" ([decision 9](decisions.md#9-settings-from-a-file-over-usb)), which is a
permanent marker.

1. Root types `secure`, `bootkey add` or `bootkey revoke <slot>` on the console. Over SSH they are
   refused, as `setup` is.
2. The board keeps a one-time request and restarts. The request names the command and slot, nothing
   else; it is cleared when read, and doesn't survive a power cut.
3. The board starts without Wi-Fi, SSH, the web server, cron, scripts, native programs, core 1 or
   the card. Only the pages this command writes stay unlocked: 1 and 2 for `bootkey`, every page it
   needs for `secure`.
4. It asks for root's password if one is set, counting wrong ones as the login does (#82). It shows what
   it will write, and asks for the confirmation of §5 to §7.
5. It asks for the BOOTSEL button to be held, as `rootsecret burn` does. The button is asked for
   only now: held during the restart, it would start the bootloader.
6. It writes, reads back, says what it did, and restarts. With no answer for 5 minutes, or after
   Ctrl-C, it restarts having written nothing.

**The request is not a permission.** Whoever plants one takes the board off the network for 5
minutes, no more.

**The button is what a computer can't fake.** The console runs over USB, so a compromised computer
can type the commands and learn the password. It can also show false text: use one you trust.

**The writer has a list of rows per command,** as `rootburn_board.c` has, and refuses every other:

| Command | May write |
|---|---|
| `bootkey add` | One blank slot's rows; `KEY_VALID` for that slot; `KEY_INVALID` for a slot that went wrong |
| `bootkey revoke` | `KEY_INVALID` for the slot named |
| `secure` | The rows of §5, and only while secure boot is off |

## 5. `secure`: an open board becomes a secured one

`secure plan` works in a normal boot, writes nothing, and lists every step as done, to do, or in the
way. `secure` refuses if secure boot is on.

**It comes before `setup`.** Moving the root secret to OTP changes every derived key, so settings,
SSH host key and encrypted cards made before it no longer open. On a board that has settings it
says so and asks for the password.

**The board checks** that:

- the running image is signed, and the signature verifies over the image in flash;
- its key isn't one of the public development keys in `keys/`;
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
| 1 | The root secret, with its chaff, marker and locks (`rootburn_run()`, unchanged) | 3.2 |
| 2 | The key hashes into slots 0 and 1 | 4.1 |
| 3 | `KEY_VALID` for the slots written | 4.2 |
| 4 | `BOOT_FLAGS0.DISABLE_WATCHDOG_SCRATCH` | 4.4 |
| 5 | The console-only marker | 4.6a |
| 6 | `CRIT1.DEBUG_DISABLE`, if decision 1 says so | 4.6 |
| 7 | Bootloader read-only for pages 0 to 3, then 62 and 63 | 4.8 |
| 8 | `CRIT1.SECURE_BOOT_ENABLE`, after checking the image and slot 0 once more | 4.7 |

- **Step 4.3 goes:** slots 2 and 3 stay blank. Step 7 is then not optional: with a blank slot and an
  open page 2, anyone with a cable can add a key of their own.
- **Secure boot is last,** so until then a mistake leaves a board that still starts.
- **Step 4.5 (the glitch detector) isn't included.** If decision 5 ends in "yes", it becomes a step.
- **Practise getting back through BOOTSEL first** (4.6b), as the run doesn't stop for it.

**If the run is cut short,** run `secure` again. It reads what is there: a step that is complete is
passed over, one that is partly written and can be completed is completed (OTP bits only go from 0
to 1), and anything else stops the run with its row. A key slot that can't be completed is marked
invalid and the next is used. The root secret keeps its own rules: an interrupted page is spent and
locked, and a failed write is a stop for a person to look into, never a retry.

**Afterwards** the board starts into `setup`, with the network off until root has a password. Until
then, whoever has the console can make the board theirs, so do it straight away.

## 6. `bootkey add`: trust another key

It takes a public key and a **proof** that somebody holds the private half, so that a mistyped hash
or a key nobody has can't take a slot. The proof is a signature over a fixed text with the board's serial:

```sh
printf 'SOS boot key for board %s\n' "$SERIAL" > proof.txt
openssl dgst -sha256 -sign sos-boot2.pem proof.txt | base64 -w0      # the proof
openssl ec -in sos-boot2.pem -pubout -outform DER | base64 -w0       # the public key
```

Both are one line each, pasted at the prompt. The text has no random part, so the proof can be made on
the offline machine beforehand; used again, it only adds the same key to the same board, which is
refused as already there. The check is `k256_verify()`, which `update install` uses, plus a small
parser for the two DER forms.

- It refuses a development key, a key already in a slot (revoked ones too), and a board with no blank slot.
- It shows the fingerprint; you type its first 8 digits.
- It writes the hash, reads it back, and only then sets `KEY_VALID`.
- It works on a secured board that has a root password.

**Four slots are all a board ever has.** Two are used by `secure`, so two can be added later. A
revoked slot can't be used again.

## 7. `bootkey revoke <slot>`: stop trusting a key

It sets the slot's `KEY_INVALID` bit in the three copies of `BOOT_FLAGS1` (two of three count). It
refuses unless:

- secure boot is on, and the running image is signed with a **different** key that is valid, so the
  last good key and the key in use can't be revoked;
- the running image is confirmed, not on an update's trial. The image to fall back to may be signed
  with the key being revoked;
- you type the first 8 digits of the key's hash.

It says when the other firmware slot holds an image signed with that key: it won't start any more.
Installing the current release again replaces it.

**When a key leaks**

| Step | Slot 0 | Slot 1 | Slot 2 |
|---|---|---|---|
| Before | valid, in use | valid, spare | blank |
| Install a release signed with key 1, restart, confirm it | valid | valid, in use | blank |
| `bootkey revoke 0` | revoked | in use | blank |
| `bootkey add` a new spare | revoked | in use | valid, spare |

Revoke first, then add: the leaked key works until it is revoked. For a key that is lost, not
leaked, the order is the same and there is no hurry.

**Revoking doesn't undo what was done with the key.** Firmware signed with it that already ran on the
board could read the root secret or write OTP. If that may have happened, the board isn't to be
trusted again.

## 8. Flashing a secured board

Flash isn't locked by any of this. An image signed with any valid key can be installed:

- **over USB:** hold BOOTSEL while plugging in, then `picotool load`. `picotool load -f` and
  `just flash` can't restart the board into the bootloader any more (step 4). An image with a wrong
  key is written but doesn't run;
- **with `update install`** (Plus 2 W): it already accepts any key valid in OTP and refuses others
  before writing.

## 9. What it costs

- **Root is worth more.** Someone with root's password, the console and the button can add their own
  key and keep the board, whatever is changed later. Before this, that took a cable and open pages.
- **Code that writes OTP is in every release image,** behind the locks of §3 instead of absent.
- **A permanent write now has a command,** so it has to be hard to do by accident: the restart, the
  typed serial or digits, and the button are for that.
- Flash and RAM: not measured.

## 10. To confirm before it is built on

Read in the SDK's register descriptions, not tried on a chip:

1. With a page bootloader read-only and its Secure lock open in OTP, Secure code can still program it,
   and `picotool` can't.
2. `SW_LOCK` at Secure read-only makes the boot ROM's `otp_access` fail for a write, and nothing SOS
   or the boot ROM does in a normal boot needs one.
3. Which permission guards the lock words in pages 62 and 63, and so the order within step 7.
4. The boot ROM accepts completing a partly written error-corrected row; if not, the slot is given up.
5. Where the request of §4 is kept. Watchdog scratch 0 to 3 are the fault record's and 4 onwards the
   SDK's.
6. Step 4 leaves the fault record working (to-confirm 2 in [decisions.md](decisions.md#to-confirm)).
7. Reading the BOOTSEL button on the Plus 2 W; the burn ran on dev-1 only.

## 11. Testing

- **On the host:** the steps of all three commands against the model of OTP that `rootburn` has, in
  which bits are never cleared, with a power cut after every single write and a second run after
  each. Also the refusals, the row lists, and the DER parser (a fuzz target).
- **On an open board, writing nothing:** the locks at boot, a refused write of 0, key mode's prompt,
  its timeout, and `secure plan`.
- **On a board given up for it,** once, with throwaway keys that aren't the public ones: the whole
  of §5; the runbook's attacks; an update from key 0 to key 1, over USB and with `update install`;
  revoke, then an image with the revoked key refused both ways; add. This is permanent and needs the
  user's yes. A power cut on real OTP costs another board, so it stays a host test.

## 12. Steps

1. The locks of §3 at every boot, with their `health` check. Useful by itself.
2. Key mode, with nothing in it but the prompt and its timeout.
3. `bootkey revoke` and `bootkey add`.
4. `secure` and `secure plan`; the burn image goes.
5. The test board, then the production runbook written anew around `secure`.
