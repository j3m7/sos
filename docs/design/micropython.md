# MicroPython on core 1, beside Lua: design note

Status (2026-12-23): **a design; no firmware is built, nothing was run on a board.** It adds Python
as a second language for scripts: the same `sos` functions, rights and limits as Lua's, on the core 1
parts that [lua-arena.md](lua-arena.md) builds. The interpreter was compiled for the board's CPU and
tried on a PC (§10). §9 has the user's answers and the open questions; §11 what isn't verified.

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
| `lua_json.c`, `lua_la.c`, `lua_date.c`, `lua_screen.c`, `lua_dir.c`, `lua_stdin.c`, `lua_info.c` and others | about 3,300 | in their bindings |
| `lstrlib_sos.c` | 1,922 | Lua's own library, stays |

(Lines on the branch `lua-arena`, 2026-12-23.)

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
- **What stays Lua's:** the `lua_State` bindings, the stop hook and its tick, `lua_mem.c`, the
  float conversions, `lstrlib_sos.c`, Lua's prompt and completion.
- **JSON, dates and `sos.la`** don't move in this step. JSON has MicroPython's own module; the date
  arithmetic is separated from its bindings when Python needs it (§7); `sos.la` waits.

**It changes no behaviour.** Same commands, messages and timings; the Lua tests pass with no change
but names. It is reviewed as a move: one commit of renames, then the seams. It touches most of
`src/lua`, so it needs a time when nobody else is changing that directory.

**native.md §5's mailbox** (system calls: open files with handles) is a different shape from this one
(a path on every request). They stay two unless native's is built first, in which case Python's
`open()` may be better served by its handles. That is looked at when E starts.

## 4. The interpreter

- **Version:** v1.29.0 (tag commit 0fd6c573), pinned as a submodule in `lib/micropython`. Licence MIT.
  Its own submodules (35 libraries) are not fetched: SOS compiles `py/` and a few files of `extmod/`
  and `shared/`.
- **The build:** MicroPython generates headers from its sources and the configuration (the table of
  interned names, the module list) with Python scripts. Upstream has CMake rules for it
  (`py/mkrules.cmake`). The host tests generate their own, since the configuration differs.
- **SOS's port** is `src/python/mpconfigport.h`, the hooks (output, import, `open`, time) and the
  runner's kind.
- **Heap:** its garbage-collected heap takes the arena directly: 2 MB in PSRAM by default, `-s` and
  `-m` as for Lua. No TLSF. What isn't in that heap: 624 bytes of state (`mp_state_ctx`) and a few
  words of modules, which go in lua-arena.md §5.4's section.
- **No shared allocator, no lock:** none of the compiled files calls `malloc`, and `printf` only in
  the example port's output function, which SOS replaces.
- **The C stack:** core 1's 32 KB. The interpreter checks a limit on every call and in its regular
  expressions, and raises `RuntimeError`. The limit leaves room for the deepest C path below a
  check and for an interrupt; it is measured, as Lua's 20 levels were.
- **Numbers:** double precision, as Lua's. A float is then an object in the heap, 16 bytes each, so
  arithmetic in a loop makes garbage. Single precision can avoid that but is a poor match for
  timestamps and for data shared with Lua. Its cost is measured in step 2.
- **Integers have no size limit**, so one operation can run for a long time (§5).

## 5. Stopping, and faults

- **The check** is at the interpreter's own hook, run at each branch (`MICROPY_VM_HOOK_LOOP`): it
  adds to the heartbeat and looks at `core1_stop_asked()`. No timer interrupt is needed.
- **Two stages.** A stop first raises `KeyboardInterrupt`, which Python programs expect and which
  lets `finally` and `with` do their work. If the script is still running 2 s later it is aborted
  (`mp_sched_vm_abort()`): that can't be caught, and nothing more of the script runs. Tried on the
  PC against `while True: try: ... except: pass`: the abort ended it, and the interpreter ran the
  next code normally.
- **One long C call** (a huge multiplication, sorting a big list, a regular expression that
  backtracks) sees neither. The hard stop of lua-arena.md §5.7 ends it after 10 s, as for Lua.
- **What is left open** is closed by core 0's end-of-script path, as after a Lua error. Text a script
  wrote but hadn't flushed is lost on an abort.
- **A fault** in the interpreter's C code ends the script (lua-arena.md §5.6). The messages, the
  patience before a hard stop and the health check's wording come from the kind.

## 6. What a script must not be able to do

The user's decision (§9, answer 2): Python is trusted as Lua is. It runs privileged; the MPU catches
bugs and is not a wall against code that means it. So **nothing in the language may hand a script
raw memory or run code SOS didn't compile.** Lua's sandbox refuses bytecode for that reason. For
MicroPython this takes more, and some of it is **on by default** at the feature level proposed here:

| Left out | Why |
|---|---|
| Machine code: `@native`, `@viper`, `@asm_thumb` (`MICROPY_EMIT_*`) | runs any instruction, privileged |
| `.mpy` files, frozen or from the card (`MICROPY_PERSISTENT_CODE_LOAD`) | the interpreter doesn't check bytecode; crafted bytecode reads and writes any memory |
| `marshal`, a function's `__code__` and building code objects (`MICROPY_PY_MARSHAL`, `MICROPY_PY_FUNCTION_ATTRS_CODE`) | the same, from inside a script |
| **`uctypes`: on by default** (`MICROPY_PY_UCTYPES`) | reads and writes any address, by design |
| `machine` (`mem32` and the like) | registers and memory; also the name is kept for §8 |
| `_thread`, `sys.settrace` | not needed; they add risk |

- **The configuration says each one explicitly**, even where the default is off, and a compile-time
  check fails the build if one is on. A host test checks from Python that none can be reached.
- **What remains** is the interpreter's own bugs. Upstream isn't written to hold hostile scripts,
  and gets less scrutiny for it than Lua. It is a reason for the gate below, and for fuzzing (§10).
- **The gate:** `/sys/bin/python`, made `root:root` **0700**: only root may start Python until root
  opens it to a group (groups.md §5). Lua's is 0755. With no card to read it from, only root.
- **Rights:** Lua's, by the same code (§3). A script runs as who started it, root's as "nobody". No
  shell commands, no GPIO.
- New concerns found on the way go to #415, as Lua's do.

## 7. What a script sees

**The commands:** `python <file> [<arg>...]`, `python -e <code>`, `python` alone for a prompt; `-s`,
`-m` and `-b` as for `lua`. `core1` shows and `core1 stop` stops it.

**By name:** a file whose first line is `#!/sys/bin/python` (run-by-name.md §4).

**The language's own ways come first.** Where Python has a usual way, that is what works:

| Python | Served by |
|---|---|
| `print`, `input`, `sys.argv`, `sys.exit` | the ring, the input request |
| `open()` for reading, writing and appending, text or binary; `with` | the file requests, by path and place |
| `import` of `.py` files: the script's directory, `~/lib`, `/var/python/lib` | the file requests |
| `os.listdir`, `stat`, `remove`, `rename`, `mkdir` | the file requests |
| `time.time`, `sleep`, `ticks_ms` | the clock, core 1's sleep |
| `json`, `re`, `binascii`, `random`, `math`, `struct`, `heapq` | MicroPython's own |

`open()` can't do reading and writing at once (`r+`), nor change the middle of a file: a request
names a path and reads from a place, or writes a file from its start or its end. It raises an error
rather than doing something else.

**`import sos`** is for what Python has no usual way for, with Lua's names and results, so
docs/lua.md's descriptions hold for both:

1. first: `sos.http`, `log`, `health` and its tables, `sensors`, `hash`, `hmac`, `mem`;
2. then `sos.screen`, `every`/`after`, the network functions, the local dates;
3. `sos.la` only if wanted: its matrices are Lua objects through and through.

Errors are exceptions: `OSError` with the text Lua returns as its second result.

## 8. Later: existing Pico scripts

The user's words: "Lets start with sos.* now and work on compatibility later." What this note does
for it: the names `machine`, `network` and `socket` stay free, and importing one says that SOS
doesn't have it. What it will need: pins for scripts at all (#40, not decided for Lua either),
sockets through the mailbox, and a rule on who may use them.

## 9. The user's answers, and open questions

1. **What is it for?** *Decided 2026-12-23:* scripts with `sos.*` first; compatibility with Pico
   scripts later.
2. **How far is it trusted?** *Decided 2026-12-23:* as Lua is, not in the native box. With it, as
   proposed: no machine code, and root only at first.
3. **Open: the split of §3, and when.** *Recommended:* yes, as a PR of its own that changes no
   behaviour, right after `core1 stop` lands. Sooner collides with the arena work in the same files.
   Without it there would be two copies of the code that enforces rights.
4. **Open: Ctrl-C.** *Recommended:* the two stages of §5. The alternative is to end the script at
   once, as Lua's stop does; `finally` and `with` then don't run.
5. **Open: the command's name.** *Recommended:* `python`, short and what people type. `micropython` is
   more exact, since the language is a subset.

## 10. Build order and tests

Each step waits for the user's go. Each is a PR or a few.

0. **On the PC. Partly done 2026-12-23**, from the upstream tag, outside the repo:

   | Compiled for the Cortex-M33, `-Os`, GCC 16.2 | Bytes of flash |
   |---|---|
   | the interpreter, basic features | 105,539 |
   | the interpreter, the "extra" level proposed here | 120,096 |
   | the same linked with `json`, `re`, `binascii`, `random`, `heapq`, the C and maths libraries | 159,528 |
   | for comparison, all of Lua in the release image, its `sos` functions included | about 204,000 |

   These builds had `uctypes`'s table entry but not its code, and no `sos` module, `open()` or
   import. SOS already links part of the libraries. The image is 2,116 KB, and
   the update slots planned in ota.md are 4 MB.
1. **The split** (§3). Host tests as they are; one run of the Lua tests and smoke on dev-3.
2. **A minimal Python in a test build:** `python <file>`, `-e`, `print`, stopping, `import`, the gate.
   *Measured:* a loop, floats, strings and a full collection, in PSRAM and SRAM, against Lua; core 0's
   pass times beside each; the stack's peak.
   *Stop if* SSH is unusable beside a script that collects often, or if a plain loop is several
   times slower than Lua's.
3. **Files and the first part of `sos`** (§7), and Python in release builds.
4. **The prompt, the screen, timers, cron, by name, `man python`.**

**Tests:**

- **Host:** the port over the card in memory, as Lua's tests; the parts of upstream's own test suite
  that fit the configuration (`tests/basics`, `float`, `extmod`); §6's list; stopping at each
  stage; memory running out at every allocation of a small script; a fuzzer for source text and one
  for `json` and `re`, under ASan.
- **dev-3:** under the MPU, that nothing faults; a provoked fault and a hard stop; a script that
  collects without end while SSH is in use.

## 11. Not verified

- **Speed**, above all of the collector. It marks through the whole live heap, in PSRAM through the
  16 KB cache both cores share. Nothing here has measured it, or what it does to core 0.
- **The MPU:** that the interpreter writes nothing outside the arena, the stack and the section was
  read from the compiled files' symbols, not watched. `sys.executable`'s object is in `.data`; that
  module entry is left out.
- **The hard stop's cases** (§5): that a long C call ignores the abort is from reading. The PC test
  meant to show it finished too soon to say.
- **§6's list** is from reading v1.29.0's configuration. It needs a second look by someone trying to
  get out, before anyone but root may start Python.
- **The abort in the middle of a prompt's line** leaves the state usable in one case tried.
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
