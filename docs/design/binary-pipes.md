# Binary data through pipes: design note for #320

Status (2026-11-29): done. Reviewer's reviews are folded in (tar's start-time sniff, bigjob's
owner, draining past a file stage, `>` and the `.part` rules, the 32 KB ring cap, phase 0). All
of §9 is decided (the user, 2026-11-29), each as recommended. Phase 0 (§3's two fixes) is #339;
phase 1 (the plumbing, `sha*sum` of a pipe, `fetch -`), phase 2 (`gunzip`, `zcat`, `gzip` on a
pipe, `-c`), phase 3 (`tar t`/`tar x` from a pipe) and phase 4 (`tar c` to the output) are #343,
#345, #347 and #350. Where phase 1 differs from the text below (the commands start from the last
to the first, §2; messages under `| more` join the pager's text, §5), the code is the reference
and those paragraphs say so.

Follow-ups, all done:
- #363 (#365): `tar cv` with the archive as the output sends its names to the terminal.
- #364 (#367, #369, #373, and the fix #380): every command's messages are stderr, and a failing
  command calls `shell_job_failed()`. The drain rule of §6 now also covers `q` in the pager (the
  user's choice) and a full 32 KB capture, whenever a tee or `>` comes before the stage that
  stops. A chain's own refusals (`unknown command`, `not in a pipeline`) stay out of a `>` file.
- #336 (#378): Lua reads a pipe with `sos.stdin.read([n])` and `sos.stdin.lines()` (§8);
  `lua -b`, `ps`, `stop` and the prompt refuse a pipe.
- #385 (#390): `sha*sum -c` reads its list from a pipe.
- #388: the two board checks passed on dev-1.
- Two programs in a line, and a program with a full screen at its end: [native.md](native.md) §13.2.

Parked: #387 (readers decoding straight from the ring), under the `memory-saving` label.
Nothing else is open (checked 2026-12-16).

Issue: #320. Builds on
[shell-pipes.md](shell-pipes.md) (#182: filters on the producer's call stack, one job per
shell), [shell-quoting.md](shell-quoting.md) (#199: `>`, `>>`, words) and
[terminal-sink.md](terminal-sink.md) (#267: the dot filter sits only at `term_out()`).

Proposal in one paragraph: **a command after a `|` reads the pipe by pulling from a stdin
(option B), and the line, not each command, is the shell's one job.** The line's job steps
each command in turn, left to right, and a 4 KB ring sits between two commands. The filters
(`grep`, `head`, `tail`, `wc`, `tee`) and the `>` sink stay as they are: synchronous, on the
call stack of whatever writes into them. The gzip, tar and checksum jobs change in one place
each, where they call `f_read()` today. Messages from a command move off the byte stream to
the terminal (a stderr), so `fetch <url> - | gunzip | tar x` carries only the archive's bytes.
Bytes between stages and into files stay exact, and the #267 filter still applies only at the
terminal.

Target lines, in the order the phases (§7) make them work:

```
cat firmware.bin | sha256sum
fetch https://example.org/x.bin - | sha256sum
fetch https://example.org/x.tar.gz - | gunzip | tar x
fetch https://example.org/x.tar.gz - | tar x          (tar finds the gzip itself, as tar xf does)
dmesg | gzip > dmesg.gz
tar c dir | gzip > dir.tar.gz
tar c dir | sha256sum
```

## 1. What exists

- **The plumbing carries bytes.** Producers write `(buf, len)` through `shell_write()` →
  `write_out()` ([shell_core.c](../../src/shell/shell_core.c)). A filter's `write()` takes
  bytes and a length ([pipe.h](../../src/shell/pipe.h)). `>` is a quiet `tee` and writes what
  it gets. `cat f.gz > g.gz` is an exact copy today.
- **Only the filters read a pipe.** They are functions run inside `write_out()`, on the
  producer's stack. `grep` cuts lines at `PIPE_LINE_MAX` (512 B) for matching. `head`, `tail`,
  `wc` and `tee` pass bytes as they come.
- **One job per shell.** `sh->job.fn` is one `shell_job_fn`; `poll_job()` steps it once per
  main-loop pass. With `| more` the pager steps the producer itself (`shell_pipe_feed()`).
- **Back-pressure is `shell_write_space()`.** It returns the SSH ring's room (capped at a 2 KB
  budget a pass), 1024 on the console and 1024 into the pager's capture. `cat`, `zcat`, `tar t`,
  `http`, Lua's `drain()` and `ls` honour it. The filters and `>` don't add any: `>` writes to
  the card synchronously, and `shell_write_space()` then still reports the *terminal's* room,
  which has nothing to do with the file.
- **The consumers are pull-shaped jobs.** `gunzip`/`zcat`/`gzip` ([gzip.c](../../src/files/gzip.c)),
  `tar t`/`tar x` ([tar.c](../../src/files/tar.c)) and `sha*sum`
  ([sums.c](../../src/files/sums.c)) each run `advance()` for up to `STEP_US` (20 ms) a step:
  4 KB from `f_read()`, decode or hash, write. Each reads its input in exactly one function
  (`advance()`'s read in gzip.c, `refill()` in tar.c, `hash_some()` in sums.c). The decoders
  under them (`gz_feed()`, `tar_feed()`) already take input in pieces of any size.
- **Outputs go through a `.part`.** `gunzip`, `gzip`, `tar x` (each file), `tar c` and `fetch`
  write `<name>.part` and put it in place with `files_install_part()` only on success. Ctrl-C,
  an error or the session's end deletes the `.part`.
- **`fetch` writes only to the card.** It pulls the body with `http_read()`, and the TLS layer
  reopens the TCP window only as data is taken (`tcp_recved()` in tls.c). Nothing of the body
  runs inside lwIP's receive callback; a slow card already slows the server down.
- **One big job at a time.** `fetch`, `gunzip`/`gzip`/`zcat` and `tar` each call
  `bigjob_try_begin()` ([bigjob.h](../../src/files/bigjob.h)); a second one in any shell is
  refused with `busy: ...`.
- **Messages share the stream.** There is no stderr (shell-pipes.md §4). `cat: x: no such file`
  goes through `grep` like any other output. Harmless for text, fatal for binary: `fetch`'s
  `-> <url>` redirect line would land in the middle of a gzip stream.

## 2. How a command reads a pipe (question 1)

### Option A: the command is a stage

`gunzip`, `tar` and `sha256sum` get a `pipe_filter_t` each, as `grep` has: `write(buf, len)`
is called inside the producer's `shell_write()`, and does the work there.

| Cost | A on the RP2350 |
|---|---|
| Stack | The producer's frame at its write call, plus the whole consumer chain, on core 0's 8 KB stack (`SOS_CORE0_STACK_SIZE`), which interrupts share. Measured with `-fstack-usage` on today's debug build: `fetch_step` 24 B and `write_out()` 16 B are cheap, but `shell_printf()` is 276 B and `ls`'s `shell_list_dir()` 664 B, and tar x's deepest path (`start_entry()` 672 B + `tar_name_clean()` 808 B, or `files_install_part()` 600 B + `f_rename()` 296 B) is about 2 KB. So A adds up to ~1 KB to the deepest stack today. Tight, but not what decides it. |
| RAM | Least. A stage needs no input buffer, since the producer hands it bytes: gunzip needs only its 4 KB output buffer and zlib's 40 KB; tar x drops its 4 KB read buffer. |
| Time | **Unbounded per call.** One 4 KB write into `gunzip` can inflate to 4 MB (deflate's limit is about 1032:1). Written to the card at gunzip's measured 180 KB/s, that is ~23 s inside one `shell_write()`: the 8 s watchdog resets the chip. Card writes alone (an SD card's busy time, up to ~250 ms) stretch the producer's 20 ms step. A stage can't wait, so it can't pace its own output by the next stage's room either. |
| Code churn | Each consumer gets a second front end. The jobs are pull loops (read, decode, write); A turns them inside out: `write()` must decode everything it was given before it returns. gzip.c's and tar.c's `advance()` state machines would be split into a push path and the existing file path: roughly 150 to 250 lines changed in each of gzip.c and tar.c, 60 in sums.c. |

A works for `sha256sum` alone: hashing 4 KB is bounded (about 6 ms on the SHA-256 block,
9 ms in software, from the 10 MB timings in archives.md) and emits nothing until the end. It
fails for `gunzip` and `tar x`. Making it work means letting `write()` take only part of its
input and continuing later from the shell's loop: a step function and a buffer per stage, which
is option B's machinery under another name.

### Option B: commands pull from a stdin

A command that reads a pipe stays a command, run as a job as today. Its stdin is a ring that
the command before it writes into; its stdout is the next ring, or the line's filters and sink
when it is last.

```
fetch url - ──► ring (4 KB) ──► gunzip ──► ring (4 KB) ──► tar x ──► [filters] ──► sink
   step 1                        step 2                    step 3
```

The line is one job (`sh->job.fn` = the line's step). Each pass it steps every command once, in
order: the producer first, then each consumer. While command *k* runs, `shell_write()` goes to
ring *k*, `shell_write_space()` returns ring *k*'s room, and the new call `shell_read_in()`
takes from ring *k−1*:

```c
// The bytes the command before this one wrote: up to `len` into `buf`. > 0: bytes; 0: none yet
// (return from the step and come back next pass); SHELL_IN_END: the input ended cleanly;
// SHELL_IN_FAILED: the command before failed or was stopped (§6).
int shell_read_in(shell_t *sh, void *buf, size_t len);
// Is there a pipe into this command? The counterpart of shell_output_piped().
bool shell_input_piped(const shell_t *sh);
```

| Cost | B on the RP2350 |
|---|---|
| Stack | Unchanged from today. Each command's step is called by the line's step, from `poll_job()`, as it is now; nothing nests inside another command's write. The last command's output goes through the filters exactly as today. The line's step adds one small frame (~32 B). |
| RAM | A ring per pair of commands: 4 KB each, on `HEAP_EDIT`. `fetch - \| gunzip \| tar x` has two: 8 KB. The consumers keep their 4 KB read buffers (they copy out of the ring), so B costs ~16 KB more than A on that line. If that matters later, a peek/take call lets a consumer decode straight from the ring and drop its own buffer. A ring after a producer that isn't a job (`dmesg`, `echo`) grows to take its whole output, up to 32 KB (`SHELL_PIPE_MAX`, as `\| more`'s capture), since such a producer writes everything before any consumer runs. Past 32 KB it is not cut silently, as `more`'s capture is: that would be data loss for a binary consumer. The rest is dropped, the producer is said to have failed (`<command>: output over 32 KB for a pipe`), and the consumer gets `SHELL_IN_FAILED` (§6). `dmesg` is at most 4 KB, but `log history` or a Lua print loop can exceed 32 KB. |
| Time | Bounded, as each job is today: every command does at most `STEP_US` of work a pass and waits when its output ring is full (`zcat`'s branch of `put_out()` already does this against the terminal). A gzip bomb only fills rings and makes many steps. |
| Code churn | Small in the consumers. gzip.c and sums.c read their input in one place each (`advance()`, `hash_some()`; sums.c's other read is `-c`'s list, which stays files-only). It becomes a source that is either the file or `shell_read_in()`, and "nothing yet" returns from the step (about 30–50 lines each). tar.c reads in two places: `refill()`, and the command's start-time sniff of the first 4 KB for gzip and its heap check, which moves into the step with a pipe (see "Starting a line" below): about 60–80 lines. The output side of gzip and tar gains a "to stdout" branch beside the `.part` (gzip.c's `zcat` branch is that branch already). The shell carries most of it: command stages in `pipe_open()`, the rings, the line's step, routing by stage, and the end and error rules of §6, about 300–400 lines in pipe.c and shell_core.c, with host tests in test_pipe.c and test_shell_line.c. |

### Recommendation: B

B's costs are a few KB of heap and work in the shell; A's are a watchdog reset on a gzip bomb
and every consumer rewritten twice. B also keeps the gzip/tar/sha jobs as the single
implementation for files and pipes, and matches how people already think about Unix pipes. It
is the "job per stage" that shell-pipes.md §7 set aside "until a consumer is itself a
long-running program reading a stream". These consumers are such programs.

What B does *not* change:

- **The filters stay synchronous.** `grep`, `head`, `tail`, `wc`, `tee`, `>` and `more` run
  on the call stack of the command whose output they take, as in shell-pipes.md. They may sit
  between two commands (`fetch url - | tee x.tgz | tar x`): they then feed the ring. A
  filter's flush at `end()` (`tail`'s up to 4 KB) may overfill the ring once; the ring grows
  by that much rather than making `end()` wait.
- **One job per shell, as seen from outside.** `shell_poll()`, Ctrl-C, `shell_end()`,
  `shell_busy()`, typed-ahead input and the pager's stepping see one job: the line's.
  `shell_run_job()` called by a command while the line starts attaches the step to that
  command's stage rather than to the shell.
- **Only commands marked as readers read a pipe.** A command entry gains a flag,
  `SHELL_STDIN`. After a `|`, a word that is a filter opens a filter; a command with the flag
  opens a command stage; anything else is refused before anything runs (`ls: doesn't read a
  pipe`). At most three commands in a line (two rings), as `PIPE_STAGES_MAX` bounds the
  filters.
- **Terminal input is never a stdin.** `gzip` with no file and no pipe prints its usage; it
  doesn't wait for typed data (§9, decision 6).

### Starting a line, and the heap

All commands of a line start when the line runs, each with its usual checks (paths, `-f`, the
heap). Built in phase 1: they start from the last to the first, so a reader's checks (its
options, its heap, its paths) run before the producer has done anything, and a producer that
isn't a job (`dmesg`) writes into a ring whose reader is ready. If one refuses, the ones already
started are cancelled silently and the line has done nothing.

One exception: **`tar t`/`tar x` can't know at start whether a piped archive is gzipped.**
With a file, tar reads the first 4 KB in the command itself (tar.c, after `f_open()`), sets
`j->gz` from the magic bytes, and checks `GZ_HEAP + HEAP_KEEP` before the job exists. With a
pipe, the ring is empty when the line starts, because the producer hasn't run. So, with a pipe
in:

- at start, tar checks its worst case (its job plus `GZ_HEAP`, plus `HEAP_KEEP`) and refuses
  then if it doesn't fit, so a line that can't fit fails before anything runs;
- the sniff moves into the step, at the first bytes. If the heap has shrunk since (another
  shell took some) and `gz_init()` fails or the check fails, that is a §6 failure in the middle
  of the line: `tar: not enough memory ...`, the commands before it are cancelled, and nothing
  is on the card, since tar hasn't created a file yet.

The check at start is not a reservation: nothing is allocated for the gzip case until the bytes
show it is one.

**One big line.** `bigjob` today admits one big job across all shells, and it has no owner:
`bigjob_try_begin(name)` takes the slot, and `bigjob_end()` frees it, whoever calls it. Each
command calls `bigjob_end()` when its own job ends (fetch.c, gzip.c, tar.c, tar_create.c). In a
line, that breaks two ways: `gunzip`'s `bigjob_try_begin()` would be refused by `fetch`'s slot
in the same line, and when `fetch` finishes first, its `bigjob_end()` would free the slot while
`gunzip` and `tar` still hold ~70 KB, admitting another shell's `fetch`.

The API gains an owner and a count:

```c
// Start the job `name` for `owner` (the shell). NULL if it may run: the slot was free, or
// `owner` holds it already (its count goes up). Else the name the slot's holder gave first.
const char *bigjob_try_begin(const char *name, const void *owner);
// One of `owner`'s jobs ended: the slot is freed when its count reaches 0.
void bigjob_end(const void *owner);
```

Each command passes its shell, so the commands of one line share the slot, and it is released
when the last of them ends. Every existing call site changes by one argument. A refused command
reports the first command of the holding line (`busy: fetch is running in another shell`), and
`BIGJOB_BUSY_FMT` stays true, since the same shell is never refused. Each command's heap check
still runs at its own start, so later commands see what earlier ones took, and `HEAP_KEEP`
(64 KB) stays free once for the line. Approximate peaks, from the figures in archives.md:

| Line | Heap while running |
|---|---|
| `cat f \| sha256sum` | 0.5 + 4 (ring) + 4.5 ≈ 9 KB |
| `fetch url - \| gunzip \| tar x` | fetch 10 (+ TLS, ~64 KB at the handshake) + 4 + gunzip 50 + 4 + tar x 22 ≈ 90 KB + TLS |
| `fetch url - \| tar x` | fetch 10 (+ TLS) + 4 + tar x with its own inflate 62 ≈ 76 KB + TLS |
| `tar c dir \| gzip > dir.tar.gz` | tar c ~15 + 4 + gzip 64 + tee 0.6 ≈ 84 KB |

The heap is ~345 KB, and an SSH session takes up to ~100 KB while transferring, so these fit
with one session busy. `tar x` already finds a gzip stream by its first bytes; the man page will
say that `| gunzip |` before it only costs heap.

## 3. Back-pressure (question 2)

**The rule under B: a command writes only what the next ring has room for, and reads only as
much as it can pass on.** Each ring's room is that command's `shell_write_space()`. The last
command's space is the sink's, as today.

Take `fetch https://.../x.tar.gz - | gunzip | tar x`, and a card that stalls for 300 ms while
`tar x` writes a file:

1. `tar x`'s step blocks in `f_write()` for 300 ms. Nothing else runs on core 0 meanwhile, as
   today when `tar xf` meets the same stall. Its input ring stops draining.
2. `gunzip` finds its output ring full (`shell_write_space()` 0), keeps its 4 KB decoded
   buffer, and returns from its step without reading.
3. `fetch` finds its output ring full and doesn't call `http_read()`. The decrypted bytes stay
   in wolfSSL, the encrypted ones in tls.c's receive ring, and `tcp_recved()` isn't called. The
   advertised TCP window shrinks to 0 and the server waits, probing the zero window. This is
   the path a slow card already takes with `fetch` to a file. Servers keep a zero-window
   connection open for minutes, far longer than any card stall. Nothing of tar's work runs in
   lwIP's receive callback, under A or B: the body is pulled.
4. When `tar x` catches up, the rings drain in the same pass order, `fetch` reads again and
   the window reopens.

`fetch`'s change for this: when its output is piped, it reads at most
`min(shell_write_space(), 4 KB)` per call and writes it straight on, instead of filling its
4 KB buffer for a card write.

**`tee` and `>`.** They stay synchronous and add no back-pressure of their own: a card stall
in `tee` stalls the command that writes into it, as today. Two small fixes ride along. They
don't depend on the rest, so they are their own small PR (phase 0, §7), board-tested apart from
the plumbing:

- `shell_write_space()` with a file at the end of the line and no terminal output (a `>` sink)
  returns a fixed 4 KB rather than the terminal's room. Today `cat big > f` over SSH slows down
  when the client is slow to read, though nothing is being sent to it.
- **The one-second sync (#222) is driven by writes.** When a stream stalls, for example the server
  pausing, the last second of written data stays unsynced until the next write, and `ls` keeps
  showing `being written` (over FatFs, before ext4 phase 4: over ext4 a file has its date from the
  start, and `ls` shows no such word). The line's step gives each `tee`/`>` stage a tick each pass
  (in phase 0, from `poll_job()`, while a pipeline with a file stage is pending), which calls
  `files_sync_if_due()` if anything was written since the last sync. A stalled stream is then on
  the card within a second, as a flowing one is. The `.part` writers (`gunzip`, `tar x`, `fetch`)
  sync on their own writes as before; a stalled `.part` is deleted if the line fails, so it needs
  no tick.

## 4. Binary output aimed at the terminal (question 4)

`shell_output_piped()` is true when the output goes into a pipe, a `>` file or the pager's
capture: SOS's counterpart of `!isatty(1)`.

Proposal: **commands whose output is binary refuse to write it to the terminal.** `gzip` writing
to stdout (`gzip` with no file and a pipe in, or `gzip -c <file>`) and `tar c` without `f`
check `shell_output_piped()` before they start and refuse:

```
gzip: compressed data not written to the terminal; use > <file> or | <command>
tar: an archive is not written to the terminal; use > <file>, | <command> or f <archive>
```

No `-f` override: on SOS the terminal shows controls as `.` since #267, so forced output would
be unreadable and useless anyway. `zcat` and `gunzip -c` stay allowed, as on Unix: decompressed
data is often text, and when it isn't, the #267 filter keeps the terminal safe. `fetch <url> -`
to the terminal is allowed for the same reason (a web page).

How this sits with the #267 filter: the refusal is the first line of defence, for the commands
known to make binary; the filter is the safety net for everything else (`cat x.bin`, `zcat` of
a binary). The filter is unchanged and still applies only at `term_out()`. The `| more` capture
counts as piped, as `less` isn't a tty on Unix: `tar c dir | more` pages dots, which is odd but
harmless, and refusing it would need a second notion of "piped".

## 5. Messages leave the stream: a stderr

A binary stream can't carry the command's own messages. `fetch -`'s redirect lines and summary,
`gunzip`'s `trailing zeros` note, `tar c`'s `skipped` lines and every error message would
corrupt the next command's input.

`shell_eprintf()` (named in shell-pipes.md §4 as a later step) becomes needed now:

```c
// A message, not output: straight to the terminal (through term_out(), so filtered), never into
// the line's pipe or a > file. Without a pipeline, the same as shell_printf().
void shell_eprintf(shell_t *sh, const char *fmt, ...);
```

- The commands this work touches (`fetch`, `gzip`/`gunzip`/`zcat`, `tar`, `sha*sum`) move
  their messages to it in the phase that touches them. Other commands keep `shell_printf()` for
  now: their messages are text in text pipes, and moving them is mechanical and can follow.
- Under `| more`, messages join the pager's text where they happen (built in phase 1, in
  place of holding them until the pager leaves): what a command says while it runs is read
  with its output, as `2>&1` would show it on Unix, and nothing is drawn over the pager.
- `tar t`'s listing and `sha256sum`'s `<hex>  <name>` lines are output, not messages, and stay
  on stdout so they can be piped and filtered.

## 6. Errors in the middle of a stream (question 5)

Unix gives each process an exit status and a SIGPIPE; SOS has neither. The rules here give the
same visible results, and the brief's two requirements: the line ends with a clean job (no
command left running, every ring and stage freed) and no half-written file goes unnoticed.

**Propagation rules.**

- **A command fails** (its step ends with an error message): every command *before* it is
  cancelled silently, as `head` ends its producer today: the Unix SIGPIPE, which bash doesn't
  report. Every command *after* it gets `SHELL_IN_FAILED` from `shell_read_in()` once its ring
  is empty, and ends as on a read error: it deletes its `.part` and says so. The filters after
  the last command are closed without `end()`.
- **A command ends with a bad result, its output written to the end** (`sha256sum -c` and a file that
  differs, `cat` and one of its files missing, a script's own error (not one killed or cut off), a program's exit status, unless the program said that its output is cut (`SOS_CALL_OUTPUT_CUT`); `shell_job_failed_whole()`,
  2026-12-30): the line has failed, as on Linux, but for the other commands and files it ended
  cleanly: the next command reads a normal end, and no file is said to be incomplete. Not so when its own
  input was cut, and one that fails at its start with nothing written still stops the line (#878). The `>` file of
  a script or of `make` is cut only if the line that failed was writing to it and was cut itself.
- **A command ends cleanly**: the next one gets `SHELL_IN_END` after the last byte. A consumer
  that ends while its producer still runs (`... | head 3` is a filter, but `tar t` stops at the
  archive's end marker) cancels the commands before it silently, unless a `tee`/`>` stage
  sits between them (next rule). A command cancelled this way prints nothing more: `fetch`'s
  summary line with the SHA-256 doesn't appear.
- **An early end after a file stage drains the stream.** In
  `fetch url - | tee x.tgz | tar x`, `tar x` stops at the archive's end marker, but the
  record padding and the gzip trailer are still to come. Cancelling `fetch` there would leave
  `x.tgz` cut but looking finished. So when a stage ends early, a command (`tar t`/`tar x` at
  the end marker) or a filter (`head` shutting the stream), and a `tee`/`>` stage sits before
  it in the line, everything before the file stage keeps running to its own end. What reaches
  the ended stage is discarded, and the file gets the whole stream. `fetch` then ends normally
  and prints its summary. For a filter this **changes today's behaviour**: `cat big | tee f |
  head 3` now drains `cat` so that `f` gets the whole file, where today `head` cuts `f` short.
  Ctrl-C still stops everything at once.
- **An early end before a file stage is a normal end for the stages after it.** In
  `dmesg | head 5 > top.txt` or `cat log | grep err | head 100 > errs.txt`, `head` ends its
  producer on purpose, and the file holds exactly what was asked for: the stages after `head`
  get `end()` as usual, and no message is printed.
- **Ctrl-C**: the line's job is cancelled. Each command's own cancel path runs, from the first
  to the last, so each deletes its `.part` and prints its usual `stopped; x removed` line. The
  filters close without `end()`; `^C` shows as today.
- **The session ends**: as Ctrl-C, with nothing printed.

**The three cases the issue names.**

| Case | What happens | What is left on the card |
|---|---|---|
| Corrupt gzip partway, `fetch url - \| gunzip \| tar x` | `gunzip` says `gunzip: -: <zlib's error>` and fails. `fetch` is cancelled silently: the connection closes and nothing of it was on the card. `tar x` gets `SHELL_IN_FAILED`, deletes the file it was writing (`tar: x/big.bin.part removed: input failed`), and stops. | The files `tar x` completed before the error, each listed by `-v` as now, and the summary line says it stopped. No `.part`. |
| Card full during `tar x` | `tar x` says `tar: x/big.bin: card full`, deletes the `.part`, and stops. `gunzip` and `fetch` are cancelled silently. | As above. |
| Ctrl-C | Each command's cancel: `fetch` closes the request, `gunzip` has no file, `tar x` deletes its `.part` and says so. | As above. |

**Hashing a failed stream.** With `fetch url - | sha256sum` and a dropped connection, Unix
`sha256sum` sees end of file and prints a hash of the truncated data. Here it sees
`SHELL_IN_FAILED` and prints `sha256sum: -: input failed` and no hash (§9, decision 3).

**Partial `>` and `tee` files.** These are written in place, not through a `.part`, so
`ping x | tee log` stopped with Ctrl-C keeps its log, as on Unix. For a binary stream, a cut
`dir.tar.gz` is a trap: it looks like a finished archive. Rule (decided, §9 decision 4):
when a line ends by an error that cuts its output, Ctrl-C or the session ending, each `tee`/`>` stage that wrote
anything says so once, through `shell_eprintf()`:

```
dir.tar.gz: incomplete, 81920 bytes written (the line was stopped)
```

The file stays. A file that can't be opened, written or closed has its own message, and the line has
failed: a script or `make` stops there, `time` and a background job's notice say so. A command that
reads the pipe behind that `tee` gets `SHELL_IN_FAILED`, and another file of the line is said to be
incomplete, only if some of the stream was lost to them (`pipe_lost()`): not when the close failed, or the
last write. An early clean end never triggers it: after a file stage, the stream is drained
so the file is complete; before one, the file holds what the earlier stage passed on, by design
(the two rules above).

**`>` gives up the `.part` guarantees.** `>` opens its file with `FA_CREATE_ALWAYS` and writes
in place. So `fetch <url> - > file` silently replaces an existing `file`, and a cut download
leaves a partial one (reported as above). That gives up the rule `fetch <url> <file>` keeps
(archives.md §3, §10, settled in the review of #266): the body goes to a `.part`, and nothing
existing is replaced without `-f`. This is Unix `>` behaviour, and it is stated here on purpose:
the `fetch` man page steers people who want the guarantees to `fetch <url> <file>`, and `-` is
for feeding another command (§9, decision 7).

## 7. Phases (question 3)

Each phase is one PR, host tested, then run on dev-1 in a slot. Phase 1 stands on its own.

### Phase 0: the file sink's space and the sync tick

- §3's two fixes: `shell_write_space()` with a `>` sink, and the sync tick for `tee`/`>`.
  Independent of the rest; tested on the board on their own (`cat big > f` over a slow SSH
  client; `ls` showing a date within a second while a `tee` stream stalls).

### Phase 1: the plumbing, `sha*sum` of a pipe and `fetch <url> -`

- pipe.c: command stages in `pipe_open()` (the `SHELL_STDIN` flag, at most three commands);
  the rings; `shell_read_in()`, `shell_input_piped()`, `shell_eprintf()`.
- shell_core.c: the line's step; routing of `write_out()` and `shell_write_space()` by the
  running stage; §6's propagation; Ctrl-C and `shell_end()` over all commands; the pager steps
  the line's job (`shell_pipe_feed()`); the file-sink space and sync tick of §3.
- bigjob.c: one big line, with the owner and count of §2; every call site passes its shell.
- sums.c: no file, or `-`, with a pipe in reads stdin and prints `<hex>  -`. `-c` stays
  files-only.
- fetch.c: `-` as the file writes the body to stdout, paced as in §3; messages to
  `shell_eprintf()`; the summary's SHA-256 stays, so `fetch url - | sha256sum` checks itself.
- Man pages (`sha256sum`, `fetch`, `intro`), docs/files.md, tools/man-bundle.sh;
  docs/feature-review.md gets the board checks.
- Target lines: `cat firmware.bin | sha256sum`, `echo hello | sha256sum`,
  `fetch <url> - | sha256sum`, `fetch <url> - > copy.bin`.

### Phase 2: `gunzip`, `zcat`, `gzip` on a pipe

- gzip.c: the input source (file or stdin); `gunzip`/`zcat` with no file read stdin and write
  stdout; `gzip` with no file reads stdin, and `gzip -c <file>` writes stdout; §4's refusal.
- Target lines: `fetch <url> - | gunzip > x`, `dmesg | gzip > dmesg.gz`,
  `cat log.gz | gunzip | grep error`.

### Phase 3: `tar t` and `tar x` from a pipe

- tar.c: `tar t` and `tar x` (no `f`, or `f -`) read stdin; gzip found by its first bytes as
  today; the "never the archive itself" check has no file to protect.
- Target lines: `fetch <url> - | gunzip | tar x`, `fetch <url> - | tar x`,
  `cat a.tar | tar t | grep conf`.

### Phase 4: `tar c` to stdout

- tar_create.c: `tar c <dir>` (no `f`, or `f -`) writes stdout; §4's refusal.
- Target lines: `tar c dir | gzip > dir.tar.gz`, `tar c dir | sha256sum`,
  `tar c dir | tar t`.

### Board test for each phase

Over SSH and on the console, in a pty driven by `pyte` (the #297 recipe) where the screen
matters: each target line; the result compared with `sha256sum` of the same data made on the
host; a corrupt `.gz` and a cut connection (unplug the AP, or `fetch` from a host that closes
mid-body) mid-line, with `ls` showing no `.part` afterwards; Ctrl-C mid-line; a nearly full
card under `tar x` (phase 3); `mem` while each line runs, against §2's table; and a 1 MB
deflate bomb (`head -c 1G /dev/zero | gzip`) through `| gunzip > x` on a card with less free
space, which must end with `card full` and no reset (phase 2).

## 8. Lua (question 6)

Lua already works as a producer: `print()` bytes reach `drain()` through a ring that core 1
waits on when full, and `shell_write()` passes them on exactly. A script's output can be piped
to `gzip` or `sha256sum` once phase 1 and 2 land, with no Lua change.

Reading a pipe from a script was left for later and built in #378 (#336), as `sos.stdin.read([n])`
and `sos.stdin.lines()` (docs/lua.md). `lua` has `SHELL_STDIN`; core 1 asks with a new request,
`LR_STDIN`, through the existing mailbox, and core 0 answers it from `job_step()`, the script's
own job step, where `shell_read_in()` knows the script is the command reading the pipe (with
nothing there yet, the request waits for the next pass). This replaced the second core-1 ring
first sketched here: the request's 4 KB data buffer serves instead. A failed input gives
`nil, "input failed"` from `read()` and an error from `lines()`.

## 9. Decisions for the user

1. **Decided (the user, 2026-11-29): B.**
   **How a command reads a pipe: option B, commands pull from a stdin (§2).**
   Recommendation: B. A (each command as a synchronous stage, like `grep`) costs the least RAM
   but does all of a consumer's work inside the producer's write: one 4 KB write into `gunzip`
   can mean 23 s of card writes and a watchdog reset, and gzip.c and tar.c would need a second,
   inside-out front end. B costs a 4 KB ring between each two commands and ~350 lines in the
   shell, and the consumers change in one function each.
   *POSIX:* every command in a pipeline is its own process, reading fd 0 with `read()` and
   blocking when the pipe is empty; the pipe has a buffer of unspecified size (64 KB on Linux),
   and the writer blocks when it is full. B is the same model with the line's step in
   place of the kernel's scheduler and `return` in place of blocking.

2. **Decided (the user, 2026-11-29): yes, `shell_eprintf()`.**
   **Messages from commands go to the terminal, not down the pipe (§5).**
   Recommendation: yes, through a new `shell_eprintf()`, moved command by command, starting
   with the ones this work touches. Without it a binary pipe can't work: `fetch`'s redirect
   line would land inside the gzip stream.
   *POSIX:* every process has fd 2, stderr, which a pipe doesn't capture; `2>` redirects it.
   SOS would gain only the split, not `2>`.

3. **Decided (the user, 2026-11-29): a distinct failure, `SHELL_IN_FAILED`.**
   **A consumer told that its producer failed, rather than "end of input" (§6).**
   Recommendation: yes, `SHELL_IN_FAILED`: `sha256sum` prints no hash of a cut download, and
   `tar x` treats it as a read error. The alternative is the Unix behaviour below.
   *POSIX:* the reader of a pipe sees only end of file when the writer exits, whether it
   succeeded or not. The failure shows in the writer's exit status, which a shell sees only
   with `set -o pipefail` (in POSIX since the 2024 edition); `sha256sum` prints its hash either
   way.

4. **Decided (the user, 2026-11-29): keep them and say so.**
   **Partial `>`/`tee` files after an error or Ctrl-C: keep them and say so (§6).**
   Recommendation: keep the file and print `<file>: incomplete, N bytes written`. The other
   options are Unix's silence, or writing `>` through a `.part` installed only on success,
   which would lose the useful partial log of `ping | tee log` and can't work for `>>`.
   *POSIX:* the shell opens and truncates the file before the command runs, and whatever was
   written stays, with no message.

5. **Decided (the user, 2026-11-29): refuse, no `-f`.**
   **`gzip` to stdout and `tar c` refuse to write to the terminal (§4).**
   Recommendation: yes, with no `-f` override, checked with `shell_output_piped()`. `zcat`,
   `gunzip -c` and `fetch <url> -` stay allowed, with the #267 filter as the safety net.
   *POSIX/GNU:* POSIX doesn't specify `gzip`. GNU `gzip` refuses (`compressed data not written
   to a terminal. Use -f to force compression.`) when `isatty(1)`, and GNU `tar` refuses to
   write an archive to a terminal outright (`Refusing to write archive contents to terminal`).
   Both allow it into a pipe or a file.

6. **Decided (the user, 2026-11-29): usage; the keyboard is never a stdin.**
   **Terminal input is never a stdin (§2).**
   Recommendation: yes. `gzip`, `sha256sum` or `tar x` with no file and no pipe in print
   usage. The keyboard stays the shell's (Ctrl-C, typed-ahead lines).
   *POSIX:* a command's stdin is the terminal unless redirected; `sha256sum` alone waits for
   typed data until Ctrl-D. SOS has no Ctrl-D end-of-input, and reading typed binary data has
   no use.

7. **Decided (the user, 2026-11-29): only with `-`.**
   **`fetch` writes to stdout only when told with `-` (§7, phase 1).**
   Recommendation: `fetch <url> -`. The alternative, the body to stdout whenever the output is
   piped and no file is named, would change what `fetch <url> | grep ...` does today (it filters
   fetch's messages while the body goes to the card) and make a missing file name silently mean
   "stdout". Either way, `fetch <url> - > file` gives up `fetch`'s `.part` and no-replace rules
   (§6): `>` replaces in place. The man page points to `fetch <url> <file>` for those.
   *POSIX:* utility syntax guideline 13: an operand `-` means stdin or stdout. `wget -O -`
   follows it; `curl` writes to stdout by default and needs `-o` for a file.

8. **Decided (the user, 2026-11-29): later, tracked in #336.**
   **Lua reads pipes later (§8).**
   Recommendation: later. Scripts already write into pipes byte-exact; reading needs a
   second cross-core ring and no script needs it.
   *POSIX:* a script's interpreter is an ordinary process and reads stdin like any other.
