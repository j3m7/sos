# Small/Secure OS

SOS is firmware that turns a Raspberry Pi Pico 2 W into a small headless computer you use over
Wi-Fi. You log in with SSH, and from the shell you can:
- work with files on an encrypted microSD card;
- download over HTTPS;
- read and send e-mail;
- talk to the other people logged in;
- run Lua scripts.

It needs no operating system underneath and has no screen or keyboard. Everything runs on the
RP2350's 520 KB of RAM and the board's 4 MB of flash (16 MB on the Pico Plus 2 W).

The first release candidate, `v0.1.0-rc.1`, was tagged on 2026-12-02. One development board
runs SOS day to day, with secure boot on.

## What it does

- **SSH shell:** up to 3 sessions at once, public-key login (Ed25519 or ECDSA P-256 keys), and
  SFTP and `scp` on the same port. The shell has:
  - line editing, history and Ctrl-R search, and tab completion;
  - pipes, and a pager (`more`) and editor (`edit`) that work over SSH and on the console.

  A shell whose connection drops is kept with its command still running, and `attach` picks it
  up again. `who`, `wall` and `chat` let the people logged in talk to each other.
- **Files on the SD card:**
  - `ls`, `cp`, `mv`, `rm -r`, `mkdir` and `du`;
  - `cat`, `grep`, `head`, `tail`, `tee` and `wc`;
  - SHA-256 (in hardware), SHA-1 and SHA-512 checksums;
  - `gzip`, `gunzip`, `zcat` and `tar`, extracting into the card.

  The card is encrypted with XTS-AES-128 under a key derived from the board's root secret.
  SOS uses ext4 cards, with a journal. The board formats the card itself (`sd format`,
  encrypted or plain); a damaged card is checked and repaired with `e2fsck` on a computer.
- **HTTPS:** a TLS client (1.3, and 1.2 for servers without it) that checks certificates
  against a small list of trusted roots, to which you can add your own. `fetch` downloads to
  the card or into a pipe, and `http` makes single requests.
- **E-mail:** IMAP and SMTP accounts over TLS. You can:
  - copy mail to the card, then read, flag, move and delete it;
  - write, reply to and send plain-text mail.

  Account passwords are stored sealed under the board's key.
- **Time:** a battery-backed RTC (on the Adalogger) keeps the time across power loss, and NTS
  (authenticated network time) checks it. Every stored time is UTC: file dates on the card,
  the logs, and what SFTP reports. Only what the shell prints is converted to your time zone.
- **Lua 5.5 on the second core:** scripts run on core 1 with their own memory limit, and can
  autorun at boot. The `sos` library lets a script:
  - read files in chunks, and write them;
  - make HTTPS requests;
  - log, and read the clock and memory use.

  Scripts can't run shell commands.
- **Looking after itself:**
  - a system log, kept in memory and rotated to files on the card;
  - a watchdog and crash reports;
  - health checks at boot and in the background;
  - `load` and `mem` for CPU and heap use;
  - a voltage-glitch detector;
  - chip temperature and supply voltage readings;
  - LED blink patterns that show a missing card, no Wi-Fi or an unchecked clock without
    logging in.
- **Manual pages:** `help` lists the commands, and `man <command>` explains one. `man install`
  downloads the pages to the card.

## How it's built

- **Secure by default:** every network protocol is encrypted and authenticated, with no plain
  logins.
  - The board's root secret can be burned into OTP memory, and with secure boot on, only
    firmware signed with your key starts.
  - Secrets leave the board only to a root shell: the USB serial console, or an SSH login as
    `root`, inside the encrypted session.
  - Changes to configuration and system files need root (the console, or `ssh root@<host>`); a
    few, such as `setup`, `passwd` and `config reset`, only the serial console. Every change is
    recorded in the log with who made it.
- **Small:**
  - The firmware image takes 1.5 to 1.7 MB of the Pico 2 W's 4 MB flash, depending on the build.
  - The shared heap is about 380 KB. Each subsystem's share is shown by `mem` and documented in
    [system.md](docs/system.md).
  - Large data lives on the card.
  - Optional parts (networking, TLS, SSH, Lua, archives) are build options, so smaller images
    can leave them out.
- **Headless:** set up and recovered from the USB serial console. Everything else happens over
  the network.
- **Tested:**
  - host unit tests, and fuzzers for the parsers that face the network;
  - every build combination compiled without warnings in CI;
  - a scripted smoke test on the board;
  - a hands-on [feature review](docs/feature-review.md) before each release.

## Limits

- **Speed:**
  - Downloads run at about 200 KB/s from a distant server, and SFTP at about 180 KB/s.
  - Creating or deleting files gets slower as a directory grows, because FatFs scans the whole
    directory for each name. Unpacking a source tree with thousands of files per directory
    takes hours.
- **Power:** Wi-Fi power saving is off by default (`wifi power on` turns it on), and the chip doesn't sleep between tasks yet.
- **Not offered:**
  - running programs over SSH (`ssh host cmd`): pipe commands into `ssh -T` instead;
  - STARTTLS (SMTP on port 587);
  - plain HTTP, except for `fetch` and for the certificate downloads of `tls roots add`
    (certificate URLs are often plain HTTP);
  - a graphical interface;
  - running Linux or POSIX software;
  - serving more than a few users.

## Hardware

- Raspberry Pi Pico 2 W
- Adafruit [PiCowbell Adalogger](https://www.adafruit.com/product/5703) (RTC and microSD slot)

The Pimoroni Pico Plus 2 W (RP2350B, 16 MB flash, 8 MB PSRAM) builds with the `plus2w` and
`plus2w-release` presets. For now it runs without an Adalogger: no card and no RTC (the time comes
from NTS at each boot), and its PSRAM isn't used
([docs/design/board-plus2w.md](docs/design/board-plus2w.md)).

## Quick start

You need `arm-none-eabi-gcc` with newlib, CMake, Ninja, [just](https://github.com/casey/just),
`picotool` 2.x and a Pico SDK 2.3.1 checkout ([details](docs/building.md#setup)).

```sh
git clone --recurse-submodules <repository-url> sos && cd sos
cp local.cmake.example local.cmake           # then set PICO_SDK_PATH in it to your SDK
just flash                                   # build, check, ask, and load it over USB
picocom -b 115200 /dev/ttyACM0               # the serial console
```

`just flash` needs nothing else on a fresh clone. It builds `build/sos.bin`, says what it is
about to load, and asks first.

If you share a board with a team, or use boards with secure boot, list them in
`~/.config/sos/boards.conf` (`just setup-boards` writes a board's entry by asking). `just flash`
then checks the image's key and takes the shared board's slot for you
([Boards and board slots](docs/development.md#boards-and-board-slots)).

On the console of a new board, `setup` asks for a console password, the Wi-Fi network and your
SSH public key ([Configuration](docs/configuration.md#configuration)). Once the board is on the
network, the log shows its address and SSH host key fingerprint, and you can log in:

```sh
ssh <device-ip>
```

`help` lists the commands. `man <command>` explains one once the manual pages are on the SD
card; `man install` fetches them ([manual pages](docs/editor.md#manual-pages)). `just` lists
the shortcuts for building, flashing, provisioning and testing. Plain CMake works too:
`cmake --preset debug`, then `cmake --build --preset debug --target flash`.

## Documentation

| Topic | |
|---|---|
| [Building, flashing and testing](docs/building.md) | software stack, setup, build presets, flashing, unit and hardware tests |
| [Console and configuration](docs/configuration.md) | the serial console, `setup`, Wi-Fi and keys, the console password, provisioning a board from a file |
| [Command reference](docs/commands.md) | every shell command (mail included), and which need root or work only on the serial console |
| [Remote access](docs/remote-access.md) | the SSH server, detached shells, messages and chat between sessions |
| [Files (SD card)](docs/files.md) | file commands, checksums, gzip and tar, pipes of bytes, checking the card, encrypted cards, SFTP and scp |
| [Timekeeping](docs/time.md) | the RTC, authenticated network time (NTS), time zones, RTC calibration |
| [TLS and HTTPS](docs/tls.md) | trusted root certificates and adding one (`tls roots add`), the HTTPS client, downloading files (`fetch`) |
| [Editor, pager and manual pages](docs/editor.md) | `edit`, `more` and `\| more`, `man` and installing the pages |
| [Lua scripts](docs/lua.md) | running scripts, autorun, the `sos` library, modules, HTTPS from Lua |
| [Logging, watchdog, temperature and memory](docs/system.md) | the system log and log files, the watchdog and crash reports, health checks, chip temperature, memory layout and what runs together in the heap |
| [Feature review runbook](docs/feature-review.md) | a hands-on walk through every feature on a board, for a human review |
| [Releasing](docs/releasing.md) | the release runbook: candidate, review, signed tag, CI's source archive and notes (no images); building and sealing a release for your board |
| [Securing a board](docs/security/README.md) | the root secret in OTP and secure boot: design, decisions, runbooks |
| [Development environment](docs/development.md) | dependencies outside the repository, VMs, SWD debugging, signed builds, the flash guard |
| [Reference documentation](docs/README.md) | datasheets and manuals for the hardware and SDK |

The source code is grouped by subsystem under `src/`. [`src/README.md`](src/README.md) gives
the overview (main loop, interrupt context, core 1), and each directory's README explains how
its subsystem works. The manual pages are written in [`man/`](man/README.md).

## License

SOS is licensed under the GNU General Public License v3.0 or later; see [`LICENSE`](LICENSE).
Code copied from other projects, the libraries linked into the firmware and their licenses are
listed in [`THIRD_PARTY.md`](THIRD_PARTY.md). The Wi-Fi driver's licenses, in the Pico SDK SOS
builds with, allow redistribution only with Raspberry Pi chips, or only for non-commercial use,
which may conflict with the GPL; so releases publish the source and no image until the SDK
carries the driver's MIT release. Build the image for your board from a release's tag
([docs/building.md](docs/building.md#release-images-and-wi-fi)).
