# lua: scripts on core 1 (prototype)

Lua 5.5 (`lib/lua`) runs on the second core, so a script can compute flat out without slowing
the main loop on core 0. Core 1 only computes. Anything that touches the system (the card, the
log, the clock, a shell) is a request that core 0 answers.

The files that name no language are in `src/script` (its README lists them): core 0's side
(`script_host.c`), core 1's requests and output (`script_core1.c`), the mailbox (`script_bridge.h`) and
others below. `lua_lang.c` describes Lua to them.

```
core 1: lua_core1.c, script_core1.c     core 0: script_host.c (main loop)
  interpreter, `sos` library  ──req──►  script_host_poll(): one request a pass each
                              ◄──ans──  (files, log, time, HTTPS)
  print() ──► output ring buffer ─────► drained into the shell that started the script
```

`tests/test_lua_core1.c` runs all of core 1's side on the host, against a core 0 made up in
`tests/lua_core1`: each `sos` function, with every request in turn failing or stopped. It compares what
core 1 asks, prints and leaves with `tests/lua_core1/record.txt`. A change there is either a mistake or
meant: `--show` prints the runs, `--write` makes the file again.

## `script_bridge.h`: the shared state

- **One request mailbox** (`script_req`): core 1 fills in the request (`LR_LOG`, `LR_TIME`,
  `LR_READ`, `LR_WRITE`, `LR_LIST` (and `LR_DIR_CLOSE`), `LR_REMOVE`, and `LR_HTTP_REQUEST`,
  `LR_HTTP_READ`, `LR_HTTP_CLOSE` for `sos.http`), adds one to its number (`seq`), and waits
  until the answer (`script_ans`) has the same number.
- **A 2 KB output ring buffer** for the script's output.
- **Each side writes its own memory** (docs/design/lua-arena.md §5.4). What core 1 writes (`script_req`,
  `script_left`, `script_out_head`) is a `script_own_t`, what core 0 writes (`script_job`, `script_ans`,
  `script_out_tail`) a `script_told_t`, and core 1 only reads that. On the Plus 2 W both are in the script's piece
  of memory, the second in a region it can't write; on the Pico 2 W they are statics. The names are for core 1's
  side. Core 0 goes by its own record (`job_t`), and the runner by its own (`script_runner.c`). The statics of the
  files that run on core 1 are in one linker section (`core/core1_statics.h`), marked `CORE1_STATIC_SCRIPT`, or
  `CORE1_STATIC_LUA` for Lua's own. A static that code on core 1
  writes needs the mark, and starts at 0.
- **Core 0 takes nothing from core 1 on trust.** It copies a request once (`req_take()`), works on
  the copy, and bounds lengths and strings, those in the payload too (`req_text()`). The one pointer
  it follows is the body of a `sos.http` request, checked with `core1_owns()`; the rest of that
  request is packed into the payload (`script_http_ask.c`).
- **Memory:** the mailbox's 4 KB payload and the output ring are one heap block (`lua` in
  `mem`), allocated by core 0 when a script starts and freed when it has ended. Core 0 sets the
  pointers before it starts the job and clears them only after core 1 has reported it done, so
  core 1 never sees them change. With no script running they cost nothing.
- **The stop** that core 0 asks on Ctrl-C, or when the session ends, is the core 1 runner's
  (`core1_stop()`, `core1_stop_asked()` in `core/core1.h`).
- **Hand-over:** one side writes the data, then its number after a memory barrier
  (`__dmb`); the other side sees the number, then reads the data. `__sev`/`__wfe` wake the
  waiting core.

## `lua_core1.c`: the interpreter

- **Each script gets a fresh Lua state** with the safe standard libraries (base, string, table,
  math, utf8, coroutine, package) plus `sos` and `os` (`lua_os.c`). There's no `debug`, and `io` (`lua_file.c`)
  has no `popen` or `tmpfile`. `lfs` (`lua_lfs.c`) is in `package.preload`: a script that doesn't `require` it
  has nothing of it in memory.
- **Text only:** every chunk loads as source, never bytecode, which Lua doesn't verify (a
  crafted chunk reads and writes outside the Lua stack, #476). SOS's loaders pass mode `"t"`,
  and `lua_sandbox.c` wraps the global `load` to do the same and removes `string.dump`. Lua's code that reads
  and writes bytecode isn't in the image: `lua_bytecode.c` refuses in its place.
- **`require`:** SOS's own package library (`lua_package.c`, after Lua's `loadlib.c`, without the loaders of
  files and C libraries), with `package.searchers` `{preload, sd}`. The sd searcher tries each `package.path` template (default
  `/var/lua/lib/?.lua;/var/lua/lib/?/init.lua;./?.lua;./?/init.lua`, set in `lua_port.h` from
  `core/cardpaths.h`; for a script started from a file, `lua_script.c` puts
  `<its directory>/?.lua;<its directory>/?/init.lua` in front, #1141, then a user's
  `<home>/lib/?.lua;<home>/lib/?/init.lua`: `script_job.home`, `/home/<name>` of the user the script
  runs as when that home is theirs, empty for root's scripts and "nobody"'s, set by `job_home()` in
  `script_host.c`; `lua -e` and the prompt get the lib alone) by reading the file
  through core 0 (`LR_READ`). Only "no such file" (`SCRIPT_REQ_NOT_FOUND`), or a template whose
  path would be over `SCRIPT_REQ_PATH_MAX` (a deep script's directory), moves on to the next
  template; any other failure, such as no SD card, is raised. `package.searchpath` searches
  the card too. Chunks load as text only, and there are no C modules (no `package.loadlib`,
  `cpath` is empty). Each nested `require` is one C nesting level.
- **Arguments (#1135):** core 0 packs the words after `lua <file>` into one heap block
  (`script_job.args`, each word with its NUL; freed when the script ends) and core 1 unpacks them
  before the script's first line into the global `arg` and the main chunk's `...`
  (`lua_script.c`, pure Lua C API, `tests/test_lua_script.c`). They are bounded by the shell's
  line, 256 bytes. `lua -e`, the prompt, autorun and cron's scripts pass none.
  A file whose text starts with `#!` (a script run by its name) is loaded by `lua_script_load()`
  with that line made a comment: a reader gives `--` and then the text from its second byte, with
  no copy, so error messages keep the file's line numbers.
- **Stopping (#1431):** no hook is installed while a script simply runs: any count hook makes
  the VM take its hook path before every instruction, which halved script speed. A hardware
  timer alarm whose interrupt runs on core 1 sets a count hook of 1 on the running thread every
  50 ms (`lua_sethook()` may be called from a signal); the hook adds a heartbeat, checks the
  cancel flag and removes itself. The running thread is kept by `sos_lua_resume()` and
  `sos_lua_closethread()`, which `lcorolib.c`'s calls go through (`lua_port.h`), so a coroutine
  in a tight loop is stopped too. A request always gets an answer, so waiting for one never
  hangs.
  - **`pcall` can't keep a script going.** Once the flag is set, `interrupt()` makes the hook
    run before every instruction, in the current thread and the main one, and raise
    "interrupted" each time. A script that catches the error ends at its next instruction
    outside a `pcall`, and the main chunk is never inside one. Coroutines inherit the hook from
    the thread that creates them, and one resumed later gets the tick's. `os.exit()` ends a
    script the same way, with a status of its own (`leaving`).
  - **Two places Lua runs code with hooks off** are closed off. `xpcall` is wrapped, so its
    message handler is skipped while stopping: an error raised by the hook runs the handler with
    hooks off. `setmetatable` is wrapped to refuse `__gc`, since finalizers also run with hooks
    off, including all of them at `lua_close()`.
  - **Not covered:** one long call into C that has no check of its own can't be interrupted until
    it returns. These have one: the pattern matcher and the plain search (`lstrlib_sos.c`), the
    table library and `require` (`lua_libtick.c`), `load`'s reader (`lua_sandbox.c`) and `sos.la`.
- **Memory** (`lua_mem.c`, docs/design/lua-arena.md §5.1): on the Plus 2 W (`LUA_ARENA`) the runner
  takes the script's whole limit as one arena when it starts, and Lua's allocator is a TLSF over it:
  a script never enters the allocators core 0 uses. On the Pico 2 W its blocks come from the heap
  shared with core 0 (malloc is mutex-protected), capped at 128 KB. Both keep the request payload,
  the output ring and the arena's allocator in one SRAM block, the runner's too
  (`core/core1_mem.c`).
- **Core 1 itself is the runner's** (`core/core1.c`, docs/design/card-jobs.md §3), not Lua's:
  Lua is one task kind (`lua_kind`, `lua_core1.h`). The runner launches core 1 on its 32 KB
  stack from the heap (the SDK's 4 KB core 1 stack would be too small for Lua, and the scratch
  banks are core 0's stack), paints the stack before each task so `core1_stack_use()` (shown by
  `mem`) reports how deep it went, lets core 0 pause core 1 for flash writes
  (`flash_safe_execute_core_init()`), keeps core 1 warm between scripts and parks it 30 s after
  the last. Whether a script runs, the stop asked of it and its heartbeat are the runner's
  (`core1_task`); Lua's own state with core 0 (the request mailbox, the output ring, the job's
  settings) stays in `script_bridge.h`.

## `script_host.c`: core 0's side

- **The `lua` command** (`lua -e '…'` or `lua <file>`) runs the script as a shell job: the
  shell drains the output ring buffer as fast as its channel takes it.
- **Background scripts** (`lua -b <file>`, and `/var/lua/autorun.lua` at boot) have no owner shell:
  `background` is set instead, and `script_alive()` (owner or background) is what lets requests
  change files. `script_host_poll()` drains their output into the log a line at a time (control
  characters as `.`; long lines continue on the next), and logs how they ended. Each pass drains
  only what core 1 had written when it started: core 1 refills the buffer as it's drained, so
  "until it's empty" would never end with a script printing in a loop. At most 10 lines a second
  are logged; the rest are counted and reported. `ps` and `kill` work on whatever runs, and `kill` and the path and arguments `ps`
  shows are for the script's starter and root (`script_may_control()`, script_rights.c: `start_job()`
  records the starter's uid and name, `starter_uid` and `starter_name`; a script of cron's or
  the boot is "nobody"'s). `start_job()` also keeps the script's file credential, `cred`
  (permissions.md §8): `files_cred_own(script_uid(sh))`, the starter's record with root's,
  a root entry's runner's and no shell's turned into "nobody" (a user's entry's runner is that user), and the start refused when the table has
  no record for the user. It stays with the job, since a `lua -b` script outlives its shell, and
  is taken back in `finish()`, after which `cred_of()` says "nobody"; `user del` stops a script of the removed user's
  (`script_host_stop_user()`) and turns its record into "nobody"'s (`files_cred_removed()`);
  a prompt stopped while its shell waits for a line is closed from `script_host_poll()`, which hands
  the shell back (`shell_cancel_question()`).
- **The gate** (docs/design/groups.md §5): `start_job()` first asks `gate_refusal()`, for every
  start (`lua <file>`, `-e`, the prompt, `-b`, cron's tasks through `script_host_start_bg()`, the
  boot's autorun, and a script run by name, which is a `lua <file>` line): the starter's
  credential, `files_cred_of(script_gate_uid(sh, bg_uid))` (script_rights.c; never the script's, which
  is "nobody" for root's), must execute `/sys/bin/lua` (`stage_gate_allows()`, files/stage.c):
  `lua: not allowed (ls -l /sys/bin/lua)`. No card, not adopted, no file or one that can't be
  read: root only, the refusal saying why.
  `script_host_user_running()` is `group leave`'s word about a script that runs on.
- **Autorun:** `autorun_check()` runs from `script_host_poll()` 3 s after boot. Never from a card
  that isn't adopted (`fs_card_not_adopted()`, docs/design/permissions.md §6): logged, not run. If the card won't
  mount yet but a card answered (slow, a passing error, a card job holding it), it tries again
  every 2 s (quietly) until 13 s, and then logs `lua: /var/lua/autorun.lua not started: ...`. No
  card stops it at the first try, and no card or no file stay silent (#519). It starts
  `/var/lua/autorun.lua` if the card has one, unless the last reset was a fault (`fault_last()`) or the
  watchdog (`wdog_caused_reset()`): a script that brings the device down then doesn't run again
  at every boot.
- **`sos.reboot`** (`LR_REBOOT`): `serve_reboot()` logs the script's tag and reason (kern, so
  it's in the same log as `reboot`) and restarts with `wdog_reboot()`, which `reboot` uses too.
  It refuses in the first `SCRIPT_REBOOT_MIN_S` (10 minutes) after boot, logging the refusal: a
  normal restart doesn't count as a crash, so `/var/lua/autorun.lua` runs again, and without the wait a
  script that reboots at once would loop. It, like `sos.dmesg` (`serve_info()`), is for a
  script "started by root's schedule or the boot" only: `start_job()` sets `sched_started` from
  `script_started_by_schedule_or_boot()` (a start with no shell, cron's Lua task or autorun, or
  from cron's runner), and any other script gets an error (permissions.md §8, §10; step 8
  will ask the entry's owner instead).
- **The prompt** (`lua` alone) is a question (`shell_ask_eof`) whose answers are lines of Lua.
  Each line runs as a short shell job (`repl_step`): it hands the line to core 1
  (`script_job.repl_line`, then one more on `repl_seq`), shows the output, and asks again (`>` or `>>`).
  Ctrl-C while a line runs sets `cancel` and goes back to the prompt at once; the next line waits
  until core 1 has stopped the old one, and its leftover output is dropped. Ctrl-D (`SHELL_EOF`)
  or `exit` sets `repl_quit`. If the owner's shell is neither answering the prompt nor running
  one of its jobs, its session has ended, and `script_host_poll()` closes the prompt.
- **Timers** (`sos.every`, `sos.after`, `sos.cancel`) are kept in a registry table, id ->
  `{fn, due, every}` (`time_us_64()` microseconds). `run_timers()` runs after the main chunk
  returns: it waits for the earliest (looking for a stop at each tick), runs it with the traceback
  handler, and reschedules a repeating one (skipping runs missed meanwhile). The script ends when
  no timers are left, when stopped, or when a callback raises an error.
- **Core 1's side of the prompt** (`run_repl` in `lua_core1.c`) keeps one Lua state for the
  session and waits for each line. A first line is tried as `return <line>` so expressions print
  their value; a syntax error at `<eof>` means the statement continues, and the text is kept for
  the next line. After a Ctrl-C it removes the hook that `interrupt()` left running every
  instruction, and doesn't print the "interrupted" error.
- **`script_host_poll()`** answers at most one request of each script per main-loop pass, and its shell's job one more, each a bounded amount
  of work, so the watchdog, SSH and the console keep going whatever the script does.
- **HTTPS (`sos.http`):** core 0 owns the script's one request (`net/http.h`). Core 1 sends
  `LR_HTTP_REQUEST` with a pointer to an `http_opts_t` on its stack, whose strings are in the
  script's Lua state: core 0 reads them while core 1 waits, and `http_start()` copies them.
  These requests stay pending across passes: each pass polls the connection once, and answers
  when the headers are in (status, reason, and the headers as `http_resp_t` stores them), or
  when a piece of the body is whole (`LR_HTTP_READ`: 4 KB, less only at the body's end or when it is
  already more than the script takes; `script_http_piece()`). They're served only
  from the main loop (`script_host_poll(true)`), never from a shell job, because the TLS
  handshake needs stack and an SSH session's job runs deep inside `sshd_poll()`. Ctrl-C answers
  a pending one with "interrupted" at once. `http_request()` keeps a guard in a to-be-closed
  slot, so however the call ends with the body unread (an error, "not enough memory", Ctrl-C,
  `max_body`), it sends `LR_HTTP_CLOSE` and the TLS connection is freed while the script goes on.
  The `LR_HTTP_READ` answer that ends the body (`len` 0) carries the request's timings and TLS
  figures (`script_http_stats_t`), and after them the last hop's URL (`http_url()`), taken just
  before core 0 frees the request; the script adds them to the response table (`url`,
  `redirects`). The `redirects` option is `http_opts_t.max_redirects`; `http_start()` refuses it
  for anything but a plain GET or HEAD, and `allow_plain` stays false, so every hop is https.
  The exception is a coroutine that dies with an error, which isn't unwound until
  `coroutine.close()`: core 0 then drops the request when the next one starts, when a prompt line
  ends, or when the script ends. The whole body goes into one Lua string, limited by `max_body` (default 32 KB),
  so a script stays within its memory limit.
- **File rights:** every file call of a script passes the layer's test of owner and mode with
  the script's credential (`cred` in its record), so a script has its starter's rights, an ordinary
  user's, and "nobody"'s when root or the console started it. Root's extra rights are for what
  root types, not for code it runs. A script file is run only if its credential may run it
  (read and execute: `FS_O_EXEC`): `may_run()` in `script_host.c` tests it at the command or the
  task, and each read of the load (`script_held_read_id()` with `run` set, and the mark carrying
  the owner and mode) tests it again, so a file unmarked or given away while it loads is
  refused. The boot script and a root entry's Lua script are tested as "nobody"; a user's entry's script as that user. Once the script's shell is gone,
  its requests change nothing.

## Files

What a script opens, renames, removes and looks at goes through `LR_FILES`, the calls of
`files/openfiles.h` (`lua_io.c`, `lua_os.c`, `lua_lfs.c`). `sos.copy` first asks core
0 whether `from` and `to` are one entry (`LR_SAME`, `samepath_move()`, #492), then alternates `LR_READ` and
`LR_WRITE`, 4 KB each. `sos.http.download` writes to `<path>.part` and renames it over `path` (`LR_RENAME`,
in one step) once the body is complete. `LR_STAT` is Python's import looking for a module. A write's chunks are
marked (`LR_WRITE_FIRST` or `LR_WRITE_NEW`, then `LR_WRITE_MORE`): the host takes the card the first chunk lands on and
refuses the rest, and the remove after a failed write (`LR_REMOVE`), once the card
changed, so a write never continues on a card put back in its place (#446; the host's file
service, not a Lua permission, #415). `sos.sd.info` is a health table (`LH_SD`) from
`sdcard_info()`.

Core 0 answers these requests through the file layer (`src/fs`, docs/design/ext4.md §8, phase
2) as the script, its `cred` (above): `script_held.c` takes it in `script_held_t.who`,
`script_hash_file()` and `samepath_move()` as an argument, and every call is tested by the layer with
it; nothing on core 1 calls the layer. Results are worded by
`fs_strerror()`.

`lfs.dir` (`lua_lfs.c`, tested on the host over `script_held.c`: `tests/test_lua_file.c`) asks for a page of
names at a time (`LR_LIST`, #990). A page goes on from a *place* in the
directory (`fs_dir_tell()` after the last entry, `script_held_list()`), carried by core 1 with the
directory's identity (`fs_dir_id()`), so a loop that removes entries skips none and nested loops
each keep their own. A directory opened again (after idle, another request, the other loop of a
nested pair) goes to its place with `fs_dir_seek()` (over FatFs it was `ffx_dir_seek()`, SOS's
change to FatFs, #1036), not by reading every entry before it.
The place goes back to the layer as it came out of it, all 64
bits of `fs_dir_tell()` in the request (over ext4 it is a hash key, docs/design/ext4.md §15), and
one the layer refuses ends the listing. The directory object is
the `for`'s to-be-closed value: a loop ended early sends `LR_DIR_CLOSE`, which closes core 0's
directory if it is that one.

## Pipes: `sos.stdin`, `lua_stdin.c`

`<command> | lua <file>` (or `lua -e`) gives the script what the command before writes, as
`sos.stdin` (#378). `script_host_command()` sets `stdin_piped` when the script runs in the shell after a
`|` (`shell_input_piped()`); `lua -b` and the prompt are refused after a
`|` before they do anything. Without a pipe, `sos.stdin` is there but empty.

- **Core 1:** `l_stdin_read()` (`lua_core1.c`) sends `LR_STDIN` with the bytes wanted in
  `offset` (1 to 4096) and waits like any request: the bytes come back in `data`/`len`, `len` 0
  at the end (or with no pipe), and `result` < 0 with `input failed` when the command before
  failed or was stopped.
- **Core 0:** only the script's own job step reads the pipe, since `shell_read_in()` needs the
  shell to know which command is reading. `job_step()` calls `serve_stdin()` before
  `job_poll(j, false)`; it answers when `shell_read_in()` gives bytes, the end
  (`SHELL_IN_END`) or a failure (`SHELL_IN_FAILED`), and with 0 bytes leaves the request pending
  for the next pass, so the script waits on core 1 for the command before to write. `serve()`
  (from `script_host_poll()`) skips a pending `LR_STDIN` while the pipe is there, and answers it
  itself only when there is nothing to wait for: no pipe (the end), or Ctrl-C or the shell gone
  (`interrupted`). `finish()` clears `stdin_piped`.
- **`lua_stdin.c`** (pure Lua C API) builds the table around that read: `read([n])`, and
  `lines()`, an iterator written in Lua over `read(4096)` that gives each line without its
  `\n` (a `\r` stays), counts a last line without one, and raises a failed input as an error,
  so a loop never ends as if the data were complete. Tested on the host with a fake read
  (`tests/test_lua_stdin.c`).

## A question: `sos.input`, `lua_input.c`

`sos.input([prompt])` (#1138) asks the person at the shell that started the script for a line.

- **Core 1:** `LR_INPUT`, with the prompt in `data`. `lua_input.c` (pure Lua C API,
  `tests/test_lua_input.c`) checks the prompt (80 bytes at most, control characters shown as
  `.`) and turns the answer into the line, `nil` (the end of input), or `nil` and why.
- **Core 0:** the question is one of the shell's own (`shell_ask_eof()`), asked from the
  script's job step (`serve_input()` in `job_step()`) once the output ring is empty, so what the
  script printed is on the screen first. The step then ends: while the question waits, the
  shell has the question and no job, and core 1 waits in `request()`. The answer
  (`input_answer()`) fills the request and starts `job_step()` again with `shell_run_job()`,
  the way the prompt alternates between its question and a line's job. Ctrl-D is `SHELL_EOF`
  (`result` 0); Ctrl-C is a NULL answer, which stops the script as Ctrl-C does in `job_step()`.
  The end of an SSH client's input is `SHELL_EOF` too (`shell_input_ended()`), but only once a
  script: asking again after it stops the script.
- **Nobody to ask** is answered at once with an error: from `serve()` for a background script
  and at the prompt (`input_nobody()`), from `serve_input()` for a script with a pipe on
  either side or run as a line of a shell script (`shell_output_piped()`).
- **A stopped script whose shell doesn't run:** the shell's job frees a script once its output is
  out. After `kill` the main loop's `script_host_poll()` does it a second after core 1 is done if
  the job hasn't (`stop_release()`: the client stopped reading, or the job is paused), and that
  output is lost. The job carries the script's number and ends when it finds it gone
  (`job_of()`), so it never touches the next script (#1046).
- **The question going away:** `script_host_poll()` watches it with `shell_question_pending_by()`.
  Gone unanswered (the shell ended or was set up anew, an answer was refused as too long): the
  script is stopped. The script stopped from elsewhere (`kill`) while it waits: the question
  is taken back (`shell_question_drop_by()`, with what was typed of an answer, so it can't become a
  command line) and the shell says so. An SSH connection that drops doesn't end the shell: one
  with a question open is detached (`shell_worth_keeping()`), so the script waits for `attach`,
  `kill`, or the release of the detached shell after 30 minutes. `script_host_forget()` and `finish()` clear it
  too. As a background job of the shell (`lua ask.lua &`) the question is the job's, kept for
  `fg` (docs/design/jobs.md §3.4).

## A full screen: `sos.screen`, `lua_screen.c`, `edit/taskscreen.c`, `script_screen_view.c`

`sos.screen.open()` gives the script the terminal, drawn by rows (docs/lua.md, "A full screen").

- **Core 1:** `LR_SCREEN`, its `offset` one of `SOS_CALL_SCREEN_OPEN`, `_DRAW`, `_KEY`, `_CLOSE`
  (`lua_screen.h`, which also has the draw's format). `lua_screen.c` (pure Lua C API) is the
  screen object: `s:row()` packs a row's spans into the object's 4 KB buffer (the attributes as
  a NUL and two bytes in the text, a NUL in the text sent as DEL), a full buffer goes out as a
  draw that doesn't end the frame, and `s:flush()` (or `s:key()`) sends the rest as the one that
  does. A key answer carries up to 64 keys and the size; the object hands them out one at a
  time, by name. `__close` closes it. `__gc` only marks it closed and owes core 0 the close,
  sent before the next open: a finalizer runs inside any allocation, possibly between another
  request and the reading of its answer, so it must not make a request itself.
- **Core 0:** `serve_screen_open()`, from the script's job step once the output ring is empty,
  as `serve_input()` does, turns the job into the one view of a full-screen host
  (`edit/fshost.h`): `taskscreen_start()`. The view is `edit/taskscreen.c`'s, which knows no
  mailbox: `screen_ops` in `script_host.c` gives it the script's requests. The view's step answers the script's requests as `job_step()` does
  (`job_poll(j, false)`) and the screen's own (`lscr_serve()`); the open is answered once the
  terminal has said its size, or after 600 ms with 24 x 80. A key request waits in the view until
  a key, its time or the script stopping. `script_screen_view.c` (pure, host tested with the Lua side
  in `tests/test_lua_screen.c`) keeps each row's bytes (a heap block a row, grown as needed),
  renders them for the frame driver (`edit/screen.h`), with the attributes as SGR switches and
  the row cut short rather than outgrow the row scratch, and queues the keys, a character past
  ASCII whole.
- **Closing:** the script's close, its end (`CORE1_DONE`, seen by the view's step), Ctrl-C and
  `kill` close the view; `fshost_then()` then starts `job_step()` again as the shell's job,
  which shows the error and finishes as usual. A Ctrl-C ends it as a Ctrl-C ends `job_step()`
  (`^C`, the script stopped, no message). The session ending cancels the host, which stops the
  script the same way. Output the script printed while the screen was open is dropped from the
  ring and counted (`lscr_stop()`).
- **Refused** with a reason: from `serve()` for a background script and at the prompt, from
  `serve_screen_open()` for a script with a pipe on either side, run by a shell script or in the
  background of its shell. `serve()` leaves every other screen request to the view while it is
  open, untouched (a draw's length is the view's to read).

## Board health: `script_info.c`, `script_health.c`

`sos.sensors`, `sos.mem`, `sos.version`, `sos.reset_reason`, `sos.glitch` and `sos.wifi.status`
are one request, `LR_INFO`, with the table's number (`script_health_table_t`) in `offset`. Core 0
(`script_health_fill()`) writes the table into the request's data as `script_info.h` records: named
integers, floats, booleans and strings, and nested tables up to 4 deep. Core 1
(`lua_info_push()`, `lua_info.c`) turns them into one Lua table. So a new table needs code on core 0 only, and
the format is tested on the host (`tests/test_lua_info.c`). Each table is read without waiting
(the sensors' latest readings, not new ones), so `LR_INFO` is answered in the same pass, from a
shell job too. `sos.mem` adds `script`, the script's own allocation, which core 1 keeps.

`sos.dmesg` is `LR_INFO` too (`LH_DMESG`), with its cursor in `script_req.arg`. A record with an
empty name is appended to its table as a list item. Core 0 (`dmesg_table()`) writes as many
entries as fit (`log_history_entry()`, which also says whether entries after the cursor were
overwritten), with the cursor after the last one and `more`; core 1 asks again from that cursor
while `more` is set (at most 8 pages) and joins the pages into one list.

`sos.health` is `LR_INFO` too (`LH_HEALTH`): core 0 writes the self-checks' latest results with
`script_health_table()` (`script_health_table.c`, pure C over `core/health.h`'s registry, tested on
the host in `tests/test_health.c`). It only reads results; no check is run for a script. Like
`sos.dmesg` it comes in pages: `script_req.arg` is the first check's index, core 0 writes the checks
that fit with `next` and `more`, and core 1 asks again while `more` is set and joins the lists
(a full registry with long texts is more than 4 KB; `tests/test_health_page.c`).

## The `core1` health check

The check is the runner's (`core/core1.c`, `core1_check_step()`; docs/design/health.md §9.5).
Lua feeds its heartbeat (`core1_task`): core 1 adds one to `beats` each time its
count hook runs (once per 50 ms tick while Lua code runs, so about 20 hooks/s) and in its own wait loops (`sos.sleep`, the timers), and sets
`waiting` while it waits for core 0's answer, room in the output ring, or the prompt's next line
(`CORE1_WAIT_*`). The check names a script by `lua_kind`'s `detail()`: the file's name, `lua -e`
or `lua prompt`.

## Dates: `lua_date.c`

`os.date`, `os.time(table)` and `sos.time(table)` are computed on core 1 (`lua_date.c`, on `time/timeconv.c`, the text by `time/datefmt.c`, which `date` uses too);
only the time now comes from core 0 (`LR_TIME`). The formatter is SOS's own, with the C locale's
conversions, so core 1 needs neither newlib's `strftime` nor its time zone code. It's tested
against the host's `strftime()` over years 1 to 9999 (`tests/test_lua_date.c`). `sos.clock` is a
health table (`LH_CLOCK`) from `timesync_info()`.

## Hashes: `script_hash.c`, `script_codec.c`

`sos.hash`, `sos.hmac` and `sos.hashfile` run on core 0 (`LR_HASH`), not core 1: wolfCrypt is built with
`WOLFSSL_SMALL_STACK`, so SHA's transform takes its buffer from `XMALLOC`, which goes to the TLS
module's accounting hooks (`src/tls/tls.c`): plain counters, and a walk over core 0's open
connections. Core 1 streams the key and message in 4 KB requests (begin, update..., final);
core 0 keeps one context (from the heap, `lua` in `mem`), freed after the final step, by the next
begin, or when the script ends.

`sos.hashfile` is the same request with a step of its own (`SCRIPT_HASH_FILE`, the path in
`script_req.path`): core 0 opens the file the first time (`files_hold()`, so the card isn't
formatted or unmounted under it), then each request reads and hashes 4 KB pieces through
`script_job.data` for up to 20 ms (`HASH_FILE_STEP_US`, `sums.c`'s step) and answers the bytes hashed,
0 at the end. The bytes never go to core 1. Core 1 checks for Ctrl-C between requests; a hash
left unfinished keeps its file open until the next begin, the end of the prompt line, or the
end of the script (`script_hash_drop()`). Hex and base64 (`script_codec.c`) are pure C on core 1. Tested on the
host: `tests/test_script_hash.c` (FIPS 180, RFC 2202 and RFC 4231 vectors, with the host wolfCrypt;
the file step over a card in memory, through the file layer: pieces, the time budget, errors,
the file released)
and `tests/test_script_codec.c`.

## JSON: `lua_json.c`

`sos.json` is pure computation on core 1. The decoder is a strict RFC 8259 recursive descent; the
encoder writes into a userdata at a fixed stack slot, replaced by a bigger one as the text grows,
so the collector frees it however the encoding ends (core 1 has no `__gc`). Both stop at 32
levels, for core 1's C stack. Object keys are sorted (`qsort` over the keys, kept alive in a
table). Tested on the host (`tests/test_lua_json.c`) and fuzzed (`tests/fuzz/fuzz_json.c`: any
input decodes or is refused, and encoding what decodes is stable).

## Linear algebra: `lua_la.c`

`sos.la` is pure computation on core 1: LU factorization and solve, the vector loops of a block
solver (`sub`, `comb`, `gather`, `gdot`) and a matrix times vectors (`mv`), each repeating a
documented Lua expression in the same order (compiled with `-ffp-contract=off`), so a script gets
the bits its Lua fallback would. It reads and writes numbers straight in a table's array part,
using Lua's internals (`lobject.h`, `ltable.h`: the 5.5 layout with tags and values apart): one
element through `lua_rawgeti` would cost about as much as the arithmetic saved. Elements outside
the array part go through the C API, so any table works. Only floats (and integers, into `indx`)
are written, which need no GC barrier; `lu` swaps rows through the API. The loops call
`sos_lua_match_tick()` (each row of `lu`'s and `solve`'s passes and of `mv`, every 8192 elements
otherwise), so Ctrl-C stops them. `floats(n)` is a userdata of n single-precision numbers
(metatable `sos.la.floats`: `__index`, `__newindex`, `__len`); with one as the destination the
loops run in single precision on the M33's FPU (inline `vmul.f32`: the Pico SDK already compiles
every file with `+fp` and `-mfloat-abi=softfp`; this file only adds `-ffp-contract=off`), where a
double operation costs about a hundred cycles in the DCP routines. Tested on the host
(`tests/test_lua_la.c`: the same bits as the Lua, on tables made every way, in single precision
against the Lua rounded with `string.pack("f")`, the error messages, and the stop in each
function); the host's SSE single precision and the M33's FPU both round IEEE singles to nearest, so
they agree on numbers in the normal range.

## Network: `script_net.c`

`sos.wifi.scan`, `sos.net.resolve` and `sos.ping` take a while, so like `sos.http` they stay
pending (`LR_SCAN`, `LR_RESOLVE`, `LR_PING`) and are served from the main loop only, a step per
pass; Ctrl-C answers "interrupted", and `finish()` drops whatever is left. The scan uses the Wi-Fi
name collection Tab uses (`wifi_names_*`) and stops it only if it started it. A lookup's late answer
is told apart by an id. A ping is a run of `net/ping.c` without a shell (`ping_begin()`,
`ping_advance()`): the same requests and statistics as the command, nothing printed.

## Tab at the prompt: `lua_complete.c`

Tab at the Lua prompt completes names of globals and table fields (`string.fo`, `t.`, `s:up`).
It runs on core 1, in the session's Lua state, between lines, and uses only the Lua C API, so it
is tested on the host with a real Lua state (`tests/test_lua_complete.c`).

## `lua_port.h`

`lua_port.h` is force-included into the Lua sources (see `CMakeLists.txt`).

- **Output:** it sends Lua's own output (`lua_writestring`) to the output ring buffer
  (`sos_lua_write()`), since stdio isn't usable on core 1.
- **Integers to text** (`lua_integer2str`, for `tostring`, `..`, `table.concat`, `print`): by
  `lua_inttext.c`, which is faster than `snprintf` and leaves more of the flash cache to the rest
  of the loop. `string.format` and floats still go through `snprintf`.
- **Errors:** scripts get errors back as return values, so Lua's own error printing is
  dropped.
- **C stack:** it limits nested C calls (`LUAI_MAXCCALLS` 20) to fit core 1's stack. Only
  nesting through C counts (pcall, callbacks such as `string.gsub`'s, metamethods, coroutines,
  parser nesting); Lua-to-Lua calls don't. Measured per level: `string.gsub` callback 1168
  bytes (the worst), `__tostring` via `string.format` 968, pcall 520, coroutine 456. The worst
  case ends at about 24 KB of the 32 KB (measured with Lua 5.4; the functions' frames are
  the same size in 5.5, where a release image at the limit peaked at 22,348 bytes). The earlier limit of 120 overflowed the stack, and
  the stack guard fault reset the board. An error close to the limit can leave the traceback
  handler no room (Lua: "error in error handling"); `lua_core1.c` reports that as a C stack
  overflow too.

The same CMake rule makes Lua use the C library's `snprintf` (`-Dsnprintf=sos_lua_snprintf`): the
SDK's lightweight one prints doubles with only about 10 digits. It runs on a state of the script's
own, as `strtod` does. The library allocates while it converts and asserts that it gets the memory;
the link's `--wrap` sends the calls that carry this state to SOS, and the link fails without those
options.

- **Plus 2 W** (`lua_fp.c`): they are served from 8 KB of the script's own (`lua_fp_pool.c`), which
  is always enough.
- **Pico 2 W** (`lua_fp_heap.c`): from the heap, 8 KB at most, its reserve included: a garbage
  collection can't be run from inside a conversion. If there isn't enough, the
  conversion is left by `longjmp()` before the library sees it, and the script gets "not enough
  memory". Every block is in a list, freed then and at the script's end, so none stays between
  core 0's. The state takes 456 bytes of the script's block.

On the Plus 2 W a test build's `mem` shows the most the conversions have held.
