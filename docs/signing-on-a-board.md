# Signing firmware on a board

For you, with a SOS board that has a card, and no PC with picotool at hand. It makes a signing key, signs a build's
`sos.bin` with it and installs the result. The reasons are in the [design note](design/signing.md), every option in
`man signkey`, `man sign` and `man verify`. On a PC the build signs by itself ([development.md](development.md#signed-builds)).

**Before you start:**

- For a board that matters, don't do this on that board. Sign on another one and copy the image over. Whoever gets into a
  board that keeps a key it trusts can make firmware for it.
- After its first signed image, `update install` on a board takes only images signed with the same key. The way back is USB.
- This turns no secure boot on, and writes nothing that can't be undone.

## 1. Make the key, once

As root, so that no program another user starts can read it:

```text
root@sos# signkey new sos-sign.pem
sos-sign.pem: a new signing key, readable by you alone
  key hash   <64 digits>
```

**Stop if** it says that the card isn't encrypted, unless you accept that whoever has the card has the key.

Copy the key somewhere safe, now. It can't be made again:

```sh
scp root@<device-ip>:sos-sign.pem .
chmod 600 sos-sign.pem
```

**You have a key already?** Copy it the other way, then `chmod 600 sos-sign.pem` on the board. `signkey sos-sign.pem` prints its hash:
the same as `tools/make-sign-key.sh` printed.

## 2. Sign

Copy the build's `sos.bin` to the board, then:

```text
root@sos# verify sos.bin
root@sos# sign sos.bin sos-signed.bin sos-sign.pem
sos.bin: SOS v0.3.0, for a Pico Plus 2 W with an Adalogger, not signed
sos-signed.bin: signed with <64 digits>, and checked
```

**Check** that the version and the board are the ones you mean. The image may be for another kind of board than the one that signs.

**Stop if** `sign` says that the image names no board: `update install` won't take it.

## 3. Install

On this board, or on another one after copying `sos-signed.bin` there:

```text
root@sos# verify sos-signed.bin
root@sos# update install sos-signed.bin
```

`verify` ends with what `update install` would do. **Stop if** it says "would refuse it": the reason follows. The usual one is a
board whose firmware is signed with another key, which takes this image only over USB (`tools/flash.sh`).

The board restarts on trial, and keeps the new firmware after a minute if all is well (`man update`).

## If something goes wrong

| It says | Do |
|---|---|
| `others can read this private key` | `chmod 600 <key.pem>` |
| `<out>.part: exists` | an earlier `sign` was cut off by a power cut, or it is another file of yours: look, then `rm` or `mv` it |
| `sealed again by picotool` | sign the `sos.bin` as the build made it, not one that `picotool seal` has changed |
| `came out wrong, and was dropped` | nothing was written. Run it again; if it repeats, `health full` |
| `damaged: its hash is wrong` | copy the image again |
