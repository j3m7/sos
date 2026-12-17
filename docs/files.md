# Files (SD card)

The Adalogger's microSD slot (SPI0: SCK GP18, MOSI GP19, MISO GP16, CS GP17, at 25 MHz) holds
the device's files. Cards over 2 GB (SDHC/SDXC) formatted as exFAT work; the card is mounted
when first used. SOS uses exFAT cards only: a FAT32 card (as most cards of 32 GB or less ship) is
refused at mount with `sd: the card is FAT32; SOS uses exFAT cards only: 'sd format' on the
console erases and formats it, or format it as exFAT on a computer`, and nothing is written to
it. `sd info` still names it (`volume: FAT32 (not used: exFAT only)`), `sd check` refuses it with
the same sentence, and `sd format` formats it. The file commands work in every shell, SSH
included, and each shell has its own working directory:

| Command | |
|---|---|
| `ls [path]`, `cd [dir]`, `pwd` | list, change and show the working directory |
| `cat <file>` | print a file |
| `cp <from> <to>`, `mv <from> <to>` | copy, move or rename (to a directory: keeps the name; to the same name in another case, as `mv docs Docs`: renames in place). A directory can't be moved into itself (`mv /a /a/b` is refused) |
| `cp <from>... <dir>`, `mv <from>... <dir>` | copy or move several into a directory already there, each by its name; one that fails is reported and the rest still go |
| `rm <path>...`, `mkdir <dir>...` | delete files or empty directories, create directories; each path in turn, a failed one reported and the rest still done |
| `rm -r [-v] <path>...` | delete directories and everything in them, a step at a time (Ctrl-C stops it); an entry that can't go (open, read-only) is reported and kept with its parents, the rest still goes (`man rm`) |
| `du [-s] [-b] [<path>...]` | the size of directory trees: the bytes in the files and the space they take on the card (whole clusters, directories included), a line per directory or one per path with `-s`; read-only, Ctrl-C stops it with the total so far (`man du`) |
| `fetch [-f] [-k] <url> [<file>]` | download a file over HTTPS (or plain HTTP), with its SHA-256 ([TLS and HTTPS](tls.md#downloading-files)) |
| `echo <text>` | print the text; `> file` / `>> file` after any command (the shell's redirect) writes / appends its output to a file |
| `sha256sum <file>...`, `sha256sum -c <list>` | print files' SHA-256, or check files against a checksum list (also `sha1sum`, `sha512sum`; [below](#checksums)) |
| `gunzip [-k] [-f] <file>...`, `zcat <file>` | decompress `x.gz` to `x` (`x.tgz` to `x.tar`); print a gzip file decompressed ([below](#gzip-files)) |
| `gzip [-k] [-f] [-1..-9] <file>...` | compress `x` to `x.gz` ([below](#gzip-files)) |
| `tar tf <archive>`, `tar xf <archive> [-C <dir>] [-f]` | list or extract a tar archive, plain or gzipped ([below](#tar-archives)) |
| `tar cf <archive> [-C <dir>] [-f] <path>...`, `tar czf ...` | make a tar archive, plain or gzipped ([below](#making-an-archive)) |
| `sd` | card and volume information, whether it's encrypted, SPI clock |
| `sd format [plain]` | root: erase the card and format it as exFAT (one partition), encrypted unless `plain`, with the `/sys` and `/var` directories made; an encrypted format shows the card's key once, for offline recovery |
| `sd test [KB [keep]]`, `sd speed [MHz]` | root: write/read benchmark (everything else waits meanwhile); SPI clock |
| `sd unmount` | root: unmount the card, to remove it; it stays unmounted until `sd mount` |
| `sd mount` | root: mount the card again after `sd unmount` or `sd check` |
| `sd check` | root, on an unmounted card: check its exFAT file system, reporting problems without writing |
| `sd check fix` | root, on an unmounted card: check, show what it would repair, and after `yes` repair what loses no data (lost clusters, chains longer than their file, the allocation bitmap) |

Several of these also work in a pipe, on bytes: `fetch <url> -`, `gzip -c` and `gunzip -c` write
to their output, and `sha256sum`, `gunzip`, `gzip` and `tar` read what the command before them
writes (`fetch <url> - | sha256sum`, `tar c dir | gzip > d.tgz`); see
[Pipes of bytes](#pipes-of-bytes).

- **Long commands run in steps.** `ls`, `cat`, `cp`, `gunzip`, `zcat`, `gzip` and `tar` do a
  little work per pass of the main loop, so SSH sessions, the console and the watchdog keep
  going; Ctrl-C stops them. Commands typed meanwhile run afterwards.
- **`cp` copies into `<to>.part`** and puts it in place only when the copy is whole (an
  existing `<to>` is moved aside to `<to>.old` for the swap and removed after it), so Ctrl-C, an
  error or a full card removes the `.part` and leaves an existing `<to>` as it was.
- **A `.part` already there is someone's file.** `cp`, `fetch`, `gunzip`, `gzip`, `tar` and
  Lua's `sos.http.download` never write over one: they refuse with `x.part: exists (move or
  remove it)` (`tar xf` skips that entry with the reason) and leave it as it was.
- **A name too long to take `.part`** is written to its name cut short + `.part`, in the same
  directory, by all of them (`src/files/partname.h`, #882), so that SOS can still address a
  left-over one: the temporary's name stays within FatFs's 255 UTF-16 units and the 255 bytes
  `f_readdir` returns whole, and its whole path within 253 bytes, so that `rm <path>` fits in a
  typed line (256 bytes). The cut never splits a character. With no room for even one character
  of the name (a directory path of 248 bytes or more), the write is refused up front:
  `path too long`. Replacing an existing file whose name is too long to take `.old` moves it
  aside to its name cut the same way + `.old`. A path that needs quotes (a space in it) takes
  2 bytes more than the line may have left; remove such a left-over from Lua instead:
  `sos.remove("<path>")` takes up to 255 bytes.
- **A slow SSH client** slows `cat` down instead of losing output. Printing a file over SSH runs
  at about 130 KB/s (encryption-bound); copying on an unencrypted card at about 580 KB/s.
- **What reaches the terminal is text.** `cat`, and every other command, shows controls,
  escape sequences, invalid UTF-8 and invisible or bidi characters as `.` on the terminal, so a
  file can't retitle it, move the cursor or rewrite what is on screen. A pipe or a `>` file gets
  the exact bytes: `cat a > b` copies, `cat f | grep x` matches the real bytes
  ([design](design/terminal-sink.md)).
- **A file being written is synced once a second.** `tee`, `> file`, `cp` and SFTP uploads sync
  the file they write at most once a second while it grows, so `ls` shows its size and a reset
  loses at most the last second; until the first sync `ls` shows `being written` in place of the
  date. For `tee` and `> file` that holds while the stream pauses too (a slow server, a quiet
  `ping`): what was written is synced within a second, with no further output needed. A
  `> file` line isn't slowed by a slow SSH client, since nothing goes to the terminal.
- **Open files are protected:** a file that a running command has open can't be deleted or
  renamed, and the card can't be formatted or unmounted meanwhile.
- A file name with spaces is quoted or escaped, as in a Unix shell: `cat 'my file'`,
  `cp my\ file backup` (QUOTING in `man intro`). Tab doesn't offer such names yet. Files are
  dated with the system clock (UTC), which comes from the RTC or NTS.
- **A card taken out while mounted** is noticed at its next failed read or write: the mount is
  dropped, and the card is mounted again when it answers (the next file command, or the log
  writer's try every minute), so the log files go on by themselves (#191). Run `sd unmount`
  before taking a card out anyway: nothing is cut mid-write.
- **After `sd unmount`** the card stays unmounted until `sd mount` (root, #766):
  nothing else mounts it, not a file command, SSH or SFTP, Lua, mail, a TLS connection or the
  log writer. They fail meanwhile with `the card was unmounted by 'sd unmount': 'sd mount' as
  root mounts it again` (`by 'sd check'` after a check); `sd` says `unmounted by hand`. `sd format` still asks,
  and mounts the card it formatted. `sd unmount` (and `sd format`, `sd check`) refuses while
  anything holds a file open: a file command, an SFTP transfer, the pager, a file a Lua script
  is reading (for up to 2 s after its last read) or a file being saved through the staging
  directory (a man page, the time zone bundle, a mail file), and mail's open files: a message
  being read, shown, saved from or replied to, a draft being sent, a sync's download or folder
  walk. The refusal says how many holders there are. `tail -f` opens the file only for each
  look, so it holds nothing: after the unmount it ends.
- **Card detect:** the PiCowbell's socket switch reaches GP15 only with solder jumper SJ1 closed
  (open from the factory; closed on dev-1). The board can't tell, so it's a per-board setting:
  `sd detect 15` as root, or `sd_card_detect = 15` in a provisioning file. With it, a
  card is unmounted the moment it's taken out and mounted when it's put in; after `sd unmount`,
  taking the card out and putting a card in (the same or another) mounts it, as `sd mount`
  would, and the log names the card: `sd: card put in after sd unmount: mounted <card id>`.

## What SOS keeps on the card

SOS keeps its own data in two trees; everything else on the card is yours
(design: [fs-layout.md](design/fs-layout.md)):

| Path | Holds |
|---|---|
| `/sys/log/` | the log files ([System](system.md)) |
| `/sys/man/` | the manual pages (`man install`) |
| `/sys/tz/zones.bundle` | the time zone bundle (`timectl zone install`) |
| `/sys/tmp/` | `sd test`'s file, `sd-test` |
| `/var/conf/tls/roots.pem` | extra trusted roots ([TLS](tls.md#trusted-root-certificates)) |
| `/var/conf/mail/<name>` | mail accounts |
| `/var/mail/<account>/` | mail (Maildir++); sync state in `/var/mail/_state/<account>/` |
| `/var/lua/lib/`, `/var/lua/autorun.lua` | Lua modules and the script run after boot ([Lua](lua.md)) |
| `/var/inbox/` | files uploaded by any user: nothing installs from here, because any user can write it (`man install --from` and `timectl zone install --from` take their file from `/var/conf` or `/sys`, where only root writes: `tools/man-install.sh root@<host>` and `tools/tz-install.sh root@<host>` upload there) |

Each writer makes the directories it needs, so a card that has never had a log line has no
`/sys/log`.

**Who may change what.** With the file commands (`cp`, `mv`, `rm`, `mkdir`, `tee` and `>`,
`fetch`, `gzip`, `tar`, `edit`), SFTP or a Lua script:
- `/sys` and everything in it: root;
- `/var` itself (renaming or removing it): root;
- `/var/conf` and everything in it: root;
- everything else, `/var/mail`, `/var/lua`, `/var/inbox` and `/var/tmp` included: any shell.

Root is the console and `ssh root@<host>`, in the shell and in SFTP (an SFTP session has the
rights of the user who logged in). A Lua script and a cron task never have root's rights, even
when started by root. Anyone may read all of it. A refused change says `<command>: <path>: not
allowed to change this path (needs root)`. The check reads paths as FatFs does, so case, `\`, `..` and trailing dots
don't get past it (`/SYS.`, `\var\conf`, `/x/../sys`). SOS's own commands still write `/sys`
from any shell, but only from sources the caller can't choose: the logger, and `man install`
and `timectl zone install`, which download from fixed URLs.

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

`tar tf pkg.tar.gz` lists an archive, `tar xf pkg.tar.gz -C /apps` extracts it (into the working
directory without `-C`; the directory must exist). `.tar`, `.tar.gz` and `.tgz` are read alike:
gzip is recognised by its first bytes and decompressed in the same pass. GNU tar, bsdtar and pax
archives work, long names included. The listing goes through pipes (`tar tf x.tgz | grep src/`).
Full rules in `man tar`; design: [docs/design/archives.md](design/archives.md) §6.

- **Names are checked first.** A leading `/` is removed; names with `..`, names FAT can't store,
  a name differing only in case from one already extracted, links, devices and FIFOs are skipped
  with the reason, and the rest is extracted. Protected paths need the console, as for `cp`.
- **Nothing half-written, nothing replaced silently:** each file is written to `<name>.part`
  and renamed at its end; Ctrl-C, a damaged archive or a full card stops with `stopped: <why>`,
  removing only the current `.part`. An existing file is skipped unless `-f` (which here means
  overwrite, not "archive file" as on Unix).
- **Dates are kept:** files and directories get the archive's dates (UTC, like every file
  date on the card). Modes and owners are ignored.
- **Progress and summary:** on a terminal (the console, SSH with a pty) `tar x` and `tar c`
  keep a progress line up to date: files, size, rate, how much of the archive is read and the
  directory being written. It ends with the counts, size, time and rate (`28258 files, 0
  directories, 0 skipped: 305 MB from 49.5 MB in 41:12 (126 KB/s, 11 files/s)`), and one log
  line says the same for `dmesg` later.
- **Memory:** about 21 KB, plus 40 KB for a gzipped archive; one of `tar`, `gunzip`, `zcat`,
  `gzip` and `fetch` runs at a time. On a Pico Plus 2 W, zlib's 32 KB window and the remembered
  paths are in PSRAM while it has room ([design](design/psram.md)).

### Making an archive

`tar cf www.tar -C /apps www` makes an archive of `/apps/www` with names starting `www/`;
`tar czf` makes it gzipped. Paths are relative to `-C` (or the working directory), stored as
given without a leading `/`; directories are taken whole, up to 16 levels deep. The archive is
ustar with pax records for long names (mode 0644 for files, 0755 for directories, owner 0, the
card's UTC dates), so `tar xf` on a computer reads it after an SFTP download.

- **Skipped and said:** the archive itself, files being written (what `ls` shows as `being
  written`, or open for writing elsewhere, e.g. an SFTP upload or `tee`), unreadable files,
  paths that don't exist. A path with `..` is refused.
- **Nothing half-written:** it writes `<archive>.part` and renames it at the end; Ctrl-C, an
  error or a full card deletes the `.part`, and so does an archive with nothing in it. An
  existing archive is replaced only with `-f`.
- **Memory:** about 15 KB, plus 56 KB with `z`.

## Checking the card

FatFs keeps no journal, so a power cut during a write (and the log writer writes all the time)
can leave lost clusters, a file whose size doesn't match its clusters, or clusters two files
share. `sd check` looks for these, as root, on an unmounted card:

```
sd unmount
sd check
```

It refuses while the card is mounted (`the card is mounted: run 'sd unmount' first`) or a file
is open. While it runs, nothing else reaches the card: file commands, SFTP and Lua fail as when
there's no card, an `http` request works only if the TLS roots were already loaded (they stay
in memory once read), the log writer keeps its lines in memory,
and the other `sd` commands say `the card is being checked (sd check)`. It prints one line per
problem and a summary, which also goes to the log (`sd: check: ...`). It reads only;
`sd check fix` (below) repairs. Ctrl-C stops it. When it ends the card is left as `sd unmount` leaves it:
unmounted until `sd mount`, which the last line says (`the card stays unmounted: 'sd mount'
mounts it again`); no other command mounts it meanwhile. The report can't be written to a file on the card: the card is
unmounted, so `sd check > file` is refused before the check starts.
`sd check | more` works, as the pager keeps its lines in memory.

The output looks like this (design: [docs/design/sd-check.md](design/sd-check.md)):

```
checking exFAT, 29.7 GB, 970752 clusters of 32 KB, encrypted (8 passes)
pass 1/8
/sys/log/syslog: 3 clusters for 70000 bytes, chain has 2
pass 2/8
...
lost: clusters 81920-81935 (512 KB)
pass 8/8
fragments: 12 files in more than one piece; 40 files not marked contiguous; the most pieces, 5: /review/big.tar
2 problems; 512 KB lost, 0 cross-linked
```

The lines, path first when there is one:

- **Entries:** a chain that loops, breaks or reaches a free or bad cluster; a size that needs
  more clusters than the chain has; names FatFs refuses or repeats; entry sets (their checksum,
  name hash, counts, lengths) and NoFatChain files that run past the last cluster; directories
  that loop or nest too deep.
- **Clusters:** `lost: clusters <a>-<b> (<size>)`: in use in the allocation bitmap but reached
  by no file. `reached but free: ...`: used by a file but free in the bitmap. `<path>:
  cross-linked with an earlier entry ...`: clusters another file uses too. As a contiguous file
  can share any part of another, a file is named when its last cluster is shared; otherwise one
  line says `<n> clusters used by more than one entry`.
- **The volume:** the backup boot region differing, the boot checksum, `up-case table checksum
  ...`, and `the allocation bitmap's chain isn't contiguous ...` (FatFs won't mount such a
  card).

Lines starting `note:` are not problems: a chain longer than its file (wasted clusters), the
volume flagged dirty or as having had a disk error (left by a PC or camera; `volume flagged
dirty` is added to the summary), and an up-case table that maps characters unlike FatFs. A card
that can't be checked at all ends with `not checked: <why>`: no card, no FAT32 or exFAT volume,
or a boot sector FatFs would refuse. A FAT32 (or FAT12/16) card is refused with the same
sentence as at mount, before any pass.

Repeated names (`<path>: name repeated in the directory`) are found as FatFs compares names,
ignoring case, in every directory, however big. A big directory costs more reads of it: about
one more for 2,000 names, six or seven for 25,000 (a large mail folder). Past 16 more reads
(about 65,000 names, or a damaged directory), or with more than 33 names sharing one hash, the
directory's repeats aren't checked: a note names it, `<dir>: repeated names not checked (the
check stopped after <n> sectors)` or `(more than 33 names share one hash)`, and the summary ends
`; 1 directory not checked for repeated names`, starting `no problems found` when there are no
problems, so it never reads as a bare `no problems`. The `sd-check` health check stays PASS and
says `no problems; repeats not checked in 1 dir: sd check`.

The `fragments:` line, just before the summary, isn't a problem either. A file's clusters are in
one piece when they are consecutive. Pieces cost speed, not data: FatFs reads and writes several
sectors in one card command only within a piece. On exFAT a file written in one go is marked
contiguous, and FatFs then doesn't read the FAT for it; `not marked contiguous` counts the files
it reads through the FAT, in one piece or not. Only files whose chains end properly are counted.

A card has about a million clusters, too many to track at once beside Wi-Fi, TLS and SSH, so
the clusters are checked a window at a time, one pass over the directory tree per window: 16 KB
of memory gives 8 passes on a 32 GB card, and less memory more passes (it needs about 11 KB at
least).

## Repairing the card

`sd check fix` runs the same check, under the same rules (root, unmounted card, nothing
else reaches the card until it ends), then shows what it would repair and asks for `yes`, as
`sd format` does. It repairs only what can't cost data a file still reaches (design:
[§10 of the design note](design/sd-check.md#10-repair)):

- **lost clusters** are freed;
- **chains longer than their file** are cut to the file's size, and the rest freed;
- **clusters a file uses but the allocation bitmap calls free** are marked in use.

It never changes cross-linked files, broken or short chains, damaged entries or names, the boot
sector or the partition table: each needs a choice of whose data wins, which is for a PC and a
backup. With cross-links anywhere it cuts no chain (`trims skipped: cross-linked files, fix those
on a PC first`), and when part of the directory tree couldn't be read (a directory chain that
loops or breaks, one nested too deep, one longer than FatFs reads, 8,388,608 entries, or one
whose chain is longer than its size) it frees and cuts nothing, as what that part holds would
look lost. An empty file that still has clusters is left alone.
The allocation bitmap is what changes: lost clusters' bits are cleared, and clusters a file uses
but the bitmap calls free are marked in use; a chain that breaks on a free or bad FAT entry means
nothing is freed or cut, since the cluster it breaks on would look lost.

```
sd unmount
sd check fix
checking exFAT, 7.5 GB, 246528 clusters of 32 KB, encrypted (2 passes)
pass 1/2
note: /sys/log/syslog: 2 clusters for 40000 bytes, chain has 3
pass 2/2
lost: clusters 9000-9003 (128 KB)
1 problem; 128 KB lost, 0 cross-linked
to repair:
  free 4 lost clusters (128 KB)
  trim 1 chain longer than its file, freeing 1 cluster (32 KB)
Cross-links, broken or short chains and damaged entries are only reported.
Ctrl-C stops the repair: wherever it stops, the card is no worse than before.
Repair the card? Type 'yes': yes
repairing (2 passes)
pass 1/2
pass 2/2
checking again (2 passes)
pass 1/2
pass 2/2
repaired: freed 5 clusters (160 KB), trimmed 1 chain; 2 sectors written
after repair: no problems
```

Anything but `yes` ends it with `not repaired`; a plan with nothing to write ends with
`nothing to repair`. Repair writes one sector at a time, in an order that keeps the card no
worse than before wherever it stops (Ctrl-C, a write error, a power cut): files read the same
bytes, and a check finds what it found before or less, plus at most lost clusters at the end
of a chain being cut, which `sd check fix` frees when run again. A
write error stops it at once: `stopped: write error at sector <n>; the card is no worse than
before (sd check shows what is left)`. A power cut can still leave a half-written sector, which
no order of writes prevents, so check a card again after one. The plan, what was written and
the final summary go to the log as `sd: check fix: ...`.

## Encrypted cards

`sd format` encrypts the card by default, so a card taken out of the device can't be read
without it. Everything written to the card from then on is encrypted, file names included;
FatFs, the file commands, SFTP and Lua work as before. Formatting doesn't erase the card's old
contents, though: files from earlier, unencrypted use stay readable on it until new data
overwrites them, so a card that held private files unencrypted is best replaced by a new one.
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
  `put -p`), and a file's size (cut, or extended with zeros up to 1 MB). FAT keeps no
  access time, owner or Unix permissions: `chmod`, `chown` and access times are accepted and
  ignored. All pass the same write check as any change (below), and the card keeps times in UTC
  to the even second.
- `scp` (OpenSSH 9.0 and later) copies over SFTP and works. `scp -O` doesn't: the old protocol
  needs an exec request, which SOS refuses (see [Remote access](remote-access.md#running-commands-without-logging-in)).
- About 250–300 KB/s up and 170–200 KB/s down (2 MB files, over Wi-Fi that loses a few percent of
  packets). It depends on the network: lost packets and round trips are what it waits for (see
  `config/lwipopts.h` and the SSH window in `config/user_settings.h`). Each request is handled in
  one pass of the main loop: a 32 KB read reply holds the console and other sessions for up to
  ~0.1 s.
- An upload is synced to the card about once a second while it runs, so `ls` shows how far it
  has got and a reset loses at most the last second of it (see above).
- Each session uses up to ~100 KB of heap while transferring. A transfer's open files count as in
  use, like a running `cp` (see above); a client that disconnects mid-transfer releases them.
- SFTP keeps at most 8 files and directories open at once, over all sessions; of those, at most
  4 directories being listed, 2 per session (`src/ssh/sftp_fs.c`). One more is refused with a
  failure.
- Every change to the card, from SFTP or the file commands, passes one check,
  `files_write_allowed()` in `src/files/files.c`. Everything is allowed except changing `/sys`,
  `/var` itself and `/var/conf`, which only root may do (see
  [What SOS keeps on the card](#what-sos-keeps-on-the-card)).
