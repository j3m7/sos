# Signing firmware on a board

For you, with a SOS board that has a card, and no PC with picotool at hand. It makes a signing key, signs a build's
`sos.bin` with it and installs the result. The reasons are in the [design note](design/signing.md), every option in
the manual pages ([signkey](../man/signkey.txt), [sign](../man/sign.txt), [verify](../man/verify.txt)). On a PC the build signs by itself ([development.md](development.md#signed-builds)).

**Before you start:**

- For a board that matters, don't do this on that board. Sign on another one and copy the image over. Whoever gets into a
  board that keeps a key it trusts can make firmware for it.
- Without secure boot, a board that runs a signed image takes only images signed with the same key by `update install`. The
  way back is USB. A board with secure boot takes, and starts, only images signed with a key in its boot key slots.
- Installing on a board (step 3) needs a Pico Plus 2 W (the Pico 2 W's `pico2w-ota` build isn't built or tested for now). A Pico 2 W can make keys, sign and
  check, but has no `update install`: its firmware goes in over USB.
- Over SSH, root's shell starts in `/root`, where `scp <file> root@<device-ip>:` puts files. **On the console, type `cd` first** to get there.
- This turns no secure boot on, and writes nothing that can't be undone.

## 1. Make the key, once

As root, so that no program another user starts can read it:

```text
root@sos# signkey new sos-sign.pem
sos-sign.pem: a new signing key, readable by you alone
  key hash   <64 digits>
```

**Stop if** it says that the card isn't encrypted, unless you accept that whoever has the card has the key. The key is on the
card by then: `rm sos-sign.pem`, set up an encrypted card (`man sd`), and make a new key. Don't use the first one: `rm` doesn't wipe it.

Copy the key somewhere safe, now. It can't be made again:

```sh
scp root@<device-ip>:sos-sign.pem .
chmod 600 sos-sign.pem
```

**You have a key already?** Copy it the other way, then `chmod 600 sos-sign.pem` on the board. `signkey sos-sign.pem` prints its hash:
the same as `tools/make-sign-key.sh` printed.

## 2. Sign

Copy the build's `sos.bin` to the board, with the colon at the end:

```sh
scp sos.bin root@<device-ip>:
```

Then, on the board:

```text
root@sos# verify sos.bin
root@sos# sign sos.bin sos-signed.bin sos-sign.pem
sos.bin: SOS v0.3.0, for a Pico Plus 2 W with an Adalogger, not signed
sos-signed.bin: signed with <64 digits>, and checked
```

**Check** that the version and the board are the ones you mean. The image may be for another kind of board than the one that signs.

**Stop if** `sign` says that the image names no board, and you want to install it with `update install`, which won't take it. A standard Pico 2 W
image always says so; signed, it goes in over USB.

**`WARNING: this board trusts this key`** comes when the board already runs firmware signed with this key, or has it in a boot
key slot. The image is signed all the same. It means what "Before you start" says: for a board that matters, keep the key elsewhere.

## 3. Install

On this board, or on another one after copying `sos-signed.bin` there:

```text
root@sos# verify sos-signed.bin
root@sos# update install sos-signed.bin
```

`verify` ends with what `update install` would do. **Stop if** it says "would refuse it": the reason follows. The usual one is
another key. A board without secure boot then takes the image over USB (`tools/flash.sh`; if your `boards.conf` lists the board's keys, this
one must be among them). A board with secure boot doesn't start it at all: sign with a key it trusts.

The board restarts on trial, and keeps the new firmware after a minute if all is well (`man update`).

## If something goes wrong

| It says | Do |
|---|---|
| `others can read this private key` | `chmod 600 <key.pem>` |
| `<out>.part: exists` | an earlier `sign` was cut off (power, or the card pulled), or it is another file of yours: look, then `rm` or `mv` it |
| `sealed again by picotool` | sign the `sos.bin` as the build made it, not one that `picotool seal` has changed |
| `came out wrong, and was dropped` | nothing was written. Run it again; if it repeats, `health full` |
| `exists; not replaced` | choose another name, or `mv` the old file. Don't remove a key that a board's firmware is signed with |
| `damaged: its hash is wrong`, or `verify`'s `hash: incorrect` | copy the image again |
