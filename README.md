# Small/Secure OS

SOS is firmware that turns a Raspberry Pi Pico 2 W (or a Pimoroni Pico Plus 2 W) into a small
headless computer you use over Wi-Fi. You log in with SSH, and from the shell you can:
- work with files on an encrypted microSD card;
- download over HTTPS;
- read and send e-mail (on the Pico Plus 2 W, with a program);
- talk to the other people logged in, and on IRC (also a program);
- log in to other machines and copy files to and from them;
- publish web pages from the card;
- run Lua scripts, and schedule commands and scripts;
- write, compile and run C programs (on the Pico Plus 2 W).

A board has a root user and up to 7 others, each with their own SSH keys, home directory and
files.

It needs no operating system underneath and has no screen or keyboard. Everything runs on the
RP2350's 520 KB of RAM and the board's flash, with the Pimoroni Pico Plus 2 W's PSRAM as extra
room where it is present ([Hardware](#hardware)).

Releases are listed on the [releases page](https://github.com/j3m7/sos/releases), and
[docs/releasing.md](docs/releasing.md) says how one is made.

## What it does

- **SSH shell:** up to 3 sessions at once (on a Pico Plus 2 W 4, and 2 for SFTP), public-key login
  (Ed25519 or ECDSA P-256 keys), and SFTP and `scp` on the same port. The shell has:
  - line editing, history and Ctrl-R search, and tab completion;
  - `~` for your home directory, and `*` and `?` in every word, as on Linux;
  - pipes and `>` redirection, and a pager (`more`), an editor (`edit`) and `watch` that work
    over SSH and on the console;
  - background jobs (`&`, `jobs`, `fg`, `bg`), and shell scripts (`sh`);
  - `ps` and `kill` (`kill -9` too), for the programs and scripts on the second core, whichever
    session started them;
  - scripts, shell or Lua, run by their name from your `~/bin` or, for everyone, `/var/bin`;
  - `cron`, which runs command lines and scripts at set times.

  A shell whose connection drops is kept with its command still running, and `attach` picks it
  up again. `who`, `wall` and `chat` let the people logged in talk to each other.
- **SSH client:** `ssh` opens a shell or runs a command on another machine, and `scp` and `sftp`
  copy files to and from it. `ssh-keygen` makes your key, which stays sealed on the board, and
  hosts are checked against your own list of known hosts.
- **Users:** root and up to 7 other users (`user add`), each with their own SSH keys
  (`key add <user>`), a home directory and their own saved secrets. Files have owners and modes
  (`chmod`, `chown`, `ls -l`) that every file call honours, from the shell, SFTP or a script.
  Groups (`group`) share files between users, and can limit who may run Lua or C programs.
  `sudo` runs one line as root, for a key that root has marked, after the console password.
- **Files on the SD card:**
  - `ls`, `cp` and `cp -r`, `mv`, `rm -r`, `mkdir`, `du` and `find`;
  - `cat`, `grep`, `head`, `tail`, `tee` and `wc`, with the options people know (`head -c`,
    `tail -n +5`, `tail -f`);
  - SHA-256 (in hardware), SHA-1 and SHA-512 checksums;
  - `gzip`, `gunzip`, `zcat` and `tar`, to make and extract archives on the card, and `unzip`.

  The card is encrypted with XTS-AES-128 under a key derived from the board's root secret.
  SOS uses ext4 cards, with a journal. The board formats the card itself (`sd format`,
  encrypted or plain), checks it (`sd check`) and takes over a card from another configuration
  (`sd adopt`); a damaged card is repaired with `e2fsck` on a computer.
- **Packages:** `pkg` installs apps and what they need, from a repository or a file on the card.
  They must be signed with a key that root trusts, unless you name an unsigned file yourself. What
  root installs is everybody's, what a user installs is their own. A board can also make packages
  and sign them (`pkg build`, `pkg pack`). The [apps](apps/README.md) here include a text browser,
  mail, IRC, Tetris and the C compiler.
- **HTTPS:** a TLS client (1.3, and 1.2 for servers without it) that checks certificates
  against the root certificates that root has approved on the card. The firmware brings none, so a
  new board needs them first ([docs/tls.md](docs/tls.md#a-new-board-has-no-roots)). `fetch`
  downloads to the card or into a pipe, and `http` makes single requests.
- **Network:** Wi-Fi with WPA2 or WPA3, several saved networks (`wifi add`, `wifi prefer`), DHCP or a fixed
  address (`net ip`, `net dns`), and `ping`. Root can also set up:
  - a WireGuard tunnel to your server or router (`wg`), to reach the board from elsewhere without
    opening a port;
  - a filter for incoming traffic (`fw`), by service, port, sender and interface. As delivered it
    lets everything in;
  - routes of its own (`route`): through another router, or nowhere;
  - a Wi-Fi network of the board's own (`wifi ap`), alone or beside the joined one, with addresses
    and names for its clients. It is an option of the build, off by default
    ([docs/design/access-point.md](docs/design/access-point.md)).
- **Web server:** `httpd` serves pages from users' `~/public_html` and root's `/var/www`, over
  plain HTTP and to anyone on the network. It is off until root turns it on.
- **E-mail (Pico Plus 2 W):** [`mail`](apps/mail/README.md), a program the firmware doesn't
  hold: build or install it on the board. It syncs IMAP accounts to the card over TLS, reads mail
  in a full-screen reader, and writes, replies to and sends it. The firmware keeps the password
  (`secret add`) and sends it itself, so the program never sees it.
- **Time:** a battery-backed RTC (on the Adalogger) keeps the time across power loss, and NTS
  (authenticated network time) checks it. Every stored time is UTC: file dates on the card,
  the logs, and what SFTP reports. Only what the shell prints is converted to your time zone,
  from a zone database you install on the card (`timectl zone install`).
- **C programs (Pico Plus 2 W):** compiled programs run from the card on the second core, by name or
  with `native`, up to four at once. Each has a memory of its own that the processor keeps it to.
  Only root may start one until root allows others. The compiler, `cc`, is itself such a program,
  and `make` builds from a Makefile, so a program can be written, built and packed on the board.
- **Lua 5.5 on the second core:** scripts run on core 1 with their own memory limit, in the
  foreground, in the background (`lua -b`), from `cron` or at boot. On a Pico Plus 2 W up to four
  scripts and C programs run at once, and the processor keeps each to its own memory. The `sos`
  library lets a script:
  - read, write and list files, and read what is piped into it;
  - make HTTPS requests, resolve and ping hosts, and scan for Wi-Fi networks;
  - ask questions and draw a full screen with keys;
  - compute hashes, convert to and from base64 and JSON, and do dense linear algebra in C;
  - set timers, log, and read the clock and the board's health.

  A script works on files as the user who started it, root's with root's rights, and can't run shell commands.
- **Python (Pico Plus 2 W):** `python` runs scripts in MicroPython 1.29, or opens a prompt: Python 3's
  syntax, files, and the board's HTTPS, log, hashes and sensors through `import sos`. It is there for
  convenience: calculation is 3 to 10 times slower than in Lua. Only root may start it until root allows others
  (`man python`).
- **Updates over the network (Pico Plus 2 W):** `update install` writes a new image from the card
  (copied there with `scp`, say) into the other of two firmware slots and starts it on trial. If
  it doesn't come up healthy, the board goes back to the firmware from before. A Pico 2 W is
  updated over USB.
- **Signing firmware on the board:** `signkey` makes a signing key, `sign` signs an image for either
  board, and `verify` checks one and says whose signature it has, with the files that picotool and
  openssl use.
- **Looking after itself:**
  - a system log, kept in memory and rotated to files on the card;
  - a watchdog and crash reports;
  - health checks at boot and in the background;
  - `load` and `mem` for CPU and heap use, and `time` for what one command line used;
  - `clocks` to show the clocks and set some of them, such as the SD card's;
  - a voltage-glitch detector;
  - chip temperature and supply voltage readings;
  - `poweroff`, and on a Pico Plus 2 W its BOOTSEL button held for 3 seconds, to get ready to lose
    power;
  - LED blink patterns that show a missing card, no Wi-Fi or an unchecked clock without
    logging in;
  - `pin` to read and drive the GPIO pins (root).
- **Manual pages:** `help` lists the commands, and `man <command>` explains one. `man install`
  downloads the pages to the card.

## How it's built

- **Secure by default:** logins, file transfers, mail and time sync are encrypted and
  authenticated. What isn't encrypted is your choice: the web server, `irc -p`, `fetch` from
  an `http://` address and `timectl sync sntp`. DNS lookups are plain too.
  - The board's root secret can be burned into OTP memory, and with secure boot on, only
    firmware signed with your key starts.
  - Secrets leave the board only to a root shell: the USB serial console, or an SSH login as
    `root`, inside the encrypted session.
  - Changes to configuration and system files need root (the console, `ssh root@<host>` or `sudo`); a
    few, such as `setup`, `passwd` and `config reset`, only the serial console. Every change is
    recorded in the log with who made it.
  - Users are kept apart: each user's files, mail and scripts are their own, and a script has
    the rights of the user who started it.
- **Small:**
  - The firmware image takes 2.2 to 2.3 MB of the Pico 2 W's 4 MB flash.
  - The shared heap is about 370 KB. Each subsystem's share is shown by `mem` and documented in
    [system.md](docs/system.md). On a Pico Plus 2 W, Lua scripts, archives
    and scheduled tasks put large buffers in PSRAM.
  - Large data lives on the card.
  - A build names a board and a carrier (the Adalogger, or none: no card or RTC). Lua,
    the web server, WireGuard, C programs and Python can be left out, and the board's own Wi-Fi network
    can be added; everything else is always built
    ([build features](docs/building.md#build-features)).
- **Headless:** set up and recovered from the USB serial console. Everything else happens over
  the network.
- **Tested:**
  - host unit tests, and fuzzers for the parsers that face the network;
  - every build combination compiled without warnings in CI;
  - a scripted smoke test on the board;
  - a hands-on [feature review](docs/feature-review.md) before each release.

## Limits

- **Speed:** downloads and SFTP run at a few hundred KB/s, and small files are slow to store
  (each file is several encrypted card writes). [docs/benchmarks](docs/benchmarks/README.md)
  has the measured figures for each release and board.
- **Power:** Wi-Fi power saving is off by default (`wifi power on` turns it on), and the
  chip has no low-power sleep yet: between tasks the processor only waits.
- **Not offered:**
  - input for a command run from outside: `ssh <board> <command>` gives its output and its status,
    but takes nothing piped in;
  - IMAP with STARTTLS (port 143): mail is read over TLS from the start (993). Sending has both
    (465 and 587);
  - HTTPS from the web server: it serves plain HTTP only;
  - plain HTTP requests, except for `fetch` and for the certificate downloads of `tls roots add`
    (certificate URLs are often plain HTTP);
  - a graphical interface;
  - running Linux programs: a C program has to be compiled for SOS, with the part of the C library
    that [`sdk/`](sdk/README.md) has;
  - serving more than a few users: 3 SSH sessions at once (6 on a Pico Plus 2 W), and 8 users in all.

## Hardware

SOS runs on either board, with an Adafruit
[PiCowbell Adalogger](https://www.adafruit.com/product/5703) on top for the RTC and the microSD
slot:

| Board | Chip | Flash | PSRAM | Presets |
|---|---|---|---|---|
| Raspberry Pi Pico 2 W | RP2350A | 4 MB | none | `debug`, `release`, `minsize` |
| Pimoroni Pico Plus 2 W | RP2350B | 16 MB | 8 MB | `plus2w`, `plus2w-release` |

Without an Adalogger (the `pico2w-none` and `plus2w-none` presets and their `-release` twins), a
board has no card and no RTC: no files or web server, and the time comes from NTS at each
boot ([docs/design/board-plus2w.md](docs/design/board-plus2w.md),
[docs/design/build-targets.md](docs/design/build-targets.md)).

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

HTTPS and the time sync work once root has approved root certificates for them
([a new board has no roots](docs/tls.md#a-new-board-has-no-roots)).

`help` lists the commands. `man <command>` explains one once the manual pages are on the SD
card; `man install` fetches them ([manual pages](docs/editor.md#manual-pages)). `just` lists
the shortcuts for building, flashing, provisioning and testing. Plain CMake works too:
`cmake --preset debug`, then `cmake --build --preset debug --target flash`.

## Documentation

| Topic | |
|---|---|
| [Apps](apps/README.md) | a directory each: a text browser, aircraft geometry and analysis, mail, Tetris, the C compiler's command; installing them on a board |
| [Programs in C](sdk/README.md) | the C library, building the compiler that runs on a Pico Plus 2 W, example programs |
| [Building, flashing and testing](docs/building.md) | software stack, setup, build presets, flashing, unit and hardware tests |
| [Console and configuration](docs/configuration.md) | the serial console, `setup`, Wi-Fi and keys, the console password, provisioning a board from a file |
| [Command reference](docs/commands.md) | every shell command (mail, users, `cron` and jobs included), and which need root or work only on the serial console |
| [Remote access](docs/remote-access.md) | the SSH server, a message at login, detached shells, messages and chat between sessions |
| [Files (SD card)](docs/files.md) | file commands, checksums, gzip, tar and zip, pipes of bytes, checking the card, encrypted cards, SFTP and scp |
| [Timekeeping](docs/time.md) | the RTC, authenticated network time (NTS), time zones, RTC calibration |
| [TLS and HTTPS](docs/tls.md) | trusted root certificates and adding one (`tls roots add`), the HTTPS client, downloading files (`fetch`) |
| [Editor, pager and manual pages](docs/editor.md) | `edit`, `more` and `\| more`, `man` and installing the pages |
| [Lua scripts](docs/lua.md) | running scripts, also by name, autorun, the `sos` library, modules and HTTPS from Lua |
| [Logging, watchdog, temperature and memory](docs/system.md) | the system log and log files, the watchdog and crash reports, health checks, chip temperature, memory layout and what runs together in the heap |
| [Benchmarks](docs/benchmarks/README.md) | how fast each release is at logins, transfers, downloads, mail sync, file commands and Lua, per board |
| [Design notes](docs/design/) | how each subsystem was designed and why: users and permissions, ext4, PSRAM, mail, the SSH client, the web server, WireGuard, the firewall, updates and more |
| [Feature review runbook](docs/feature-review.md) | a hands-on walk through every feature on a board, for a human review |
| [Releasing](docs/releasing.md) | the release runbook: candidate, review, signed tag, CI's source archive and notes (no images); building and sealing a release for your board |
| [Securing a board](docs/security/README.md) | the root secret in OTP and secure boot: design, decisions, runbooks |
| [Signing firmware on a board](docs/signing-on-a-board.md) | the runbook: a key, a signed image and its installation, without a PC |
| [Testing policy](docs/testing.md) | what to test and when: the host tests, board runs, soaks, merging |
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
