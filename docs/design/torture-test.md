# A torture test: every feature at once, for hours: design note

> **Since 2026-12-27 (#1185)** a build with a card has no built-in roots: only the approved file on
> the card is trusted, and a board without one trusts no server. Where this note speaks of built-in
> roots it describes the time before; [tls.md](../tls.md) is current.

Status (2026-12-24): **step 1 of §14 is built, and step 2 without its HTTPS lane**
(`tools/board/torture.py`, with `torturelib.py`, the scripts in `torture.d/` and, shared with the
permissions soak, `soaklib.py`); the rest is a design. Step 1's `--quick` run, on the Pico Plus 2 W
with fa8f7aad, passed: 22 minutes, two workers at level 2, no lane's command refused and no wrong
file. That is a short run at a normal load, not yet the torture. Not built, though described below:
lane 5 and `setup`/`teardown` (§11.2), going on from a stopped run's directory (§11), and §9.2's
check that memory is given back after a refusal, which only the pauses show. Detached shells and
the tries past a limit are written for level 3, which can't be chosen yet.

**It is for sizing the limits, not part of the standard tests** (the user, 2026-12-24). Nothing of it
is in the host tests, CI or `pr-ready`, its own test included: that is run by hand after a change to
the harness, with `tools/test/torture-test.sh`. **A long run needs the user's explicit yes each
time**; the 12 and 72 hours below are what the tool is to be able to do, not a plan to do it.

The note came out of a conversation with
the user about how little the boards are stressed today. §2 has what the user decided there:
every decision in it was put to the user and answered. One independent review against the code
is folded in (2026-12-24, five rounds, the last a pass): it changed §4 and §5 most, where the first draft had the
sessions, the shared slots and several limits wrong. §13 lists what is still not checked.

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
  every limit of the firmware's that it can fill (§4.4), for hours, and says how the board held
  up: throughput, responsiveness, memory and what was refused.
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
- **No limit is built into it** (decision 14). The harness runs as much of each kind of work as
  the board in front of it allows, so the load grows by itself when a limit is raised.
- **Not in it:**
  - power cuts, injected card failures and forced Wi-Fi drops (decision 1);
  - `update install`: [ota.md](ota.md) still lists a power cut in `update back`'s rewriting as
    untried, and a test that kills clients at random shouldn't run beside it;
  - `sd format` and `sd probe`, which destroy the card's contents;
  - anything that changes OTP, secure boot, the board's keys or its users: the run uses the
    users a board has (§11.2);
  - writing outside `/home/<user>/torture`. Only `cron` itself does: a refused run of an entry adds a
    line to that user's `cron.log`, as a Lua entry does while core 1 has a script;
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
| 14 | Today's limits in the harness's design | **None is structural.** Three sessions is what the tool is there to raise, so the harness has no such figure of its own and its load scales as a limit grows (§5.1) |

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

Each limit is filled as far as the run can (§4.4), and then one more is tried, which must be
refused cleanly. These are also what the run is there to tune (decision 11). The figures are
today's, the same on both boards but for the last row, and the harness is built around none of
them (decision 14, §4.2). The one it carries is the 30 minutes an idle detached shell is kept.

| Resource | Limit today | Set by | Changed with |
|---|---|---|---|
| SSH sessions, shells and SFTP together | 3 on a Pico 2 W. Ordinary users may hold all but one: the last is kept for root (`ssh_login_admit()`). A user may hold several. 6 on a Plus 2 W: 4 shells, the last of them root's, and 2 SFTP (`ssh_login_admit_kind()`) | `src/ssh/ssh_limits.h` | the source (§4.3) |
| Detached shells | 2. A third shell that drops is ended, with no words, when both kept ones are busy; an idle one (its jobs ended, or only waiting) is freed at once to make room. An idle one is kept 30 minutes | `SOS_SSH_MAX_DETACHED`, `SSH_DETACH_KEEP_US` | a definition at build time; the source |
| Background jobs | 3 a shell (4 with the foreground), 6 on the board; 4 KB of held output a job and 16 KB on the board, past which a job waits. Neither board figure binds a shell's first: every shell may run one job and hold 1 KB whatever the others have, so the board can be over by one a shell. A finished job counts until its notice is shown | `SHELL_JOBS_MAX`, `SOS_JOBS_BG_MAX`, `SHELL_HELD_MAX` | the source |
| Handles open over SFTP, files and directories | 10 on the board and 6 directories, the last 2 of each root's; 2 directories a session | `sftp_fs.c` | the source |
| Files open on the board | 16 files and 32 handles, the last 4 and 8 root's and the system's | `FS_TABLE_ENTRIES`, `FS_HANDLES` | the source |
| Web server connections | 4 served and 2 waiting. A seventh gets no answer until a place frees; one that waits 30 s is reset | `HTTPD_CONNS`, `HTTPD_WAITING` | the source |
| TLS connections | 3, of which people's requests may hold 2: one is kept for time sync | `tls_admit.h` | the source |
| `cron` entries | 16. A user has 4 at most and the users together 12, so 4 are kept for root, who may have any number up to the 16. One task runs at a time; a user's for 10 minutes at most | `CRON_MAX`, `cron.c` | the source |
| Filters in one line | 4 | `PIPE_STAGES_MAX` | the source |
| Users and keys | root and 7 users, 8 keys in all | `core/config.h` | the run adds no user (§11.2) |
| Lua's memory, the paths `tar x` remembers, gzip's window, ext4's cache and budget, the editor's text | per board already (`core/memlimit.h`) | `mem limit` | at run time on a test image, until the next boot; ext4's are read when the card is mounted |

### 4.1 What only one may do at a time

These aren't numbers to raise, but they decide what can run together. A second try is refused
in the words given, and the run counts it without failing (§9.3).

| What | Who shares it | A second one |
|---|---|---|
| The large-job slot (`files/bigjob.h`) | `tar` in both directions, `gzip`, `gunzip`, `zcat`, `unzip`, `fetch`, `man install`, `mail send`: one on the board | is refused as busy |
| Core 1 | a Lua script or a card job | a script is refused; so is a `cron` entry that starts one: it isn't kept for later |
| Mail | a mail command while it works on an account: one on the board, and a sync may take 15 minutes. The mail reader holds nothing while it waits for a key, `mail list` holds nothing, nor does a `mail send` question left open | is refused as busy; in the reader, the key says so |
| People's TLS connections | `fetch`, `http`, `sos.http`, mail, `tls roots add`: two | "too many HTTP requests at once" |
| A time sync | `timectl sync` and the board's own | "a sync is already running" |
| The card, while a card job has it | everything that opens a file | "the card is in use by" the job. A card unmounted by hand says it was unmounted by `sd unmount` |

### 4.2 The harness finds the limits

The harness doesn't carry §4's figures. At the start of a run it opens sessions, connections
and entries of each kind until the board refuses one, as a user and as root, since their shares
differ. It writes what it found at the top of the report, and sizes its work from that (§5.1).
An image built with five sessions is then run as it is, with more work going at once
(decisions 12 and 14).

Some limits are only found from the right state:

- **the board's background jobs,** from shells that each have a job already, since a shell's
  first always goes through; the same for the try past it (§9.2);
- **the detached shells,** while the kept ones each have a job running, since an idle one gives
  its place up. Only in a run with level 3: the search takes every place other people's dropped
  connections have, for a moment;
- **the sessions.** With root's held and a worker in every other, one more connection is
  refused before any login, as "all N SSH sessions are in use", which isn't counted below. With
  a session free, a user past the users' share is refused as a failed login (the client's
  "Permission denied"), with "the last session is kept for root" in the log. That one is
  counted below. It happens only while root holds no session, so this try is made at the
  start, before the monitor logs in, and the monitor reads the log's line once it has.
  Where shells and SFTP have places of their own, the shell past the users' share logs in and is
  told "the last shell session is kept for root"; SFTP's places are then found the same way, with
  one shell closed, as the login itself is refused once users hold all their sessions.

**Two figures the harness does carry,** because finding them by trying costs a lockout or half
an hour: the rule about failed connections below, and the 30 minutes an idle detached shell is
kept. Both are read from the source's constants when the harness is written, and a run that
meets either sooner than expected says so.

Finding them must not lock the harness out. An address whose SSH connections end without a
login 30 times within 60 s of the first gets no new connection until it has stayed away for
60 s, and one that ends while every session is in use counts twice (`SSH_PENALTY_*`,
`pico-sshd/server.c`; [remote-access.md](../remote-access.md)). A login refused because the
last session is root's is such a connection; so is one of the harness's own logins that fails
for any reason, or that a newer connection pushed out while every session was in use. A refusal
because all sessions are in use is not. So the harness keeps one count of such endings for each
address it connects from (the workstation's, and the tunnel's for lane 7), across all its
lanes, and holds each under 10 in any 60 s.

### 4.3 What the session limit rests on

Raising a limit is firmware work, and outside this note. But a limit is rarely one number, and
the run is what shows whether the others followed. For the sessions, from the session code:

- **Memory.** Each session holds heap in SRAM: about 27 KB for an idle shell, 35 KB for an idle
  SFTP session and 73 KB while it transfers, 23 KB on a Plus 2 W, whose PSRAM holds the large
  buffers ([system.md](../system.md)). With its four shells open and two transfers running, a
  Plus 2 W had 160 KB of SRAM free, 132 KB of it in one piece (dev-3, 2026-12-24). With work in
  every session (level 2, `--quick`, 17 minutes) it came down to 92 KB, the largest piece to
  14 KB: 29 of 132 Lua starts by hand, 2 of `cron`'s and 10 `gzip` and `tar czf` runs were
  refused for memory, and nothing else went wrong. The heap is
  about 370 KB on both boards. What the Plus 2 W gains is what its PSRAM took out of the heap:
  Lua's state, `tar`'s buffers, most of ext4's cache.
- **The tables follow** `src/ssh/ssh_limits.h` (since the Plus 2 W has six sessions): `sshd.c`
  asserts that three shells (the console's, its password shell while a command is held, and
  `cron`'s runner), the SSH shells and the detached ones fit `SHELL_MAX_SHELLS` (8, on a Plus 2 W
  9), and that chat has a place for each shell (`CHAT_MAX_PEERS`, 4 and 5). `SHELL_MAX_SHELLS`
  also sizes `rm`'s table. `ping` has a run for each shell and a script (5 and 6).
- **lwIP** (`config/lwipopts.h`) follows too: `MEMP_NUM_TCP_PCB` counts the sessions, as many
  connections opening and those being refused, two more for each session; `MEM_SIZE` counts
  the sessions' outgoing data, and the share of connections that haven't logged in comes out
  of the same heap. The listen backlog is the session count.
- **What doesn't grow with the sessions:** the SFTP handles (10, and 6 directories at 2 a
  session), the files and handles of §4, the background jobs (6) and their held output (16 KB),
  the logger's one rate for all shells.
- **Chosen for three:** the Plus 2 W's default for a script's memory in SRAM
  (`core/memlimit.h`), and `tests/test_ssh_login.c`'s three slots.
- **What follows by itself:** the main loop's wake bits (eight) and the users' share (all but
  one).

So the first image with four sessions is a change to the source, not only the option. That is
the firmware's side. The harness needs none (§5.1).

### 4.4 What the run doesn't fill

- **The SFTP handles and the board's open files:** OpenSSH's client holds few handles at a
  time, and no lane opens 16 files (§13).
- **The users' 12 `cron` entries:** two users have 8 between them. Root adds entries until the
  table's 16 are used, so the table is filled; the users' share is filled only when the run is
  given a third user.
- **The users and keys:** the run adds none.

## 5. The lanes

A lane is a kind of work. A worker is one running copy of a lane: a thread of the harness with
its own seed, one of the run's users, a directory of its own in that user's home, and a model
of what that directory holds. Workers never write into each other's trees, so each can check
its files whatever the others did, and a user can have any number of them. What they share is
the board: memory, the card, the network, core 0's time, and the slots of §4 and §4.1.

| # | Lane | What it does | Needs |
|---|---|---|---|
| 1 | File churn | the permissions soak's mix (make, write, append, copy, move, remove, nested directories) with files up to a few MB; lines with as many filters as the board takes; nested `sh` scripts; background jobs; `tar`, `gzip`, `gunzip`, `unzip`; checksums | a user's shell |
| 2 | SFTP bulk | uploads and downloads of several MB, each checked by SHA-256; `scp`; now and then the client is killed part way | a user's SFTP session |
| 3 | Interactive | keys typed into `edit`, `more`, `watch` and the mail reader at a person's pace, each echo timed; a dropped connection in the middle of a command, then `attach`; rekeys | a user's shell |
| 4 | Core 1 | Lua scripts in turn: linear algebra; one that fills its own memory limit; one that reads a file a lane 1 worker of the same user appends to; `sos.http`; timers. Started in the foreground, with `lua -b` and from `cron`; some stopped part way | a user's shell to start one; `lua -b` goes on without it |
| 5 | Outbound | `fetch` and `http` to the harness's HTTPS server (§11.2): large bodies, slow answers, a connection reset in the middle, TLS 1.3 and 1.2; `ping` and DNS; `timectl sync`; `mail sync` of an account on the board every 10 to 15 minutes | a user's shell; a long `fetch` goes on in the background |
| 6 | Inbound, no login | `GET`s from the web server of files a lane 1 worker is rewriting; slow clients that hold every place the server has, served and waiting; 1400-byte pings 5 times a second; SSH connections that never log in, or offer a key the board doesn't know, inside §4.2's count | no session |
| 7 | WireGuard | one of the sessions comes through the tunnel. The tunnel is switched off and on at most once an hour, with no session on it: each switch writes the flash store | whichever session is on it |
| 8 | `cron` and chat | each user's entries up to the user's share and root's up to the table's end, `every 1m` (a line, a script, a Lua script), waiting their turn for the one runner; `wall` between the sessions, counted at the sessions that are at a prompt | a shell to set them; they run with none |
| 9 | Separation | the permissions soak's tries in another user's home and in the system's directories, from whichever user each worker has: all must be refused | rides on 1 to 3 |
| 10 | Monitor | `mem`, `load`, `health`, `sd info`, `wifi stats`, `uptime` and the log's new lines every 30 s; the console captured for the whole run when the board is on USB | root's session |

The mail work of lanes 3 and 5 runs as the user who owns the account `--mail` names: accounts
are each user's own.

### 5.1 Filling what the board allows

The harness holds a pool for each thing it counted at the start (§4.2): the sessions users may
hold, the detached shells, the background jobs, the web server's places, people's TLS
connections, `cron`'s entries, the filters a line takes. It keeps every pool full, with workers
drawn from the lanes by the seed. No figure of §4 is written into it but the two §4.2 names
(decision 14):

- **Root's session is the monitor's,** for the whole run. It is the one users can't have, so
  it takes nothing from the workers, and it is a session held. Root's `cron` entries and root's
  part of the card fill are typed there too.
- **Every session users may hold has a worker in it,** from lanes 1 to 5 and 8, changed every
  few minutes. With today's three sessions that is two workers at a time; an image with six
  runs five, say two file churns, two SFTP transfers and an interactive one. Where SFTP has
  places of its own (the Plus 2 W's 2), its lane fills those and the others take turns in the
  shells'.
- **Work goes on after its worker has left,** which is how more runs than there are sessions.
  A worker starts long work in the background, as many jobs as a shell and the board allow,
  with their output sent to files (a job waits once its 4 KB of held output is full), and drops
  its connection. The shell is kept, detached, with its jobs running, for as many shells as the
  board keeps. The worker takes it up again with `attach` while a job still runs: a kept shell
  whose jobs have ended gives its place to the next that drops, and is freed after 30 minutes
  anyway. Workers of one user log in with one key and so see each other's kept shells: a worker
  attaches to the one whose command is its own, by its number. `cron`'s entries and `lua -b`
  need no session at all.
- **What only one may have doesn't grow** (§4.1). More sessions bring more of the work those
  don't bind: file churn without archives, SFTP, typing, pipes, pings, plain requests. That is
  also what more people on a real board would bring.

With today's limits, one moment at level 3 looks like this: root's session sampling; two users'
sessions with two workers; two detached shells with background jobs, one of them holding the
large-job slot; a script on core 1; `cron` starting a task every minute; the web server's six
places taken; the tunnel up; pings and connections that don't log in arriving.

The report gives each lane's rate for one worker and for all of them, so a run at three
sessions and a run at six can be set side by side (§11.5).

### 5.2 Taking turns at what only one may have

The harness holds a token of its own for each row of §4.1, so two workers don't both expect the
large-job slot or core 1. A `fetch` keeps every `tar` and `gzip` out for as long as it runs, and
a mail sync makes the mail reader's keys say busy; the tokens give each its time. Now and then
a worker tries without the token, on purpose: that try must be refused in §4.1's words. A
`cron` entry that starts a Lua script while lane 4 has core 1 is refused and logged, which is
counted, not failed.

Each worker says, for every line it sends, which outcomes it expects. An outcome it expected is
counted; anything else goes to §9. So the script that fills its own memory limit and says "not
enough memory" is that script's limit reached, not the board short of memory.

### 5.3 Windows

Two things stop the other work, so they get a time of their own every few hours:

- **Card jobs.** `sd check` and `sd scan` need the card unmounted and held
  ([card-jobs.md](card-jobs.md) §4), and `sd unmount` is refused while any file is open. So
  first every worker's work on the card ends, the background jobs of the detached shells
  included, not only what the sessions have in the foreground. Root then starts each job in
  the background (`&`), so the monitor goes on sampling. Everything that uses the card stays
  stopped; so do `http` and `fetch` (the
  harness's root certificate is on the card, and without the card only the built-in roots are
  trusted) and the web server's clients (it answers 503). What needs no card goes on: the
  sessions, pings, the tunnel, chat, and between the two jobs a `lua -e` script of root's,
  typed in the monitor's session: with no card only root may start Lua, so a user's try is an
  expected refusal then. The log's files can't be read meanwhile, so the monitor
  has only `dmesg`'s 4 KB for the window. On a Plus 2 W the check is the full one, which falls
  back to the light one when its tables don't fit the PSRAM pool in one piece: the run says
  which ran.
- **The card fill.** Below root's reserve every user's write is refused, and so are `cron`'s
  log and a mail sync. One user fills the card as the permissions soak does, root still writes,
  the fill is removed. Meanwhile "the card is full" is an expected outcome for every worker. The
  fill is skipped, and the report says so, when the card has more free than a limit (the
  soak's is 8 GB): filling a large card takes too long.

## 6. Churn

Sessions that stay logged in for eight hours leave the heap as it was after the first minute.
Fragmentation comes from blocks of different sizes and lifetimes being taken and freed in
changing order. So at level 3 the lanes come and go, each on its own period, with the seed
deciding who leaves and who arrives next:

- **large blocks that come and go:** a shell (about 27 KB), an SFTP session (35 KB; while it
  transfers 73 KB, on a Plus 2 W 23 KB), a TLS connection (it starts only with 64 KB free, and
  wants 29 to 41 KB of it in one block for its two buffers), core 1's stack (32 KB, kept for 30 s after a script ends),
  `tar`'s and gzip's buffers;
- **small blocks that stay between them:** `cron` entries added and removed, a detached shell
  with its 4 KB of kept output, an unanswered `mail send` question (8 KB), chat's messages,
  shell history.

## 7. The levels

| Level | What runs | What it is for |
|---|---|---|
| 1 | each lane alone, a few minutes each | the baseline every later figure is compared with; it also shows a broken lane before the long part |
| 2 | normal heavy use: a worker in every session, core 1 busy, `cron` running; no detached shells, no tries past a limit | the figures the people at the board would feel |
| 3 | every lane, every limit the run can fill (§4.4), the tries past each limit and past §4.1's slots, the churn of §6, the windows of §5.3 | the torture, held for hours |
| 4 | level 3 with memory held down in steps (`mem hold leave`, `mem hold psram leave`), then with the heap left free only in small pieces (`mem hold holes`) | how much room level 3 really has, and how the board behaves when it is short. A test image only (§12) |

## 8. What is measured

### 8.1 In every sample (30 s) and for every level

- **Throughput:** each lane's rate (SFTP KB/s, file operations a minute, Lua iterations, web
  requests), for one worker and for all of them, against its own level 1 figure.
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
(27 KB) fits, one more SFTP transfer (73 KB) fits only in several pieces". The largest block
counts as well as the total: something that wants its memory in one piece, as a TLS connection
does, is refused long before the total runs out. Level 4 measures the same from the other
side: how much can be held before the first refusal.

### 8.5 The cost of one line (not built)

`time <line>` is to say more than how long a line took (#1014, #1015, #1016, not built when this
was written): the processor time of each core, the KB read and written on the card and sent and
received on the network, and the most heap in use, each on a line of its own (`cpu:`, `card:`,
`net:`, `heap:`) below today's `time: 1.234 s`, in fixed units, a line left out when its figure
is 0. A rate depends on the Wi-Fi and on what else runs; these depend mostly on the firmware.

- **Level 1:** the lanes whose commands are typed (1 and 4 to begin with) put `time` before each
  line, and the report gives the cost of one operation, or of one MB where the line moves data.
  SFTP, the web server and the tunnel aren't typed, so they have no such figure.
- **Level 3:** the processor time only, and the same at level 2: the card's and the network's KB of
  a line are the same whatever else runs, so level 1 has them already. How the heap figure tells a
  line's own memory from what else runs wasn't settled when this was written (#1016), so it is
  read only where a lane runs alone.
- **The answer is read without the time's lines,** so what a lane expects of a line stays as it
  is. A script's lines can't be timed (`man time`): the `sh` that runs it is.
- **An image without the new lines** gives the elapsed time only: the harness reads what is
  there, the report leaves the rest out, and nothing fails for it.

## 9. What fails

Every lane names the outcomes it expects of each line it sends (§5.2). What follows is about
the others.

### 9.1 Hard failures: the run stops

Every lane stops at once, the harness saves `mem`, `health`, `uptime`, the log and the console's
capture, and leaves its files on the board for a look. Nothing of it goes on running there: its `cron`
entries, its script on core 1, its detached `tail -f` shells and open programs are ended, since the next person's
work would be measured beside them. A shell whose connection broke by itself looks like a person's, so the
report only names it. `uptime` prints a crash's report in any shell; the
detailed record is cleared at the boot after, so it is saved before anything restarts the board.

- a reset nobody asked for, a watchdog reset, a crash report;
- the card read-only, or a card error counted;
- a file whose contents or listing differ from its lane's model;
- a session that stops answering, when nothing the harness did explains it;
- an access to another user's files that went through;
- a `health` FAIL. The `heap` row is the exception at level 4 and on a Pico 2 W: it fails
  under 16 KB free, which held memory and that board's load bring about by design. There it is
  counted.

One more thing ends a run, and it is no verdict on the board: the harness finding itself
refused under §4.2's rule. That is the harness's own failure, and the run ends as "couldn't
run".

### 9.2 Limits: recorded, and the verdict is FAIL

- on a Plus 2 W below level 4, any "not enough memory" the board gives that a lane didn't
  cause on purpose (decision 3), and any large request that fell back from PSRAM to the heap;
- a main loop pass over its limit, the stack over 6 KB;
- the pauses' checks of §8.2 and §8.3;
- a try past a limit of §4 or a slot of §4.1 that went through, or that was refused in other
  words than its own (for the session past the users' share, the log's line), each tried from
  the state §4.2 names. A limit with no words is checked
  by what happens: a shell that drops while every kept one is busy is gone; a web connection
  past the last waiting place gets no answer while the places are held;
- a refusal that left something half done: a partial file, a session lost, memory not given
  back.

The pass limit, the throughput floor and decision 10's figure are set after the first runs,
from what they show. Until then the report gives the figures without a verdict on them.

### 9.3 Not failures: counted

- the refusals of the tries past a limit, and of §4.1's slots: busy, a script already running,
  a mail command already running, too many requests, a sync already running;
- "the card is full" during the fill; during the card jobs' window (§5.3), §4.1's words for the
  card; for root's script "core 1 is running" the job, and for a user's the refusal of §5.3;
- a `wall` not shown at a session inside a full-screen program, which holds messages until it
  ends and keeps the last 16;
- at level 4, any clean refusal;
- on a Pico 2 W, "not enough memory", if clean (§10).

## 10. The Pico 2 W's profile

The same harness, lanes and checks, with these differences:

| | Pico Plus 2 W | Pico 2 W |
|---|---|---|
| Level 3 | every pool full (§5.1) | a worker in every session and one heavy job at a time (a `tar`, a Lua script, a mail sync, an SFTP transfer), taking turns through the lanes; no detached shells with jobs |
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
have little else to do: a load average of 79 once ended a permissions soak, and this runs a
client for every session and connection the board allows.

### 11.2 Once per board

The run changes as little of the board as it can, and adds no user: a board's configuration
holds seven users and eight keys in all, and a removed user's number isn't given out again.

**What you provide:**

- **Two users on the board, and root,** each with a key on the workstation: `--users`, by
  default the permissions soak's `jmartinez` and `claude`. Two are enough at any session limit:
  a user may hold several sessions, and each worker has a directory of its own. A third user
  only lets the users' share of `cron` be filled (§4.4).
- **A mail account already on the board,** belonging to one of the run's users:
  `--mail <account>`, as `stack-measure.py` takes one. The harness never reads
  `~/.config/sos/mail-test.env`: that file is `mail-test.py`'s alone. Without `--mail`, lane 5
  leaves mail out.
- **A WireGuard peer for the board,** on the workstation or beside it, and `wg setup` done
  with it. A kernel interface on the workstation needs root there. Without a tunnel that is
  up, lane 7 is left out.
- **A place for the harness's HTTPS server that the board can reach, and a name for it that the
  board resolves:** the board refuses TLS to a bare address. The workstation itself may not do. One
  that is a virtual machine behind NAT, as today's is, reaches the boards, but they can't open a
  connection to it: that needs a port forwarded on its host, or a server elsewhere.
- **Your yes to a test root in the board's trusted roots,** for lane 5: while it is there, whoever
  holds its key can pass for any HTTPS site to that board.

**What `torture.py setup` does,** and can do again:

- as each user, puts the archives, the Lua scripts and the user's `public_html` in that user's
  home: a page is served only when everything from the home down is the user's own;
- as root, makes the harness's own root and server certificates and keeps them outside the
  repository, keeps a copy of the card's file of extra roots as it was, and adds its root with
  `tls roots add <name>:<port>` against its own server, which sends the root with its chain.
  That needs the board's clock set and the file already there approved, and asks for a "yes";
- as root, switches the web server on with `httpd on`, which lasts across the run's reboot.

**What `torture.py teardown` does:** removes the files; puts the roots' file back as it was
and has it approved again (`tls roots approve`, root's in any shell), or, on a board that had
no such file, removes it and gives `tls roots forget`; and sets `httpd` back to what it was.

### 11.3 The run

```
tools/board/torture.py run --who NAME --board dev-3              # levels 1 to 3, about 12 hours: ask first
tools/board/torture.py run --who NAME --board dev-3 --quick      # about 25 minutes
tools/board/torture.py run --who NAME --board dev-3 --level 3 --hours 72    # ask first
tools/board/torture.py run --who NAME --board dev-3 --level 4    # a test image
tools/board/torture.py run --who NAME --board dev-3 --only sftp,core1
tools/board/torture.py compare OLD-RUN NEW-RUN                   # no board
```

The board's profile comes from its type in `boards.conf`.

| Mode | Length | What it is for |
|---|---|---|
| `--quick` | about 25 minutes | a few minutes at each level the image can run: the harness and the setup work, before a night is spent on them |
| the default | about 12 hours | level 1 for 30 minutes, level 2 for an hour, level 3 for the rest, then a last check of every lane's files. Until level 3 is built: levels 1 and 2, about 2 hours |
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
- The processor time and the card's KB of one operation (§8.5) stand side by side as well. They
  depend little on the Wi-Fi, so they show a regression that a rate hides. When only one of the
  two images has them, `compare` says so and leaves them out.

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
it can be read from root's SSH session (the log and its files are root's; the rest is open to
any user), so the run doesn't need the console, though it captures it when it can.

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
- Whether the console, which locks after 10 idle minutes, still shows the log's lines while
  locked: its capture over a whole run depends on it.
- A userspace WireGuard peer that needs no root on the workstation. `tools/test/wg-interop.py`
  is no help: it runs the protocol code on the host inside a network namespace, which can't
  reach a board.
- Filling the SFTP handles and the board's open files (§4.4): OpenSSH's client holds few at a
  time, and the board tools use only Python's standard library. Not covered until a client that
  holds several is written.
- `sd check &` on a board: the manual names `&` for `sd scan`, and the code has no refusal for
  the check in the background, but it wasn't tried.
- None of the times in §11.3.

**Looked up by the review, for whoever builds it:**

- A detached shell takes no session: it has no slot (`sshd.c`). It does count among the shells
  of §4.3, and `attach` replaces the caller's shell, so it takes no session either.
- Root's `mem` over SSH needs a session, and root's is the one users can't have: it costs one
  idle shell, about 27 KB, for the whole run. That is why the monitor holds it (§5.1).
- Card jobs are root's in any shell by the code (`sdcard.c`), though
  [card-jobs.md](card-jobs.md)'s decision 7 still says the console. §5.3 relies on the code.

## 14. Build plan

| Step | What | Shows |
|---|---|---|
| 1 | the harness's frame: workers as threads, the pools sized from the limits found at the start, within the count of failed connections (§4.2, §5.1), the tokens and each line's expected outcomes (§5.2), the monitor on root's session, the pauses, the timeline, the report with §8.4's figures; lanes 1, 2 and 10; levels 1 and 2. Its own test with a fake board, `tools/test/torture-test.sh`, run by hand: not in the host tests, CI or `pr-ready` | **two lanes at once on dev-3, with memory compared at the pauses** |
| 2 | lanes 3, 4 and 8, and detached shells with background jobs (built); lane 5 with `setup` and `teardown` and the HTTPS server (waits for the user, §11.2) | most of the heap's users running together |
| 3 | lanes 6, 7 and 9, the tries past each limit, the churn, level 3 | **the first night at level 3: how much room today's limits leave on the Plus 2 W** |
| 4 | level 4 on a test image; `--limit` | the room measured, not estimated |
| 5 | `compare` | **a limit raised and judged** (§11.6); a regression found |
| any, from 2 on | the cost of one line (§8.5), once `time` says it on `main`; no step waits for it, and `compare` takes it in with step 5 or after | what an operation costs, whatever the Wi-Fi does |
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
