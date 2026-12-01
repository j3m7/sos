# Jobs in the shell: design note (#652)

Status (2026-12-01): reviewed (the Reviewer's six additions are folded in: §3.1 question state and
the `SHELL_SCREEN` flag, §3.2 one background step per shell per pass, §3.3 the hide/show-input
change, §3.5 what stays the terminal's, §3.6 heap tag and bigjob, §4.2 settled from the code);
nothing built. The user's intent: `tail -f` and `watch`
on the board, and proper job management (`&`, `jobs`, `fg`, `bg`, Ctrl-Z, `kill`) for the long
commands. The user decided §8 on 2026-12-01: background output is **held** until `fg` or the
done notice (decision 1, against the recommendation: §3.3 is written for that); caps 4/6 with
one background step per shell per pass; Ctrl-Z never stops a full-screen program; `dmesg -w`;
file forms for all four filters; phase 0 first.

**Implementation on hold (the user, 2026-12-01):** the design is final, but no phase starts and
no phase issue is opened until the user has run through the board's current functionality
(docs/feature-review.md) and says so.

## 1. The problem

A command either finishes at once or becomes *the* shell's job: a step function stepped once per
main-loop pass until it returns false (`shell_run_job()`, src/shell/shell.h:114-117). While it
runs the shell takes no commands; what is typed is held and replayed when the job ends. So:

- Nothing can be watched while something else is typed. There is no live view of the log
  except the serial console's own printing, and no `tail -f`.
- `fetch`, `tar`, `sd check`, a mail sync hold the shell for their whole run. Over SSH the way
  round is a second session (three at most, `SOS_SSH_MAX_SESSIONS`).
- `watch` has no place to exist: it needs to run a line repeatedly while owning the screen.

## 2. What exists, and what the design reuses

| Piece | Where | Reused for |
|---|---|---|
| The job: step function, argument, cancel flag; `shell_poll()` steps it once per pass after reading input (at most `JOB_PASS_MAX` bytes of it); Ctrl-C arrives as `cancel` | shell_core.c `poll_job()`, :2151 | unchanged contract for every one of the 34 job commands |
| Raw mode: the job takes every key (`shell_run_raw()`); the editor and the pager | shell_core.c:1116 | `watch` is a raw-mode job |
| A line of several commands is one job that steps each command's own job in turn, with a 4 KB ring between them (`chain_t`, `chain_step()`) | shell_core.c:46-69, binary-pipes.md §2 | the precedent for stepping several jobs under one shell; `watch` steps its inner line the same way |
| Filters (`grep`, `head`, `tail`, `wc`) run on the producer's call stack; sinks: the terminal, the pager's capture, `tee`, `>` | pipe.c, shell-pipes.md | per job instead of per shell (§3.5) |
| A detached SSH shell keeps its job running and writes into a 4 KB ring, replayed by `attach` | ssh/detach.c, ssh-detach.md | background output goes into a ring the same way (§3.3) |
| The shell redraws the prompt and the line being edited after something printed asynchronously (`shell_hide_input()` / `shell_show_input()`, shell_core.c:501-528; `redraw`, shell.h:144) | shell_core.c | background output printed above the line (§3.3) |
| `bigjob`: one heavy file job across all shells, owned by the shell | files/bigjob.h | owner becomes the job (§3.6) |
| `lua -b <file>`, `lua ps`, `lua stop` | lua | unchanged: scripts stay on core 1 |
| The log history: cursor iteration with a `lost` flag when entries were overwritten | core/log.h:120 `log_history_entry()` | `dmesg -w` (§4.1) |
| `run_line()` runs a line of text | shell_core.c:958 | `watch` (§5) |

What there is none of: a job list, a notion of foreground, any output path other than "the
channel, now", and any rule for a job that asks a question while it isn't the one in front.

## 3. The design

Decision (the user, 2026-12-01): **a small job table per shell; one job at most is in the
foreground and owns input and the terminal; background jobs run paced as §3.2 says and their
terminal output is held in a ring until `fg` or the done notice.** The job contract (step,
cancel) does not change, so the 34 job commands and the two raw-mode programs are not rewritten.

### 3.1 The job table

```c
#define SHELL_JOBS_MAX 4            // per shell, foreground included
typedef struct {
    unsigned id;                    // 1-based, shown as %1; reused when the slot is free
    shell_job_fn step;
    void *arg;
    shell_key_fn key;               // raw mode: foreground only
    enum { JOB_RUNNING, JOB_STOPPED, JOB_DONE } state;
    bool foreground;
    bool failed;                    // shell_job_failed()
    bool asked;                     // stopped because it asked a question (§3.4)
    // The pending question, moved from shell_t (shell.h:150-156): a background job's question
    // waits here until `fg` poses it; the foreground job's is the one the next line answers.
    shell_answer_fn answer;
    void *answer_arg;
    const char *ask_prompt;
    bool secret, ask_eof;
    shell_ask_complete_fn ask_complete;
    pipeline_t pipe;                // its filters and sink (moved from shell_t; see §3.5)
    struct chain *chain;            // its line of several commands, if any
    char *ring;                     // background output not yet shown, SHELL_JOB_RING bytes
    size_t ring_len;
    bool ring_cut;                  // the ring overflowed: oldest output lost
    uint64_t started_us;
    char line[48];                  // the command line, cut, for `jobs` and notices
} shell_job_t;
```

`shell_t` keeps `jobs[SHELL_JOBS_MAX]` and `cur`, the job being stepped now (so `write_out()`
and `shell_write_space()` know whose output this is). Today's `job`, `job_arg`, `key`, `pipe`
and `chain` fields move into the entries. `shell_job_running()` means "a foreground job runs";
`shell_busy()` means "any job runs or input waits", which is what the SSH server and detach ask.

A command that starts without `&` takes the foreground slot: behaviour as today. With `&`
(§3.4) it starts in the background. A line is refused with `&` when it would run a raw-mode
program: those own the screen. Commands turn raw at run time, so the refusal needs a static
marker: a `SHELL_SCREEN` flag on `shell_cmd_t` beside `SHELL_ADMIN` and `SHELL_HIDDEN`
(shell.h:48), set on `edit`, `more`, `man` and `watch`, plus the check for a `| more` sink.
A command that turns raw without the flag is caught at run time by §3.4's stop rule.

### 3.2 Stepping and the pass budget

`shell_poll()` steps the foreground job as today (input first, then one step), then **one**
running background job, round-robin over the shell's background jobs so none starves. A pass
therefore costs at most two steps per shell whatever the caps: the console and three SSH shells
at the cap are eight steps, not sixteen. Each step keeps its own bound (the commands already
size work by `shell_write_space()` and their own chunking). A background job is stepped every
few passes instead of every pass, a latency no background command notices.

The caps are the admission bound, not the pass bound:

- `SHELL_JOBS_MAX` 4 per shell, foreground included.
- `SOS_JOBS_BG_MAX` 6 background jobs across all shells (console and SSH, detached included):
  the seventh `&` is refused with "too many background jobs (6 running)". A detached shell's
  job is a background job for this count.

A stopped job (§3.4) is not stepped. Pass time is still the resource to watch in the board run
(§7): the main loop's pass is what keeps SSH, Wi-Fi and the SD card responsive.

### 3.3 Output: who owns the terminal

This is the real change. Today every job assumes the line is its own: `at_line_start`,
prompts, `shell_ask()` (41 callers), output sized by the channel (`shell_write_space()`, 22
callers). The rules:

1. **Foreground output** goes to the channel as today, through the job's pipeline.
2. **Background output** goes through the job's pipeline to its sink. If the sink is a file
   (`>`, `tee`) nothing changes. If the sink is the terminal, the output is **held** in the
   job's ring (`SHELL_JOB_RING`, 4 KB from `HEAP_EDIT` as the pipe rings are, allocated at the
   first byte, freed when shown or the job ends). The ring keeps the newest bytes and sets
   `ring_cut` when older output was lost. Nothing a background job prints reaches the screen
   while it is in the background: the terminal is the foreground's (Unix with `stty tostop`).
3. **`shell_write_space()` for a background job** returns the ring's room. Producers already
   pace themselves by it, so a background `cat big.log` fills its ring and waits rather than
   losing output; a command that keeps printing (`ping`, `dmesg -w`) keeps only its newest 4 KB.
4. **Showing a ring.** `fg %n` prints the job's ring first, then the job runs live. When a
   background job ends, the done notice `[n] done: <line>` or `[n] failed: <line>` is printed
   when the shell is next at the prompt (or at once if it is idle there), followed by the ring's
   contents and, if cut, `[n] ... (N bytes lost)`; the `shell_hide_input()` /
   `shell_show_input()` pair the shell uses for asynchronous messages (shell_core.c:501-528)
   does the printing, and its test "a job runs: don't erase, just newline" on `sh->job` becomes
   "a *foreground* job runs". The entry stays `JOB_DONE` until its notice and ring are shown,
   then the slot is free. `jobs -o %n` shows a running job's ring without bringing it forward
   (and empties it).

Alternative considered and declined (the user, 2026-12-01): printing background output live
above the line being edited when the shell is idle, holding it only while a foreground job or a
full-screen program owns the screen. It would have made `dmesg -w &` a live log while typing, at
the cost of output interleaving with the edited line over slow SSH clients. Held output keeps
the terminal the foreground's alone; a live follow is a foreground job (`dmesg -w`, Ctrl-C to
leave), and over SSH a second session is the way to watch and type at once.

### 3.4 Input, control and questions

- `<line> &`: the last word `&` (a word, as `|` is since shell-quoting.md) starts the line in
  the background and prints `[n] <line>`. No `&` elsewhere; `&&` stays unsupported.
- **Ctrl-C** cancels the foreground job as today. With no foreground job it is the line editor's
  (clears the line).
- **Ctrl-Z** on a foreground job that is *not* raw-mode stops it: `state = JOB_STOPPED`, `[n]
  stopped: <line>`, prompt back. A raw-mode program keeps Ctrl-Z as a key, as today: the editor
  and the pager have their own ways out and cannot run unattended.
- `bg [%n]` resumes a stopped job in the background; `fg [%n]` makes a job the foreground:
  its held ring is printed first, then it is stepped as the foreground job and its output goes
  live. Default `%n`: the most recently stopped or started.
- `jobs`: one line each, `[n] running|stopped|done  12 s  <line>`, and `(failed)` on done ones.
- `kill %n` (or `kill n`): cancels the job (its step is called with `cancel = true`, as Ctrl-C
  does), `[n] killed: <line>`. There is no signal model; this is the one operation.
- **Questions.** A background job that calls `shell_ask()` is stopped at once with `[n]
  stopped: asks a question`; the question is kept and posed when `fg` brings it forward. Only
  the foreground job owns input. A raw-mode request (`shell_run_raw()`) from a background job
  is refused the same way: stopped, `[n] stopped: needs the screen`; `fg` lets it start. (A
  line that *starts* a raw-mode program is already refused with `&` in §3.1; this covers a
  command that turns raw later.)
- **Typed-ahead** input during a foreground job stays as today. With no foreground job, input
  is the line editor's at once.
- **Session end** (`shell_end()`) cancels every job, foreground and background, and frees rings.
  A detached SSH shell (ssh-detach.md) keeps all its jobs; its 4 KB detach ring holds the
  foreground output and the job rings hold theirs; `attach` replays the detach ring, then the
  job rings in order.

### 3.5 Pipelines per job

`pipeline_t pipe` and `chain *` move from `shell_t` into the job entry, with two exceptions
that are the terminal's, not the job's, and stay in `shell_t`: `pipe.aside` (set by
`shell_hide_input()` so a message bypasses the filters) and `at_line_start`. `write_out()`
routes by `sh->cur`: through the current job's chain ring, then its filters, then its sink. `to_ring()`,
`to_pipe()`, `pipe_drop()`, `pipe_finish()`, `page_now()` take the job. Filters and chains are
otherwise untouched: `head` still ends its producer (within the job), `tee` and `>` still write
the card, and the one-big-job rule (§3.6) still spans a line's commands.

`| more` is a raw-mode sink, so a line ending in it cannot be backgrounded (§3.1). A background
job's capture never happens: `page_now()` only applies to the foreground.

### 3.6 Limits and admission

- `bigjob`'s owner becomes the job entry (`bigjob_try_begin(name, job)`), so a background
  `fetch` and a foreground `tar` in the same shell are two big jobs and the second is refused,
  as two shells are today. An entry pointer is a safe owner because `bigjob_end()` runs when
  the job ends, before its slot can be reused. The message stays `busy: fetch is running in another shell` with "another
  shell" becoming "job %n" when it is this shell's.
- TLS admission (`tls_admit`) already counts connections and heap across everything; unchanged.
- Heap per background job: its own argument (unchanged) plus one 4 KB ring while output is
  held. Six background jobs at the cap are 24 KB of rings at worst, under the 64 KB TLS reserve
  rule only if the reserve check (`HEAP_RESERVE`, #541) counts them: the ring allocation goes
  through the same reserve check as the pager's capture, and a ring that can't be allocated
  drops the output with `ring_cut` set, never the job.
- Memory in `shell_t`: 4 entries × (the question state, the pipeline, ~80 B of the rest).
  `pipeline_t` is an opaque `struct pipeline` (pipe.h:32), so its size is measured in phase 1,
  not guessed here; the order of magnitude is under 1 KB per shell, static.

### 3.7 Not in scope

- A scheduler, priorities, or jobs on core 1 (Lua has that).
- Exit statuses (`$?`), `&&`/`||`, subshells. shell-quoting.md and shell-pipes.md decided those.
- Job control for the console's login lock: a locked console (login.c) hides output as it
  hides log messages today; jobs keep running and their rings fill.

## 4. Following: `dmesg -w` and `tail -f`

### 4.1 `dmesg -w [-f <facility>]`

`dmesg` already takes `-f <facility>`, so follow is `-w` (as Linux `dmesg --follow` is `-w`).
It prints the last 10 lines of the history (filtered by facility), then becomes a job: each
step drains new entries from `log_history_entry()` from its cursor, formats them as `dmesg`
does, and writes them sized by `shell_write_space()`. If `lost` is set it prints
`... (N messages lost)` and continues from the oldest kept. Ctrl-C ends it. It is an ordinary
foreground job and needs nothing from §3 to exist, so it is phase 0. In the background (§3.3)
it only fills its ring with the newest 4 KB of log, which `fg` or `jobs -o` shows: a way to
collect while doing something else, not a live view.

### 4.2 `tail [-f] [<n>] <file>` and the file forms of the filters

The filters are functions over a stream, not commands (shell-pipes.md, "Stage names are
reserved only after `|`"), which left a file form as a later step: run `cat`'s job as the
producer with the filter attached. That is what `tail <file>`, `head <file>`, `grep <text>
<file>` and `wc <file>` become: `run_line()`-free, the command opens the filter and starts
`cat`'s job with it as the line's first stage. One mechanism, four commands; §8 (3) asks
whether all four or `tail` alone.

`tail -f [<n>] <file>` is a job of its own: print the last n lines (the tail filter over a read
of the file's end, 4 KB at most as the filter has), remember the size, then every 500 ms
`f_stat` the file; grown: read and print the new bytes through the terminal filter; shrunk:
`tail: <file>: truncated`, start over from the beginning; gone or the card changed
(`files_card_changed()`, card-gen #446): `tail: <file>: gone`, job ends. Ctrl-C ends it.

**The log files and FatFs's file lock (settled from the code, Reviewer 2026-12-01).** The log
writer (core/logfile_fat.c:50-61) opens with `FA_OPEN_APPEND`, writes and closes inside each
flush, retrying the open once; nothing holds a log file open, so `tail -f /sys/log/daemon.log`
can open it. The constraint runs the other way: with `FF_FS_LOCK` (16, the SD library's
ffconf.h) FatFs refuses the writer's append-open while any `FIL` has the file open for reading
(#493's `FR_LOCKED`, which once stopped card logging). So `tail -f` **opens, reads the new bytes
and closes on every poll, and never holds the `FIL` between polls.** Rotation (`FA_CREATE_ALWAYS`
on the rotated path) is the "shrunk: start over" case above.

## 5. `watch [-n <seconds>] <line>`

A raw-mode foreground job (it owns the screen, like `more`): every interval it runs `<line>`
as an inner job, captures its output, and paints the screen.

- The inner line runs through `run_line()` with the job's sink set to a new capture sink
  (`PIPE_SINK_CAPTURE`: the pager's capture without the pager, capped at the screen's rows ×
  (cols + 1) bytes, so 16 KB at most, from `HEAP_EDIT`). `watch`'s step steps the inner job
  as `chain_step()` steps a command's job; when it ends, the capture is the frame.
- The frame: a header row `Every 2.0 s: <line>   <time or uptime>`, then the capture's lines
  clipped to the screen (long lines cut, not wrapped), through the terminal filter as the
  pager does; drawn with screen.c (`screen_init`/`screen_changed`, the editor's and pager's
  renderer) so resizing and Ctrl-L work as they do there. `(failed)` in the header when the
  inner command called `shell_job_failed()`.
- Keys: `q` and Ctrl-C leave; Space runs the line now; `+`/`-` change the interval by 0.5 s
  (0.5 s to 60 s; default 2 s).
- Refused inner lines: anything `&` would refuse (raw-mode programs, `| more`), `&` itself, and
  `watch`. An inner command that asks a question ends `watch` with `watch: <cmd> asks a
  question`. An inner command that is still running when the interval elapses is left to finish
  (the frame updates when it does); the header shows `(slow: 3.4 s)`.
- `watch` is a big consumer of nothing: the capture is freed between frames when the heap is
  under the reserve, else kept.
- Not backgroundable (raw mode), so it fits §3 without a special case; it also needs only the
  capture sink and the inner-job stepping, so it can be built before §3 (phase 3 can precede
  phase 1 if wanted).

## 6. What changes where

| Area | Change |
|---|---|
| shell.h / shell_core.c | job table, `cur`, foreground rules; `shell_poll()` steps the table; `write_out()`/`shell_write_space()` by job; rings; notices; `&`; Ctrl-Z; `jobs`, `fg`, `bg`, `kill`; the 42 tests of the job slot in shell_core.c, mail_send.c and mime_view.c (the two mail ones test "did my job get replaced", which becomes "is my job still this entry") |
| pipe.c / pipe.h | `pipeline_t` and chain per job; `PIPE_SINK_CAPTURE` |
| ssh/detach.c, sshd.c | `shell_busy()` semantics (any job), rings on attach |
| files/bigjob.c | owner is the job |
| log/dmesg | `dmesg -w` |
| shell.c (`tail`, `head`, `grep`, `wc` entries) | file forms; `tail -f` |
| new: shell/watch.c | `watch` |
| man pages, docs/configuration.md, docs/commands.md, feature-review §2 and §9 | the commands |
| tests | host tests for the table (start, `&`, stop, fg, kill, done notice, ring cut, refusal with raw mode and at the caps), for `dmesg -w` over a fake history, for `tail -f` over a growing file (the host FS harness), for `watch`'s frame; a board run per phase |

## 7. Phases

0. `dmesg -w`, `tail -f`, the file forms of the filters. Ordinary jobs; no job table. Board:
   follow the log while a mail sync runs in another session; `tail -f /sys/log/daemon.log`
   while the logger flushes (no `FR_LOCKED` in the log); `tail -f` a file a Lua script appends
   to.
1. The job table, `&`, `jobs`, `kill`, output rules, done notices. No Ctrl-Z/`fg`/`bg` yet.
   Board: `fetch ... &` with the prompt back, `dmesg -w &` above the line while typing, three
   SSH sessions each with two background jobs (pass time measured, `health` and SSH responsive).
2. Ctrl-Z, `fg`, `bg`, the question and raw-mode stop rules. Board: stop a `sd test`, `fg` it;
   `mail sync ... &` that asks (a password prompt) stops and `fg` poses it.
3. `watch`. Board: `watch -n 1 mem`, `watch net`, resize, a slow inner command.
4. Detach and `bigjob` integration, man pages, docs, feature-review. Board: detach with two
   background jobs, `attach`, rings replayed in order.

Each phase is a PR with the design's section as its reference; the Reviewer reviews; a board
pass in a dev-1 slot; merge by the owner (the standing default). None of it starts before the
user lifts the hold in the status line.

## 8. Decisions for the user

1. **Background output** (§3.3): printed live above the line when the shell is idle, held in a
   ring otherwise (recommended by the note and the Reviewer); or held until `fg`/done always.
   **The user chose held (2026-12-01).**
2. **Follow flag for the log** (§4.1, decided as recommended): `dmesg -w` (recommended, since `-f` is the facility
   filter); or rename the facility flag.
3. **File forms** (§4.2, decided as recommended): all four filters get `<file>` forms (recommended: one mechanism); or
   `tail` alone.
4. **Caps and pacing** (§3.2, decided as recommended): 4 jobs per shell and 6 background jobs board-wide as the
   admission bound, with one background step per shell per pass so a pass costs at most two
   steps per shell (recommended); or smaller caps.
5. **Ctrl-Z on raw-mode programs** (§3.4, decided as recommended): stays a key for the program, never stops it
   (recommended); or stop the editor/pager too (then the screen must be redrawn on `fg`, as
   detach's phase 3 does, which is real work).
6. **Order** (decided as recommended): phase 0 first for immediate value (recommended), or §3 first.

## 9. Risks

- **Pass time.** Six background jobs plus the foreground ones add steps to every pass. The caps
  bound it; phase 1's board run measures it with `health` and SSH typing latency.
- **Redraw correctness.** Done notices and rings are printed only at the prompt, through the
  mechanism asynchronous messages already use, so the held-output decision keeps this risk
  where it is today.
- **Hidden terminal assumptions.** 22 `shell_write_space()` callers and 41 `shell_ask()` callers
  behave correctly under the rules by construction (room from the ring; a question stops the
  job), but a command that prints a prompt-like partial line and waits for a key without raw
  mode would hang in the background. Phase 1 lists any such command and either fixes it or
  marks it foreground-only.
- **Heap.** Rings go through the reserve check, so TLS and the pager are not starved; the cost
  is lost background output, reported as such.
