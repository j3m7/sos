# Development setup

[Building, flashing and testing](building.md#setup) covers the default setup: dependencies as
git submodules, the Pico SDK from `PICO_SDK_PATH`, and the board on the same machine. This page
covers optional variations.
Machine-specific values (paths, network, VM names) belong in git-ignored files such as
`local.cmake`, never in the repository. A board's own configuration (Wi-Fi, trusted keys) is
never part of the build: it comes from `setup` on the console or from `provision.conf` (see
[Provisioning](configuration.md#provisioning)). With several checkouts or worktrees, point them
all at one file with `SOS_PROVISION_FILE` in the environment.

## Dependencies outside the repository

wolfSSL and wolfSSH are about 250 MB checked out. Two ways keep them, Lua and zlib out of the
source directory. Either way the build checks each tree against the commit this checkout pins
(the submodule's entry in git's index; `cmake/deps.cmake`), so a pull that updates a library
never builds the version of before without saying so.

**A directory of trees named by commit (`SOS_DEPS_DIR`).** Name a directory on this machine in
`local.cmake`:

```cmake
# local.cmake
set(SOS_DEPS_DIR "$ENV{HOME}/sos-deps")
```

The build then takes each library from `<SOS_DEPS_DIR>/<name>-<commit>` (`wolfssl-e45c9bb894c6`:
the first 12 digits of the pinned commit) and makes that tree the first time it is asked for
(`tools/deps.sh`: a shallow checkout of the one commit, fetched from a submodule checkout on
this machine that is at it, else from the submodule's URL). Nothing is brought up to date by
hand: after a pull that moves a pin, the next build makes and uses the new tree. Checkouts and
worktrees that name the same directory share the trees, and each builds what its own branch
pins, so a branch from before an update and one from after build side by side. To update a
library, stage the new commit (`git update-index --cacheinfo 160000,<commit>,lib/<name>`, or
`git add lib/<name>` with the submodule checked out there) and build. Old trees are never
deleted: remove a `<name>-<commit>` directory by hand when no branch pins it any more.

**A checkout of your own (`WOLFSSL_ROOT`, `WOLFSSH_ROOT`, `LUA_ROOT`, `ZLIB_ROOT`).** To build
from a clone you keep elsewhere (shared with other projects, or with changes to try), name it
in `local.cmake` or with `-D`:

```cmake
# local.cmake
set(WOLFSSL_ROOT "<deps-dir>/wolfssl")
```

It must be a git checkout at the pinned commit: CMake stops when it isn't, naming both commits.
(Before this check a tree left at an older version built without a word whenever the files SOS
patches were the same in both versions.) Moving it to each new pin is up to you.
`-DSOS_DEPS_UNPINNED=ON`, or `set(SOS_DEPS_UNPINNED ON)` in `local.cmake`, builds with it as it
is, to try another version. A tree that isn't a git checkout can't be checked: a warning.

With neither, the submodules in `lib/` are built. A submodule left at another commit than the
pin (a pull without `git submodule update`) is a warning at configure time;
`git config submodule.recurse true` has git move the submodules at every pull and checkout.

A commit can move a pin without changing any file CMake reads, and so can a checkout in a tree
you named, so every build compares the pins, and the commit each tree is at, with what CMake
last saw (the `sos_deps_pins` target). When they differ the build stops and says to build again;
that build runs CMake first. `just build` and `just flash` do the comparison before they build,
so they don't stop.

The Pico SDK is not a submodule, and no commit of SOS pins it beyond the release the build
checks for (2.3.1; another builds with a warning):

```sh
git clone --depth 1 -b 2.3.1 --recurse-submodules --shallow-submodules https://github.com/raspberrypi/pico-sdk.git
# shell profile (or set(PICO_SDK_PATH "<deps-dir>/pico-sdk") in local.cmake, which wins)
export PICO_SDK_PATH="<deps-dir>/pico-sdk"
```

The host tests need **e2fsprogs** on the machine (`pacman -S e2fsprogs`, `apt install
e2fsprogs`), for `e2fsck` and `mkfs.ext4`. Every test over ext4 checks the images it writes with
`e2fsck -fn`, and the shape check's tests make Linux's volumes with `mkfs.ext4`; without either,
configuring `tests/` stops with an error naming the package rather than leaving the ext4 tests
out. CI installs it (`.github/actions/setup/action.yml`).

The SD card driver isn't a submodule: it is a copy in the repository (`lib/sdcard`;
[design/sd-vendor.md](design/sd-vendor.md)), so there's nothing to clone or point at for it. An
`SDCARD_ROOT` left in an older `local.cmake` is ignored.

**A checkout made before the copies (`lib/sdcard` was a submodule until #1187).** If
`lib/sdcard` is populated there, git refuses to check out, pull or merge a commit that has the
copy ("untracked working tree files would be overwritten"). Clear the submodule first:

```sh
git submodule deinit -f lib/sdcard && rm -rf lib/sdcard
```

Going back to a commit from before the copy (when bisecting, for example) leaves the submodule
empty there: run `git submodule update --init lib/sdcard` on that side. Fresh clones are not
affected.

The submodules can then stay uninitialized. zlib isn't optional, though: with `lib/zlib` empty,
`ZLIB_ROOT` must point at a checkout, or the build stops with an error (`cmake/zlib.cmake`). `git submodule status` shows the pinned commits; when they change, check out the
same commits in your copies. `-DWOLFSSL_ROOT=...` on the command line or a git-ignored
`CMakeUserPresets.json` work too. In a clone that keeps the submodules, `lib/zlib` must be
initialized (`git submodule update --init lib/zlib`; `just new-worktree` does it).

## Before a pull request

What to test and when, board runs and merging included, is in [testing.md](testing.md).
`just pr-ready` runs all the checks a broad or risky branch needs, once, after its review and
before its push (a narrow change needs only its own tests and `just lint`; CI runs the rest):

```
PASS  main merged  origin/main 6eefcb1b515b is in my-branch
PASS  host tests build
      test-changed: the ext4 sweeps, by what changed since 6eefcb1b515b:
        test_ext4_cuts: left out
        ...
PASS  host tests run
PASS  just lint
PASS  clang-tidy (changed sources)
PASS  Fortify build
PASS  fuzz programs build (clang)
PASS  features-fast (full no-lua no-mail plus2w full-test release minsize plus2w-release)

pr-ready: ready
```

- **main merged:** whether `origin/main` (fetched first) is in the branch. When it isn't, a
  warning, or a failure on a conflict or when both changed the same file of the firmware or its
  build ([testing.md](testing.md#merging)). It isn't merged for you.
- **host tests** and **just lint**, always: the host tests are built first (`just test-build`),
  then their run, lint and clang-tidy go side by side, each with its own log. The suite's last
  minutes are a few long tests on a few cores, so lint and clang-tidy add no wall time. The slow
  ext4 sweeps run only when the change reaches them ([testing.md](testing.md#the-slow-ext4-sweeps)).
- **clang-tidy** on the C sources the branch changes and those that include a header it changes
  (`tools/tidy-changed.sh`), and on all of them when it changes the tidy setup or a CMake file
  (but not for a suite added to `tests/CMakeLists.txt` or a source to the top `CMakeLists.txt`).
  Skipped when no C source or header changed.
- **Fortify build** and **fuzz programs build**, when `src/`, `tests/`, `config/`, `lib/`, `cmake/` or `tools/host/` changed:
  what CI's Fortify job builds, not run here, each in a directory deleted after.
- **features-fast**, when the branch changes firmware (`src/`, `config/`, CMake files, `lib/`).
  It waits for another run's lock.
- **man archive**, when `man/` changed.

A compiler warning fails every one of these builds, as it does in CI. `just pr-ready --quick`
skips the Fortify, fuzz and feature builds. In a PR's text, write `Fixes #N` only to close an
issue, else `Part of #N`.

A failed step prints the last line of its output and where the full log is. Exit status 0 when
nothing failed. `--no-fetch` compares with the `origin/main` already fetched.

## Worktrees on the local disk

When the checkout is on a shared folder (a VM's virtiofs or 9p share, NFS), compiling from it is
slow: every source and header is read over the share. Measured on the development VM
(2026-11-29, 8 cores, ccache off, debug image): **49 s from the share, 20 s from the VM's own
disk**. Build directories already go to local disk (`tools/build-dir.sh`); `tools/worktree.sh`
puts the worktree's sources and the dependencies there too. The git metadata stays in the main
checkout, which can stay on the share for editing from the host.

Once per machine, say where in `~/.config/sos/worktrees.conf`, then copy the Pico SDK:

```sh
printf 'worktrees=%s/sos-wt\ndeps=%s/sos-deps\n' "$HOME" "$HOME" > ~/.config/sos/worktrees.conf
just sync-deps        # the SDK the main checkout's local.cmake or the environment names, git state and all
```

Per branch:

```sh
just new-worktree my-branch          # <worktrees>/my-branch from origin/main, ready to build
cd ~/sos-wt/my-branch                # or use absolute paths in every command
...
just drop-worktree my-branch         # after the merge: builds, worktree, local branch
```

- `new-worktree` copies the main checkout's `local.cmake` and adds at its end `SOS_DEPS_DIR`
  (the `deps=` directory), the SDK's local copy (`PICO_SDK_PATH`) and an `unset()` of each
  library tree the main checkout's names, so they win. wolfSSL, wolfSSH, Lua and zlib then come
  from `<deps>/<name>-<commit>`, at the commit the worktree's own branch pins
  ([above](#dependencies-outside-the-repository)): no submodule is checked out in the worktree.
  A branch from before `cmake/deps.cmake` doesn't read `SOS_DEPS_DIR`: for one, `new-worktree`
  also names those trees one by one, which stops applying once a merge brings that file.
  `local.cmake` is read before the SDK is imported, so `PICO_SDK_PATH` there works without
  changing the shell profile.
- `drop-worktree` refuses a branch that isn't merged into `origin/main`, and a worktree with
  modified or untracked files (`git status`; ignored files such as build directories and
  `local.cmake` don't count, nor does a submodule checked out in it and left as it was). Add
  `--force` to drop it anyway, losing them.
- `sync-deps` again after the SDK changes. It also makes the libraries' trees for the pins of
  the checkout it is run in, which a build would otherwise make when it first needs them. The
  originals are never changed.
- A worktree made before the trees were named by commit has the paths of unversioned copies
  (`<deps>/wolfssl`) in its `local.cmake`. Once its branch has `cmake/deps.cmake` and pins
  another commit than the copy's, CMake stops and names both: replace those `set(..._ROOT ...)`
  lines with `set(SOS_DEPS_DIR "<deps>")`.
- ccache keys include the dependency paths, so the first builds after moving miss once (about
  30 s instead of 8 s for a debug image); a fully cached build takes the same time either way.
- `tools/worktree.sh where` shows the settings, the SDK path it would copy and where the
  libraries' trees for this checkout's pins are.

## Signed builds

The build can sign the firmware image, which is what a board with secure boot will require
(issue #64). A board without secure boot runs a signed image like any other, so signing can be
on in everyday builds.

For a development board, use the public dev keys in [`keys/`](../keys/README.md)
(`-DSOS_SIGN_KEY=$PWD/keys/dev-INSECURE-1.pem`). They are not secret, so never put their
hashes into a production board's OTP.

Every signed build checks the signature after sealing it (`tools/seal-check.sh`, #325):
picotool 2.3.1's `seal` writes an invalid signature now and then (1 seal in 50 in a test), and
a board with secure boot refuses such an image. If the `.elf`, `.bin` or `.uf2` doesn't verify
(`picotool info -b`), the build seals it again from `sos.unsealed.elf` (a copy of the ELF as
linked, kept before the first seal, since sealing a sealed image adds a second signature block
rather than replacing the first) and makes the outputs again, up to 3 times, and says so (`seal-check: ... sealing again`). If it still doesn't verify, the outputs are deleted
and the build fails; building again links and seals afresh.

For any other board, make a key once, outside the repository, and keep it private (it is a
secp256k1 private key in PEM form). `just make-sign-key [file]` does that
(`tools/make-sign-key.sh`: by default `~/.config/sos/sos-sign.pem`, mode 600, never inside the
tree), prints the key's hash for `boards.conf` and offers to set `SOS_SIGN_KEY` in `local.cmake`.
By hand, it is:

```sh
(umask 077; openssl ecparam -name secp256k1 -genkey -noout -out <keys-dir>/sos-sign.pem)
```

A board can make such a key too, and sign a `sos.bin` with it, without a PC:
[signing-on-a-board.md](signing-on-a-board.md).

Point the build at it with `SOS_SIGN_KEY`, in `local.cmake`, with `-DSOS_SIGN_KEY=...`, or in
the environment (read when CMake configures):

```cmake
# local.cmake
set(SOS_SIGN_KEY "<keys-dir>/sos-sign.pem")
```

A key given on the command line wins over `local.cmake`, for that build directory, so another
key or an unsigned image can be built beside the everyday one without editing anything:

```sh
tools/build-dir.sh build-key2 build-unsigned        # first, as for any build directory of your own
cmake --preset debug -B build-key2 -DSOS_SIGN_KEY=<keys-dir>/other.pem    # signed with another key
cmake --preset debug -B build-unsigned -DSOS_SIGN_KEY=none                 # not signed
```

Run `tools/build-dir.sh <name>` before any `cmake -B <name>` of your own: on a shared folder it
keeps the build directory on this machine's disk ([Build directories](building.md#build-directories)).

CMake says which it is when it configures (`SOS: the image is signed with ...` or `is not
signed`). To see which key an image is really signed with, `tools/flash.sh -n <dir>/sos.bin`
prints the hash of its key and flashes nothing.

`picotool` then hashes and signs the image after linking: `sos.elf`, `sos.uf2` and the `flash`
target are the signed image. Without `SOS_SIGN_KEY` the image is unsigned; CMake prints which it
is when it configures. To check an image:

```sh
picotool info -a build/sos.elf      # look for "hash: verified" and "signature: verified"
```

**Every image is hashed, signed or not** (`pico_hash_binary`, since the `image` health check,
[design/health.md](design/health.md) §9.7). picotool adds a SHA-256 of the image to its
metadata block. So an unsigned image now carries a hash too (`hash: verified` without
`signature:`), and the boot ROM checks it at every reset, on any board: an image whose flash was
damaged after it was written is refused, and the board comes up in the USB boot loader instead
of running damaged code. Reflashing it is the cure. `health full`'s `image` check compares the
running flash with the same hash while the board is up.

- **The key decides who can update a secured board.** Once a board has secure boot enabled, it
  runs only images signed with the key whose hash was written to its one-time-programmable (OTP)
  memory. If that key is lost, the board can never take new firmware; if it leaks, anyone can
  sign firmware for the board. A key used for a real board belongs offline, with a second key
  as a spare. A key made for trying this out on an open board protects nothing and needs no
  such care.
- **The build writes nothing to a board's OTP memory and makes no OTP file.** By default the
  Pico SDK has `picotool` write `sos.otp.json` next to a signed image. That file is not just
  the key's hash: it holds the hash, the "key valid" flag and `crit1.secure_boot_enable`, so a
  single `picotool otp load` of it writes the key **and turns secure boot on, permanently**.
  From then on the board refuses every image not signed with that key. The SOS build switches
  the file off. Securing a board is a separate step with its own written procedure; don't
  improvise it with `picotool seal`, which produces the same file if given a name for it.
- Signing doesn't change what the firmware does: `picotool` adds the signature (and the hash
  every image has) to the image's metadata after the firmware is linked.

## Flashing, and the flash guard

`just flash` builds, shows what the guard says about the image, asks, then flashes it over USB
with `tools/flash.sh` (`ninja flash` runs the same script without asking). On a fresh clone
there is nothing to set up: with no `boards.conf` (below), the image is flashed to the board
that is attached, and the output says that its signature was not checked.

`SOS_FLASH_SERIAL=<serial>` names the board (`version` on its console, or `picotool info`
shows the serial; `just show-connected-boards` lists every board on USB with its serial,
whether it is running or in BOOTSEL, and its console device, without touching it). With a `boards.conf`, a board it lists that is attached is found without
it; with two of them attached, or none, name one. `tools/provision.sh` (`just provision`)
writes to the same board.

A running board is rebooted into BOOTSEL for the load, and picotool looks for it there for about
6 s. A board that takes longer is waited for, up to 20 s more, and loaded then; the output says
so. This needs the board's serial (named, or found through `boards.conf`). Any other failed load
ends the run: it may have written part of the image. `tools/provision.sh` does the same.

A board with secure boot starts only firmware signed with a key whose hash is in its
one-time-programmable memory. Flash it anything else and it doesn't start: it waits in the USB
bootloader until a good image is loaded. That is easy to do by accident from a checkout whose
build isn't set up to sign, or by flashing the wrong one of two boards, so `tools/flash.sh`
refuses first when `boards.conf` lists the keys a board accepts:

- **What is refused** before anything is sent to the board: an image that is unsigned,
  signed with a key `boards.conf` doesn't give for that board, or **whose signature doesn't
  verify** (`picotool info -b` must say `signature: verified`, and `hash: verified` when the
  image has a hash; #325). The message says which, with the hash of the image's key or what
  picotool said. The signature check needs `picotool` installed (flashing does anyway);
  without it the image is refused.
- **A board without a section** in a `boards.conf` that exists is refused: the file is then the
  list of boards this machine flashes. A section with `open = yes` turns the key check off for
  that board; one with neither keys nor `open` accepts nothing.
- **A mistake in the file** (a line it can't read, an unknown field, a board listed twice) is an
  error for every board.
- **A public development key** (`keys/dev-INSECURE-*.pem`) on a board not marked
  `development = yes` gets a warning, and is still flashed: anyone can sign with those keys.
- **`just flash-check`** (`tools/flash.sh -n`) runs every check and flashes nothing.
- **`SOS_FLASH_UNGUARDED=1`** flashes without the key check (the board's other checks still run).
- **What it doesn't cover:** `picotool load` typed by hand, and the key check in
  `tools/provision.sh`, which writes a configuration record and no firmware (it gets the floor
  and slot checks below, not the key check). It trusts the serial it is given: it doesn't ask
  the board which keys it holds.

A board's section can ask for more, checked before anything is sent; the checks live in
[`tools/board/boards.sh`](../tools/board/boards.sh), which `tools/provision.sh` uses as well:

- **`min-image`: a recent enough image.** The image must be built from a commit that contains
  this commit or tag (`git merge-base --is-ancestor`). Firmware older than a stored-format
  change can't read the board's saved configuration and locks the card. The commit is the
  version string the build puts in the image (`cmake/version.cmake`). An image with none, with
  more than one, or with one this checkout doesn't have (`git fetch` first: the refusal names
  the commit) is refused. On such a board a release image (`SOS-VERSION` a release tag
  exactly, #658) must also be what it says: the tag here (`git fetch --tags`), naming the
  image's commit, on `origin/main` (a patch release vX.Y.Z with Z > 0: or on
  `origin/release/vX.Y`). `tools/provision.sh` checks the commit of the tree it builds the
  record from (`HEAD`) instead, with `-n` too, before anything is built.
- **`shared = yes`: the board's slot** (next section), and **no special image**: a burn image
  (`SOS_BURN_IMAGE`, which can write OTP), one with the permanent commands (`SOS_PERMANENT_COMMANDS`) or a console-only-forced one
  (`SOS_FORCE_CONSOLE_ONLY`) is refused, found by the lines `version` prints for them. Both
  options stay in a reused build directory's cache, so a later everyday build there is still
  special. `SOS_FLASH_SPECIAL_IMAGE=1` allows them (the [OTP runbook](otp/dev-1/RUNBOOK.md)).

All these refusals exit 3, and `just flash-check` runs them as well.

To get a key's hash for `boards.conf` without a board:
`openssl ec -in <key>.pem -pubout -outform DER | tail -c 64 | sha256sum`. A refusal also prints
the hash of the key the refused image is signed with.

## Boards and board slots

Teams that share a board, and anyone whose boards have secure boot, describe them in one file
per machine: `${XDG_CONFIG_HOME:-~/.config}/sos/boards.conf` (`$SOS_BOARDS_CONF` if set),
outside every checkout, so that a fresh checkout or worktree is covered too. Nothing about a
particular board lives in the repository. A section per board, by its serial; every field is
optional, and the rest of a line after `#` is a comment:

```
# ~/.config/sos/boards.conf
[0123456789ABCDEF]
name        = bench          # what slots, messages and --board call it (default: the serial)
shared      = yes            # several people or agents use it: the slot applies (default no)
min-image   = v0.3.0         # images must contain this commit or tag (default: no floor)
development = yes            # a public development key is expected here (default no)
key         = <64 hex digits>    # an accepted key's hash, one line per key
key         = <64 hex digits>
host        = sos            # its SSH address, for the board scripts (default: sos)
board       = pico2_w        # its PICO_BOARD (default pico2_w; also
                             #   pimoroni_pico_plus2_w_rp2350)

[FEDCBA9876543210]
name = breadboard
open = yes                   # takes any image: no key check
host = sos2
```

`just setup-boards` writes a board's section by asking (offering the boards on USB and the
development keys by a letter), changes or removes one, and leaves the rest of the file as it
is. A key's hash is the SHA-256 of a public key, what `bootkey` prints on a board and what a
board's OTP holds; the file holds no private key. Raise a shared board's `min-image`, and tell
the people who share it, when a change makes older firmware unsafe on it.
`tools/board/boards.sh list` prints what the file says.

**A new settings format.** Firmware since the change to three settings records
([settings-store.md](design/settings-store.md) §7) can't read what older firmware saved, nor the
other way round. For a board with a `min-image`, `flash.sh` and `provision.sh` refuse either mix-up:
an image that is too old, as always, and a new one as long as `min-image` is a commit from before the
change. To change a board over, in one go:

1. Look at what it will lose: `config`, `wg`, `mail`, `tls roots`, and `sd info` (an encrypted card
   can't be opened afterwards).
2. Raise its `min-image` to the commit you are about to flash.
3. `tools/flash.sh` with the new image, then `just provision-all`.

You should see the settings of the provisioning file in `config`. If you flashed the new image by
mistake with `picotool`, change no setting and don't run `setup`: the old settings are still there, so flash the older image
again.

**The board's type.** `board` names the board as `PICO_BOARD` does (`cmake/board.cmake`):
`pico2_w` when absent, or `pimoroni_pico_plus2_w_rp2350` for the Pimoroni Pico Plus 2 W.
`flash.sh` reads the board an image was built for from its binary info (`picotool info -l`,
`pico_board`) and refuses one built for another type, or one whose board can't be read: a Pico
2 W image on a Plus 2 W would look for its configuration and root secret at the 4 MB mark and
make a second root secret there (docs/design/board-plus2w.md §6.2). It also refuses an `.elf`
or `.uf2` given in place of the `.bin`. `provision.sh` takes the flash size from the type
(4 MB, or 16 MB on the Plus 2 W) and refuses a `-f` that disagrees; `just provision <preset>
<serial> <file>` provisions from the board's own build (`plus2w-release` for the Plus).
`just flash-check-all` checks every build directory against the board found, so on a
`pico2_w` board the `build-plus2w*` directories fail it, as they should. Older checkouts'
`boards.sh` refuse the `board` field: add it to a section only once every
checkout that flashes that board has it.

**The board's address.** The board scripts (`smoke.py`, `mail-test.py`, `echo-latency.py`, `card-bench.py`) take
the board as `--board` (default: the one shared board) and reach it over SSH at its `host`. A
`--host` that differs from the board's own `host` is refused, so a run whose slot was checked on
one board can't go to another. With no `host` the address is `sos`, but only when the file
lists one board or the board is its one shared board; any other board needs its `host` (or a
`--host` each time), since guessing `sos` could send one board's run to another.

**The slot.** A shared board is used by one person or session at a time, for a slot, held
only while a specific test or task uses the board, and released on whatever image that left: the
next holder flashes the one it needs ([testing.md](testing.md#holding-a-board)). `tools/board/lock.sh` keeps the
slot, the queue of those waiting for it, and the history of past slots, so that nobody tracks
them by hand. `tools/flash.sh` and `tools/provision.sh` check it before using a shared board:

- **A person at a terminal** with `SOS_BOARD_WHO` unset gets the slot for the run: `just flash`
  takes it under your login name (`$USER`), flashes, and gives it back, whether the flash
  worked or not. If someone else holds it, it stops before anything is sent to the board and says
  who, and for how long: `bench is held by Worker 4 (12 of 30 min): try later, or
  SOS_BOARD_WHO=<that name>` (exit 3). For longer work (flash, then test), take
  the slot yourself with `lock.sh take` first; a flash then uses it and leaves it yours.
- **Scripts and agents** (no terminal) must hold the slot and say under which name:
  `SOS_BOARD_WHO=<name> tools/flash.sh build/sos.bin`. If nobody holds it, or someone else
  does, flashing is refused with the holder's name. Nothing is taken for them.
- `SOS_FLASH_NO_LOCK=1` skips the slot check, for emergencies, with a loud message.

Every worktree of one clone sees the same slots: they live in the clone's git common directory
(`.git/board-slots/`). Two separate clones that share a board would each keep their own slots,
so set `SOS_BOARD_SLOTS` to one directory in both (`export SOS_BOARD_SLOTS=~/board-slots`) and
every `tools/board/lock.sh` call, and the scripts that check the slot, use that directory
instead. Without `--board`, `lock.sh` works on the one board `boards.conf` lists as shared;
with none or several, name it. `status`, `queue` and `history` are the exception: when the file
lists several boards, without `--board` they show every board, one block each in the file's
order, and a board that isn't shared gets one line, `dev-2: not shared (no slot)`. `status` then
exits 3 when any board is held. With one board listed they show it as before.

```sh
tools/board/lock.sh status          # the holder, the queue, the last releases
tools/board/lock.sh take --who "Build Improvements" --expect 40m --pr 380 --note "smoke run"
tools/board/lock.sh take --who NAME --expect 1h --pr N --note "..." --wait   # join the queue
tools/board/lock.sh release --who "Build Improvements"
tools/board/lock.sh extend --who NAME --expect 20m          # holder: 20 min more from now
tools/board/lock.sh run --who NAME --expect 5m --note flash -- tools/flash.sh build/sos.bin
tools/board/lock.sh queue           # who waits, in order, with estimated starts
tools/board/lock.sh history -n 20   # past slots: who, PR, start, expected, held, how it ended
```

`status` looks like this:

```
bench: held by Binary Pipes, PR #390, since 19:30 UTC (12 min of 45 min expected) - #390 run
waiting:
  1. Build Improvements, PR #393, 10 min expected, queued 19:31 UTC, est. start 20:15 UTC - smoke
recent:
  who                  PR     start        expected   held       ended     note
  Config Store         #370   11-29 19:02  20 min     26 min     released  stage 3 run
```

- **`--expect` is required** for `take` and `run`: how long you expect to hold the board (40,
  40m, 2h, 1h30m). The queue's estimated starts are built from it. Past it, `status` says
  `OVERDUE by <time>`.
- **`--note` is required** for `take` and `run`: the test or task the slot is for. A refresh of
  your own slot (`take --refresh`, `run` while you hold it) keeps its note when none is given.
- **One job per slot.** A `take` by the slot's holder is refused (exit 5, "already yours"), with
  or without `--wait`: a second job under the same name would share the board with the first
  (#706). Use `extend` for more time or a new note, or `take --refresh` to rewrite the PR, note
  and expected time of a slot you hold (its start is kept; exit 3 when it isn't yours). Run
  separate jobs one after the other, or under separate names.
- **The queue is first come, first served.** `take --wait` joins it, and a free slot goes to
  the first waiter (checked every 30 s). A waiter that is stopped (Ctrl-C), or whose process is
  gone, leaves the queue. A `take` without `--wait` while others wait is refused (exit 3);
  `--force` goes ahead of the queue, but never takes a slot someone holds. A person's
  `just flash` doesn't jump the queue either: with others waiting for a free board, it stops.
- **Estimated start**: when the holder's expected time ends (or now, if it's past), plus the
  expected times of those ahead in the queue.
- `take` exits 3 when the board isn't free for you, and shows why. `release` exits 4 if the slot
  isn't yours. `--force` frees it anyway, for example a slot left behind by a session that
  ended: ask its owner first.
- `run` holds the slot only while the command runs, and releases it on HUP, INT or TERM too.
  When you already hold the slot, `run` refreshes it, runs the command and leaves it yours.
- **Every release is logged** (`.git/board-slots/<board>.log`, the last 500): who, PR, note,
  start, end, expected time, and how the slot ended (`released`, `forced`, or `signal` for a
  `run` stopped by a signal).

Only `tools/flash.sh` and `tools/provision.sh` check the slot. A terminal or `picotool` typed by
hand still reaches the board.

### This project's shared board: dev-1

The project's own development board, dev-1 (serial F94525FD61D9A1CC), is shared by the people
and agent sessions working on SOS. Its section, on the machine it is attached to:

```
[F94525FD61D9A1CC]
name        = dev-1
shared      = yes
min-image   = 23c3531
development = yes
key         = e2f7cff033600f5ab00e33b6f891a0ff6e635ad0f2088613ca8b71b5f56d0d51   # dev-INSECURE-1, boot key slot 0
key         = b97c0fd7efb68937e733c4916b44ce4f940141c4e6ecc90994c941f396d7c910   # dev-INSECURE-2, the spare, slot 1
```

Its floor's history (the floor was the file `tools/board/min-image` in the repository from
059eca84, 2026-11-29, until boards.conf replaced it):

- 23c3531, set 2026-11-29: config stage 2 (TLV, schema 11), #366. Older firmware can't read
  dev-1's saved configuration and locks the card. The only value the file ever held.

## Scripts that wait for the shell's prompt

The prompt is `<user>@<hostname>` and `# ` for root or `> ` for anyone else: `root@sos# `,
`alice@lab-2> `. Its length varies. A board with nothing saved has the default hostname, `sos`;
images from before 2026-12-24 have `sos# ` and `sos> `. A Python script imports
`tools/board/boardio.py`: `run()` returns a command's output without the prompt, and `PROMPT_RE`,
`split_prompt()` and `is_root_prompt()` are there for the rest. Anything else matches both kinds,
with the escape codes removed, at the end of what has arrived:

```
(?:[a-z][a-z0-9_-]{0,15}@[A-Za-z0-9-]{1,32}|sos)[>#] $
```

For `grep -E`, `(` instead of `(?:`.

## Board smoke run

`tools/board/smoke.py` checks a board in about a minute and a half (62 steps, 92 s on dev-1).
It's a scripted subset of the [feature review](feature-review.md), for after a flash or before
handing the board back:

```sh
tools/board/lock.sh take --who NAME --expect 10m --pr N --note "smoke"
SOS_CONSOLE_PASSWORD=... tools/board/smoke.py --who NAME
tools/board/lock.sh release --who NAME
```

`--who` must be the slot's holder exactly (`lock.sh holder`), as for `flash.sh`; `mail-test.py`
checks the same, and refuses a test-account file others can read (chmod 600).

- **Over SSH:** `version`, `uptime`, `glitch`, `health` (any FAIL fails the step), `mem`,
  `net`, `temp`, `clocks`, `power`, `timectl`, `timectl zone`, `tls roots`, `wifi`, two pings (one by name),
  `sd`, `dmesg`, `log`, `who`, `help`, `man`, an HTTPS request, and Lua (`sos.hash`,
  `sos.http`).
- **In `/smoke`:** a file round trip: write and hash, `fetch`, gzip (the decompressed hash must
  match), tar, and SFTP up and back (256 KB, hashed on both sides). `/smoke` is removed at the
  end.
- **First, on the console** (with the `fs` module): `health run card`. The card check skips
  while files are open (a file command or an SFTP transfer just before) and only runs again
  after 6 hours, so the fs module's card step would otherwise read that stale SKIP.
- **On the console:** a login, the same commit as over SSH, more commands than SSH, and a
  `wall` that the SSH session must receive. `logout` at the end, and closing the port locks the
  console.
- **Modules** (`tools/board/smoke.d/`), one per feature, each from its feature-review section:
  `pipes` (section 9: grep, head, tail, tee, `>`, errors kept out of a pipe, gzip in a pipe,
  the pager) and `lua` (section 15: JSON, `require`, `sos.http` redirects and an untrusted
  site, `sos.hashfile`, `sos.stdin`, a background script, Ctrl-C). Each runs over SSH in a
  directory of its own (`/smoke-pipes`, `/smoke-lua`), removed at the end.
- **Right after a boot or a flash**, a background health check that a step reads (`card`,
  `load`) hasn't run yet: its first run is up to 2 minutes after boot. The step reads `health`
  again every 5 s until the check has run, for up to 3 minutes (`boardio.health_row()`), then
  judges the result; a check that hasn't run by then fails ("not run after N s"). The run only
  reads: it never starts a check with `health run`, apart from the card refresh above.

**A board without a card** (the Plus 2 W in phase 1, docs/design/board-plus2w.md §8.3):
`--no-card` leaves out `sd`, `log`, `man`, `timectl zone`, the `/smoke` round trip, the console's
`health run card`, and every module that needs the card; instead it checks that `log` says `no
card mounted` and that the `card` health check is a SKIP. A module needs the card unless it says
`NEEDS_CARD = False` (then it reads and writes no file, and no `DIR` is made for it on a
card-less run): `load` and `jobs` do. `--only` naming a module that needs the card, with
`--no-card`, is refused.

`--only pipes,lua` runs only those modules (`core` names the steps above). A PR that adds or
changes a feature adds or extends its module, instead of a scratch script for its board run:

```python
# tools/board/smoke.d/<feature>.py
SECTION = "12"                     # its docs/feature-review.md section
DIR = "/smoke-<feature>"           # made before the steps, removed after
FILES = ["a.txt"]                  # what the steps may leave in DIR
# NEEDS_CARD = False               # only if no step reads or writes a file (--no-card runs it)
STEPS = [
    ("name", ("command", [r"regex the output must match", ...])),
    ("name", ("help | more", [r"q quits"], {"keys": "q"})),   # keys typed 2 s later
    ("name", check),               # check(ssh) -> (passed, detail), for anything else
]
```

Keep a module's steps read-only outside its `DIR`, and in step with its feature-review section:
change both in the same PR.

It prints PASS or FAIL per step, then the image's commit and how it compares with current main
(`main is <x>: the image is <n> commit(s) behind it`, after a `git fetch`), the glitch
detector's reset count, any health WARN, and the total. It exits 0 when every step
passes and 1 when one fails. It changes no settings, the clock, OTP or the flash, and refuses to start unless the slot is held under
`--who`. The console password comes only from `SOS_CONSOLE_PASSWORD`; `--no-console` runs the
SSH steps alone. `--list` shows the steps, the modules' included. `--host`, `--port` and `--board` are for another
board.


## Board benchmark run

`tools/board/bench.py` measures a board so that one release can be compared with the next: it
times what a person waits for, writes the figures to a JSON file and a markdown page, and
`bench.py compare` puts two runs side by side. The results kept for each release, and the
changes from one to the next, are in [docs/benchmarks/](benchmarks/README.md).

`bench.py list` names every figure. The groups:

| Group | What it measures | Card |
|---|---|---|
| `boot` | `reboot` to the next SSH prompt; the boot checks' own time | no |
| `system` | once the board has been up 200 s, then a minute apart: heap in use, largest free block, core 0's load, the main loop's pass; at the end of the run, heap and peak stack; the image's size (`--image`) | no |
| `ssh` | key exchange (`ssh-keyscan`), a login, a command's round trip, a keystroke's echo (median, 90th percentile), `cat` to the terminal | `ssh.output` only |
| `net` | the board answering a ping, an HTTPS request (`http head`), downloads over HTTPS and plain HTTP into a pipe and to a file | to a file only |
| `lua` | start, an arithmetic loop, strings, floating point, tables, calls, `sos.hash`, `print` | no |
| `sftp` | upload and download of the big file; 1 KB files up, listed, removed | yes |
| `fs` | `sd test` (console), `wc` (a plain read), `cp`, `gzip`, `zcat`, an `sh` script writing 100 small files | yes |
| `hash` | `sha256sum`, `sha1sum`, `sha512sum` of the big file | yes |
| `pipes` | `cat` and `grep` of the text file into `wc` | yes |
| `dir` | one directory of 1000 files: `tar xf` into it, `ls`, opening its last files, `du -s`, `tar cf`, `rm -r` | yes |
| `mail` | an IMAP login (`mail check`), the first `mail sync` of the INBOX, a sync with nothing new, `mail list` | yes |

**How it measures.** Every time is taken on the workstation, from the moment a line is sent to
the moment its prompt is back: v0.1.0 has no `time <command line>`, and one clock for every
release is what makes them comparable. So each figure includes the Wi-Fi round trip, which
`ssh.command` shows (about 10 ms). Each benchmark runs `--repeat` times (3 by default) and its
figure is the median. The commands are forms every release since v0.1.0 takes (one file per
`cat`, `wc` and `rm`; no patterns). The test data comes from a fixed seed, so every run uploads
the same bytes: a 4 MB file of random bytes, 1 MB of text, a tar of 1000 small files (`--size`,
`--text`, `--files`). Answers are checked as they are timed (hashes, byte and line counts): a
benchmark whose answer is wrong fails, it isn't timed. A step that passes its time limit is
stopped with Ctrl-C and recorded as a timeout; nothing is tried a second time.

**What it changes.** `/bench` on the card, made at the start and removed at the end; one
`reboot` at the start, so that a run begins from the same state whatever ran before; and, with
the mail group, a mail account entry of its own (`bench`, with its store `/var/mail/bench`),
added on the console and removed at the end. No settings, no clock, no flash, and nothing on
the mail server. A shared board's slot must be yours.

**What it writes.** `<out>.json`, the record `compare` reads, and `<out>.md`, the same run as a
page: the image, the board's type, how long the run and each group took, and every figure with
its lowest and highest sample. Neither names the board or its network: no serial, address, host
name or account, and none of the board's output; a reason for a skipped or failed benchmark is
the script's own words. `--board-label` says what the files call the board (`'Pico 2 W +
Adalogger'`); by default its type.

**What depends on the place.**

- The HTTPS download is a 3 MB document of this repository at the v0.1.0 tag, from
  raw.githubusercontent.com: its rate depends on the internet connection too, so compare runs
  made close together.
- The plain HTTP download needs a server the board can reach. The script starts one on the
  workstation and leaves the two figures out when the board can't connect to it, as from a VM
  behind NAT; `--http-base http://<address>:8080` names a `tools/test/http-test-server.py`
  running on a machine of the board's network.
- `sd test` and the mail account need the console: without `SOS_CONSOLE_PASSWORD` they are
  left out.
- The mail group uses [the mail board run](#mail-board-run)'s test account, through
  `mail-test.py`, which reads the account file and types the app password at the console's
  hidden prompt; `bench.py` never opens that file. The board must trust the mail server's root
  (`tls roots add <server>:993` on the console, once per card; `mail.*` is left out with that
  reason otherwise). It keeps the newest `--messages` (250) of the INBOX and only reads the
  mailbox: `mail check`, `mail sync`, `mail list`, never `read`, `flag`, `move`, `delete` or
  `send`. The first sync's rate is mostly the mail server's; the listing and the second sync
  are the board's own work. Mail that arrives between two runs changes what they sync: the
  result records how many messages each run synced.

**Adding a benchmark.** The benchmarks are modules, one per feature area, in
`tools/board/bench.d/` (`benchlib.py` says what a module holds: its group, its place in a run,
whether it needs the card, its figures, and `run(b)`). A PR that adds a feature worth timing
adds figures to its area's module, or a module for a new area, and nothing else changes: `list`,
`run`, `compare` and the report take them from the modules. A module whose feature an older
release lacks says so in `available(b)`: there the figures are left out with that reason, and a
comparison shows them as `new`. A figure's id is its name for good: results kept in
docs/benchmarks/ are compared by it, so change what an id measures only by giving it a new id.
`tools/test/bench-test.sh` runs the card modules against a board that isn't there
(`tools/test/bench-fake.py`): give a new module's commands their lines there.

### Comparing two releases

Run both on the same board, with the same card, in the same place, one after the other, with
the same options. The steps below compare v0.1.0 with main on dev-1. Allow two hours and a
half: about 35 minutes for each run, and the builds, flashes and formats around them.

1. Take the board for the whole comparison, and build both images before the first flash, each
   from a committed tree (the old release in a worktree at its tag):

   ```sh
   tools/board/lock.sh take --board dev-1 --who NAME --expect 150m --note "bench v0.1.0 vs main"
   just new-worktree bench-v0.1.0 v0.1.0
   (cd ~/sos-wt/bench-v0.1.0 && just build release)
   just build release
   ```

   Expect `took dev-1`, and two `build-release/sos.bin`. Stop if a build fails: flash nothing.

2. Flash the old release with this checkout's `tools/flash.sh` (the guard checks the key, the
   board's type and its `min-image`), and read what runs:

   ```sh
   SOS_FLASH_SERIAL=<serial> SOS_BOARD_WHO=NAME tools/flash.sh ~/sos-wt/bench-v0.1.0/build-release/sos.bin
   ssh -T sos        # then type: version
   ```

   Expect `SOS v0.1.0 (ee1c05e42567)`. Stop if the board doesn't come back on the network: an
   older release may not read what a newer one saved (the configuration's format is the same
   from v0.1.0 to this writing).

3. Optional, for figures that don't depend on what the card held before: format it on the
   console under each release, before that release's run (`sd format`, then `yes`). It erases
   the card: its logs, manual pages, time zones, mail, and the extra TLS roots, so add the mail
   server's root again for the mail group. An encrypted format shows the card's data key once:
   keep it where the board's other secrets are, mode 600, never in a log.

4. Run the benchmarks, always with this checkout's `bench.py`, whatever the board runs:

   ```sh
   SOS_CONSOLE_PASSWORD=... tools/board/bench.py run --who NAME --board dev-1 \
       --label v0.1.0 --board-label 'Pico 2 W + Adalogger' \
       --image ~/sos-wt/bench-v0.1.0/build-release/sos.bin --out docs/benchmarks/v0.1.0-pico2w
   ```

   It prints each figure as it is measured and ends with `N figures, N skipped, 0 failed, in N
   min; written: docs/benchmarks/v0.1.0-pico2w.json and docs/benchmarks/v0.1.0-pico2w.md`.
   Stop and look if a benchmark FAILED: its line says why, and a figure missing on one side
   isn't compared.

5. Flash the new release, read `version`, format the card again if you did in step 3, and run
   the same line with its own label, image and files:

   ```sh
   SOS_FLASH_SERIAL=<serial> SOS_BOARD_WHO=NAME tools/flash.sh build-release/sos.bin
   SOS_CONSOLE_PASSWORD=... tools/board/bench.py run --who NAME --board dev-1 \
       --label main --board-label 'Pico 2 W + Adalogger' \
       --image build-release/sos.bin --out docs/benchmarks/<describe>-pico2w
   ```

6. Compare, then hand the board back as usual (manual pages and time zones installed again
   after a format, smoke run, release):

   ```sh
   tools/board/bench.py compare docs/benchmarks/v0.1.0-pico2w.json docs/benchmarks/<describe>-pico2w.json
   tools/board/bench.py compare --markdown ...       # the table for docs/benchmarks/README.md
   ```

`compare` prints one row per figure: both values, the change in percent, and a word. `better`
and `worse` mean the change is over the threshold (5 %, `--threshold`) and the two runs' samples
don't overlap; `noise` means it is over the threshold but they do overlap (run again, or with a
higher `--repeat`, before believing it); `better?` and `worse?` are a figure a run has one sample
of (a boot), where nothing says how much it moves by itself; no word means under the
threshold. The percent is the figure's own change: for a time, `-20 %` is better; for a rate,
`+20 %` is. A figure only the newer run has is `new`; one a run left out says which run has it
and why the other doesn't. It notes runs made on different boards or with different options.

`--quick` (one sample, small files, no reboot, idle wait or mail; about a minute) and `--only
<groups>` are for a look while working on a change, not for a comparison.

## Mail board run

On a Pico Plus 2 W, or a Pico 2 W image built with `-DSOS_FEATURE_MAIL=ON`.

`tools/board/mail-test.py` runs `mail` on a board with a dedicated test account (`--smtp-port 587`:
sending with STARTTLS). It adds the
account on the console, then checks `mail check`, `mail accounts`, the refusals over SSH (what needs
root for an ordinary login, what stays on the console for `--user root`) and a wrong password. It also checks that the app password appears nowhere: not in any
output, the account file, `dmesg` or `/sys/log`. At the end it removes the account. `--folders`
adds `mail folders`; `--sync` adds a Ctrl-C mid-sync, `mail sync`, `mail list`, a second sync
with nothing new, and `mail read`, keeping `--cap` messages per folder (30 by default, so a first
sync of a large mailbox stays short). `--changes` with it tests phase 2d in a folder the owner
agreed to (2026-11-29), `sos-test`, and `sos-test/moved` for moves. The script creates them over
IMAP from the host if they're missing, then APPENDs three messages carrying a random run id. On
the board it flags one, moves one, deletes one, and then deletes that one permanently in Trash;
before each change it checks the run id is on that message, and it checks the server after each
sync. At the end the host removes exactly the run's messages (to Trash, then expunged from Trash
by UID). No other folder's mail is touched:

```sh
tools/board/lock.sh take --who NAME --expect 20m --pr N --note "mail"
SOS_CONSOLE_PASSWORD=... tools/board/mail-test.py --who NAME --folders --sync
tools/board/lock.sh release --who NAME
```

`--script --user <name>` tests `sos.mail` ([lua.md](lua.md#mail)): the console gives the account to that
ordinary user (`mail owner`), whose Lua script lists three such messages in `sos-test` and moves two of
them to `sos-test/moved`; the host checks the server after the sync. The account is then given back
to root and removed as in any run. The user must be allowed to run `lua`.

The account comes from `~/.config/sos/mail-test.env` (or `$MAIL_TEST_ENV`): three lines,
`MAIL_TEST_HOST=`, `MAIL_TEST_USER=` and `MAIL_TEST_APP_PASSWORD=`, mode 600, outside any
repository. Without the file the run is skipped. Only this script reads it. The password goes to
the board only as console input typed at the hidden prompt: never printed, logged, put on a
command line or given to CI. The leak checks say only whether a piece of it was found. A
`login refused` may mean the app password was revoked; the script reports it and doesn't retry.
A command the board refuses up front for want of memory (`not enough free memory for a sync (142
KB needed, 130 KB free; ...)`, as under a big `tar x` with 3 SSH sessions) is neither a pass nor a fail:
the script prints `REFUSED  mail sync: <reason>`, skips the steps that need it, runs the rest, and
exits 3 when nothing failed (0 all passed, 1 a step failed, 2 it couldn't run) (#712).
`--sync-stack` with `--sync`, on a `SOS_TEST_COMMANDS` image, gives the run's `mail sync` a
`mem stack sync` first and reports that sync's own stack peak, from the end of its login. The 4 KB it
compares with was decision 27's, retired 2026-12-14 ([ext4.md §9.4](design/ext4.md#94-how-a-stack-figure-is-taken-2026-12-14)): read
the figure, don't hold it to that line.
With `--sync` the account's mail stays in `/var/mail/t1` (`rm` isn't recursive), and the next run
goes on from it.
## Card benchmark run

`tools/board/card-bench.py` benchmarks one SD card on a board for each run, to calibrate several
cards one after another: it prints what it did and keeps what the board said. It needs the slot
(`--who` as for `smoke.py`), the card in the board, and root's key on the board (it drives the
root shell over `ssh -T` and answers the questions the commands ask):

```sh
tools/board/lock.sh take --who NAME --expect 45m --note "card bench"
tools/board/card-bench.py --who NAME --board dev-3 --card 0x00005948 --format encrypted \
    --clocks 10000,50000
tools/board/lock.sh release --who NAME
```

- `--card` is the card's serial as `sd info` prints it. The run reads `sd info` first and stops
  unless the card in the board has that serial, before it formats or writes anything. Each
  `yes` it types goes to the one question the command is expected to ask, about that card
  (`sd bench` and, with `--format`, `sd format` or `sd format plain`); any other question is
  answered `no` and the run ends. It never gives `sd bench` `whole` or `erase`: the bench writes
  only the free blocks of the volume and erases them again. `--format` erases the whole card.
- Options: `--no-default` skips the bench at the board's own clock and runs only the `--clocks`
  (it needs `--clocks`, and a list of the board's own clock alone is refused: that is the default
  run; with another clock beside it, it runs too). `--swap` unmounts the card at the end, after the
  mount check, so it can be taken out for the next one. The run exits 1 if no bench ran.
- Steps: `sd info`, the serial check, `sd format` (timed; its `sd info` must show the card
  mounted, writable and of the asked kind), `sd unmount`, `sd bench <MB>` at the board's own SPI
  clock (`clocks` says it), and for each of `--clocks` (kHz, 1000 to 75000, a multiple of 100, as
  `clocks sd` takes 1 to 75 MHz in tenths; the real rate is 150 MHz over an even divider, which the result's `khz=` shows) a
  `clocks sd` and an `sd bench`. The card stays unmounted for all of them, so `clocks sd` only sets
  the rate the next card initialization uses, which the bench does. A clock that is refused or a
  run that is not whole (`run`, `bad` or `cleanup` of the result line; `run=slowed`: errors put the
  card back to 25 MHz before or during it, and `khz` is what it ended at) is written down as
  failed, and the next clock goes on. At the end, also after a failure, a timeout or Ctrl-C: the
  board's own setting again (`clocks sd` saves it, so a run that is killed outright leaves its last
  clock: the script's last words, or `clocks sd default`), `sd mount` and `sd info`; the summary says whether the card is mounted,
  writable and without an error since its init. A bench takes about 13 minutes (64 MB, SPI
  25 MHz) and each long command may take 45; a Ctrl-C asks the running command to stop and puts
  the card back, a second one ends the script at once. SIGTERM and SIGHUP do what the first Ctrl-C
  does, also when the terminal is gone (output that can't be written is dropped, and the card is
  still put back). The restore checks that the board's reply names the clock it put back.
- Output, under `--out` (default `~/slop/card-bench`): `<cid_name>-<serial>/<UTC stamp>.log`, the
  board's raw output (the data key an encrypted format shows is replaced by `<redacted>`: use a
  card that holds nothing); `<cid_name>-<serial>/results.txt`, each `sd bench:` line as printed;
  and `all.csv`, one row for each bench run of every card (cid, size, clock asked and real,
  firmware, encrypted, region, format and its time, status, and each pattern's MB/s, p99 and max
  latency in microseconds: the result line's exact ones).
- Exits 0 when everything ran and the card is back clean, 1 when a step failed or the card is not
  clean, 2 when it could not start (no slot, another card, unmounted by hand, bad arguments).

`tools/test/card-bench-test.sh` tests it on a fake board (a fake `ssh` that answers with lines
of a real transcript): the serial refusal, a question answered `no`, a clock that fails, a bench
that never ends, Ctrl-C, and the clock and mount put back after each.

## Glitch detector resets

SOS arms the RP2350's glitch detector by software at boot, at the highest sensitivity, on every
board (`glitch` shows it; `glitch off` turns it off). It is there to learn whether the detector
ever resets a healthy board, before it is armed for good in OTP on a production board
([decision 5](security/decisions.md#5-glitch-detector)). So far it has had one
3-hour run under SFTP load without a reset; power-cycle tests with the OTP bit
wait for a board that may be lost (#1814).

**Whoever works with a board, person or agent, watches for it:**

- At boot the log says `last reset: glitch detector (detectors 0x.. fired, after N s up; ...)`
  and, on the next line, the chip temperature and supply voltage before the reset; `uptime` says
  `(last reset: glitch detector)`, and `glitch` shows the count since power-on.
- A detector reset that nobody forced with `glitch trig` is a finding. Record it on issue #100:
  the firmware version, the detectors that fired, the uptime, the chip temperature and supply
  voltage, what the board was doing (Wi-Fi traffic, card access, a script, flashing), and how
  it was powered (`power` says whether USB power is present).
- An unexplained reboot is worth a look at `glitch` before anything else: a detector reset
  loses the fault record, so `uptime` shows no fault for it.
- If it gets in the way of other work, `glitch off` is fine. Say so in the same place, with
  what it was doing, and leave the setting off rather than lowering the sensitivity silently.

## Test commands: running the heap short

An image configured with `-DSOS_TEST_COMMANDS=ON` (off by default) has two more console
subcommands, for making the out-of-memory paths happen on a board (issue #188). They take heap
memory with plain `malloc` and keep it until `mem release`; `mem` counts it under `other` and
adds a `held:` line.

| Command | What it holds |
|---|---|
| `mem hold <KB>` | One more block of that size. Repeat to stack blocks. |
| `mem hold leave <KB>` | Everything but about `<KB>` of the heap, so any request larger than that fails. |
| `mem hold holes <count> <KB>` | Everything but `<count>` holes of `<KB>` each, each between two held blocks: `<count> × <KB>` is free, but no single request larger than `<KB>` fits (fragmentation). |
| `mem hold psram <KB>` | Plus 2 W: one block of that size from the PSRAM pool (up to 8192 KB), under the `health` tag, never from the heap (docs/design/psram.md §9). |
| `mem hold psram leave <KB>` | Plus 2 W: everything but about `<KB>` of the PSRAM pool, so a large (`HEAP_BULK`) request falls back to the heap; `mem`'s `psram:` line counts each fallback. |
| `mem release` | Frees all of it, in both pools. |
| `mem largest` | The largest free block as `mem` reads it from malloc's lists (`heap_largest_free()`, #687) and how long that took, beside the largest block a search with real `malloc` calls finds. The first must never be more than the second. |
| `mem release first [<seconds>]` | Frees the block held first, now or that many seconds later: memory comes back while a command waits for an answer (the console can't take `mem release` then). |
| `mem stack reset` | Not about the heap: paints core 0's unused stack again, as at boot, so `mem`'s `stack:` peak counts from now (#918: one peak per scenario, without a reboot). Prints the peak before. In a `-DSOS_STACK_TRACE=ON` image it clears the trace too. |
| `mem stack sync` | Not about the heap: the next `mail sync` paints the stack again once its login is done, and prints `mail sync: stack: peak <n> of <size> bytes from its login's end` when its work ends: the sync's own peak, without the TLS login's (docs/design/ext4.md §12, decision 27, retired; `tools/board/mail-test.py --sync-stack`). One sync only; one stopped with Ctrl-C or whose connection drops prints nothing. |
| `mem stack trace` | `-DSOS_STACK_TRACE=ON` images only: the chain of calls at the deepest point since the last reset, as addresses for `tools/stack-attrib.py` ([who reached the stack peak](#test-build-who-reached-the-stack-peak)). |
| `mem limit [<name> <value> \| <name> default \| reset]` | Not a hold: the memory limits phase 2 of docs/design/psram.md raises by experiment (`core/memlimit.h`). Without arguments, lists them; `<value>` is a number with an optional `K` or `M`. In RAM only: never saved, back to the defaults at the next boot. |

The limits `mem limit` sets, each between a floor and a ceiling:

| Name | Default | Range | What it limits |
|---|---|---|---|
| `lua` | 131072 bytes (65536 on the Plus 2 W) | 16 KB to 8 MB | the heap a script may allocate, read when the script starts; on the Plus 2 W the size of a `lua -s` script's arena |
| `lua-psram` | 2097152 bytes | 16 KB to 8 MB | the size of a script's arena in PSRAM, the default on the Plus 2 W (2 MB since #1169) |
| `tar` | 4096 paths (16384 on the Plus 2 W) | 512 to 65536, in 512s | the paths `tar x` remembers (8 bytes each), taken when a `tar` starts; a test build sizes the array for the ceiling |
| `gzip-window` | 4096 bytes | 512 to 32768, a power of two | deflate's window (windowBits 9 to 15) for `gzip` and `tar cz` |
| `gzip-mem` | 6 | 1 to 9 | deflate's memLevel; the encoder takes 2^(windowBits+2) + 2^(memLevel+9) + 8 KB, which `gzip` and `tar cz` check before they start |
| `edit` | 131072 bytes | 16 KB to 2 MB | the largest file the editor opens (and the most text typed into one), taken at each open; an open allocates the file's size plus at most 32 KB of typing room, not the limit, so a larger limit costs only for larger files (psram.md §5, phase 5) |

`mem` adds a `limit:` line for each limit that isn't at its default (`limit: lua 524288 bytes
(test; default 131072)`), so a measurement's output records the limits it ran under. Raising a
limit doesn't give it the memory: what's over the heap's room is refused as before.

A test build at the default limits isn't quite the release build: tar's job holds 128 block
pointers instead of 8. Compare against a test build at the defaults, not a release one.

Each prints what it holds, the bytes left unallocated and the largest block that still fits
(found by trying allocations). Sizes may have a fraction (`7.5`). The commands work in a root shell
only, like configuration changes.

For example, `sd format`'s encrypted path asks for the card's 7.5 KB block only after the
question, and after its 32 KB work buffer: `mem hold 34`, `sd unmount`, `mem hold leave 3`,
`mem release first 12`, `sd format`, then wait for the 34 KB to come back before typing `yes`.

With the heap held down, other parts of the system fail too (a new SSH session, a TLS
connection, the log writer's card retry), so run these from the console and release before
handing the board on. Don't leave such an image on a board in use.

## Test commands: the main loop's time per section

`load polls` (test builds) splits the main loop's pass time by section (`core/polltime.h`). It
shows which poll an idle board spends its time in, and which one made the longest pass, which
`load` reports only as a maximum. Each section runs from its mark in `main.c` (`POLL_MARK`) to
the next mark, or to the pass's end. The counts start at boot; `load polls reset` starts them
again, so one scenario can be measured without a reboot. Both are root's: the console, or
`ssh root@<host>`.

Reading the table disturbs it: printing it is a long pass of its own (about 150 ms on the USB
console), counted in `console` from then on, so after a first read the `longest` column mostly
shows that print. Measure one scenario per reset: `load polls reset`, run the scenario, then read
`load polls` once.

| Column | What it is |
|---|---|
| first line | seconds counted, passes, the passes' average and longest work time, and how long ago the longest pass ended |
| `between passes` | the time from one pass's end to the next one's start: the sleep (100 ms at most, shorter when a wake or a due time ends it), or almost nothing after a hurried pass |
| `card` | calls into the card's driver (reads, writes, syncs; an SD card's own waits are inside them), their time together and the longest one; then the same for the longest pass, which shows whether one call waited or many added up |
| `sleeps` | what ended each pass's sleep (`core/loopwake.h`): `ready` (no sleep: a step had work), `woken` (a wake: core 1, the console, SSH, the network or the loop's own work), `due` (a time a poll or job asked for), `cap` (the 100 ms); the waits made (more than the sleeps: a wait can return early); the longest run of passes without a sleep; and the passes that took core 1's wake |
| `wakes` | the passes that took the console's wake, its USB buffer's (`console room`), a logged-in SSH shell session's input (all slots) and output room (`ssh room`), an SFTP session's, and one from a connection not logged in yet; the waits held to decision 5's 1 ms gap for those; the network's (TLS, NTS, SNTP, DNS, `ping`, Wi-Fi) and the loop's own (`loop`: a ring drained, held output shown, a chat post, a log message); and the batch steps that `loop_step_more()` ended because someone typed |
| `runs` | passes the section ran in |
| `avg us`, `max us` | its time per run, average and longest |
| `slow` | its runs of 1 ms or more |
| `share` | its part of all passes' work time |
| `longest` | its part of the longest pass: the row that is large there is the poll that made it |

With a program on core 1 (`native`) a second table follows, one row for each kind of call it made. This time is part of the
sections above: `native`, or the shell's for a screen and a pipe.

| Column | What it is |
|---|---|
| `answered` | calls that got their answer |
| `looks` | tries at serving one. A call that has to wait, for the network or a large gap in a file, takes one in each pass |
| `avg us`, `max us` | the time of a look: that is how long a call holds the loop |
| `slow` | looks of 1 ms or more |
| `total ms` | of all looks |

A wait for a key or for typed input is counted only when it is answered. A `poll`, and a read from a
pipe with nothing in it yet, take a look in each pass, as above. `(connections)` is no call: it is what a program's connections take in
each pass, their handshakes above all. What it takes to send a drawn row or the program's output to the terminal isn't in the table.

The timing itself costs one `time_us_64()` read per section, a few microseconds per pass, and
1.1 KB of RAM. The `sleeps` counters are kept in every build (a few words); only test builds show
them. Interrupt time is counted in whichever section it lands in, as `load` counts it.

## Test commands: PSRAM measurements (Plus 2 W)

A Plus 2 W test image built with `-DSOS_TEST_COMMANDS=ON -DSOS_PSRAM_TEST=ON` on a `plus2w`
preset has `psram`, the phase 0 measurements of the PSRAM design
([psram.md §8](design/psram.md#8-phase-0-measurements)). Every `plus2w` image sets the PSRAM up
at boot since #1119; this option adds the command only. Root's, on the console or over SSH, bare
`psram` too. Each step holds the main loop (SSH and the network wait), so not for a board in use.

| Command | What it does |
|---|---|
| `psram` | Whether the PSRAM is set up, its size, and what core 1 is doing for the tool. |
| `psram test m1` | Speed: a pattern over the whole PSRAM (a STOP on any mismatch), copies SRAM↔PSRAM and PSRAM→PSRAM through the cached and the uncached window, random 4-byte reads, SRAM's figures beside them. |
| `psram test m2` | DMA from the card: a 256 KB file written and read back with the buffer in SRAM, then in PSRAM, 1, 8 and 64 sectors per call, core 1 idle then streaming PSRAM; speeds, the data checked, the driver's error counts. Single sectors are read last to first, so the readahead buffer doesn't serve them by memcpy. Needs a plain (unencrypted) card; skipped otherwise. |
| `psram test m3` | Flash writes: a history page, a configuration save (unchanged; skipped if no configuration is loaded), a history erase (after filling the sector with test records), the JEDEC read and the PSRAM's setup alone (an upper bound: all of the XIP setup), each 20 times with (a) the cache clean, (b) 32 KB of PSRAM just written, (c) core 1 writing PSRAM throughout, the state set again before every flash operation; the interrupts-off times, a SHA-256 benchmark before and after, and the PSRAM checked after every run. Once per boot. |
| `psram test m4` | The shared cache: core 0's SHA-256 speed with core 1 idle, streaming and chasing pointers in PSRAM. Then by hand: `psram load` and an SSH transfer and `load` from another session. |
| `psram test all` | All four in turn. |
| `psram load stream\|chase\|off` | Keep core 1 streaming or chasing pointers in PSRAM until `off`. |

Every figure is one line starting with its measurement's name (`m1 `, `m2 `, ...). A stop
condition of the design prints `<m>: STOP: <why>`, and a failure of the tool's own (no memory,
core 1 didn't start) `<m>: ABORT: <why>`; either ends the run, failing the command. Core 1 must
be parked (30 s after the last Lua script); a test keeps it for the whole run, and meanwhile `lua`
refuses to start a script.

M3 runs once per boot (reboot to run it again). Each run erases the history sector and both copies
of the system record about 60 times (60 saves of the same values), against the flash's 100,000 cycles per sector. It also:

- leaves test records in `uptime history`'s sector, and drops the boot records past the newest
  16 when the sector is compacted;
- logs about 60 `config: saved` lines;
- adds its operations to `uptime`'s flash figures (the count and the longest) until the next boot.

## Test command: a list to try the list view

A Plus 2 W image configured with `-DSOS_TEST_COMMANDS=ON` has `core1 box <program>`: it runs one small
unprivileged program on core 1 and prints `OK` when it ended as it must (docs/design/native.md §4 and
§9, phase 2). `core1 box` alone lists the programs, most of which try to get out of the memory
protection in one way each, so they provoke faults on core 1 on purpose. `core1 box check` shows the
chip's settings that keep Non-secure code from the flash and OTP; no program starts unless they are
right. Put a normal image back afterwards. The build of any other image fails if one of these programs
is in it (cmake/no-box.cmake).

The same image has `core1 user`: what the last script cost in its box (docs/design/script-box.md §3:
on the Plus 2 W a script's interpreter runs without privilege in every image): its calls to the
runner, its ticks, the time to clear its arena, the depth of the privileged part of the stack. `core1 user <program>`
runs one small program in that box and prints `OK` when it ended as it must, `core1 user list` names
them: the box's own checks, and the ways out of it, `core1 box`'s where the two boxes agree. They
provoke faults on core 1 on purpose too, each of which the `core1` health check counts until the next
boot.

An image configured with `-DSOS_TEST_COMMANDS=ON` has `listdemo [<rows>]`: the list view
(`src/edit/fslist.h`) on made-up items, 2000 without a number, up to 20,000. It runs on the
console and over SSH and touches nothing on the board: no card, no settings. Use it to see a
long list scroll and search on a real terminal, rows coming and going under the cursor, and
views opened on top of one another. Besides the list's own keys (j, k, Space, b, g, G, a number
then Enter, `/`, n, q): Enter (or the right arrow) opens an item's details on top, and Enter
there opens them again until the host's stack is full; `d` in the details deletes the item and
the left arrow goes back; `t` tags a row, `d` (or Delete) deletes it, `;d` deletes the tagged
rows after a y/n question; Tab goes to the next bold row; `e` asks for a note in the bottom row
and shows it back; `a` brings three new items in at the top; `s` adds two every 300 ms, ten
times, while you use the list (a search goes on over them, Enter waits, Ctrl-C stops it). Not
in `help`. The code is the short example
of a list's client (`src/edit/listdemo.c`).

## Test command: what a firmware signature costs

An image with a card configured with `-DSOS_TEST_COMMANDS=ON` has `k1time [<times>]`, root's
([design/signing.md](design/signing.md) §9). It makes a throwaway signing key, works out its public
half, signs with it and checks the signature, and prints for each the longest time core 0 was held,
the most heap taken, and the deepest core 0's stack was, interrupts included. The key is wiped, and
nothing is written. Without a number it does each 5 times.

## Test commands: SD card write faults

The same test image has `sd fault`, for testing failed card writes on a board
([design §10.4](design/sd-check.md#104-fault-injection), #213). It makes one card write fail,
or resets the board just before one, the nearest thing to a power cut that can be scripted.

| Command | What it does |
|---|---|
| `sd fault fail <N>` | Card write N from now returns an error, and its data isn't written. Later writes go through. |
| `sd fault reboot <N>` | The board resets before card write N from now reaches the card. |
| `sd fault read <N>` | Card read N from now returns a CRC error, and the card isn't read: for the `sd-bus` health check ([health §9.9](design/health.md)). Counted apart from the writes. |
| `sd fault cut <N>` | Block N (512 bytes) sent to the card from now has its DMA stopped part way, as a transfer that doesn't complete is (#1118). What the driver and the card do next is real. If the transfer had already ended, the log says "not cut": arm it again. |
| `sd fault cut-reboot <N>` | The same, and the board resets at once, the card left inside the block with its power on. The next boot says "'sd fault cut-reboot' fired inside block N". |
| `sd fault stop <N>` | The Nth multi-block write that the driver ends from now is said to have failed, as by a card that finds out while programming. Its blocks are on the card. Every write and sync after it fails until the next mount, so the card is read-only until then. |
| `sd fault` | What's armed, or what fired, and the card writes counted since arming. |
| `sd fault off` | Disarms them all and stops counting. |

N is 1 to 100000000; 1 is the next write. Arming again replaces what was armed and restarts
the count. These commands are root's: the console, or `ssh root@<host>`.

**What counts as a write:** each write request that reaches the card driver, from any user
of the card: the file system (files, the log writer, `sd format`, `sd test`) and the
encrypted card's header writes. On a plain card a multi-sector write is one write. On an
encrypted card it is one write per chunk of up to 8 sectors, since the layer encrypts a
chunk at a time. While the card is mounted, the log writer's writes land in the
count too, so the N that hits a given `cp` varies from run to run: read the count with
`sd fault`.

**fail:** the write returns `SD_BLOCK_DEVICE_ERROR_WRITE` without reaching the driver. If the
encrypted layer split a write into chunks, the chunks before it are on the card. The
fault fires once, as a single bad write would, so that the card can be used afterwards. The log gets a `sd: fault: write N ... failed on
purpose` line.

**reboot:** first, an open multi-block write is closed and the card finishes programming
(the driver's sync, as the file system's sync does). Then the board resets through the watchdog,
as `crash` does. Every write before N is on the card; N and the later writes aren't.
Nothing is logged before the reset, since the log files are on that card. Unwritten log
lines are lost, as in a power cut. The next boot says
`last reset: test reset: 'sd fault reboot' fired before card write N` (in `uptime` and the
log). As after a crash, `/var/lua/autorun.lua` isn't started on that boot. Nothing stays armed across
the reset.

What a real power cut can do and this can't: lose the write the card was still programming,
or tear a sector in half (design §10.4, "Not simulated").

**read:** the read request (one per file system read reaching the driver, of any size)
returns `SD_BLOCK_DEVICE_ERROR_CRC` to its caller without reaching the driver, logged as
`sd: fault: reading N sectors at S failed on purpose`. A read changes nothing on the card, so
there is nothing to repair afterwards; the file system reports the error to the command that
read.

## Test command: measuring the TRNG's entropy

The same test image has `health trng-dump [<samples>]` (#936), a measurement tool: it prints raw
samples of the TRNG for NIST's SP 800-90B entropy tool on the host. The samples are read fresh,
in the master DRBG's seed setup (the `trng` check's: one every 256 clk_sys cycles, the von
Neumann corrector and the block's autocorrelation test off, 4 blocks per read, interrupts off
about 1.3 ms per read), go to the output only, and are never used for a key. The default is
1,000,000 samples (SP 800-90B's minimum), rounded up to whole lines of 384. It runs as a job
(Ctrl-C stops it) and is root's, like `health run`: the console, or `ssh root@<host>`.

[tools/board/trng-dump.py](../tools/board/trng-dump.py) runs it on a board's USB console and
writes one byte per sample (0 or 1). It refuses a capture that isn't whole (a missing, repeated
or garbled line, counts that disagree, a run that stopped). Then run NIST's tool on it:

```sh
SOS_CONSOLE_PASSWORD=... tools/board/trng-dump.py --board dev-2 --who NAME --out dev2.bin
ea_non_iid -v dev2.bin 1
```

`ea_non_iid` comes from [SP800-90B_EntropyAssessment](https://github.com/usnistgov/SP800-90B_EntropyAssessment),
built outside the repository. The `trng` check and the seed assume 0.5 bit per sample, and the
seed counts 0.25 (`ENTROPY_SCALE_FACTOR` 4, [health §9.11](design/health.md)); a result under 0.5
changes the check's cutoffs and the factor.

## Measuring core 0's stack

`mem`'s `stack:` peak is a command's own deepest path (its floor) plus whatever interrupt
happened to land on it: the Wi-Fi receive path can add about 1,040 bytes, the alarm pool about
500. One reading measures where the interrupts landed, so don't compare single readings. The
method and the figures behind it are in [ext4.md §9.4](design/ext4.md#94-how-a-stack-figure-is-taken-2026-12-14).

Before you measure, check the board:

- `/sys/man` holds the 77 pages. After `sd format` it is empty; run `man install` (the image's
  commit must be on GitHub), or `tar` archives nothing.
- For the mail step, the image has mail (on a Pico 2 W, `-DSOS_FEATURE_MAIL=ON`), and the card trusts both Gmail roots, GTS Root R1 and R4:
  `tls roots add imap.gmail.com:993 http://i.pki.goog/r1.crt`, and `r4.crt`. Each only works
  while the server serves that chain, so a run that fails on the certificate needs the other one.

Measure the worst case once a phase, at its end, or when interrupt code (Wi-Fi, lwIP, the
alarm pool) changes. It is held to 6 KB (6,144 bytes):

The scenarios are `tools/board/stack-measure.py`'s and the mail step
(`tools/board/mail-test.py --sync`).

1. Build Release with `-DSOS_TEST_COMMANDS=ON` and flash it.
2. Take each scenario's floor: run it 5 times over SSH with no other traffic, with `mem stack
   reset` before each run and `mem` after it, and keep the minimum
   (`stack-measure.py --user root --no-traffic`, five times). The mail step has no
   form without traffic (its TLS sessions are the traffic): take the minimum of its normal
   runs, each between a `mem stack reset` and a `mem` on the console.
3. Flash the [stack-trace build](#test-build-who-reached-the-stack-peak) and run the scenarios
   10 times with full traffic (SFTP uploads and pings over SSH, as `stack-measure.py` runs
   them; `--trace-dir <dir>` keeps `mem stack trace` after each scenario). Add the deepest
   interrupt chain to the floor: the `any` chain less its `thread` part, in Release frames
   (in `tools/stack-attrib.py`'s output, the frames from the first `interrupt entry` line on).
4. Report the floor, the sum and the number of runs.

`stack-measure.py` needs `--user root`: its scratch directory is `/stack918`, which an ordinary
user can't make. It stops at its setup when that fails, and it fails a run with traffic in
which no upload succeeded, since such a run measures commands that fail at once.

Pull requests aren't measured on the board unless one puts a large buffer on core 0's stack or
adds a deep path. For those, alternate main's image and the PR's on one board, 5 runs each, and
compare the minima.

## Test build: who reached the stack peak

`mem`'s `stack:` line says how deep core 0's stack went, not what took it there.
`-DSOS_STACK_TRACE=ON` (with `-DSOS_TEST_COMMANDS=ON`; off by default) answers the second
question. Every C file is compiled with `-finstrument-functions`: SOS's own, the SDK's, wolfSSL,
wolfSSH, lwIP, the SD driver and zlib. Each time a function is entered deeper than any before
it, the chain of calls open at that moment is kept
([src/core/stackmon.h](../src/core/stackmon.h)). Two chains are kept:

- **any:** the deepest entry, interrupt handlers included. A handler sits in the chain on top of
  the code it landed on.
- **thread:** the deepest entry with no interrupt active.

If the two differ, the deepest point was an interrupt landing on a path, and the thread chain is
that path's own deepest point. If they are the same, the path got there by itself.

To find what caused a peak:

1. Build the traced image in a directory of its own, so that you keep the ELF that matches it:
   `just build-in build-trace -DCMAKE_BUILD_TYPE=Release -DSOS_TEST_COMMANDS=ON -DSOS_STACK_TRACE=ON`.
   Flash it.
2. For depths as Release has them, build the same commit without the option as well, with
   GCC's frame sizes:
   `just build-in build-release-su -DCMAKE_BUILD_TYPE=Release -DSOS_TEST_COMMANDS=ON -DSOS_STACK_USAGE=ON`.
   You don't flash this one.
3. On the console, `mem stack reset`: it clears both chains with the paint. `mem stack sync`
   clears them too, so the next `mail sync`'s own peak can be traced.
4. Run the scenario.
5. `mem stack trace`, and save its output to a file.
6. `tools/stack-attrib.py --release build-release-su build-trace/sos.elf < that-file`. For each
   call, outermost first, it prints:
   - the stack in use once the call was entered;
   - what its frame added, in the traced build and in Release;
   - its name, and where it was called from.

   Below each chain, it prints the chain's depth as Release builds it, and the functions without
   the hooks that the innermost call calls. For the Release figure, the Release image decides,
   for each call, whether the callee is out of line there: the Release function the code is in
   calls it, or a clone of it (`foo.constprop.0`), directly. The decision is per caller, not per
   call site: a function that calls the callee out of line in one place and inlines it in
   another counts as calling it. If the callee is out of line, its frame comes from Release's
   `.su` files. A tail call takes its caller's frame's place. If it isn't, it was inlined and
   adds nothing. The tool lists the calls each way. A frame it can't settle is kept as traced and
   marked `?`: no `.su` figure, a caller it couldn't place, or several Release functions that
   could be the one. The two builds may be in different checkouts of the same commit: paths are
   compared from each one's source tree.

**Reading the result:**

- **The trace sees only instrumented code.** newlib, libgcc, the boot ROM and assembly have no
  hooks. The paint peak can be deeper than the trace's deepest point by what that code used, and
  by the hooks' own frames. `printf` and its kin are the SDK's (`__wrap_vsnprintf`), built from
  source, so they are traced; what isn't is mostly newlib's string functions (`memcpy`,
  `strlen`), with small frames, and libgcc's arithmetic.
  The tool names the uninstrumented functions the innermost call calls; `tools/stack-depth.py`
  gives their frames.
- **Name paths with this build; measure them without it.** The hooks make every call slower, so
  interrupts land at other moments than in Release. A single run here is one sample, not the
  spread. The hooks also turn every leaf function into a non-leaf, so frames grow unevenly: a
  long chain of small frames grows more than a short one of big frames. On a near tie, this build
  can find another chain deepest than Release would. The tool's Release column corrects the
  chain it was given, but it can't find a chain this build didn't pick. The figures held to a
  limit ([ext4.md §9.4](design/ext4.md#94-how-a-stack-figure-is-taken-2026-12-14)) come from an image without the option, taken as in
  [measuring core 0's stack](#measuring-core-0s-stack).
- **wolfSSL's Thumb-2 assembly files have no hooks.** The assembly in `thumb2-aes-asm_c.c`
  and `thumb2-curve25519_c.c` calls their helpers expecting registers a hooked call doesn't
  keep. With the hooks, AES-GCM gave wrong results: the boot's crypto check failed, the sealed
  configuration didn't open, and the board asked for first-boot setup. If a traced image boots
  into setup, don't answer it: flash an image without the option, and the configuration is
  there again. The AES and field helpers show as code without the hooks.
- **Calls that are over can be left in the list.** An exit hook that never runs (a handler
  that leaves another way) leaves its call open. The hooks drop such entries when a later exit
  or entry shows they're over. The tool drops the rest: a call's call site names its caller, so
  rows between a call and its caller are listed as `left out`. A call site in code without the
  hooks (newlib's `malloc`, the SDK's chain of shared interrupt handlers) says nothing about the
  rows before it, so they're kept. A few calls inlined into `main` can still appear at the start
  of a chain, adding 0 bytes. Two rare cases the hooks can't tell apart: a function calling
  itself, with an interrupt in the few instructions of the inner call's exit, can lose the outer
  call from the chain; a call past the list's 96 whose exit never runs leaves stale rows until a
  shallower entry clears them.
- **Naked functions have no hooks.** GCC puts the entry hook's call even in a naked function,
  ahead of its assembly. SOS's `hardfault_entry` is marked `no_instrument_function`, and the
  SDK's `multicore.c` and `thread_local.c` are built without the hooks.
- **The list keeps 96 calls.** A deeper chain is marked `the innermost missing`.
- **The image is about 570 KB bigger** than without the option.

## Test commands: SD card read timing

The test image also has `sd rbench`, which times card reads (#1005, used for #357's
large-directory numbers). It only reads, and is root's (the console, or `ssh root@<host>`).

| Command | What it does |
|---|---|
| `sd rbench [N]` | Reads N sectors (a multiple of 64 up to 4096; default 256) from the volume's first sector (its first line still calls them the root directory's, as over FatFs), 1 to 64 sectors per card command, and prints ms per sector on the card alone and decrypted, then decryption alone. The decrypted row reads past the read-ahead (#1007), so it measures the card and decryption only. |
| `sd rbench dir <path>` | Times two full lookup scans of `<path>` (an `fs_stat()` of a name that isn't there; `<path>` resolved against the working directory): sectors read, card reads, ms. This goes through the file layer, ext4 and the read-ahead, as a real lookup does. |

A scan is one file system call that can't feed the watchdog, so `<path>` must be small enough to
scan within `SOS_WATCHDOG_MS`: a few thousand entries is fine, a maildir near #357's limit
(~24,000 entries) is not.

## Test commands: a stack canary that fails

The test image also has `crash canary` (#295), for seeing the stack canaries work on a board
([how they work](security/design.md#stack-canaries)). It overruns a 16-byte buffer on the stack
of a function built with a canary, by 48 bytes. The canary's check fails before the function
returns, and the board resets at once. After it comes back:

- the boot log has `last reset: stack smashing detected on core 0, at 0x1000.... (sp 0x2008....)`
  as an error;
- `uptime` says `(last reset: stack smashing)` and, on its own line, the same text as the log;
- `uptime history` lists the boot with the reason `stack smashing`;
- `health` shows the `resets` check as WARN: `last reset: stack smashing detected on core 0 (see
  uptime)`.

The boot log's `stack guard: the TRNG gave no bits at boot` warning, and a `trng` health check of
WARN `stack guard seeded without the TRNG at boot; TRNG now passes`, mean the guard came from the
fallback; on a healthy board neither appears.

To check the record on core 1, run the same overrun from Lua, which runs on core 1 (the image
needs Lua): `lua -e 'sos.crash_canary()'` (test builds only). The boot log then says `on core 1`,
and `sp` is inside Lua's stack. On a Pico Plus 2 W there is no reset: core 1's memory protection
is on, so only the script ends (`lua: lua -e stopped: stack smashing detected at 0x...`).

`sos.fault(how)` (test builds, Pico Plus 2 W) does what that protection must refuse or contain
([lua-arena.md](design/lua-arena.md) §5.5 to §5.7). `how` is one of:

- `bss`, `block`, `stack`, `arena`, `end`: write outside the script's memory (core 0's statics, below its
  block, past core 1's stack, below and past the arena; `arena` needs one in PSRAM, not `lua -s`);
- `code`: run data; `overflow`: use up core 1's stack; `panic`, `assert`, `canary`, `undefined`: what
  the names say;
- `hang`: loop in C, so that Ctrl-C or `core1 stop` has to cut it off after 10 s;
- `irq`: fault in an interrupt handler, which **resets the board**;
- `flash`: fault while core 0 waits for core 1 before the next flash write (any saved setting makes one,
  within 20 s): the write must still succeed, about a second late (with no write in
  that time it returns false);
- `read`: read all of core 0's memory, which is allowed: returns true.

Each but `read`, `hang` and `irq` ends the script with a message, logs two error lines, and leaves the
`core1` health check at WARN until the next boot. A write that gets through returns false.

A reset within 3 minutes of a boot at 200 or 218 MHz is a failed trial of that clock, and the board
goes back to 150 MHz (`man clocks`): wait those out before `sos.fault("irq")`.

The address is just after the failed check (the `bl __stack_chk_fail` at the end of the function
that overran; the address minus 4 is that call). To name the function, with the image's ELF:

```sh
arm-none-eabi-addr2line -f -e build/sos.elf 0x1000....
```

Here it names `smash` in `src/core/fault.c`; `build/sos.dis` shows the same. An image built with
`-DSOS_STACK_PROTECTOR=OFF` has no canaries: there the overrun returns to a corrupted return
address and ends in a hard fault instead.

## Test commands: the RTC crystal's load

`timectl load 7` and `timectl load 12.5` (root's) set the PCF8523's crystal load (CAP_SEL;
see [RTC crystal load](time.md#rtc-crystal-load)) without a reflash, so a board run can show the
bit and put it back. `timectl load` shows the load in force and the build's. The change is logged
(`rtc: crystal load set to 7 pF (was 12.5 pF), by test command`) and makes the next sync a new
drift baseline, as a boot that changes it does. It is not a setting: the configuration isn't
touched, and the next boot sets the build's `SOS_RTC_LOAD_PF` again.

## Profiling the TLS handshake

An image configured with `-DSOS_TLS_PROFILE=ON` (off by default; issue #219) times wolfCrypt's
slow operations during each TLS handshake and logs a profile when the handshake ends. The
linker's `--wrap` sends nine wolfCrypt entry points to `src/tls/tls_profile.c` (the list is in
`CMakeLists.txt`); the timers count only during a handshake's `wolfSSL_connect()` calls, on
core 0, and pass every other call (SSH, self-tests) straight on.

```sh
tools/build-dir.sh build-prof && cmake --preset debug -B build-prof -DSOS_TLS_PROFILE=ON && ninja -C build-prof sos
```

Flash it, then on the console:

```
log history debug
http get https://letsencrypt.org/robots.txt
dmesg -f daemon
```

The profile is logged at debug level (facility daemon), which the history doesn't keep by
default; `log console debug` prints it as it happens instead, and `log file debug` writes it to
`/sys/log/daemon.log`. Three lines per handshake:

```
tls prof letsencrypt.org done: steps ms/B 1/0 0/0 40/4310y 80/0y 41/0 3/0; longest #4 state 1->1; 2 yields; wolf heap peak 41230, net tag peak 52114
tls prof ops n:ms:longest: x25519k 1:9:0 x25519s 1:9:9 ecdsav 1:20:20 rsav 2:30:30 certp 2:40:40 dec 1:2:2
tls prof chain p256/ecdsa384 p384/rsa256
```

- **steps**: each `wolfSSL_connect()` call in order (the first 16), its time in ms and the bytes
  wolfSSL read during it; `y` marks a call that ended in a certificate yield (wolfSSL returns
  after each certificate of the chain, `WOLFSSL_ASYNC_CERT_YIELD`, so a chain of n certificates
  takes n of them; `yields` counts them). `longest` names the longest call and wolfSSL's
  `connectState` before and after it (`enum ConnectState` in wolfssl/internal.h; the calls
  inside the server's flight all stay at 1). The outcome is `done`, `failed` or
  `unfinished` (timed out, or closed during the handshake). The heap figures are this
  connection's wolfSSL peak since `tls_open()` (as `http` prints it) and the `ssh/tls` tag's peak
  since boot. Since #1120 the roots file's buffer and the other certificate store blocks count
  under `certs`, not `ssh/tls`, so the peak is lower than in earlier builds' logs.
- **ops**: per operation, calls, ms in the whole handshake, and ms in the longest step. `x25519k`
  / `x25519s` X25519 key share and shared secret, `p256k` / `p256s` the same for P-256,
  `ecdsav` ECDSA verifications, `rsav` RSA PKCS#1 v1.5 verifications, `pssv` RSA-PSS
  CertificateVerify, `psscv` RSA-PSS certificate signatures, `certp` the certificates' parse
  *including* their signature checks (so `certp` overlaps the verify rows), `dec` the profiler's
  own decoding of the chain for the third line (subtract it).
- **chain**: the server's certificates, leaf first, as key/signature algorithm.

`--wrap` only redirects calls between object files: work a wolfCrypt file does inside itself
(the ECC and RSA math under the wrapped calls) is inside those totals, but whatever runs in
wolfSSL's own code between them (hashing the transcript, HKDF, decrypting records, X.509 name
and extension parsing outside `certp`) is only the remainder of the step's time.

## Editor

`.vscode/` configures VS Code to use [clangd](https://clangd.llvm.org/) (extension
`llvm-vs-code-extensions.vscode-clangd`) with the compile database CMake writes to
`build/compile_commands.json`, and disables Microsoft C/C++ IntelliSense, which reports bogus
include errors for this project. `--query-driver` assumes the toolchain is in `/usr/bin`; adjust
it in `.vscode/settings.json` if yours is elsewhere. Run `cmake --preset debug` once so the
compile database exists.

## Git hooks

`.githooks/pre-commit` refuses a commit that stages a private key, whose generated files are
stale, or that adds or changes a shell script shellcheck faults. The generated files are
`docs/commands.md` (built from `man/*.txt` by `tools/man-bundle.sh`) and the time zone bundle
(see "Time zone bundle" below). Turn it on once per clone (every worktree of the clone shares the
setting):

```sh
git config core.hooksPath .githooks
```

It runs `tools/man-bundle.sh --check` on the staged files, not the working tree, and only when
the commit touches `man/`, `docs/commands.md` or the two scripts. If it refuses, run
`tools/man-bundle.sh` and stage `docs/commands.md`. If merging a branch that also changed the
pages conflicts there, regenerate it instead of resolving the conflict by hand.

`git commit --no-verify` skips the hook, and a clone may not have it turned on, so the hook is
only the early warning: CI runs every one of its checks on each pull request, the host tests
`man-bundle` and `tz-bundle` (`ctest`) and `just lint` for the scripts and the keys.

**`man/pages.tar.gz`**, the archive `man install` downloads, is not rebuilt with the pages: it is
binary, so any two branches that rebuilt it would conflict. Leave it out of a pull request that
changes a page. [Step 0 of a release](releasing.md) rebuilds it, and the release gate refuses a
stale one. Until then `man install` on an image of `main` gives the pages as last rebuilt; for a
board with this checkout's pages, run `tools/man-install.sh root@<host>`. A branch that already
rebuilt it and conflicts takes main's: `git checkout origin/main -- man/pages.tar.gz`.

The hook also runs [shellcheck](https://www.shellcheck.net/) on the shell scripts the commit
adds or changes, as staged, and refuses the commit if it reports anything. A script is a file
whose first line is a `sh` or `bash` shebang, whatever its name. Fix the script, or, for a
finding that is wrong in that place, add a `# shellcheck disable=SCnnnn` line above it saying
why. A script the commit doesn't touch isn't checked, so another script's finding (a newer
shellcheck's, say) doesn't hold the commit up; a commit that changes `.shellcheckrc` or
`tools/lint-shell.sh` checks them all. When a script takes in another by a fixed path (`.`,
`source`), shellcheck reads that one too, changed or not (`external-sources` in
`.shellcheckrc`), so the script gets the same findings here as in `just lint`. Without
shellcheck installed the hook skips this with a note. `just lint` (or `tools/lint-shell.sh`)
checks every script in the working tree; `.shellcheckrc` holds the settings. The host test
`lint_shell` tries the hook and the script in a scratch repository.

**Private keys.** The repository is public, so a key committed once is published for good. The
hook refuses, on every commit, a staged file holding a private key and any file under `keys/`
other than the published dev keys and their README. A key is a PEM `-----BEGIN ... PRIVATE
KEY-----` marker (OpenSSH's included) followed by a base64 body, wherever it sits on its line
(indented, quoted in source, after a BOM, in a binary file); a GnuPG secret key block; a PuTTY
key; or a DER private key (PKCS#1, PKCS#8, encrypted PKCS#8, SEC1), known by its first bytes. A
file named like a key container (`*.der`, `*.p8`, `*.pk8`, `*.key`, `*.p12`, `*.pfx`, `*.ppk`,
`*.jks`, `*.keystore`) is refused whatever it holds. A marker quoted without a key body, as tests
do, passes. It names the file; unstage it with
`git rm --cached <file>` and keep the key outside the repository. The only keys allowed are the
ones published on purpose, listed in `tools/lint-keys.sh` (`keys/dev-INSECURE-*.pem` and the
fuzz targets' `tests/fuzz/keys/user-INSECURE-*`). `.gitignore` ignores `*.pem`, `*.key`, `*.p12`
and `*.pfx` (except those keys and the test certificates in `tests/data/certs/`), so `git add .`
doesn't stage one. `just lint`, and so CI, runs the same check over the working tree
(`tools/lint-keys.sh`), for a clone without the hook or a `--no-verify` commit.

`just lint` also runs `tools/lint-tests.sh`, which fails when a host test is defined but never
run: a `TEST(name)` in `tests/*.c` with no `RUN(name)` in the same file (#340). GCC only warns
about such a test, and its suite passes without it. The `tests_are_run` ctest runs the same
check.

And `tools/lint-messages.py`: a usage line or a command's own error printed with
`shell_printf()` goes into a pipe or a `>` file when the output is redirected, and corrupts the
data; `shell_eprintf()` keeps it on the terminal (#369). It flags `shell_printf(sh, "usage: ...")`
anywhere in `src/`, and `shell_printf(sh, "<name>: ...")` in the handler of command `<name>` (from
the `shell_cmd_t` tables) and the functions of its file it calls. A hit that can't reach a pipe
goes in `tools/lint-messages.allow` as `<file> | <start of the message> | <why>`, for example a
stage's usage, refused while the line is parsed and before the pipeline opens. Review checks the
reason of every new entry. An entry that no longer matches anything fails the check too. The
`lint_messages` ctest runs it.

And `tools/lint-fs-headers.py`: outside `src/fs`, nothing includes lwext4's headers (`ext4*.h`),
so the card is reached through the file layer alone ([ext4.md](design/ext4.md) §8 and §4.6,
rule 1; #1198). It checks every `#include` in the `*.c` and `*.h` files of `src/` and `tools/`,
whatever path comes before the name; the layer's own `fs/ext4_*.h` pass. `lib/`, `src/fs` and
`tests/` aren't checked: the host tests drive the backend from below. There are no exceptions. The
`lint_fs_headers` ctest runs it on the tree, and `lint_fs_headers_check` on planted files.

And `tools/lint-sd-log.py`: the card's code that a card job runs on core 1 (`sdcard.c`,
`sdcrypt.c`, `readahead.c`, `sdstat.c`, `sdfault.c`) calls none of the log's own functions
(`log_msg()`, `log_vmsg()`, ...) outside `sd_log()`, which sends core 1's lines to the job's sink
instead: `log_msg()` isn't safe from core 1 ([card-jobs.md](design/card-jobs.md) §5.4). Comments
and strings don't count. The `lint_sd_log` ctest runs it on the tree, and `lint_sd_log_check` on
planted files.

And `tools/lint-printf.py`: `shell_printf()` and `shell_eprintf()` format into 256 bytes, so a
longer message is cut (it still ends in a newline, and the first cut from each format is logged
at debug level: `log history debug`, then `dmesg`). It flags a format over 200 bytes in either
call (adjacent literals joined, string macros expanded, each branch of a `?:` on its own); split
such a message into one call per line (#650). The `lint_printf` ctest runs it on planted formats
and on `src/`.

## Time zone bundle

`tz/zones.bundle` gives each IANA time zone's current rule, one line per zone, for example
`Europe/Madrid CET-1CEST,M3.5.0,M10.5.0/3`. It's the file `timectl zone` reads on the card (#240).
It's committed, so nobody needs to build it except whoever updates the release.

- **To update:** write the new release (for example `2026g`) in `tz/VERSION` and run
  `just bundle-tz` (`tools/tz-bundle.sh`), then commit `tz/VERSION`, `tz/zones.bundle` and `tz/zones.bundle.gz`
  (the bundle gzipped with `gzip -9n`: what `timectl zone install` downloads, #994; its SHA-256
  is compiled into the firmware by `cmake/bundle_hashes.cmake`). `tools/tz-bundle.sh --gzip`
  writes the `.gz` alone from the committed bundle. The diff shows which zones changed.
- **What the script does:** it downloads `tzdata` and `tzcode` for that release from
  `data.iana.org` and checks both detached signatures against `tz/maintainers.asc`. That is the
  TZ Coordinator's key, and its fingerprint is pinned in the script. It then builds `zic` from the
  release's own code, compiles the zones (`-b slim`), and keeps each zone's footer rule. The same
  release always gives the same bytes.
- **What it needs:** `gpg`, `curl`, `make`, a C compiler, and network access.
- **If the signature check fails, stop.** A release signed by a different key means finding out
  why before changing the pinned fingerprint.

The pre-commit hook and the host test `tz-bundle` run `tools/tz-bundle.sh --check`, which needs
no network. It checks that the header names `tz/VERSION`, that every name and rule fits the
board's config fields (39 and 63 characters), and that `tz/zones.bundle.gz` inflates to
`tz/zones.bundle` (the inflated bytes are compared, not the gzip bytes, which another gzip may
make differently).

## Static analysis

`just tidy` (`tools/tidy.sh`) runs clang-tidy, with the clang static analyzer, on SOS's own C
sources: `src/` and `tools/host/`, not Lua, wolfSSL, wolfSSH, the SD card driver or the copied
pico-sshd. It reads three compile databases: the host tests' (`build-tests/`) for the sources the
tests build, the firmware's (`build/`, debug preset) for every firmware source, those the tests
also build included (their firmware-only `#if` branches and 32-bit integers are analysed too),
and `build-tidy/` (the debug preset with `SOS_BURN_IMAGE`, `SOS_PERMANENT_COMMANDS`, `SOS_TEST_COMMANDS` and
`SOS_TLS_PROFILE` on) for the sources only those options build. It configures any of them that
is missing, and configures one again when a CMake file it read has changed since (#1025), so a
worktree older than a new generated header still finds it. A full run takes about five minutes; `just tidy src/files/path.c` checks named
files only. It exits 1 if anything is reported, and 2 if clang-tidy couldn't do its job (not
installed, a crash, no ARM toolchain), showing its errors: it never says "no findings" then.
`tools/tidy-changed.sh <base>` checks the C files a branch changes, and the sources that include
a header it changes (under `src/`, `tools/host/`, `config/` or `tests/`), directly or not:
`tools/tidy.sh --including <header>` asks `clang-scan-deps` (clang's own dependency scanner,
about 2 s for the three databases) with each database's own commands, so an include behind an
`#if` counts as clang-tidy sees it. A header nothing includes is named and checks nothing. If the
scan fails, every source is checked, and the log says `scan failed: full check`. Everything is
checked when a header is removed, renamed or outside those folders, or when the tidy setup, a
CMake file, `CMakePresets.json`, another file under `config/` or anything under `lib/` changes
(#1068).
Both take `--shard I/N` (first) for the Ith of N parts of that work, as CI splits it (#1068): the
work is a list of (database, file) pairs, sorted, and pair k goes to part (k mod N) + 1.
`tools/tidy.sh --list` prints the pairs instead of checking them, and
`tools/tidy-shard-check.sh N` checks that N parts cover every pair exactly once, that they read each
of the host tests' files as often as the whole does, and that the repeats (below) were found.
`tools/tidy-including-check.sh`
checks `--including` against direct `#include` lines and its fallbacks. A change of a
few sources (up to 12) isn't split: part 1 checks them all.

clang-tidy reads a file once for every entry in its database, and each host test that builds a
source adds one. `tools/tidy-reads.py` leaves out an entry that would read the same text as
another: the same files included, the same options, and the same value for every macro of the
command line that those files mention. If it can't tell, the entry is read, and if its scan
fails, all are. `SOS_TIDY_ALL_READS=1 just tidy` reads every entry (over an hour of CPU for
`src/fs` alone), and `tools/tidy.sh --list-reads` shows how often each file is read.

`.clang-tidy` says which checks are on and, for each one turned off, why. For a finding that is
wrong in one place, prefer a change the analyzer can follow (an explicit terminator, a zeroed
buffer); failing that, put `// NOLINT(<check>): <why>` on the line.

Reads of uninitialized memory are the MemorySanitizer lane's: nightly in CI (see [CI](#ci)).

The host tests also build with clang (`tools/build-dir.sh build-tests-clang`, then
`CC=clang cmake -S tests -B build-tests-clang`), which
warns about a few things GCC doesn't.

## CI

`.github/workflows/ci.yml` runs on every pull request, every push to `main` and nightly on
`main` (01:41 UTC), on GitHub-hosted runners, in an `archlinux` container. Arch has the same
compilers as the development machine (GCC, arm-none-eabi-gcc, clang-tidy), so a warning that
fails here fails locally too. Its jobs, side by side:

- **what the PR changes:** a few seconds; every other job waits for it. On a
  pull request whose every file is under `docs/`, the host job runs `just lint` but not
  `just test`, and the Fortify job is skipped (a skipped job satisfies a required check): such
  a PR finishes in about two minutes rather than fifteen. Lint still runs because
  `tools/lint-keys.sh` checks every file, `docs/` included, behind a pre-commit hook that
  `--no-verify` skips. The exception is `docs/commands.md`, which is generated from `man/` and
  checked by the host test `man-bundle`. A file anywhere else, including a top-level or `src/`
  `README.md`, runs everything. Every other event (a push to `main` or `release/**`, the
  nightly run, a manual dispatch) runs everything, so the release gate never sees a skip. If
  this job fails, the host tests run. The Fortify job is also skipped when the PR changes
  only documents, manual pages, the justfile and scripts in `tools/` (not `tools/host/`, which is
  C, nor `test-changed.py`, which that job runs): the scripts' tests run in the host job.
  The clang-tidy parts are skipped when nothing clang-tidy checks changed (documents, manual
  pages, the justfile, scripts other than the tidy ones, the host tests' `tests/*.c`), and the
  required check **clang-tidy** then passes; a part skipped for any other reason fails it.
  The features shards build nothing when no changed file goes into the firmware or its build
  (documents, the manual's pages, `tests/`, the justfile, scripts the build doesn't run;
  `man/pages.tar.gz` counts, as the image holds its hash). They still start, and pass in seconds: each is a required
  check, and a matrix job skipped by `if:` reports under its unexpanded name
  (`features ${{ matrix.shard }}/6`), so the required `features 1/6` would never report.

- **apps** and **C programs:** `just test-apps` (the apps in Lua) and `just test-sdk` (`sdk/` and the apps in
  C), for a pull request that touches `apps/` or `sdk/` (and what of `src/` C programs or their emulator use). Files there start no
  other job's work but lint. The compiler compiling all of itself (`sdk/tests/self.sh`, or `ALL=1
  sdk/tests/card-source.sh`: half an hour of processor time) is run by hand.

- **host tests and lint:** `just test` and `just lint`. On a pull request the slow ext4 sweeps
  run only when it touches what they are built from (`tools/test-changed.py`,
  [testing.md](testing.md#the-slow-ext4-sweeps)), here and in the Fortify job; every other event
  runs them all. A host suite skipped for a missing
  dependency (a CMake warning locally) fails the job, and so does any compiler warning
  (`warning:` in the log, counted as `tools/features.sh` counts them; no `-Werror`, #195).
- **clang-tidy 1/6 to 6/6, then clang-tidy:** on a pull request, `tools/tidy-changed.sh` checks
  the C sources the PR changes and those that include a header it changes, and all of them if it
  removes a header or changes `.clang-tidy`, the tidy scripts or a CMake file (in
  `tests/CMakeLists.txt`, only a line that sets something for every test; one about a suite checks
  the sources it names; in the top `CMakeLists.txt`, any line but one listing sources). On `main` and in the nightly run, every source
  (`tools/tidy.sh`). The work is split over six jobs (`--shard I/6`, #1068); part 1 also runs
  `tools/tidy-shard-check.sh` and `tools/tidy-including-check.sh`. The job **clang-tidy** after them passes only when every part
  did, or when they were skipped as above, and lists each part's result: it is the check branch protection requires, not the parts.
  `tools/tidy-changed.sh origin/main` does the PR check locally.
- **features 1/6 to 6/6:** `tools/features.sh --shard I/6`, together every `just features`
  combination and the cache check: the debug preset with each option off, plus the
  `release` and `minsize` presets (the optimised builds, whose warnings and `-DNDEBUG` differ),
  the Pimoroni Pico Plus 2 W as Debug and Release (`plus2w`, `plus2w-release`, as
  `tools/release/build.sh` builds it, #662), the burn image and the images with the permanent commands (built only). Any warning fails a shard. They are signed with the public development key
  (`keys/dev-INSECURE-1.pem`), so the seal and `tools/seal-check.sh` run too. A failed shard
  uploads its build logs.
- **host tests (Fortify):** the host tests, and every fuzz target's replay of its corpus (no
  fuzzing time), built `-O2 -D_FORTIFY_SOURCE=3 -fsanitize=bounds -fno-sanitize-recover=all`
  without ASan (`SOS_TEST_FORTIFY`). It catches overflows that stay inside one object, such as
  a copy that runs past one struct field into the next: the memory is valid, so ASan doesn't
  see them. Its suite `fortify` checks the build itself: a `strcpy` past a field and an index
  past a field's array must each stop a child process, and `fortify_linked` checks that the
  tests call glibc's checked copies (`__memcpy_chk`, `__strcpy_chk`). Warnings and skipped
  tests fail it as in the host job. The branch protection rule requires it (since 2026-12-04),
  and so does the release gate (`REQUIRED` in `tools/release/gate.sh`, #997). Locally:

  ```sh
  tools/build-dir.sh build-fortify
  cmake -G Ninja -S tests -B build-fortify -DSOS_TEST_SANITIZE=OFF -DSOS_TEST_FORTIFY=ON
  cmake --build build-fortify && ctest --test-dir build-fortify -j8
  ```

  The same job then builds every libFuzzer program (`fuzz_<target>`, what `just fuzz` runs)
  with clang and `-DSOS_FUZZ=ON`, without running them (#1109): those link their own copies of
  some libraries, so one can stop linking while its replay still passes. A clang warning fails
  it too (#1129): clang warns where gcc doesn't, such as `-Wsign-conversion` from an enum.
  Locally:

  ```sh
  tools/build-dir.sh build-fuzz
  CC=clang cmake -G Ninja -S tests -B build-fuzz -DSOS_FUZZ=ON
  cmake --build build-fuzz --target $(grep -oP '^\s*sos_fuzz\(\K[a-z0-9_]+' tests/CMakeLists.txt | sed 's/^/fuzz_/')
  ```

  Under glibc's own malloc, `malloc_usable_size()` (what `heaptag.c` counts) is a little more
  than the size asked for (4104 for 4096), where ASan gives the size exactly: a test that
  checks a tag's bytes asks the allocator what a block counts as (`test_tar.c`, `hash_block()`).

**The nightly run and toolchain drift.** `archlinux:latest` moves: a new shellcheck, GCC or
clang-tidy can fail code that passed yesterday (shellcheck 0.12.0's SC2337 failed every PR's
lint on 2026-12-06, #1073). The nightly run is there so such a change breaks `main` once,
overnight, rather than the next pull request. Its start is best-effort: GitHub starts
scheduled runs late, often by hours (about 9 h in 12-2026), so 01:41 UTC lands it before the
PST working day. Every run's setup step prints one `tool versions:` line (shellcheck, clang,
gcc, python, cmake and, for firmware jobs, arm-none-eabi-gcc), and the `tool versions` group
under it has the rest: compare it with the last green run to see what moved.

- **Who sees a failure:** GitHub emails a failed scheduled run to whoever last changed the
  workflow's `schedule:`. Every session checks `main`'s CI, the nightly included, before it
  merges: a red nightly on `main` comes before any new merge.
- **What to do:** fix forward on `main`, in a small PR of its own that rewrites what the new
  version flags, keeping each check's meaning (#1073 is the example). Never pin the tool, never
  disable the check, and don't merge other PRs around a red `main`: they would fail the same
  way. Re-run a failure only once it's clear it was the runner, not the code.

A second workflow, `.github/workflows/msan.yml`, runs the host tests nightly (and on demand) under
MemorySanitizer: reads of uninitialized memory, which the ASan/UBSan build above doesn't see.
It is not a required check. Locally:

```sh
tools/build-dir.sh build-msan
CC=clang cmake -S tests -B build-msan -G Ninja -DSOS_TEST_SANITIZE=OFF -DSOS_TEST_MSAN=ON
cmake --build build-msan && ctest --test-dir build-msan -j8 -E '^(sdcrypt|seal)$'
```

It leaves out `sdcrypt` and `seal`, which link the system's OpenSSL: MSan needs every library
instrumented, and to it whatever an uninstrumented libcrypto writes looks uninitialized. `k256`,
`tls_conn`, `tls_yield` and `tls_keyupdate` link it too and do run: they say where it runs and what
it gave (`tests/msan_openssl.h`), which a new test with OpenSSL should do as well. Everything else
is built from source and instrumented.
Known reports in third-party code would go in `tests/msan.supp`, each with its reason (the two
in FatFs went with its tests in ext4.md §17's step 5, and none is listed now); a new report is a
bug to fix, not a line to add there.

A third, `.github/workflows/release.yml`, makes a release from a tag `v*` (issue #658;
docs/releasing.md has the whole process). It runs in five jobs:

1. **gate:** `tools/release/gate.sh`. The tag must be a release name (`vMAJOR.MINOR.PATCH` or
   `-rc.N`), annotated, signed by a key in `main`'s `keys/allowed_signers` and with a message.
   It must name a commit on `main` (or, for a patch release, on a protected `release/vX.Y`
   descending from `vX.Y.0`), and that commit's checks must be green: the 9 in `REQUIRED`,
   every check above.
2. **build:** `tools/release/build.sh` builds every target (`release`, `minsize`,
   `plus2w`) from scratch, unsigned, without ccache and without a warning, as Release,
   as a check: the images are deleted and only the build log is uploaded. No image leaves the
   workflow until the Pico SDK carries cyw43-driver v2.0.0 (THIRD_PARTY.md,
   [building.md](building.md#release-images-and-wi-fi)). It uses no Actions cache (the setup
   action's `caches: "false"`): the Pico SDK is cloned at its pinned commit and picotool built
   in the job's own pinned container, and no ccache directory is restored. The SDK tree must
   match its commit. `just features` (and CI's feature shards) builds plus2w both ways,
   with the debug preset's `-Og` and as Release (`plus2w-release`, #662), so a warning only
   `-O2` shows fails the PR that causes it, not the release. Each image's
   `SOS-COMMIT` must be the tagged commit and its `SOS-VERSION` the tag.
3. **deps:** in the same container and checkout, `tools/release/deps.sh` writes the dependency
   table (refusing a library tree with changes), `tools/release/licenses.sh` the license texts
   (`sos-<tag>-licenses.tar.gz`, refused without every text) and `tools/release/source.sh` the
   source archive (`sos-<tag>-source.tar.gz`: the tree and its submodules at their pins, not
   the Pico SDK).
4. **package:** `tools/release/package.sh` adds the man and time zone bundles,
   `provision.conf.example` and `SHA256SUMS` to the deps job's files, then refuses the lot if
   `tools/release/no-image-check.py --release` finds an image (by name, or by content: an ELF's
   or UF2's magic anywhere, an RP2350 image's block marker, Intel HEX; gzip, tar and zip opened
   by their magic and nested ones too, a tar read to its end, a zip only if every byte of it is
   accounted for, other compressed formats refused; but
   for an exact list of test files in the source, each up to a size), the Wi-Fi blob,
   `local.cmake`, or a file whose name isn't one package.sh makes. `tools/release/notes.sh` writes the curated notes: the tag's message, the
   settings format against the previous release's, how to build each target (with the Pico SDK's
   commit), and the dependency table. Every job runs `no-image-check.py` on what it uploads as
   an artifact, before uploading.
5. **publish:** runs `tools/release/no-image-check.py --release` again on exactly the files it
   uploads, attests their build provenance and creates the GitHub Release, a pre-release for
   `v0.x` and candidates. It runs in the `release` environment, so it starts only after the user
   approves the deployment on GitHub.

The release container is pinned by digest, and its packages come from the Arch Linux Archive of
the same day (the setup action's `archive-date`), so a release can be rebuilt with the same
tools. Move both together, by hand, between releases.

A pull request that changes the release tooling runs the workflow as a dry run under a
stand-in tag, `v0.0.1-rc.1`, and so does a workflow_dispatch. The gate checks the newest `main`
commit in the branch (a check still running there isn't judged), and every build, the deps
job, the packaging and the notes run. The release files and the logs are kept as workflow
artifacts for 7 days, with no image among them. A dry run skips the publish job, the only one
with the `release` environment and write permissions: it makes no tag, attestation or Release.

To see locally what a release would hold, from a clean checkout:

```sh
for p in release minsize plus2w; do
    tools/release/build.sh $p v0.0.1-rc.1 dist || break
done && tools/release/licenses.sh v0.0.1-rc.1 dist &&
    tools/release/package.sh v0.0.1-rc.1 dist dist/release
```

`.github/actions/setup` installs the tools: Arch packages, the Pico SDK 2.3.1 and picotool 2.3.1
(built once, then cached), and one ccache per job. The submodules under `lib/` are checked out
at their pinned commits, so CI doesn't use `local.cmake`. No job touches a board or needs a
secret. A newer push to a pull request cancels its run still going; runs on `main` are never
cancelled, so every commit there is tested to the end. A pull request runs the workflow as it is on `main` merged with the branch, so a branch
made before the workflow existed gets CI too. A push to such a branch without a pull request
doesn't.

Pushes to `release/**` branches run the same jobs: a branch for patching an older release
(docs/releasing.md, "Patch an older release") needs its commits checked for the release gate.

`main` is protected: a pull request merges (`gh pr merge N --merge`) only when the 9 required
checks above are green, documentation-only ones included. Wait for them; don't try to get around it.
GitHub deletes a pull request's branch on merge, so after a merge delete only your local branch
(`git branch -D <branch>`), with the worktree (`git worktree remove`).

Arch is a rolling release: a new GCC can bring new warnings to CI before this machine updates.
Fix the warnings, as you would after a local update.

## Fuzzing

`tests/fuzz/` holds libFuzzer targets for the parsers of what reaches the board from outside:
`http` (an HTTP server's response, and URLs), `nts_ke` and `nts_ntp` (a time server's replies;
the NTP target's stand-in AEAD accepts any tag, so the encrypted fields are fuzzed too),
`certbundle` (`/var/conf/tls/roots.pem`), `certchain` (certificates from servers and AIA downloads, and `/var/conf/tls/roots.pem` as `tls roots add` rebuilds it), `config` (the configuration record in flash, which USB
provisioning can write; the target writes a valid CRC around the fuzzed bytes), `setrec` (the next
settings record: what two copies in flash can hold, and saves, repairs and erases with the power
cut or a dead sector), `settab` (the fields of the three settings records: what is taken is within
its bounds and saves the same again), `ping` (ICMP
replies and errors), `terminal` (key sequences and text for display), `words` (the shell's
tokenizer: a typed line split into words, quotes removed in place), `sums` (a checksum list for
`sha256sum -c`, split into lines and each line parsed), `gz` (what `gunzip` and `zcat` read:
each input is decoded in one piece and in pieces, which must agree), `unzip` (the whole command,
listing and extracting, on any archive) and `tar` (what `tar tf` and
`tar xf` read, the same way; every name the extraction rules accept must stay under the target
directory). `httpd_conf` (the web server's rules file, `/var/conf/httpd.conf`) and `httpd_page` (a
file's name in the page that lists a directory) are for running by hand: their `sos_fuzz_by_hand()`
lines in `tests/CMakeLists.txt` keep them out of the nightly run.

Six targets cover what an SSH client sends (issue #296). `sshd_auth`: the login name and the
keys a client offers, through the authentication callback `src/ssh/sshd.c` gives the server,
then a login's session as `ssh`, `who` and chat show it. The target includes `sshd.c` behind
stand-ins for pico-sshd's functions, lwIP and wolfSSH's header (`tests/stubs/sshd/`). Its input
holds users and keys listed for them; it must accept exactly a public-key request whose name is
a user's and whose key is listed for that user, byte for byte, and tell an unknown name from an
unlisted key. `sftp_fs`: what a logged-in SFTP client asks
of the card (paths, open flags, handles, offsets, lengths), over a card in memory. Nothing that
changes the card may reach the card with a protected path. The target checks that with its own
model of how the card reads a path, written apart from `src/files/path.c`: ext4's
(`tests/fuzz/ext4_model.h`), where `/` alone separates, `..` goes up and a name is its bytes.
The target's paths are as wolfSSH
passes them on, with `.` and `..` already removed (`wolfSSH_RealPath()`). `path`: a typed path
as the shell's file commands take it (`path_resolve()` against the working directory, then
`path_is_protected()`), checked against the same model, and the argument as typed, unresolved,
which `path_is_protected()` must also keep out (#299).

Two more run wolfSSH itself. The host tests build wolfSSL and wolfSSH with the firmware's own
settings: `tests/wolfssh_host/user_settings.h` includes `config/user_settings.h` and changes only
what a host can't use (the libraries `wolfssl_host` and `wolfssh_host`). The RNG's seed there is
a fixed sequence (`wolfssh_host_seed_reset()`), so the same input gives the same bytes from the
server. `test_wolfssh_host` logs a wolfSSH client in to a wolfSSH server over memory, as on the
board. Both targets run pico-sshd's real `server.c` over the fake lwIP described below
(`tests/fuzz/ssh_server.c` on `tests/fuzz/sshd_harness.c`), set up as `sshd.c` sets it up, over a
card in memory (`tests/fuzz/memcard.c`) that aborts if anything would change a protected path.
The harness's checks (the server comes to rest, every slot is given back) apply to them too:

- `ssh`: everything a client sends, from its version line on: algorithm negotiation and the
  key exchange. After NEWKEYS the stream is encrypted, so mutations there fail the MAC. The
  seeds are recorded OpenSSH sessions that replay byte for byte past login, because the
  server's RNG is fixed. `tests/fuzz/record-ssh.sh` records them with `ssh` and `sftp` against
  `sshd_tcp_record --raw`, logging in with the test keys in `tests/fuzz/keys/`. Each seed's name says how
  far it got (`seed-none-`, `seed-auth-`, `seed-login-`, `seed-sftp-`), and ctest's `ssh_seeds`
  fails when one no longer gets that far. Record them again when that happens (after a change
  to wolfSSH, its settings or `server.c`).
- `sftp`: what a client sends once logged in, in the clear. The server starts where a login has
  just finished, before any keys, and the input is a list of messages (a 16-bit length, then
  the message), each sent as a packet. That reaches channel requests, the shell channel and
  wolfSSH's SFTP server (`wolfsftp.c` through `src/ssh/sftp_wolf.c`) with no decryption in the
  way. Its seeds come from `seeds.py`; ctest's `sftp_seeds` checks they still get as far as
  their names say.

Four cover the SSH client ([design/ssh-client.md](design/ssh-client.md)). `sshc`: what a server
sends, through `src/ssh/sshc.c` and wolfSSH's client, from the version line on (the sessions
`seed-ready-*` replay past their logins; ctest's `sshc_seeds` checks they still do, and
`build-tests/test_sshc --record <file>` and `test_sshc_openssh --record <file>` record them again),
or in the clear from the login or from the running command on. `sshc_known`: the known hosts file,
the sealed key's file and a typed host. `sftpc`: the answers an SFTP server gives `scp` and
`sftp`. `sshc_term`: what an interactive session sends to the terminal, and what is typed into it.

`sshd_tcp` runs pico-sshd's real `server.c`, set up as `sshd.c` sets it up, with real wolfSSH,
over a fake lwIP (`tests/fuzz/fake_lwip.c`,
[design/sshd-server-fuzz.md](design/sshd-server-fuzz.md)). Its input is a script of TCP events
on up to 4 connections against the 3 slots: connect, data, FIN, reset, ACK, poll, time,
service passes, output bursts, and lwIP calls made to fail. The fake frees pcbs and pbufs when
lwIP would, so a later use is an ASan report. It aborts on an lwIP call made from thread
context without the lwIP lock, on heap use inside a callback (malloc and friends are wrapped),
and on a window reopened past what was delivered. The target also checks that the server comes
to rest with nothing arriving, and that once every client hangs up and the timeouts pass, every
slot and pcb is given back. Its start states skip the key exchange (`keyed`: user auth in the
clear) or the login (`logged in`), as the `sftp` target does. `SSHD_TCP_LOG=1` prints
`server.c`'s log lines, to see what an input reaches. Its `seed-rec-*` seeds are OpenSSH
sessions recorded through `server.c` and the fake lwIP (`tests/fuzz/record-sshd.sh`, the
`sshd_tcp_record` tool), so the fresh state gets past the key exchange too. Each is named by how
far it gets (`none`, `auth`, `login` or `sftp`), and ctest's `sshd_tcp_seeds` checks they still do;
record them again when it fails. The `ssh` and `sftp` targets run on the same harness.

`mail_sync` drives the mail sync engine (`src/mail/sync.c`) against a hostile IMAP server
(`tests/mail_fake_server.c`, shared with `test_mail_sync`) through the file layer on its card in
memory (`src/fs/fs_mem.c`, which answers as ext4 does; #430). The input chooses a folder (UIDs,
sizes, flags, UIDVALIDITY), up to three syncs with changes in between (new mail, expunges, a new
UIDVALIDITY, a lost or damaged state file, a stop part way), and one byte per server answer that
makes it lie: bodies larger or shorter than announced, data for the wrong message or section, no
EXISTS or UIDVALIDITY, expunges mid-answer, NO, junk lines, dropped connections. Between syncs it
can also rename a message's file to other flags or copy it beside itself. After every sync it
aborts unless the files in `cur/` are within their messages' limits, the sync's byte cap held,
`tmp/` is empty after a finished sync, every stored record's file is there under its name, nothing
was written outside the folder and its state, and the card kept room to spare (a full card is no
lie of the server's). After a complete sync `cur/` must hold exactly the stored records' files
(within the cap) and every listed message must keep its file; a listing that saw an EXPUNGE must
mark the sync unreliable, and an unreliable sync deletes nothing. The file's header lists every
check. `FMS_DEBUG=1` prints each sync and each lie, to read a crash. Its `seed-*` inputs come from
`seeds.py`; the `crash-*` ones are engine issues it found (fixed by #436 and #438). The sync on a
real ext4 volume, cut after every write, is `test_mail_sync`'s twin's (`mail_sync_ext4`): lwext4
with an `e2fsck` at each reset is too slow to fuzz on.

`mail_push` drives phase 2d's push (`src/mail/sync.c` with `src/mail/change.c`) on the same
fake server and card in memory. The input picks the server's capabilities (MOVE, UIDPLUS,
SPECIAL-USE), a Trash (marked `\Trash` or known only by name, or none), move targets (one a
255-byte name of quotes and backslashes), and up to four syncs. Before each later sync it makes
local changes through the real `mail_change_*()` calls (flags, deletes, permanent deletes with
a current or stale UIDVALIDITY, moves, also to the folder itself), each cut at a chosen card
step, and other clients change or expunge messages; a sync may be of Trash itself. After every
sync it aborts unless: stored records keep their files; a pending flag change is cleared only
once the server holds it; every folder name sent was in LIST, quoted, without CR or LF; no
plain EXPUNGE is sent, and a UID EXPUNGE names only UIDs that connection flagged `\Deleted`;
only messages the user deleted or moved leave the folder, permanently only by a confirmed
delete in a marked Trash; nothing is moved or copied into the folder itself, and no such
record survives a complete sync; COPY is used only without MOVE, once per message per sync;
and no command outgrows the session's buffer. The file's header lists every check, and
`FMS_DEBUG=1` prints each sync, change, lie and the commands sent.

`mail_pick` checks `mail_folder_pick()` (`src/mail/folder.c`) against a model of its contract:
the Trash and move targets chosen from a LIST whose names sit packed in one exactly sized
buffer, with near misses of every name (prefixes, case, CR, LF or NUL inside) and folders that
hold only folders.

`mime_roundtrip` holds what the board sends to what it reads with. Phase 4b's encoders
(`src/mail/mime_enc.c`) run first, then phase 3a's decoders (`src/mail/mime_*.c`) in 1-7 byte
pieces, and the text must come back:
- base64 exactly;
- quoted-printable with each LF as CRLF;
- RFC 2047 words, from any start column up to `MIME_2047_COL_MAX`, and display names, as the
  safe step shows the text.

`mime_enc` checks the encoders' output form against a decoder of its own. This one found that
plain ASCII shaped like an encoded-word went out raw (fixed in #461 by `mime_hdr_plain()`).

`mime_message` takes phase 3a's MIME layer on whole messages, where the `mime_*` targets take one
decoder each. Its first byte picks a generated message or the raw input:
- **Generated:** nested multiparts and message/rfc822; boundaries that are prefixes of each other,
  hold quotes or trail blanks; header lines past 1 KB; RFC 2231 continuations out of order;
  encoded-words split inside a character; QP and base64 bodies with junk; HTML; hostile file
  names.
- **Raw:** the rest of the input is the message as it is.

The message is walked whole and in 1-7 byte pieces, and each leaf part's text (transfer
encoding, charset, HTML, safe step) is compared whole vs pieces. It aborts unless:
- the text is clean UTF-8, with no control but LF and TAB, no DEL and no C1;
- the part tree holds together: post-order, children inside their container and in order,
  numbered under it, flags consistent, no body taking the CRLF before a boundary;
- part fields and header decodes have no controls at all;
- `mime_save_name()` passes `path_name_check()` as one component of at most 100 bytes.

`FMM_DEBUG=1` prints the parts.

`lua_la` calls `sos.la` (`src/lua/lua_la.c`) as any script can. The input is a program over eight
slots: it makes tables, `floats` vectors and matrices, puts one inside another, drops them, and
calls every function with them, so rows are short, shared, missing or of mixed kinds, one object
is several arguments, and sizes and ranges reach the integers' ends. The sanitizers are the
check: the results' bits are `test_lua_la`'s. `FLA_DEBUG=1` prints each operation and its error.

`lua_bridge` runs core 0's side of a script (`src/script/script_host.c` and what it is made of) against a
core 1 that writes anything, at any moment, into what the two share: requests, payloads, the output
and its index, and bytes that change while core 0 works. `tests/lua_service/` has that core 1 (`fake_core1.c`, the
only code there that writes the shared state) and stand-ins for the shell, HTTP and the rest. The
input also drives the shell, the main loop, the card and the clock. It aborts unless a script that
is over is collected, with nothing of it still held: memory, files, HTTP, a question, the screen.

`python` runs any Python script through the real MicroPython with SOS's configuration
(`src/python/py_run.c`): the lexer, the compiler, the interpreter and its modules, `json` and `re`
among them. The heap is 16 to 128 KB, the C stack has a limit as on core 1, and the input's first two
bytes also choose a collection at almost every allocation, or a stop (`KeyboardInterrupt` or an
abort) at some moment. The sanitizers and MicroPython's asserts are the check. MicroPython's heap
is one block to them, so under ASan its collector marks what is free or past an object's size
(`lib/micropython/SOS-CHANGES.md`). The input is the script's text, where half the mutations put in or
repeat words and lines of Python, or (bit 5 of the first byte) bytes that choose statements over eight
shared variables. In that form objects' own methods change containers while C code is using them, which
is where most of MicroPython's bugs found so far were: on the release as it was, 85 of 1,000 random
programs failed, while six minutes of text found none.
`FPY_DEBUG=1` prints a script's output. **An input that shows a bug in MicroPython itself isn't
committed** before the user has decided: ask first.
The board's sizes are 32 bits, so after a change to `lib/micropython` run the test and this fuzzer
that way too; both then use the limits of 32 bits. It needs the 32-bit C library (on Arch
`lib32-glibc` and `lib32-gcc-libs`; on Debian and Ubuntu probably `gcc-multilib`, not tried). Neither
`just test` nor CI does this: they need no such package.

```sh
tools/build-dir.sh build-fuzz32
cmake -G Ninja -S tests -B build-fuzz32 -DCMAKE_C_COMPILER=clang -DSOS_FUZZ=ON \
      -DCMAKE_C_FLAGS=-m32 -DCMAKE_ASM_FLAGS=-m32 -DCMAKE_EXE_LINKER_FLAGS=-m32
cmake --build build-fuzz32 --target test_py_run replay_python fuzz_python
build-fuzz32/test_py_run && build-fuzz32/fuzz_python -max_total_time=600 -max_len=2048 <corpus copy>
```

```sh
just fuzz nts_ntp 300        # five minutes; needs clang
```

New interesting inputs collect in `build-fuzz/corpus/<target>/`; a crash is written to
`build-fuzz/crashes/<target>/` and the run stops. To keep a crash fixed, fix the code and add
the input to `tests/fuzz/corpus/<target>/` as `crash-<what>`: every target runs over its corpus
in the ordinary host tests (`fuzz_<target>` in `ctest`, through `tests/fuzz/replay.c`), with that
build's sanitizers. The `seed-*` files there come from `python3 -B tests/fuzz/seeds.py`, which
writes a few valid inputs per target; run it again after changing a format. `updimg`'s are made by
the build instead (`tests/fuzz/updimg_seeds.c`), as a release's source archive may hold nothing that
looks like a firmware image (`tools/release/no-image-check.py`). An input that once crashed `updimg`
is added there too, in code, not as a file. Only those
seeds and `crash-*` or `case-*` regression inputs go in the repo: a grown or minimized corpus
stays in `build-fuzz/corpus/` (the nightly job caches its own).

**Nightly** (`.github/workflows/fuzz.yml`, 03:17 UTC, or by hand from the Actions tab with the
seconds per target): every target, read from the `sos_fuzz(...)` lines in `tests/CMakeLists.txt`,
runs for five minutes in a job of its own, starting from the corpus the night before kept
(cached per target) and the seeds. A crash fails that target's job, naming only the target:
the fuzzer's output stays on the runner and no input is uploaded, since the repository's logs
and artifacts are public (a build failure's output is shown). To look into one, run the target
locally until it finds the crash, `just fuzz <target> 300` (longer if needed), then
`build-fuzz/fuzz_<target> build-fuzz/crashes/<target>/<crash file>`. Keep the input out of the
repository until the fix lands; the fix then adds it to `tests/fuzz/corpus/<target>/` as above. A pull request that changes the workflow runs each target for 30 s. The jobs aren't
required checks.

## Developing in a VM

With the source on a host folder shared into a libvirt VM (for example virtiofs), the Pico's
USB connection has to reach the VM. It disconnects and comes back under a different USB ID every
time it switches between running firmware (`2e8a:0009`) and BOOTSEL (`2e8a:000f`), including
twice during every `flash`, so forwarding a single device once is not enough:

- **Host-side hotplug forwarding (recommended):** [`tools/host/`](../tools/host/README.md)
  installs a udev rule on the host that attaches every Raspberry Pi USB device to the VM through
  libvirt as it appears. Flashing then works unattended.
- **SPICE USB redirection:** `virt-viewer` can redirect devices automatically
  (`--spice-usbredir-auto-redirect-filter='-1,0x2e8a,-1,-1,1|-1,-1,-1,-1,0'`), but in practice
  only while the viewer window has focus, so reboots of the Pico are missed otherwise.

Inside the VM, the user needs access to the USB device and the serial port. Arch's `picotool`
package installs `60-picotool.rules`, which grants the USB device through the `uaccess` tag: that
works only for a login with a seat (a graphical session on the VM's console). A login over SSH or
on a text console has no seat, and `picotool` is then refused (`unable to connect. Maybe try
'sudo'`). Give the device to a group instead; the serial port already belongs to `uucp` (Arch) or
`dialout` (Debian/Ubuntu), so use that group for both:

```sh
sudo tee /etc/udev/rules.d/61-pico-usb-group.rules <<'EOF'
# Pico USB devices (app 0009, BOOTSEL 000f, Debug Probe 000c) for logins without a seat
SUBSYSTEM=="usb", ATTRS{idVendor}=="2e8a", MODE="0660", GROUP="uucp"
EOF
sudo udevadm control --reload
sudo usermod -aG uucp $USER
```

(Debian/Ubuntu guests: `dialout` in both places; the distribution's picotool rules may name
`plugdev` instead, then `sudo groupadd -r plugdev` and add yourself to it as well.)

Group changes apply to new login sessions only. Editors that keep a remote server running
(VS Code Remote-SSH) and tools started from them keep the old groups until that server
restarts; rebooting the VM is the simplest way.

**After a reboot of the VM** the Pico is gone: libvirt attaches it live, not in the domain's
saved configuration, and the host rule only acts on plug and unplug. Replug it, or on the host:

```sh
sudo udevadm trigger --action=add --subsystem-match=usb --attr-match=idVendor=2e8a
```

**The board's name from inside the VM:** the board registers its hostname over DHCP, and the
LAN's router resolves it (`sos` on the development machine). From a VM on libvirt's default NAT
network that lookup fails twice over, both by default policy for a name without a dot: libvirt's
dnsmasq gives no answer for a plain name, and systemd-resolved in the guest never sends one as a
DNS query (`ResolveUnicastSingleLabel=no`). Let the guest ask the router directly and allow plain
names:

```sh
sudo mkdir -p /etc/systemd/resolved.conf.d
sudo tee /etc/systemd/resolved.conf.d/lan.conf <<'EOF'
[Resolve]
DNS=192.168.1.1                   # the LAN's router (the board's `net` shows it as gw)
ResolveUnicastSingleLabel=yes
EOF
sudo systemctl restart systemd-resolved
resolvectl query sos              # the board's address
```

Global servers are queried in parallel with the link's, so other names keep resolving through
libvirt. Until then, the address itself works (`net` on the console shows it; `--host <address>`
for `tools/board/smoke.py`).

## Debugging over SWD

A Raspberry Pi Debug Probe (or a Pico running the
[debugprobe](https://github.com/raspberrypi/debugprobe) firmware) connected to the Pico 2 W's SWD
pins allows flashing without BOOTSEL and source-level debugging. Its USB ID (`2e8a:000c`) never
changes, so in a VM it can be forwarded once like any other device.

RP2350 support needs Raspberry Pi's `openocd` fork (release 0.12.0 predates it):

```sh
git clone --depth 1 -b rpi-common --recurse-submodules --shallow-submodules https://github.com/raspberrypi/openocd.git
cd openocd
./bootstrap
./configure --prefix=$HOME/.local --disable-werror --enable-internal-jimtcl --enable-cmsis-dap-v2
make -j$(nproc) && make install
```

USB access for the probe, without root:

```
# /etc/udev/rules.d/99-rpi-debugprobe.rules
SUBSYSTEM=="usb", ATTRS{idVendor}=="2e8a", ATTRS{idProduct}=="000c", MODE="660", GROUP="plugdev", TAG+="uaccess"
```

```sh
openocd -f interface/cmsis-dap.cfg -f target/rp2350.cfg -c "adapter speed 5000"
arm-none-eabi-gdb build/sos.elf -ex "target extended-remote :3333"
# flash over SWD:
openocd -f interface/cmsis-dap.cfg -f target/rp2350.cfg -c "adapter speed 5000" \
    -c "program build/sos.elf verify reset exit"
```
