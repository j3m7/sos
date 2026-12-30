# Jobs in the shell: design note (#652)

Status (2026-12-16): built and merged: phase 0 (#715, PR #721), phase 1 (#716, PR #722), phase 2
(#717, PR #724), phase 3, `watch` (#718, PR #723), and phase 4 (#719: PR #738, `bigjob`'s owner
through Ctrl-Z, `bg` and `fg`, and PR #739, `attach` replays the jobs' held output). #652 is closed.
Where the code differs from this note, the code is the reference. Reviewed on 2026-12-01 (the
Reviewer's six additions are folded in: §3.1 question state and the `SHELL_SCREEN` flag, §3.2 one
background step per shell per pass, §3.3 the hide/show-input change, §3.5 what stays the terminal's,
§3.6 heap tag and bigjob, §4.2 settled from the code). The user's intent: `tail -f` and `watch` on
the board, and proper job management (`&`, `jobs`, `fg`, `bg`, Ctrl-Z, `kill`) for the long
commands. The user decided §8 on 2026-12-01: background output is **held** until `fg` or the done
notice (decision 1, against the recommendation: §3.3 is written for that); caps 4/6 with one
background step per shell per pass; Ctrl-Z never stops a full-screen program; `dmesg -w`; file forms
for all four filters; phase 0 first. After the memory costing (#652, 2026-12-02) the user added two
more (§8, 7 and 8): stopped jobs and finished jobs with output not yet shown count toward the caps,
and held output has a board-wide limit of 16 KB, at which jobs pause and nothing is dropped.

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

How the table is held (settled when building phase 1, 2026-12-02): today's `job`, `job_arg`,
`key`, the question fields, `pipe` and `chain` **stay in `shell_t` as the context of the job that
runs now**. `shell_t` keeps `jobs.tab[SHELL_JOBS_MAX - 1]`, the background entries (the struct above
without `foreground`: the foreground is `shell_t`'s own fields), and `cur`, the entry being
stepped now. An entry is allocated when a line goes to the background and released with its notice
or by `fg` (#1459: 352 B each, which every shell held three of); without the memory for one, `&`
starts nothing and says so, and Ctrl-Z leaves the job in the foreground. Around a background job's step its context is swapped in and the foreground's set
aside, then swapped back (a pipeline's stages point at their pipeline, so `pipe_move()` moves one
and re-points them). Inside a step every existing call (`shell_run_job()`, `shell_ask()`,
`shell_job_failed()`, `shell_write_space()`, `pipe_*`) keeps its meaning, and the 42 tests of the
job slot in shell_core.c, mail_send.c and mime_view.c don't change. Outside a step the predicates
other modules ask answer for the foreground: `shell_job_running()`, `shell_raw_mode()` (the log's
hold) and `shell_screen_held()` (chat); `shell_busy()` means "a foreground job runs, input waits,
or a background job runs", which is what the SSH server and detach ask, and
`shell_worth_keeping()` also counts finished jobs whose output hasn't been shown.

A command that starts without `&` takes the foreground slot: behaviour as today. With `&`
(§3.4) it starts in the background. A line is refused with `&` when it would run a raw-mode
program: those own the screen. Commands turn raw at run time, so the refusal needs a static
marker: a `SHELL_SCREEN` flag on `shell_cmd_t` beside `SHELL_ROOT` and `SHELL_HIDDEN`
(shell.h:48), set on `edit`, `more`, `man` and `watch`, plus the check for a `| more` sink.
A command that turns raw without the flag is caught at run time by §3.4's stop rule.

### 3.2 Stepping and the pass budget

`shell_poll()` steps the foreground job as today (input first, then one step), then **one**
running background job, round-robin over the shell's background jobs so none starves. A pass
therefore costs at most two steps per shell whatever the caps: the console and three SSH shells
at the cap are eight steps, not sixteen. Each step keeps its own bound (the commands already
size work by `shell_write_space()` and their own chunking). A background job is stepped every
few passes instead of every pass, a latency no background command notices.

A background job is stepped on the live shell, whose working directory is the foreground's: a
`cd` typed meanwhile changes it. So a command resolves its file names when it starts, or keeps
the directory it started in and resolves later names against that (gzip/gunzip and sha*sum with
several files, #765), never against the shell's current one in a later step.

The caps are the admission bound, not the pass bound:

- `SHELL_JOBS_MAX` 4 per shell, foreground included.
- `SOS_JOBS_BG_MAX` 6 background jobs across all shells (console and SSH, detached included):
  the seventh `&` is refused with "too many background jobs (6 on the board)". A detached shell's
  job is a background job for this count.
- **What counts** (the user, 2026-12-02): every entry that isn't free. A running job, a
  **stopped** job (§3.4) and a **finished job whose notice and output haven't been shown** all
  count toward both caps, with their held output, until they are resumed, killed, or shown.
  Without this a stopped `fetch` would keep its TLS connection and a detached shell's finished
  jobs their rings outside the count (the costing on #652: up to 32 KB more).
- **Held output, board-wide** (the user, 2026-12-02): at most `SHELL_HELD_MAX`, 16 KB, of rings
  across all shells, on top of the 4 KB per job. A ring grows in 1 KB steps as output arrives;
  when the next step would pass 16 KB, the job's `shell_write_space()` is what is left of its
  ring, then 0, and the job **pauses** as it would behind a slow terminal until its output is
  shown (the done notice, `jobs -o`, later `fg`) or another ring is freed. Nothing is dropped
  for this limit. The worst case for held output is 16 KB instead of 6 × 4 KB.
- **A shell's first job** (the user, 2026-12-03): every shell can always run one background job,
  whatever other shells hold. A shell with no entry in use may start one past the board's 6
  ("too many background jobs" is said only to a shell that has one already), and a shell that
  holds no ring may grow one by its first 1 KB step past the board's 16 KB. The board goes over
  by one entry and one step a shell at most: with the console, 3 SSH sessions and 2 detached
  shells, 12 entries and 22 KB. `jobs` says "(paused: the board's held output is full)" for a
  paused job that holds nothing (other shells hold the 16 KB), and `jobs -o` says the same.

A stopped job (§3.4) is not stepped. Pass time is still the resource to watch in the board run
(§7): the main loop's pass is what keeps SSH, Wi-Fi and the SD card responsive.

### 3.3 Output: who owns the terminal

This is the real change. Today every job assumes the line is its own: `at_line_start`,
prompts, `shell_ask()` (41 callers), output sized by the channel (`shell_write_space()`, 22
callers). The rules:

1. **Foreground output** goes to the channel as today, through the job's pipeline.
2. **Background output** goes through the job's pipeline to its sink. If the sink is a file
   (`>`, `tee`) nothing changes. If the sink is the terminal, the output is **held** in the
   job's ring (`SHELL_JOB_RING`, 4 KB at most, from `HEAP_EDIT` as the pipe rings are, through
   the reserve check; it is #705's `holdbuf_t`, grown 1 KB at a time from the first byte under
   §3.2's board-wide 16 KB, and freed once shown). The ring keeps the newest bytes and counts
   what older output was lost. Nothing a background job prints reaches the screen
   while it is in the background: the terminal is the foreground's (Unix with `stty tostop`).
3. **`shell_write_space()` for a background job** returns the ring's room, including what it may
   still grow under the 16 KB limit. Producers already pace themselves by it, so a background
   `cat big.log` fills its ring and waits rather than losing output (a step offered less than a
   ring step, 1 KB, that writes nothing counts as paused too: a paced producer wanting a bigger
   chunk than is left; phase 4); a command that keeps
   printing whatever the room (`ping`, `dmesg -w`) keeps only its newest bytes, and the replay
   says how many were not shown. A background job has no terminal: `shell_has_terminal()` is
   false for it (no progress lines) and `shell_term_ctl()` sends nothing.
4. **Showing a ring.** `fg %n` prints the job's ring first, then the job runs live. When a
   background job ends, the done notice `[n] done: <line>` or `[n] failed: <line>` is printed
   when the shell is next at the prompt (or at once if it is idle there), followed by the ring's
   contents and, if cut, `[n] ... (N bytes lost)`; the `shell_hide_input()` /
   `shell_show_input()` pair the shell uses for asynchronous messages (shell_core.c:501-528)
   does the printing, and its test "a job runs: don't erase, just newline" on `sh->job.fn` becomes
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
  and the pager have their own ways out and cannot run unattended. A command others wait for
  (`SHELL_NOSTOP`: `health run`, `health full`) isn't stopped either and says so; `&` works.
- `bg [%n]` resumes a stopped job in the background; `fg [%n]` makes a job the foreground:
  its held ring is printed first, then it is stepped as the foreground job and its output goes
  live. Default `%n`: the most recently stopped or started.
- `jobs`: one line each, `[n] running|stopped|done  12 s  <line>`, and `(failed)` on done ones.
- `kill %n` (the `%` is needed since 2026-12-29: [ps-kill.md](ps-kill.md)): cancels the job (its step is called with `cancel = true`, as Ctrl-C
  does), `[n] killed: <line>`. There is no signal model; this is the one operation.
- **Questions.** A background job that calls `shell_ask()` is stopped at once with `[n]
  stopped: asks a question`; the question is kept and posed when `fg` brings it forward. Only
  the foreground job owns input. A raw-mode request (`shell_run_raw()`) from a background job
  is refused the same way: stopped, `[n] stopped: needs the screen`; `fg` lets it start. (A
  line that *starts* a raw-mode program is already refused with `&` in §3.1; this covers a
  command that turns raw later.)
- **Settled when building phase 2 (#717, 2026-12-02).** A background question is kept whole in
  the entry (prompt, secret, Ctrl-D, Tab completion, its own history) and posed by `fg` as it was
  asked. `fg` first shows what the job held (as a notice is shown), with the job not stepped
  meanwhile so the catching up ends, then makes it the foreground; a full-screen program gets
  `KEY_ATTACHED` and draws itself whole (as on `attach`). `kill` of a stopped job cancels its
  question first (the callback hears NULL, as with Ctrl-C), then the job. Modules that keep state
  behind a shell's question or job (Lua's prompt, chat) ask `shell_question_pending()`,
  `shell_job_is()` and drop with `shell_question_drop()`, which look in the foreground and in the
  stopped entries alike.
- **Typed-ahead** input during a foreground job stays as today. With no foreground job, input
  is the line editor's at once.
- **Session end** (`shell_end()`) cancels every job, foreground and background, and frees rings.
  A detached SSH shell (ssh-detach.md) keeps all its jobs; its 4 KB detach ring holds the
  foreground output and the job rings hold theirs; `attach` replays the detach ring, then the
  job rings in order. (Phase 4: `shell_attached()` marks each running job holding output; at the
  next prompt `bg_notice()` takes them with the done and stopped notices, lowest number first,
  a running one as `[n] running: <line>` and its ring, as `jobs -o` shows it. One that ends or
  stops before that prompt is shown once, by its own notice; a stopped one keeps its ring for
  `fg`.) Settled in phase 1's review (the Reviewer, 2026-12-02): notices aren't
  shown into a detached shell's ring (where newer output could push them out) but wait for
  `attach` (`shell_io_t.detached`), nor behind the console's lock (`shell_locked()`).
  `logout`, `exit` or Ctrl-D with background jobs refuses once, saying how many; a second one in
  a row ends them and the session, as Linux shells do. `attach d<n>` or `attach <n>` ends the
  shell that runs it too, and asks the same way (`shell_jobs_warn()`); a logout's refusal doesn't
  count as attach's first. An SSH client's EOF (`ssh -T` input
  ending) is a logout too: the jobs end with the session (`shell_end_background()`), and the EOF
  waits only for the foreground (`shell_fg_busy()`), so a script never hangs on a paused job.
  Only a dropped connection detaches. A job paused at its held-output limit doesn't count as
  busy, so a detached shell holding only such jobs expires after 30 minutes and ends them
  (logged). The console's `logout` locks it and ends nothing.
- **`time <line>` (#1001)** is a prefix word that `run_line()` drops (`SHELL_PREFIX`). Whether
  the line is timed, and since when, are part of the line's context (`shell_job_t.timed`,
  `time_from_us`), so Ctrl-Z, `fg`, `&` and a detach carry them with the job like its pipe.
  The foreground reports when the prompt comes back with nothing of the line left
  (`time_done()`); a background job's time is taken when it ends (`bg_settle()`) and printed
  after its notice line.

### 3.5 Pipelines per job

`pipeline_t pipe` and `chain *` are per job: a background entry keeps its own, swapped into
`shell_t` around its step (§3.1). Two things are the terminal's, not the job's: `at_line_start`
(not touched by held output) and a message from outside the line (`shell_hide_input()`: a log
line, chat, a Lua print), which goes straight to the terminal even when it arrives during a
background step. `write_out()` routes as today, and its last stage, the terminal, becomes the
current entry's ring while a background job is stepped. Filters and chains are
otherwise untouched: `head` still ends its producer (within the job), `tee` and `>` still write
the card, and the one-big-job rule (§3.6) still spans a line's commands.

`| more` is a raw-mode sink, so a line ending in it cannot be backgrounded (§3.1). A background
job's capture never happens: `page_now()` only applies to the foreground.

### 3.6 Limits and admission

- `bigjob`'s owner becomes the job (`bigjob_try_begin(name, shell_job_owner(sh))`), so a
  background `fetch` and a foreground `tar` in the same shell are two big jobs and the second is
  refused, as two shells are today. The message stays `busy: fetch is running in another shell`,
  with "another shell" becoming "job %n" (or "the foreground") when it is this shell's.
  The owner is the line's identity, not where it runs: a count given when the line starts,
  never reused, carried in the job's context (`shell_job_t.owner`), so Ctrl-Z, `bg` and `fg`
  move it with the job. (An entry or shell pointer, as phase 1 had, let a second big job in
  after a move: ^Z on a foreground `tar` left the shell as the holder for the next foreground
  line, and `fg` freed an entry that a new `&` line could take, #719.)
- TLS admission (`tls_admit`) already counts connections and heap across everything; unchanged.
- Heap per background job: its entry (352 B, #1459), its own argument (unchanged) and its ring while output is held, up
  to 4 KB, all rings together at most 16 KB (§3.2). The ring allocation goes through the
  reserve check (`HEAP_RESERVE`, #541) as the pager's capture does; a ring that can't grow
  keeps the newest output it has room for and the replay says how much was lost, never the job.
- Memory in `shell_t`: 3 pointers to background entries (each entry the question state, the
  pipeline and the rest); until #1459 the entries themselves, about 1 KB in every shell. No
  background job gets a `shell_t` of its own.
- Phase 1 takes the `bigjob` owner change early: a background `tar` and a foreground `fetch` in
  the same shell would otherwise share the shell as owner and both run. Callers pass
  `shell_job_owner(sh)`; the line identity and the message wording ("job %n") came in phase 4.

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
does, and writes them sized by `shell_write_space()`, except when its output is held in the
background (`shell_output_held()`, #757): then it writes whatever the room, so the ring keeps the
newest and the job never pauses. If `lost` is set it prints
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

*History (ext4 phase 4, 2026-12-17):* the next paragraph is about FatFs, which is gone. The file
layer keeps the rule now (`file_open()` in `src/fs/fs.c`): a log's readers read on while its
writer appends, and are revoked when the file is rotated.

**The log files and FatFs's file lock (settled from the code, Reviewer 2026-12-01).** The log
writer (core/logfile_fat.c:50-61) opens with `FA_OPEN_APPEND`, writes and closes inside each
flush, retrying the open once; nothing holds a log file open, so `tail -f /sys/log/daemon.log`
can open it. The constraint runs the other way: with `FF_FS_LOCK` (16, the SD library's
ffconf.h) FatFs refuses the writer's append-open while any `FIL` has the file open for reading
(#493's `FR_LOCKED`, which once stopped card logging). So `tail -f` **opens, reads the new bytes
and closes on every poll, and never holds the `FIL` between polls.** Rotation (`FA_CREATE_ALWAYS`
on the rotated path) is the "shrunk: start over" case above. Since fs/fat/logreaders.c, no reader
holds the writer off (`cat`, SFTP, a script's held file): when the writer needs a file in
`/sys/log`, its readers, found by the file's directory entry, give their lock slots back and read
on while it appends, and a rotation ends them with "the file was changed or removed meanwhile: open it again"; `tail -f` keeps its open-read-close polling, which follows a rotation.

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
- Refused inner lines: anything `&` would refuse (raw-mode programs, `| more`, the commands
  flagged SHELL_SCREEN: `fg`, `bg`, `jobs -o`, `logout`, `attach`, `chat`, `edit`),
  checked before the line runs; `&` itself, and `watch`. Not refused: a plain `jobs` (it only
  reads the table), and `more <file>` and `man <topic>`, which print their text when captured.
  The job commands also refuse to run under the capture sink themselves. An inner command that
  asks a question ends `watch` with `watch: <cmd> asks a question`; the question hears NULL, as
  Ctrl-C gives it (#731), so its owner frees what it holds. An inner command that is still running when the interval elapses is left to finish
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
| new: edit/watch.c | `watch` |
| man pages, docs/configuration.md, docs/commands.md, feature-review §2 and §9 | the commands |
| tests | host tests for the table (start, `&`, stop, fg, kill, done notice, ring cut, refusal with raw mode and at the caps), for `dmesg -w` over a fake history, for `tail -f` over a growing file (the host FS harness), for `watch`'s frame; a board run per phase |

## 7. Phases

0. `dmesg -w`, `tail -f`, the file forms of the filters. Ordinary jobs; no job table. Board:
   follow the log while a mail sync runs in another session; `tail -f /sys/log/daemon.log`
   while the logger flushes (no `FR_LOCKED` in the log); `tail -f` a file a Lua script appends
   to.
1. The job table, `&`, `jobs` (with `jobs -o %n`, which shows a running job's held output now),
   `kill`, output rules, done notices, the 16 KB limit. No Ctrl-Z/`fg`/`bg` yet: until phase 2 a
   background job that asks a question or needs the screen ends as failed ("asks a question",
   "needs the screen") instead of stopping. Board (#716): `fetch ... &` with the prompt back;
   `dmesg -w &`, then `jobs` and `jobs -o` showing the held output (not shown live: decision
   1); three SSH sessions each with two background jobs (pass time measured, `health` and SSH
   responsive); the 16 KB limit reached (a job pauses, and goes on once output is shown).
   Notices in a detached shell wait for `attach` (settled in phase 1's review, §3.4).
2. Ctrl-Z, `fg`, `bg`, the question and raw-mode stop rules. Board: stop a `sd test`, `fg` it;
   `mail sync ... &` that asks (a password prompt) stops and `fg` poses it.
3. `watch`. Board: `watch -n 1 mem`, `watch net`, resize, a slow inner command.
4. Detach and `bigjob` integration, man pages, docs, feature-review. Board: detach with two
   background jobs, `attach`, rings replayed in order.

Each phase is a PR with the design's section as its reference; the Reviewer reviews; a board
pass in a dev-1 slot; merge by the owner (the standing default). The user lifted the hold on
2026-12-02.

## 8. Decisions for the user

1. **Background output** (§3.3): printed live above the line when the shell is idle, held in a
   ring otherwise (recommended by the note and the Reviewer); or held until `fg`/done always.
   **The user chose held (2026-12-01).**
2. **Follow flag for the log** (§4.1, decided as recommended): `dmesg -w` (recommended, since `-f` is the facility
   filter); or rename the facility flag.
3. **File forms** (§4.2, decided as recommended): all four filters get `<file>` forms (recommended: one mechanism); or
   `tail` alone.
4. **Caps and pacing** (§3.2, decided as recommended; a shell's first job past the board's count,
   the user, 2026-12-03): 4 jobs per shell and 6 background jobs board-wide as the
   admission bound, with one background step per shell per pass so a pass costs at most two
   steps per shell (recommended); or smaller caps.
5. **Ctrl-Z on raw-mode programs** (§3.4, decided as recommended): stays a key for the program, never stops it
   (recommended); or stop the editor/pager too (then the screen must be redrawn on `fg`, as
   detach's phase 3 does, which is real work).
6. **Order** (decided as recommended): phase 0 first for immediate value (recommended), or §3 first.
7. **What counts toward the caps** (§3.2, the user, 2026-12-02, after the costing on #652):
   stopped jobs and finished jobs whose output hasn't been shown count, with their held output,
   until resumed, killed or shown.
8. **Held output board-wide** (§3.2, the user, 2026-12-02): 16 KB across all rings, on top of
   the 4 KB per job; at the limit a job pauses (zero write space) and nothing is dropped.
   A shell that holds no ring may still take its first 1 KB step past it (the user, 2026-12-03,
   §3.2 "A shell's first job"): one step a shell at most.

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
