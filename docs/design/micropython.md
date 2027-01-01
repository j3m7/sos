# MicroPython on core 1, beside Lua: design note

Status (2027-01-01): **built, and part of the Plus 2 W's normal image** (the user, 2027-01-01); the Pico 2 W stays without
it. §10 says which steps are done. The rest of this paragraph is from the design, 2026-12-23. It adds Python
as a second language for scripts: the same `sos` functions, rights and limits as Lua's, on the core 1
parts that [lua-arena.md](lua-arena.md) builds. The interpreter was compiled for the board's CPU,
tried on a PC (§10), and timed against Lua on dev-3 in a program of its own (§10.1). One
independent review against the code and MicroPython's source is folded in; it didn't cover §10.1.
§9 has the user's answers; §11 says what isn't verified.

## 1. The goal, and what is not in it

- **The goal:** `python plot.py data.csv` on a Pico Plus 2 W, with files, HTTPS, the screen and the
  sensors through `import sos`, as a Lua script has them.
- **Plus 2 W only**, as the arena is.
- **One script at a time**, whichever language: core 1 is one. A Python script and a Lua script
  can't run beside each other.
- **Not in it, for later:** existing Pico scripts. They expect `machine`, `network` and `socket`.
  Nothing here takes those names, so a later project can (§8).
- **Never in it:** threads, `_thread`, a second copy of lwIP, a file system or a USB prompt of
  MicroPython's own. SOS uses the interpreter (`py/`) and a few modules, not the `rp2` port.

## 2. What rests on what

| Piece | Where | Needs |
|---|---|---|
| A. The arena | lua-arena.md §8, step 1 | |
| B. The section for core 1's statics; core 0's checks | step 2 | A |
| C. The MPU, the contained fault, the hard stop | steps 3 and 4 | B |
| D. `core1` and `core1 stop` | native.md §10, answer 5 | |
| E. The shared services split from Lua | this note, §3 | B, C, D |
| F. The interpreter as a kind | §4 to §6 | E |
| G. The `sos` module | §7 | F |

It doesn't need native.md's box, system calls or loader (§9, answer 2), nor lua-arena.md's float
conversions: MicroPython has its own (`formatfloat.c`, `parsenum.c`), which don't allocate.

## 3. The shared services

A script asks core 0 for everything through one mailbox with 26 kinds of request, and prints into one
ring. All of it is named after Lua and lives in `src/lua`. Most of it has nothing to do with Lua:

| Part | Lines | Calls into the Lua interpreter |
|---|---|---|
| `lua_host.c`: core 0's side: starts, the gate, rights, every request, the background script, the screen, the prompt | 2,363 | none |
| `lua_held.c`, `lua_health.c`, `lua_health_table.c`, `lua_net.c`, `lua_hash.c`, `lua_codec.c`, `lua_rights.c`, `lua_opts.c`, `lua_screen_view.c` | 1,650 | none |
| `lua_core1.c`: core 1's side: the mailbox and the ring, then the `sos` functions | 2,218 | throughout |
| `lua_json.c`, `lua_la.c`, `lua_date.c`, `lua_screen.c`, `lua_dir.c`, `lua_stdin.c`, `lua_info.c` and others | about 3,500 | in their bindings |
| `lstrlib_sos.c` | 1,922 | Lua's own library, stays |

(Lines on the branch `lua-arena`, 2026-12-23, under the names of then. The second row, with
`lua_http_ask.c`, has since moved to `src/script`, as `script_*`: step 1. So has the first: step 2, with
`script_lang_t` as the description below.)

**The design:** a directory `src/script` that belongs to no language.

- **Core 0's side moves whole.** What differs per language becomes a small description the starter
  passes: the name for messages, the gate, the memory asked for, the core 1 kind, whether it has a
  prompt. The rules on whose credential a script gets stay one piece of code. That is the point of
  the split: a fix to rights or to a request's checks can't be made in one language and missed in
  the other.
- **Core 1's side gets a C interface** with no `lua_State` in it: send a request, write output, read
  a piece of a file, resolve a path, sleep, ask whether to stop. An error comes back as a value and
  a text; each language raises it its own way. The multi-step sequences (a write in chunks, a copy,
  a download to `.part`) go below that interface, since they hold the subtle rules.
- **What stays Lua's:** the `lua_State` bindings, the stop hook, the TLSF in `lua_mem.c`, the float
  conversions, `lstrlib_sos.c`, Lua's prompt and completion.
- **What is split inside a file:** `lua_mem.c` also says whether a script fits and what block and arena
  to take, which any kind needs; what is in the block (TLSF's control block, the float reserve) stays
  Lua's. `lua_script.c` packs the arguments. `lua_host.c` uses both. The timer
  alarm and sleeping on it (lua-arena.md §5.4) are shared; only installing Lua's hook from it isn't.
- **JSON, dates and `sos.la`** don't move in this step. JSON has MicroPython's own module; the date
  arithmetic is separated from its bindings when Python needs it (§7); `sos.la` waits.

**It changes no behaviour.** Same commands, messages and timings; the Lua tests pass with no change
but names. It is reviewed as a move, in three steps, each a pull request: (1) the ten files that name
no language, renamed; (2) core 0's side (`lua_host.c` and the shared part of `lua_bridge.h`); (3) core
1's side. It touches most of `src/lua`, so it needs a time when nobody else is changing that directory.

**native.md §5's mailbox** (system calls: open files with handles) is a different shape from this one
(a path on every request). They stay two unless native's is built first, in which case Python's
`open()` may be better served by its handles. That is looked at when E starts.

### 3.1 Core 1's side: the interface (step 3)

(Built, 2026-12-24, as described here. On dev-3, before and after: a short `print` 75 and 52 µs, `sos.time()`
0.30 and 0.29 ms, reading 256 KB 328 and 332 ms. Small file requests came out 3 to 4 % slower, from the
order of the code in flash and not from the move: code-placement.md §2.)

Two new files, `src/script/script_core1.[ch]`, hold everything on core 1 that is a rule of SOS and not
of a language. **The test of the split: no file of a language names `script_req`**, nor writes
`script_left` or `script_out_head`; a check in `just lint` keeps it so. They read `script_job` (what was
started) and what the interface returns.

**Rules of the interface**

- No `lua_State`, no callback into the language, and nothing below it raises or jumps. So a function
  always gets to its own clean-up, and a language raises only once it is back in its own code.
- Nothing below it allocates. A payload is returned as a pointer into `script_job.data`, good until the
  next request; the language copies it.
- **A finaliser makes no request.** It marks what is to be closed, and the next operation sends it, as
  `lua_screen.c` does. Else a collection, started by the copy of a payload, would overwrite the payload.
- **A result that isn't success is a kind and a text:** failed, no such file, the old file is gone (a
  rename), the same file (a copy), too long, too large, stopped. The text is core 0's answer
  (`script_error()`), good until the next request. What makes several requests (a copy, a download) puts
  it in a `script_fail_t` of the caller's before any clean-up makes another, and a copy also says which
  side failed. What a
  language does with each kind is its own: Lua returns nil and the text for most, and raises for a path,
  a host name or an HMAC key that is too long, and for "the same file".
- **"Stopped"** has no text. Lua calls `interrupt()`, but for a timer's wait, which ends the run with
  "interrupted"; Python raises `KeyboardInterrupt`. It isn't treated as a failure: a stopped download
  leaves its `.part`, a failed one removes it.
- **Where a stop is looked at:** below the interface only in what loops (a copy, a wait, a body to a
  file, output while the ring is full) and in HTTP's start and next piece, which keep the open state: a
  request counts as open only after the look that follows its start, and a next piece looks before it
  reads the result, so that a request stopped there is still closed. The places are today's. For any
  other single request the look stays in the language's wrapper. For Lua that is the same; Python needs
  it, since after `KeyboardInterrupt` the stop is still set, and a `finally` may still use what core 0
  answers at once (§5). For the same reason a hash's loop stays in the language, over begin, piece and
  final. A copy doesn't work once a stop is asked, in Python's `finally` too.
- Standard input, a question and the screen don't look: core 0 answers them "interrupted", as a
  failure. Python asks for a stop on every failure before it makes it an `OSError`.

**What goes below it**

| Group | Functions | The rule it holds |
|---|---|---|
| Transport | send a request and wait; write output | the counters and barriers, the wake, what the load accounting is told |
| Stop and time | stop asked; a beat; wait until a time | a wait isn't busy; a tick's length at a time |
| Paths | resolve against the script's directory into the caller's buffer; does it fit | the length limit |
| Reading | a piece of a whole file; a piece of the script's own, to run; a piece at an offset, with a mark | a whole read carries no mark, so nothing is compared; a read to run carries the mark of the piece before; the third what the caller passes, and it gets the piece's |
| Writing | a piece: first, more, append, or a new file; whole; copy | the kinds of piece; a payload already in place isn't copied onto itself; a failed copy is removed |
| Other files | rename; remove; make a directory; stat; exists; list a page; let go of a list | a clean-up's remove is refused on another card |
| HTTP | start; next piece; body to a file, up to a limit; close; put a download in place | which statuses go to the file; `.part` only as a new file; kept if the old file is gone; a request left open is dropped |
| Asking core 0 | log, time, reboot, wall, time sync, random, a hash's steps, tables, scan, resolve, ping, standard input, a question, the screen; mail, once it is there | how each fills the request; where a text is cut |
| The job | the buffer for its error, and its result; the prompt's hand-over: wait for a line, a Tab or the end; the buffer for a Tab's names and their length; done | the order of the writes core 0 relies on |

HTTP's start returns with the status, the reason and the headers in the payload and the answer. The
language takes them before it asks for the first piece, which overwrites them; so a download is several
calls, not one.

**What stays in `lua_core1.c`:** the bindings with their argument checks and messages, the time zone (it
asks core 0 nothing), the hook and the running thread, the libraries, `require`'s search, the timers'
table, loading and running, the errors' texts, `sos.fault`. An HTTP body kept in memory grows in Lua's
buffer, piece by piece, so its loop is Lua's; the loop to a file isn't.

**Two places need care**

- *An error while a request is open.* `http_open` moves below the interface. Lua's to-be-closed guard
  stays, and calls the close, which does nothing when none is open.
- *A timer's wait* looks at the stop once more when its time has come, and `sos.sleep` doesn't. The
  shared wait does as `sos.sleep`; the timers ask again after it.

**Statics.** `script_left`, `script_req`, `script_out_head` and `http_open` are marked
`CORE1_STATIC_SCRIPT`, a part of its own in core 1's section, between the runner's and Lua's, each
8-byte aligned. The MPU's plan takes the section as one span, so it doesn't change. `start_job()` clears
this part and then the language's own, which `script_lang_t` names, before it sets up anything of the
new job. A static that both languages use and that is still marked as Lua's would keep the last job's
value; the reviewer looks for one.

**What doesn't move in this step:** `lua_mem.c`. `script_lang_t` already asks each language what
memory it wants. Which parts are common is seen when Python's allocator is there to compare.

**Proof.** The machine code changes here, unlike in the renames before, and no host test compiles
`lua_core1.c` today. So:

1. *First, a pull request of its own, before any code moves:* a host test that runs `lua_core1.c` with a
   core 0 that answers inside the wake. It records:
   - every request, field by field, with its payload; all output and errors;
   - at each request what the load accounting is told, the beats so far and the wakes;
   - what the job leaves (`script_left`): the result, the error, the memory's peak, the prompt's fields.

   Its scripts call each `sos` function and each refusal, with more than one piece (read, write, copy,
   hash, random, download) and more than one page (list, log, health), an empty file, a body over its
   limit, timers, the prompt and Tab. Each request is answered in turn with a failure, with each of its
   special results (no such file, the old file gone, nothing left, 0), and with a stop. A stop also comes
   between requests: in a sleep, in a timer's wait, and while the output is full.
2. *Then the move,* with that record the same before and after, but for fields a request doesn't use
   (today they hold what an earlier request left; core 0 must not read them, and the test says which
   are used by each kind). `tests/lua_service`'s hostile core 1 overwrites the new part of the statics
   too, or it would test less without failing.
3. The same test, against `script_core1.c` alone, stays: it is where Python's rules are tested too.
4. On dev-3: the Lua tests, smoke, the hostile scripts of lua-arena.md §5.6 (this is code that runs
   under the MPU), and times before and after for printing, small requests and reading a file. The
   functions sit in another file afterwards, so the compiler may no longer inline them; if the linker
   script has a list of hot functions by then, it has to name the new file. *Stop if* any of the three
   is more than 3 % slower and placement doesn't mend it.

## 4. The interpreter

- **Version:** v1.29.0 (tag commit 0fd6c573). Licence MIT, and BSD-3-Clause for the regular
  expressions. `lib/micropython` is a copy of what SOS builds, 2.7 MB, as `lib/lwext4` is one; SOS's
  changes are made in place and listed in its `SOS-CHANGES.md`. (This note first said a submodule.
  That takes 69 MB per worktree, and `git clone --recurse-submodules`, which the README gives,
  would fetch MicroPython's own 34 submodules too.)
- **The build:** MicroPython generates headers from its sources and the configuration (the table of
  interned names, the module list) with Python scripts. Upstream has CMake rules for it
  (`py/mkrules.cmake`), which `cmake/micropython.cmake` uses for the host tests and the
  firmware. The version and date in `sys.version` are the release's, so builds stay reproducible.
- **SOS's port** is `src/python/mpconfigport.h`, the hooks (output, import, `open`, time) and the
  runner's kind.
- **Heap:** its garbage-collected heap takes the arena directly: 2 MB in PSRAM by default, `-s` and
  `-m` as for Lua. No TLSF. What isn't in that heap: 624 bytes of state (`mp_state_ctx`)
  and a few words of modules; with the collector's stack of 1,024 entries that §10.1 was measured
  with, 4.4 KB. SOS has 256 (1.4 KB in all); when they don't do, the collector walks the heap again.
- **Its statics** go in lua-arena.md §5.4's section, in a part of their own (`CORE1_STATIC_PYTHON`). There
  are few, so SOS's copy marks them in place (`MICROPY_PORT_STATIC`, SOS-CHANGES.md). Core 0 clears the part
  before each start, so nothing carries over from one script to the next. The section has no initial values:
  `random` is seeded when it is imported (`MICROPY_PY_RANDOM_SEED_INIT_FUNC`), from core 0's random numbers.
- **C's maths library** goes to RAM in an SDK build. `erf()`, `gamma()`, `lgamma()` and what they call, which
  nothing else uses, would take 9 KB there: `config/ld/plus2w/default_text_excludes.incl` keeps them in flash.
- **No shared allocator, no lock:** none of the compiled files calls `malloc`, and `printf` only in
  the example port's output function, which SOS replaces. The hooks SOS writes (time, the seed for
  `random`) must not take an SDK lock either: the hard stop rests on it (lua-arena.md §5.7).
- **The C stack:** core 1's 32 KB. The interpreter checks a limit on every call and when a regular
  expression is matched, and raises `RuntimeError`. The limit leaves room for the deepest C path below
  a check and for an interrupt; it is measured, as Lua's 20 levels were. **Some recursion has no check
  upstream**, and overflowed in a trial: deeply nested source, comparing (`==`, `<`) nested lists,
  tuples and dictionaries, hashing nested tuples, compiling a regular expression with nested groups,
  and classes with several bases nested deeply. SOS adds the checks (`lib/micropython/SOS-CHANGES.md`).
  Whether that is all of them isn't
  proven: an overflow it misses is a contained fault (§5).
- **Numbers:** double precision, as Lua's. A float is then an object in the heap, 16 bytes each, so
  arithmetic in a loop makes garbage. Single precision can avoid that but is a poor match for
  timestamps and for data shared with Lua. Its cost: arithmetic with floats takes about
  6 times as long as Lua's, where integers take 3 (§10.1).
- **Integers have no size limit**, so one operation can run for a long time (§5).

## 5. Stopping, and faults

- **The check** is at the interpreter's own hooks, run at each branch and on entering a function
  (`MICROPY_VM_HOOK_LOOP`, `MICROPY_CSTACK_CHECK_HOOK`; a script without a loop never branches): it
  adds to the heartbeat and looks at `core1_stop_asked()`. It needs no timer interrupt. `sleep`
  does: Python's kind has core 1's tick for its alarm alone (`core1_tick_nothing`: nothing runs
  in it), so a sleep ends at its time. Measured 2026-12-25 on a Plus 2 W: 50 sleeps of 10 ms
  take 0.505 s (0.56 s before the kind had the alarm).
- **Two stages.** A stop first raises `KeyboardInterrupt`, which Python programs expect and which
  lets `finally` and `with` run. If the script is still running 2 s later it is aborted
  (`mp_sched_vm_abort()`): that can't be caught, and nothing more of the script runs.
- **Cleaning up can use what core 0 answers at once** (files, the log) and print, though output is
  dropped if the ring is full. Nothing that waits: once a stop is asked, core 0 answers the requests
  that wait (HTTP, network, input, the screen) with "interrupted", and sleeping ends.
  That stays: it is what makes a stop quick.
- **MicroPython's scheduler is left out** (`MICROPY_ENABLE_SCHEDULER`). While one of its callbacks
  runs, a `KeyboardInterrupt` isn't delivered, and an abort inside one leaves the scheduler locked
  for the rest of the session. Timers are SOS's (§7). Without it both stages work: tried on the PC,
  the first with a `finally`, the second against `while True: try: ... except: pass`, after which
  the interpreter ran the next code normally.
- **One long C call sees neither:** a huge multiplication, say. One that recurses or takes items from an iterator
  does see them (a regular expression that backtracks, printing lists nested in lists,
  `sum(range(10**12))`), as SOS's copy looks with every check of the stack
  (`MICROPY_CSTACK_CHECK_HOOK`).
  The hard stop of lua-arena.md §5.7 ends it after 10 s, as for Lua. In Python this is easier to
  write by accident.
- **What is left open** is closed by core 0's end-of-script path, as after a Lua error. Text a script
  wrote but hadn't flushed is lost on an abort.
- **A fault** in the interpreter's C code ends the script (lua-arena.md §5.6). The messages, the
  patience before a hard stop and the health check's wording come from the kind. For Lua such a fault
  is never the script's own mistake (lua-arena.md §5.6), and the `core1` check warns until the next
  boot. For Python that isn't so sure (§4, §6), and the texts say "the script or the interpreter".

## 6. What a script must not be able to do

The user's decision (§9, answer 2): Python is trusted as Lua is. When this was written it ran
privileged, and the MPU caught bugs and was no wall against code that means it. (Since
script-box.md's step 5 the interpreter runs without privilege on the Plus 2 W; the rule below
stays, as core 0's side of the requests is not yet read for a hostile script.) So **no feature may be there that hands a script raw
memory or runs code SOS didn't compile.** Lua's sandbox refuses bytecode for that reason. MicroPython
is written for a script that owns the board, so this takes more, and several of these are **on by
default** at the feature level proposed here:

| Left out | Default | Why |
|---|---|---|
| `uctypes` (`MICROPY_PY_UCTYPES`) | **on** | reads and writes any address, by design |
| `struct` and `array` codes `O`, `P`, `S` (`MICROPY_PY_STRUCT_UNSAFE_TYPECODES`) | **on** | turn a number into an address; upstream's name says so |
| `io.IOBase`, streams written in Python (`MICROPY_PY_IO_IOBASE`) | **on** | gives the script an object over C's own buffer |
| `memoryview` (`MICROPY_PY_BUILTINS_MEMORYVIEW`) | **on** | can outlive the memory it shows |
| `micropython.schedule` (§5), `micropython.RingIO` | **on** | §5; keeps a caller's buffer (not examined further) |
| Machine code: `@native`, `@viper`, `@asm_thumb` (`MICROPY_EMIT_*`) | off | runs any instruction, privileged |
| `.mpy` files, frozen or from the card (`MICROPY_PERSISTENT_CODE_LOAD`) | off | the interpreter doesn't check bytecode |
| `marshal`, a function's `__code__`, code objects (`MICROPY_PY_MARSHAL`, `MICROPY_PY_FUNCTION_ATTRS_CODE`) | off | the same, from inside a script |
| `machine` (`mem32` and the like) | off | registers and memory; the name is kept for §8 |
| `_thread`, `sys.settrace` | off | not needed; they add risk |

- **The configuration says each one explicitly**, and a compile-time check fails the build if one is
  on. A host test checks from Python that none can be reached.
- **It costs some Python:** no `memoryview`, no stream classes of one's own.
- **The list is not proven complete.** The first draft of this note missed four of the rows; the
  review found them. What remains is the interpreter's own bugs, and we found no
  claim of upstream's that it holds hostile scripts. A review of the port on 2026-12-24 found a number
  of them; SOS's copy fixes those it found (`lib/micropython/SOS-CHANGES.md`), and more are likely. A
  fuzzer for the runner comes before the first image that has Python. So in practice **Python is a
  weaker hold on a script than Lua**: whoever may start it should be trusted with the board. Hence the
  gate.
- **The gate:** only members of a group named `python` may start Python (the user, §9, answer 3), and
  root, as for every gate. This is groups.md §5's gate with nothing new in it: `/sys/bin/python` is
  made `root:root` 0700, so until root opens it nobody else can. Root opens it once per card:

  ```
  group add python
  chown root:python /sys/bin/python
  chmod 0750 /sys/bin/python
  group join python alice
  ```

  It is tested for every way to start one: a file, `-e`, the prompt, `-b`, cron, by name. SOS doesn't
  make the group itself: no group is built in, and a gate names its group by number. `sd adopt` closes
  the gate again (groups.md §5.2), which is the safe side. With no card
  only root may. Someone taken out of the group can't start another script; one that runs goes on, as
  for Lua.
- **Rights:** Lua's, by the same code (§3). A script runs as who started it, root's as root. No
  shell commands, no GPIO.
- New concerns found on the way go to #415, as Lua's do.

## 7. What a script sees

**The commands:** `python <file> [<arg>...]`, `python -e <code>`, `python` alone for a prompt; `-s`,
`-m` and `-b` as for `lua`. `core1` shows and `core1 stop` stops it.

**The prompt, built 2026-12-31** (#2169): `python` alone, over the same code on core 0 as Lua's. What differs is in
`script_lang_t`: the greeting, the characters of a name, and `... ` in front of a statement's further lines.
`man python` describes it for users. How it works on core 1 (`session()` in `src/python/py_run.c`):

- **One interpreter for all lines.** After each line, however it ended, what an abort can leave behind is put right:
  the module whose variables are in use, a pending exception, the lock on the heap, the handlers of errors. The next
  line has both stages of a stop again.
- **A statement over several lines** is kept as text, 16 KB at most, and compiled when `mp_repl_continue_with_input()`
  says it is whole. SOS's copy of that function doesn't count what a comment holds (SOS-CHANGES.md).
- **A full heap:** 4 KB of it are kept for reading and compiling a line, else the `del` that frees the rest couldn't
  be compiled.
- **Files:** after each line what was written goes to the card, and files that no variable holds any more are closed.
  That takes a collection, made only while a file is open.
- **Tab** (`src/python/py_complete.c`) reads dictionaries only and compares no keys but plain
  names, so it runs no code of the script. It allocates nothing.
- **Waiting** is the runner's wait for a line, as Lua's, in which the prompt has no turns.
- **Errors of a line** are normal output, as Lua's are, so they stay in order with what the line printed.

*On dev-4, 2026-12-31:* a line that catches Ctrl-C is cut off after 2.0 s and the variables are still there. Beside
other work an idle prompt shows 0.0 s of CPU in `ps`, and a loop of 24.7 s takes 0.3 % longer. After a line with a
file open the prompt came back 0.09 s later with 20,000 small lists in the heap. The prompt adds 2.7 KB to the image.

**By name:** a file whose first line is `#!/sys/bin/python`. That is new code: run-by-name.md §4 knows
Lua's line and refuses any other `#!`. The gate is a new row in the table in `src/files/stage.c`, and
`/var/python/lib` a new root-owned directory in the card's layout.

**The language's own ways come first.** Where Python has a usual way, that is what works. Except for
the last row it is SOS's code to write, over the shared services:

| Python | Served by |
|---|---|
| `print`, `input`, `sys.stdin`, `sys.stdout`, `sys.stderr`, `sys.argv`, `sys.exit` | the ring, the input requests |
| `open()`, text or binary; `with` | the open-file request |
| `import` of `.py` files | the file requests |
| `os`: `listdir`, `stat`, `remove`, `rename`, `mkdir`, `rmdir`, `getcwd`, `fsync` | the open-file request |
| `time` | the clock, core 1's alarm |
| `json`, `re`, `binascii`, `random`, `math`, `struct`, `heapq` | MicroPython's own |

- **Files, built 2026-12-24** (`src/python/py_files.c`): `open()` with every mode Python has (`r`, `w`, `a`, `x`,
  `+`, `b`), `with`, `for line in f`, `read`, `readinto`, `readline`, `readlines`, `write`, `seek`, `tell`, `flush`,
  `close`. A file really stays open: one request, `LR_FILES`, carries the calls of `src/files/openfiles.h`, the
  code native programs use too. The request is no language's own, so Lua's `io.open` can use it as it is.
  - Six files and two directories at once. While a script writes a file, nobody else can open it, and the
    script itself can't open it a second time (`OSError` 16).
  - Each file has a buffer of 1 KB, so many small writes are few requests. What is in it reaches the card with
    `flush()`, `close()`, a `seek()`, or the script's end, even one that fails or is stopped.
  - `seek()` and `tell()` go up to 4 GiB; past that they are an `OverflowError`, and a `seek()` from where the file
    is leaves it there (one from the end leaves it at the end). Reading and writing on have no such limit.
  - A file the script never closed: `open(p, "w").write(s)` works as in Python. The file is closed when
    another one can't be opened for its sake, and at the end at the latest.
  - A `close` that fails at the script's end, after the interpreter's, makes the script fail and is said.
- **`os`:** `listdir`, `stat` (Python's ten numbers), `remove` or `unlink`, `rename` (replaces a file
  there; the one renamed may be open to read), `mkdir`, `rmdir`, `getcwd`, and `fsync(f)`, after which what was written is on the card even if
  the power fails. No `chdir`: a script's directory is where it was started. A name on the card that isn't
  UTF-8 comes from `listdir` as bytes, and every call takes it so. Errors are `OSError` with `errno`.
- **`input()`** asks the person at the shell; with a pipe before the script it reads a line of that, and the
  prompt's last line isn't printed, unless it is over 80 characters. `sys.stdin` is what is piped in, and is
  empty without a pipe. `sys.stderr` is for messages: never into a pipe or a `>` file.
- **`time`** (`src/python/py_io.c`): `time` (whole seconds, `OSError` while the clock isn't set), `gmtime`,
  `localtime` and `mktime` (the board's zone; MicroPython's tuple of eight, Monday is 0), `sleep`, `sleep_ms`,
  `sleep_us`, `ticks_ms`, `ticks_us`, `ticks_diff`, `ticks_add`.
- **`import`** looks in the script's directory, then `~/lib`, then `/var/python/lib`; root's is `/root/lib`, as
  run-by-name.md §7 has it for Lua. A script of root's imports only what is root's alone (permissions.md §8): another
  module is an `OSError` that says why. That goes for a package's `__init__.py` and each file below it too. MicroPython
  lets a file named `json.py` or `re.py` there replace its own module; SOS turns the order round, so
  the built-in ones win, as Lua's do (a change in `py/builtinimport.c`, SOS-CHANGES.md): importing one
  asks nothing of the card.
  *Built 2026-12-24*, packages included. Each place costs the card up to two looks per module (a directory
  of the name, then the file). A module is read as the script is, a piece at a time, and one that changes
  meanwhile is an error. A place the user may not look in is passed over. For `-e`
  the working directory comes last, as in Lua: others may write there.

**`import sos`** is for what Python has no usual way for, with Lua's names and results, so
docs/lua.md's descriptions hold for both:

1. first: `sos.http`, `log`, `health` and its tables, `sensors`, `hash`, `hmac`, `mem`;
2. then `sos.screen`, `every`/`after`, the network functions, the local dates;
3. `sos.la` only if wanted: its matrices are Lua objects through and through.

Errors are exceptions: `OSError` with the text Lua returns as its second result.

*The first part, built 2026-12-24* (`src/python/py_sos.c`): `sos.http` (`get`, `post`, `head`, `download`,
`request`), `log`, `hash`, `hmac`, `hashfile`, `health`, `sensors`, `mem`, `version`, `reset_reason`, `glitch`,
`clock`, `who`, `dmesg`, `wifi.status`, `ssh.status`, `tls.roots`, `sd.info`. It adds 7 KB of flash and no SRAM.
docs/lua.md describes them; in Python:

- A table is a dict (`sos.sensors()["temp"]`), a list of them a list. A text from the board that isn't UTF-8 has a
  `?` for every byte outside ASCII.
- `sos.http`'s options are keyword arguments: `sos.http.post(url, body, content_type="application/json")`;
  `request(url, method="PUT", body=...)` has the URL as its argument, too. The response's `body` is bytes:
  `json.loads()` takes it as it is, `.decode()` makes a str of it.
- After Ctrl-C, a `finally` can still log, hash and read the tables; a web request there raises `OSError:
  interrupted`.
- `dmesg()` returns the tuple `(entries, cursor, lost)`.
- `mem()["script"]` has `used` and `limit`, without Lua's `peak`, which MicroPython doesn't keep. `used`
  counts what the collector hasn't freed yet.

Measured on dev-3 on 2026-12-24 (218 MHz, PSRAM): an HTTPS page takes core 1 0.07 to 0.09 s, 0.05 s from Lua;
`sensors()` and `health()` 0.06 s, 0.04 s from Lua. Both of these include the interpreter's start. The board's log
reaches "wifi: connecting" 2.83 s after a restart with Python in the image and 2.87 s without it (two restarts
each): Python doesn't slow the start.

## 8. Later: existing Pico scripts

The user's words: "Lets start with sos.* now and work on compatibility later." What this note does
for it: the names `machine`, `network` and `socket` stay free, and importing one says that SOS
doesn't have it. What it will need: pins for scripts at all (#40, not decided for Lua either),
sockets through the mailbox, and a rule on who may use them.

## 9. Questions for the user, all answered

1. **What is it for?** *Decided 2026-12-23:* scripts with `sos.*` first; compatibility with Pico
   scripts later.
2. **How far is it trusted?** *Decided 2026-12-23:* as Lua is, not in the native box. With it, as
   proposed: no machine code.
3. **Does answer 2 stand**, since the review showed how much of MicroPython hands out raw memory
   (§6)? *Decided 2026-12-23:* "Yes, but only people on the python group can run python scripts."
4. **The split of §3, and when?** *Decided 2026-12-23:* yes, as a PR of its own that changes no
   behaviour, right after `core1 stop` lands. Sooner would collide with the arena work in the same
   files. Without it there would be two copies of the code that enforces rights.
5. **Ctrl-C and `core1 stop`?** *Decided 2026-12-23:* the two stages of §5: `KeyboardInterrupt`
   first, an abort 2 s later. Ending the script at once, as Lua's stop does, would skip `finally` and
   `with`.
6. **The command's name?** *Decided 2026-12-23:* `python`, short and what people type. The language is
   a subset, so `man python` and the prompt's greeting say that it is MicroPython.

7. **Is 3 times slower than Lua acceptable** (§10.1)? **Yes** (2026-12-24): Python is there for
   convenience, not speed. Calculation stays in Lua.

## 10. Build order and tests

Each step waits for the user's go. Each is a PR or a few.

0. **On the PC. Partly done 2026-12-23**, from the upstream tag, outside the repo, with a speed test on
   dev-3 (§10.1):

   | Compiled for the Cortex-M33, `-Os`, GCC 16.2 | Bytes of flash |
   |---|---|
   | the interpreter, basic features | 105,539 |
   | the interpreter, the "extra" level proposed here | 120,096 |
   | the same linked with `json`, `re`, `binascii`, `random`, `heapq`, the C and maths libraries | 159,528 |
   | for comparison, all of Lua in the release image, its `sos` functions included | about 204,000 |

   These builds had `uctypes`'s table entry but not its code, and no `sos` module, `open()` or
   import. Several of §6's rows were still on; leaving them out makes it smaller. SOS already links
   part of the libraries. The image is 2,116 KB, and
   the update slots planned in ota.md are 4 MB.
1. **The split** (§3). Host tests as they are; one run of the Lua tests and smoke on dev-3.
2. **A minimal Python in a test build:** `python <file>`, `-e`, `print`, stopping, `import`, the gate.
   The image links MicroPython from here on, so its two licence texts join the release's bundle and it
   gets a row in the dependency table (`tools/release/licenses.sh`, `package.sh`, `deps.sh`, and their
   tests).
   *Measured:* a loop, floats, strings and a full collection, in PSRAM and SRAM, against Lua; core 0's
   pass times beside each; the stack's peak.
   *Stop if* SSH is unusable beside a script that collects often, or if a plain loop is several
   times slower than Lua's.
   *Built 2026-12-24*, measured in §10.2: `python <file>`, `import`, `-e` and `-b` with `-p`, `-s` and
   `-m`, `print`, `sys.argv`, both stages of a stop, the gate. In no preset then. It adds 137 KB of flash and 1.4 KB of
   SRAM to the Plus 2 W release image.
3. **Files and the first part of `sos`** (§7): *built 2026-12-24*. **Python in release builds:** *done 2027-01-01*, for the
   Plus 2 W with a card (`cmake/features.cmake`), with the prompt of step 4. The Release image (`plus2w-release`, main
   01b60b6dd) without and with it:

   | | Without | With | More |
   |---|---|---|---|
   | The image, `sos.bin` | 2,498,428 | 2,656,368 | 157,940 bytes |
   | Free in the 4 MB update slot | 1,656 KB | 1,501 KB | |
   | Static RAM | | | 1,536 bytes, which the heap has less |

   Its code is linked last, so the rest keeps its place (code-placement.md §2).
4. **The prompt, the screen, timers, cron, by name, `man python`.** The prompt and `man python`: *built 2026-12-31*.

**Tests:**

- **Host:** the port over the card in memory, as Lua's tests; the parts of upstream's own test suite
  that fit the configuration (`tests/basics`, `float`, `extmod`); §6's list; stopping at each
  stage; deep nesting in source and in data, which must raise and not fault; memory running out at
  every allocation of a small script; a fuzzer for source text and one
  for `json` and `re`, under ASan.
- **dev-3:** under the MPU, that nothing faults; a provoked fault and a hard stop; a script that
  collects without end while SSH is in use.

### 10.1 Python against Lua on dev-3

Measured 2026-12-23, before the split, to see early whether Python is fast enough to be worth it. A
program of its own, not SOS: core 1 ran each small script once, first in MicroPython 1.29.0 (the
"extra" level, §6's modules left out, the stop check of §5 in), then the same work in Lua 5.5 with
TLSF. The memory was 2 MB of PSRAM or 128 KB of SRAM. Both were compiled with `-O3`; the system clock
was 150 MHz. The times are the board's, with core 0 waiting in RAM.

| Script | Python, PSRAM | Lua, PSRAM | Python / Lua, PSRAM | in SRAM |
|---|---|---|---|---|
| Integer loop, 300,000 rounds | 1,302 ms | 425 ms | 3.1 | 3.4 |
| Function calls, `fib(20)` | 157 ms | 59 ms | 2.7 | 2.9 |
| Floats, 100,000 rounds | 2,238 ms | 385 ms | 5.8 | 6.0 |
| Strings, 5,000 built | 906 ms | 810 ms | 1.1 | 1.8 |
| Tables, 20 × 1,000 inserts and lookups | 397 ms | 121 ms | 3.3 | 5.7 |
| 30,000 short-lived lists of three | 373 ms | 990 ms | 0.4 | 0.5 |
| Full collection, 1,000 live lists | 5.7 ms | 9.5 ms | 0.6 | 1.2 |
| Full collection, 10,000 live lists | 70 ms | 85 ms | 0.8 | didn't fit |
| Full collection, 20,000 live lists | 124 ms | 152 ms | 0.8 | didn't fit |

What core 0 kept of its own speed beside a script, reading 8 KB of flash over and over:

| Beside | Python, PSRAM | Lua, PSRAM | Python, SRAM | Lua, SRAM |
|---|---|---|---|---|
| the integer loop | all | 92 % | all | all |
| the short-lived lists | 51 % | 20 % | 76 % | 47 % |

**What it says for the design:**

- **The collector isn't the problem it was feared to be.** It is a little faster than Lua's in PSRAM,
  and the pause for 20,000 live lists of two is an eighth of a second.
- **PSRAM can stay the default** (§4). It costs Python 3 to 58 % on the scripts, less than it costs Lua.
- **Python loads core 0 less than Lua does** when it makes many objects. Nothing here says SSH would
  suffer more than it does beside a Lua script.
- **Running code is about 3 times slower than Lua's, and floats about 6.** So calculation belongs in
  Lua, and `sos.la` isn't worth porting for speed alone. Fetching, text, files and small automation
  are where Python fits.
- **Step 2's stop rule** says "several times slower" for a plain loop. 3.1 is at the edge of that,
  and accepted (question 7).
- **Not tried, if speed matters later:** the interpreter's main loop in SRAM, and single precision
  floats, which need no object each.

**Its limits:** one run of each. No SSH, Wi-Fi or card was active, so what core 0 kept is a stand-in for
SOS's own work. Lua ran without its stop hook, and neither ran under the MPU.

### 10.2 The `python` command on dev-3

Measured 2026-12-24 in SOS itself, 218 MHz, under the MPU, compiled with `-Os`: `time`, the best of three, in
seconds.

| Script | Python, PSRAM | Lua, PSRAM | Python, SRAM | Lua, SRAM |
|---|---|---|---|---|
| 300,000 integer steps | 1.11 | 0.35 | 1.05 | 0.30 |
| `fib(22)` | 0.36 | 0.17 | 0.31 | 0.12 |
| 100,000 float steps | 2.34 | 0.24 | 1.50 | 0.21 |
| 20,000 strings | 3.73 | 2.89 | 3.09 | 1.18 |
| 60,000 small lists | 0.85 | 3.50 | 0.53 | 1.78 |
| an empty script | 0.05 | 0.04 | 0.01 | 0.03 |

- **Python is for convenience, not for calculation.** Floats take 10 times as long as Lua's in PSRAM and 7 times in
  SRAM. Each result is a new object in the heap (a double doesn't fit MicroPython's word), where Lua's is a
  value in place; that PSRAM costs so much more than SRAM fits it. Single precision, or a representation that
  holds a float in the word, would avoid the object; neither was tried.
- **Core 1's stack** reached 25 of 32 KB, in the test of deep nesting.
- **A file with very many long constants compiles slowly.** For each string of more than 10 characters (and
  each float) the compiler compares all those before it in the file. 1,500 functions with one each, 84 KB, took
  15.8 s to import. The time goes with the square of their number: on a PC, the same file with one repeated
  string took a sixth of the time or less.

## 11. Not verified

- **Speed inside SOS:** §10.1 timed the interpreters alone. SSH typing and transfers beside a Python
  script weren't measured.
- **The MPU:** that the interpreter writes nothing outside the arena, the stack and the section was
  read from the compiled files' symbols, not watched. `sys.executable`'s object is in `.data`; that
  module entry is left out.
- **§6's list** is from reading v1.29.0's configuration. It needs a second look by someone trying to
  get out, before anyone but root may start Python.
- **`errno`:** whether the maths functions write it from core 1, which would fault under the MPU.
- **Stack depths:** the unchecked recursion (§4) was seen on a 64-bit PC, not on the board.
- **The abort in the middle of a prompt's line:** `tests/test_py_prompt.c` stops and aborts lines at many moments
  and uses the session after each, on a PC. On dev-4 one such abort was tried (2026-12-31): the session went on.
- **The generated headers** in SOS's build, with its warnings as errors.
- **§3's table** counts names in the sources; parts marked "none" still speak of Lua in messages.

## 12. Alternatives considered

- **Python in the native box** (native.md): the stronger wall, and machine code could then be
  allowed. It needs the system calls and the loader first. The user chose Lua's trust (§9). The C
  interface of §3 is what would change if it moves there later.
- **A second copy of the services for Python.** Lua stays untouched, but every fix to rights and
  checks has to be made twice.
- **The `rp2` port as it is.** It owns the board: USB, Wi-Fi, flash and both cores. It can't share
  them with SOS.
- **CircuitPython.** Built around its own board support and USB drive, and harder to embed.
- **Python through WebAssembly** (#700). An interpreter run by an interpreter; the sandbox is good,
  the speed isn't.
