# cron: scheduled tasks

`cron` runs up to 16 entries on a schedule, one task at a time, with an SSH session's rights and
its output in the log (#673). The design, with the decisions behind it, is
[docs/design/cron.md](../../docs/design/cron.md); the user's side is `man cron`.

| File | What it does |
|---|---|
| `cron_sched.c` | Pure: the schedule words, `cron_due()` (a due minute in (previous, now] of local time), `cron_next()`, the once-a-minute tick (`cron_tick()`: DST changes, clock steps, pauses) and a `cron.tab` line. Host tests: `tests/test_cron_sched.c`. |
| `cron.c` | The table in RAM and `/var/conf/cron.tab` (saved through `.part` and `.old`, read from `.old` after a save a crash cut short; lines that don't load kept as they are; private, 0600, and a `.part` takes the table's mode: `cron_file.c`), no task started from a card that isn't adopted (`cron_port_card_adopted()`, docs/design/permissions.md §6), the tick from `cron_poll()`, the runner, the time limit, the crash marker and the `cron` command. Host tests: `tests/test_cron.c`, over the fakes of `cron_port.h`. |
| `cron_port.h` | What `cron.c` needs from the board: the clock and zone, the card's files, the `cron_off` setting, the crash marker, the reset reason. |
| `cron_board.c` | `cron_port.h` on the board: `timesync`, `tzshow`, `settings()`, POWMAN scratch 5, `resetwhy()`. |
| `cron_file.c` | `cron_port.h`'s files on the board, through the file layer (`src/fs`) as `FS_ROOT`: the table is root's (a script is tested as the entry's user). Host tests: `tests/test_cron_file.c`, over the layer's card in memory and over ext4. |

## How a task runs

- **The tick.** `cron_poll()` runs every main-loop pass. Once a card is mounted it reads the
  table (again when another card is mounted) and, the first time, checks the crash marker. On
  each new UTC minute, with a checked clock, it runs the `at boot` entries once, then asks
  `cron_tick()` for the span of local time since the last tick (started again after a clock
  step or a new zone). The entries due in a tick go on the waiting list (`st.queue`, at most
  one place per entry, so at most `CRON_MAX`), and start one at a time as the board is free:
  `queue_next()` takes root's entries first, in the order they came due, then the user who had a
  turn longest ago (`st.turns`, a counter at each user's start; a user who hasn't yet is first),
  the earlier entry of a user with two waiting (§8.1). An entry due while it is itself the task
  that runs, or while it already waits, is skipped, said once and noted to its owner; one due
  while another entry's task runs waits, so root's 03:00 entry runs at the end of a user's
  every-minute task instead of being skipped.
- **The runner.** A `shell_t` on `HEAP_SHELL`, allocated when a task starts and freed when it
  ends, bound to cron's own channel: nothing to read, no terminal (`columns` -1), `admin` false.
  `shell_bind()` puts it in `shell_nth()`'s list, so `rm -r` respects its working directory
  (`/`); it takes the eighth place there (the assert in `ssh/sshd.c` counts it). The entry's line
  runs as an inner line (`shell_sub_start()`/`shell_sub_step()`, as a script's line, #685): a
  question or a full-screen program stops it, and so does the time limit or `cron stop`, through
  the job's cancel with `stop_why` set, so the command prints why.
  `cron_is_runner()` says whether a shell is the runner. It is its entry's user's (permissions.md
  §8.1): `shell_set_user()` after the bind, the user's home as its working directory and as its `~`, the
  user's credential from `files_cred()`; a root entry's runner is root's (never the console's:
  `io->unattended`, so it never takes another shell's idle question, and records name it
  "scheduled entry N"). Nothing in cron treats the runner as "nobody" any more;
  `reboot` and `poweroff` are plain root's (`cron_restart_allowed()`), and Lua's `sos.reboot`
  and `sos.dmesg` go by the script's rights.
- **Whose an entry is.** Each entry has a uid (`entry_t.uid`; `user=<uid>` in the table after
  `limit=`, absent for root's, so a table from before reads as root's). A user's `cron` words
  work on their own entries (`mine()`; a number that isn't theirs answers "no entry"), root's
  on every entry; `on` and `off` stay root's. At most 4 entries a user and 12 for the users, a
  user's limit at most the default 10 minutes, and `add -u <user>` is root's. An entry whose
  user is none (the table is read, or the entry starts) is dropped and logged. `sd adopt`
  (`cron_switch_all_off()`) switches root's entries off and removes every other (the card's
  numbers are the old configuration's); `user del` and `config reset`
  (`cron_user_removed()`) remove a user's entries and stop their running task.
- **Output.** The channel's `write` gathers lines; a root entry's are logged at INFO on the
  daemon facility, `cron <n>: <line>`, ten a second at most (`log_quota_t`); `write_space` is 480
  (four lines, `space_max`) while the second's quota has the lines that may take (five when a line
  is begun), else 0, so commands that pace themselves wait. A command that asks for more room
  (`cp`, `rm`) goes on at 480; a message longer than that can still lose its end. Lines past the
  quota are counted. A user's go to `cron.log` in their home through
  `cron_port_user_log(cred, home, line)` (`cron_file.c`: as the user, private, past 64 KB
  `cron.log.1`), and the board's log has the run's start and end only; a Lua task's prints and
  `sos.log` go there too (`script_host.c`'s `job_line()`). A line that can't be written is said
  once a run in the log and the entry's note.
- **Notes.** `entry_t.note` (RAM; `note_t`): what an entry's owner reads in `cron` and `cron
  status` of a run that didn't happen: switched off after a crash, skipped (running, waiting,
  cron off), refused (no credential, no memory, a Lua script that didn't start), output
  not written. It goes at the entry's next start and at `enable`; a refusal is also written to
  the user's `cron.log`. A card not adopted loads none of its users' lines (kept as unread lines,
  root's to see); `cron_switch_all_off()` reads them for the adopt that removes them.
- **The crash marker.** While a task runs POWMAN scratch 5 holds the magic `0xC7A5`, 8 bits of
  an FNV-1a hash of the entry's line and its number (#830). The boot's first poll latches it and
  clears the register, card or not (#772). After a watchdog, fault or stack-smash reset, the
  first full load of the table disables and saves the entry it names, if the table has that
  entry with the same line (another card's entry of that number is left alone), and the log
  says so. After any other reset the latched marker is dropped.
- **The add check.** `cron add` runs `shell_sub_check_as()` for the entry's user (`SHELL_ROOT`
  for root's line, none for a user's) and refuses `sh` with a file the entry's user may not run
  (`cron_port_may_run(who, path)`: read and execute, any path; the same test the run's own open
  makes). A word no command knows, as a part's first or after a `|`, is refused, whatever it looks like: a name, a path, a
  pattern, a `$?` ("give the path", `names_script()` over `shell_line_unknown_words()`): a script run
  by its name (run-by-name.md §5) would change what an entry means when a file is added to a `bin`. Only the name of a program in `/var/bin` is taken,
  and `put_paths()` has written its whole path into the line before the check (`cron_port_installed()` looks at the card). A program or `sh` script of
  root's that others can change, or that has a directory above it that they can, is refused
  (`cron_port_untrusted()`, `files_untrusted_why()`). The run asks again where `sh` and `native`
  open their file (`cron_refuses()`), so a script's own lines count too; the log says it once a run, and `cron`
  looks at root's entries as they are now. A user's entry, and root's Lua task, are only warned of; the
  Lua task in the log at each run. A Lua task is
  exactly `lua [-p | -s] [-m <size>] [-f] <file>` (the options parsed by `script_opts_take()`, as the `lua`
  command parses them, #1137), with the file tested the same way. The probe is made at `cron add`,
  not when the table loads: a file unmarked later fails at its run and says so in the log.
- **Lua tasks.** No runner shell: `cron_port_lua_start()` starts the script as `lua -b` does,
  with the line's options and the entry's user, and whether that is root's schedule or a user's entry
  (`script_by_t`, which the start looks at again): the script has their credential and home, root's too; its log lines are tagged `cron <n>`; `-p` on
  a board without PSRAM is refused there, and logged as a refused run), and each pass asks its
  state by handle (`script_host_bg_state()`). The limit and `cron stop` ask it to stop
  (`script_host_bg_stop()`, as `kill`); the task ends once the script has, or 30 s later
  (`CRON_LUA_GRACE_S`) cron lets the script go, logged and recorded as failed, so a script stuck
  in a long C call doesn't hold the schedule. The tag goes into `start_job()`, set before core 1
  starts, so the first lines carry it.
