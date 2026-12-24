# A torture test: every feature at once, for hours: design note

Status (2026-12-24): **a design; nothing of it is built.** It came out of a conversation with
the user about how little the boards are stressed today. §2 has what the user decided there:
every decision in it was put to the user and answered. One independent review against the code
is folded in (2026-12-24): it changed §4 and §5 most, where the first draft had the sessions,
the shared slots and several limits wrong. §13 lists what is still not checked.

## 1. The goal, and what is not in it

Today's long runs each load one area, one step at a time, and were run once or twice:

- the ext4 soak ([ext4.md](ext4.md) §9.7): 8 hours on dev-3, one command after another, with
  an injected reset (`sd fault reboot`) every 30 minutes;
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
     web connections and the rest (§4) are the same on both boards, and the user expects the
     Plus 2 W has room for more. The run says how much room is left at the limits a board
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
  - anything that changes OTP, secure boot, the board's keys or its users: the run uses the
    users a board has (§11.2);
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
| 12 | How the harness knows a board's limits | **It finds them at the start,** by trying until it is refused (§4.2), so an image with a limit raised needs no change to the harness |
| 13 | Which limit is tuned first | **The SSH sessions,** then the TLS connections (§11.6): the ones a person meets, and the ones that cost the most heap |

## 3. What exists to build on

| Piece | What it gives |
|---|---|
| `tools/board/boardio.py` | SSH and console sessions, the board's address, the slot checks. A command is a line typed into a logged-in shell: SOS has no exec channel |
| `tools/board/lock.sh` | the board's slot, held for the whole run with a note that says so |
| `tools/board/perm-soak.py` | a model of a user's tree on the host, the planner of file operations from a seed, the refused-access tries, the health reader, the card fill, state for a resumed run, Ctrl-C handling |
| `tools/board/stack-measure.py` | background traffic: a repeated SFTP upload and large pings; and `--mail <account>`, a mail account already on the board |
| `tools/board/echo-latency.py` | typing into an interactive session and timing each echo |
| `tools/board/bench.py` | timed operations per feature (`bench.d/`), and `compare`: a change is real when it is over a threshold and the samples don't overlap |
| `tools/test/http-test-server.py` | plain HTTP, `GET` only: lengths, chunks, a close and a reset part way. Enough for `fetch http://`; the `http` command takes only `https://`, so **the HTTPS server is new** |

The parts of `perm-soak.py` that the lanes share move into a module both import; the soak keeps
working as it does.

## 4. The limits the test fills

Each limit is filled, and then one more is tried, which must be refused cleanly. These are also
what the run is there to tune (decision 11). The figures are today's, the same on both boards
but for the last row.

| Resource | Limit today | Set by | Changed with |
|---|---|---|---|
| SSH sessions, shells and SFTP together | 3, of which **ordinary users may hold 2**: the last is kept for root (`ssh_login_admit()`) | `SOS_SSH_MAX_SESSIONS` | a build option, and the source (§4.3) |
| Detached shells | 2; a third shell that drops is ended, with no words | `SOS_SSH_MAX_DETACHED` | a definition at build time |
| Background jobs | 3 a shell (4 with the foreground), 6 on the board, 16 KB of their held output on the board | `SHELL_JOBS_MAX`, `SOS_JOBS_BG_MAX`, `SHELL_HELD_MAX` | the source |
| Handles open over SFTP, files and directories | 10 on the board and 6 directories, the last 2 of each root's; 2 directories a session | `sftp_fs.c` | the source |
| Files open on the board | 16 files and 32 handles, the last 4 and 8 root's and the system's | `FS_TABLE_ENTRIES`, `FS_HANDLES` | the source |
| Web server connections | 4 served and 2 waiting; one more is reset | `HTTPD_CONNS`, `HTTPD_WAITING` | the source |
| TLS connections | 3, of which people's requests may hold 2: one is kept for time sync | `tls_admit.h` | the source |
| `cron` entries | 16: 4 a user, 12 for the users together, 4 always root's. One task runs at a time; a user's for 10 minutes at most | `CRON_MAX`, `man cron` | the source |
| Filters in one line | 4 | `PIPE_STAGES_MAX` | the source |
| Users and keys | root and 7 users, 8 keys in all | `core/config.h` | **not filled:** the run adds no user (§11.2) |
| Lua's memory, the paths `tar x` remembers, gzip's window, ext4's cache and budget, the editor's text | per board already (`core/memlimit.h`) | `mem limit` | at run time on a test image, until the next boot; ext4's are read when the card is mounted |

### 4.1 What only one may do at a time

These aren't numbers to raise, but they decide what can run together. A second try is refused
in the words given, and the run counts it without failing (§9.3).

| What | Who shares it | A second one |
|---|---|---|
| The large-job slot (`files/bigjob.h`) | `tar` in both directions, `gzip`, `gunzip`, `zcat`, `unzip`, `fetch`, `man install`, `mail send`: one on the board | is refused as busy |
| Core 1 | a Lua script or a card job | a script is refused; so is a `cron` entry that starts one: it isn't kept for later |
| Mail | every mail command: one on the board, and a sync may take 15 minutes | is refused |
| People's TLS connections | `fetch`, `http`, `sos.http`, mail, `tls roots add`: two | "too many HTTP requests at once" |
| A time sync | `timectl sync` and the board's own | "a sync is already running" |
| The card, while a card job has it | everything that opens a file | has no card |

### 4.2 The harness finds the limits

The harness doesn't carry §4's figures. At the start of a run it opens sessions, connections
and entries of each kind until the board refuses one, as a user and as root, since their shares
differ. It writes what it found at the top of the report. An image built with five sessions is
then run as it is (decision 12).

Finding them must not lock the harness out. An address whose SSH connections end without a
login 30 times in 60 s gets no new connection until it has stayed away for 60 s, and one that
ends while every session is in use counts twice (`SSH_PENALTY_*`, `pico-sshd/server.c`;
[remote-access.md](../remote-access.md)). A login refused because the last session is root's
is such a connection. A refusal because all sessions are in use is not. Every lane comes from
the workstation's one address, so the harness keeps one count of such endings for all of them,
and holds it under 10 a minute.

### 4.3 What the session limit rests on

Raising a limit is firmware work, and outside this note. But a limit is rarely one number, and
the run is what shows whether the others followed. For the sessions, from the session code:

- **Memory.** Each session holds heap in SRAM, not PSRAM: about 31 KB for an idle shell, 35 KB
  for an idle SFTP session and 73 KB while it transfers ([system.md](../system.md)). The heap is
  about 370 KB on both boards. What the Plus 2 W gains is what its PSRAM took out of the heap:
  Lua's state, `tar`'s buffers, most of ext4's cache.
- **The option alone doesn't build.** `sshd.c` asserts that the console's three shells, the
  sessions and the detached shells fit `SHELL_MAX_SHELLS`, which is exactly full today
  (3 + 3 + 2 = 8), and that chat has a place for each (`CHAT_MAX_PEERS`, 4). `SHELL_MAX_SHELLS`
  also sizes `rm`'s table.
- **lwIP** (`config/lwipopts.h`): `MEMP_NUM_TCP_PCB` counts three sessions, two connections
  being refused and three opening, so a session more wants about two more; `MEM_SIZE` counts
  three sessions' outgoing data, and the share of connections that haven't logged in comes out
  of the same heap. The listen backlog is the session count.
- **What doesn't grow with the sessions:** the SFTP handles (10, and 6 directories at 2 a
  session), the files and handles of §4, the background jobs (6) and their held output (16 KB),
  the logger's one rate for all shells, `ping`'s five runs ("a shell each and a Lua").
- **Chosen for three:** the Plus 2 W's default for a script's memory in SRAM
  (`core/memlimit.h`), and `tests/test_ssh_login.c`'s three slots.
- **What follows by itself:** the main loop's wake bits (eight) and the users' share (all but
  one).

So the first image with four sessions is a small change to the source, not only the option.

## 5. The lanes

A lane is one thread of the harness with its own seed, its own user, its own directory on the
card and its own model of what that directory holds. Lanes never write into each other's
trees, so each can check its files whatever the others did. What they share is the board:
memory, the card, the network, core 0's time, and the slots of §4 and §4.1.

| # | Lane | What it does | Needs |
|---|---|---|---|
| 1 | File churn | the permissions soak's mix (make, write, append, copy, move, remove, nested directories) with files up to a few MB; lines with four filters; nested `sh` scripts; three background jobs; `tar`, `gzip`, `gunzip`, `unzip`; checksums | a user's shell |
| 2 | SFTP bulk | uploads and downloads of several MB, each checked by SHA-256; `scp`; now and then the client is killed part way | a user's SFTP session |
| 3 | Interactive | keys typed into `edit`, `more`, `watch` and the mail reader at a person's pace, each echo timed; a dropped connection in the middle of a command, then `attach`; rekeys | a user's shell |
| 4 | Core 1 | Lua scripts in turn: linear algebra; one that fills its own memory limit; one that reads a file its user's lane 1 appends to; `sos.http`; timers. Started in the foreground, with `lua -b` and from `cron`; some stopped part way | a user's shell to start one; `lua -b` goes on without it |
| 5 | Outbound | `fetch` and `http` to the harness's HTTPS server (§11.2): large bodies, slow answers, a connection reset in the middle, TLS 1.3 and 1.2; `ping` and DNS; `timectl sync`; `mail sync` of an account on the board every 10 to 15 minutes | a user's shell; a long `fetch` goes on in the background |
| 6 | Inbound, no login | `GET`s from the web server of files lane 1 is rewriting; slow clients that hold its four connections and its two waiting places; 1400-byte pings 5 times a second; SSH connections that never log in, or offer a key the board doesn't know, inside §4.2's count | no session |
| 7 | WireGuard | one of the sessions comes through the tunnel. The tunnel is switched off and on at most once an hour, with no session on it: each switch writes the flash store | whichever session is on it |
| 8 | `cron` and chat | each user's four `every 1m` entries and root's four (a line, a script, a Lua script), waiting their turn for the one runner; `wall` between the sessions, counted at the sessions that are at a prompt | a shell to set them; they run with none |
| 9 | Separation | the permissions soak's tries in another user's home and in the system's directories, from whichever user each lane has: all must be refused | rides on 1 to 3 |
| 10 | Monitor | `mem`, `load`, `health`, `sd info`, `wifi stats`, `uptime` and the log's new lines every 30 s; the console captured for the whole run when the board is on USB | root's session |

### 5.1 Who has a session

Six lanes type commands (1 to 5 and 8) and the users have two sessions between them. So the
lanes take turns, which §6 wants anyway:

- **Root's session is the monitor's,** for the whole run. It is the session users can't have,
  so it displaces no lane, and it is a third session held, which is the limit filled. Root's
  four `cron` entries and root's file work at the card fill are typed there too.
- **The two users' sessions follow a schedule** from the seed: which lane has which for the
  next few minutes.
- **Work goes on after its lane has left.** A lane starts long work in the background (three
  jobs a shell, six on the board) and drops its connection: the shell is kept, detached, with
  its jobs running, and the lane takes it up again with `attach` to read what they said. Two
  shells can be kept that way. `cron`'s entries and `lua -b` need no session at all.

At level 3 one moment then looks like this: root's session sampling; two users' sessions in two
of lanes 1 to 5; two detached shells with background jobs, one of them holding the large-job
slot; a script on core 1; `cron` starting a task every minute; the web server's six places
taken; the tunnel up; pings and connections that don't log in arriving.

### 5.2 Taking turns at what only one may have

The harness holds a token of its own for each row of §4.1, so two lanes don't both expect the
large-job slot, core 1 or mail. Lane 5's `fetch` keeps lane 1's `tar` and `gzip` out for as long
as it runs, and lane 3's mail reader keeps lane 5's sync out; the schedule gives each its time.
Now and then a lane tries without the token, on purpose: that try must be refused in §4.1's
words. A `cron` entry that starts a Lua script while lane 4 has core 1 is refused and logged,
which is counted, not failed.

Each lane says, for every line it sends, which outcomes it expects. An outcome it expected is
counted; anything else goes to §9. So the script that fills its own memory limit and says "not
enough memory" is that script's limit reached, not the board short of memory.

### 5.3 Windows

Two things stop the other lanes, so they get a time of their own every few hours:

- **Card jobs.** `sd check` and `sd scan` need the card unmounted and held
  ([card-jobs.md](card-jobs.md) §4). Every lane that uses the card stops; so do `http` and
  `fetch` (the harness's root certificate is on the card, and without the card only the
  built-in roots are trusted) and the web server's clients (it answers 503). What needs no card
  goes on: the sessions, pings, the tunnel, chat, a script that opens no file after `sd check`
  has given core 1 back. On a Plus 2 W the check is the full one, which falls back to the light
  one when its tables don't fit the PSRAM pool in one piece: the run says which ran.
- **The card fill.** Below root's reserve every user's write is refused, and so are `cron`'s
  log and a mail sync. One user fills the card as the permissions soak does, root still writes,
  the fill is removed. Meanwhile "the card is full" is an expected outcome in every lane. The
  fill is skipped, and the report says so, when the card has more free than a limit (the
  soak's is 8 GB): filling a large card takes too long.

## 6. Churn

Sessions that stay logged in for eight hours leave the heap as it was after the first minute.
Fragmentation comes from blocks of different sizes and lifetimes being taken and freed in
changing order. So at level 3 the lanes come and go, each on its own period, with the seed
deciding who leaves and who arrives next:

- **large blocks that come and go:** a shell (about 31 KB), an SFTP session (35 KB, 73 KB while
  it transfers), a TLS connection (it starts only with 64 KB free, and wants 29 to 41 KB of it
  in one block for its two buffers), core 1's stack (32 KB, kept for 30 s after a script ends),
  `tar`'s and gzip's buffers;
- **small blocks that stay between them:** `cron` entries added and removed, a detached shell
  with its 4 KB of kept output, an unanswered `mail send` question (8 KB), chat's messages,
  shell history.

## 7. The levels

| Level | What runs | What it is for |
|---|---|---|
| 1 | each lane alone, a few minutes each | the baseline every later figure is compared with; it also shows a broken lane before the long part |
| 2 | normal heavy use: root's session and the two users' working, core 1 busy, `cron` running | the figures a person at the board would feel |
| 3 | every lane, every limit of §4 filled, the tries past each limit and past §4.1's slots, the churn of §6, the windows of §5.3 | the torture, held for hours |
| 4 | level 3 with memory held down in steps (`mem hold leave`, `mem hold psram leave`), then with the heap left free only in small pieces (`mem hold holes`) | how much room level 3 really has, and how the board behaves when it is short. A test image only (§12) |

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
- **The network's pools:** lwIP's heap is in `mem`; its packet, segment and connection pools are
  in `wifi stats` and the `net-pools` row of `health`.
- **The board's own view:** `health`, the card's error counters, the reset history, and new
  warnings in the log. The log's memory holds about 25 lines, which a busy 30 s can pass, so
  the monitor reads the log's files on the card as well as `dmesg`.

### 8.2 Fragmentation

A refusal is the last sign of it, not the first.

- **The pauses.** Every 30 minutes the lanes stop where they are, with their sessions open, and
  memory is compared with the first pause. Heap in use that has come back while the largest
  free block has not is fragmentation: small blocks left in the middle of the heap. It fails
  the run though nothing was refused. The limit is decision 10's.
- **The empty pause.** Every few hours every user logs out, detached shells are ended and
  `cron`'s entries are switched off, for two minutes: chat keeps its messages for 60 s after
  its last use and core 1's stack stays for 30 s. The board should then be as it was at the
  run's first reading, taken in the same state: root's session open, the web server and the
  tunnel on. The same bytes in use, within a small margin, and one large free block. What stays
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
- lwIP's heap and pools at their fullest (§8.1).

The report turns the first into plain terms, such as (figures made up for the example): "at
level 3 the heap never had less than 96 KB free, in a block of at least 61 KB: one more shell
(31 KB) fits, one more SFTP transfer (73 KB) doesn't". Level 4 measures the same from the other
side: how much can be held before the first refusal.

## 9. What fails

Every lane names the outcomes it expects of each line it sends (§5.2). What follows is about
the others.

### 9.1 Hard failures: the run stops

Every lane stops at once, the harness saves `mem`, `health`, `uptime`, the log and the console's
capture, and the board is left as it is. `uptime` prints a crash's report in any shell; the
detailed record is cleared at the boot after, so it is saved before anything restarts the board.

- a reset nobody asked for, a watchdog reset, a crash report;
- the card read-only, or a card error counted;
- a file whose contents or listing differ from its lane's model;
- a session that stops answering, when nothing the harness did explains it (the address
  refused under §4.2's rule is the harness's own fault, and ends the run as "couldn't run");
- an access to another user's files that went through;
- a `health` FAIL. The `heap` row is the exception at level 4 and on a Pico 2 W: it fails
  under 16 KB free, which held memory and that board's load bring about by design. There it is
  counted.

### 9.2 Limits: recorded, and the verdict is FAIL

- on a Plus 2 W below level 4, any "not enough memory" the board gives that a lane didn't
  cause on purpose (decision 3), and any large request that fell back from PSRAM to the heap;
- a main loop pass over its limit, the stack over 6 KB;
- the pauses' checks of §8.2 and §8.3;
- a try past a limit of §4 or a slot of §4.1 that went through, or that was refused in other
  words than its own. A limit with no words is checked by what happens: the third dropped
  shell is gone, the seventh web connection is reset;
- a refusal that left something half done: a partial file, a session lost, memory not given
  back.

The pass limit, the throughput floor and decision 10's figure are set after the first runs,
from what they show. Until then the report gives the figures without a verdict on them.

### 9.3 Not failures: counted

- the refusals of the tries past a limit, and of §4.1's slots: busy, a script already running,
  a mail command already running, too many requests, a sync already running;
- "the card is full" during the fill, and no card during a card job (§5.3);
- a `wall` not shown at a session inside a full-screen program, which holds messages until it
  ends and keeps the last 16;
- at level 4, any clean refusal;
- on a Pico 2 W, "not enough memory", if clean (§10).

## 10. The Pico 2 W's profile

The same harness, lanes and checks, with these differences:

| | Pico Plus 2 W | Pico 2 W |
|---|---|---|
| Level 3 | every lane at once (§5.1) | root's session, the users' two and one heavy job (a `tar`, a Lua script, a mail sync, an SFTP transfer), taking turns through the lanes; no detached shells with jobs |
| "Not enough memory" below level 4 | a failure | counted; a failure only when it isn't clean |
| Left out | nothing | the PSRAM figures, the full `sd check` (the light one runs), Lua's large memory limits |
| Hard failures, the pauses, drift | §9 | the same |

The Pico 2 W's run answers a narrower question: under more than it can hold, does it refuse
cleanly, give everything back, and never go read-only or reset.

## 11. Running it

### 11.1 Where

A workstation that reaches the board over Wi-Fi, with the board on its USB when the console is
wanted: for its capture, and for level 4, where the held memory can refuse a new login, so
`mem hold` is typed on the console ([development.md](../development.md), "Test commands:
running the heap short"). The board's slot is held for the whole run. The workstation should
have little else to do: a load average of 79 once ended a permissions soak, and this runs about
ten clients at once.

### 11.2 Once per board

The run changes as little of the board as it can, and adds no user: a board's configuration
holds seven users and eight keys in all, and a removed user's number isn't given out again.

**What you provide:**

- **Two users on the board, and root,** each with a key on the workstation: `--users`, by
  default the permissions soak's `jmartinez` and `claude`. A third user adds a third tree,
  not a third session.
- **A mail account already on the board,** belonging to the user whose lane syncs it:
  `--mail <account>`, as `stack-measure.py` takes one. The harness never reads
  `~/.config/sos/mail-test.env`: that file is `mail-test.py`'s alone. Without `--mail`, lane 5
  leaves mail out.
- **A WireGuard peer for the board,** on the workstation or beside it, and `wg setup` done
  with it. A kernel interface on the workstation needs root there. Without a tunnel that is
  up, lane 7 is left out.
- **A name for the workstation that the board resolves.** The board refuses TLS to a bare
  address, so the harness's HTTPS server needs a name and a certificate for it.

**What `torture.py setup` does,** as root, and can do again:

- puts the archives, the Lua scripts and each user's `public_html` on the card;
- makes the harness's own root and server certificates, keeps them outside the repository,
  keeps a copy of the card's file of extra roots as it was, and adds its root (`tls roots add`);
- switches the web server on with `httpd on`, which lasts across the run's reboot.

**What `torture.py teardown` does:** removes the files, puts the roots' file back as it was
and has it approved again, and sets `httpd` back to what it was.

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
| `--quick` | about 20 minutes | a few minutes at each level the image can run: the harness and the setup work, before a night is spent on them |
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
- A run on other limits compares too: the limits found (§4.2) head each column, and a lane's
  rate is given for each session as well as in all.

### 11.6 Tuning a limit

To see whether a limit can go up on a Plus 2 W:

1. Run the default on the image as it is, and level 4 on its test build. Read §8.4's part of
   the report: what the heap and the pool had left at level 3, who held them, and how much
   level 4 could hold before the first refusal.
2. If there is room, build an image with the limit raised, and whatever rests on it (§4.3).
3. Run both again on that image.
4. `torture.py compare` the two. The new limit holds when level 3 has no "not enough memory",
   the pauses find nothing, the echo times and the longest pass stay inside their limits, and
   level 4 still has room to hold.
5. Repeat from 2 until it doesn't hold. The limit to ship is one below, or further below by
   the margin you want to keep.

The limits of `core/memlimit.h` need no new image: on a test build `mem limit` changes one
until the next boot, so one image serves a series of runs. `--limit <name>=<value>` sets one
at the start of a run, after the reboot; ext4's cache and budget are read when the card is
mounted, so the card is mounted again after those. Such a series runs levels 1 to 3 on a test
build: compare its runs with each other, never with a release build's
([development.md](../development.md): a test build at the defaults isn't a release build).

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
of each minute; `health`, `sd info`, `wifi stats`, `uptime` and the log have the rest. All of
it can be read from root's SSH session (only `dmesg` needs root), so the run doesn't need the
console, though it captures it when it can.

That is also the image the result should speak for. A test image has more static data, so a
slightly smaller heap, and more code in the main loop.

**What needs a test image** (`-DSOS_TEST_COMMANDS=ON`):

| What | Why |
|---|---|
| Level 4 | `mem hold` and its forms are test commands. They are root's in any shell; the run types them on the console, because a login can fail while memory is held |
| Which part of the loop made a long pass | `load polls`, root's; `load` gives only the longest pass |
| The stack's peak for each level | `mem stack reset`, root's; a release image counts from boot |

So level 4 is a run of its own on a test image, and a level 3 failure that needs explaining is
run again there. Tuning (§11.6) uses both: the release build for whether a limit holds, the
test build for how much room is left. The harness reads which image it has at the start and
refuses a level the image can't do.

## 13. Not checked

- How long the full `sd check` takes on dev-3's card, for the window of §5.3. card-jobs.md has
  only an estimate.
- How long the fill takes, and so the free space above which it is skipped.
- Whether `tls roots approve`, which teardown needs, can be given over SSH or only on the
  console.
- Whether the console, which locks after 10 idle minutes, still shows the log's lines while
  locked: its capture over a whole run depends on it.
- A userspace WireGuard peer that needs no root on the workstation. `tools/test/wg-interop.py`
  is no help: it runs the protocol code on the host inside a network namespace, which can't
  reach a board.
- Filling the SFTP handles: OpenSSH's client holds few at a time, and the board tools use
  only Python's standard library. Not covered until a client that holds several is written.
- None of the times in §11.3.

**Looked up by the review, for whoever builds it:**

- A detached shell takes no session: it has no slot (`sshd.c`). It does count among the shells
  of §4.3, and `attach` replaces the caller's shell, so it takes no session either.
- Root's `mem` over SSH needs a session, and root's is the one users can't have: it costs one
  idle shell, about 31 KB, for the whole run. That is why the monitor holds it (§5.1).

## 14. Build plan

| Step | What | Shows |
|---|---|---|
| 1 | the harness's frame: lanes as threads, the session schedule and the tokens (§5.1, §5.2), each line's expected outcomes, the limits found at the start within the count of failed connections (§4.2), the monitor on root's session, the pauses, the timeline, the report with §8.4's figures; lanes 1, 2 and 10; levels 1 and 2. A host test with a fake board, as `perm-soak-test.sh` | **two lanes at once on dev-3, with memory compared at the pauses** |
| 2 | lanes 3, 4, 5 and 8, detached shells with background jobs, `setup` and `teardown`, the HTTPS server | most of the heap's users running together |
| 3 | lanes 6, 7 and 9, the tries past each limit, the churn, level 3 | **the first night at level 3: how much room today's limits leave on the Plus 2 W** |
| 4 | level 4 on a test image; `--limit` | the room measured, not estimated |
| 5 | `compare` | **a limit raised and judged** (§11.6); a regression found |
| 6 | the refusals' classes, the empty pause, the windows of §5.3 | fragmentation named when it happens |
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
