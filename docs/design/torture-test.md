# A torture test: every feature at once, for hours: design note

Status (2026-12-24): **a design; nothing of it is built.** It came out of a conversation with
the user about how little the boards are stressed today. §2 has what the user decided there:
every decision in it was put to the user and answered. Nothing here has been reviewed, and §13
lists what the note assumes without having checked it.

## 1. The goal, and what is not in it

Today's long runs each load one area, one step at a time, and were run once or twice:

- the ext4 soak ([ext4.md](ext4.md) §9.7): 8 hours on dev-3, one command after another, with a
  power cut every 30 minutes;
- the permissions soak (`tools/board/perm-soak.py`): 12 hours planned, 20 small file operations
  and about 100 refused accesses a round, two users in turn;
- the glitch detector's 3 hours of SFTP ([decisions.md](../security/decisions.md)).

Nothing runs several sessions against a board at once for hours. So nothing shows what happens
when every feature is busy together: whether everything still fits in memory, whether the heap
breaks into pieces over a night, whether typing still echoes, whether anything stalls.

- **The goal:** a host program that keeps every feature of a board busy at the same time, at
  every limit the firmware has, for hours, and says how the board held up: throughput,
  responsiveness, memory and what was refused.
- **What it is for, in this order** (decision 11):
  1. **tuning the limits on the Pico Plus 2 W.** Three SSH sessions, two TLS connections, four
     web connections and the rest (§4) were set for a board with no PSRAM, and the user expects
     the Plus 2 W has room for more. The run says how much room is left at the limits a board
     has (§8.4), and whether an image with a limit raised still holds (§11.6);
  2. **finding regressions:** the same run on two images, compared (§11.5).
- **It is optional** (decision 9). Nothing requires it: no pull request and no release waits
  for it.
- **It tests load.** It is not a test of recovery from power cuts or failing hardware
  (decision 1).
- **Heap fragmentation is something it must catch** (decision 4), before a request is refused
  and with the cause named when one is.
- **One harness, a profile per board.** The Pico Plus 2 W is expected to carry everything at
  once; the Pico 2 W, with no PSRAM, is not (§10).
- **Not in it:**
  - power cuts, injected card failures and forced Wi-Fi drops (decision 1);
  - `update install`: [ota.md](ota.md) still lists a power cut in `update back`'s rewriting as
    untried, and a test that kills clients at random shouldn't run beside it;
  - `sd format` and `sd probe`, which destroy the card's contents;
  - anything that changes OTP, secure boot or the board's keys;
  - load on public servers: the HTTPS server is the harness's own, and only time sync and the
    mail test account reach the internet, at a low rate.

## 2. Decisions

The user's, from the conversation of 2026-12-24:

| # | Question | Answer |
|---|---|---|
| 1 | Load or reliability | **Load.** A deployed board is expected to have a battery and shut itself down, so power-cut checks matter less than load. They are not in this run; if they are ever built, they are a run of their own |
| 2 | How the load is graded | **Four levels** (§7): each lane alone, normal heavy use, everything at its cap, and the cap with memory held down |
| 3 | "Not enough memory" on a Plus 2 W | **A failure** below level 4. The PSRAM is there so that everything fits at once |
| 4 | Fragmentation | **The run must catch it** (§8.2) |
| 5 | The two boards | **Different expectations:** the Plus 2 W carries all of it; the Pico 2 W a smaller load, where a clean refusal is no failure (§10) |
| 6 | Injected card failures and Wi-Fi drops | **Out,** by decision 1: they test recovery, and a failed write leaves the card read-only until root mounts it again. Memory held down, a full card and clients that vanish are load, and stay |
| 7 | The image | **The release image for levels 1 to 3;** level 4 on a test image, as a shorter run of its own (§12) |
| 8 | A measurement over its limit | **Recorded, and the run goes on;** the verdict is FAIL. Only a hard failure (§9.1) stops the run |
| 9 | When it runs | **When someone wants it: the tool is optional.** Not a step of a pull request or of a release |
| 10 | The largest free block's limit at a pause | **Not set for the first runs:** recorded, then set from what a healthy night shows (§8.2) |
| 11 | What it is for | **First, tuning the limits on the Plus 2 W,** which the user expects can be raised; **second, regressions** |
| 12 | How the harness knows a board's limits | **It finds them at the start,** by trying until it is refused (§4.1), so an image with a limit raised needs no change to the harness |
| 13 | Which limit is tuned first | **The SSH sessions,** then the TLS connections (§11.6): the ones a person meets, and the ones that cost the most heap |

## 3. What exists to build on

| Piece | What it gives |
|---|---|
| `tools/board/boardio.py` | SSH and console sessions, the board's address, the slot checks |
| `tools/board/lock.sh` | the board's slot, held for the whole run with a note that says so |
| `tools/board/perm-soak.py` | a model of a user's tree on the host, the planner of file operations from a seed, the refused-access tries, the health reader, state for a resumed run, Ctrl-C handling |
| `tools/board/stack-measure.py` | background traffic: a repeated SFTP upload and large pings |
| `tools/board/echo-latency.py` | typing into an interactive session and timing each echo |
| `tools/board/mail-test.py` | the test mail account from `~/.config/sos/mail-test.env`, never printed |
| `tools/test/http-test-server.py` | an HTTP server on the host for `fetch` and `http` |
| `tools/board/bench.d/` | timed operations per feature, for the lane-alone baselines |

The parts of `perm-soak.py` that the lanes share move into a module both import; the soak keeps
working as it does.

## 4. The limits the test fills

Each limit is filled, and then one more is tried, which must be refused cleanly. These are also
what the run is there to tune (decision 11). The figures are today's, the same on both boards.

| Resource | Limit today | Set by | Changed with |
|---|---|---|---|
| SSH sessions, shells and SFTP together | 3 | `SOS_SSH_MAX_SESSIONS` | a build option (`-DSOS_SSH_MAX_SESSIONS=`) |
| Detached shells | 2 | `SOS_SSH_MAX_DETACHED` | a definition at build time |
| Files open over SFTP | 10 in all, 6 directories, 2 directories a session; 16 files open on the board in all | `sftp_fs.c`, `FS_TABLE_ENTRIES` | the source |
| Web server connections | 4 | `HTTPD_CONNS` | the source |
| TLS connections people start | 2 of 3: one is kept for time sync | `tls_admit.h` | the source |
| `cron` entries | 16, one task running at a time | `CRON_MAX` | the source |
| Background jobs | 4 a shell | `SHELL_JOBS_MAX` | the source |
| Filters in one line | 4 | `PIPE_STAGES_MAX` | the source |
| Lua's memory, the paths `tar x` remembers, gzip's window, ext4's cache and budget, the editor's text | per board already (`core/memlimit.h`) | `mem limit` | **at run time on a test image,** until the next boot |
| Core 1 | one task: a Lua script or a card job | [card-jobs.md](card-jobs.md) §4 | not a number |
| `tar`, `gunzip`, `fetch` | one at a time: a second says it is busy | [system.md](../system.md) | not a number |
| The console | 1 | | |
| Users | root and 7 | | |

### 4.1 The harness finds the limits

The harness doesn't carry these figures. At the start of a run it opens sessions, connections
and entries of each kind until the board refuses one, and writes what it found at the top of
the report. An image built with five sessions is then run as it is, with five filled and a
sixth tried (decision 12).

### 4.2 What a limit rests on

Raising a limit is firmware work, and outside this note. But a limit is rarely one number, and
the run is what shows whether the others followed. For the sessions:

- each holds heap in SRAM, not PSRAM: about 31 KB for an idle shell, 35 KB for an idle SFTP
  session and 73 KB while it transfers ([system.md](../system.md)). The heap is about 370 KB
  on both boards. What the Plus 2 W gains is what its PSRAM took out of the heap: Lua's state,
  `tar`'s buffers, most of ext4's cache;
- lwIP's pools are sized for three: its heap for outgoing data (`MEM_SIZE`), the TCP
  connections (`MEMP_NUM_TCP_PCB`) and the segments (`config/lwipopts.h`);
- chat has four places, the console and three sessions (`CHAT_MAX_PEERS`); the main loop's
  wake has a bit each for eight (`WAKE_SSH_SLOTS`).

## 5. The lanes

A lane is one thread of the harness with its own seed, its own user, its own directory on the
card and its own model of what that directory holds. Lanes never write into each other's
trees, so each can check its files whatever the others did. What they share is the board:
memory, the card, the network and core 0's time.

| # | Lane | What it does | Takes |
|---|---|---|---|
| 1 | File churn | the permissions soak's mix (make, write, append, copy, move, remove, nested directories) with files up to a few MB; lines with four filters; nested `sh` scripts; four background jobs; `tar`, `gzip`, `gunzip`, `unzip`; checksums | SSH session 1 |
| 2 | SFTP bulk | uploads and downloads of several MB, each checked by SHA-256; `scp`; as many open files as the limit allows; now and then the client is killed part way | SSH session 2 |
| 3 | Interactive | keys typed into `edit`, `more`, `watch` and the mail reader at a person's pace, each echo timed; a dropped connection in the middle of a command, then `attach`; rekeys | SSH session 3 |
| 4 | Core 1 | Lua scripts in turn: linear algebra; one that fills its memory limit; one that reads a file lane 1 appends to; `sos.http`; timers. Started in the foreground, with `lua -b` and from `cron`; some stopped part way | core 1 |
| 5 | Outbound | `fetch` and `http` to the harness's HTTPS server: large bodies, slow answers, a connection reset in the middle, TLS 1.3 and 1.2; `timectl sync`, DNS, `ping`; `mail sync` of the test account every 10 to 15 minutes | TLS connections |
| 6 | Inbound, no login | `GET`s from the web server of files lane 1 is rewriting; slow clients that hold its four connections; SSH connections that never log in, or offer a key the board doesn't know; 1400-byte pings 5 times a second | no session |
| 7 | WireGuard | one of the SSH sessions comes through the tunnel; the tunnel is switched off and on now and then | the tunnel |
| 8 | `cron` and chat | every user's `every 1m` entries (a line, a script, a Lua script) until all 16 are used, waiting their turn for the one runner; `wall` between the sessions, every message counted on arrival | the table |
| 9 | Separation | the permissions soak's tries in another user's home and in the system's directories, from whichever user each lane has: all must be refused | rides on 1 to 3 |
| 10 | Monitor | `mem`, `load`, `health`, `sd info`, `dmesg`, `uptime history` every 30 s, as root; the console captured for the whole run when the board is on USB | the console, or root over SSH in a pause between logins |

**Sessions are shared out, not owned.** Three sessions can't hold lanes 1, 2, 3 and 7 and the
monitor all the time, and they shouldn't: §6 wants them to come and go. The harness keeps a
schedule of who has which session for the next few minutes.

**Card jobs don't run beside the lanes.** `sd check` and `sd scan` need the card unmounted and
held ([card-jobs.md](card-jobs.md) §4), which would stop every lane that uses a file. They get
a window of their own every few hours: every lane that uses the card stops, the card is
unmounted, and `sd check` and a part of `sd scan` run on core 1 while what needs no card goes
on (logins, pings, `http` requests into a pipe, the tunnel). Then the card is mounted again. On
a Plus 2 W the check is the full one.

## 6. Churn

Sessions that stay logged in for eight hours leave the heap as it was after the first minute.
Fragmentation comes from blocks of different sizes and lifetimes being taken and freed in
changing order. So at level 3 the lanes come and go, each on its own period, with the seed
deciding who leaves and who arrives next:

- **large blocks that come and go:** a shell (about 31 KB), an SFTP session (35 KB, 73 KB while
  it transfers), a TLS connection (29 to 41 KB), core 1's stack (32 KB, kept for 30 s after a
  script ends), `tar`'s and gzip's buffers;
- **small blocks that stay between them:** `cron` entries added and removed, a detached shell
  with its 4 KB of kept output, an unanswered `mail send` question (8 KB), chat's messages,
  shell history.

## 7. The levels

| Level | What runs | What it is for |
|---|---|---|
| 1 | each lane alone, a few minutes each | the baseline every later figure is compared with; it also shows a broken lane before the long part |
| 2 | normal heavy use: three sessions working, core 1 busy, `cron` running | the figures a person at the board would feel |
| 3 | every lane, every limit of §4 filled, the tries past each limit, the churn of §6 | the torture, held for hours |
| 4 | level 3 with memory held down in steps (`mem hold leave`, `mem hold psram leave`), then with the heap left free only in small pieces (`mem hold holes`) | how much room level 3 really has, and how the board behaves when it is short. A test image only (§12) |

Level 3 is also where the card is filled to root's reserve, once every few hours: the user's
writes must say the card is full, root's must still work, and the fill is removed.

## 8. What is measured

### 8.1 In every sample (30 s) and for every level

- **Throughput:** each lane's rate (SFTP KB/s, file operations a minute, Lua iterations, web
  requests) against its own level 1 figure.
- **Responsiveness:** lane 3's echo times, and `load`'s longest pass of the last minute.
- **Memory:** the heap in use, its top, the free total and the largest free block; the PSRAM
  pool's bytes in use and the count of large requests that went to the heap instead; each
  feature's bytes and peak. All of it is in `mem`.
- **Stack:** core 0's peak, against the 6 KB the measurements hold it to
  ([ext4.md](ext4.md) §9.4). On a release image the peak counts from boot, so it is one figure
  for the run.
- **Refusals:** every operation turned away, by lane and by reason (busy, not enough memory, too
  many sessions, the card is full).
- **The board's own view:** `health`, the card's error counters, new warnings in the log, and
  the reset history.

### 8.2 Fragmentation

A refusal is the last sign of it, not the first.

- **The pauses.** Every 30 minutes the lanes stop where they are, with their sessions open, and
  memory is compared with the first pause. Heap in use that has come back while the largest
  free block has not is fragmentation: small blocks left in the middle of the heap. It fails
  the run though nothing was refused. The limit is decision 10's.
- **The empty pause.** Every few hours everyone logs out, detached shells are ended and `cron`'s
  entries are switched off for a minute. The board should then be as it was after the run's
  first boot: the same bytes in use, within a small margin, and one large free block. What stays
  is a leak or a block nobody frees.
- **Each refusal is classed.** The monitor reads `mem` at once after a "not enough memory".
  Enough free in total and no block large enough is fragmentation. Not enough free at all is a
  shortage: something large is in the heap that belongs in PSRAM. On a Plus 2 W both fail; the
  report says which, because they are mended differently.
- **Level 4's holes** show the same from the other side: what the board refuses, and whether it
  refuses cleanly, with the heap in pieces of a known size.

### 8.3 Drift

Every figure of §8.1 at each pause, against the first pause. Memory that doesn't come back and
throughput that slides over hours fail the run even if nothing breaks.

### 8.4 Room

What the tuning reads (decision 11). For each level, and worst over the level:

- the least heap free, and the smallest largest free block;
- the least PSRAM free, and the largest block the pool could surely give;
- each feature's peak, in the heap and in PSRAM: who holds the heap when it is fullest;
- the longest pass and the echo times, since a limit can be affordable in memory and not in
  core 0's time;
- lwIP's pool, as `mem` shows it.

The report turns the first into plain terms, such as (figures made up for the example): "at
level 3 the heap never had less than 96 KB free, in a block of at least 61 KB: one more shell
(31 KB) fits, one more SFTP transfer (73 KB) doesn't". Level 4 measures the same from the other
side: how much can be held before the first refusal.

## 9. What fails

### 9.1 Hard failures: the run stops

Every lane stops at once, the harness saves `mem`, `health`, `dmesg` and the console's capture,
and the board is left as it is.

- a reset nobody asked for, a watchdog reset, a crash report;
- the card read-only, or a card error counted;
- a file whose contents or listing differ from its lane's model;
- a session that stops answering;
- an access to another user's files that went through;
- a `health` FAIL.

### 9.2 Limits: recorded, and the verdict is FAIL

- on a Plus 2 W at levels 1 to 3, any "not enough memory" (decision 3), and any large request
  that fell back from PSRAM to the heap;
- a main loop pass over its limit, the stack over 6 KB;
- the pauses' checks of §8.2 and §8.3;
- a try past a limit of §4 that wasn't refused, or was refused with anything but its own words;
- a refusal that left something half done: a partial file, a session lost, memory not given
  back.

The pass limit, the throughput floor and decision 10's figure are set after the first runs,
from what they show. Until then the report gives the figures without a verdict on them.

### 9.3 Not failures

- "busy" from a second `tar`, `gunzip` or `fetch`, and the refusals of the tries past a limit:
  counted;
- at level 4, any clean refusal;
- on a Pico 2 W, "not enough memory", if clean (§10).

## 10. The Pico 2 W's profile

The same harness, lanes and checks, with these differences:

| | Pico Plus 2 W | Pico 2 W |
|---|---|---|
| Level 3 | every lane at once | two sessions and one heavy job (a `tar`, a Lua script, a mail sync, an SFTP transfer), taking turns through the lanes |
| "Not enough memory" below level 4 | a failure | counted; a failure only when it isn't clean |
| Left out | nothing | the PSRAM figures, the full `sd check` (the light one runs), Lua's large memory limits |
| Hard failures, the pauses, drift | §9 | the same |

The Pico 2 W's run answers a narrower question: under more than it can hold, does it refuse
cleanly, give everything back, and never go read-only or reset.

## 11. Running it

### 11.1 Where

A workstation that reaches the board over Wi-Fi, with the board on its USB when the console is
wanted (a test image's `mem hold` and `load polls` are the console's). The board's slot is held
for the whole run. The workstation should have little else to do: a load average of 79 once
ended a permissions soak, and this runs about ten clients at once.

### 11.2 Once per board

`torture.py setup`, as root, puts in place what the lanes need, and can be run again:

- the seven users, each with a key the harness makes and keeps outside the repository;
- the archives, the Lua scripts and each user's `public_html` on the card;
- the harness's own root certificate among the board's trusted roots (`tls roots add`), for its
  HTTPS server;
- the web server started; the WireGuard tunnel set up against a peer on the workstation;
- the test mail account, from `~/.config/sos/mail-test.env`. Without that file lane 5 leaves
  mail out.

`torture.py teardown` removes all of it.

### 11.3 The run

```
tools/board/torture.py run --who NAME --board dev-3              # levels 1 to 3, about 12 hours
tools/board/torture.py run --who NAME --board dev-3 --quick      # about 20 minutes
tools/board/torture.py run --who NAME --board dev-3 --level 3 --hours 72
tools/board/torture.py run --who NAME --board dev-3 --level 4    # a test image
tools/board/torture.py run --who NAME --board dev-3 --only sftp,core1
tools/board/torture.py compare OLD-RUN NEW-RUN                   # no board
```

The board's profile comes from its type in `boards.conf`.

| Mode | Length | What it is for |
|---|---|---|
| `--quick` | about 20 minutes | a few minutes at each level: the harness and the setup work, before a night is spent on them |
| the default | about 12 hours | level 1 for 30 minutes, level 2 for an hour, level 3 for the rest, then a last check of every lane's files |
| `--level 3 --hours N` | as asked | the long hold, for drift over days |
| `--level 4` | about 2 hours | the steps of held memory, on a test image |
| `--only` | as asked | one or two lanes: a lane's own faults, or a finding again |

The run starts with a `reboot`, so that every run begins from the same memory, and records the
image's commit and build.

**While it runs:** a line a minute with the level, each lane's rate, the heap and PSRAM in use,
the largest free block, the longest pass and the refusals so far. Ctrl-C ends the run after the
step each lane is in and cleans up; a second ends it at once. A stopped run goes on from its
output directory.

### 11.4 What it leaves

A directory for each run, under `~/sos-soak/` as the permissions soak's:

- `report.md`: the verdict, and for each level the throughput against the baseline, the echo
  times, memory, the stack and the refusals by lane and reason;
- `timeline.log`: every lane's steps and the console, merged, with times. The seed fixes what
  each lane does but not how the lanes fall together, so a failure is read from this, not run
  again from the seed;
- `samples.csv` and `pauses.csv`: the monitor's readings, for charts and for comparing two runs;
- `console.log`, and `state.json` for a run that goes on.

### 11.5 Comparing two runs

`torture.py compare` sets two runs' reports side by side, level by level: throughput, echo
times, the longest pass, the figures of §8.4, the refusals, and what the pauses found. It is
how a regression is found, and how a raised limit is judged.

- Like `tools/board/bench.py compare`, it calls a change real only when it is over a threshold
  and the two runs' samples don't overlap.
- Two runs compare only when they are the same in everything but the image: the board, its
  card, the place and the access point, the seed, the levels and their lengths. `compare` says
  so when they aren't. The seed is fixed unless `--seed` gives another.
- A run on other limits compares too: the limits found (§4.1) head each column, and a lane's
  rate is given for each session as well as in all.

### 11.6 Tuning a limit

To see whether a limit can go up on a Plus 2 W:

1. Run the default on the image as it is, and level 4 on its test build. Read §8.4's part of
   the report: what the heap and the pool had left at level 3, who held them, and how much
   level 4 could hold before the first refusal.
2. If there is room, build an image with the limit raised, and whatever rests on it (§4.2).
3. Run both again on that image.
4. `torture.py compare` the two. The new limit holds when level 3 has no "not enough memory",
   the pauses find nothing, the echo times and the longest pass stay inside their limits, and
   level 4 still has room to hold.
5. Repeat from 2 until it doesn't hold. The limit to ship is one below, or further below by
   the margin you want to keep.

The limits of `core/memlimit.h` need no new image: on a test build `mem limit` changes one
until the next boot, so one image serves a series of runs. `--limit <name>=<value>` sets one
at the start of a run, after the reboot.

**The order** (decision 13): the SSH sessions first, then the TLS connections. They are the
limits a person meets, and the ones that cost the most heap for each one added. The web
server's connections, `cron`'s entries and the open files cost little each and can follow.

**Why one limit at a time:** with two raised together, a run that fails doesn't say which one
did it. Once each has its figure, a last run with all of them raised shows whether they hold
together.

## 12. The image

**Levels 1 to 3 run on a release image as it is shipped.** Everything they read is in it:
`mem` has the heap in use, its top, the largest free block, the PSRAM pool with its count of
requests that fell back, each feature's share and the stack's peak; `load` has the longest pass
of each minute; `health`, `sd info`, `dmesg` and `uptime history` have the rest. All of it can
be read over SSH, so the run doesn't need the console, though it captures it when it can.

That is also the image the result should speak for. A test image has more static data, so a
slightly smaller heap, and more code in the main loop.

**What needs a test image** (`-DSOS_TEST_COMMANDS=ON`):

| What | Why |
|---|---|
| Level 4 | `mem hold` and its forms are test commands, on the console only |
| Which part of the loop made a long pass | `load polls`; `load` gives only the longest pass |
| The stack's peak for each level | `mem stack reset`; a release image counts from boot |

So level 4 is a run of its own on a test image, and a level 3 failure that needs explaining is
run again there. Tuning (§11.6) uses both: the release build for whether a limit holds, the
test build for how much room is left. The harness reads which image it has at the start and
refuses a level the image can't do.

## 13. Not checked

- Whether a detached shell counts toward the three sessions. The schedule of §5 depends on it.
- How the workstation becomes the WireGuard peer, and whether that needs root there.
  `tools/test/wg-interop.py` wasn't read for this note.
- Where a crash report is found after the reset when the console wasn't captured.
- Whether `tools/test/http-test-server.py` can serve TLS 1.2 and 1.3 and misbehave as lane 5
  wants, or needs a server written for this.
- Whether root's `mem` over SSH in the middle of level 3 disturbs what it measures: it needs
  one of the three sessions for a moment, or the console.
- How long the full `sd check` takes on dev-3's card, for the window of §5.
- What else is sized for three sessions besides §4.2's list: that list came from a search for
  the limits' names, not from reading the session code.
- None of the times in §11.3.

## 14. Build plan

| Step | What | Shows |
|---|---|---|
| 1 | the harness's frame: lanes as threads, the session schedule, the limits found at the start (§4.1), the monitor, the pauses, the timeline, the report with §8.4's figures; lanes 1, 2 and 10; levels 1 and 2. A host test with a fake board, as `perm-soak-test.sh` | **two lanes at once on dev-3, with memory compared at the pauses** |
| 2 | lanes 3, 4, 5 and 8, `setup` and `teardown`, the HTTPS server | most of the heap's users running together |
| 3 | lanes 6, 7 and 9, the tries past each limit, the churn, level 3 | **the first night at level 3: how much room today's limits leave on the Plus 2 W** |
| 4 | level 4 on a test image; `--limit` | the room measured, not estimated |
| 5 | `compare` | **a limit raised and judged** (§11.6); a regression found |
| 6 | the refusals' classes, the empty pause, the card fill, the card jobs' window | fragmentation named when it happens |
| 7 | the Pico 2 W's profile, a run on dev-1 | the second board |
| 8 | the limits of §9.2 set; [development.md](../development.md) says how it is run | a verdict without a person reading figures |

Each step is used on a board before the next is written: what the first nights find decides
what is worth measuring. Steps 1 to 5 are what the tuning needs; the rest can wait for it.

## 15. What this changes in other notes

- **development.md:** a section "Board torture run", in step 8.
- **testing.md:** a line under "Soaks" that the run exists and is optional (decision 9), in
  step 8. It adds no rule.
- **The notes whose limits change** when the tuning raises one: [system.md](../system.md)'s
  figures, and the README's "up to 3 sessions at once".
