# Building, flashing and testing

## Software stack

- [Raspberry Pi Pico SDK](https://github.com/raspberrypi/pico-sdk) 2.3.1
- `arm-none-eabi-gcc` toolchain, CMake (3.13+), Ninja
- `picotool` for flashing, `openocd` (Raspberry Pi fork) for SWD debugging
- [wolfSSL](https://github.com/wolfSSL/wolfssl) 5.9.6 and [wolfSSH](https://github.com/wolfSSL/wolfssh) 1.7.0
  for cryptography, TLS and the SSH protocol
- [no-OS-FatFS-SD-SDIO-SPI-RPi-Pico](https://github.com/carlk3/no-OS-FatFS-SD-SDIO-SPI-RPi-Pico)
  for the SD card driver, copied into `lib/sdcard` with SOS's changes
  ([design/sd-vendor.md](design/sd-vendor.md))
- [lwext4](https://github.com/gkostka/lwext4) for the card's file system, ext4, copied into
  `lib/lwext4` with SOS's changes ([design/ext4.md](design/ext4.md))
- [Lua](https://www.lua.org) 5.5 for scripts
- [MicroPython](https://github.com/micropython/micropython) 1.29, copied into `lib/micropython`
  with SOS's changes; only the host tests build it so far
  ([design/micropython.md](design/micropython.md))
- lwIP and the CYW43 Wi-Fi driver, from the Pico SDK
- SSH server glue in `src/ssh/`, derived from [pico-sshd](https://github.com/tjko/pico-sshd)
  (see [`THIRD_PARTY.md`](../THIRD_PARTY.md))

wolfSSL, wolfSSH, Lua and zlib are git submodules in `lib/`; the SD card driver,
lwext4 and MicroPython are copies in `lib/sdcard`, `lib/lwext4` and `lib/micropython`. The source layout
is described in [`src/README.md`](../src/README.md); datasheets and SDK manuals are listed in
[docs/README.md](README.md).

## Setup

1. **Toolchain:** install `arm-none-eabi-gcc` with newlib, CMake, Ninja and
   [`picotool`](https://github.com/raspberrypi/picotool) (2.x, for RP2350). See
   [Getting started with Raspberry Pi Pico](sdk/getting-started-with-pico.pdf) for
   per-OS instructions.

2. **Source,** including the submodules (wolfSSL, wolfSSH, the SD card library, Lua and zlib):

   ```sh
   git clone --recurse-submodules <repository-url> sos
   # or, in an existing clone:
   git submodule update --init
   ```

   A pull that updates a library moves its pin, not the submodule's files: run
   `git submodule update` again (the build warns while a submodule isn't at its pin), or have
   git do it at every pull and checkout with `git config submodule.recurse true`. To keep the
   libraries outside the checkout, at the pinned commits without any of that, see
   [Dependencies outside the repository](development.md#dependencies-outside-the-repository).

3. **Pico SDK:** point `PICO_SDK_PATH` at a Pico SDK 2.3.1 checkout (with its submodules), or
   let the build download it by configuring with `-DPICO_SDK_FETCH_FROM_GIT=ON` (2.3.1 unless
   `PICO_SDK_FETCH_FROM_GIT_TAG` names another). Another version builds with a warning; older
   than 2.3.0 is refused, with the commands to update it. CI checks out the SDK and picotool 2.3.1 by tag and checks the
   commit each gives against the pins in
   [`.github/actions/setup/action.yml`](../.github/actions/setup/action.yml) (SDK `079c6f39`,
   picotool `20419364`): the source of truth for the exact versions.

   ```sh
   git clone -b 2.3.1 --recurse-submodules https://github.com/raspberrypi/pico-sdk.git
   export PICO_SDK_PATH=$PWD/pico-sdk
   ```

4. **Optional, for development: a provisioning file.** The firmware image holds no
   configuration (no Wi-Fi password, no keys): a board is set up on its serial console (see
   [Configuration](configuration.md#configuration)). To set one up without typing, describe it in
   `provision.conf` (git-ignored) and write that to the board after flashing (see
   [Provisioning](configuration.md#provisioning)):

   ```sh
   just setup-provision     # asks for the network, the SSH keys to trust (offering ~/.ssh/*.pub),
                            # the passwords and the time zone, and writes provision.conf, mode 600
   ```

To keep wolfSSL/wolfSSH outside the repository, develop in a VM, or debug over SWD, see
[`docs/development.md`](development.md).

## Building

```sh
cmake --preset debug          # or: release, minsize
cmake --build --preset debug  # produces build/sos.uf2 and build/sos.elf
```

The three presets differ in how the compiler optimises (`build/`, `build-release/` and
`build-minsize/`). The image sizes are from the build's size check for v0.2.0
(2026-12-23). The `release` row's stack peak was measured on 2026-12-05 on main e509709e (the
v0.1.0 candidate) and its handshakes on 2026-12-04 on main b1b4473d (the v0.1.0-rc.2 candidate);
the rest on 2026-12-02 on main 5a1879e1, each image signed with the development key and run on
dev-1:

| Preset | Compiler | Image | SSH login handshake | TLS handshake | Stack peak |
|---|---|---|---|---|---|
| `debug` (the default) | `-Og` | 2,020 KB | 155 to 181 ms (one 360) | 283 to 293 ms | 3,368 B |
| `minsize` | `-Os` | 1,807 KB | 145 to 177 ms | 286 to 295 ms | 3,784 B |
| `release` | `-O2` (`-O3` until v0.1.0-rc.1) | 2,107 KB | 136 to 196 ms (one 574, one 1,324) | 284 to 293 ms | 3,744 B |

The image is `sos.bin` as the build's size check prints it. The SSH figure is the board's `ssh`
command ("last handshake") after each of five logins, the TLS one is `nts` after each of three
`nts ke`, and the stack peak is core 0's of 8,192 bytes after those logins (`mem`). The
handshakes are the same for all three within the spread. `minsize` is 213 KB smaller than
`debug`; the optimised builds go a little deeper into the stack. `debug` remains the default.
The release preset's speed on longer jobs is below.

### Release: `-O2` (since v0.1.0-rc.2)

Release builds are `-O2` instead of CMake's default `-O3`, set in `CMakeLists.txt` for every
Release build. The user chose it after this comparison on 2026-12-02: commit 3880b2fc, the
release preset signed with the development key, on dev-1 over the console. Times are in
seconds, two runs where there are two figures.

| | `-O3` | `-O2` | `-Os` (MinSizeRel) |
|---|---|---|---|
| code (text) | 1,994,272 B | 1,711,208 B (−14 %) | 1,496,424 B (−25 %) |
| reboot to the password prompt | 4.65 / 4.75 | 4.55 / 4.44 | 4.23 / 4.23 |
| `sha256sum` of a 10.9 MB file on the card | 13.2 | 13.4 | 14.6 (+11 %) |
| `fetch` of 10.9 MB to a pipe (29 ms away) | 23.5 / 23.0 | 23.8 / 22.5 | 23.6 / 24.4 |
| `gunzip -c` of a 2.8 MB tar.gz to a pipe | 5.8 | 6.1 | 6.6 (+15 %) |
| `tar x` of 362 files, 5.6 MB | 59.4 | 55.1 | 55.5 |
| `rm -r` of those files | 12.2 | 11.5 | 11.5 |
| Lua, a 3-million-step loop | 11.4 | 11.4 | 10.9 |

What a user waits on (`fetch`, `tar x`, `rm -r`, the longest main-loop pass) is the network
or the card, the same at every level. `-Os` costs 10-15 % where the processor is the limit (the
card's software decryption, zlib); between `-O3` and `-O2` no difference over 5 % repeated. The
archive is made by a seeded script, kept outside the repository with the measurements.

### Release images and Wi-Fi

A release publishes no firmware image: its source with the submodules, the license texts, the
man and time zone bundles, `provision.conf.example` and the notes (the user, 2026-12-06;
[design/build-targets.md](design/build-targets.md) §6). An SOS image links the
Pico SDK's CYW43439 Wi-Fi driver, and in SDK 2.3.1 the driver and the firmware blob it loads are
licensed for redistribution only with Raspberry Pi chips, or only for non-commercial use, which
may conflict with the GPL (THIRD_PARTY.md). The driver is MIT since v2.0.0; once a Pico SDK
release carries it, the user decides whether releases publish images again. Building an image
for your own board is not affected.

`.github/workflows/release.yml` builds every target as a check, without uploading the images,
and `tools/release/no-image-check.py` refuses an image in anything the workflow uploads. Build
your target from the release's tag, the same way CI does; the release notes give the Pico SDK
commit and the command for each target:

```sh
git clone --recurse-submodules --branch v0.2.0 https://github.com/j3m7/sos && cd sos
tools/release/build.sh release v0.2.0 dist --describe v0.2.0
```

`release` is the Pico 2 W with everything; `minsize` (built for size) and `plus2w` (the Pimoroni
Pico Plus 2 W) build the same way. `dist/sos-v0.2.0-release.unsealed.elf` is then the image to seal with your key ([releasing.md](releasing.md#seal-a-release-for-your-board)).
Without secure boot, flash a Pico 2 W's `dist/sos-v0.2.0-release.uf2` as it is.

**For a Pico Plus 2 W use the `.bin`:** `tools/flash.sh dist/sos-<tag>-plus2w.bin` (what it checks
is [below](#flashing)). From the first release after v0.2.0 on, that gives the board update slots,
and a board that has them (`update` shows them) refuses a `.uf2`.

### Versions

A release is an annotated, signed tag `vMAJOR.MINOR.PATCH` on main, such as `v0.3.0`, and
nothing else: there is no version file and no commit that bumps a number. A release candidate
is tagged like `v0.4.0-rc.1`. Versions stay at `v0.x` until 1.0 is declared. Only the user
tags a release.

Every build records two things in the image, both from git at build time
(`cmake/version.cmake`):

- `SOS-COMMIT=<commit>`: the 12-digit commit, `-dirty` if tracked files differ from it.
  `tools/flash.sh` (a board's `min-image` in boards.conf) and the fault records key on this one.
- `SOS-VERSION=<describe>`: `git describe --tags --match 'v[0-9]*' --always --dirty
  --abbrev=12`, so `v0.3.0` on a tagged commit, `v0.3.0-14-g<commit>` 14 commits after it, or
  the bare commit before the first tag. A release build (`tools/release/build.sh --describe
  <tag>`, or `-DSOS_DESCRIBE_TAG=<tag>`) records exactly that tag instead, and fails if the
  commit doesn't carry it: a release and its last candidate share a commit, and git alone
  would pick between them by tagger date.

`version` prints both, as `SOS v0.3.0 (c5cecd6d7a43)` or `SOS v0.3.0-14-gc5cecd6d7a43
(c5cecd6d7a43)`; before any tag only the commit, `SOS c5cecd6d7a43`. The shell greeting and
the log's boot line say the same. In Lua, `sos.version()` has `firmware` (the commit),
`describe`, and `tag` and `since_tag` once there is a tag. A build needs the tags fetched to
see them: a shallow clone without tags gets the bare commit.

How a release is made, and how to seal one for a board with secure boot:
[releasing.md](releasing.md).

Which number a release bumps:

| Bump | When |
|---|---|
| PATCH | fixes only |
| MINOR | features, and any change of the settings' format: going back to an image from before the bump loses the configuration |
| MAJOR | a card layout or sealed-format change that needs the card reformatted or the board provisioned again |

### Build features

Four parts of SOS can be left out of the image at compile time
([design/build-targets.md](design/build-targets.md) §4). Each is a plain CMake option, on by
default but `LUA` (and `NATIVE` on the Pico Plus 2 W with a card only):

| Option | What it is |
|---|---|
| `SOS_FEATURE_LUA` | Lua scripts on core 1, `lua`: off by default, see below |
| `SOS_FEATURE_HTTPD` | the web server, `httpd` ([design/httpd.md](design/httpd.md)) |
| `SOS_FEATURE_WIREGUARD` | the WireGuard tunnel, `wg` ([design/wireguard.md](design/wireguard.md)) |
| `SOS_FEATURE_NATIVE` | programs compiled from C, `native` ([design/native.md](design/native.md) §12): the Pico Plus 2 W with a card only, refused elsewhere |

**Lua and Python:** both are to become programs of their own on the Pico Plus 2 W, and neither board's image has them by
default. The Pico 2 W runs no programs, and its image doesn't keep Lua. Without Lua an image of the Pico Plus 2 W is
265 KB and 2.2 KB of SRAM smaller, one of the Pico 2 W 273 KB and 4.6 KB (Release). What stops: `lua`, the
apps in Lua (`web`, `vlm`, `foil`, `geom`, `airfoils`, `vpnconf`), `lua` entries of `cron`, and `/var/lua/autorun.lua` after boot;
nothing on the card changes. Programs in C, `sh`, `make`, `watch` and `httpd` need neither. To have them:

```sh
cmake --preset release -DSOS_FEATURE_LUA=ON                                   # a Pico 2 W with Lua
cmake --preset plus2w-release -DSOS_FEATURE_LUA=ON                            # a Pico Plus 2 W with Lua
cmake --preset plus2w-release -DSOS_FEATURE_LUA=ON -DSOS_FEATURE_PYTHON=ON    # with both
cmake --build --preset plus2w-release                                         # or --preset release
```

A build directory from before 2027-01-01 keeps Lua on, until it is configured with `-DSOS_FEATURE_LUA=OFF` or made again.

One more is off by default, and only for the Pico Plus 2 W: `SOS_FEATURE_PYTHON`, Python scripts,
`python` ([design/micropython.md](design/micropython.md) §7), which also needs `SOS_FEATURE_LUA`.

Three parts are on in the release presets (`release`, `plus2w-release`, `pico2w-none-release`, `plus2w-none-release`) and
off elsewhere. `-D<option>=OFF` after the preset leaves one out:

| Option | What it is |
|---|---|
| `SOS_FEATURE_AP` | the board's own Wi-Fi network, `wifi ap` ([design/access-point.md](design/access-point.md)). It is off on a board until root turns it on |
| `SOS_FEATURE_FORWARD` | packets passed on between that network and the joined one ([design/forwarding.md](design/forwarding.md)); needs `SOS_FEATURE_AP`. Off until root turns it on |
| `SOS_PERMANENT_COMMANDS` | `secure`, `bootkey add` and `revoke`, and `shred` ([security/keys-on-the-board.md](security/keys-on-the-board.md), [security/shred.md](security/shred.md)). What they write is for good, and no board has run them yet |

A build directory from before 2027-01-01 keeps all three off, and `just build` doesn't change that: run
`cmake --preset <preset>` once more, or with `--fresh`, then build.

A build directory keeps the choice it was configured with: one from before 2026-12-25 still has
`NATIVE` off, until it is configured with `-DSOS_FEATURE_NATIVE=ON` or made again.

**Commands that are programs:** `tar`, `unzip`, `less`, `edit`, `man`, `pkg` and `http` aren't in the firmware of either board. They are programs that a
Pico Plus 2 W starts from the card ([files.md](files.md#commands-that-are-programs)), in the packages `tar` (`tar`, `unzip`), `base` (`less`, `edit`,
`man`, `watch`, `pkg`) and `http`, which aren't published yet. Make them on a PC and install them from the card. Do it before you flash an image without the
commands, and the board is never without an editor. `pkg` itself is one file that needs no library and no other program: copy it first,
and it installs the rest, `base` with itself among them:

```sh
just packages                                         # on the PC: apps/out/<name>-<version>.tgz, not signed
scp apps/out/{libc,libcompress,libscreen,tar,gzip,base,http}-*[0-9].tgz <user>@<board>:        # without the -source ones
scp sdk/out/base/pkg root@<board>:/var/bin/pkg        # or into your home, and there: sudo cp pkg /var/bin/pkg
```

```
sudo chmod 755 /var/bin/pkg
sudo /var/bin/pkg install -f --unsigned libc-<version>.tgz libcompress-<version>.tgz libscreen-<version>.tgz tar-<version>.tgz gzip-<version>.tgz base-<version>.tgz http-<version>.tgz
```

`-f` lets `base` replace the copied file, which is no package's until then. The path is for a firmware that still has a `pkg` of its own: its
name would start that one, which refuses `base`. Later `sudo pkg update` and `sudo pkg install` do.

- A name whose program isn't installed says which package has it: `less is a program now: sudo pkg install base`. `pkg` says to copy it:
  `pkg is a program now: copy it to /var/bin/pkg`. `which` says it too. On a Pico
  2 W it is `less: unknown command (only on a Pico Plus 2 W, as a program)`.
- `more` and `<command> | more` stay.
- **Scheduled lines** from before that use one of these names don't run any more (a line `sh <file>` does: its script may use
  them, and starts the programs). They stay in the table, `cron` shows
  each as refused, and the log says so when the table is read and at each run. Once the package is installed, remove the entry and
  add it again: `cron add` then writes the program's path into it.

**A command on trial:** before a built-in command goes, its program is tried. `SOS_FEATURE_PROGRAMS_ONLY` builds an image without the
built-in ones that are on trial, so that their names start the programs. It is off by default and in no preset, and needs
`SOS_FEATURE_NATIVE`. `ported_commands` in `src/shell/byname.h` says which are on trial: `gzip`, `gunzip` and `zcat` (in the package `gzip`) and `watch` (in `base`) at the moment.

```sh
cmake --preset plus2w-release -DSOS_FEATURE_PROGRAMS_ONLY=ON
cmake --build --preset plus2w-release
```

`SOS_FAST_FLASH` isn't a feature but how the Pico Plus 2 W reads its flash: at half the system clock, on by
default ([design/clocks.md](design/clocks.md) §10). `-DSOS_FAST_FLASH=OFF` goes back to the boot ROM's slower
way. The Pico 2 W always has that one.

Everything else is always built: the security core (root secret, sealed configuration, console
password, health checks, watchdog), the network (Wi-Fi, TLS, HTTP, NTS, SSH), the SD card's file
commands, `who`/`wall`/`chat`, the pager `more` and, without `SOS_FEATURE_PROGRAMS_ONLY`, `gzip` and `watch`.
Nothing else needs another option, so any mix configures. A build directory configured before the
options became plain `ON`/`OFF` holds `AUTO`, which the next configure turns into the default.

The card's file system is ext4 in every image with a card, the release images included
([design/ext4.md](design/ext4.md) §17); no option chooses it. The FatFs build and its options
(`SOS_FS_FATFS`, and `SOS_FS_EXT4` before it) are gone: a build directory that still has one in
its cache builds ext4, and the last commit that builds an exFAT image is named in ext4.md §17's
risks.

Presets besides `debug`, `release` and `minsize`, each in its own build directory:

```sh
cmake --preset plus2w && cmake --build --preset plus2w     # the Pimoroni Pico Plus 2 W
cmake --preset plus2w-release && cmake --build --preset plus2w-release
cmake --preset pico2w-none && cmake --build --preset pico2w-none   # a bare Pico 2 W
```

The preset `pico2w-ota` (`SOS_OTA=ON`), a Pico 2 W with two update slots and `update`, is still there, but since
2026-12-30 nothing builds or tests it, and its image may not fit a slot. Configure warns about it.
[#2058](https://github.com/j3m7/sos/issues/2058) has what it needs to come back.

`pico2w-none`, `pico2w-none-release`, `plus2w-none` and `plus2w-none-release` build each board
for no carrier (`SOS_CARRIER=none`; the default is `adalogger`, the Adafruit Adalogger
FeatherWing). With no carrier there is no RTC: GP4/5 are free for `pin`, and the time comes from
NTS. With no carrier there is no card either: the image leaves out the card code (files, logs
on the card, cron, SFTP, `edit`, `man`, `tar` and the rest; build-targets.md §3.1), so
HTTPD is off and turning it on is a configure error. GP16-19 are free too.
The presets build in their own directories. If you switch an existing build directory to
`-DSOS_CARRIER=none`, its cache still holds `SOS_FEATURE_HTTPD=ON`
from the Adalogger build, and configure refuses it. Use a fresh directory, or add
`-DSOS_FEATURE_HTTPD=OFF`.
`version` names the carrier: `board: serial ... (Pico 2 W, no carrier)`.

`PICO_BOARD` must be one of the boards in `cmake/board.cmake`: `pico2_w` (the default) or
`pimoroni_pico_plus2_w_rp2350`, and `SOS_CARRIER` `adalogger` or `none`; any other is refused
at configure time. The Plus 2 W has programs in C, and its own pin table (GPIO40-43, 45 and 47 are the board's) and
VSYS pin (GPIO43) ([design/board-plus2w.md](design/board-plus2w.md)). `just build <preset>`
builds any preset in its own directory (`just build plus2w-release` gives
`build-plus2w-release/sos.bin`).

On the board, `version` and `health` show the features line (`features: HTTPD WIREGUARD AP FORWARD (off: LUA NATIVE PYTHON)` on a Pico 2 W, release preset), and
Lua scripts read it with `sos.features()`. `help` and Tab list only what the image has; a command
left out answers as any unknown command does.

`just features` builds every combination worth checking into `build-features/<name>` and prints
the sizes; any warning fails it. Besides the debug preset as it is and with each option that is on by default turned off, it builds `release` and
`minsize` (those presets; `minsize` with the test commands too), the Plus 2 W's two presets, the burn image and Debug images with the
permanent commands (built only). `just features-fast` builds eight of them (`full`, `lua-release`,
`plus2w`, `full-test` for the code only the test commands compile, the optimised
`release`, `minsize` and `plus2w-release`, and `pico2w-none`: without a card most of `src/files/` isn't in
the image, and a call into that code from elsewhere fails only there): `just pr-ready` runs it when firmware changed. CI builds every combination on each pull request
([development](development.md#ci)).

Only one run builds at a time on the machine, whichever checkout it starts from: the script locks
`$XDG_RUNTIME_DIR/sos-features.lock` (without it, in `/tmp/sos-features-<uid>/`, kept to your user). A name that isn't a combination is an error (exit 2). A second run prints who holds the lock
and exits 3, or waits with `tools/features.sh --wait ...`. A combination that passes has its build
directory deleted and its log (`build-features/<name>.log`) kept. Set `SOS_FEATURES_KEEP=1` to
keep the directories: a re-run in an existing directory rebuilds only what changed, while a new
one takes about 15 s per combination with a full ccache.

The [`justfile`](../justfile) has shortcuts for these and the other everyday commands (tests,
flashing, provisioning, hardware tests, cleaning), if [just](https://github.com/casey/just) 1.30 or newer
is installed: `just` lists them. It is optional: each recipe runs the commands documented here.

### Compiler cache

When [ccache](https://ccache.dev/) 4.8 or newer is installed, the firmware, the host tests and
the fuzz builds compile through it ([`cmake/ccache.cmake`](../cmake/ccache.cmake)); the
configure output says `Compiler cache: ccache <version>`. The cache is ccache's own and shared
by every build directory and worktree, so a new worktree's first build, a re-run of
`just features` or a branch switch recompiles only what changed. A cached compile gives the
same object code and repeats its warnings, so the warning checks still see them.

Measured on 2026-11-28 on the development VM (8 cores, sources on a virtiofs shared folder,
nothing else running):

| Build | Without ccache | Empty cache | Full cache |
|---|---|---|---|
| `just features` (21 images) | 875 s | 761 s | 188 s |
| clean `build/` (debug) | 45 s | 82 s | 15 s |

A full cache is the usual case: a re-run, a rebuild after `git switch` or a merge, or a new
worktree's build. Each miss costs more than a plain compile, because ccache runs the preprocessor
first (slow on a shared folder); `just features` gets that back, as most files preprocess the
same in every combination. Entries are shared between build directories at the same depth:
`build/` in two worktrees share, `build/` and `build-features/full/` don't (their relative paths
differ). The image is the same with or without the cache; only the signature, which differs at
every signing, changes.

Configure with `-DSOS_CCACHE=OFF` to build without it (a build directory already configured
keeps its choice until then). `ccache -s` shows the hits and the cache's size; ccache keeps it
under 5 GB by default, dropping the oldest entries. The cache lives in `~/.cache/ccache` unless
`CCACHE_DIR` says otherwise: in a VM whose working folder is shared from the host (virtiofs),
keep it on the VM's own disk, where each hit is cheaper.

### Build directories

When the checkout is on a shared folder (virtiofs, 9p, NFS, SMB or a FUSE mount), the build
directories are kept on the machine's own disk:
[`tools/build-dir.sh`](../tools/build-dir.sh) makes `build/`, `build-tests/`, `build-features/`
and the others symlinks to `~/.cache/sos-build/<checkout>/<name>` the first time a `just` recipe,
`tools/features.sh` or `tools/tidy.sh` needs them. Every path stays the same (`build/sos.bin`,
`just flash`, `cmake --build build`); only the objects, the dependency files and Ninja's logs
move. Each worktree gets its own set; `just clean-all` deletes both the symlinks and what they
point to (a symlink it didn't make, or one whose target is gone, only the link). On another computer that shares the
folder the symlinks can lead nowhere: `just` then stops and says which one to remove, while `cmake --preset` alone fails with
an error about `pkgRedirects`. `git worktree remove` leaves the worktree's
set behind: `just prune-builds` deletes every set whose checkout no longer exists.

`SOS_BUILD_ROOT=<dir>` puts them under `<dir>` instead, on any filesystem; `SOS_BUILD_ROOT=` (set
but empty) builds in the checkout. A build directory that already exists, directory or symlink,
is left alone, so an older in-tree `build/` keeps working until it is deleted. A preset not
run through `just` (`cmake --preset plus2w`) builds in the checkout unless its directory is
already a symlink: `tools/build-dir.sh build-plus2w` first.

A build directory keeps the options it was configured with, also when a default changes. One for the
Plus 2 W from before 2027-01-02 may still have `SOS_CODE_IN_FLASH=OFF`, and its images then run no program
from flash, without a word. Once: `cmake -U SOS_CODE_IN_FLASH <directory>`. On the board, `config` has the
line `code in flash` only if the image can do it. Releases are always configured anew.

The directory beside them also holds a symlink back to each other top-level entry of the
checkout (`src`, `lib`, `tests`...), so `../src` means the same files from the real build
directory as from `build/`: that is what lets ccache share entries between worktrees
([`cmake/ccache.cmake`](../cmake/ccache.cmake)).

Measured on 2026-11-28 on the development VM, clean debug `build/`, two runs each, about 10 other
jobs running:

| Build | In the checkout (virtiofs) | Off the share |
|---|---|---|
| without ccache | 55 s, 64 s | 57 s, 62 s |
| full cache | 8.1 s, 8.5 s | 5.6 s, 6.4 s |

A miss costs the same either way, since reading the sources and the SDK's headers from the share
is most of it; a hit, the usual case, is about a quarter faster.

### The board's RTC crystal

`SOS_RTC_LOAD_PF` names the load capacitance of the RTC's 32.768 kHz crystal: `12.5` (the default,
the PiCowbell Adalogger's) or `7`, the two the PCF8523 can give it. A crystal loaded below its
rating runs fast. At boot SOS sets the chip to this if it has the other (see
[RTC crystal load](time.md#rtc-crystal-load)). For a board with a 7 pF crystal:

```sh
cmake --preset debug -DSOS_RTC_LOAD_PF=7
```

Any other value stops the configure step.

## Flashing

```sh
cmake --build --preset debug --target flash
```

This runs `tools/flash.sh`, which checks the image and then runs `picotool load -f -v -x`: that
reboots a running SOS image into BOOTSEL over USB, loads, verifies and starts it. The checks,
before anything is sent: the image's signing key against the keys this machine's
`boards.conf` accepts for the board, if it has one (the flash guard, see
[development.md](development.md#flashing-and-the-flash-guard)), and that the signature verifies
(#333). For a board whose section says so, two more: the image's commit contains its
`min-image`, and, on a shared board, the slot is yours (`tools/board/lock.sh`; a person at a
terminal gets it for the flash, a script names it in `SOS_BOARD_WHO`; see
[Boards and board slots](development.md#boards-and-board-slots)). `just flash` builds, shows
this, asks, then flashes.
An image for the Pico Plus 2 W goes in update slot A, after a partition table, and slot B is
blanked ([design/ota.md](design/ota.md) §3 and §9); one from before there were slots goes at the
start of flash, as on the Pico 2 W.
`--target flash-check` (`tools/flash.sh -n`) says what would happen and sends nothing. For a board running some other firmware, hold BOOTSEL while
plugging it in first. Flashing leaves the board's saved configuration and SSH host key
alone; a new board has neither a network nor a trusted key until it's set up
(`setup` on the console, or [provisioning](configuration.md#provisioning)).

The image can be signed as part of the build (`SOS_SIGN_KEY`; see
[Signed builds](development.md#signed-builds)). A board without secure boot runs signed
and unsigned images alike. Every image is hashed, signed or not, and the boot ROM refuses to
start one whose flash no longer matches its hash: reflash it (the board waits in the USB boot
loader).

Developing inside a VM? See [`docs/development.md`](development.md) for forwarding the
Pico's USB connection so flashing works unattended.

## Testing

### Unit tests

Unit tests run on the development machine with the host compiler (no board, no Pico SDK),
under AddressSanitizer and UndefinedBehaviorSanitizer. They need e2fsprogs (`e2fsck` and
`mkfs.ext4`): every test over ext4 checks its images with them, and the configure stops
without them.

```sh
just test                 # or: just test -R config
```

`just test` builds them with Ninja and runs them in parallel (`ctest -j$(nproc)`); `just test-build`
only builds them. By hand:

```sh
cmake -G Ninja -S tests -B build-tests && cmake --build build-tests &&
    ctest --test-dir build-tests -j"$(nproc)"
```

They cover (one `tests/test_<name>.c` per suite, about 85 of them):

- **Shell:** the line and its output (`shell_line`, with the commands faked), line editing and
  its renderer (`lineedit`, `lineedit_render`), words and quoting (`words`), pipes and
  pipe readers (`pipe`), terminal keys (`keys`), character widths (`charwidth`), the terminal
  filter (`termtext`), the console login (`login`), and the pager (`pager`).
- **Editor and messages:** `editor`; `wall`, `chat` and `who` (`chat`).
- **SSH:** the session ring buffer (`ringbuffer`, against a reference model), detached sessions
  (`ssh_detach`), SFTP (`sftp_fs`), the host key (`hostkey`), and wolfSSH
  built for the host (`wolfssh_host`).
- **Files:** the file commands and paths (`files`, `path`), long jobs (`bigjob`), checksums
  (`sums`, `sums_parse`, `sha256hw`), gzip (`gz`, `gzw`, `gzip`), tar (`tar`, `tar_parse`,
  `tar_write`, against fixtures from GNU tar and Python's tarfile), zip (`unzip`), SD card encryption
  (`sdcrypt`, cross-checked against `tools/host/sdcrypt.c`; needs the wolfSSL source and
  OpenSSL's development files, and is skipped with a warning without them), card faults
  (`sdfault`), and lwext4 under SOS's format parameters and shape check (`ext4`,
  docs/design/ext4.md §9).
- **Configuration and security:** the settings (`config` for the values, `setrec`,
  `settab` and `setstore` for a record, `settings` for the three of a board over a fake flash that
  can fail or lose power at any write), the provisioning tool
  (`mkconfig`), the `user` and `key` commands (`user_cmd`), sealing (`seal`), the console password verifier (`pwverify`), the wrong-password
  count (`failcount`), the key provider and root secret (`keyprov`, `roototp`, `rootburn`), the
  console-only marker (`consoleonly`) and the boot key check (`bootkey`).
- **Health and system:** the checks and their judges (`health`, `hwtest`, `selftest`,
  `statecheck`, `bgcheck`, `fullcheck`, `countcheck`, `memtest`, `heapwalk`), heap tags
  (`heaptag`), reset reasons (`resetwhy`), the history sector (`history`: reset history and
  the RTC drift baseline), sensors (`sensors`), the chip name (`chipinfo`), the
  log and log files (`log`, `logfile`).
- **Time:** date and RTC conversions (`timeconv`, against the host C library), NTS (`nts_ke`,
  `nts_ntp`), time zone rules and the bundle (`tzrule`, `tzbundle`).
- **TLS, HTTPS and the network:** root bundles and chains (`certbundle`, `certchain`, from
  `tests/data/certs`), connection admission (`tls_admit`), handshakes against a local server
  that yield (`tls_yield`), HTTP messages (`http_msg`, including corrupted responses fed in
  random pieces), ping (`ping_msg`), Wi-Fi network names and choice (`wifi_names`,
  `wifi_pick`).
- **Lua:** `script_codec`, `lua_date`, `script_hash`, `lua_info`, `lua_json`, `lua_complete` and
  `lua_stdin`.
- **Mail:** the IMAP parser and command builder (`imap`; host-only code).

`tests/test.h` is a minimal harness; add a suite as `tests/test_<name>.c` and register it in
`tests/CMakeLists.txt`. Tests run in parallel, so a suite that writes files must use its own
(`mkdtemp`), never a fixed path another suite might share. A suite run with test names runs
only those (`test_gzw_limits settings_from_mem_limit`), and with `--except` first, all but
those: a slow suite can be split into several ctest cases that way.

Host tests use the host's C library, so they can't catch a difference in the board's. In
particular, on the board SOS's own code gets the Pico SDK's lightweight `snprintf`, which
prints doubles with about 10 digits. The Lua sources get the C library's instead, through
`-Dsnprintf=sos_lua_snprintf` in `CMakeLists.txt`. An SOS file whose output must match Lua's
number text (`tostring`) gets that text from Lua (`lua_numbertocstring()`), as
`src/lua/lua_json.c` does. Such a file also needs a check on the board against `tostring`: the
host tests pass either way.

### Hardware tests

Hardware tests run against a board that is flashed with SOS and on the network:

```sh
tools/test/ssh-hw-test.sh -u <user> <device-ip>     # -q for a quick run, -h for options
tools/test/sftp-hw-test.sh -u <user> <device-ip>    # needs a formatted SD card
```

`tools/test/ssh-hw-test.sh` checks the SSH server. It covers login and logout, authentication
(only public key; unknown key and password refused; an unknown or non-ASCII user name refused
like an unlisted key; the real user still logs in), concurrent sessions kept
separate, the "too many connections" message, slot reuse, a large input burst, clients that
disappear, back-to-back logins, and heap use before and after. It exits with the number of failed checks. It uses every session slot for a few seconds,
so run it while nobody else is using the board; it warns if the device rebooted mid-run.

`tools/test/sftp-hw-test.sh` checks SFTP on the SD card. It puts and gets a 2 MB random file
and a small one, overwrites a file with a smaller one, resumes both ways (`reget`, `reput`), and
checks that a failed rename or rmdir is reported. During a download it checks that the card
is reported as in use and that removing the file is refused, then kills the client and checks
that the file is released. It ends by comparing heap use before and after. It works in
`/sftp-hw-test` (removed at the end) and exits with the number of failed checks. Run it while
nobody else is using the board.
