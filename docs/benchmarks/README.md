# Benchmarks, release by release

How fast each release of SOS is at what a person waits for: an SSH login, a keystroke's echo, an
SFTP transfer, a download, file commands on the card, Lua, a boot. One run of
`tools/board/bench.py` per release and board, kept here, and below a log of what changed from
each release to the next.

[Board benchmark run](../development.md#board-benchmark-run) in the development guide says what
each figure measures, how a run is made and how two are compared.

## What is here

For each run, two files named `<release>-<board>` (a run of main between releases:
`main-<commit>-<board>`):

- `.md`: the run as a page. The image, the board's type and its card, the date (UTC), how long
  the run and each of its groups took, and every figure with its lowest and highest sample.
- `.json`: the same record as `bench.py compare` reads it, so that a later release can be
  compared with this one.

Neither names a board or its network: no serial, address, host name or mail account, and
nothing a board printed beyond the figures.

## Adding a release

1. Make the run on the board the last release was measured on, with the same options
   ([the steps](../development.md#comparing-two-releases)), writing to
   `docs/benchmarks/<release>-<board>`.
2. Compare it with the last release's run:
   `tools/board/bench.py compare --markdown docs/benchmarks/<last>.json docs/benchmarks/<this>.json`.
3. Add a section at the top of the log below: the table, and under it a few lines on what moved
   and why (the changes that explain it, by what they are). A `noise` row is not a change: run
   again before writing about it.
4. A figure that got worse without a reason is a finding: open an issue for it and link it from
   the section.

## Log

Newest first. In every table a figure is the median of its samples.

**Reading a table.** Some figures depend on the network between the board and the workstation
more than on the firmware: `ssh.*`, `net.*`, `sftp.*`, `lua.print` (its output comes back over
SSH), `mail.check` and the two `mail.sync` figures. Two runs of one image on one board differ by
tens of percent on them (below), so the log makes no better-or-worse call on those, whatever
word the table shows. The card and processor figures (`fs.*`, `hash.*`, `pipes.*`, `dir.*`, the
other `lua.*`, `mail.list`) repeat within a few percent, and a word on them means something.

### Figures that end on 2027-01-01

- `net.tls.request`, an `http head`, is `net.tls.small` since: a `fetch` of a small page, as `http` left the firmware. The two
  don't compare, so the new one has a name of its own.
- `dir.*` and `unpack.tar` need the program `tar` on the card. So the Pico 2 W has them no longer, and on a Pico Plus 2 W they
  measure the program on core 1, where the runs before measured the built-in command.

### Lua only: main (b8dce834) to main (771b049f), 2026-12-28

`bench.py run --only lua` with the default options, for the four figures that came with #1140
(`lua.float`, `lua.table`, `lua.table_sram`, `lua.call`). Both boards at the default 150 MHz, both with
the same commit, every script's result checked:

| board | image | it took | result |
|---|---|---:|---|
| Pico 2 W + Adalogger | `771b049fac1e` | 2.6 min | [page](main-771b049f-pico2w.md), [json](main-771b049f-pico2w.json) |
| Pico Plus 2 W | `771b049fac1e` | 3.0 min | [page](main-771b049f-picoplus2w.md), [json](main-771b049f-picoplus2w.json) |

#### Pico 2 W

| benchmark | unit | b8dce834 | 771b049f | change | | what |
|---|---|---:|---:|---:|---|---|
| `lua.start` | ms | 39.5 | 44.9 | +13.6 % | noise | `lua -e 'print(1)'` |
| `lua.request` | us | - | 460 |  | new | one sos.time() request to core 0, timed by the board |
| `lua.loop` | ms | 4,665 | 2,918 | -37.4 % | **better** | an arithmetic loop |
| `lua.loop_inner` | ms | - | 2,860 |  | new | the arithmetic loop, timed by the board |
| `lua.string` | ms | 1,798 | 1,325 | -26.3 % | **better** | tostring, table.concat, gsub |
| `lua.float` | ms | - | 1,137 |  | new | multiply-adds of doubles, timed by the board |
| `lua.table` | ms | - | 974 |  | new | filling and summing a table of numbers, timed by the board |
| `lua.call` | ms | - | 356 |  | new | function calls (a recursive fib), timed by the board |
| `lua.hash` | KB/s | 298 | 875 | +193.5 % | **better** | sos.hash sha256, 4 KB at a time |
| `lua.print` | KB/s | 95.5 | 267 | +180.1 % | **better** | `print` of lines to the terminal |
| `lua.start_cold` | ms | - | 54.8 |  | new | `lua -e 'print(1)'` with core 1 parked |

#### Pico Plus 2 W

| benchmark | unit | b8dce834 | 771b049f | change | | what |
|---|---|---:|---:|---:|---|---|
| `lua.start` | ms | 41.9 | 364 | +768.0 % | **worse** | `lua -e 'print(1)'` |
| `lua.request` | us | - | 562 |  | new | one sos.time() request to core 0, timed by the board |
| `lua.loop` | ms | 4,706 | 3,548 | -24.6 % | **better** | an arithmetic loop |
| `lua.loop_inner` | ms | - | 3,157 |  | new | the arithmetic loop, timed by the board |
| `lua.string` | ms | 1,484 | 1,951 | +31.4 % | **worse** | tostring, table.concat, gsub |
| `lua.float` | ms | - | 1,225 |  | new | multiply-adds of doubles, timed by the board |
| `lua.table` | ms | - | 2,052 |  | new | filling and summing a table of numbers, timed by the board |
| `lua.table_sram` | ms | - | 941 |  | new | the same with the script's memory in SRAM (`lua -s`) |
| `lua.call` | ms | - | 423 |  | new | function calls (a recursive fib), timed by the board |
| `lua.hash` | KB/s | 297 | 659 | +122.1 % | **better** | sos.hash sha256, 4 KB at a time |
| `lua.print` | KB/s | 139 | 206 | +47.5 % | **better** | `print` of lines to the terminal |
| `lua.start_cold` | ms | - | 380 |  | new | `lua -e 'print(1)'` with core 1 parked |

- **Tables take 2.2 times as long in PSRAM** (`lua.table` 2,052 ms, `lua.table_sram` 941 ms, one script on
  one board). PSRAM is where a script's memory is by default on a Pico Plus 2 W; `lua -s` puts it in SRAM,
  and then the figure is the Pico 2 W's (974 ms), which has only that.
- **A script starts 0.3 s later on a Pico Plus 2 W than on a Pico 2 W** (`lua.start` 364 and 45 ms): its
  2 MB of PSRAM are cleared for each script, which was accepted on 2026-12-25.
- **Calls and floating point are 19 % and 8 % slower on the Pico Plus 2 W.** Scripts run there without the
  processor's privilege and with their memory in PSRAM; how much each costs wasn't measured.
- **At 218 MHz** a Pico Plus 2 W took 793 ms for `lua.float`, 1,264 for `lua.table`, 590 for
  `lua.table_sram`, 263 for `lua.call` and 230 for `lua.start` (204e2da15, a day earlier): 35 to 38 % less
  than here.
- **The loop, the hash and `print` are faster than in b8dce834 on both boards, `lua.string` on one only.**
  Which changes did it wasn't looked into, and one figure between two builds says little by itself (below:
  27 % from where the code is in flash).

### v0.1.0 to main (b8dce834), 2026-12-08

Three runs with `bench.py` at a43a0526, default options, each on a card formatted just before:

| run | board | image | it took | result |
|---|---|---|---:|---|
| v0.1.0 | Pico 2 W + Adalogger | `SOS v0.1.0 (ee1c05e42567)` | 49 min | [page](v0.1.0-pico2w.md), [json](v0.1.0-pico2w.json) |
| main | Pico 2 W + Adalogger (the same board and card) | `b8dce8342529` | 23 min | [page](main-b8dce834-pico2w.md), [json](main-b8dce834-pico2w.json) |
| main | Pico Plus 2 W | `b8dce8342529` | 23 min | [page](main-b8dce834-picoplus2w.md), [json](main-b8dce834-picoplus2w.json) |

The two plain-HTTP download figures are missing from all three: the boards can't reach a test
server on the workstation used (`--http-base` is for that).

#### The release: v0.1.0 to main, on the Pico 2 W

| benchmark | unit | v0.1.0 | main | change | | what |
|---|---|---:|---:|---:|---|---|
| `boot.ssh` | s | 17.8 | 14.9 | -16.0 % | better? | `reboot` to the next SSH prompt |
| `boot.checks` | ms | 25.0 | 30.0 | +20.0 % | worse? | the boot checks, as `health` reports them |
| `idle.heap` | bytes | 63,136 | 67,500 | +6.9 % | **worse** | heap in use, idle after boot |
| `idle.heap.largest` | bytes | 315,364 | 315,364 | +0.0 % |  | largest free block, idle after boot |
| `idle.load` | % | 4.00 | 5.00 | +25.0 % | **worse** | core 0 busy, 1-minute figure, idle |
| `idle.pass.avg` | ms | 0.20 | 0.20 | +0.0 % |  | main loop pass, average of an idle minute |
| `idle.pass.max` | ms | 4.00 | 4.00 | +0.0 % |  | main loop pass, longest of an idle minute |
| `end.heap` | bytes | 63,136 | 67,500 | +6.9 % | worse? | heap in use after the run |
| `end.stack` | bytes | 4,476 | 4,984 | +11.3 % | worse? | core 0's peak stack use after the run |
| `image.size` | bytes | 1,757,336 | 1,818,096 | +3.5 % |  | the image's size (--image) |
| `ssh.keyscan` | ms | 148 | 134 | -9.4 % | noise | TCP connect and key exchange (ssh-keyscan) |
| `ssh.login` | ms | 1,461 | 185 | -87.3 % | noise | `ssh` started to the first prompt |
| `ssh.command` | ms | 20.5 | 10.7 | -47.9 % | noise | `echo x`, sent to prompt back |
| `ssh.echo.p50` | ms | 8.95 | 9.58 | +7.0 % | noise | a typed character's echo, median |
| `ssh.echo.p90` | ms | 15.7 | 15.9 | +0.9 % |  | a typed character's echo, 90th percentile |
| `ssh.output` | KB/s | 73.0 | 145 | +98.6 % | noise | `cat` of the text file to the terminal (card) |
| `net.ping` | ms | 5.30 | 6.72 | +26.8 % | noise | the workstation's ping answered by the board |
| `net.tls.request` | ms | 2,207 | 569 | -74.2 % | noise | `http head` of an HTTPS page (handshake) |
| `net.fetch.https.pipe` | KB/s | 551 | 456 | -17.2 % | **worse** | HTTPS download into `wc` |
| `net.fetch.https.card` | KB/s | 256 | 355 | +38.8 % | noise | HTTPS download to a file (card) |
| `lua.start` | ms | 40.4 | 39.5 | -2.1 % |  | `lua -e 'print(1)'` |
| `lua.loop` | ms | 4,510 | 4,665 | +3.4 % |  | an arithmetic loop |
| `lua.string` | ms | 1,260 | 1,798 | +42.7 % | **worse** | tostring, table.concat, gsub |
| `lua.hash` | KB/s | 298 | 298 | +0.0 % |  | sos.hash sha256, 4 KB at a time |
| `lua.print` | KB/s | 190 | 95.5 | -49.8 % | noise | `print` of lines to the terminal |
| `sftp.put` | KB/s | 345 | 275 | -20.5 % | noise | SFTP upload of the big file |
| `sftp.get` | KB/s | 107 | 142 | +32.0 % | noise | SFTP download of the big file |
| `sftp.put.small` | files/s | 3.33 | 6.13 | +84.3 % | better? | SFTP upload of 1 KB files |
| `sftp.ls` | ms | 806 | 830 | +3.0 % |  | SFTP listing of those files' directory |
| `sftp.rm.small` | files/s | 11.5 | 8.14 | -29.0 % | worse? | SFTP removal of those files |
| `fs.sdtest.write` | KB/s | 1,068 | 1,035 | -3.1 % |  | `sd test`: the card's write rate (console) |
| `fs.sdtest.read` | KB/s | 963 | 948 | -1.6 % |  | `sd test`: the card's read rate (console) |
| `fs.read` | KB/s | 419 | 719 | +71.8 % | **better** | `wc` of the big file (a plain read) |
| `fs.cp` | KB/s | 286 | 344 | +20.3 % | **better** | `cp` of the big file |
| `fs.gzip` | KB/s | 265 | 323 | +21.5 % | **better** | `gzip -k` of the text file |
| `fs.gunzip` | KB/s | 1,253 | 1,516 | +21.0 % | **better** | `zcat` of it into `wc` |
| `fs.script.write` | files/s | 14.0 | 13.9 | -1.0 % |  | an `sh` script writing small files |
| `hash.sha256` | KB/s | 785 | 963 | +22.7 % | **better** | `sha256sum` of the big file |
| `hash.sha1` | KB/s | 661 | 824 | +24.7 % | **better** | `sha1sum` of the big file |
| `hash.sha512` | KB/s | 383 | 464 | +21.4 % | **better** | `sha512sum` of the big file |
| `pipes.cat` | KB/s | 425 | 713 | +67.9 % | **better** | `cat` of the text file into `wc` |
| `pipes.grep` | KB/s | 400 | 604 | +51.2 % | **better** | `grep` of the text file into `wc` |
| `dir.create` | files/s | 3.16 | 18.0 | +468.9 % | **better** | `tar xf`: small files into one directory |
| `dir.ls` | ms | 978 | 395 | -59.6 % | **better** | `ls` of that directory into `wc` |
| `dir.lookup` | ms | 218 | 39.0 | -82.1 % | **better** | opening one of its last files (`wc`, by script) |
| `dir.du` | ms | 569 | 255 | -55.1 % | noise | `du -s` of that directory |
| `dir.tar` | files/s | 9.37 | 63.2 | +574.5 % | **better** | `tar cf` of that directory |
| `dir.rm` | files/s | 9.72 | 53.8 | +453.3 % | **better** | `rm -r` of that directory |
| `mail.check` | ms | 2,614 | 2,707 | +3.6 % |  | `mail check`: an IMAP login and logout |
| `mail.sync.first` | msg/s | 1.54 | 1.66 | +8.1 % | better? | the first `mail sync` of the INBOX |
| `mail.sync.again` | ms | 4,338 | 3,995 | -7.9 % | noise | `mail sync` with nothing new |
| `mail.list` | ms | 13,341 | 1,323 | -90.1 % | **better** | `mail list` of the synced INBOX |

v0.1.0: SOS v0.1.0 (ee1c05e42567), Pico 2 W + Adalogger, 2026-12-08 01:56 UTC. main: SOS v0.1.0-499-gb8dce8342529 (b8dce8342529), Pico 2 W + Adalogger, 2026-12-08 06:02 UTC. 15 better, 4 worse, 3 better?, 4 worse?, 13 noise, 13 same (a change counts over 5 % with samples that don't overlap; `noise`: over it, but they overlap; `?`: a run has one sample of it, so no telling).

What moved, and what explains it:

- **A large directory is five to seven times faster to fill, archive and remove**
  (`dir.create` 3.2 to 18 files/s, `dir.tar` 9.4 to 63, `dir.rm` 9.7 to 54), a name in it is
  found in a fifth of the time (`dir.lookup`), and `ls` takes 0.4 s, not 1.0 s. That is the
  directory tables (#1008). The whole run fell from 49 to 23 minutes mostly because of it: the
  directory group took 27 minutes on v0.1.0 and under 5 on main.
- **Reading a file is 72 % faster** (`fs.read` 419 to 719 KB/s), and what reads one follows:
  `cat` and `grep` (+68 %, +51 %), the three hashes (+21 to +25 %), `cp`, `gzip` and `zcat`
  (+20 %). That is the read-ahead on sequential card reads (#1007). The card itself is no
  faster: `sd test` reads and writes at the same rate on both.
- **`mail list` of 250 messages takes 1.3 s, not 13.3 s**: it reads the folder's summary index
  (#961) and no longer opens every message.
- **Lua's string building is 43 % slower** (`lua.string` 1,260 to 1,798 ms), with the loop and
  the hash unchanged. It repeats: 1,157 and 1,260 ms in two v0.1.0 runs, 1,798 and 1,797 ms in
  two runs of main, and the same direction on a board without a card (#1142). **Much of it
  may be where each build put the code in flash**: on 2026-12-24 the script took 1,383, 1,528 or
  1,751 ms on a Pico 2 W with the same code (db32bb79) linked in three layouts, 27 % apart,
  because the code of a loop competes for the 16 KB flash cache. The two images compared here
  weren't linked again, so how much of the 43 % it explains isn't known. A difference of this
  size in one Lua figure between two builds says little by itself.
- **The idle heap is 4,364 bytes larger** (63,136 to 67,500, the same in every sample), the
  idle load reads 5 %, not 4 % (a whole-number figure, steady in each run), and the image is
  60,760 bytes larger (+3.5 %). The largest free block is unchanged.
- **One reading each, no call:** the boot to an SSH prompt (21.0 and 17.8 s in two v0.1.0 runs,
  14.9 and 15.9 s in two of main: it includes joining the network), the boot checks (25 to
  30 ms, in whole milliseconds), the peak stack, and the heap at the end of the run. That last
  figure is read seconds after the mail group: main's second run read 119,892 bytes, and the
  board was back at 67,500 minutes later, so it is a matter of when it is read, not a leak.
- **Network-bound, no call:** the logins, echo, transfers and downloads move both ways between
  any two runs. `net.fetch.https.pipe` shows `worse` (551 to 456 KB/s), but v0.1.0's other run
  gave 472 and main's other run 447.

**How much one image differs from itself.** Each image was run twice on this board. The second
run of main (kept out of this directory) matched the first within 5 % on every card and
processor figure; it differed on `ssh.echo.p90` (15.9 and 29.3 ms), `lua.print` (95.5 and
185 KB/s), `sftp.get` (142 and 174 KB/s), `mail.sync.again` (4.0 and 5.1 s) and `zcat`
(1,516 and 1,704 KB/s, samples overlapping). Of v0.1.0's two runs the one here is the second;
the first was lost with the workstation's power before it was stored, and what was noted from
it is: `lua.print` 97.8 against 190 KB/s here, `zcat` 1,047 against 1,253 KB/s, `ssh.login`
600 against 1,461 ms, `net.tls.request` 523 against 2,207 ms, and the card figures the same.
So `zcat` is the one card figure to read with care: main's slower run is still faster than
v0.1.0's faster one.

#### The two boards on main: Pico 2 W to Pico Plus 2 W

| benchmark | unit | main | main | change | | what |
|---|---|---:|---:|---:|---|---|
| `boot.ssh` | s | 14.9 | 15.7 | +5.1 % | worse? | `reboot` to the next SSH prompt |
| `boot.checks` | ms | 30.0 | 31.0 | +3.3 % |  | the boot checks, as `health` reports them |
| `idle.heap` | bytes | 67,500 | 67,496 | -0.0 % |  | heap in use, idle after boot |
| `idle.heap.largest` | bytes | 315,364 | 307,172 | -2.6 % |  | largest free block, idle after boot |
| `idle.load` | % | 5.00 | 6.00 | +20.0 % | **worse** | core 0 busy, 1-minute figure, idle |
| `idle.pass.avg` | ms | 0.20 | 0.30 | +50.0 % | **worse** | main loop pass, average of an idle minute |
| `idle.pass.max` | ms | 4.00 | 4.00 | +0.0 % |  | main loop pass, longest of an idle minute |
| `end.heap` | bytes | 67,500 | 67,496 | -0.0 % |  | heap in use after the run |
| `end.stack` | bytes | 4,984 | 4,820 | -3.3 % |  | core 0's peak stack use after the run |
| `image.size` | bytes | 1,818,096 | 1,825,432 | +0.4 % |  | the image's size (--image) |
| `ssh.keyscan` | ms | 134 | 143 | +7.0 % | noise | TCP connect and key exchange (ssh-keyscan) |
| `ssh.login` | ms | 185 | 202 | +9.2 % | noise | `ssh` started to the first prompt |
| `ssh.command` | ms | 10.7 | 10.6 | -0.6 % |  | `echo x`, sent to prompt back |
| `ssh.echo.p50` | ms | 9.58 | 9.89 | +3.3 % |  | a typed character's echo, median |
| `ssh.echo.p90` | ms | 15.9 | 46.3 | +191.7 % | **worse** | a typed character's echo, 90th percentile |
| `ssh.output` | KB/s | 145 | 128 | -11.9 % | noise | `cat` of the text file to the terminal (card) |
| `net.ping` | ms | 6.72 | 4.30 | -36.0 % | noise | the workstation's ping answered by the board |
| `net.tls.request` | ms | 569 | 1,478 | +159.9 % | noise | `http head` of an HTTPS page (handshake) |
| `net.fetch.https.pipe` | KB/s | 456 | 405 | -11.2 % | noise | HTTPS download into `wc` |
| `net.fetch.https.card` | KB/s | 355 | 323 | -9.0 % | **worse** | HTTPS download to a file (card) |
| `lua.start` | ms | 39.5 | 41.9 | +5.9 % | noise | `lua -e 'print(1)'` |
| `lua.loop` | ms | 4,665 | 4,706 | +0.9 % |  | an arithmetic loop |
| `lua.string` | ms | 1,798 | 1,484 | -17.4 % | **better** | tostring, table.concat, gsub |
| `lua.hash` | KB/s | 298 | 297 | -0.4 % |  | sos.hash sha256, 4 KB at a time |
| `lua.print` | KB/s | 95.5 | 139 | +46.0 % | noise | `print` of lines to the terminal |
| `sftp.put` | KB/s | 275 | 262 | -4.5 % |  | SFTP upload of the big file |
| `sftp.get` | KB/s | 142 | 99.2 | -30.1 % | **worse** | SFTP download of the big file |
| `sftp.put.small` | files/s | 6.13 | 6.34 | +3.4 % |  | SFTP upload of 1 KB files |
| `sftp.ls` | ms | 830 | 818 | -1.4 % |  | SFTP listing of those files' directory |
| `sftp.rm.small` | files/s | 8.14 | 14.1 | +72.6 % | better? | SFTP removal of those files |
| `fs.sdtest.write` | KB/s | 1,035 | 1,064 | +2.8 % |  | `sd test`: the card's write rate (console) |
| `fs.sdtest.read` | KB/s | 948 | 977 | +3.1 % |  | `sd test`: the card's read rate (console) |
| `fs.read` | KB/s | 719 | 714 | -0.7 % |  | `wc` of the big file (a plain read) |
| `fs.cp` | KB/s | 344 | 429 | +24.7 % | **better** | `cp` of the big file |
| `fs.gzip` | KB/s | 323 | 348 | +8.0 % | **better** | `gzip -k` of the text file |
| `fs.gunzip` | KB/s | 1,516 | 1,334 | -12.0 % | **worse** | `zcat` of it into `wc` |
| `fs.script.write` | files/s | 13.9 | 19.2 | +38.5 % | **better** | an `sh` script writing small files |
| `hash.sha256` | KB/s | 963 | 993 | +3.1 % |  | `sha256sum` of the big file |
| `hash.sha1` | KB/s | 824 | 834 | +1.2 % |  | `sha1sum` of the big file |
| `hash.sha512` | KB/s | 464 | 396 | -14.7 % | **worse** | `sha512sum` of the big file |
| `pipes.cat` | KB/s | 713 | 716 | +0.4 % |  | `cat` of the text file into `wc` |
| `pipes.grep` | KB/s | 604 | 607 | +0.4 % |  | `grep` of the text file into `wc` |
| `dir.create` | files/s | 18.0 | 26.4 | +46.5 % | **better** | `tar xf`: small files into one directory |
| `dir.ls` | ms | 395 | 375 | -4.9 % |  | `ls` of that directory into `wc` |
| `dir.lookup` | ms | 39.0 | 39.1 | +0.2 % |  | opening one of its last files (`wc`, by script) |
| `dir.du` | ms | 255 | 157 | -38.7 % | noise | `du -s` of that directory |
| `dir.tar` | files/s | 63.2 | 93.0 | +47.3 % | **better** | `tar cf` of that directory |
| `dir.rm` | files/s | 53.8 | 81.6 | +51.7 % | **better** | `rm -r` of that directory |
| `mail.check` | ms | 2,707 | 2,608 | -3.7 % |  | `mail check`: an IMAP login and logout |
| `mail.sync.first` | msg/s | 1.66 | 1.44 | -13.6 % | worse? | the first `mail sync` of the INBOX |
| `mail.sync.again` | ms | 3,995 | 4,567 | +14.3 % | **worse** | `mail sync` with nothing new |
| `mail.list` | ms | 1,323 | 1,387 | +4.8 % |  | `mail list` of the synced INBOX |

main: SOS v0.1.0-499-gb8dce8342529 (b8dce8342529), Pico 2 W + Adalogger, 2026-12-08 06:02 UTC. main: SOS v0.1.0-499-gb8dce8342529 (b8dce8342529), Pico Plus 2 W, 2026-12-08 06:15 UTC. 7 better, 8 worse, 1 better?, 2 worse?, 9 noise, 25 same (a change counts over 5 % with samples that don't overlap; `noise`: over it, but they overlap; `?`: a run has one sample of it, so no telling).

Note: different boards (Pico 2 W + Adalogger; Pico Plus 2 W): the figures compare the boards and their cards too.

The Plus 2 W has PSRAM, and on it main keeps the directory tables, tar's remembered paths and
the decompressor's window there (compression and Lua
stayed in SRAM; since then Lua scripts run in PSRAM there unless started with `lua -s`). The run doesn't single that out: the boards also have different cards (8 GB and
64 GB), so the table compares board and card together.

- **Writing many files is faster on the Plus 2 W**: `dir.create`, `dir.tar` and `dir.rm` by
  about 50 %, the script writing small files by 38 %, `cp` by 25 %. Raw card speed (`sd test`)
  and plain reads are the same on both, so this is directory and small-file work, and the card
  most likely explains it: a 64 GB card against an 8 GB one. The tables' place doesn't: PSRAM
  is the slower memory, so tables kept there work against this difference, not for it.
- **`zcat` is 12 % slower** (1,334 against 1,516 and 1,704 KB/s in the Pico 2 W's two runs),
  the direction expected of a window in PSRAM, which measured 8 % slower when it was moved
  there (#1125); `gzip`, which stays in SRAM, is not slower.
- **`sha512sum` is 15 % slower** (396 against 464 KB/s) with `sha256sum` and `sha1sum` equal,
  and **`lua.string` is 17 % faster** (1,484 against 1,798 ms). One run of this board. The Lua
  figure may be no more than the code's place in flash (above, measured on a Pico 2 W only);
  `sha512sum`'s has no explanation yet. To be looked at again when it is next measured.
- **Network-bound, no call**, and here less than ever: the two boards share one access point,
  and this run began 13 minutes after the Pico 2 W's. By the two runs' group times, its `ssh`,
  `net` and `lua` groups ran while the Pico 2 W was in its mail group. So this run's `ssh.*`,
  `net.*` and `lua.print` figures, and the Pico 2 W's `mail.*` figures above, were taken with a
  second board on the air. Its `sftp` and mail groups ran while the Pico 2 W did card work.
  Every other network group of the Pico 2 W's run, and all of the v0.1.0 run, had the access
  point to itself. Card and processor figures don't depend on that.
