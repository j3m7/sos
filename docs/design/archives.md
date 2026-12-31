# Download, checksums, gzip, tar and zip: design note

> **Since 2026-12-27 (#1185)** a build with a card has no built-in roots: only the approved file on
> the card is trusted, and a board without one trusts no server. Where this note speaks of built-in
> roots it describes the time before; [tls.md](../tls.md) is current.

> **Since [users.md](users.md) step 5:** "console only" in this note means *root's*: the
> serial console, or an SSH login as root. Only the six things of users.md §8.2 (`setup`,
> `config reset`, `passwd`, `rootsecret forget` and `burn`, `poweroff --halt`) are the serial
> console's alone. Where this note gives a reason that needed the console ("SSH can't
> ..."), read it for an ordinary user's SSH session.

Status (2026-12-16): built and merged, every phase of §9 (#265): checksums (PR #269), `fetch` over
https (#270) and plain http (#272), zlib with `gunzip` and `zcat` (#271), `tar tf`/`tar xf`
(#274), `gzip` (#273), `tar cf`/`tar czf` (#277), and the follow-ups of phase 8, the SHA-256
block (#281) and Lua's `sos.hashfile` (#283). Pipes carry binary data since
[binary-pipes.md](binary-pipes.md) (#320).

Decision (the user's, 2026-11-27): **SOS gets enough file tooling to download a file, verify it
and unpack it on the board, and to make archives:** `fetch`, `sha1sum`/`sha256sum`/`sha512sum`,
`gzip`/`gunzip`/`zcat`, and `tar`. The commands use the Unix names. They were first built for
files on the card only; since #320 pipes carry binary data and the tools read and write them too
(§2 is the reasoning of the time). Compression comes from zlib, added as a submodule.

Further decisions (the user's, 2026-11-27):
- `fetch` supports both `http://` and `https://` (§3.3).
- Pipes stay text as they are. Carrying binary data through them would need a separate error
  stream, back-pressure from filters, and file-writing filters (§2). The tools read and write
  files.
- Compression (`gzip`, `tar c`) is planned too, after unpacking (§9).
- The SHA-256 accelerator is a follow-up, not part of the first checksum PR (§4.3).

This note sets the rules so that the phases (§9) can be built without deciding them again.
Revised after Reviewer's review of #266: §3.1, §5.2, §6, §6.3, §6.5, §7, §10.

Where this note and the code differ in detail, the code and its header comments will be the
reference.

The workflow it is for:

```
fetch https://example.org/pkg-1.2.tar.gz
fetch https://example.org/SHA256SUMS
sha256sum -c SHA256SUMS
tar xf pkg-1.2.tar.gz -C /apps
```

## 1. What exists today

- **HTTPS client** ([src/net/http.c](../../src/net/http.c), `http_msg.c`): one request per
  connection, non-blocking (`http_start()`/`http_poll()`/`http_read()`), pulls the body only as
  fast as the caller reads it. Responses are parsed incrementally (`Content-Length`, chunked, or to
  the close; a body without a length is trusted only with `close_notify`). Only `https://`
  (`http_msg.h`'s URL parser refuses anything else), and no redirects: the caller sees the `3xx`.
  Two requests at once, a third refused; refused below ~64 KB of free heap.
- **`http get`** is a test command. It filters control bytes and prints timings and the
  certificate after the body, so it can't save a file.
- **Hashes:** wolfCrypt has SHA-1, SHA-256, SHA-384, SHA-512 and SHA-3, all plain C (SHA-256's
  table in SRAM: `SOS_WOLFCRYPT_TABLES_IN_RAM`). Lua's `sos.hash` uses them on core 0
  ([src/lua/lua_core1.c](../../src/lua/lua_core1.c)). No hardware hashing is used. The RP2350
  has a SHA-256 accelerator, and the SDK a driver for it (`pico_sha256`), not linked.
- **No compression code** is linked.
- **File commands** ([src/files/files.c](../../src/files/files.c)) run as shell jobs
  (`shell_run_job`, `STEP_US` = 20 ms of work per pass), stop on Ctrl-C, hold open files
  (`files_hold()`/`files_release()`, so the card can't be unmounted or formatted under them),
  check every change with `files_write_allowed()`, and sync files being written once a second
  (`files_sync_if_due()`).
- **FatFs:** long names (`FF_MAX_LFN` 255), exFAT and FAT32 (since exfat-only.md SOS mounts
  exFAT only), `FF_FS_LOCK` 16, and
  `FF_USE_CHMOD 0`: no `f_utime()`, so a file's date can't be set (§6.5; since phase 5 SOS
  builds FatFs with `FF_USE_CHMOD 1`).
- **The heap:** about 345 KB, shared (`heap_free()`). A TLS handshake needs ~64 KB free; an SSH
  session up to ~100 KB while transferring.
- **The shell has no exit status.** A command reports failure by what it prints.

## 2. Why files and not pipes

The shell's pipe passes `(buf, len)` unchanged; only the terminal turns `\n` into `\r\n`. What
keeps it text is the rest of its design ([shell-pipes.md](shell-pipes.md)):

1. **One stream.** A pipe carries everything a command prints, its errors and status included
   (`cat` prints `\ncat: <error>` into its output). There is no stderr, so a binary stream would
   have messages inside it.
2. **Only filters read a pipe.** They are synchronous functions inside the producer's write.
   Commands have no stdin.
3. **No back-pressure.** `pipe_write()` returns nothing; a filter must take every byte at once.
   One compressed block can expand to megabytes and many file writes, far past `STEP_US`.

Fixing those is a design of its own. The card has gigabytes free, so the tools take file names
and keep the intermediate file. The one exception is `zcat`, whose output is text for the
terminal or a pipe (`zcat log.gz | grep x`), and which is a job with output limited by
`shell_write_space()`, like `cat`.

## 3. `fetch`

```
fetch [-f] [-k] <url> [<file>]
```

- Saves the body exactly as received. `<file>` defaults to the last segment of the URL's path,
  percent-decoded and checked like any name (§6.3). No segment, or a name refused: an error that
  asks for `<file>`. A directory as `<file>`: the default name inside it.
- **`.part`, then rename.** The body goes to `<file>.part`; only a complete, checked body is
  renamed to `<file>`. An existing `<file>` is not replaced without `-f`. A failure or Ctrl-C
  deletes the `.part`. So a cut download never looks finished.
- **Complete means:** the length in `Content-Length` arrived, or the last chunk, or, with neither,
  `close_notify` on https. On http with neither, the end can't be told from a cut (§3.3): the
  file is kept, and the summary says `size not known: check its hash`.
- **Status:** only `2xx` is saved. Anything else prints the status line and up to 256 bytes of
  the body, filtered as `http get` does, and saves nothing.
- **Progress:** one line, redrawn at most twice a second: bytes, percent of `Content-Length` when
  known, rate. Over SSH and piped it prints only the summary.
- **Summary:** size, time, rate, and **the SHA-256 of what was written**, hashed as it is written
  (`sha256: <hex>`). Comparing it with a published hash needs no second pass over the file.
- Runs as a job; writes through `files_write_allowed()`, holds the file, syncs it once a second.
- Heap: the request (~6 KB, plus TLS on https) and a 4 KB write buffer.

### 3.1 Redirects

Followed in `http.c`, so `sos.http` can have them too (opt-in there, §8):
- `301`, `302`, `303`, `307`, `308` with a `Location`. At most 5. A relative `Location` is
  resolved against the request URL.
- **No downgrade:** https to http is refused unless `-k` was given. http to https is allowed.
- Each hop is a new connection with a fresh certificate check. Each hop's URL is printed
  (`-> <url>`), so where the file came from is on screen.
- `fetch` sends only `GET`; `303` changes nothing for it.
- A `Location` longer than the URL parser's limit, or holding `user:password@`, is refused.

### 3.2 TLS roots

There are 2 built-in roots. Many download hosts chain to others (GitHub's release assets do), and
the request fails at the handshake. The failure message names the issuer it couldn't check and
points at `tls roots approve`; the man page says so.

### 3.3 Plain http

- `http_msg.c`'s URL parser learns `http://` (default port 80). `http.c` gets a transport below it,
  TLS or plain TCP (lwIP raw TCP, the same callbacks `tls/` uses underneath). Everything above
  (framing, limits, timeouts, pull-not-push) is shared.
- Without TLS, nothing protects the bytes or the end of the body. `fetch` prints
  `http: not encrypted; check its hash` before the progress line. `-k` is needed only for an
  https-to-http redirect; plain http needs nothing extra.
- A body without a length can only end at the TCP close (§3), which an attacker or a dropped link
  can also produce.
- `http get|head|post` and `sos.http` stay https-only: plain http is for `fetch`, where the hash
  is the check.
- The connection limit (two at once) counts plain connections too.

## 4. Checksums

```
sha256sum <file>...          (and sha1sum, sha512sum)
sha256sum -c <list>
```

### 4.1 Printing

- GNU format, one line per file: `<hex>  <name>`, the name as given. `sha256sum f > f.sha256`
  makes a list `-c` reads.
- A name with a newline or `\` is printed GNU's way: a leading `\` and the name escaped (`\n`,
  `\\`, and `\r` for a carriage return). Other control characters are written as they are, so
  the list names the file; the terminal's own filter keeps them off the screen
  ([terminal-sink.md](terminal-sink.md)). Messages and `-c` results show them as `?`.
- An unreadable file: `sha256sum: <name>: <error>`, and the rest continue.
- `sha1sum` exists for old published lists. Its man page says SHA-1 is broken for collisions and
  not to rely on it for files from others.

### 4.2 Checking (`-c`)

- Reads the list a line at a time (lines up to 4 KB; longer: `line <n>: too long`). Accepts:
  - GNU: `<hex>  <name>` (text mode) and `<hex> *<name>` (binary mode; the same on SOS), and the
    leading `\` escape form;
  - BSD: `SHA256 (<name>) = <hex>`. The algorithm in the line must match the command.
  Hex is case-insensitive and must be the algorithm's length. Blank lines and lines starting with
  `#` are skipped. Other lines: counted as `improperly formatted`, as GNU does.
- Names are relative to the **list's directory**, not the working directory, so
  `sha256sum -c /apps/SHA256SUMS` works from anywhere. A name that is absolute or holds `..` is
  refused (`<name>: unsafe path`): a list from a server can't make the board read outside its
  directory.
- One line per file: `<name>: OK`, `<name>: FAILED`, `<name>: missing`, `<name>: <error>`.
- Last line: `<n> OK` and, when any, `, <n> FAILED, <n> missing, <n> unreadable, <n> unsafe,
  <n> improperly formatted` (`unreadable`: a file there but not read, `<name>: <error>`;
  `unsafe`: names refused). That line is the result, and the command fails (`sh` stops there)
  wherever coreutils exits 1: a file FAILED, missing, unreadable or unsafe, no file verified, or a
  list not read to its end; `<cmd> <file>` with a file it can't read fails too. A list
  with no usable line says `no checksums found`; one whose files were all skipped by
  `--ignore-missing` says `no file was verified`. Ctrl-C prints `stopped` instead of the counts.
- `--ignore-missing` (GNU's name): files not on the card are skipped and not counted. Useful for
  a `SHA256SUMS` listing every platform's file.

### 4.3 Speed and the accelerator

- Reads 4 KB per step, hashes it, yields after `STEP_US`. One file at a time.
- Measured on dev-1 (2026-11-28, #269, debug build, a 10 MB file on an XTS-AES encrypted exFAT
  card at 25 MHz SPI, over SSH):

  | Algorithm | Time | Rate | Hashing alone (rate minus the ~1.0 MB/s encrypted read) |
  |---|---|---|---|
  | SHA-1 | 18.2 s | 0.58 MB/s | ~1.4 MB/s |
  | SHA-256 | 23.0 s | 0.46 MB/s | ~0.85 MB/s |
  | SHA-512 | 28.4 s | 0.37 MB/s | ~0.6 MB/s |

  `cp` of the same file ran at 285 KB/s. The read rate is the figure in docs/files.md (about
  1.0 MB/s read on an encrypted card); `sd test` (console only) wasn't run. Hashing is more than
  half the time for every algorithm, so the accelerator is worth doing.
- **Follow-up (the user's call):** the RP2350's SHA-256 block through the SDK's `pico_sha256`,
  with a lock: `sha256sum` and `fetch` take the block when it's free and use wolfCrypt when it
  isn't (TLS and SSH keep wolfCrypt). wolfSSL's Thumb-2 SHA-256/512 assembly is the alternative
  that also speeds up SHA-512; the measurement decides which, or neither.
- **Done (phase 8):** `files/sha256hw.c` wraps `pico_sha256`. The lock is the SDK's: the
  bootrom's SHA-256 boot lock, a hardware lock that both cores and the bootrom respect, tried
  without waiting. `sha256sum` takes the block when it opens a file and releases it when the
  file is closed (finished, read error, Ctrl-C, session end); `fetch` takes it when the body
  starts and releases it in `finish()`, which every end goes through. A second shell meanwhile
  hashes with wolfCrypt, with the same result. Fed by the CPU a word at a time, not DMA: each
  4 KB chunk is waited for anyway, and DMA would claim a channel. The first use hashes two
  FIPS 180-2 vectors on the block; a wrong answer is logged once and the block is never used
  again. SHA-1, SHA-512, Lua's `sos.hash` (rarely large data, and a script could keep the block
  taken), TLS and SSH stay on wolfCrypt.
  Speed with the block, measured on dev-1 (2026-11-28, #281, same card and file): `sha256sum`
  14.6 s (0.72 MB/s) against 23.0 s in wolfCrypt, 1.6 times as fast; what is left is mostly the
  encrypted card's read. SHA-1 (17.5 s) and SHA-512 (25.5 s) are unchanged. Two shells hashing at
  once: both correct, one on the block (22.8 s) and one on wolfCrypt (31 s), sharing the card.
  After Ctrl-C, a dropped SSH session and a reboot, the next `sha256sum` was fast again (block
  released); the self-check logged nothing.

## 5. gzip, gunzip, zcat

```
gunzip [-k] [-f] <file>...
zcat <file>
gzip [-k] [-f] [-1..-9] <file>...
```

### 5.1 zlib

- Submodule `lib/zlib`, at the current release tag. License: zlib. Recorded in THIRD_PARTY.md.
- Built like the other libraries: `SYSTEM` includes, no SOS warnings (`cmake/warnings.cmake`
  applies to SOS's code only). Only the files needed: inflate, deflate, crc32, adler32, trees,
  zutil (no gz* file I/O: SOS does its own through FatFs). `Z_SOLO` and our own `zalloc`/`zfree`
  on a new heap tag, `HEAP_ZLIB`, so `mem` shows it.
- Built for the host tests too, so the code under test is the code on the board.

### 5.2 gunzip

- `<name>.gz` and `<name>.tgz` give `<name>` and `<name>.tar`. Other names: refused (`unknown
  suffix`) as GNU does.
- `inflateInit2(windowBits 15 + 16)`: gzip only, the full 32 KB window (a file compressed with a
  smaller window is read the same way).
- Concatenated members (`cat a.gz b.gz > c.gz`) are decompressed one after the other. Zero bytes
  after the last member are ignored with one line, `ignoring trailing zeros`, as GNU does:
  block-padded files (written through `dd` or tape-style tools) are real, and deleting the output
  for padding would look like a broken download. Any other bytes after the last member that
  aren't another member are an error.
- Each member's CRC-32 and size (mod 2^32) are checked by zlib. A mismatch deletes the output.
- Output to `<name>.part`, renamed when the input ended cleanly. An existing `<name>` is not
  replaced without `-f`. The input is deleted after success unless `-k` (Unix behaviour).
- The gzip header's file name and date are ignored: the output name comes from the input name.
- The output gets the input's mode under the mask, and root's the input's owner and group, also
  over an existing file ([permissions.md](permissions.md) §5). `gzip` does the same.
- Per step: inflate until 4 KB of output or the input buffer (4 KB) is used, repeat until
  `STEP_US`. To a file the output is written when its 4 KB buffer is full, and what is left at the
  input's end, so every write but the last is a whole 4 KB (a write that doesn't begin at a
  block's edge costs the card more); `zcat`, `-c` and a pipe get it as it comes. A small input can
  produce huge output (a "zip bomb"); a step's bounded output and the card's free space are the
  only limits. A full card stops with `card full` and deletes the `.part`.
- Heap: zlib's inflate state (~7 KB) + the 32 KB window + 2 × 4 KB buffers ≈ 47 KB. Refused when
  `heap_free()` minus that is below 64 KB, so time sync and an `http` request still fit.
- **One at a time:** `gunzip`, `zcat`, `gzip`, `tar` and `fetch` count each other across all
  shells. Two at once would need ~110 KB, so while one runs another is refused (`busy: <command>
  is running in another shell`), as `http.c` refuses a third request.

### 5.3 zcat

- The same decoder, output through `shell_write()` like `cat`, limited by `shell_write_space()`.
- The file isn't changed. No `.part`, no `-k`.

### 5.4 gzip

- `<name>` gives `<name>.gz`. Refused: a name already ending in `.gz` or `.tgz`, a directory.
- **Memory decides the settings.** zlib's deflate needs `(1 << (windowBits + 2)) +
  (1 << (memLevel + 9))` plus ~6 KB. The defaults (15, 8) need ~262 KB, most of the heap. SOS uses
  `windowBits 12` (4 KB window) and `memLevel 6`: ~54 KB (55 160 bytes measured under
  `HEAP_ZLIB` on the host, 64-bit; `GZW_HEAP` is 56 KB), plus 2 × 4 KB buffers. The output is
  standard gzip any gunzip reads. Files come out larger than with GNU gzip's defaults: a little
  on a log of short varied lines, 15 to 20 % on prose and source, where repeats are often more
  than 4 KB apart. Measured on the host with this zlib and these settings (`gzip -n -N` for GNU
  gzip 1.15):

  | Input | Size | Level | SOS | GNU gzip | Larger by |
  |---|---:|---:|---:|---:|---:|
  | log (generated: 60 000 lines of Wi-Fi, SSH, time, fetch messages) | 4 463 446 | 1 | 1 104 135 | 1 061 964 | 4.0 % |
  | | | 6 | 911 365 | 873 913 | 4.3 % |
  | | | 9 | 903 677 | 845 250 | 6.9 % |
  | text (all `docs/**/*.md` concatenated) | 483 362 | 1 | 225 875 | 208 799 | 8.2 % |
  | | | 6 | 207 094 | 177 651 | 16.6 % |
  | | | 9 | 207 076 | 177 177 | 16.9 % |
  | source tree (`git archive` of `src/` as .tar) | 2 385 920 | 1 | 846 710 | 758 771 | 11.6 % |
  | | | 6 | 752 826 | 623 273 | 20.8 % |
  | | | 9 | 750 326 | 617 915 | 21.4 % |

  The window, not memLevel, is what costs: at level 6, memLevel 8 gains under 1 %, while each
  doubling of the window gains ~5 % on text and source and costs its own heap (windowBits 13:
  ~70 KB, text +10 %, source +12 %; 14: ~102 KB, +5 % and +6 %; 15 with memLevel 6: ~166 KB,
  +0.4 % and +0.4 %). Level 9 buys almost nothing over 6 with a 4 KB window.
- `-1` to `-9`: zlib's levels, default 6. The level changes speed, not memory.
- Output to `<name>.gz.part`, renamed at the end; the input deleted unless `-k`. The gzip header
  holds no name and date 0 (`gzip -n`), since FatFs dates are local and coarse.
- Heap check as `gunzip`, with ~62 KB.
- Speed, measured on dev-1 (2026-11-28, #273, debug build, XTS-AES encrypted exFAT card, read
  and write included; GNU gzip's sizes for the same 10 MB text file in brackets):

  | Input | Level | Output | Time | Rate |
  |---|---|---|---|---|
  | 10 MB text (docs and C) | 1 | 3,818,889 (3,500,222) | 42.0 s | 244 KB/s |
  | 10 MB text | 6 | 3,374,462 (2,882,389) | 45.4 s | 225 KB/s |
  | 10 MB text | 9 | 3,365,406 (2,860,403) | 48.7 s | 210 KB/s |
  | 1 MB random | 6 | 1,049,914 | 6.9 s | 148 KB/s |

  zlib held 55,004 bytes of heap while it ran. The level barely changes the time: the encrypted
  card's read and write take most of it. Each step yields after `STEP_US`, so the shell stays
  responsive; another shell's `mem` and `gunzip` (busy) answered at once during a run.

## 6. tar

```
tar tf <archive>
tar xf <archive> [-C <dir>] [-k]
tar cf <archive> [-C <dir>] <path>...
tar czf <archive> [-C <dir>] <path>...
```

- Options are one word as Unix tar writes them (`tf`, `xf`, `xzf`, `cf`, `czf`; also with a
  leading `-`, and `v` accepted). `x` takes `-k`, also as a letter of the mode word (§6.4). `-f`
  after the archive means overwrite for `c`; on Unix it names the archive, but here the archive
  is always the word after the mode, so there is no clash. `x` takes it too and it changes
  nothing.
- Reading recognises gzip by its magic bytes (`1f 8b`), so `xf` and `tf` take `.tar`, `.tar.gz`
  and `.tgz` alike, in one pass, with no temporary `.tar`. `z` is accepted and not needed.
- `c` writes plain tar; `cz` writes gzip (§5.4 settings).

### 6.1 The format read

- **ustar** (POSIX 1988) and **GNU** (`ustar  \0`) headers; the old v7 format (no magic) too, by
  its checksum.
- The header checksum is checked (unsigned sum; signed accepted as GNU does). A mismatch stops:
  `bad header at <offset>`.
- Sizes: octal, and GNU base-256 for large sizes. Over 4 GB minus 1 on FAT32: refused
  (`<name>: too large for FAT32`); exFAT takes it. (Since exfat-only.md, SOS mounts exFAT only
  and the refusal is gone.)
- **Long names:** GNU `L` (and `K`, link names, read to skip the link) and pax `x` headers:
  `path`, `size`, `linkpath` used, other keys ignored. pax `g` (global) headers: `path` and `size`
  ignored there as GNU does, others ignored. The ustar `prefix` field is joined to the name.
- Two zero blocks end the archive. End of file without them: `archive ends early` (what was
  extracted stays, §6.4). Data after them is ignored; in a gzipped archive it is still
  decompressed to the gzip trailer, whose CRC-32 and size are checked (§5), so damage inflate
  can't see in the data stops with `CRC error` (#557; before, the trailer went unread once the
  end marker was found).
- The parser is pure C over 512-byte blocks fed in any split (`tar_parse.c`), host-tested and
  fuzzed. It allocates nothing; long names and pax records go into a fixed buffer of
  766 bytes (`TAR_NAME_MAX`, sized from FatFs's longest name as UTF-8 and kept: it holds a whole
  path or link target, not one name): longer is refused, not truncated. A pax record set larger
  than 4 KB is refused.

### 6.2 Entry types

| Type | Read | Created |
|---|---|---|
| `0`, `\0`, `7` (file) | extracted | yes |
| `5` (directory) | created | yes |
| `1` (hard link), `2` (symlink) | skipped: `<name>: link skipped (SOS makes no links)` | no |
| `3`, `4`, `6` (devices, FIFO) | skipped: `<name>: <type> skipped` | no |
| `L`, `K`, `x`, `g` | used as §6.1 | `x` for long names |
| anything else | skipped with its type letter | no |
| pax `GNU.sparse.*` (a file with holes, bsdtar's default for one) | refused: `<name>: sparse file (not supported)`, under `GNU.sparse.name` when given | no |

A link is never written as a file holding the target's name, and never followed.

### 6.3 Names and paths (safety)

The archive comes from elsewhere; these rules hold for `x` and are checked before anything is
created. A refused entry is skipped (its data read past), printed, and counted; extraction
continues.

**The line's result** (`tar x` and `unzip`): the command fails at its end when an entry that was
to be extracted isn't: a refused name, a sparse file or other type, something in its way, a
call the card or the file layer refused, bad data. These are skips that leave it a success:
an existing file without the force flag, links, devices, FIFOs, sockets, a volume label (`V`),
and the archive itself.

- **Leading `/`** is removed, as GNU does, and said once (`removing leading /`). The name is then
  relative to the target directory (`-C`, or the working directory).
- **`-C <dir>` must already exist**; it isn't created (`<dir>: no such directory`).
- **Every name source follows these rules:** a pax `path` and a GNU `L` name are checked exactly
  as a header name is. They are the longest names, and the likeliest place for a trick.
- **`..` anywhere** in the name: refused (`<name>: unsafe path`). Also `.` components are
  dropped and empty components (`a//b`) joined.
- **At most 32 directories** in the whole path, the target's included: a deeper entry is refused
  (`<name>: more than 32 directories deep`), and the command fails at its end. So a tree walk
  (`rm -r`, `du`) started at the first directory of an entry's path reaches all of it: the walk
  enters its start and 127 directories below (`WALK_LEVELS`; extract.c holds the two together).
- **Never outside the target:** after joining, the path must stay under the target directory.
  With no links on FAT and `..` refused, that holds by construction; the check is still made
  (`path_resolve()` and a prefix compare).
- *Since ext4 phase 4, step 7 (PR #1409):* names are their bytes. The two rules below were
  FAT's: a component is refused only when it is too long (`:`, control characters and invalid
  UTF-8 are a name's bytes since #1426, as on Linux), and the case rule is gone (an entry that
  differs only in case is another file). The 64-bit hashes still let a file this run made be
  replaced without `-f`. Since step 9, a component is too long over 255 bytes, not 255 UTF-16
  units.
- **FAT names:** components with `"*:<>?\|`, control characters, or ending in a space or `.` are
  refused (`<name>: not a valid FAT name`). Too long (over 255 UTF-16 units per component, or
  over the path limit): refused (`<name>: name too long`). The path limit is SOS's `PATH_LEN`,
  256 bytes with the NUL: the joined path, `-C` directory included, is at most 255 bytes of
  UTF-8, shorter than the 765 bytes a FatFs name can take. `tar cf` stores nothing longer
  (§6.7).
- **Case:** FAT is case-insensitive. A second entry differing only in case from one written in
  this run: refused (`<name>: same name as <other> on FAT`), not written over it. Entries named
  the same exactly (a tar can hold a file twice): the later one wins, as Unix tar. (Phase 5: the
  run keeps a 64-bit hash of each path it created, 8 bytes each, up to 4096 of them (32 KB; on the
  Plus 2 W 16,384, 128 KB of PSRAM, #1171), in
  sorted 4 KB blocks of 512 taken as needed, each only while HEAP_KEEP stays free, fewer on a
  busy heap (#687: a doubling realloc left holes and pushed the heap's top up; the cap keeps the
  heap for TLS and mail during a long run); when
  an entry's path exists, the name FatFs stored for it, read with a stat per component, is looked
  up there, so FatFs's own case folding decides, non-ASCII letters included. Past the limit, or
  short of heap, `unzip` says so once and existing files are then only replaced with `-o`. Only the
  entry's own path is checked: `a/x` then `A/y` puts `y` in `a/`.)
- *Since #1427:* the joined path, target directory included, is at most 511 bytes
  (`EXTRACT_PATH_LEN`, the file layer's longest), not 255; a longer one is refused (`<name>:
  name too long`). The archive and the target are typed paths and stay at 255
  (`EXTRACT_TYPED_LEN`). The job holds the entry's path, a scratch path and the temporary's;
  none is on the stack. `tar cf` stores up to 510 bytes (§6.7).
- **Protected paths:** the file layer checks every create against the owners and modes, as whoever
  extracts ([permissions.md](permissions.md)), so `tar` can't do what `cp` couldn't.
- **The archive itself** is never written over (same path as an entry: refused).

### 6.4 Writing files

- Each file is written to `<name>.part` and renamed at its end, so an interrupted extraction
  leaves no half file under a real name. The `.part` is made private, and its close gives it
  the archive's date and mode together (`fs_close_as()`, permissions.md §5): both go to the
  open file, in the close's one write of it, so neither asks the card for a name. The end of a
  file is then one change to the card a pass (`extract_stage_t`): the close, its name. A close
  that fails, or a mode the file layer refuses, skips the entry and says why, as a rename that
  fails does. A stop or a failure in between deletes the `.part`,
  unless the card was changed (the name is another card's then) or the delete fails, which is said.
  A new file's rename goes by the `.part`'s name with no look at it first: while the `.part` is open to
  write, the file layer refuses to remove it, rename it, replace onto it or open it to empty
  or write it, for every credential (`FS_BUSY`), and when it is closed it has its mode. The
  mode is given to the file this run wrote; from its close on that file has its mode.
- **Replacing:** the new file takes the old one's place by one rename, after a look that
  the `.part` is still the file written (`FS_RENAME_REPLACE`), so the name
  has one or the other whenever the power goes, as for the other commands (`files_install_part()`,
  which keeps the `.part` when the old file can't be replaced; `tar x` deletes it and skips the
  entry).
- **A deep file's temporary is in the target directory (#1427).** `partname.h` gives a
  temporary only where its whole path fits 253 bytes, so that a typed `rm` removes a leftover.
  A file for which `part_name()` has none (its directory's path leaves no room for one character
  of its name before `.part`: at about 247 bytes, a few less for a name that starts with a
  character of several bytes, and a name like `x.part` whose cut form would be itself) is
  written to `<target>/<cmd>-<8 hex digits>.part` (`far_open()`; the digits from
  `get_rand_64()`, drawn for each file) and renamed from there to its place: the same card, so
  the same rename with the same replace rule, the same date set at the close, and the same
  delete after a stop or a failure. Two things differ. It stays private (0600) for as long as
  it is in the target directory: its close gives it no mode, and the file gets the
  archive's mode under its own name in the pass of the rename, so a stop, a failure or a power
  cut between the two leaves a private file in place. And its identity (`fs_id_t`) is taken at
  the create; the rename, and any delete, is made only while the file under the name still has
  it, asked in the same pass (nothing else calls the layer between two calls of one pass: core 0
  alone calls it, a job step at a time). A name that has another file by then, or none, is left
  as it is and the entry skipped (`<name>: <path> is no longer the file written for it:
  skipped`). That pass asks the card seven names where the others ask four at most, three of
  them the temporary's own. One at a time, as there is one open file. The checks are
  made before anything is created: the target's path must leave room for that name (at most 235
  bytes for `tar`, 233 for `unzip`; else `<name>: path too long: no room for its temporary
  (extract into a directory with a shorter path)`), and the create is the layer's test of the
  target directory (`<name>: can't make its temporary <path>: permission denied`). The entry
  is skipped and extraction goes on. Messages name this temporary by its whole path. No run
  looks for leftovers: one from a power cut stays until removed (`rm
  <target>/tar-<digits>.part`; with a target that needs quotes the line can be two bytes too
  long to type, and Lua's `os.remove()` takes it), and is in no later file's way, which draws
  other digits; the same digits would be `exists (move or remove it)`, as for any `.part`.
- **What is there already is replaced, as GNU tar does** (`unzip` keeps it without `-o`). A
  file is replaced; an empty directory gives way to a file of its name, one with something in it
  stays; a file gives way to a directory entry of its name, and one where only a path needs a
  directory stays. An existing directory is fine (merged, its mode only narrowed). A file that is
  open may stay (`in use by another command`); so does an empty directory that `rm` would refuse
  as a working directory. With `-k` what is there stays as it is, this run's own files too. A
  file kept from a file entry fails the command; one kept from a directory entry doesn't, and an
  existing directory keeps its mode, as GNU tar.
- Directories are created as needed, also those implied by a file's path. The last parent
  found whole is remembered so that the next file in it asks nothing: since #1427 by its
  path's length and its 64-bit hash under the run's key (`siphash24`, the key of the hashes of
  created paths), not its text. Two different directories of one length with one hash (2^-64
  for a pair) would make the second be taken as there: nothing is made for it, the file's
  temporary or rename fails with `no such directory`, and the entry is skipped and
  said, as when someone removed the directory meanwhile (which is how a host test gets
  there). Nothing is written elsewhere, and no temporary is left.
- Ctrl-C, a read error or a bad header stops; the current `.part` is deleted, files already
  extracted stay (directories still to date: §6.5, "A stop and the pool"). The summary counts them, with the size written, the time and the rate (#679):
  `<n> files, <n> directories, <n> skipped: <size> [from <archive size>] in <time> (<n> KB/s,
  <n> files/s)`, then `stopped: <why>` when it stopped. On a terminal (not into a pipe, not
  with `v`, not while detached) a progress line is redrawn at most twice a second, with the
  archive's read position as a percentage (shell/progline.h, shared with `fetch`); one log line
  (user facility, info) records the end.
- Holds files and syncs the open one once a second, like `cp`.
- Heap: 512-byte block buffer, 4 KB write buffer, the name buffer; plus §5.2's ~40 KB when
  gzipped. Same heap rule.
- A file's data is written in whole 4 KB pieces from its start (a write that doesn't begin at
  a block's edge costs the card more; a file's data begins 512 bytes behind its header, so
  read as it lies in the archive it never did). The parser's bytes are in a 4 KB window: the
  decoder's output buffer for a gzipped archive, else the read buffer. While a file is open
  the window is filled before the parser sees it, and what it holds of a file when its data
  begins is moved to its start first (not when all of the file is there). From a pipe too:
  the window waits for more input, and the input's end gives the parser what is left. With no
  file open (a listing, between files) the parser gets the bytes as they come. A plain
  archive is then read in pieces that begin where a file's data does, not at the archive's
  4 KB edges (one read of the card each all the same: ext4.md §19.6).

### 6.5 Dates and modes

- The SD library's `ffconf.h` has `FF_USE_CHMOD` 0, so no `f_utime()`: extracted files would
  get the time of extraction. The design wants archive dates. `ff.h` includes `"ffconf.h"` with quotes, and the library's
  copy is in `src/include`, not beside `ff.c`, so the include order decides which one is found.
  Phase 5 tries first: a SOS directory holding its own `ffconf.h` (a copy with `FF_USE_CHMOD 1`),
  placed before `${SDCARD_ROOT}/src/include`, which overrides it without patching the submodule.
  The check is that FatFs's own objects see the same header: one definition, or `FIL`'s layout
  would differ between them and SOS. If that can't be made to hold, dates stay the extraction
  time and this note says so.
- **Outcome (phase 5): it holds, and dates are kept.** `config/fatfs/ffconf.h` is first on the
  no-OS-FatFS target's include path. Rather than a copy it is a wrapper: `#include_next
  "ffconf.h"` takes the library's file, then `FF_USE_CHMOD` is redefined to 1, so the library's
  other settings follow its updates. The library's sources are `INTERFACE` sources compiled in
  the `sos` target with the same path, so there is one configuration: in
  `build/compile_commands.json` all 523 compile commands that have the library's include
  directory have `config/fatfs` before it, and the dependency output (`-M`) of `ff.c` and of
  SOS's `files.c` both list `config/fatfs/ffconf.h` then the library's. `f_utime` links (164 bytes
  of flash; `f_chmod`, unused, is dropped by the linker). Most host tests use their own `ff.h`
  stub; the host-compiled FatFs (`fatfs_host` in `tests/CMakeLists.txt`) has `config/fatfs`
  first as the firmware does, and `test_tar_fatfs` checked there that `tar xf` dates files and
  directories through the real `f_utime()` on exFAT (#557; on FAT32 too until exfat-only.md),
  until ext4's phase 4 moved those checks to `test_tar` and its ext4 twin.
- **Since the copy in the tree (sd-vendor.md, #1187):** the setting is made in FatFs's own
  `ffconf.h`, in `lib/fatfs/source` beside `ff.h`, and `config/fatfs` with its wrapper is gone.
  There is still one configuration, found the same way by FatFs and SOS.
- **Since #681 a file is dated as its `.part` closes, not with `f_utime()`**, which looked the
  name up again: a full scan of the directory, FatFs having no index. FatFs writes a file's
  directory entry, with the date from `get_fattime()`, when it closes it; `src/fs/fat/fattime.c`
  wraps `get_fattime()` (`-Wl,--wrap`) so that tar can pin the entry's date around that one
  `f_close()`. A write of nothing first marks the file changed, so that the close writes the
  entry even right after a periodic sync. Directories still get theirs through `f_utime()`.
- The header's mtime is UTC and SOS keeps file dates in UTC (`get_fattime()` reads the UTC
  clock; `ls` shows them as UTC), so the date is stored as it is, rounded down to FAT's 2 s.
  Dates FAT can't hold (before 1980, after 2107) leave the extraction time. They are checked on
  the seconds before the calendar conversion, whose `int` year would wrap a GNU base-256 mtime
  in the billions of years back into FAT's range (#557). Directories made from
  a directory entry get its date; directories made because a file's path needed them get the
  extraction time.
- A date field that can't be read (not a number, or a base-256 one over 2^63) doesn't refuse
  the entry: the parser marks it as having no date (`tar_entry_t.dated`), `xf` leaves it the
  extraction time (the file closed plainly, a directory not dated) and says once an archive
  `tar: an entry's date can't be read: such entries get the time of extraction`, and `tf` shows
  `(date unreadable)` in the date's place (#1330). A directory given twice, dated and then
  not, keeps the extraction time too (the later entry decides, as with dates), unless it is
  one the pool below had no room for: that one was dated as it was made and keeps that date. Before,
  the parser's 0 was used, which FAT can't hold but ext4 shows as 1970. A field that reads as 0
  is the date 0, as an archive made with `tar --mtime=@0` has: kept where the card holds it.
- Modes, owners and groups are ignored. The FAT read-only attribute isn't set from the mode.
- *Since #1427:* the directories to date after the last entry are kept in a pool of 4,352 bytes
  in the job (`EXTRACT_DATES_POOL`, the size sixteen records with a whole path had): for each
  its date, mode, length and identity (20 bytes) and its path below the target, one after the
  other. That is 87 directories with paths of 30 bytes, 16 with 252, 15 with 260, 8 with the
  longest. A directory that
  doesn't fit in what is left is dated as it is made, and the log says so once (`<cmd>: more
  directories than it keeps dates for: the rest may not keep the archive's dates or modes`); a
  shorter one after it may still fit.
  At the end each path is put together again from the target and the pool.
- *A stop and the pool (#1748).* A stopped job is not stepped again, so its end is one pass of
  the main loop, and every call to the card in it makes that pass longer (4.0 s were measured
  with about 25 directories waiting, 11 deep). The pass therefore does for the waiting
  directories what it could do when the list held 16: the first `EXTRACT_STOP_DIRS` (16) of
  them, in the archive's order, get their date and mode, three calls each (a look at the
  directory, its date, its mode: "The same directory" below; 48 calls where the list's sixteen
  took 32)
  (`stop_dirs()`). The others keep the time of extraction, and the mode they were made with
  wherever that has no bit the entry's mode lacks. One its own entry made is private (0700):
  it stays so unless the entry's mode lacks one of the owner's three (0500, 0000). One made on
  the way to an entry in it (`make_parents()`), whose own entry came later, is made as any
  directory, 0755 (`FS_MODE_DIR`); its record says so (`DIR_OPEN`), and it stays 0755 only when
  the entry's mode has all of that. Where the entry's mode lacks a bit, the directory gets the
  entry's mode, in two calls (the look, the mode) and without the date. So no directory in the
  pool is left with a
  bit that its entry's mode doesn't have, where the call succeeds (one there was no room for
  keeps the owner's three, below). The order is the pool's, which is the
  archive's, as the old list had it: an archive with up to 16
  directories waiting ends as it always did, and the rule above holds
  whichever sixteen are finished. The log has one line when any were left (`<cmd>: stopped: <n>
  directories keep the time of extraction; they stay as they were made, or have the archive's
  mode where it is narrower`); the terminal has the summary and `stopped: <why>`. That is so too for a
  stop while the directories are being dated after the last entry, when more than 16 still
  wait; with 16 or fewer the stop finishes them and the run ends as a clean one. The entry
  under way costs that pass a fixed few calls more: its temporary deleted, or its directory
  finished. A later run doesn't repair such a directory (one that is there is only narrowed):
  `chmod`, or remove it and extract again. The cost that remains: two calls for each directory
  past the 16 whose mode is set, so an archive of many directories with owner-narrowed modes,
  or of many made on the way whose entries allow less than 0755, still makes two for each.
- *A directory made on the way and its entry's mode (#1748).* The mark in the record also
  decides at a clean end: a mode the directory was made with is not set again (`kept_load()`),
  and that is 0755 for one made on the way and 0700 for the others, so an entry of 0700 for
  one made on the way is set. With no room in the pool, a directory that was there
  when its entry came (made on the way, or by an earlier entry of its own that found no room
  either) gets the entry's bits with the owner's three at once, always: 0700 for an entry of
  0500 or 0700, since entries may still come into it. One its entry makes
  then stays private.
- *The same directory.* A directory gets its date and mode by its path, some time after it was
  made, so the run keeps which directory it made: the record has the directory's identity
  (`fs_id_t`, the inode's number and generation, 8 of the 20 bytes). For a directory its own
  entry makes, the identity is asked for in the pass that makes it, right after the `fs_mkdir`
  (one `fs_stat()` more for each such directory; a directory whose identity the card doesn't
  give is skipped, saying why, and stays as it was made). A later entry for a directory
  leaves the record's identity as it is, unless that entry has just made the directory again.
  A directory the run made that has no record is remembered by its path together with its
  identity (next item), so a record made for it later has the identity of the directory made.
  Before the date and the mode are set, the directory is looked at (`dir_still()`, one
  `fs_stat()`): it must be a directory and have that identity. The look and the two sets are
  in one pass of the main loop, and nothing else calls the file layer between two calls of one
  pass (`fs.c`: core 0 alone calls it, a job step at a time), so what was looked at is what is
  changed. Anything else under the name by then, another directory, a file, or nothing, is
  left as it is; the log says so once a run (`<cmd>: a directory is no longer the one this run
  made: its date and mode are left as they are`), the run goes on and is not a failed one, and
  the counts are unchanged (the entry was extracted). The line is written when the look found
  another directory, something that is no directory, or nothing (the name gone, or a
  directory on the way to it gone or no directory). It is not written when the look itself is
  refused or the card fails it: the directory is left as it is then too, quietly, as its date
  and mode were refused or failed before. That is the case of a user's archive whose entries
  close a directory to its owner (0000, 0600) for the directories in it: the outer one has
  its mode by the time the inner one's turn comes. So at a clean end a directory costs three
  calls in one step (the look, the date, the mode) where it cost two in two steps; two when
  only one of the two is to be set, and none when neither is. The same look is made in the
  pass of a stop, for each of the sixteen and for each one past them whose mode is set, and
  for a directory the pool has no room for, in the step after its entry (`EXTRACT_DIR`).
  A directory that was there before the run is looked at and narrowed in one pass too
  (`narrow_existing()`).
- *A made directory without a record.* Two kinds of directory the run made have no record in
  the pool when an entry comes for them: one made on the way to an entry in it
  (`make_parents()`), until its own entry comes, and one its own entry made when the pool had
  no room. Each is remembered by a second 64-bit hash beside its path's, in the same set (§6.3,
  8 bytes): the hash of its path together with its identity (`made_hash()`, under the run's
  key, of a NUL byte, the path's hash and the identity, so it is no path's hash). The
  identity is asked for in the pass that made the directory, right after the `fs_mkdir()`: one
  `fs_stat()` more for each directory made on the way; none for the other kind, whose identity
  is at hand. When an entry finds a directory under a path the run made, the question it asks
  anyway gives the identity of what is there now, and the directory is the run's (its date and
  mode kept for the end, or set in the next step with no room) only if it has a record, or
  the set has the hash of the path with that identity (`dir_made()`). Otherwise the entry takes
  it as a directory that was there before the run: merged into, narrowed to the bits the entry
  allows if it is the extractor's, never widened, its date left, and not kept in the pool.
  That is also what happens to the run's own directory when the second hash was not stored:
  the card didn't give the identity as it was made (the run goes on into it and says nothing),
  or the set had no room for it. So a directory made on the way takes two of the hashes the
  run may keep (4096, or 16,384 on the Plus 2 W) where a file or a directory from an entry
  takes one, and an archive of files with no entries for their directories reaches `too many
  names to remember` sooner: one of 2,000 directories with 2,000 files in all uses 6,000.
  An archive whose directories all come as entries before their files uses what it did, and
  makes no call more than the one at the making (above).

### 6.6 Listing (`tf`)

- One line per entry: type letter (`-`, `d`, `l`, `h`, other), size, date (from the header, UTC,
  shown as `ls` shows dates: in UTC, since zones are display-only and `ls` doesn't apply them),
  name, and `-> <target>` for a link. Names with control characters are shown with
  them as `?`. Long names and pax names shown in full. Refused entries are listed with the reason
  `x` would give, so `tf` shows what `xf` would do, as far as the archive alone decides it: a
  case clash and an existing file depend on the card, and only `xf` says them.
- Through `shell_write()`, so `tar tf x.tgz | grep foo` and `| more` work.

### 6.7 Creating (`c`)

- `<path>...` relative to `-C <dir>` (default the working directory), stored as given, without
  a leading `/` (said once, as for `x`). Directories are walked recursively, in directory order.
  (Phase 7: a path is cleaned with `tar_name_clean()`, so `.` and empty components are dropped
  and a path with `..` is refused, `<path>: unsafe path`, since `x` would refuse to extract it;
  `.` alone is `-C`'s directory, whose contents go in with no entry of its own. `-C` and `-f`
  may come anywhere after the archive.)
- The walk keeps its stack on the heap (one `DIR` and the path, per level; at most 16 levels,
  deeper: refused for that directory), not the C stack (`-Wstack-usage=1536`).
  (Phase 7: the path per level is the length of its prefix in the current path. FatFs counts
  each open subdirectory in its lock table, `FF_FS_LOCK` 16 shared by everyone, SFTP alone up
  to 8, so 16 open `DIR`s would starve the log writer and SFTP: at most 4 levels are open at a
  time. Going deeper closes the outermost open level; coming back to it opens it again and
  reads past the entries it already gave, one per piece of work. A directory changed meanwhile
  may then lose or repeat an entry, a race GNU tar has too.
  Review: when a walk is deeper than the 4 directories kept open, each reopen re-reads past the
  entries already taken, so a wide directory below that depth costs quadratic reads on the way
  back, which is fine at SD-card scales. Archiving a directory that changes during the walk (an
  SFTP upload into it, say) can miss or repeat an entry, as GNU tar can; a file being written is
  skipped.)
- A link or a special file, which only a card written elsewhere has, is left out with a note and
  doesn't fail the command.
- Headers: ustar; a name over 100 bytes that `prefix` can't hold gets a pax `x` record (`path`).
  Size, mtime from the FAT date, mode `0644` files and `0755` directories, uid/gid 0, no user
  names. (Phase 7: `tar_write.c`, pure C. The FAT date is UTC already: the SD library's
  `get_fattime()` calls `localtime_r()`, and SOS sets no zone (zones are display-only, #240), so
  no conversion. Sizes from 8 GB in GNU base-256, which GNU tar, bsdtar and `tar_parse.c` read.
  Names longer than what `x` restores are skipped with a note (`<name>: name too long,
  skipped`): `PATH_LEN` - 2, 254 bytes, so `/` and the name fit extracting into the root (§6.3;
  #557, was `TAR_NAME_MAX` - 2, what the parser reads, so an archive made on the board might
  not restore on it). Extracting with a deeper `-C` leaves less room.
  *Since #1427* the limit is the entry's whole path on the card, 511 bytes (`ABS_LEN`, equal
  to `EXTRACT_PATH_LEN`), which holds a stored name to 510; the paths given on the line stay
  typed ones (255), and the walk keeps its 16 levels. The buffer for the entry's path is 512
  bytes, where it was 1,022. A name over 100 bytes with no ustar split is a pax `path` record,
  as before; a host test has GNU tar and bsdtar read a tree with a path of 511 bytes, and
  `tar xf` restore it.
  The pax header itself is named `PaxHeaders/<last component>`.)
- The end: two zero blocks, then zeros up to GNU tar's 10240-byte record, so a plain archive is
  a whole number of records as GNU writes them (at most 10 KB more; gzip shrinks it to a few
  bytes).
- Skipped with a note: the archive itself (and its `.part`), files being written by someone else
  (open for writing: `FS_BUSY` from the file layer at the open), anything not readable. A file
  dated 0 is not one: over ext4 a file has its date from the start, and 0 is 1970-01-01 (ext4.md
  §17, step 7). A file that ends early while read is padded with zeros to its header's size, as GNU
  does, and said; the archive is made, and the command fails
  (in a pipe the next command is told that its input failed). Paths that don't exist: said and skipped. Nothing added: `nothing to archive`,
  nothing installed.
- Every entry that was to go in and doesn't (those above, one too deep or too long) makes the
  command fail; the archive is still made, and replaced with `-f`. Not the archive itself and its
  `.part`. To the output (a pipe or `>`) too: `shell_job_failed_whole()`, so the next command reads
  the whole archive to its normal end, and `&&` after `tar c ... > <file>` stops. The status of a
  pipe is its last command's (shell-operators.md §7).
- Output to `<archive>.part`, renamed at the end (`files_install_part()`). Not replaced without
  `-f`; with it, by that one rename. Ctrl-C or an error deletes the `.part`. Summary:
  `<archive>: <n> files, <n> directories, <n> skipped: <size> read in <time> (<n> KB/s, <n>
  files/s), <bytes> bytes made`,
  the bytes the archive's on the card (#679; the progress line and log line as for `xf`).
- `cz`: through `gzw.c` (§5.4 settings); heap: the job (~14 KB) + `GZW_HEAP` + 64 KB free.
- To a file the archive is written in whole 4 KB pieces, and what is left at its end: the
  encoder's output buffer is written when it is full, and a plain archive's headers and data
  pass through the same buffer (they would be 512 bytes off a block's edge otherwise). To the
  output it goes as it comes.
- Host tests: archives made here are listed and extracted by GNU tar and bsdtar, and theirs by
  ours (§7); ours extract ours with the same contents and dates.

## 7. Tests

| What | Where |
|---|---|
| checksum list parser (GNU, BSD, escapes, bad lines, unsafe names) | host test + fuzz target |
| URL parser with http, `Location` resolution, redirect rules | host test (`test_http_msg.c`) + existing fuzz |
| gunzip wrapper: multi-member, trailing bytes, bad CRC/size, truncation; output split at every step size | host test against GNU gzip output + fuzz (input bytes) |
| gzip round trip: ours → GNU gunzip, ours → ours, each level | host test |
| tar parser: ustar, GNU, v7, base-256, `L`/`K`, pax `x`/`g`, prefix, bad checksum, end without zero blocks, every split | host test + fuzz target |
| tar name rules (§6.3): `..`, leading `/`, FAT characters, case clash, too long | host test (pure function) |
| tar create: GNU tar and bsdtar list and extract it, names over 100 bytes | host test (skips when the tools are missing, as other host tests do) |
| board | per phase (§9): a real release tarball and its `SHA256SUMS` fetched, checked, extracted; Ctrl-C at each stage; full card; heap low |

Fixtures are small archives committed under `tests/data/archives/`, made by a script
(`tools/make-archive-fixtures.sh`, checked by shellcheck through `just lint` like the other
scripts) so they can be remade. Fuzz corpora are replayed in ctest like the others.

## 8. Lua (later)

Not in the first phases. Candidates, each a small PR after the commands: `sos.hash` over a file
(`sos.hashfile(path, "sha256")`), redirects in `sos.http` (opt-in option), and file-to-file
`sos.gunzip`/`sos.untar`. They run on core 0 as `sos.hash` does.

(Phase 8, done:)
- `sos.hashfile(path [, alg [, raw]])`: `alg` `"sha256"` by default, or what `sos.hash` takes.
  An `LR_HASH` step of its own: core 0 opens the file (holding it, `files_hold()`), reads and
  hashes it 4 KB at a time for up to 20 ms per request (`sums.c`'s step), and answers the bytes
  hashed; the bytes never go to core 1, so a file of any size costs the script nothing. Ctrl-C
  between requests; errors are `nil` and a message, as for the other file functions. Host test:
  `tests/test_script_hash.c`, over a card in memory.
- `sos.http`'s `redirects = n` option (0 to `HTTP_REDIRECTS_MAX`, default 0): passed to
  `http_opts_t.max_redirects`, with `http_start()`'s rules (GET and HEAD only, no body, content
  type or headers; its refusal is the call's `nil` and message). `allow_plain` stays false, so a
  redirect to http fails the request. Every response gets `url` (`http_url()`, the last hop's)
  and `redirects` (the number followed).
- Not done: `sos.gunzip` and `sos.untar`. Each would be a long-running job on core 0 driven by
  requests, with the `gunzip` and `tar x` jobs' state and rules; nothing needs them from a script
  yet, and `lua` can't run shell commands.

## 9. Phases

Each phase is one PR with its man pages, `docs/commands.md` (regenerated) and docs, reviewed by
Reviewer and tested on dev-1 in its slot.

| Phase | PR | Needs |
|---|---|---|
| 1 | Checksums: `sha1sum`, `sha256sum`, `sha512sum`, `-c`, `--ignore-missing`; speed measured (§4.3) | — |
| 2 | `fetch` over https: `.part`, redirects in `http.c`, progress, SHA-256 in the summary | — |
| 3 | Plain http: transport under `http.c`, URL parser, `fetch` warnings | 2 |
| 4 | zlib submodule; `gunzip`, `zcat` | — |
| 5 | `tar tf`, `tar xf` (plain and gzip), `-C`, `-f`; dates if `FF_USE_CHMOD` can be set (§6.5) | 4 |
| 6 | `gzip`, sizes and speeds measured (§5.4) | 4 |
| 7 | `tar cf`, `tar czf` | 5, 6 |
| 8 | Follow-ups: SHA-256 accelerator (§4.3), Lua (§8) | 1 |

Phases 1 and 2 give download and verify; 4 and 5 add unpacking. 1, 2 and 4 don't depend on each
other.

## 10. Settled in review

Reviewer's review of #266 (2026-11-27):
- `tar xf` doesn't overwrite by default (§6.4), unlike Unix tar. Kept: with
  `.part`-then-rename everywhere, "never silently replace" is the rule `fetch`, `gunzip` and
  `cp` follow too; `-f` gives Unix behaviour.
- `gunzip` ignores trailing zeros with a note, as GNU does (§5.2), rather than refusing them.
- Plain http only in `fetch` (§3.3): the hash is the check there and nowhere else.
- Added: the `Location` limits (§3.1), the one-at-a-time rule (§5.2), `-C` must exist and pax
  names follow the same rules (§6.3), how to try `FF_USE_CHMOD` (§6.5).

## 11. unzip

#1505, decided 2026-12-22; built the same day. Listing and extracting only: making a .zip is out of
scope.

- **Commands:** `unzip -l <archive>`, `unzip [-o] <archive> [-d <dir>]`. `-o` replaces existing
  files, as in Info-ZIP's; `-f` ("freshen" there; `tar c` overwrites with it) is refused with a hint.
  `-d` must exist, as `tar`'s `-C`.
- **A file, not a pipe:** sizes and offsets come from the central directory at the archive's end.
  The local headers can leave the sizes to a record after the data (a .zip written to a pipe), so
  they are read only for where the data starts.
- **Two passes over the directory,** 4 KB of it in memory at a time. The first checks every entry
  before anything is created: whole, inside the archive, not Zip64, and all the entries' data with
  a header each no larger than what is before the directory. That last sum is how entries that
  share their data (a zip bomb of overlapping entries) are found with no list of extents. It
  bounds what sharing can gain; two entries that share data and still fit are extracted. A bomb of
  plain deflate is bounded by each entry's stated size and by the card. Bytes before the archive (a
  self-extracting program, or an older archive: the directory right before the end record wins) and
  after it are accepted.
- **Zip64** is refused only when a count, size or offset needs it.
- **Data:** stored, or raw inflate (`gz_init_raw()`), never past the directory's size; its size and
  CRC-32 checked. Bad data costs that entry, not the run: the others don't depend on it (a gzipped
  tar has to stop). The line then counts as failed. Inflated data is written in whole 4 KB
  pieces: gathered until its buffer is full, and what is left at the file's end written once
  the size and CRC-32 are right.
- **Entries** go through `files/extract.c`, as `tar x`'s (§6.3 to §6.5). Encrypted ones, other
  methods, links and devices are skipped. A name keeps its bytes, whatever its character set
  (#1426); `\` counts as `/` only in an entry made on DOS or Windows that has no `/`.
- **Dates:** the UTC time of the `UT` or NTFS extra field, else the DOS date in the board's zone
  (`tzrule_from_local()`; an hour the clock skips or shows twice is standard time).
- **Modes:** the Unix bits when the entry has them, else 0644 and 0755.
- **Tests:** `tests/test_unzip.c` over the card in memory and ext4, on python's and bsdtar's
  archives and on ones made with one field wrong; `tests/fuzz/fuzz_unzip.c` runs the whole command
  on anything.
