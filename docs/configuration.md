# Console and configuration

## Console

The console runs over USB CDC (`/dev/ttyACM0` on Linux):

```sh
picocom -b 115200 /dev/ttyACM0
```

Up and Down recall the commands typed in this session, on the console and over SSH. The
history is kept in RAM only (about 1.3 KB per session), never holds answers such as passwords,
and is wiped when the console locks, logs out or logs in, and when an SSH session ends.

The line is edited as in bash, on the console and over SSH with a terminal: Left/Right
(Ctrl-B/Ctrl-F) and Alt-B/Alt-F (Ctrl-Left/Right) move by character and word, Home/End
(Ctrl-A/Ctrl-E) go to either end, Delete or Ctrl-D deletes under the cursor (Ctrl-D on an empty
line still logs out), Ctrl-W, Alt-Backspace, Alt-D, Ctrl-U and Ctrl-K delete, and Ctrl-Y puts
back what the last of those took. Typing inserts at the cursor and Enter runs the whole line.
`man intro` has the full table. A line longer than the terminal wraps across rows: over SSH the
width comes from the client and follows window resizes; the console asks its terminal once per
session, when a line first nears 80 columns (80 if it doesn't answer), so after resizing the
console's window a long line can show wrongly until the next session (the line itself is still
right). Password prompts take only typing and Backspace. Without a terminal (`ssh -T`, scripts)
the line takes typing, Backspace and Tab only (no history keys, no Ctrl-R). Ctrl-L redraws the
screen, Ctrl-T swaps two characters and Ctrl-R searches the history (`man intro`).

`help` lists the commands. [docs/commands.md](commands.md) is the full reference, and marks
which commands need root or work only on the serial console. The greeting above the first prompt (and after each SSH
login) names the commit the firmware was built from, e.g. `SOS 9332d0364fb3`; `version` shows it
too, with `-dirty` if the build had uncommitted changes, followed by the board's serial number
and the RP2350 chip revision.

## Configuration

The Wi-Fi network, hostname and trusted public keys are set by root, on the serial console
(USB, or the UART once it is on) or in an SSH login as root (`ssh root@<host>`), and saved in flash. On a new board, connect to the console and run `setup`:

```
sos# setup
New console password (8 to 64 characters):         (not echoed; asked twice)
Wi-Fi network (SSID): my-network
Wi-Fi password (empty for an open network):        (not echoed)
Public key: ssh-ed25519 AAAAC3Nza... julio@laptop    (for root; paste ~/.ssh/id_ed25519.pub)
```

| Command | |
|---|---|
| `config` | show the configuration |
| `wifi` / `wifi set` / `wifi connect` | show the networks / change the first network (password not echoed) / reconnect |
| `wifi add` / `wifi remove <n>` / `wifi prefer <n>` | save another network (up to 5) / forget one / move one to the front; the board joins the first saved network in reach |
| `wifi power on` / `wifi power off` | Wi-Fi power saving (default off; see below) |
| `wifi country US` / `wifi country worldwide` | radio rules to follow (two-letter country; default worldwide; after reboot) |
| `wifi stats` / `wifi stats chip` | signal, noise and packet counters, for chasing packet loss / plus the chip's raw counters |
| `ping <host> [<count>]` | is a host reachable? ICMP echo requests, one a second (default 4), with round-trip times and loss |
| `wifi keepalive on` / `wifi keepalive off` | address announcement (see below); off is for testing and lasts until reboot |
| `user` / `user add <name>` / `user del <name>` | the users (root, and up to 7 others with uids from 1000), made and removed; a key is listed for one or more of them |
| `key list` / `key add <users> [line]` / `key del <n> [user]` | trusted keys (ssh-ed25519, ecdsa-sha2-nistp256; up to 8), each for one or more users (`root,alice`); `key del <n> <user>` takes a key from one user only, and the key goes with its last |
| `hostname <name>` | hostname (applies at the next Wi-Fi connect) |
| `net dns <addr> [<addr>]` / `net dns auto` | static DNS servers instead of the DHCP lease's (in use within a second; `auto` at the next connect) |
| `net ip <addr>/<prefix> <gateway>` / `net ip auto` | a static address, no DHCP (at the next Wi-Fi connect) |
| `timectl auto <hours>` / `timectl auto off` | periodic NTS sync (default off; see [Timekeeping](time.md#timekeeping)) |
| `timectl cal <ppm>` / `timectl cal off` | RTC calibration: how fast the RTC runs, in ppm (default off; see [RTC calibration](time.md#rtc-calibration)) |
| `temp cal <degrees>` / `temp cal off` | chip temperature calibration: what a thermometer beside the board reads (default off; see [Chip temperature calibration](system.md#chip-temperature-calibration)) |
| `timectl server <name>` / `timectl server default` | NTS server: host name or IPv4 address / back to `SOS_NTS_SERVER` |
| `clocks sys 150\|200\|218` / `clocks sys default` | the system clock, from the next boot (default: 150; a Pico Plus 2 W only; the first boot at a new one is a trial, and a failed one goes back to 150: `man clocks`) |
| `clocks psram <MHz>`, `clocks wifi <MHz>` | the most the PSRAM's bus (32 to 109, default 109) and the Wi-Fi chip's (5 to 50, default 40) may run at, from the next boot |
| `clocks sd <MHz>` / `clocks sd default` | the most the SD card's SPI clock may be, 1 to 75 MHz (default: 25; in force at once; over 25 the first error puts the card back to 25 until the next boot; `man clocks`) |
| `sd group mode\|size\|age\|blocks <value>` / `sd group default` | on an ext4 card, how calls that write share a commit of the journal (default: closes don't commit, 256 KB, 1 s, 16 blocks on the Plus 2 W and 8 on the Pico 2 W; in force at once; `man sd`, WRITE GROUPING) |
| `passwd` | set or change the console password |
| `logout` | on the console: lock it again |
| `config reset` | erase everything: no Wi-Fi network, no users but root, no trusted keys, no console password, hostname back to `sos`; locks the board's encrypted SD cards |

### The UART console

The same console can also run on UART0, for a debug probe or a carrier board: GP0 is TX, GP1 is RX,
115200 baud. It is off by default. Root turns it on, and the board keeps that:

```
sos# console uart on
```

- **Turn it on while you can still get in, if you want it as the way in when USB and Wi-Fi both
  fail.** It can't be turned on from outside. With it off, a board that neither USB nor SSH reaches
  has to go through BOOTSEL: flash firmware again over USB, or use a debug probe on the SWD pins.
- With it on, long output is slower on USB too: the UART has no buffer, so the board waits for
  each byte, and SSH sessions wait with it.
- GP0 and GP1 stay reserved for it while it is off: `pin` and the SD card-detect setting refuse
  them.
- `config reset` turns it off from the next boot. A board that was never set up can't save it.

### The console password

The serial console asks for a password before it takes any command, like a login. Until it's
typed the console shows nothing: no greeting, no log lines, no messages from other sessions.

- **Setting it:** a board with no console password opens straight into setting one (a new
  board: the whole of `setup`, which starts with it). `passwd` changes it, after asking for
  the current one. `logout` (or Ctrl-D) locks the console again. SSH sessions aren't
  affected: they log in with their keys.
- **Wrong passwords:** each check takes about 0.5 s by design. After a wrong answer the console
  says `next try in <n> s` and asks again only once that has passed (1 s, then 2 s, 4 s ... up
  to 30 s), as Linux's `login` does: what is typed meanwhile is thrown away, and the next
  answer is checked at once (#667). After a reboot with a count kept, the first question waits
  the same way. `passwd` checks the current password with the same count; within the wait it
  refuses at once, unchecked and uncounted (`too soon after a wrong password: try again in
  <n> s`). The count of wrong answers is kept in
  flash and survives a reboot: it is written before each check starts and cleared by the right
  password, so unplugging the board between guesses, or in the middle of one, skips no wait.
  An answer interrupted with Ctrl-C counts as wrong. Someone with a USB cable can still erase
  the count along with the rest of the flash (the USB bootloader allows it), so what limits a
  determined guesser is the cost of each check: choose a password that isn't guessable in a
  few thousand tries. Wrong attempts are logged (`dmesg`).
- **A locked console shows nothing**: no log lines (they wait), and no output from libraries
  either. The Wi-Fi driver's messages, which used to go straight to `printf` and could reach
  the port while locked, go to the log at debug level (`wifi: driver says: ...`), rate-limited
  (#543).
- **It locks itself** when the USB terminal goes away (the cable is unplugged or the terminal
  program closes the port) and after 10 minutes with nothing typed
  (the CMake setting `SOS_CONSOLE_IDLE_LOCK_MIN`; 0 turns the idle lock off).
  - **A command still running goes on behind either lock** (#701): a copy, `tar`, `sd test`, a
    Lua script, the chat, the editor with its unsaved text, or a question left open. Nothing
    typed at the password prompt reaches it, Ctrl-C included. What it prints is held (4 KB) and
    shown after the next login, after the greeting. A command that waits for its output to be
    taken (most do) pauses once the 4 KB are full, and goes on after the login; output that
    doesn't wait (a prompt, a status line) can push the oldest out, and then the login says
    `[... <n> bytes not shown ...]`. A full-screen program draws nothing meanwhile and redraws
    after the login. Messages (wall, chat) and log lines wait, as on any locked console.
  - **Ended instead**, and told "the console locked" (tar says `stopped: the console locked`):
    a command asking for a password (`passwd`), and any command when the board hasn't the
    7 KB that holding takes (the console says so: `no memory to keep the command running, so
    it was stopped`).
  - **"Goes away" means the terminal program drops the DTR line** when it exits (a hang-up on
    close) or the cable is unplugged. A program that closes the port without hanging up leaves
    the console open until the idle lock. Check what yours does: log in, quit the program,
    start it again, and see whether the console asks for the password.
  - **A drop must last a second** before it locks: around a terminal closing and reopening the
    port the line can read "disconnected" for a moment, and a single such reading used to lock
    a login made just then (#153). Unplugging still locks within about a second. Each change
    is logged at `debug` level (`log history debug` keeps it), to see what a terminal does.
  - On the UART console ([below](#the-uart-console)) there is no connection to watch, so only the
    idle lock applies.
  - Tools that open the port for each command (test scripts) are locked out at every close
    that lasts a second or more, once a password is set: use a board without a console
    password for those, or log in each time. A tool that reopens the port within a second
    stays logged in.
- **What is stored** is not the password but a verifier in the sealed configuration: PBKDF2
  of the password, then keyed with a key from the board's root secret. A copy of the flash
  isn't enough to try passwords against.
- **Forgotten:** there is no way round it. Erase the configuration over USB (or provision the
  board again): the board starts as new, and the SD cards it encrypted are locked, readable
  only with the key shown when each was formatted.
- **Log lines** that would have been printed while the console was locked wait in the log
  history and are printed after the login (`dmesg` in an SSH session shows them meanwhile).
- **What it protects:** the console of a board someone can plug a cable into. On a board
  without secure boot it's a speed bump, not a wall: the flash can be read and rewritten over
  USB (issue #64).

### How the configuration is applied and stored

- **Changes need root.** Any user can view the configuration; changing it needs a root shell:
  the console (behind its password) or `ssh root@<host>`, whose prompt is `sos# `. An ordinary
  user's shell, a Lua script and a cron task are refused. A few changes are the serial console's
  alone, root over SSH included, because they need someone at the device: `setup`, `config reset`,
  `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`. A root login that changes the
  network or the keys can lock itself out; the console can't. Every change root makes is
  recorded in the auth log with who made it and from where (`dmesg`, `/sys/log/auth.log`).
- Changes apply immediately: a new key works for the next login, `wifi set` reconnects.
- Wi-Fi connects in the background, retries after failures (wrong password, network not
  found) and reconnects if the link drops; the console is usable throughout. The first
  failures are retried after a second; once every saved network has failed, the board waits
  15 s, then twice as long after each further round, up to 5 minutes, until it connects. A
  radio that didn't start is started again before the next attempt.
- On a network with several access points (a mesh), the device scans when connecting and
  ends up on the strongest one; the log names it and its signal.
- Wi-Fi power saving is off by default. With it on, the radio sleeps between beacons when
  idle: lower power, but the first packet after a quiet spell can take a little longer. It
  applies at once.
- While connected, SOS announces its address once a minute (a gratuitous ARP). Without it, a
  device that sends nothing stops receiving broadcasts (seen with the Pico 2 W within minutes,
  power saving on or off), so after the router forgets it (~20 minutes here) clients get
  "no route to host". `net` shows ARP packets received and sent; `wifi keepalive off` turns
  the announcement off until the next reboot, for testing.
- Names are looked up through lwIP's resolver, which keeps the 4 most recent answers, asking
  the resolvers the Wi-Fi network's DHCP lease names. `net`'s `dns:` line shows them
  (`dns:   192.168.1.1 (dhcp)`), and the line under it counts lookups since boot: hits answered from that table, misses that sent a
  query, and refusals when it was full of queries in flight (the command then says "the
  resolver's table is full"). docs/design/dns.md has the why and what the counts decide.
- **Static DNS servers and address** (`net dns`, `net ip`, also in provisioning files as
  `dns_servers` and `ip`): static servers replace the lease's, and are put back after every
  DHCP renewal, which writes the lease's again. A static address skips DHCP at the next
  connect (one DISCOVER may still go out as the link comes up); without static servers the
  gateway is asked for names. The router's DNS doesn't learn a static address, so the
  board's name may stop resolving on the LAN. A wrong address leaves SSH unreachable: the
  console still works, and `net ip auto` or `config reset` recovers.
- Storage: one record in two alternating flash sectors below the key sector, with a sequence
  number and CRC, so a power cut while saving keeps the previous version. It survives
  reflashing.
- It's stored sealed (AES-256-GCM under a key derived from the board's root secret): the flash
  contents don't show the Wi-Fi password, and a record someone else wrote doesn't load. On an
  open board (no secure boot) the root secret is itself in flash, so this protects nothing yet
  from someone who has the board; it's the format a secured board uses (issue #64). A record
  that isn't sealed (saved by older firmware, or written by provisioning) is loaded by an open
  board, stored sealed at once, and its unsealed copy written over.
- Format and versions: each record (format 3) has a header that says which schema its
  settings follow, the oldest schema a reader must understand to use it, which firmware saved
  it and when (`health state-dump` on test builds shows it; `health` checks both slots).
  - A record from older firmware loads, with newer settings at their defaults, and is saved
    again in the current format at boot. The old record stays in the other slot, except a plain
    one, which is erased once the configuration is stored sealed (it may hold the Wi-Fi
    password); and when the other slot holds a newer firmware's record, the save at boot is
    skipped, since it would replace the only old copy.
  - Records from before users (schema 12 and older) load with every setting but their trusted
    keys: a key then had no user, so the keys are dropped (the boot log says how many) and the
    board has no SSH until `key add root <line>` on the console, or provisioning, trusts one (the key
    is then root's login: `ssh root@<host>`).
    The record with users is schema 13, and firmware from before it doesn't use it.
  - A record from newer firmware loads if it says this firmware may use it, and the settings
    this firmware doesn't know are kept and written back with every save. Otherwise (or if it
    holds a value this firmware would have to repair) it is kept as it is and not loaded: the
    board starts unconfigured, a save goes to the other slot (or is refused if both slots hold
    such a record), and only `config reset` erases it.
  - In a record of the current field format (schema 11 on), a stored setting that is out of
    range loads as its default and the rest as stored (the boot log says so). The console
    password's stored fields go together: if they don't match, the record is refused.
  - Records from firmware before the current field format (formats 1 and 2, and format 3
    schema 10) are no longer read (stage 5 of [#351](https://github.com/j3m7/sos/issues/351)):
    such a record is not loaded and the board starts unconfigured. A leftover plain one beside
    the sealed configuration is still erased, since it may hold the Wi-Fi password. Firmware
    from before format 3 can't read format 3 records and starts unconfigured.
- The firmware has no configuration of its own. With nothing saved (a new board, or after
  `config reset`) there is no network and no trusted key, so no SSH, until `setup` on the
  console or provisioning.

### Backing up the saved configuration

Do this before flashing a release whose notes say that going back loses the saved configuration.
The copy brings back the settings, trusted keys and console password as they were when you made
it. It doesn't hold what is on the card.

You need the board on USB and `picotool`. Name the board by its serial (`version` on its
console). The configuration is in two places, and the addresses depend on the board:

| Board | First part | Second part |
|---|---|---|
| Pico 2 W (4 MB of flash) | `103f7000` to `103fa000` | `103fd000` to `10400000` |
| Pico Plus 2 W (16 MB) | `10ff7000` to `10ffa000` | `10ffd000` to `11000000` |

**Save it,** here on a Pico 2 W. The board restarts into its bootloader and, after the second
command, back:

```sh
picotool save -r 103f7000 103fa000 sos-config-1.bin -F --ser <serial>
picotool save -r 103fd000 10400000 sos-config-2.bin -f --ser <serial>
```

You should see `Wrote 12288 bytes` twice. Keep the files private: they hold the Wi-Fi password and
the keys, sealed with a secret that stays on the board. **Don't save both parts in one go:** on a
board whose root secret isn't in OTP, that secret is between them, and whoever has it and the rest
can open everything.

**Put it back when you go back to the older firmware.** Load the copy first, then flash the older
firmware. `-F` keeps the board in its bootloader in between, so the newer firmware doesn't start
and save the configuration again in its own format:

```sh
picotool load -v --ignore-partitions sos-config-1.bin -t bin -o 103f7000 -F --ser <serial>
picotool load -v --ignore-partitions sos-config-2.bin -t bin -o 103fd000 -F --ser <serial>
SOS_FLASH_SERIAL=<serial> tools/flash.sh <the older firmware's sos.bin>
```

Use the newer checkout's `tools/flash.sh`. If the board is in your `boards.conf` with a
`min-image` newer than the older firmware, the script refuses it: change that line before you
load the copy.

- The copy works only on the board it came from: another board can't open it. It's no use either
  after that board's whole flash has been erased, or after `rootsecret forget`, unless its root
  secret is in OTP (`version` says where it is).
- It replaces everything saved since, so a key removed or a password changed after the copy was
  made is back to what it was.
- If the board was set up again after the copy was made (`config reset`, or provisioning), cards
  encrypted since then are locked once the copy is back. Only the key shown when each was
  formatted opens them, on a PC. Copy their files off first.
- The older firmware also has to be able to read the card: v0.1.0 can't read an ext4 card.

### Provisioning

For development and automated tests, a board's whole configuration can be written from this
machine instead of typed:

```sh
ninja -C build provision          # from provision.conf, or the file named by $SOS_PROVISION_FILE
tools/provision.sh other.conf     # the same, from another file; -n only builds and checks it
```

With more than one board on USB, name the board by its serial (`version` on its console, or
`picotool info`): `tools/provision.sh -s <serial>`, or `SOS_FLASH_SERIAL=<serial>`, the
variable `ninja flash` uses, which `ninja provision` follows too. With a `boards.conf` (see
[Boards and board slots](development.md#boards-and-board-slots)), the one listed board that is
attached is used without it, and with none attached it is required; without that file and
without a serial, picotool writes to whichever board is attached.
`just provision <preset>` shows what it would write (`ninja provision-check`, the same command
with `-n`), asks, then writes; `just provision-check <preset>` only shows it. The preset (default
`debug`) names the board's build, as `just build` does, so the record gets that build's flash
size: `just provision plus2w-release` for a Plus 2 W. A serial and a file follow it:
`just provision debug <serial> other.conf`.

A board listed in `boards.conf` gets `tools/flash.sh`'s board checks: the tree must contain
its `min-image`, and a shared board's slot must be yours (a person at a terminal gets it for
the run; a script names it in `SOS_BOARD_WHO`; see
[Flashing, and the flash guard](development.md#flashing-and-the-flash-guard)).

`provision.conf` (git-ignored) lists the console password, the Wi-Fi network, hostname,
trusted keys and the optional settings: `just setup-provision` asks for them and writes the
file, readable by you alone; `provision.conf.example` is the same by hand. A key's line starts
with the users it is for, separated by commas: `ssh_key = root,alice ssh-ed25519 AAAA... laptop`.
Each name other than `root` makes that user, in the file's order; the same key on two lines is
one key for both lines' users; a line with no users is refused, with a message saying how to write
it. The script builds the saved record on this
machine, with the same code the device uses, and loads it over USB with `picotool`, like flashing: the board reboots into BOOTSEL and back. It replaces
everything saved on the board, and with it the board's owner: it gets a new SSH host key
(clients will warn) and its encrypted cards are locked. The firmware stays as it is. The record it
writes is not sealed (this machine doesn't have the board's key): the board seals it at its
first boot and writes over the unsealed copy. A `console_password` line sets the console password
(it is in flash in the clear until that first boot); without one, the board asks for a
new password the first time its console is used. **Provisioning makes the board a new owner:** like
`config reset`, it locks the SD cards the board encrypted before (see
[Encrypted cards](files.md#encrypted-cards)); `provision.sh` says so when it finishes.

A `roots_file = roots.pem` line approves a file of trusted root certificates (a path beside the
provisioning file, or a full one). Only the file's SHA-256 goes into the record, the same thing
`tls roots approve` saves after `yes`, so the board uses that exact file and no other: once
provisioned, put it in `/var/conf/tls/roots.pem` as root, and there is nothing to approve.
Unlike `approve`, this doesn't check that TLS can use each certificate; the board skips those it
can't use, such as one that isn't a CA. Without the line no file is approved, and one that was approved before has to be again.
See [Trusted root certificates](tls.md#trusted-root-certificates).

- `ninja flash` doesn't touch the configuration, so provisioning is needed once per board, and
  again after `config reset`, a full flash erase, or to put a board into a known state for a
  test.
- Provision from the source tree the board's firmware was built from: firmware too old for the
  record keeps it but doesn't load it, or can't read it; either way the board starts unconfigured.
  A board that refuses plain records
  (a board with the console-only marker in OTP: `version` says `console-only setup: yes`)
  refuses a provisioned record too, and this machine can't tell such a board apart: the marker is
  in the board's OTP, and reading it (`picotool otp get`) would reboot a running board. Know
  which board you are provisioning before you do.
- Like the console, this needs physical access, which already allows reflashing. Nothing on
  the network can provision a board.

#### The whole board in one go

You have a board on USB with firmware on it, and a card in it. These steps give it its
configuration and the files its card needs.

1. Write the provisioning file: `just setup-provision`. This needs a Wi-Fi network, a key for
   `root` and a console password. For more trusted roots, run `just bundle-root-certs` and add
   `roots_file = roots.pem`.
2. Run `just provision-all <preset>` (then a serial, a file and an SSH host, each optional). It
   shows what it would write and asks. It waits for the board to join the network, compares the
   SSH host key the network offers with the one on the board's console, and asks before it
   changes your `known_hosts`. **Stop** if it says the keys differ.
3. If a step after the write fails (the network, the host key), it prints the command that goes
   on from there, `... all --resume ...`. Don't run `just provision-all` again for that: it
   would give the board yet another host key.
4. A new card stops it, and so does one used before, since the board is a new owner now. It says
   which applies: `sd adopt` keeps the files of a card from another SOS configuration, `sd
   format` erases the card. Run that as root on the board, then the command it prints.

You should see `the card has this checkout's files` at the end.

`just provision-files <host>` is also the step after flashing newer firmware: it compares the
card's roots, manual pages and time zones with this checkout and sends only what differs. With
`--check` it only compares, and fails if something differs. It needs a login as root. The roots are
the provisioning file's `roots_file` (`--conf <file>` names another file). A board that approves
another roots file, as after `tls roots add`, keeps its own unless you add `--replace-roots`:
that isn't a difference for `--check`, and the last line says `its roots are its own`.

A shared board's slot must be yours for either command (`SOS_BOARD_WHO`), but not for `--check`.
`provision-files` can only check that when `<host>` is the board's `host` in `boards.conf`.
