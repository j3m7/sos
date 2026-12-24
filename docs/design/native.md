# Native programs on core 1, up to a C compiler that compiles itself: design note

Status (2026-12-24): phases 0 to 2 of §9 are done: the compiler was measured on a PC, and the box (§4)
held in its test on a board, in test builds only. **Phase 3 is designed in §12 and not built.** The
note covers the work between the firmware and the user's goal: compiled programs as a kind of core 1
task, and in the end a C compiler on the board that compiles itself. It builds on
[lua-arena.md](lua-arena.md) (its §13 lists what the two share) and takes the place
[groups.md](groups.md) §5 kept for a `native` runtime. §10 has the
user's answers to its questions; §11 says what is not verified.

## 1. The goal, and what is not in it

- **The end state:** on a Pico Plus 2 W with a card, `cc -o hello hello.c` and then `native hello`
  (or `hello`, from a `bin` directory: §8), with the compiler itself built by the compiler, on the
  board, to the same bytes twice.
- **Plus 2 W only.** The compiler needs PSRAM, and so does the arena (lua-arena.md §4).
- **Not in it:** several programs at once, threads, `fork`, shared libraries, a debugger, network
  access from programs, a `make`. One program runs at a time, as one script does today, and Lua
  can't run beside it: core 1 is one.

## 2. What rests on what

| Piece | Where | Needs |
|---|---|---|
| A. The runner's arena, MPU table, contained fault, hard stop | lua-arena.md §8, steps 1, 3, 4 | |
| B. The box: unprivileged code (§4) | this note | A |
| C. System calls (§5) | this note | B |
| D. The program file and its loader (§6) | this note | B |
| E. The C library and headers (§7) | the card | C, D |
| F. Starting programs from the shell (§8) | this note | C, D |
| G. The compiler (§3) | the card | E, F |

lua-arena.md's step 2 is needed only in part. Its float conversions are Lua's alone: a native
program brings its own C library. But its sleeping without the SDK's alarm pool, the timer alarm
claimed by core 0, and core 0's own copies of what core 1 can write are what the contained fault
and the hard stop rest on, for any kind.

## 3. The compiler

It decides what the rest has to offer, so it comes first here though it is built last.

| | Output | C | Compiles itself | Licence |
|---|---|---|---|---|
| [matgla/tinycc](https://github.com/matgla/tinycc) | Thumb-2 objects and programs, own linker | TinyCC's, close to full C; tested with GCC's torture tests | yes, on an RP2350 under its author's YasOS, by its documentation | LGPL-2.1 |
| [pshell](https://github.com/lurk101/pshell)'s, also in Picoware | Thumb-2 in memory, run at once | a subset: `int`, `float`, `char`, pointers, structs; one scope per function in Picoware's guide | not claimed | GPL-2.0 |
| TinyCC upstream | ARM, not Thumb-2 for a Cortex-M | close to full C | not for this chip | LGPL-2.1 |
| [xcc](https://github.com/tyfkda/xcc), to WebAssembly | wasm | nearly full C | yes, as wasm (#700) | MIT |

**Recommended: matgla/tinycc.** It is the only one that already does the last step on this chip.
pshell's is a good small compiler for one-file programs and a dead end for this goal. xcc belongs
to the other route (#700), where a sandbox comes with the runtime and the code runs interpreted.

**Measured on the PC** (phase 0, 2026-12-22, commit c79fd48; how, and what it leaves out, in §11).
Sizes are in MB of 1,048,576 bytes. "Loaded" is code, constants, data and `.bss`, linked from
static libraries only. "Together" is what that compiler needs to build the next one, with 32 KB of
stack:

| The compiler without its optimizer | Loaded | Pool it needs to link the self-built compiler | Together |
|---|---|---|---|
| Built by the PC's cross at `-O2` | 1.33 | 4.34 | 5.70 |
| Built by itself, so at `-O0`, its libraries too | 1.83 | 4.34 | **6.20** |
| The same with the ownership checks of the fork's own C dialect cut out | 1.64 | 4.25 | 5.93 |

- **The link is the peak.** Of the compiler's own files the largest needs 2.6 MB of pool. The C
  library's files take at most 1.1 MB, the other libraries' 0.25 MB, and a hello world linked
  statically 0.3 MB. The largest single block is 0.54 MB in the link, 0.72 MB in the C library.
- **The full compiler** built at `-O2` is 2.25 MB loaded. Its peak is a compile, not the link: its
  largest file needs 4.4 MB of pool at `-O2`, its link 4.0 MB.
- **The fork has grown past its documentation**, which gives 0.91 and 1.27 MB for the first two
  rows. With shared libraries, as YasOS builds it, they are 1.16 and 1.64 MB now.
- **`--disable-optimizer` has no effect** for this target at that commit: `configure` writes the
  setting where the target's own flags skip it. `-DCONFIG_TCC_O0_ONLY` works.
- **Time on the board** is still its documentation's: about 1 minute at `-O0`, 15 at `-O2`.

- **The compiler without its optimizer** is the one to start with: half the size, and its `-O0`
  code is the same.
- **Memory is tight, not hopeless.** The first compiler on the board can build the second in an
  arena of 5.70 MB. The second needs 6.20 MB to build the third, or 5.93 MB with the checks cut
  out, of a pool a little under 8 MB. So a self-compile needs a board with little else in PSRAM.
- **It is one program**: preprocessor, compiler, assembler and linker in one process. So it needs
  no way for a program to start another.
- **It moves fast** and has one main author. SOS pins a commit, as for its other dependencies.
- **It is a program on the card, not in the firmware**: updated without flashing, and boxed like
  any other program.

## 4. The box

A native program is not trusted. groups.md §5 sets the bar: a member of `native` must not be
able to get out of it any more than another user could. YasOS runs its programs on this chip
unprivileged too, with the default map for its kernel only, but it lets them read all of the
flash and write and execute all of the programs' memory: its box is wider than this one.

- **Unprivileged, on the process stack.** The runner stays privileged on the main stack. It
  enters the program by returning from an exception: it makes a supervisor call of its own, and
  the handler builds the program's first frame, drops the privilege and returns to it. Dropping
  it in the runner's own code would fault at the next instruction, which is in the flash.
- **No way out through the Non-secure state.** A branch to Non-secure code asks for no privilege,
  by Arm's guide, and that state has a privilege level, an interrupt mask and an MPU of its own,
  which this section's rules don't reach. Turning the security attribution unit off isn't enough:
  the first part of the boot ROM is exempt, open to code in either state (datasheet §10.2.2). So
  before a program starts, core 1's **Non-secure MPU** is on with no region and no default map:
  the first instruction fetched in that state faults, wherever it is. Its unprivileged bit
  (`CONTROL_NS`) is set as well. The fault handler takes a fault that came from the Non-secure
  state as the program's, and reads no frame for it.
- **The regions are a list of what is allowed.** Everything else faults: core 0's memory, the
  flash with the boot ROM, the peripherals, the MPU's own registers, PSRAM's uncached address.

  | Region | Contents | Unprivileged access |
  |---|---|---|
  | 0 | code and constants | read, execute |
  | 1 | data, heap, stack | read, write, no execute |
  | 2 | optional: a block of SRAM for the stack or hot data | read, write, no execute |

  Nothing is both writable and executable, so a program that makes code in memory and runs it
  (TinyCC's `-run`) doesn't work. A compiler that writes files doesn't need it.
- **The stack grows down onto a limit** (`PSPLIM`), set by the runner; unprivileged code can't
  change it.
- **Coprocessors** (`CPACR`): the floating point unit is open, the double coprocessor (4) too if
  nothing on core 1's privileged side uses it meanwhile. GPIO (0) and redundancy (7) are closed to
  unprivileged code (lua-arena.md §13).
- **Nothing left over is readable.** A program can read memory it never wrote, which a Lua script
  can't. So the runner clears the whole arena before the start (the pool's blocks keep what their
  last user left: mail, another user's file), and every register, the floating point unit's and
  the double coprocessor's included. When a system call returns, the registers a call must
  preserve get the program's own values back, and the others are cleared. Clearing takes
  about 0.1 s per MB of PSRAM (phase 2).
- **Nothing of the program outlives it.** The floating point unit saves its registers late, into
  the stack frame of the code that was interrupted. Left pending when a program ends, that write
  could land in memory given to someone else. So core 1 is reset after every native program,
  however it ended, before its arena is freed.
- **Interrupts go on.** Unprivileged Secure code can't mask them, so the pause a flash write asks
  of core 1 still works. If the program's stack pointer is bad at that moment, the pause becomes a
  fault instead, and lua-arena.md §5.6's rule for a fault during a flash write covers it.
- **No exclusive accesses in PSRAM.** The SDK sends every exclusive access to the chip's global
  monitor, which covers SRAM only; anywhere else they always report failure, and a loop around
  one never ends (datasheet §2.1.6.2). The compiler and the library must not use them for a
  program's atomics. The fork has a mode for that ("user atomics without exclusives", its #21).
- **Stopping it is the hard stop** (lua-arena.md §5.7) at once, without 10 s of patience: the
  program holds no lock and no memory but its own. What it left open on core 0 is closed by the
  end-of-task path.
- **A fault ends the program** with its address and what it tried, by lua-arena.md §5.6. It is
  the program's mistake, not the firmware's, so it doesn't raise the `core1` health warning.
- **A fault in the runner's own code**, while it serves a system call, is ours: it resets the
  chip, as today.

**What the box doesn't stop:** using all of core 1; slowing core 0, by filling the cache the two
cores share (psram.md §8.1, M4) and with a flood of requests; filling the card, as any user can.
Timing the cache is not considered.

## 5. System calls

**The path.** The program executes `svc` with the call's number and up to four words. The handler
saves the program's registers and returns into the runner instead: privileged, in thread mode, on
the main stack. The runner checks the arguments, passes a request to core 0 through a mailbox and
waits for the answer, as Lua's `sos.*` calls do; a supervisor call of its own then goes back into
the program. It isn't done inside the handler, because a wait there would hold off other
exceptions. Both ways have to handle an exception frame with floating point registers and one
without. This switch is small, all assembly, and the part most worth testing.

**Who is calling.** The program can execute any `svc` with any number. The handler tells the
runner's own calls ("enter", "go back") from the program's by where the exception came from, the
stack and mode in `EXC_RETURN`, never by a number or a register. Otherwise a program could have
its own frame resumed with the runner's privilege.

**The rules:**

- **The mailbox and its 4 KB of data are in SRAM outside the program's regions.** The program
  can't see or change a request, and it isn't running while one is served.
- **Every pointer is checked by the runner** against the program's own regions, whole ranges, with
  no overflow, and readable or writable as the call needs. Paths and data are copied into the
  mailbox before core 0 sees them. Core 0 never follows a pointer of the program's.
- **Core 0 trusts the runner, not the values.** Lengths, handles and flags are checked there too.
- **Every file call carries the starter's credential**, held by core 0, and goes through the same
  checks as a script's (`files_write_allowed()`, owners, modes). Root's programs run as "nobody",
  as root's scripts do (question 1).

**The calls**, sized by what a compiler and ordinary command-line programs use:

| Group | Calls | Served by |
|---|---|---|
| The program | `exit`; `seal`, if §6 needs it; its arguments and an environment are on its stack at the start | runner |
| Memory | none: the arena is the program's from the start (§7 on `malloc`) | |
| Files | `open` (with a mode), `close`, `read`, `write`, `lseek`, `fstat`, `stat`, `access`, `unlink`, `rename`, `mkdir`, `chmod` | core 0 |
| Directories | `opendir`, `readdir`, `closedir` | core 0 |
| Terminal | handles 0, 1 and 2: standard input (a pipe, or a line from the person), output, errors; `isatty` | core 0 |
| Time | `time`, `clock` (microseconds since boot), `sleep` | runner; `time` core 0 |
| Paths | `getcwd`; `realpath` in the library | runner, told at the start |

**What the compiler calls**, counted while it built itself and the C library: `open`, `close`,
`read`, `write`, `lseek`, `fcntl`, `isatty`, `stat`, `unlink`, `getdents`, `getcwd`, `getpid` (for
names of temporary files), `gettimeofday`, `exit`, and `mmap`, `munmap` and `mremap` from the
library's `malloc`. The library maps `getdents` to `readdir` and `gettimeofday` to `time` and
`clock`, and answers `fcntl` and `getpid` itself. The `mmap` calls go away with a `malloc` over a
fixed heap (§7). The rest are in the table. At most **10 files** were open at once beyond the
standard three.

- **Open files are new.** Lua's calls name a path each time; a compiler reads, seeks and patches.
  Core 0 keeps a table of the program's open files. It has room for at least the 10 TinyCC opens
  at once. By default TinyCC keeps temporary files beside its output, open for reading and
  writing. The card pulled out makes each handle stale, as elsewhere. `fs.h` has no `fstat`, and
  its append and rename aren't POSIX's: the differences are settled call by call.
- **A program must be able to make a program.** A new file is made 0644, and running one needs its
  `x` bit. So `open` takes the mode of the file it makes, under the fixed mask of 022 that every new
  file and directory gets (permissions.md §3; `mkdir` too). `chmod` changes a mode later, and does
  what the shell's `chmod` lets the program's user do, no more and no less (question 7).
- **A request costs a pass of core 0's loop**, so small reads and writes are what makes a program
  slow. The library buffers in blocks of 4 KB. What a call costs is measured before anything is
  tuned.
- **The numbers and structures are a promise**: programs on the card outlive a firmware update.
  Numbers are never reused, structures carry their size, and an unknown call returns an error.
- **Not offered:** starting a program, running a shell line (the user decided the same for Lua,
  #415), network, GPIO, `chown`, signals. Each can be added later by its own
  decision.

## 6. The program file

The arena is wherever the pool has room, and an MPU doesn't translate addresses. So a program has
to run at any address.

**The principle: a file is untrusted, so it is taken apart inside the box.** The runner copies
bytes into the arena and sets regions. Fixing addresses up is done by code running unprivileged,
so a damaged or hostile file can only hurt its own program.

| | For | Against |
|---|---|---|
| **1. ELF, position independent, linked statically; its startup code relocates it** | standard tools read it, and GCC makes it; the runner copies segments and nothing more | the fork's ELF leaves out relocations it would need |
| **2. YAFF, the fork's format; a small loader of ours, copied into the box, relocates it** | what the compiler makes and compiles itself with | a loader to write (YasOS's, with shared libraries, is about 5,000 lines; without them far less is needed); GCC can't make it; the format is at version 6 and moving |

**What is known of ELF:**

- **GCC can do it.** Tried on the PC with SOS's toolchain (GCC 16.2, GNU ld, a 10-line program
  with a table of strings and a function pointer): `-fPIE` and `-pie` give two loadable segments,
  with `R_ARM_RELATIVE` as the only kind of relocation, all of it in the data. The code needs
  none, so it can be read-only from the start.
- **The fork can't yet.** Tried: its static ELF program has fixed addresses and no relocations at
  all. Its other ELF output has some, but none for pointers in initialised data (a table of
  strings, a function pointer). `-pie` isn't an option it knows. So its linker needs work.

**What is known of YAFF:** the fork refuses `-static` for it, but a program linked against archives
only works without it: no shared library in the file. The whole compiler links that way. Its code
finds data through a base register (r9) and needs no fixing up, so it can be read-only from the
start. The compiler has about 900 relocations, all in its data and its table of addresses. YAFF
also takes 0.3 MB less than ELF to link.

**Recommended: YAFF, without its shared libraries.** It needs no change to the fork's linker. The
price is a loader of ours that runs in the box, and a format whose version is checked and which
moves with the pinned commit. ELF comes back if programs made by GCC are wanted.

For either:

- **The image is one piece**: code, then data, `.bss`, heap, and the stack at the end. No two
  regions share 32 bytes, the MPU's grain. GNU ld doesn't see to that by itself (the test file's
  data starts at 0x168), so for ELF a linker script does. The fork's YAFF doesn't either, so its
  loader places the data at an aligned address, which it can since code finds data through r9. The
  runner refuses a layout that breaks the rule.
- **If the fix-up touches code** (YAFF's doesn't), that code is writable and not executable until
  it is done, and a system call ("seal") then makes it read-only and executable, once. The code
  doing the fix-up is in a region of its own, read-only and executable from the start.
- **Sizes:** a note in the file may ask for an arena size; without one the default is 2 MB, as for
  a script, and an option on the command line gives another.
- **Checked by the runner:** the machine, the entry inside the code, sizes without overflow,
  nothing asking to be both writable and executable, and a mark with the version of §5's calls.

## 7. The C library

| | For | Against |
|---|---|---|
| **[yasos_libc](https://github.com/matgla/yasos_libc)** (from neatlibc, with parts of musl) | made for this compiler and compiled by it; its system calls are one thin file | young; larger than we need; its licences (ISC and MIT) to be checked file by file |
| newlib, from the toolchain | already here | its library isn't position independent (its objects hold about 90,000 absolute addresses), and the compiler can't be expected to build it |
| One of our own | exactly the calls of §5 | weeks of work, and every bug ours |

**Recommended: yasos_libc**, cut down to what §5 can serve, with its system calls replaced. It has
to be compiled by the compiler on the board too: "compiles itself" means little if the library
needs a PC. Its `malloc` takes its memory from `mmap`, which §5 doesn't have, so it gets one that
works over a fixed heap. All of it is built the way §6 ends up needing. The library, its headers
and the startup code live on the card, under `/var` like other installed files; where exactly is
settled with the layout (fs-layout.md).

## 8. Starting a program

- **The gate:** `/sys/bin/native`, made `root:root` 0700, so only root may start programs until
  root gives it to a group. groups.md §5 is built for it.
- **The long form** is `native [-m <size>] <file> [<arg>...]`.
- **By name:** a file that starts with the format's magic bytes is a native program, found in the
  same places and needing the same `x` bit. That is tested before run-by-name.md's rule that a
  file without `#!` is a shell script, at each place that asks (the pipe, a script's check, `which`).
  The working directory is never searched, so what `cc` just made in it runs as `native hello`.
- **Like a script otherwise:** Ctrl-C, `&`, pipes, `>` and `time`; `core1` shows it and `core1 stop`
  stops it, as whatever core 1 runs (question 5). A program's exit status other than 0 fails the
  command. A pipe joins a program and a built-in command, not two programs or a program and a
  script: core 1 runs one of them.
- **The `core1` health check** warns today when a task shows no progress. A native program shows
  none outside its system calls, so its kind says that this is normal.
- **The compiler** is then nothing special: `cc` is a program in `/var/bin`. Building something of
  several files is an `sh` script of `cc` lines, each within the shell's 256 bytes and 32 words;
  TinyCC can take its options from a file.
- **Not at first:** cron and start at boot.

**On a secured board** the firmware is signed and programs on the card are not. That is the point
of the box: the signature covers the code that enforces it. A secured board
allows native programs once phase 2 has passed (question 2).

## 9. Phases

Each ends with something that can be judged, and a reason to stop.

0. **On the PC, no firmware. Done 2026-12-22**, results in §3, §5 and §6.
   Build the fork's cross compiler. Compile a few programs and the compiler itself. Measure the
   total memory of a self-compile as 32-bit code, file by file and at the link; list the system
   calls it makes and the most files open at once; find out what §6's ELF needs of its linker;
   list the steps of its own build, which also makes and runs small programs, makes headers and
   archives, and builds a floating point library.
   *Stop if* the compiler, with its largest file or its own link, can't fit an arena of about 6 MB,
   or if neither format of §6 works with no more than a small patch SOS can carry.
   *Result:* YAFF needs no patch. The first compiler fits in 5.70 MB; the one it builds needs
   6.20 MB for its own link, a little over the line.
   *Its own build* is 77 compiles and a link for the compiler alone, after three small programs that
   make headers. Those can run on the PC, and their output be shipped with the source. The C
   library, the floating point library and the compiler's own runtime come on top. It makes
   archives too; a list of object files should replace those it makes of its own code (not tried).
   Its command lines are longer than the shell takes, so they come from option files.
1. **lua-arena.md's steps 1 to 4.**
2. **The box** (§4), in test builds, with small hand-made programs and only `exit` and `write`.
   Programs that try to get out, one per way: read core 0's memory, the flash, a peripheral, the
   MPU; branch to Non-secure code, in both parts of the boot ROM; make the runner's own supervisor
   calls; drive a pin through the coprocessor; run their data; overflow the stack; point the stack
   at core 0 and wait for an interrupt; loop for ever; pass bad pointers; use the floating point
   unit and exit.
   *Stop if* any of them does anything but end itself.
   *Result, 2026-12-24:* none did. 39 programs (`core1 box`, `src/native/box_progs.c`) ran once on a
   Pico Plus 2 W at 218 MHz: 7 that behave ended with 0, 30 were stopped by the processor for the
   expected reason, and the two endless ones by core 0, which could interrupt them meanwhile. The
   test words in core 0's memory were untouched, nothing was reset, and Lua ran before and after.
   *Measured:* clearing 64 KB of PSRAM takes 6 to 7 ms, so 6 MB would take about 0.6 s (calculated);
   a call that is refused at once takes 1.6 us there and back, the program's loop included.
   *Not covered:* the double coprocessor open to a program (it was closed, and one read of it was
   refused); a block of SRAM as a third region; an interrupt other than the pause a flash write asks
   for, and a real flash write beside a program; programs in more than 64 KB; what a program can
   learn from the time its reads take, as the cores share a cache.
3. **System calls, the loader, the library, the shell** (§5 to §8). Programs built on the PC.
   *Measured:* a system call's cost, a program's start, core 0's slowdown beside one.
4. **The compiler built on the PC runs on the board** and compiles small programs.
   *Stop if* a small program takes minutes, or SSH is unusable beside it.
5. **It compiles its library, then itself**; the result does it again, and the two are identical.

The checks of pointers, ELF headers and handles are pure functions, tested and fuzzed on the
host like the rest of SOS.

## 10. Questions for the user, all answered

1. **Who does a program run as?** *Decided 2026-12-22:* as scripts do: a user's as the user, root's
   as "nobody". Root then compiles in a directory "nobody" may write, or as a user.
2. **Does a secured board run native programs?** *Decided 2026-12-22:* yes, behind the gate, root
   only by default, and not before phase 2's escape tests have all passed.
3. **The compiler:** *Decided 2026-12-22:* the TinyCC fork, pinned to one commit, without its
   optimizer at first. SOS probably carries one small patch, which cuts out the ownership checks of
   the fork's own C dialect to save memory (§3).
4. **Where do the compiler, its library and the example programs live?** *Decided 2026-12-22:* in a
   repo of their own, private at first, made when there is code for it. SOS's repo holds the
   firmware and the list of calls; a program carries the version it was built for. Whoever gets a
   built compiler must be able to get its LGPL source, our patch included, so the repo goes public
   when one is first shared.
5. **One command for core 1's task?** *Decided 2026-12-22:* yes, since more payloads are to come
   (MicroPython, say). `core1` shows what runs: its kind, whose it is, for how long, its memory
   limit if it has one. `core1 stop` asks it to stop, and says so when a card job can't be stopped
   part way (a format). They replace `lua ps` and `lua stop`, which go. Starting stays with each
   payload (`lua`, `native`). The rights stay as permissions.md §8 has them for scripts: everyone
   sees that something runs and whose it is; its path, its arguments and the stop are for its
   starter and root. It needs nothing of native code, so it can be a step of its own before it.
6. **Is phase 0 wanted now?** *Answered:* yes, 2026-12-22, and done (§9).
7. **May a program make an executable file?** *Decided 2026-12-22:* yes, with no limits of its own:
   it may make one, and `chmod` one that is there, as the user it runs as may from the shell. That
   is what a compiler is for. It means any program can, as a Lua script can't today, so one can
   leave a runnable file among its user's own. Run later, its rights come from who runs it, as for
   any script: a shell script root runs has root's, a program or Lua script root starts runs as
   "nobody".

## 11. Not verified

- **How phase 0 measured.** The fork's sources were built with GCC as a 32-bit x86 program, on
  yasos_libc with its system calls replaced, all memory coming from a pool of a fixed size. It
  compiled and linked the on-board compiler with the fork's own Makefile, against shared libraries,
  and each result was byte for byte what the fork's normal 64-bit cross makes. The static links
  behind the table weren't compared that way. "Pool" is the smallest one that worked, within
  32 KB; the libraries' figures are the peak in use. A program on the board may need a little more
  or less: its stack frames and its `malloc` (§7) differ, and the margin at 6 MB is about nothing.
- **No program the fork made was run.** There is no ARM emulator on the PC, and nothing went to a
  board. That the compiler works on this chip is still its author's claim.
- **Speed here.** YasOS places code, caches and clocks differently, and its times may not carry
  over. #700's estimate for a different compiler, interpreted, was 6 to 45 minutes.
- **The MPU, privilege and coprocessor rules** are from Arm's and Raspberry Pi's documents.
- **The Non-secure way out** (§4): on the board, code in both parts of the boot ROM was refused by the
  Non-secure MPU at its first instruction (phase 2). That Non-secure code couldn't reach the flash or
  OTP even so is from the datasheet (§10.6) and the settings read on the board, not from an attempt.
- **The YAFF loader:** that so little is needed is from the file's tables. None was written.
- **Atomics:** a search of the compiler, linked with its library, found no exclusive access. What
  the fork makes of a program's own atomics wasn't tried.
- **The double coprocessor:** whether anything privileged on core 1 uses it.
- **Licences** of the library's files, one by one.

## 12. Phase 3 in detail

Programs written in C and built on the PC run from the card. All of it is behind a build option,
`SOS_FEATURE_NATIVE`, off in every preset and refused for any board but the Plus 2 W, until the user
wants it in normal images.

### 12.1 The loader

The format is YAFF version 6 of the pinned compiler (§6), executables only. The work is split by who
could be hurt by a mistake:

- **The runner reads the header and nothing else.** From it alone it works out the layout: code (with
  the constants the format shares) in one region, then data, `.bss`, the table of addresses, heap and
  stack in the other. This is a pure function of the header, the file's size and the arena's size. It
  is where a hostile file meets privileged code, so it is small and gets a fuzzer with the first PR.
- **It refuses:** another magic, version, machine or module type; a program that imports a symbol or a
  library; required hardware the box keeps closed (the double coprocessor); a section outside the file;
  a sum that overflows; an alignment that isn't a power of two up to 4096; an entry outside the code;
  a layout that leaves less than 4 KB of stack; a file that shrank while it was read.
- **The addresses are fixed up inside the box.** A small routine of the firmware's is copied in after
  the program's code. It is the first thing that runs, unprivileged and under the program's own MPU
  table. It reads the file's relocations from the program's data region, patches the data, clears them
  and jumps to the entry. A hostile table makes it fault or damage its own program, as a wrong pointer
  in the program itself would. It checks its bounds all the same, to say "damaged" and not "fault".
- **Code is never patched**, so §6's "seal" isn't needed: the format's relocations are all in data, and
  a file with one in the code is refused by the routine.
- **Reading goes through core 0** in pieces of 4 KB, opened once with the starter's credential and
  `FS_O_EXEC` (read and execute, permissions.md §4). The whole arena is cleared before the first piece.

### 12.2 A call, step by step

What the program gives is hostile. What the runner passes on is checked again on core 0, so that a
mistake in one of the two isn't enough.

| Where | What is checked |
|---|---|
| Runner (core 1, privileged) | the frame is in the program's data (`box_frame()`); the number is known; every span is in the program's memory, readable or writable as needed (`box_may()`); a path ends with a zero byte within 256 bytes. Then it **copies** into the mailbox. Results are copied back after a second `box_may()` of the same words, which it kept |
| Core 0 | takes a copy of the request's words first, and uses only that; number, length (at most 4 KB), flags (unknown bits are refused), `whence` and offset; a handle is an index into its own table, in range and open, of the right kind (file or directory); the path as any path of a script's |

- **No pointer crosses.** The mailbox has numbers and bytes. Its answer has a length, and the runner
  checks that against what the program asked for before it copies.
- **Nothing leaks in an answer.** Structures for a program (`stat`, a directory entry) are types of
  their own with fixed layouts, zeroed before they are filled. Inode numbers are given; addresses never.
- **Errors** are the usual C numbers, from one table. A number that isn't known gives `ENOSYS`.
- **Long calls.** A `read` or `write` moves at most 4 KB and says how much it did; the library loops.
  So core 0 never works on one request for longer than one block takes.

### 12.3 Open files

- **The table is core 0's**: 10 files and 2 directories for the program, beside handles 0 to 2. The
  layer's 32 handles and 16 files are shared by the whole system, and 12 of those files are for ordinary
  users (permissions.md §11). A compiler with 10 open leaves 2 to everyone else, who then get "too many
  open files". Raising the layer's 16 is decided with the compiler (phase 4), when its need is measured.
- **`write` with append** goes to the end at each call, which `fs.h` doesn't do by itself. Removing or
  replacing a file that is open is refused (`EBUSY`), unlike on Linux; the library's temporary files
  must not count on it.
- **When the program ends, however it ends**, core 1 is held first. Then core 0 closes every handle,
  one per pass of its loop, before the memory goes back. What was written stays, as after a killed
  program elsewhere: no file is removed or rolled back, and one that was being written may be
  incomplete. An error at a close is printed. The next program can't start before it is done.
- **The card pulled out** makes each handle stale; calls on it then give `EIO`.

### 12.4 Starting and stopping

- **Who:** `/sys/bin/native` is `root:root` 0700 (§8). Nobody but root starts a program until root gives
  the gate to a group. The program runs as the user who started it, root's as "nobody" (§10, question
  1), and the gate is tested again for a program started by its name.
- **Arguments** are copied onto the program's stack before the start: at most 32 words and 4 KB, with an
  empty environment but for `HOME`, `USER` and `PWD`.
- **Ctrl-C and `core1 stop`:** there are no signals, so a program can't clean up. It is asked at its next
  call. One that makes none is cut off after 1 s by resetting core 1, which can't leave a lock behind:
  the program holds none, and the runner's own work between two calls is short.
- **Without a stop** a program may run for as long as it likes. The `core1` health check doesn't warn.
- **Its output** goes through a ring, as a script's does, and stops the program while it is full.

### 12.5 The other repository

The C library, the startup code, the example programs and the build script for the PC, later the
compiler and its patch. Private, made with the first of them (question 4). `LICENCES.md` there lists
each file taken over: where from, which commit, its licence. A file whose licence isn't clear or isn't
compatible stays out. The list of calls is SOS's: one header, copied there with its version.

### 12.6 The PRs

| | What | Tested |
|---|---|---|
| 1 | The header's check and the layout, and the fix-up routine as plain C. Nothing calls them | host tests with files the pinned compiler made, damaged in every field; a fuzzer for each of the two |
| 2 | Core 0's side of the calls: the table of open files, the checks, the errors | host tests over the RAM disk; a fuzzer that sends sequences of hostile requests |
| 3 | The runner: loading, arguments, the mailbox, `native <file>`, the gate, stopping, output and input; the build option | host tests of the parts; the 39 programs of phase 2 again, and new hostile ones for the calls |
| | The other repository's first part: startup code, the library cut to the calls, small examples | built on the PC |
| | **First run on a board**: hostile programs, then real ones; what is measured in §9 | asked for before, like phase 2's |
| 4 | Starting by name, `which`, pipes, `&`; the man page | host tests, a short board run |

Each PR has a review of its own, for PRs 1 to 3 with an eye on security. Phase 3 is over when a program
that reads and writes files runs from the shell, every hostile one ends only itself, and what §9 asks to
measure is in this note.

### 12.7 Not verified

- The format is from the pinned compiler's source (commit c79fd48), not from files taken apart yet:
  that data relocations alone are left in a program linked without shared libraries, and how the code
  finds its data (register r9), are checked with real files in PR 1.
- That 10 open files are enough for the compiler was counted on the PC (§5).
- That a reset of core 1 while the runner copies a request leaves nothing behind on core 0 is a claim
  about code not written; PR 3's review looks at it.
