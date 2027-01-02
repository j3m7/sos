# Files (SD card)

The Adalogger's microSD slot (SPI0: SCK GP18, MOSI GP19, MISO GP16, CS GP17, at 25 MHz) holds
the device's files. Cards over 2 GB (SDHC/SDXC) work, with one ext4 volume as `sd format`
makes it; the card is mounted when first used. A card without an ext4 volume (a new card, which
ships as FAT32 or exFAT, or one formatted on a computer) isn't mounted: `sd` says `mount
failed: There is no valid ext4 volume`, nothing is written to it, and `sd format` on the console
erases and formats it. An ext4 volume made elsewhere, of another shape than `sd format` makes,
is refused the same way (`sd: the card's ext4 volume isn't one SOS makes (<what differs>)`, and
`sd info` says `volume: ext4 (not used: <what differs>)`). The file commands work in every
shell, SSH included, and each shell has its own working directory:

| Command | |
|---|---|
| `ls [-aAlnhFdtSr1] [<path>...]` | list directories as GNU `ls` does: sorted names, in columns on a terminal; `-l` with mode, owner, group, size and date (`-h`: sizes as `4.0K`, `13M`), `-a` and `-A` names with a leading dot, `-F` marks directories, `-d` a directory itself, `-t` and `-S` the newest or largest first, `-r` the other way round, `-1` a name a line (`man ls`) |
| `cd [dir]`, `pwd` | change and show the working directory |
| `cat <file>...` | print files; after a `\|` what comes in |
| `cp [-r] <from> <to>`, `mv <from> <to>` | copy, move or rename (to a directory: keeps the name; names are their bytes, so `mv docs Docs` renames, or moves `docs` into `Docs` if that is a directory). A directory can't be moved into itself (`mv /a /a/b` is refused). `mv` replaces a file at the destination (`-n` keeps it), never a directory |
| `cp [-r] <from>... <dir>`, `mv <from>... <dir>` | copy or move several into a directory already there, each by its name; one that fails is reported and the rest still go |
| `cp -r <dir> <to>` | copy a directory and all in it, into `<to>/<dir>` if `<to>` is there; what is there already is merged into. The copies are yours; links are reported, not copied (`man cp`) |
| `rm [-f] <path>...`, `mkdir [-p] <dir>...` | delete files or empty directories (`-f`: a missing one is no failure), create directories (`-p`: and those above); each path in turn, a failed one reported and the rest still done |
| `rmdir [-v] <dir>...` | delete empty directories only |
| `df [-h] [<path>...]` | the card's size, used and free space, in the columns `df` has on Linux |
| `cmp [-s] <file> <file>` | whether two files have the same bytes, and where they first differ |
| `rm -r [-fv] <path>...` | delete directories and everything in them, a step at a time (Ctrl-C stops it); an entry that can't go (open, read-only) is reported and kept with its parents, the rest still goes (`man rm`) |
| `find [<dir>...] [-name <pattern>] [-type f\|d]` | the paths in directory trees, by name and kind; put the pattern in quotes (`man find`) |
| `du [-shb] [<path>...]` | the size of directory trees: the bytes in the files and the space they take on the card (whole blocks, directories included), a line per directory or one per path with `-s`; read-only, Ctrl-C stops it with the total so far (`man du`) |
| `fetch [-f] [-k] <url> [<file>]` | download a file over HTTPS (or plain HTTP), with its SHA-256 ([TLS and HTTPS](tls.md#downloading-files)) |
| `echo [-n] <text>` | print the text (`-n`: without a newline); `> file` / `>> file` after any command (the shell's redirect) writes / appends its output to a file |
| `sha256sum <file>...`, `sha256sum -c <list>` | print files' SHA-256, or check files against a checksum list (also `sha1sum`, `sha512sum`; [below](#checksums)) |
| `gunzip [-k] [-f] <file>...`, `zcat <file>` | decompress `x.gz` to `x` (`x.tgz` to `x.tar`); print a gzip file decompressed ([below](#gzip-files)) |
| `gzip [-k] [-f] [-1..-9] <file>...` | compress `x` to `x.gz` ([below](#gzip-files)) |
| `tar tf <archive>`, `tar xf <archive> [-C <dir>] [-k]` | a program: list or extract a tar archive, plain or gzipped ([below](#tar-archives)) |
| `tar cf <archive> [-C <dir>] [-f] <path>...`, `tar czf ...` | a program: make a tar archive, plain or gzipped ([below](#making-an-archive)) |
| `unzip -l <archive>`, `unzip [-o] <archive> [-d <dir>]` | a program: list or extract a .zip archive ([below](#zip-archives)) |
| `pkg install`, `update`, `remove`, `list`... | a program: apps as signed packages, with what they need ([below](#packages)) |
| `sd` | card and volume information, whether it's encrypted, SPI clock |
| `sd format [plain] [erase] [inodes <KB>]` | root: erase the card and format it as ext4 (one partition), encrypted unless `plain`, with the `/sys` and `/var` directories made; an encrypted format shows the card's key once, for offline recovery. `erase` first erases the whole card with its own erase command, and formats it only if it then reads as empty. `inodes <KB>` sets one inode (one file or directory) per that much card, 4 to 16384, default 256 |
| `sd test [KB [keep]]` | root: write/read benchmark (everything else waits meanwhile) |
| `clocks sd <MHz>`, `clocks sd default` | root: the most the card's SPI clock may be, saved (default 25; `man clocks`) |
| `sd unmount` | root: unmount the card, to remove it; it stays unmounted until `sd mount` |
| `sd mount` | root: mount the card again after `sd unmount` or a card job |
| `sd check [force]` | root: check the file system of an unmounted card, reading only; on a mounted card, report what the mount found: the journal replayed or not, read-only after an error, the volume's error flag |
| `sd check fix` | root: not implemented yet (it says so); a plain card is repaired with `e2fsck` on a computer |

Several of these also work in a pipe, on bytes: `fetch <url> -`, `gzip -c` and `gunzip -c` write
to their output, and `sha256sum`, `gunzip`, `gzip` and `tar` read what the command before them
writes (`fetch <url> - | sha256sum`, `tar c dir | gzip > d.tgz`); see
[Pipes of bytes](#pipes-of-bytes).

- **Long commands run in steps.** `ls`, `cat`, `cp`, `gunzip`, `zcat` and `gzip` do a
  little work per pass of the main loop, so SSH sessions, the console and the watchdog keep
  going; Ctrl-C stops them. Commands typed meanwhile run afterwards.
- **`cp` copies into `<to>.part`** and puts it in place only when the copy is whole, so Ctrl-C, an
  error or a full card removes the `.part` and leaves an existing `<to>` as it was.
- **A file is replaced in one step.** `cp`, `fetch -f`, `gunzip -f`, `gzip -f`, `tar x`,
  `tar c -f`, `unzip -o` and a download with `scp -f` or `sftp`'s `get -f` rename the
  finished `.part` over the old file. The name always has the old file or the new one, whole,
  also when the power goes in between; no other name is used on the way. A reset can leave the
  `.part`.
- **A file that can't be replaced stays, and so does the new one.** When the old file can't be
  replaced, `cp`, `fetch`, `gunzip`, `gzip`, `tar c`, `scp` and `sftp` leave it as it was, keep the
  new file in its `.part` and say why and where (`cp: the copy is in <to>.part`): a long download
  isn't thrown away. That is so when a running command has the old file open, when it is another
  user's file in a sticky directory (in a directory that isn't sticky and that you may write, it is
  replaced), and when the card is full or fails at that step. A replace needs 32 free blocks on the
  card (128 KB with the 4 KB blocks of `sd format`), twice what a rename to a new name needs: with
  less it says `the card is full`. The `.part` stays until you move or remove it (`mv <to>.part
  <name>`). All of this holds for a log file in `/sys/log` that someone is reading too. As for `rm`,
  root and the file's owner go first when other users are only reading it: their command stops (`the
  file was changed or removed meanwhile`). `tar x` and `unzip` skip such an entry and delete its
  `.part`.
- **A `.part` already there is someone's file.** `cp`, `fetch`, `gunzip`, `gzip`, `tar` and
  Lua's `sos.http.download` never write over one: they refuse with `x.part: exists (move or
  remove it)` (`tar xf` skips that entry with the reason) and leave it as it was.
- **A name too long to take `.part`** is written to its name cut short + `.part`, in the same
  directory, by all of them (`src/files/partname.h`, #882), so that SOS can still address a
  left-over one: the temporary's name stays within the 255 bytes a name may have on the card,
  and its whole path within 253 bytes, so that `rm <path>` fits in a typed line (256 bytes). The
  cut never splits a character. With no room for even one character of the name (a directory
  path of about 247 bytes or more; a few less when the name starts with a character of several
  bytes), the write is refused up front: `path too long`. A path that needs
  quotes (a space in it) takes 2 bytes more than the line may have left; remove such a
  left-over from Lua instead: `os.remove("<path>")` takes up to 255 bytes.
- **`tar x` and `unzip` write a deep file through the target directory.** They extract entries
  into directories with longer paths than you can type (next item). A file with no room for a
  `.part` beside it is written in the directory you extract into, as `tar-<8 hex
  digits>.part` or `unzip-<8 hex digits>.part`, and renamed into its place when it is whole.
  That path is within the same 253 bytes. You must be allowed to write in the target
  directory, and its own path may have at most 235 bytes for `tar` and 233 for `unzip`;
  otherwise the entry is skipped with the reason and the rest is extracted. The temporary is
  private (0600) while it is in the target directory: the file gets the archive's mode once
  it is in its place. Only the file the command wrote is renamed from there: if the name has
  another file by then, or none, the entry is skipped and says so. A power cut can
  leave one such file there: remove it with `rm <target>/tar-<digits>.part`, or, when the
  target's path needs quotes, with `os.remove()` as above. A later run
  draws new digits, so it is not in its way.
- **How long a path can be.** A path you type has at most 255 bytes, in every command. A tree
  can hold longer ones, for example after a directory in it was renamed to a longer name.
  `rm -r`, `du`, `chmod -R` and `chown -R` reach every entry whose whole path has up to 511
  bytes, which is the longest the card's file layer takes, and go 128 directories deep, counting
  the one you name (#1427). Past either limit they report the entry (`path too long`, `too many
  directories deep`), leave it as it was, go on with the rest and fail. A directory that is too
  deep is not entered: run the command on a directory further down. For a path that is too
  long, give a directory above it a shorter name with `mv`. Starting further down isn't always
  enough: under many short names (255 directories of one byte each) no path you can type
  reaches the last ones. Then move a directory from down there to a shorter place with `mv`,
  and run the command on it there. `tar x` and `unzip` extract an entry whose whole path, the
  target directory's and its name together, has up to 511 bytes, and `tar c` archives entries
  with paths up to 511 bytes below the paths you give it, 16 directories deep. The other
  commands refuse a path over 255 bytes: to read or copy a file down there, move a directory
  above it to a shorter place with `mv` first, or use SFTP from a computer, which takes paths
  of up to 511 bytes in every request (see [File transfer](#file-transfer-sftp)). A line
  that carries such a path can be longer than 512 bytes, which `grep` matches in pieces
  (`man grep`).
- **A slow SSH client** slows `cat` down instead of losing output. Printing a file over SSH runs
  at about 130 KB/s (encryption-bound); copying on an unencrypted card at about 580 KB/s.
- **What reaches the terminal is text.** `cat`, and every other command, shows controls,
  escape sequences, invalid UTF-8 and invisible or bidi characters as `.` on the terminal, so a
  file can't retitle it, move the cursor or rewrite what is on screen. A pipe or a `>` file gets
  the exact bytes: `cat a > b` copies, `cat f | grep x` matches the real bytes
  ([design](design/terminal-sink.md)).
- **A file being written is synced once a second.** `tee`, `> file`, `cp` and SFTP uploads sync
  the file they write at most once a second while it grows, so a reset loses at most the last
  second. `ls -l` shows such a file's size and date as the card has them. For `tee` and `> file`
  that holds while the stream pauses too (a slow server, a quiet `ping`): what was written is
  synced within a second, with no further output needed. A `> file` line isn't slowed by a slow
  SSH client, since nothing goes to the terminal.
- **Open files are protected:** a file that a running command has open can't be deleted or
  replaced, and the card can't be formatted or unmounted meanwhile. It can be renamed or moved while
  it is only being read: the command reads on. One exception: root, SOS itself and
  the file's owner can change, replace or delete a file that other users are only reading. Their
  command then stops with `the file was changed or removed meanwhile: open it again`, an SFTP
  download fails, and `more` says that a read failed.
- A file name with spaces is quoted or escaped, as in a Unix shell: `cat 'my file'`,
  `cp my\ file backup` (QUOTING in `man intro`). Tab doesn't offer such names yet. Files are
  dated with the system clock (UTC), which comes from the RTC or NTS.
- **A card taken out while mounted** is noticed at its next failed read or write: the mount is
  dropped, and the card is mounted again when it answers (the next file command, or the log
  writer's try every minute), so the log files go on by themselves (#191). Run `sd unmount`
  before taking a card out anyway: nothing is cut mid-write.
- **After `sd unmount`** the card stays unmounted until `sd mount` (root, #766):
  nothing else mounts it, not a file command, SSH or SFTP, Lua, a TLS connection or the
  log writer. They fail meanwhile with `the card was unmounted by 'sd unmount': 'sd mount' as
  root mounts it again`; `sd` says `unmounted by hand`. `sd format` still asks,
  and mounts the card it formatted. `sd unmount` (and `sd format`) refuses while
  anything holds a file open: a file command, an SFTP transfer, the pager, a file a Lua script
  is reading (for up to 2 s after its last read) or a file being saved through the staging
  directory (a man page, the time zone bundle). The refusal says how many holders there are. `tail -f` opens the file only for each
  look, so it holds nothing: after the unmount it ends.
- **Card detect:** the PiCowbell's socket switch reaches GP15 only with solder jumper SJ1 closed
  (open from the factory; closed on dev-1). The board can't tell, so it's a per-board setting:
  `sd detect 15` as root, or `sd_card_detect = 15` in a provisioning file. With it, a
  card is unmounted the moment it's taken out and mounted when it's put in; after `sd unmount`,
  taking the card out and putting a card in (the same or another) mounts it, as `sd mount`
  would, and the log names the card: `sd: card put in after sd unmount: mounted <card id>`.

## What SOS keeps on the card

SOS keeps its own data in two trees, and each user has a home of their own
(design: [fs-layout.md](design/fs-layout.md), [permissions.md](design/permissions.md) §5):

| Path | Holds |
|---|---|
| `/home/<name>` | a user's own files: only that user (and root) may enter it (0700). The user's SSH shell and SFTP session start there |
| `/root` | root's home (0700): root's SSH shell, SFTP session and cron tasks start there. The console starts at `/`; `cd` goes to `/root`. Root's scripts and programs run from there |
| `/sys/bin/` | the runtimes' gates: `/sys/bin/lua` is an empty file whose owner, group and mode say who may start [Lua](lua.md#who-may-start-lua) (root's, 0755 when made; root narrows it). `/sys/bin/native` says it of native programs (root's, 0700 when made); those that root installed in `/var/bin` everybody may start by name (`man native`) |
| `/sys/log/` | the log files ([System](system.md)) |
| `/sys/man/` | the manual pages ([how they get there](editor.md#manual-pages)) |
| `/sys/tz/zones.bundle` | the time zone bundle (`timectl zone install`) |
| `/sys/tmp/` | `sd test`'s file, `sd-test` |
| `/var/conf/motd` | a message shown at every shell login, if root writes one ([Remote access](remote-access.md#a-message-at-login)) |
| `/var/conf/tls/roots.pem` | the trusted TLS roots ([TLS](tls.md#trusted-root-certificates)) |
| `/var/conf/mail/` | root's: the accounts of the firmware's `mail`, which is gone, stay here with their sealed passwords until root removes them |
| `/var/mail/<uid>/` | the mail program's ([`mail`](../apps/mail/README.md)): accounts, mail (Maildir++), drafts, in the user's own directory |
| `/var/lua/lib/`, `/var/lua/autorun.lua` | Lua modules and the script run after boot, root's ([Lua](lua.md)) |
| `/var/python/lib/` | Python modules, root's; only an image built with Python makes it ([design](design/micropython.md)) |
| `/var/bin/` | scripts run by their name, for every user (root's to put there; a user's own are in `/home/<name>/bin`): [Lua](lua.md#running-by-name) |
| `/var/lib/` | shared libraries for native programs, root's ([design](design/shared-code.md#11-shared-libraries)); empty until there is a package of one |
| `/var/apps/` | apps of several files, one directory each, with a launcher in a `bin` (root's; a user's own go in `~/apps`): [Lua](lua.md#apps-of-several-files) |
| `/var/www/` | root's pages for the web server; a user's own go in `~/public_html` (`man httpd`) |
| `/var/conf/httpd.conf` | the web server's rules, if you want any: types, headers, names, `.gz` copies (`man httpd`) |
| `/var/man/` | manual pages root adds (`man man`) |
| `/var/tmp/<uid>/` | a user's staging directory (0700): what a command writes before it has its name |
| `/var/inbox/` | the one shared place (1777): any user leaves a file there, and only its owner (or root) removes it |

`sd format` makes these directories, and every mount puts their owners and modes right (a
card changed on a computer, or a mode root got wrong). A user's home, mail directory and
staging directory are made by `user add`, or by the next mount.

**Who may change what.** Every file and directory has an owner and a mode, as on Unix
(`ls -l` shows them; `chmod` changes a mode, for the owner and root, and `chown` an owner, for
root only). The file commands,
SFTP and Lua scripts all go through the same test: the caller's user against the file's owner
and mode, and against each directory on the way. Root passes every test but "run a file that
has no execute bit". So:
- `/`, `/sys`, `/var` and `/var/conf`, and what root puts in them, are root's, and readable by all
  but the log (`/sys/log`), the schedule (`/var/conf/cron.tab`) and
  the staging directories;
- a user's home, mail and staging directory are theirs alone, and `/root` is root's;
- `/var/inbox` is the shared place.

Root is the console and `ssh root@<host>`, in the shell and in SFTP (an SFTP session has the
rights of the user who logged in), and the scripts, programs and scheduled lines that root starts. A refused change says `<command>: <path>: permission denied`. New files
are 0644 and new directories 0755: a file in a home is private because the home is. SOS's own commands still
write `/sys` for any shell, but only from sources the caller can't choose: the logger, and
`timectl zone install`, which downloads from a fixed URL.

A `\` is a name's byte on the card, so the shell, `tar` and `fetch` can make a name with one.
SFTP lists such a name but can't open, rename or remove it: the SFTP server reads `\` as `/`.

## Checksums

`sha1sum`, `sha256sum` and `sha512sum` print a file's hash in GNU's format (`<hex>  <name>`),
and with `-c` check the files a published list names (full rules in `man sha256sum`; design:
[docs/design/archives.md](design/archives.md) §4):

```
sha256sum pkg-1.2.tar.gz
sha256sum -c /apps/SHA256SUMS
sha256sum -c --ignore-missing SHA256SUMS
```

- `-c` reads GNU lines (`<hex>  <name>`, `<hex> *<name>`, the `\` escape) and BSD lines
  (`SHA256 (<name>) = <hex>`, for the command's own algorithm). It prints `<name>: OK`, `FAILED`,
  `missing` or the error per file, then the counts (`2 OK, 1 FAILED`). The shell has no exit
  status, so that last line is the result.
- Names in a list are relative to the **list's** directory. Absolute names and names with `..`
  are refused (`unsafe path`): a list from a server can't make the board read outside its
  directory.
- With `-c` after a `|` (no list name, or `-`), the list itself comes from the pipe, its names
  relative to the working directory: `fetch <url>/SHA256SUMS - | sha256sum -c`. A list cut by a
  failed command says `input failed: the list is incomplete` and never reads as all verified.
- After a `|` they hash what the command before writes (`cat f.bin | sha256sum`,
  `fetch <url> - | sha256sum`) and print `-` for the name. If that command fails or is stopped,
  no hash is printed, only `sha256sum: -: input failed`. See [Pipes of bytes](#pipes-of-bytes).
- A job like `cat`: one file at a time, 4 KB per step, Ctrl-C stops it. Hashing is wolfCrypt's,
  in software on core 0, except that `sha256sum` (and `fetch`'s SHA-256) uses the RP2350's
  SHA-256 block when no other shell is using it: the same result, faster.

## Pipes of bytes

A pipe carries bytes exactly, and some commands read one: `sha1sum`, `sha256sum`, `sha512sum`,
`gunzip`, `zcat`, `gzip` and `tar t`/`tar x`, and `tar c` writes an archive to one (design: [docs/design/binary-pipes.md](design/binary-pipes.md),
#320). `gunzip -c` and `gzip -c` write to their output instead of a file; `gzip` never writes
compressed data to the terminal.
`fetch <url> -` sends a download down a pipe instead of saving it:

```
cat firmware.bin | sha256sum
fetch https://example.org/x.bin - | sha256sum
fetch https://example.org/x.bin - | tee /apps/x.bin | sha256sum
fetch https://example.org/data.csv.gz - | gunzip > /data.csv
dmesg | gzip > /dmesg.gz
fetch https://example.org/pkg.tar.gz - | tar x -C /apps
tar c logs | gzip > /backup/logs.tar.gz
```

- Up to three commands in a line, each after a `|`, with filters (`grep`, `tee`, ...) between
  them if wanted. A command that doesn't read a pipe is refused after a `|` (`ls: doesn't read
  a pipe`); without a pipe in, a reader prints its usage (it never reads the keyboard).
- Each command only gets as much as the next takes: `fetch -` reads from the network only what
  the reader has room for, so a slow reader slows the server rather than filling memory.
- Messages (errors, usage, warnings, `fetch`'s redirects and summary, `http get`'s status line)
  go to the terminal, never down the pipe or into a `>` file, for every command (#364). Under
  `| more` they appear in the pager's text. A command that fails tells the line, so
  `ls nosuch | sha256sum` prints the error and no hash.
- Quitting the pager with `q` in `... | tee f | more` lets the command run on to its end into
  `f` (the shell says `writing the rest into the file; Ctrl-C stops`), so the file is whole.
- When a command fails or is stopped, the command after it is told (`sha256sum` then prints no
  hash), the commands before it stop quietly, and a `tee` or `>` file of the line says
  `<file>: incomplete, <n> bytes written`. When a reader ends before its writer (it has all it
  wants) and a `tee` or `>` sits between them, the writer still runs to its end, so the file is
  whole; `head` after a `tee` works the same way.
- `fetch <url> - > <file>` writes in place, as any `>`: no `.part`, and an existing file is
  replaced without `-f`. `fetch <url> <file>` keeps those rules.

## gzip files

`gunzip x.gz` decompresses to `x` and deletes `x.gz` (`-k` keeps it); `x.tgz` gives `x.tar`.
`zcat x.gz` prints it decompressed without changing it (`zcat old.log.gz | grep error`). Both
run as jobs (Ctrl-C stops them) and read what GNU gzip writes, including joined files
(`cat a.gz b.gz > c.gz`) and zero padding after the end.

- **Nothing half-written:** gunzip writes `x.part` and renames it to `x` only when the whole
  file has been read and its CRC-32 and length checked. A corrupt or cut file, a full card
  (`card full`) or Ctrl-C deletes the `.part` and keeps the input (an `x.part` that was already
  there is refused, never touched). An existing `x` is replaced
  only with `-f`.
- **Memory:** about 50 KB while it runs (`zlib` in `mem` is zlib's state and 32 KB window); it
  is refused when that would leave less than 64 KB free. One of gunzip, zcat and gzip runs at a
  time across all shells; another is refused with `busy: gunzip is running in another shell`.

`gzip x` compresses to `x.gz` and deletes `x` (`-k` keeps it); `-1` (fastest) to `-9`
(smallest), 6 by default. The output is standard gzip with no name and date 0 in its header
(like `gzip -n`), so `gunzip` on a computer reads it after an SFTP download.

- **Nothing half-written:** it writes `x.gz.part` and renames it to `x.gz` at the end; an error,
  a full card (`card full`) or Ctrl-C deletes the `.part` and keeps `x`. An existing `x.gz` is
  replaced only with `-f`. Names ending in `.gz` or `.tgz` and directories are refused.
- **Smaller memory, slightly bigger files:** a 4 KB window and zlib's memory level 6 take about
  54 KB (about 65 KB in all while it runs, with the same 64 KB kept free), where a computer's
  gzip settings would take 262 KB. Files come out larger than with `gzip` on a computer: about
  5 % for logs, up to 20 % for prose and source code
  ([measurements](design/archives.md#54-gzip)).

## tar archives

`tar` and `unzip` are programs of a Pico Plus 2 W, from the package `tar`
([below](#commands-that-are-programs)). A Pico 2 W doesn't have them.

`tar tf pkg.tar.gz` lists an archive, `tar xf pkg.tar.gz -C /apps` extracts it (into the working
directory without `-C`; the directory must exist). `.tar`, `.tar.gz` and `.tgz` are read alike:
gzip is recognised by its first bytes and decompressed in the same pass. GNU tar, bsdtar and pax
archives work, long names included. The listing goes through pipes (`tar tf x.tgz | grep src/`).
Full rules in `man tar`; design: [docs/design/archives.md](design/archives.md) §6.

- **Names are checked first.** A leading `/` is removed; names with `..`, entries whose whole
  path would be over 511 bytes, paths over 32 directories deep (the target's counted, so
  `rm -r` reaches everything a run unpacked; the command fails at its end), links, devices and
  FIFOs are skipped with the reason, and the rest is extracted. A path you may not write (by its owner and
  mode) is skipped with `permission denied`, as for `cp`. A sparse file is refused by name.
- **The command fails** when an entry that should be there isn't, and the rest is still extracted or
  archived. A file that `-k` keeps is such an entry; links, devices, FIFOs and the archive itself
  are not (`man tar`, RESULT).
- **Nothing half-written:** each file is written to `<name>.part` and renamed at its end;
  a damaged archive or a full card stops with `stopped: <why>`, removing only the current
  `.part`, and so does Ctrl-C, without a word. An existing file is replaced, as on Linux, in one step, so the name has the old file or
  the new one; `tar xkf` keeps it. A file in a directory whose path is too long for a
  `.part` beside it is written through the target directory (see "`tar x` and `unzip` write a
  deep file through the target directory" above).
- **Dates are kept:** files and directories get the archive's dates (UTC, like every file
  date on the card). Files and directories get the archive's modes, less group and others'
  write and set-uid or set-gid; the owner is whoever extracts. A directory gets its date and
  mode after the last entry, if its name still leads to the directory `tar` made (anything
  else found there is left as it is). `tar` keeps them for 87
  directories with paths of 30
  bytes below the target, fewer with longer paths (15 at 260 bytes). One there is no room for
  gets them as it is made, and may keep the time of extraction.
- **Progress and summary:** on a terminal (the console, SSH with a pty) `tar x` and `tar c`
  keep a progress line up to date: files, size, rate, how much of the archive is read and the
  directory being written. It ends with the counts, size, time and rate (`28258 files, 0
  directories, 0 skipped: 305 MB from 49.5 MB in 41:12 (126 KB/s, 11 files/s)`).
- **Memory** is its own, in PSRAM, and several can run at the same time.

### Making an archive

`tar cf www.tar -C /apps www` makes an archive of `/apps/www` with names starting `www/`;
`tar czf` makes it gzipped. Paths are relative to `-C` (or the working directory), stored as
given without a leading `/`; directories are taken whole, up to 16 levels deep. The archive is
ustar with pax records for long names (each entry's mode, its owner's and group's uid, the
card's UTC dates), so `tar xf` on a computer reads it after an SFTP download. An entry goes in
when its whole path on the card has up to 511 bytes; a longer one is skipped and said (`name
too long, skipped`), never cut. GNU tar, bsdtar and `tar xf` here read names of that length.

- **Skipped and said:** the archive itself, files being written (open for writing elsewhere,
  e.g. an SFTP upload or `tee`), unreadable files, paths that don't exist. All but the first make
  the command fail, and the archive is made with the rest. A path with `..` is refused.
- **Nothing half-written:** it writes `<archive>.part` and renames it at the end; Ctrl-C, an
  error or a full card deletes the `.part`, and so does an archive with nothing in it. An
  existing archive is replaced only with `-f`.

## Zip archives

`unzip -l x.zip` lists an archive and `unzip x.zip` extracts it into the working directory, or into
`-d <dir>`. An existing file is skipped unless `-o`. The archive must be a file on the card, not a
pipe: its directory is at its end. That directory is checked before anything is written, so a
download cut short or an archive whose entries overlap is refused whole; then each file's size and
CRC-32 are checked, and one that is wrong is deleted while the rest are extracted. Names, links,
dates and modes follow `tar x`'s rules, paths up to 511 bytes and the temporary of a deep file
included. Encrypted entries, compression other than deflate, Zip64 and
archives in several files aren't supported (`man unzip`;
[design](design/archives.md#11-unzip)).

## Commands that are programs

`tar` and `unzip` (package `tar`), `less`, `edit`, `man`, `watch` and `pkg` (`base`) and `http` (`http`) are programs on
the card of a Pico Plus 2 W. Without its package such a name says which one it is:

```
alice@sos> edit notes.txt
edit is a program now: sudo pkg install base
```

`pkg` itself is one file, `/var/bin/pkg`, that needs nothing else on the card. Without it, its name says to copy it there
([building.md](building.md)), and it installs the rest.

A Pico 2 W runs no programs and doesn't have these commands: `edit: unknown command (only on a Pico Plus 2 W, as a
program)`. In both cases, and on a board whose packages are gone, an owner still has `cat`, `more`, `echo` with `>`,
`cp` and `mv`, `fetch`, `gzip` and `gunzip`, and SFTP and `scp` to change a file on a computer; on a Pico Plus 2 W `pkg`, copied there again if
it is gone too, brings the programs back. Without a card there are no files, no `pkg` and no program, but the configuration, the network and the log
(`dmesg | more`) need none.

**Scheduled lines** from a firmware before 2027 that use one of these names stay in the table and don't run: `cron` shows each as
refused, and the log says why. On a Pico Plus 2 W, install the package, remove the entry and add it again.

## Packages

`pkg`, a program of a Pico Plus 2 W, installs apps made into packages: a `.tgz` with a list of its files and their hashes, signed. Its page
(`man pkg`, [reference](commands.md#packages)) has all of it.

```sh
pkg available                    # what the repository has
pkg install web                  # downloads it, and what it needs
pkg install /inbox/plot-1.0.tgz  # from the card; what it needs is looked for beside it
pkg list                         # yours, then the system's
pkg update
pkg remove web
```

- **Root's packages are everybody's** (`/var/apps`, `/var/bin`, pages in `/var/man`); a user's are their own
  (`~/apps`, `~/bin`). Only root changes the system's.
- **Nobody is trusted at first.** Root adds the public key of whoever signs, once: `pkg key add <file>`.
  `--unsigned` takes an archive named on the line without one, never what it needs or a download.
- **Checked first, then installed.** Every reason against it is said, and nothing has changed. After a power
  cut in the last step, the next `pkg install`, `update` or `remove` finishes it.
- Making a package: [apps/README.md](../apps/README.md#packages). Design: [packages.md](design/packages.md).

## Checking the card

`sd check` (root) checks the file system of a card unmounted with `sd unmount`, on core 1, so
the board goes on working meanwhile (design: [card-jobs.md §8](design/card-jobs.md)):

```
sd unmount
unmounted; safe to remove the card
sd check
checking the card's file system; nothing is written
light check: no damage found; 1204 inodes in use checked, 97 of them directories, in 4 s
the card stays unmounted: 'sd mount' mounts it again
```

It reads what is in use and judges one structure at a time: the groups' counts and bitmaps, every
inode and where its blocks lie, every directory and the inodes its entries name. Each problem is a
line (50 at most, then a count) and the command fails. That is the light check, on both boards.

On the Pico Plus 2 W it is the **full check**, and its summary says so. It also finds blocks two files
hold (and names them), space in use that nothing holds, wrong link counts, files no directory
names, and directories cut off from the root. It keeps tables for the whole card in PSRAM, about
2.5 MB for 64 GB; when they don't fit it says so and makes the light check. On the Pico 2 W
`e2fsck` on a computer finds those.

A card whose journal has changes to replay is refused (`sd mount` replays them);
`sd check force` checks it as it is, for a card that can't be mounted. The `sd-check` row of
`health full` repeats the last result.

On a mounted card, or one it can mount, `sd check` reports what the mount found (design:
[ext4.md §7](design/ext4.md#7-checking-a-card)):

```
sd check
sd check: ext4, mounted clean
sd check: writable
sd check: this is the mount's state: 'sd unmount', then 'sd check' checks the file system
```

The first line says `mounted after replaying the journal (the board reset or the card came out
while writing)` instead when the mount replayed the journal; the second says `read-only until
the next mount: <why>` after an error; and a third, `sd check: the volume's error flag is set:
...`, comes when the file system recorded an error. A read-only card or the error flag fails the
command. `sd check fix` says it isn't implemented yet; a plain card is checked and repaired with `e2fsck` on a computer
(`man sd`, REPAIRS AND RECOVERY). The exFAT checker and its repair, which ran on an unmounted
card, went in ext4 phase 4 ([ext4.md](design/ext4.md) §17, step 3; their design is history in
[sd-check.md](design/sd-check.md)).

## Encrypted cards

`sd format` encrypts the card by default, so a card taken out of the device can't be read
without it. Everything written to the card from then on is encrypted, file names included; the
file system, the file commands, SFTP and Lua work as before. Formatting alone doesn't erase the card's
old contents, though: files from earlier, unencrypted use stay readable on it until new data
overwrites them. `sd format erase` erases the card first. What it can't reach is old copies that only
the card's own controller sees, so a card that held secrets unencrypted is best replaced by a new one.
Cards formatted elsewhere, or with `sd format plain`, still work unencrypted; `sd` shows which
kind is in.

- **The key:** each card has a random data key, stored on the card encrypted with this board's
  card key. The card key is made from two things: the board's root secret, and the **owner
  secret**, 32 random bytes kept in the sealed configuration. So a card unlocks at boot with
  nobody logged in, and survives reflashing. A card made by another board is refused (`sd
  format` erases it for use here). The card holds two copies of its header; a damaged first
  copy is rewritten from the second.
- **Erasing the configuration locks the cards.** `config reset`, erasing the configuration
  over USB, and provisioning the board again all destroy the owner secret: the board that
  comes back is a new owner, and cards the old one encrypted can only be read with the key
  shown when each was formatted. This is deliberate: otherwise someone who has the board
  could erase its configuration, set it up as their own, and have it unlock the cards.
  `config reset` warns before it does this. This holds for the live board: a copy of the
  configuration sectors taken from flash earlier, put back, brings the old owner back (rollback,
  accepted in #64, decision 8).
- **What it protects:** a lost or removed card. Not yet a stolen board: on a board with no
  valid root secret in OTP the root secret is in flash, which can be read out (issue #64).
- **Recovery:** an encrypted `sd format` prints the card's id and data key when it finishes, and
  only then: no command shows it later. Store it offline: it's the only way to read the card
  if the board is lost or its configuration erased. With it, a Linux PC reads the card
  (`tools/host/sdcrypt.c` decrypts an image of it with the key in a file, and `sdcrypt info`
  prints the `cryptsetup` line to open the card directly). `sdcrypt decrypt` writes a new file
  only, readable by you alone (it refuses an existing one, so it can't overwrite the card or its
  image), and fails, naming the sector, when reading stops early or the image ends partway
  through a sector. A card whose key wasn't saved can't
  have it shown again; formatting it anew shows a new key (and erases the card).
- **Cards from older firmware** were encrypted under a device key kept in flash, which this
  firmware no longer uses. They are refused with a message: format them again, or read them
  on a PC with their saved key.
- **Speed:** the encryption is software AES (the RP2350 has no AES hardware), using wolfSSL's
  Thumb-2 assembly: about 1.1 MB/s write and 1.0 MB/s read on the card, against 2.0 / 1.7 MB/s
  unencrypted. Copying on the card slows down by about as much; SFTP is limited by SSH's own
  encryption and barely changes.
- A PC sees an encrypted card as unformatted. Don't let it format the card.

## File transfer (SFTP)

The SSH server also serves SFTP on the card, with the same login:

```sh
sftp <user>@<device-ip>            # or scp, FileZilla, WinSCP ...
sftp> put photo.jpg
sftp> get notes.txt
```

- Upload, download (resumable: `reput`, `reget`), `ls`, `mkdir`, `rmdir`, `rm`, `rename`. The root
  is the card's root.
- Attribute changes: a file's or directory's modification time can be set (`scp -p`, sftp's
  `put -p`), and a file's size (cut, or extended with zeros up to 1 MB). A client's `chmod` is
  carried out for the file's owner and root; a change of owner only for root (the owner and
  group a file has already pass for anyone). Access times are accepted and ignored. All pass the
  same test as any change (below), and a time set this way has whole seconds (up to 2038); SFTP
  carries no more. The board dates what it writes itself to the microsecond.
- Listings show each file's real mode, owner and group (as uids). An upload takes the mode the
  client sends, less group and others' write, so a file private on the computer is private on
  the board.
- A path has at most 511 bytes, the longest the card's file layer takes (#1427), in every
  request: uploads and downloads, listings, `mkdir`, `rmdir`, `rm`, `rename` (both names) and
  attribute changes. That is more than the 255 bytes of a path typed on the board, so SFTP
  reaches files deep in a tree that the shell's commands can't name. The limit holds for the
  path as the client sends it, and for a relative name as it is joined to the directory the
  session starts in, one name at a time: a detour through `..` counts, so `e/f/../../f` can be
  refused where `e/../f` is taken. A longer path is refused with a failure. Nothing is cut: no
  file or directory is made, changed or removed under a shorter name, and after such a refusal
  the session goes on (a request that is malformed still ends it, as before). A
  listing shows every name in a directory, also one whose own path would be longer than 511
  bytes. Such an entry can't be named until a directory above it gets a shorter name. The
  board's own `scp` and `sftp` commands are the other end: there a path on the card is a typed
  one, 255 bytes.
- `scp` (OpenSSH 9.0 and later) copies over SFTP and works. `scp -O` doesn't: the old protocol
  runs `scp -t` on the board, which SOS's own `scp` doesn't have (see [Remote access](remote-access.md#running-commands-without-logging-in)).
- About 250–300 KB/s up and 170–200 KB/s down (2 MB files, over Wi-Fi that loses a few percent of
  packets). It depends on the network: lost packets and round trips are what it waits for (see
  `config/lwipopts.h` and the SSH window in `config/user_settings.h`). Each request is handled in
  one pass of the main loop: a 32 KB read reply holds the console and other sessions for up to
  ~0.1 s.
- An upload is synced to the card about once a second while it runs, so `ls -l` shows how far it
  has got and a reset loses at most the last second of it (see above).
- Each session uses about 73 KB of heap while transferring (35 KB idle); on a Pico Plus 2 W 23 KB,
  with 48 KB more in PSRAM while it has room (and less when idle). A transfer's open files count as in
  use, like a running `cp` (see above); a client that disconnects mid-transfer releases them.
- SFTP keeps at most 10 files and directories open at once, over all sessions; of those, at most
  6 directories being listed, 2 per session (`src/ssh/sftp_fs.c`). The last 2 of each count are
  for sessions logged in as root: an ordinary user's is refused once 8, or 4 directories, are
  open, whoever has them. One more is refused with a failure.
- Every call on the card, from SFTP, the file commands or a script, passes one test inside the
  file layer (`src/fs`): the caller's credential against the file's owner and mode, and
  against each directory on the way (read, write, search, and execute for a file that is run).
  Root passes every test but "run a file that has no execute bit". `/sys`, `/var` and
  `/var/conf` are root's by their owner and mode, not by their path (docs/design/permissions.md;
  see [What SOS keeps on the card](#what-sos-keeps-on-the-card)).
