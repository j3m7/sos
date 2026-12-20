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
| `cron_file.c` | `cron_port.h`'s files on the board, through the file layer (`src/fs`) as `FS_ROOT`: the table is root's (the runner's own shell is unprivileged, as `FS_USER`). Host tests: `tests/test_cron_file.c`, over the layer's card in memory and over ext4. |

## How a task runs

- **The tick.** `cron_poll()` runs every main-loop pass. Once a card is mounted it reads the
  table (again when another card is mounted) and, the first time, checks the crash marker. On
  each new UTC minute, with a checked clock, it runs the `at boot` entries once, then asks
  `cron_tick()` for the span of local time since the last tick (started again after a clock
  step or a new zone). The entries due in a tick go on a short list and start in turn, one
  after another; an entry due while an earlier tick's task still runs is skipped and logged.
- **The runner.** A `shell_t` on `HEAP_SHELL`, allocated when a task starts and freed when it
  ends, bound to cron's own channel: nothing to read, no terminal (`columns` -1), `admin` false.
  `shell_bind()` puts it in `shell_nth()`'s list, so `rm -r` respects its working directory
  (`/`); it takes the eighth place there (the assert in `ssh/sshd.c` counts it). The entry's line
  runs as an inner line (`shell_sub_start()`/`shell_sub_step()`, as a script's line, #685): a
  question or a full-screen program stops it, and so does the time limit or `cron stop`, through
  the job's cancel with `stop_why` set, so the command prints why.
  `cron_is_runner()` says whether a shell is the runner. It has no user (so no rights), but
  `reboot` and `poweroff` are root's and the runner may still use them (`cron_restart_allowed()`),
  until each entry has an owner of its own (permissions.md §15, step 8); Lua's `sos.reboot` and
  `sos.dmesg` ask `lua_started_by_schedule_or_boot()`, which counts the runner too.
- **Output.** The channel's `write` gathers lines and logs each at INFO on the daemon facility,
  `cron <n>: <line>`, ten a second at most (`log_quota_t`); `write_space` is 0 while the second's
  quota is used up, so commands that pace themselves wait. Lines past the quota are counted.
- **The crash marker.** While a task runs POWMAN scratch 5 holds the magic `0xC7A5`, 8 bits of
  an FNV-1a hash of the entry's line and its number (#830). The boot's first poll latches it and
  clears the register, card or not (#772). After a watchdog, fault or stack-smash reset, the
  first full load of the table disables and saves the entry it names, if the table has that
  entry with the same line (another card's entry of that number is left alone), and the log
  says so. After any other reset the latched marker is dropped.
- **The add check.** `cron add` runs `shell_sub_check_as(0, ...)`, the script check against
  no rights, and refuses `sh` with a file the runner ("nobody") may not run (`cron_port_may_run()`:
  read and execute, any path; the same test the run's own open makes). A Lua task is
  exactly `lua [-p] [-m <size>] <file>` (the options parsed by `lua_opts_take()`, as the `lua`
  command parses them, #1137), with the file tested the same way. The probe is made at `cron add`,
  not when the table loads: a file unmarked later fails at its run and says so in the log.
- **Lua tasks.** No runner shell: `cron_port_lua_start()` starts the script as `lua -b` does,
  with the line's `-p` and `-m` (`lua_host_start_bg()`, its log lines tagged `cron <n>`; `-p` on
  a board without PSRAM is refused there, and logged as a refused run), and each pass asks its
  state by handle (`lua_host_bg_state()`). The limit and `cron stop` ask it to stop
  (`lua_host_bg_stop()`, as `lua stop`); the task ends once the script has, or 30 s later
  (`CRON_LUA_GRACE_S`) cron lets the script go, logged and recorded as failed, so a script stuck
  in a long C call doesn't hold the schedule. The tag goes into `start_job()`, set before core 1
  starts, so the first lines carry it.
