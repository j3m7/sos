# Signing firmware on the board: design note

Status (2026-12-29): **built, and tried on both boards (§11).** The user asked for a board that makes a signing key, signs a
`sos.bin` with it and checks signatures, in the standard image, with wolfSSL patched so that the curve stays out of
TLS, and with keys and images that the PC's tools take and make too. The rest of §2 was recommended here, and taken with the user's go-ahead to build it. It
builds on [ota.md](ota.md) §8 and changes what that section says about wolfCrypt's curve.

## 1. The problem

`update install` takes only an image signed with the running firmware's key, if that is signed. Today the key is a file
on a PC, and `picotool` signs with it at the end of a build. A board can check a signature (`src/core/k256.c`)
but can't make a key or a signature.

The goal: a board does all three, and **its files and the PC's are the same files.** A key made on either side signs on
both, and an image signed on either side is accepted by both. One limit: on the PC an image is signed from its
`sos.unsealed.elf`, as the build does, never from a finished `.bin` (§6.1).

| Made by | Used by |
|---|---|
| `signkey new` on the board | `picotool seal --sign`, `SOS_SIGN_KEY`, `openssl` |
| `tools/make-sign-key.sh`, `openssl` | `sign` on the board |
| `sign` on the board | `picotool info`, the boot ROM, `tools/flash.sh`, `update install` |
| a signed build, `tools/release/seal.sh` | `verify` and `update install` on the board |

**Not in it:**

- **Writing OTP.** Trusting a key for secure boot stays with `secure` and `bootkey add`
  ([keys-on-the-board.md](../security/keys-on-the-board.md)).
- **Building.** The PC that builds the image is trusted as today. A signature says who approved an image, not
  that it is good.
- **Other files.** `sign` takes SOS images only.

## 2. Decisions

| # | Question | Answer |
|---|---|---|
| 1 | Where it is | **Taken:** the standard image of both boards. No build option. A build without a card leaves it out: it has no files |
| 2 | The curve's code | **Taken:** wolfCrypt's, patched so that TLS and certificates can't use it (§4) |
| 3 | The files | **Taken:** those of the PC's tools: a PEM key, and the image as `picotool` signs it |
| 4 | Protecting the key | *Follows from 3:* the file's mode, and the card's encryption. `picotool` can't open a key with a password, so the file has none (§5) |
| 5 | Who may sign | **Taken:** whoever can read the key file, as on a PC. A console-only rule would protect nothing: who can read the file can copy it and sign elsewhere |
| 6 | What checks a signature | **Taken:** `k256.c`, as today, also straight after signing. It shares no curve code with the signer |
| 7 | A key this board trusts | **Taken:** allowed, and `sign` and `signkey` warn each time the key is the running image's or in a valid boot key slot (§8) |
| 8 | An image with a second block, from `picotool seal` on a `.bin` | **Taken:** refused, with a message of its own (§6.1) |

## 3. The commands

| Command | Does | On the PC |
|---|---|---|
| `signkey new <key.pem>` | makes a key, 0600, and prints its hash. Never replaces a file | `tools/make-sign-key.sh <key.pem>` |
| `signkey <key.pem>` | prints a key's hash, as `bootkey` and `boards.conf` have it | `openssl ec ... \| sha256sum` |
| `signkey public <key.pem>` | prints the public key as PEM | `openssl ec -in <key.pem> -pubout` |
| `sign <in> <out> <key.pem>` | writes a signed copy (§6) | `tools/release/seal.sh <unsealed.elf> <key.pem> <outdir>` |
| `verify <file> [<key.pem>]` | checks an image (§7), and that this key signed it. A public key will do | `picotool info -b <file>` |

`sign` takes its files in `picotool seal`'s order. A key file named `new` or `public` is given as `./new`.

```text
root@sos# signkey new sos-sign.pem
sos-sign.pem: a new signing key, readable by you alone
  key hash   91c2e04d...
Back it up: a board that trusts only this key takes no other firmware.
root@sos# sign sos.bin sos-signed.bin sos-sign.pem
sos.bin: SOS v0.3.0-12-g3deb7df34a01, for a Pico Plus 2 W with an Adalogger, not signed
sos-signed.bin: signed with 91c2e04d..., and checked
root@sos# update install sos-signed.bin
```

- **Any user,** on the files they may read and write. They ask nothing, so they work in scripts too.
- **Apps in Lua and C** get no call for it. They can read a key file only if it is theirs to read, as any file.
- **The log** (`auth`) records each key made and each signature: the user, the key's hash, the image's version and hash.

## 4. The curve, without TLS

wolfCrypt has secp256k1 behind `WOLFSSL_CUSTOM_CURVES` and `HAVE_ECC_KOBLITZ`. Those two also make TLS offer the
curve, and make certificates with curve parameters of their own acceptable. So **neither is defined.** A patch to one file,
`wolfcrypt/src/ecc.c`, adds the curve under a macro of ours, `SOS_ECC_SECP256K1`, in three places:

1. **The curve's entry in `ecc_sets[]`,** after P-256's, so that P-256 stays the default for 32 bytes. Its OID is `NULL`, its OID
   length and sum 0: only code that asks for it by its number (`ECC_SECP256K1`) or its name finds it.
2. **Doubling a point** (`_ecc_projective_dbl_point()`), which otherwise assumes that the curve's *a* is -3. Here it is 0.
3. **The check that a point is on the curve,** for the same reason.

The OID is what keeps it out: certificates and encoded keys name a curve by OID, and wolfCrypt looks it up in this table.
TLS's own lists of curves are compiled only under the two options that stay off.

The patch goes in as `src/tls/patches/wolfssl-ecc-k1.patch`, with a line in `cmake/wolfssl_patch.cmake`. As for
`internal.c`, a wolfSSL update that changes `ecc.c` stops the build until the patch is made again.

**Tried on 2026-12-29**, main 3deb7df34, wolfSSL v5.9.6, the Plus 2 W's release build:

| | Both options on | This patch |
|---|---|---|
| Image | +2,240 B | **+1,080 B** |
| Static RAM | 0 | 0 |
| `ecc_key`, `DecodedCert` | 4 B larger each | unchanged |
| wolfSSL and wolfSSH objects that differ from today's | not compared | **1 of 156:** `ecc.c` |

So every object but `ecc.c` is today's, byte for byte. `ecc.c` itself serves TLS and SSH too: its doubling and its point check gain a
branch, which P-256 and P-384 don't take where wolfCrypt has its faster code for them. On a PC, with the patched file and a small
configuration of its own:

- 200 keys made and 200 hashes signed, each accepted by `k256_verify()`, and refused with one bit of the hash changed;
- a secp256k1 public key in DER refused, and so were P-256 and secp256k1 keys and certificates with explicit parameters;
- a certificate with a named secp256k1 key parses, as it does today, but its curve is unknown, so its key can't be loaded.

**What the isolation rests on:** `wc_ecc_get_oid()` refuses a sum of 0 before it looks, and `wc_ecc_get_curve_id_from_oid()` passes over a `NULL` OID. A look-up
by name (`wc_ecc_get_curve_idx_from_name()`) does find the curve. In TLS only the OpenSSL-style curve list uses that, which SOS doesn't build.

**These stay as tests:** those two rules, the lookups and refusals above on the host, a TLS handshake whose ClientHello doesn't list group 22,
and an `#error` in `user_settings.h`, which every file that uses wolfSSL reads, if either option is defined.

**Timing.** The generic code is built with `ECC_TIMING_RESISTANT`: a ladder for the multiplication, and a blinded inverse for the
nonce. That is wolfCrypt's claim, not measured here. `k256.c` takes no such care, so it never sees a secret.

## 5. The key file

**What is written:** what `openssl ecparam -name secp256k1 -genkey -noout` writes, and so `tools/make-sign-key.sh`: PEM
with the label `EC PRIVATE KEY`, unencrypted, lines of 64 characters. The DER inside is always 118 bytes, and only the
private number, X and Y vary. So it is written from a template.

**wolfCrypt's own encoders and decoders are never used for these keys.** They go wrong without an error. Both were seen:

- `wc_EccKeyToDer()`, with no OID in the curve's table (§4), succeeds and writes a key with an empty curve name, which nothing can read;
- `wc_EccPrivateKeyDecode()` succeeds on a secp256k1 key in PKCS#8 and takes it for a P-256 key. It does that without the patch too.

**What is read:**

| Form | From | `picotool` 2.3.1 |
|---|---|---|
| `EC PRIVATE KEY` | `signkey new`, `openssl ecparam -genkey -noout` | takes it |
| the same after an `EC PARAMETERS` block | `openssl ecparam -genkey` | takes it |
| `PRIVATE KEY` (PKCS#8) | `openssl genpkey`, `openssl pkcs8` | takes it |
| `PUBLIC KEY` | `openssl ec -pubout`, `signkey public` | not for signing; here for `verify` and to print a hash |
| a key with a password | `openssl ec -aes256` | refuses it; `sign` too, saying so |

The parser is our own and small, for these DER forms with this curve's name and nothing else. It works out the public key from the
private one and refuses a file in which they don't match. A file without its public half, as `openssl ec -no_public` writes, is taken:
nothing is missing. (`picotool` 2.3.1 crashes on one.) A compressed public half is refused, with the command that rewrites it: `openssl ec -in <key.pem> -conv_form uncompressed -out <new.pem>`.

**Tried on 2026-12-29:** a key made by the patched wolfCrypt and written with the template. `openssl ec -check` calls it valid, and
OpenSSL's own encoding of it is the same file, byte for byte. `picotool` signed with it, and with the other two private forms, and its signatures verify.

**Making it:** `wc_ecc_make_key_ex()` with the board's random generator, refused if the generator's health checks have failed. The file is created
0600 and synced. SOS's own copies of the key are in internal RAM (`HEAP_INTERNAL`) and wiped after each use. The card's block cache may hold
the file's blocks until they are reused, on the Plus 2 W in the PSRAM, a chip of its own that can be probed ([psram.md](psram.md) §3.3).

**Keeping it:**

- **It isn't sealed to the board.** That is what makes it a file for the PC. Whoever can read it has the key: root, its
  owner, and anyone with the card if the card isn't encrypted. `signkey new` warns on a plain card.
- **A backup is a copy:** `scp root@<device-ip>:sos-sign.pem .` It then outlives a failed card, `config reset`, which locks an encrypted card, and `shred`.
- **A private key that others can read** (any mode bit for group or others) is refused by `sign`, as `ssh` does. `signkey` and `verify`
  take it, with a warning. `scp` from a PC may give a file
  such a mode: `chmod 600` puts it right, and the message says so.
- **Deleting it** is `rm`. As with any file, its blocks may stay on the card.

## 6. `sign`: what is written

Signing changes only the image's last block. For the image tried, everything before it was the same in the unsigned
build and in the one `picotool` signed, and the file grew by 152 bytes (the block from 92 to 244).

The input must have the shape `updimg_parse()` accepts. The new last block, in this order:

| Item | Value |
|---|---|
| start marker | as before |
| IMAGE_TYPE | `0x18210142`: with the extra security bit |
| VECTOR_TABLE | `0x203`, `0x10000000` |
| ENTRY_POINT | `0x344`, then the image's words 1 and 0 |
| LOAD_MAP | as before, each entry's storage offset 20 less: the item now starts 5 words later |
| HASH_DEF | `0x01000247`, then the number of the block's words up to and including this one |
| SIGNATURE | `0x01002109`, X, Y, r, s, big-endian |
| HASH_VALUE | `0x94b`, the SHA-256 |
| last item, link, end marker | the new count of words; the link as before |

The hash is over every byte before SIGNATURE. This was tried with a script: its file differed from `picotool`'s, made from
the same build with the same key, only in the 64 bytes of r and s, and both `picotool info` and `updimg_parse()` accept it.

**An image that is signed already** is signed again: `sign` says whose signature it replaces. Its VECTOR_TABLE and ENTRY_POINT
are there, so its offsets stay.

**The steps,** as a job in small steps, like `update install`:

1. Read the file through: its shape, its hash, its version and its `SOS-UPDATE` record. Refuse a damaged one, one on trial, and one that
   would no longer fit (below).
2. Read the key, check it, and say what is being signed.
3. Copy the image up to its last block into a temporary file beside `<out>`, hashing it for the signature. The old last block is read
   and hashed too, but not written: the hash of the whole input must be step 1's again, so a file changed in between is refused.
4. Build the block, sign, wipe the key.
5. **Check with `k256_verify()` before the signature is written.** A wrong one is dropped, never written or shown: a faulty signature
   can give the key away. `picotool`'s signatures need the same check (#325).
6. Write the block, sync, then read the file back and check it as `verify` does. Only then rename it to `<out>`.

`<out>` must not exist, which also keeps it from being `<in>`. Ctrl-C, a full card or a card that is taken out leaves no `<out>`.
The temporary file is `<out>.part`, named by `partname.h` and made 0600. One that is there already is someone's file, as for `cp` and `fetch`
([files.md](../files.md)): `sign` refuses with `exists (move or remove it)`. It removes its own when it fails. After a power cut or a pulled card that
stays, and holds no secret. The file gets a new file's mode just before the rename (`fs_take_mode()`).

**Whether it fits** can't come from `SLOT_SIZE`, which is this build's own slot. A small table has the boards by the name in the record, and a host test
compares it with `slots_4mb.h`, `slots_16mb.h` and the stores' sectors:

| The image's record | At most |
|---|---|
| `pimoroni_pico_plus2_w_rp2350/...` | 4,096 KB |
| `pico2_w/...` | 2,016 KB |
| none: a standard Pico 2 W's image, or either board's from before 2026-12-23 | 4,056 KB, a Pico 2 W's flash below the stores |
| another board's name | refused |

`sign` and `verify` both parse with the largest limit, 4,096 KB, and compare with the table once they have found the record.

For an image without a record `sign` says that it names no board and that `update install` won't take it. **Don't sign an old release with a key that a
secured board trusts:** firmware from before the OTP locks gets around all of them ([keys-on-the-board.md](../security/keys-on-the-board.md) §3).

**The nonce** comes from the random generator, inside `wc_ecc_sign_hash_ex()`. Two signatures with the same nonce give the key away,
so `sign` too is refused if the generator's health checks have failed. wolfCrypt's deterministic nonces would need another option, which
changes `ecc_key` for all of TLS and SSH.

### 6.1 An image that `picotool` signed from a `.bin`

Every SOS `.bin` is sealed with a hash already. `picotool seal` doesn't replace that block, it appends a second one (#333). Tried:
`picotool` calls the result verified, and `updimg_parse()` refuses it (`UPDIMG_SHAPE`).

The same happens without a signature: `picotool seal --hash` on a `.bin` appends an unsigned block.

That stays so (decision 8). `update install` takes one shape because the boot ROM acts on items that no hash covers (ota.md §8), and
a chain of blocks is what that rule is for. `sign` and `verify` recognise the case and say what to do:
"sealed again by picotool: seal sos.unsealed.elf instead, or use 'sign' on the original".

`updimg_parse()` answers `UPDIMG_SHAPE` for every wrong shape, so this is a check of its own, after it: the block that the first one links to is well formed
(`updimg_block_len()`), it ends before the file does, and another start marker follows directly. It reads from that block on, not the file's last 640 bytes: three
seals made 824 bytes of blocks.

## 7. `verify`

```text
alice@sos> verify sos-signed.bin
SOS v0.3.0-12-g3deb7df34a01, for a Pico Plus 2 W with an Adalogger
hash:       verified
signature:  verified
key:        91c2e04d... (all 64 digits)
            the running firmware's, in boot key slot 0
this board: 'update install' would take it
```

- **"verified" and "incorrect"** are `picotool info -b`'s words for the same two checks.
- **The key is named** when it is the running image's, one in a boot key slot, or a public development key, which gets a warning: anyone
  can sign with those. With `<key.pem>`, another key's signature fails.
- **An unsigned image** has a verified hash, and `verify` says that nothing vouches for it.
- **The last line** is `updrules_key()` and `updrules_kind()`, the rules `update install` follows. A build without `update`
  leaves it out.
- **It fails** (its status, for scripts) for a wrong hash or signature, or no image. With `<key.pem>` it also fails for an unsigned one.
- **It takes `sos.bin` only,** in the one shape of ota.md §8. `picotool` also reads `.elf` and `.uf2`, and images of other shapes; those are refused here
  as not the shape of a SOS image, not as badly signed.

## 8. What it protects, and what it doesn't

| Who | Can they sign? |
|---|---|
| Root, over SSH too, and so a stolen root SSH key | **Yes,** and they can take the key away |
| Root's `sh` scripts and scheduled lines | **Yes,** with nobody there: they have root's rights |
| Programs in C that root starts | **Yes,** and they can send the key away: they have root's rights |
| Lua scripts that root starts | Not with root's key: they run as "nobody" |
| Apps that another user starts | **Yes, with that user's keys:** they run as the user, and can send a key away. So make keys as root |
| Another user | Not with root's key: 0600. If they may `sudo` ([sudo.md](sudo.md)), yes |
| Someone with the card | Not if it is encrypted. If it is plain, **yes** |
| Someone with the board, secure boot off | **Yes, with effort:** what opens the card is in flash, readable with a cable |
| Someone with the board, secured | Not by reading flash, if its boot keys are private. A board that trusts the public development keys, as dev-1, runs anyone's firmware: **yes** |
| Code running with full privileges on the board | **Yes** |

It is as safe as the same file on a PC, no safer. The gain is that no PC is needed.

**A board that keeps a key it trusts itself loses what the signature was for:**

- **Updates:** ota.md's decision 7 lets root update over SSH because an attacker needs root's SSH key *and* the signing key. With the
  signing key on the board, root's SSH key is enough, from anywhere.
- **The root secret:** with secure boot on, firmware they sign starts, and can read it. Whatever it protects is then theirs, and the board can't be trusted
  again, even once the key is revoked ([keys-on-the-board.md](../security/keys-on-the-board.md) §7).
- **More keys:** `bootkey add` asks for a trusted key's approval because root alone must not be able to add one (§6 there). Whoever has the
  file can make that approval. They still need the console and the BOOTSEL button to use it.

So for a board that matters, sign on another one and copy only the image and the public key. `sign` and `signkey` say so whenever they are given such
a key (decision 7).

**It doesn't meet [decision 4](../security/decisions.md#4-signing-keys).** A production key is made away from the development
machine, never on one where AI sessions run, and has an offline backup. A board that agents reach over USB or SSH fails that, on the network or not. A separate
board that only you ever connect to could meet it. Whether it may is a decision of its own, not taken here.

**The first signed image commits a board.** An open board with an unsigned image takes any signed one. From then on
`update install` takes only that key's, so every later build has to be signed with it, on either side. The way back with secure boot off is USB
(`tools/flash.sh`).

## 9. What it costs

| | |
|---|---|
| Image, Plus 2 W | 20.2 KB for all of it |
| Image, standard Pico 2 W | 23.6 KB: `updimg.c`, `updrules.c` and `k256.c`, built before only with slots and a card, are now in every build with a card |
| Image, `pico2w-ota` | 16.9 KB |
| Static RAM | none |
| Heap for one call, most | 32 KB on both boards, in SRAM (the trial on a PC had 6.5 KB); 46 KB for `sign`, with its files |
| Stack of core 0, most | 2.7 KB of its 8 for the calls alone, interrupts included; 4.3 KB with `sign`, `verify` and SSH |

**Measured on 2026-12-29** with `k1time 20`, twice, on release images at 150 MHz: the longest time that core 0 was held.

| | Pico 2 W | Plus 2 W |
|---|---|---|
| making a key | 386 ms | 246 ms |
| the public half | 387 ms | 246 ms |
| a signature | 389 ms | 246 ms |
| `k256_verify()` | 421 ms | 195 ms |

- **So nothing is split:** no call takes 500 ms.
- **A whole `sign`** took 21 s on a Pico 2 W for an image of 2.6 MB, and 9 s on a Plus 2 W for one of 2.0 MB. Pings every 0.2 s all came
  back meanwhile, the slowest after 66 ms.
- **Time mattered most.** One `sign` has four long calls on core 0, and nothing else runs during each: the public key from the private one, the
  signature, and `k256_verify()` twice (§6, steps 5 and 6). Each is a step of the job of its own.
- **If one had taken longer than 500 ms,** wolfCrypt's multiplication would have been split into steps, which is a larger patch. Core 1's runner isn't an easy way out: a card job
  allocates nothing there ([card-jobs.md](card-jobs.md) §4) and wolfCrypt allocates throughout, the random generator answers only on core 0, and
  `sign` would be refused while a script runs.
- **The smallest room** is the `pico2w-ota` build's: 1,948 KB of 2,016 with this, on 2026-12-29.

## 10. Tests

- **Host:**
  - the block builder against images `picotool` signed, with one load map entry and two, unsigned and signed before;
  - a card error, a full card and Ctrl-C at every step: never an `<out>`;
  - a signature broken on purpose before step 5: nothing written;
  - an image `picotool` sealed from a `.bin`, once and three times, signed and with a hash only: refused, with §6.1's message; other wrong shapes: refused without it;
  - the size table: a `pico2w-ota` image just below and just above 2,016 KB, signed by the Plus 2 W's build, and an unknown board;
  - the key file: each form of §5, written by OpenSSL and read here, and ours read by OpenSSL; another curve's key, one with a password,
    one whose public half is another's, one cut short, one without its public half, one with it compressed, Windows line ends;
  - signatures against OpenSSL, both ways; §4's tests.
- **Fuzzing:** `fuzz_updimg` also gives each image it accepts to the block builder. The result must parse. The key file's
  parser gets a fuzzer of its own.
- **`tools/features.sh`** signs each image it builds with the host's build of the same code and has `picotool` check it, and the other way round, from
  the unsealed ELF, so that a `picotool` that changes either format is noticed. The second sealing goes through `tools/seal-check.sh`, since `picotool` writes a bad signature
  now and then (#325).
- **On boards:** sign on one, install on the other kind and on the same; with a key made there and with one from
  the PC; pings during a signature; heap and stack peaks.

## 11. Steps

Each is a pull request that leaves `main` working.

| # | What | Done when |
|---|---|---|
| 1 | The patch, its tests, and a test command that times a key and a signature | **Done:** both boards measured, and the multiplication needn't be split (§9) |
| 2 | `verify`, with the reader of key files (which needs step 1's curve), §6's size table, and the sources moved to every build with a card | **Done:** it names each kind of key, and said what `update install` then did, in the host tests and on both boards |
| 3 | `signkey` | **Done:** `picotool` signed with a key from each board, and `signkey` prints the hash that openssl gives |
| 4 | `sign` | **Done:** a Plus 2 W installed an image that a Pico 2 W signed, and the other way round; each kept it after its trial |
| 5 | man pages, a runbook, and the notes this changes: ota.md §8, "Signed builds" in development.md, `k256.h`'s comment | **Done** |

Step 2 is useful by itself: it needs no key made on a board.

## 12. Open

1. Whether a production key may be made on a board of its own that no agent's machine is ever connected to (§8).
2. Whether `bootkey add`'s proof and approval should be made on a board too. The text they sign isn't an image, so it would be
   a command of its own. With the PEM file, `openssl` on a PC does it today.
