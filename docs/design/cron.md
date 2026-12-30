# Scheduled tasks (cron): design note (#673)

Status (2026-12-03): **built** in src/cron/: command and `sh` tasks (#743), then Lua tasks
(§6.2). The user decided every question below between 2026-12-01 and 2026-12-02 (on
#673, relayed by the Reviewer). The Reviewer decided §10. It builds on #652's job control and
#685's shell scripts.

## 1. The problem

SOS can't run anything at a set time. Housekeeping such as refreshing the manual pages after a
reflash (`man install`), the time zones (`time zone install`) or a mail sync needs someone at a
prompt. `/var/lua/autorun.lua` with `sos.every` holds Lua for good, keeps core 1 up, reaches only
`sos.*`, runs on intervals only and is off after a crash. Log rotation, NTS and health have their
own internal timers, none open to the user.

## 2. Decisions

| # | Question | Decided |
|---|---|---|
| 1 | What a task runs | a command line, a shell script (`sh <file>`, #685) or a Lua script, with no terminal; its output goes to the log |
| 2 | Rights | SSH-level: the runner's shell has `admin = false`. `cron add` refuses an entry whose line, or whose script's path, needs the console (§4) |
| 3 | Where the table lives | 16 entries, parsed into RAM from a file in a console-only path (the costing's design A) |
| 4 | Schedule syntax | a subset: `every <n>m\|h\|d`, `at HH:MM [daily\|<weekday>[,...]]`, `at boot` |
| 5 | Time | runs only with a checked clock (`timesync_clock_checked()`: the RTC set and no boot NTS check owed; on images without NTS, the RTC); in the local zone if one is set, else UTC; a time skipped or repeated by DST runs once; missed runs aren't caught up |
| 6 | Overlap and limits | one task at a time; entries due in the same minute run in turn; an entry due while an earlier minute's task runs is skipped and logged; a time limit, 10 minutes by default, set per entry, stops the task as Ctrl-C does |
| 7 | Memory | one runner shell while a task runs; the table a fixed array |
| 8 | Logging and status | every start, end, skip and stop logged; `cron status`, `cron stop`, `cron off`/`on` |
| 9 | Crash behaviour | a crash or watchdog reset during a task holds only that entry, logged, until `cron run <n>` or `cron enable <n>` |
| 10 | Log rotation | stays on its own timer (the Reviewer, 2026-12-02) |

Also decided: Lua doesn't run shell commands (#415), so a task that needs commands is a shell
script. Scripts a task runs live where its user may run them (*changed by permissions.md §8.1: a schedule per user*). Lua tasks have interactive scripts' 128 KB
limit. Each entry is its user's: its commands work on the caller's own entries, root's on all, and `on` and `off` are root's (*step 8*). `cron off`
persists across reboots.

## 3. The table

### 3.1 Entries and the file

At most `CRON_MAX` 16 entries, each numbered 1 to 16 (the smallest free number when added; a
number is never reused while its entry exists). They are kept in `/var/conf/cron.tab`. It is
root's, 0600: users never open it, and `cron` writes it for whoever ran the command. Since
permissions.md §8.1 each user adds and changes their own entries. It is read at boot,
after the card is mounted, and again when the card changes (#446). When an entry is to start
and no card is mounted, the card that is in is mounted and its table read first. The entry starts
only if that table has it too, with the same line, for the same user, and on (`cron run` starts one
that is off); otherwise the log says that it wasn't started. If the card can't be mounted, entries
wait, and it is tried again every minute. With no card in the socket, or one that is to stay
unmounted (`sd unmount`, a card job), entries start from the table read last. On a board without
card detect, a card that fails at once can't be told from none. Nothing is hand-edited: the
file is written whole by `cron add`, `cron del`, `cron enable` and `cron disable` (and the crash
rule, §8). In an order a crash at any step can't lose it in: `cron.tab.part` written, `cron.tab`
renamed `cron.tab.old` (an `.old` an earlier save left is removed first, but only while
`cron.tab` is there), `.part` renamed `cron.tab`, `.old` removed. A boot that finds no `cron.tab`
reads `cron.tab.old` and logs it (`cron: /var/conf/cron.tab is missing (a save was cut short):
cron.tab.old read`); the next save puts things right. The host tests cut the power after each
step. A table that can't be read at all (a card error, a file over the limit, no memory for the
buffer, an entry or the lines that didn't load, #889) leaves no entries, is logged once and is
read again every 10 s, or after 50 times what the failed read took if that is longer (a card that
gives no answer can hold the main loop for 6 s at each); until a read works, saves are refused (`cron` and every change say so),
since a save would write the entries in RAM, none, over the file (#770). `at boot` entries and
the crash marker (§8) wait for that read. One line per entry:

```
3 at 03:15 mon,thu limit=20 on sh /var/conf/scripts/refresh.sh
```

That is: the number, the schedule, the limit in minutes (`limit=` only when it isn't the default),
`on` or `off`, and what it runs. A line that doesn't load is logged (`cron: /var/conf/cron.tab:4:
...; not loaded (the line is kept as it is)`) and kept: `cron` lists it, and each save writes it
back as it was, after the entries, so that nothing in the file is lost by a save (the crash rule's
included). A line doesn't load when it doesn't parse, repeats a number, has a command line over
`SHELL_LINE_MAX`, or fails the add check (§3.2, §4): the file is checked as `cron add` checks,
against a file written some other way. The others load. A kept line never stops a save: when
the entries leave no room for the kept lines in the file's budget (`CRON_TAB_MAX`), they are
dropped, each logged as it was first. `cron del <n>` drops the kept lines numbered n with the
entry (they would load as entry n once it is gone), logged the same way. When another card's
table is read, only the entries it has too keep their turn (§6.1).

In RAM each entry keeps its parsed schedule, number, limit, flags, last run (when, status) and a
pointer to its line, copied at its own length onto the heap (`HEAP_SHELL`). The static part is
40 B per entry, 640 B for 16 (`sizeof(entry_t)` on the board, #775), and the lines typically
under 1 KB in all.

### 3.2 What an entry runs

Three kinds, told apart by the first word:

- `sh <file>`: a shell script (#685). The file must be one the runner may run (read and execute
  for it, any path; permissions.md §7 ended the root-only path rule of #820) when added. Its contents are checked
  when it runs, by the script's own check (`man sh`), on the runner's shell, which is its entry's user's (*permissions.md §8.1: a user's entry has no rights beyond theirs, a root entry's runs as root*), so a line the user may not use then refuses the whole script before anything runs.
- `lua <file>`: a Lua script, run as `lua -b` runs one (output to the log), but tracked to its
  end (§6.2). The file must be one the runner may run, as for `sh`.
- anything else: one command line, as typed at an SSH prompt. When added it gets the checks
  #685 gives a script's lines (`shell_sub_check()` on a non-admin shell): quotes, no `&`, a known
  command, not full-screen, no admin-only command or word. Pipes and `>` work. A `>` path is
  checked by the command itself at run time, as at a prompt.

`cron add` doesn't read a script's contents (decided 2026-12-02): the run's own check does that,
against the file as it is then.

## 4. Rights

A task is unattended, so it runs on a shell bound to the runner's channel (§6.1), with `admin =
false`: what an SSH session may do, and nothing more. Console-only commands (`passwd`, `config`,
`time zone <name>`, `key`, `net ip`, ...) are refused by their own run-time checks, and are
refused earlier by `cron add`'s check where the tables mark them.

A task runs what its entry names with its own (SSH-level) rights. But a script's author decides
what it does, so only the console may write the table and the scripts it names: the table is in
/var/conf, and a script the runner may not run is refused by `cron add` (`cron: <file>: not marked to run:
chmod +x`; permissions.md §7 replaced the path rule by the file's mode). That closes the route by which an SSH session could put
lines into a script the console runs on a schedule. #740's review noted that a file others can
write can change under a running script even with #685's identity check (SFTP can set a file's
date back), and this rule is what keeps cron out of that case.

Commands over SSH that mean something different when unattended:

| Command | Unattended |
|---|---|
| `wall`, `chat` | `wall` fails (`wall: this shell can't send messages`): the runner isn't a chat peer, only the console and SSH sessions are (`chat_register()`), so a shell task can't message the sessions (#775). A `lua <file>` task still can: `sos.wall()` posts to every shell as `cron <n>` (`serve_wall()` in `script_host.c`). `chat` is full-screen: refused when added |
| `reboot` | any shell may reboot, cron's runner included, but not in the first 10 minutes after boot (`CRON_REBOOT_MIN_S`, as `sos.reboot()`'s `SCRIPT_REBOOT_MIN_S`): refused there, the task fails and the log says why. So an entry that reboots (`at boot` above all) can't keep the board in a loop, a crash-free reboot not being caught by §8's marker (#769). `cron add` warns for `at boot` with a `reboot` word in the line; a script's own `reboot` is caught at run time |
| `mail send` | always asks for `yes` before sending, so it stops the task ("asks a question"): mail can't be sent by cron |
| `fetch`, `http` | work; a TLS connection is admitted by the usual checks (`tls_admit`), and a refusal fails the task |
| `ssh key add`, `time sync sntp`, ... | console-only: refused when added |
| any other question (`lua` with no file) | stops the task: "asks a question" (#685's rule) |

## 5. Schedules and time

### 5.1 Syntax

```
every <n>m | <n>h | <n>d        n from 1; minutes 1-1440, hours 1-24, days 1-366
at HH:MM [daily | <day>[,<day>...]]   days: mon tue wed thu fri sat sun; "daily" is the default
at boot
```

- `every <n>m` and `every <n>h` are due when the local minutes since midnight are a multiple of n
  (`every 15m` at :00, :15, :30, :45; `every 5h` at 00:00, 05:00, ... 20:00, and 00:00 again).
  So they line up with the clock and don't drift with the board's uptime. A period that doesn't
  divide a day restarts at midnight.
- `every <n>d` is due at 00:00 local on the days whose number since 1970-01-01 is a multiple of
  n.
- `at HH:MM` is due at that local time on the days given.
- `at boot` is due once per boot, as soon as the clock is checked (§5.2) and the card is
  mounted: a single run, not caught up if the clock is never checked.

`cron add` parses the schedule and says when it will next run: `cron: entry 3 added: next run
2026-12-03 03:15 CET`.

### 5.2 The clock

Nothing is due until `timesync_clock_checked()` (decided 2026-12-02): the clock is set and no
NTS check of it is owed (time-trust.md §3.4). Concretely:

- On a board with the network (an image with NTS): the RTC's time counts once the boot check
  has found it inside its window, or after the NTS sync the check asked for was accepted. A sync
  by hand (`time sync`) counts too.
- On an offline or pico2 image (no NTS; the images releases publish): a set RTC counts, the
  battery-backed RTC set with `time set` on the console. Cron works on every image.
- Before the network is up, the boot check hasn't looked: an RTC time doesn't count yet, so
  `at boot` waits for it (it ran 2.8 s after boot on an unchecked RTC before this was fixed).
  A Wi-Fi network that is set but unreachable (out of range, a wrong password) keeps it waiting:
  the network may come back and do the check. A board whose network can't come up at all (the
  Wi-Fi chip didn't start, no Wi-Fi network set) counts a set RTC as an offline image does: no
  check will come. (`timetrust_clock_checked()`.)
- A clock that was never set (no RTC time, no sync) holds everything.

While the clock isn't checked, `cron status` says `cron: on, waiting for the clock`, and `cron`
lists the entries with `next run: when the clock is checked`. Due times pass without runs
meanwhile, and no catch-up follows. `at boot` runs once the clock becomes checked.

Times are local when a zone is set (`time zone <name>`, tzrule.h), else UTC.

### 5.3 The tick, DST and clock steps

Once a minute (on a minute boundary of the UTC clock, from the main loop) cron takes the local
time now and the local time at the previous tick. An entry is due when one of its times falls in
**(previous, now]**:

- Normal minutes: the interval holds one minute: each time runs once.
- DST forward (02:00 to 03:00): the interval is (01:59, 03:00]: a time in the gap (02:30) falls
  inside it and runs once, at the jump. A time at 03:00 runs once too.
- DST back (03:00 to 02:00): the next interval is (02:59, 02:00], which is empty, so nothing runs
  until local time passes 02:59 again. A time repeated by the change (02:30) ran the first time
  and doesn't run again.
- A clock step (a sync that moves the clock, `time set`) or a pause (the board was off, the clock
  became checked): when UTC moved by more than 2 minutes since the previous tick, either way,
  the tick only sets "previous" to now. Missed runs aren't caught up (decided). A step back of
  2 minutes or less (a sync correcting a fast clock) keeps the highest local time ticked, as a DST
  change back does, so a minute ticked just before the step doesn't run again (#771). A DST
  change moves local time but UTC only by a minute, so it is never taken for a step.
- A new zone (`time zone`, `config reset`, provisioning; `cron_port_zone()` changes): local time
  moves by up to a day either way. The tick starts again too, as after a step: a move west
  would otherwise look like a DST repeat of hours (nothing would run until local time caught
  up), and a move east would run all of the skipped hours' times at once.

The schedule maths is pure C over tzrule.h (`cron_due(entry, prev_local, now_local)`, a local
time as a broken-down struct), so the host tests cover every case above: the gap, the repeat,
steps, `every` periods that don't divide a day, weekdays, leap days and the year end.

## 6. Running a task

### 6.1 The runner

One task at a time on the whole board (decided). A tick's due entries (and at boot, the `at
boot` entries with the first tick's) run in turn, one after another, each with its own limit
(the user, 2026-12-02): an hourly entry isn't starved by a 15-minute one due in the same minute,
and every `at boot` entry runs. A small list holds them (at most 16, the entries' numbers). An
entry runs when its turn comes if it still exists, is enabled (§8) and cron is on (§7).

An entry that comes due while an earlier tick's task still runs (or its list isn't done) is
skipped and logged: `cron: entry 3 skipped: entry 1 is still running`. It isn't run later.
`cron status` shows the list: `waiting, due in the same minute: entry 2, 3`. `cron del` takes
an entry off it; `cron stop` ends the running task and the next in the list starts.

While a task runs, a deleted entry's number isn't given to a new one: the end's log line and the
crash marker (§8) name the task's entry.

The runner (`runner_t`, 4648 B on the board: its `shell_t`, 3336 B, the inner line's state, the
line, the output line) is on `HEAP_SHELL`, allocated when the task starts and freed when it ends (`HEAP_BULK`, #1164: in PSRAM on a Pico Plus 2 W
while the pool has room, else in SRAM only while 64 KB stays free; psram.md §5), bound to a
channel of cron's own:

- `read` gives nothing; `columns` is -1 (no terminal: no progress lines, no screen); `admin` is
  false; `logout` is NULL.
- `write` gathers bytes into a line buffer (`LOG_LINE_MAX`) and logs each line at INFO on the
  daemon facility, tagged with the entry: `cron 3: <line>`. Control bytes show as `.`, as
  `lua -b` does. A long line continues on the next log line.
- `write_space` is four log lines (480 bytes) while the second's rate limit has room for them,
  else 0; a command that asks for more room at once goes on at that (`space_max`), and a longer
  message can lose its end. Output past the limit (as
  `sos.log`'s, script_log() in script_host.c) is dropped and counted: `cron 3: ... (N lines not
  logged)`. Commands that pace themselves wait instead.

The runner shell isn't in `shell_nth()`'s list as a session: `who` doesn't show it. But it is in
the list `rm -r` asks (#675), so a task's working directory is protected like any shell's. Its
working directory is `/`.

The entry's line runs with `run_line()`'s parse (no history, no lock gate, no `&`, which the add
check refused). It runs as an inner line, as #685 runs a script's (`shell_sub_start()` /
`shell_sub_step()`), stepped by the main loop once a pass. So a question, a full-screen program,
`kill`, Ctrl-C and the time limit all go through the paths #685 tests.

### 6.2 Lua tasks

`lua <file>` starts the script as `lua -b` does, with output to the log. It is refused, and
logged like a skip, when:

- another script runs: one Lua script on the board, a user's, the autorun's or cron's;
- core 1's stack, its buffers and 24 KB of state don't fit above the 64 KB reserve (#710's
  `lua_mem_start_check()`).

Unlike `lua -b`, cron keeps the task until the script ends. That needs one change in script_host.c:
`script_host_start_bg(path, tag, &handle)`, whose state cron polls (`script_host_bg_state()`), with
the stop path that `lua stop` uses (`script_host_bg_stop()`). The limit is 128 KB (decided), so on
a loaded board a Lua task can stop with "not enough memory" once #710's reserve applies. That is
logged as a failed run.

### 6.3 The time limit and stopping

Each entry has a limit, 10 minutes unless `limit=<m>` (1 to 1440) was given when added. When a
task reaches it, cron ends it as a session's end does (`shell_end_because(runner, "the time
limit")`): the line's job hears its cancel, and `shell_stop_reason()` gives commands the reason
they print. A Lua task is asked to stop through `script_host_bg_stop()` (as `lua stop`), and the
task ends when the script has stopped. A script stuck where the stop can't reach it (a long C
call, such as an HTTP request with a long timeout) gets 30 s (`CRON_LUA_GRACE_S`). Then cron lets
it go: `cron: entry 3 didn't stop within 30 s: Lua is still running it`, the entry's run is
recorded as failed, and the schedule goes on. The script runs on as Lua's own (`lua ps`, `lua
stop`); later Lua entries are refused while it does, and shell tasks run. Cron doesn't reset
core 1. Logged: `cron: entry 3 stopped: the time limit (10 min)`.

`cron stop` (the caller's own task, or any for root) does the same, with the reason `cron stop from <session>` (`console`,
`ssh <key name>`), and it is logged with that session.

### 6.4 The end

`cron: entry 3 'sh /var/conf/scripts/refresh.sh' ended: ok after 41 s` (`failed`, `stopped`,
`refused`). It is logged at NOTICE, and at WARNING when the task failed. The entry's last run and
status are kept in RAM for `cron` and `cron status`, and lost at reboot. A failed task doesn't
stop the schedule.

## 7. On and off

`cron off` (console) stops new tasks: entries that come due are skipped and not run later. The
first skip of each entry in an off period is logged (`cron: entry 3 skipped: cron is off (said
once until cron is on again)`), not every one. A running task finishes; `cron off --stop`
also ends it, as `cron stop` does. A task whose own line says so isn't ended: it finishes. `cron on` turns it back on.

Off is a setting (`settings()->cron_off`, one byte in `sos_config_t`, which has 788 B spare), so
it persists across reboots. The boot log says `cron: off (cron on turns it on)` while off, and
`cron status` shows it.

## 8. Crashes

While a task runs, `powman_hw->scratch[5]` holds a magic value, 8 bits of a hash of the entry's
line and the entry's number (glitchdet.c owns POWMAN scratch 0-4; `watchdog_hw->scratch` is fault.c's and the SDK's). The
register keeps its value across a watchdog or fault reset, but not across a power loss.
The build adds the owner of each register to glitchdet.c's comment, so the next user sees 5 is taken. The register is cleared when the task
ends. cron's first poll of each boot reads the register into RAM and clears it, card or not, so a
marker a `reboot` or a boot without a card left can't wait for a later crash (#772). The hash
is of the line as held in RAM, which `cron add` keeps as a reload reads it (spaces before a
single quoted word dropped, #890), so it matches after the reset. When the first table is read
in full (§3.1: not while it counts as unread), if the reset was a crash or watchdog reset
(`wdog_caused_reset()`, the fault record) and the marker names an entry the table has with the
same line (not another card's entry of that number):

- that entry is disabled (`off` in the file), so a task that brings the board down doesn't do it
  every time it is due;
- the boot logs `cron: entry 3 was running at the crash (watchdog timeout): disabled ('cron run 3'
  tries it, 'cron enable 3' puts it back)` (within a log line's 160 bytes).

Other entries run as usual. A power loss during a task holds nothing (it isn't the task's
doing). `cron run <n>` runs an entry once, enabled or not, if no task runs or waits: for testing
an entry and for trying a disabled one. It queues the entry, and the next `cron_poll()` starts it,
so the task's command runs at the main loop's depth rather than under the typed line (or a
script's). Until then `cron status` shows it, and `cron stop` or deleting the entry drops it.

## 9. Commands

```
cron                                list the entries: number, schedule, on/off, limit, what, last run and status
cron status                         on/off/waiting for the clock; the running task (entry, what, run time, time
                                    left); the next due runs
cron stop                           end the running task
cron add <schedule> [limit=<m>] -- <what>    (console only)
cron del <n>                        (console only)
cron run <n>                        run it now, once (console only)
cron enable <n> | disable <n>       (console only)
cron on | off [--stop]              (console only)
```

`--` ends the schedule's words, so a `what` that starts with a schedule word isn't misread. The
add check runs before anything is written, and a refusal says why:

```
sos> cron add at 03:15 mon,thu -- config reset
cron: config reset: only on the serial console
sos> cron add every 6h -- sh /var/lua/x.sh
cron: /var/lua/x.sh: not in a console-only path (/var/conf, /sys)
```

`cron status` and `cron stop` are allowed over SSH (decided): they change nothing stored. The
rest is console-only, checked by the commands and flagged `SHELL_ROOT` on their words for Tab.

## 10. Log rotation

Log rotation stays on its own timer (`log rotate at HH:MM`). It must work with no cron entries,
and on a board without a checked clock it already runs by the RTC.

## 11. Memory and cost

From the costing on #673:

- Idle: 0.6 KB static for 16 entries, plus the lines on the heap (typically under 1 KB).
- While a shell task runs: the runner, about 4.5 KB (its shell, the line and the output line),
  plus what the command itself takes, as if typed. A `sh` task adds #685's 1 KB per nesting level.
- While a Lua task runs: what any `lua -b` script takes (63.5 KB for a small one with core 1
  parked, measured on dev-1).
- Flash: about 5-8 KB.

## 12. Build plan

One PR after #740 merges:

1. `cron_sched.c` (pure): schedule parse, `cron_due()`, the next-run calculation, the table file
   format. Host tests: the syntax, every case in §5.3 (DST gap and repeat, steps backward and
   forward, a pause), weekdays, `every` periods that don't divide a day, leap day, year end.
2. `cron.c`: the table in RAM, the tick, the runner channel and shell, the time limit, crash
   marker, the commands. Host tests over a fake clock and card: one task at a time with skip
   logged, the limit, `cron stop` from an SSH shell, off persisting through a settings reload,
   off with and without `--stop`, an entry needing admin refused at add, a non-protected script
   refused, a script whose admin line is refused at run, a crash marker disabling its entry,
   output lines in the log with the entry's tag, the rate limit.
3. script_host.c: `script_host_start_bg()` / `script_host_bg_state()` / `script_host_bg_stop()`.
4. `man cron` (saying that scheduled mail sending isn't possible: `mail send` always asks for
   `yes`, §4), docs/commands.md, feature-review steps, docs/system.md's heap table.
5. Board: `cron add every 1m -- uptime` and the log; a `sh` script task; a task killed by its
   limit; `cron stop` from SSH; `cron off`, a reboot, still off; a forced watchdog during a task
   (`crash` on a test build) disabling its entry; a Lua task; a DST change with `time set`
   around a zone's change.
