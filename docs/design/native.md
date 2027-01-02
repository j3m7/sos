# Native programs on core 1, up to a C compiler that compiles itself: design note

*Programs are made by our own compiler now and are ELF files ([program-file.md](program-file.md)). What this note says of the TinyCC
fork and of its format, YAFF, is how it was decided and built before; both are gone since 2026-12-31 (§12.1).*

Status (2026-12-25): phases 0 to 2 of §9 are done: the compiler was measured on a PC, and the box (§4)
held in its test on a board, in test builds only. **Phase 3 (§12) is under way:** programs load,
run, print, use files, read their input, know the time, start by their name and exit, and a C compiler
runs as one. The command `native` is in every Plus 2 W image with a card (§12); the compiler
is a program on the card, in no image. It built itself on a board on 2026-12-25 (sdk/README.md).
The note covers the work between the firmware and the user's goal: compiled programs as a kind of core 1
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
  unprivileged code (lua-arena.md §13). In the first version 4 was closed too (§12.1). It is open to a program in its turns
  since 2026-12-31 (#2104, [scripts-beside-programs.md](scripts-beside-programs.md) §4), and r3 at the start says so
  ([program-file.md](program-file.md) §5).
- **Nothing left over is readable.** A program can read memory it never wrote, which a Lua script
  can't. So the runner clears what the program may touch before it may (the pool's blocks keep what their
  last user left: mail, another user's file; §12.9 says how far and when), and every register, the floating point unit's and
  the double coprocessor's included. When a system call returns, the registers a call must
  preserve get the program's own values back, and the others are cleared. Clearing takes
  about 0.1 s per MB of PSRAM (phase 2).
- **Nothing of the program outlives it.** The floating point unit saves its registers late, into
  the stack frame of the code that was interrupted. Left pending when a program ends, that write
  could land in memory given to someone else. So the late saving is off on core 1, and what else a
  program can leave is undone at its end ([program-end.md](program-end.md) §4). Core 1 isn't reset.
- **Interrupts go on.** Unprivileged Secure code can't mask them, so the pause a flash write asks
  of core 1 still works. If the program's stack pointer is bad at that moment, the pause becomes a
  fault instead, and lua-arena.md §5.6's rule for a fault during a flash write covers it.
- **No exclusive accesses in PSRAM.** The SDK sends every exclusive access to the chip's global
  monitor, which covers SRAM only; anywhere else they always report failure, and a loop around
  one never ends (datasheet §2.1.6.2). The compiler and the library must not use them for a
  program's atomics. Our compiler links plain loads and stores for them, `-mplain-atomics`, which
  is off in the compiler itself and turned on by `cc` and `sdk/tools/cc.sh`; `sdk/tools/apart.py`
  refuses a finished program with a `strex`. That relies on one thread, no signal handlers, and no
  memory that two programs, or SOS and a program, write at the same time. Whoever brings one of
  these has to give the programs other atomics first.
- **Stopping it is the hard stop** (lua-arena.md §5.7) after 1 s instead of 10 (§12.4): the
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
- **Every file call carries the starter's credential**, held by core 0, and the file layer tests
  owners and modes with it, as for a script's. A program that root starts has root's (question 1), and its
  first change to a protected path (`/sys`, `/var/conf`) is recorded in the log, as a command's is.

**The calls**, sized by what a compiler and ordinary command-line programs use:

| Group | Calls | Served by |
|---|---|---|
| The program | `exit`; `seal`, if §6 needs it; its arguments and an environment are on its stack at the start | runner |
| Memory | none: the arena is the program's from the start (§7 on `malloc`) | |
| Files | `open` (with a mode), `close`, `read`, `write`, `fsync`, `lseek`, `fstat`, `stat`, `access`, `unlink`, `rename`, `mkdir`, `rmdir`, `chmod`, a path's date (`utimensat`), an open file's date and mode (`futimens`, `fchmod`) | core 0 |
| Directories | `opendir`, `readdir`, `closedir` | core 0 |
| Terminal | handles 0, 1 and 2: standard input (a pipe, or a line from the person), output, errors; `isatty` | core 0; `isatty` runner, told at the start: with `&` it is true for the input alone, as `fg` lets the person answer |
| Time | `time`, `clock` (microseconds since boot), `sleep` | runner; `time` core 0 |
| Paths | `getcwd`; `realpath` in the library | core 0 |
| Full screen | `screen_open`, `screen_draw`, `screen_key`, `screen_close` (§13) | core 0 |

**What the compiler calls**, counted while it built itself and the C library: `open`, `close`,
`read`, `write`, `lseek`, `fcntl`, `isatty`, `stat`, `unlink`, `getdents`, `getcwd`, `getpid` (for
names of temporary files), `gettimeofday`, `exit`, and `mmap`, `munmap` and `mremap` from the
library's `malloc`. The library maps `getdents` to `readdir` and `gettimeofday` to `time` and
`clock`, and answers `fcntl` and `getpid` itself. The `mmap` calls go away with a `malloc` over a
fixed heap (§7). The rest are in the table. At most **10 files** were open at once beyond the
standard three.

- **Open files are new.** Lua's calls name a path each time; a compiler reads, seeks and patches.
  Core 0 keeps a table of the program's open files. The compiler needs room for 10; phase 3
  starts with 6 (§12.3). By default TinyCC keeps temporary files beside its output, open for reading and
  writing. The card pulled out makes each handle stale, as elsewhere. `fs.h` has no `fstat`, and
  its append and rename aren't POSIX's: the differences are settled call by call.
- **A program must be able to make a program.** A new file is made 0644, and running one needs its
  `x` bit. So `open` takes the mode of the file it makes, under the fixed mask of 022 that every new
  file and directory gets (permissions.md §3; `mkdir` too). `chmod` changes a mode later, and does
  what the shell's `chmod` lets the program's user do, no more and no less (question 7).
- **A request costs a pass of core 0's loop**, about 1 ms, so small reads and writes are what makes a program
  slow. The library buffers in blocks of 4 KB. Requests for files that follow one another are served in one pass,
  the programs in turns, for 10 ms at most and only while nothing else wants the loop: a wake of any other kind
  (typing, the network, a script, output, a program's end), a time that is due, or work that is ready ends it, and
  for 50 ms after typing or the network it is one call per pass as before, so a transfer or an echo isn't slowed
  (`serve_following()`, `loop_wanted()`).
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
- **Sizes:** the arena is what the file asks for, or what a heap of 1 MB needs if it says nothing (§12.1; 2 MB in all until 2027-01-01); an
  option on the command line gives another.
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

**Since then:** musl took its place, function by function and then as a whole; nothing of
yasos_libc is left. The heap is SOS's own, by TLSF's method (`sdk/libc/heap/heap.c`).

## 8. Starting a program

- **The gate:** `/sys/bin/native`, made `root:root` 0700, so only root may start programs until
  root gives it to a group. groups.md §5 is built for it.
- **Installed programs need no gate** (the user, 2026-12-31). Who starts a program by its name, or by its path as the first
  word of a line, may do so if it is `/var/bin/<name>` and root's alone: the file that was opened, and every directory above it, are
  root's and not writable by others (`files_root_alone()`). [maystart.h](../../src/files/maystart.h) is the one rule, for the start and for
  `which`, `help` and Tab. The file's own `x` bits are asked first, with the starter's rights, so `chmod 700` takes a program from the
  others, and `pkg` keeps that over an update: the new file gets the same group and loses the same bits just before it gets the name.
  - `byname_run()` marks the shell for the one call of `native_command()`. A typed `native /var/bin/irc`, with or without `-m`, has no
    mark and asks the gate.
  - A shell without a user has the gate only. So has everybody on a card that isn't adopted.
  - `sd adopt` closes `/var/bin` and `/var/lib` (0700), each if anything is in it: that card's root was another one. What a package's
    unfinished change left in `/var/apps` gets another name, or the next `pkg` would put it in place behind root's back. The mount puts the
    other directories of the layout right, but leaves these two as narrow as it finds them, or as they are if it can't look.
  - It opens code that root chose to everybody: the box ([§4](#4-the-box)) is what stands between a program that a user's
    file leads astray and the firmware.
- **The long form** is `native [-m <size>] <file> [<arg>...]`.
- **By name:** a file that starts with the format's magic bytes is a native program, found in the
  same places and needing the same `x` bit. That is tested before run-by-name.md's rule that a
  file without `#!` is a shell script, at each place that asks (the pipe, a script's check, `which`).
  The working directory is never searched, so what `cc` just made in it runs as `native hello`.
  (As built, a file in the working directory also runs as `./hello`, like any word with a `/`.)
- **Like a script otherwise:** Ctrl-C, `&`, pipes, `>` and `time`; `core1` shows it and `core1 stop`
  stops it, as whatever core 1 runs (question 5). A program's exit status other than 0 fails the
  command. A pipe joins a program and a built-in command, and two programs (each has a place of its own).
- **The `core1` health check** warns today when a task shows no progress. A native program shows
  none outside its system calls, so its kind says that this is normal.
- **The compiler** is then nothing special: `cc` is a program in `/var/bin`. Building something of
  several files is an `sh` script of `cc` lines, each within the shell's 256 bytes and 32 words;
  TinyCC can take its options from a file.
- **Not at first:** start at boot. (Cron came later: program-net.md §6.)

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
   as "nobody". *Changed 2026-12-31:* a program that root starts has root's rights, as on Linux, whatever program it
   is: from a root shell, with `sudo`, in root's schedule and in root's `sh` scripts. Commands such as `tar` and
   `edit` are to become programs, and as "nobody" root couldn't use them on root's files. Such a program can take over
   the board through the card, by root's schedule for one; the box keeps it from memory, the settings and the board's own keys, not from key files on
   the card. Since the same day that goes for
   Lua and Python scripts of root's too (permissions.md §8).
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
   any script: a script or a program root runs has root's.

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
- **Atomics:** a search of the compiler, linked with its library, found no exclusive access. A
  program's own atomics hung on the board until they became plain loads and stores (see "No exclusive accesses in PSRAM").
- **The double coprocessor:** whether anything privileged on core 1 uses it.
- **Licences** of the library's files, one by one.

## 12. Phase 3 in detail

Programs written in C and built on the PC run from the card. All of it is behind a build option,
`SOS_FEATURE_NATIVE`: on by default for the Plus 2 W with a card (the user's decision, 2026-12-25; off in
every preset until then), and refused for any other board. An independent review against the code and the compiler's source is folded in.

### 12.1 The loader

The file is an ELF file: [program-file.md](program-file.md) says what is in it, what is refused and how its addresses are put in. Until 2026-12-31 there was a
loader for YAFF version 6 too, the format of the compiler before ours (§6): code that finds its data through a table of addresses (r9),
constants that the program could write, as the format doesn't tell where they end, and three kinds of fix-ups. Such a file is refused now, with a message that says
it has to be built or installed again. The code is in git, up to 14222a35c.

**Core 0 reads the header, the program headers and SOS's note** when the program is started, and from them, the file's size and the arena's it works out
the layout, in one pure function: the program's MPU table follows from it. That is where a hostile file meets privileged code, so it is small and has a fuzzer.

**The addresses are fixed up inside the box**, by a small routine of the firmware's. It is the first
thing that runs, unprivileged, under the program's own MPU table, and gives back r9, with which privileged code starts the program. A hostile table
makes it fault or damage its own program, as a wrong pointer in the program would. It checks its bounds all the same, to say "damaged" and not "fault".
- **It runs in flash, where it lies in the firmware**, and isn't copied. For it alone the program's table has a third region, read and
  run, over exactly its section (`native_fix`, whole lines of 32 bytes, filled with `udf`). Privileged code takes that region away
  again when the routine has ended, before the program's first instruction, and a program that faults or is stopped inside the
  routine never gets there. The routine's last instruction is a call, so it ends in privileged code whatever it found.
- **It may use nothing outside itself**, not even a `memcpy` the compiler puts in: the rest of the firmware's code
  can't be reached from the box. The build checks that its object refers to nothing else.
- **Nothing needs §6's "seal"**: the code is read-only and executable from the program's first instruction.

**Core 0 loads the file** from one handle, opened at the start as the user the program runs as, with
`FS_O_READ | FS_O_EXEC` (permissions.md §4). Core 1 clears the data and the stack first (§12.9) and waits; core 0 then
clears the code region, which core 1 can't write any more, not even privileged, puts the rest of the file
straight where it goes, for up to 20 ms per pass of its loop, as the file commands work, a block of the file
at a time (a read across two blocks takes three card commands instead of one), with the
arguments, and tells core 1 to go on. Core 1 is the task's from the start, so nothing else can take it or
its memory meanwhile, and a stop works as at any other time.

### 12.2 A call, step by step

What the program gives is hostile. What the runner passes on is checked again on core 0, so that a
mistake in one of the two isn't enough. The program doesn't run while its call is served, and it has no
way to a DMA channel, so what was checked stays as it was.

| Where | What is checked |
|---|---|
| Runner (core 1, privileged) | the frame is in the program's data (`box_frame()`); the number is known; every span is in the program's memory, readable or writable as needed (`box_may()`), of no length too, before it is touched; a path comes with its length, at most 255. Then it **copies** into the mailbox |
| Core 0 | copies the request's words first and uses only the copy; number, length (at most 4 KB), flags (unknown bits are refused), `whence`, offset; a handle is an index into its own table, in range, open and of the right kind; the path as any path of a script's |

- **No pointer crosses.** The mailbox has numbers and bytes. Its answer has a length, which the runner
  checks against what the program asked for before it copies.
- **A request is published by one word written last.** Core 0 serves none once the task is cut or done,
  and drops the answer to one it was working on. One that takes several passes (standard input, a pipe)
  is cancelled then.
- **The registers a call returns with** are the runner's copy, put back after the answer: a program could
  have an answer written over them on its stack.
- **Nothing leaks in an answer.** The structures a program gets are types of their own with fixed layouts,
  zeroed before they are filled.
- **Errors** are the usual C numbers, from one table that covers every `fs_err_t`. An unknown call number
  gives `ENOSYS`.
- **No call moves much.** A `read` or `write` moves at most 4 KB and says how much it did: core 0 cuts a
  read, the runner a write, before it copies. A few calls can take longer in the layer, as they do for
  the shell: the end of a directory that once held very many names, removing or emptying a large file
  on a full card.
- **To measure** on the board (§9): the inode that is looked at for each read and write, and the mode set
  after each create, since a new file is made private and then widened.

### 12.3 Files

- **The table is core 0's own:** 6 files and 2 directories for a program, beside handles 0 to 2. The layer
  has 16 files for the whole system, 12 of them for ordinary users (permissions.md §11), so 6 are left to
  the others. The compiler needs 10 (§5): that is decided in phase 4, with the layer's 16.
- **Positions are kept by core 0**, not by the layer. `lseek` only changes a number. The layer's seek
  past the end writes zeros to the card for the whole gap in one call, which for gigabytes would hold
  up the board, SSH included. So the table never seeks past the size. A write behind a gap keeps its
  request pending while core 0 writes zeros, 4 KB per pass, then its own bytes, and is answered once. A
  gap over 1 MB gives `EFBIG`, so that a mistake can't fill the card.
- **What `fs.h` doesn't do as C expects**, settled here:

| Call | How |
|---|---|
| `open` to append | the position is the size at each write |
| `open` with a mode | made with `FS_O_EXCL` first; only if this call made the file, `fs_set_mode()` with the mode under 022 |
| `open` to empty a file that must exist | a check, then create and empty: the layer refuses emptying without creating |
| `rename` | with `FS_RENAME_REPLACE`. A directory that a shell or a script works in, or one above it, answers `EBUSY` (`rm_cwd_used()`), for `rmdir` too: without saying whose it is |
| `unlink`, `rmdir` | the first refuses a directory, the second anything else: the layer's remove takes both |
| `readdir` | up to 32 names and kinds per request, since a request costs a pass of core 0's loop |
| `fstat` | new in the layer, by the open file; asking by the path is wrong after a rename |
| `access` | `fs_stat()` and the rule of `fs_access_ok()` for the starter |
| a relative path | against the directory the program was started in; there is no `chdir` |

- **An open file is locked, unlike on Linux.** One open to write can't be opened by anyone else, even to
  read, nor renamed; one that is open can't be removed or replaced, but for a reader root or the owner takes it from.
  These give `EBUSY`, and a reader that lost its file `ESTALE`. A card pulled out gives `EIO`.
  A file or directory a program has open holds the card, as a script's does: `sd unmount` and `sd format`
  refuse until it is closed.
- **When the program ends, however it ends**, its entry has returned or it was cut off, so nothing of
  it runs. Core 0 closes the program's own handles, one per pass of its loop (`fs_close_owner()` can't:
  every credential is core 0's), and then calls `core1_end()`, which frees the
  memory. The main loop drives this, not the shell's job, which may be gone with its session. What was
  written stays, as after a killed program elsewhere: nothing is removed or rolled back. A write core 0
  had begun is finished or fails as a whole request of at most 4 KB, so no lock of the file system is
  left; only one behind a gap can end half way, with some of the gap's zeros and none of its bytes; the program's files stay locked for others only until these closes. An error at a close is
  printed. No other core 1 task starts before that is done.

- **Looking and changing in one request.** Between two requests of a program another user's command may run, between two
  steps of a request never. So what `tar` looks at before it changes it has calls of its own (`openfiles_abi.h`):

| Call | What it does in one pass |
|---|---|
| `open` with `SOS_O_UNFINISHED` | makes a file that SOS removes when the program ends, in any way, unless a rename or `KEEP` came first. SOS keeps its inode, generation and card, and looks at them again in the pass that removes it: another's file under that name stays |
| `SOS_CALL_KEEP` | this file is done, or goes now |
| `SOS_CALL_RENAME_AS` | a rename that replaces nothing, or only of an unfinished file of this program's. With `SOS_RENAME_PERM` the file first takes the mode of one in the directory it goes to, and for root's program its owner and group (`fs_take_mode()`): so a file that root saves stays its owner's |
| `SOS_CALL_SETATTR_IF` | a date and a mode, if the name still leads to the file that a `stat` gave. `SOS_ATTR_NARROW`: the mode only loses bits |
| `SOS_CALL_MKDIR_STAT` | makes a directory and says which one |
| `SOS_CALL_UNLINK_IF` | removes a file, if the name still leads to the one that a `stat` or `fstat` gave, and with size and date (`sos_file_same_t`) only as that one was then. For a command that deletes what it has read, as `gunzip` does |
| `SOS_CALL_TAKE_PERM` | an unfinished file takes mode and, for root's program, owner of a file that the program has open, by the rule `gunzip` has (`fs_take_perm()`), or with `SOS_PERM_SAME` its whole mode, for a copy that is to replace it. Not by a name: with `SOS_RENAME_PERM` somebody could put a file of their own there and would get root's output |

  A path in a call may have 511 bytes, as on the card; the C library's `PATH_MAX` stays 256. `SOS_CALL_PROGRESS` shows a
  progress line as `tar`'s is (`shell/progline.h`), through the same filter as everything a program prints.

### 12.4 Starting and stopping

- **Who:** `/sys/bin/native` is made `root:root` 0700, with the record of a later `chmod` that groups.md §5
  describes. Nobody but root passes it until root gives it to a group; what root installed needs none (§8). The program runs as
  its starter, root included (question 1). Core 0 keeps a pointer to that user's credential, no copy: `user del`
  makes it "nobody"'s, for a program that still runs too.
- **From cron, not from the boot script:** an entry's program runs as the entry's user, and is skipped while core 1 is
  taken ([program-net.md](program-net.md) §6). The boot script is Lua's and can't start one.
- **Memory:** what the file's header asks for in PSRAM (the heap, `-heap-size=<bytes>` of the compiler; its code,
  data and stack are added), with a heap of 1 MB if it doesn't say, or what `-m` gives, 16 KB to 8 MB, as for a script and with
  the same reserve for the rest of the system. A program can't take more while it runs.
- **On a Pico 2 W**, and in any image without the option, there is no such command: the shell says
  "unknown command", and the help has no line for it.
- **Arguments** are put on the program's stack: at most 256 words (a pattern's names count) and 4 KB. Its environment is `USER` (the
  user it runs as), `HOME` if that user has one, `PWD`, and `TZ`, the board's time zone as
  a POSIX rule (`PST8PDT,M3.2.0,M11.1.0`), if one is set: `localtime()` goes by it. `USER` is "root" exactly when the program has
  root's rights, and `HOME` is then root's.
- **Ctrl-C and `core1 stop`** (with a full screen Ctrl-C is a key first, §13.5): there are no signals, so a program can't clean up, and a half-written
  file stays. It ends at its next call. Every wait of the runner's looks for the stop itself: for
  input, in a `sleep`, for room in the output ring, for core 0's answer; the stop rule gives one
  unbroken wait up to 60 s, and an idle prompt any time. Before it goes back into the program, the
  runner says it waits no more. One that makes no call is cut off after 1 s. The kind is boxed with a
  patience of 1 s and never says it made progress, so the runner's one way of cutting a task off does
  it, with its check that no lock is held (it is said and logged as any stop, not as a warning); `core1 box`'s direct reset isn't used. The prompt is
  back at once, so for that second another start is refused as "still stopping".
- **A dropped connection** leaves the program running with its shell, as any job (ssh-detach.md).
- **Who may stop and see it:** its starter and root, as for scripts. `user del` stops the user's program,
  as it stops their script. A program started with `&` is a job of its session and ends with it.
- **Without a stop** a program may run for as long as it likes, and the `core1` health check doesn't warn.
- **Its output** goes through a ring, as a script's does, and the program waits while it is full.
- **Its input** is a pipe's bytes, or a line at a time from the person. For a line the shell asks its own
  question, once everything the program has printed is out, so the line is edited as any other; what the
  program put in front of it on that row stays where it is (`shell_ask_here()`), and is drawn again with
  the line; more than 80 characters or colours can't be, and such a question starts a row of its own. A
  program may take a line in parts. Ctrl-D is the end of the input, and one may read on after it. Ctrl-C
  there ends the program. In a line whose output goes into a pipe there is nobody to ask: that is the end
  at once. With `&` it stops with "asks a question", and `fg` asks it; from `cron` it is the end at once. When the shell's own input is over (`ssh -T`), a program that reads on after it was told so is
  stopped. A program can print what looks like a prompt of the board's own, as a script can; what is typed
  at it is shown on the screen, which a password never is.
- **Its free memory** is what `SOS_CALL_HEAP` says, for the library's allocator, which then asks before it goes further (§12.9).
- **How much it uses** (#2152): in the same call the library says where it keeps three words, what malloc() has given out now
  and at most, and how far `sbrk()` went. The core that runs the program checks the address and copies them at each call and at
  the end; core 0 reads only the copies, and cuts them to the program's own memory. How deep the stack went shows in its zeros:
  it is all 0 at the start. A stack over 64 KB isn't searched: there it is the lowest stack pointer at a call. `ps` and `time`
  show it, and nothing is decided by it. A program that keeps no such words is shown with what it was given.
- **Sleeping** is the wait scripts have (`core1_wait_until()`), which needs core 1's tick. The tick is on
  only while the program sleeps: while its own code runs, the pause a flash write asks for is the only
  interrupt.

### 12.5 The other repository

The C library, the startup code, example programs and the build script for the PC, later the compiler
and its patch. It was `sos-native`, private (question 4), made with the first code for it; since 2026-12-25 it is `sdk/` here, with Tetris and `cc` in `apps/`. Our own code
there has SOS's licence. `LICENCES.md` there lists each file taken over: where from, which commit, its
licence. A file whose licence isn't clear or doesn't fit stays out. The list of calls is SOS's: one
header, copied there with its version.

### 12.6 The steps

| | What | Tested |
|---|---|---|
| A (done) | The other repository: a script that builds the pinned compiler on the PC, the smallest startup code, three small programs. Their files are taken apart, and §12.1 corrected by what is found | on the PC |
| PR 1 | The layout function and the fix-up routine. Nothing calls them. A's files as fixtures, with their source and licence, since CI has no such compiler | host tests, each field damaged; a fuzzer for each of the two; the build's check of the routine |
| PR 2 | Core 0's side of the calls: the table of files, the checks, the errors; `fstat` in the layer | host tests over the RAM disk; a fuzzer that sends sequences of hostile requests |
| PR 3 | The runner: loading, the mailbox, `exit` and `write`; `native <file>` and its gate, `core1` and `core1 stop`, `user del`, the refusal in cron; the build option | host tests of the parts; phase 2's 39 programs moved to the shared switch |
| | **First run on a board:** hostile files and calls, then the three programs. Asked for before, as phase 2's was | dev-3 |
| PR 4 | The file calls, arguments, standard input, time; the library cut to the calls | host tests; hostile programs, one per call |
| | **Second run:** a program that reads and writes files; what §9 asks to measure | dev-3 |
| PR 5 (written) | Starting by name, `which`, pipes, `&`; the man page | host tests, a short board run |

Each PR has a review of its own, PRs 1 to 4 with an eye on security. Phase 3 is over when a program that
reads and writes files runs from the shell, every hostile one ends only itself, and the measurements are
in this note.

### 12.7 The first run

2026-12-24, on a Pico Plus 2 W at 218 MHz, with the programs of `sos-native`. The four that behave (output,
arguments, tables of addresses, doubles) gave what they should; `time` showed 0.22 s for the smallest, 0.19 s
of it on core 1 (clearing 2 MB takes about that long by phase 2's figure). None of the hostile ones did more than end itself: reads and
writes outside its memory, a write to its code, code in its data and an endless recursion were stopped by the
processor; `write` from memory it doesn't own was refused; it found nothing of the program before it; Ctrl-C
ended an endless loop and endless output. The `core1` check passed beside a program that computed for 36 s.
Nothing was reset.

### 12.8 Not verified

- What the compiler gets wrong before the loader sees it: constants aligned to more than 8 bytes may not
  be, and a pointer to before the first object of the data becomes one into the code. An alignment over
  4096 and a pointer to the linker's `_end` are refused as damage. A global variable of the program's own
  that is called `end` gets the linker's address too, and is refused: to be fixed in the compiler.
- The compiler had 10 files open at most, counted on the PC (§5); a program gets 6. To be settled with the
  compiler.
- Whether the library copes with files that are locked while open (§12.3): PR 4 shows it.

### 12.9 What is cleared, and when

A program got 2 MB unless its file said otherwise, and most used little of it. Clearing all of it took about 65 ms of every start.

- **Before the start** core 1 clears its data, its stack, and 64 KB behind the data (`native_first_clear()`). Between those and
  the stack lies **the gap** (`box_mem_t.gap`): what others left is still in it.
- **Nobody reaches the gap.** The MPU's table opens the two parts beside it and not the gap itself, so a touch is a crash, as with any wrong
  pointer. A call with an address there gives `EFAULT`. Table and check are made from the same record, by `box_regions()` and `box_may()`.
- **The library asks** (`sbrk()`): with `SOS_HEAP_ASKS` in the call for the heap's place, and with `SOS_CALL_HEAP_TO` before the heap goes
  further. Core 1 clears 64 KB or a multiple, then changes the record, then the table. 2 to 4 ms per 64 KB, in the program's own time.
  *Measured* (2027-01-01, 218 MHz, a debug build (`plus2w`, `-Og`), both ways in one image): a small program with the library inside
  114 -> 48 ms from start to end, with the shared one 124 -> 97; those that say what heap they need 0 to 15 ms less. One that takes all 2 MB waits for it in the run instead: 70 ms in one call,
  or 4 ms at most at a time in small steps. `cc` on 240 KB of source: +0.6 %. Typing beside them got no slower.
- **One that doesn't say so** has all of it cleared in its call for the heap's place, as before: programs with an older library in them
  or beside them, and those with an allocator of their own. The other way round an older SOS answers 0, and the library doesn't ask.
- **What no longer works:** to read behind the heap's end, or behind the variables without any call for the heap's place. That was zeros, and is a crash now.
- **Regions:** code, data, stack, four libraries, and during a start the routine that puts addresses in: all eight.
- During a start the list of functions' addresses (`link_fix()`) has those 64 KB, enough for 8,192 functions. `cc`, the largest program, lists
  fewer than 400 with its libraries.
- **Stacks of a program's own** (coroutines) go on as before: they work inside the stack it was given (`-stack-size`), and not in the heap or the
  variables, as `PSPLIM` is at that stack's lower end and a program can't move it. `own_stack` and `own_stack_low` show both.

**Tests:** `test_native_core1.c` looks at each byte when a table changes; `test_native_run.c` tries every call's number with addresses at
the gap; on QEMU with its MPU `gap_read`, `gap_write_low` and `gap_calls` (sdk/tests/hostile) look for what was left there; and the SDK's
tests run with the gap shut (`sdk/tools/run.py`).

## 13. A full screen for programs

Status (2026-12-25): steps 1 to 3 of §13.7 are written and were tried on a board (§13.7). Without these calls a program reads whole
lines and prints text, so an editor, a pager or a game can't be written for it. Scripts have what those need:
`sos.screen` ([lua.md](../lua.md), "A full screen"). Programs get the same, over the same code on core 0.
The first program to use it is Tetris, whose rules are written and tested in `apps/tetris`.

### 13.1 What is shared

`sos.screen` came first and works, so its core 0 side is taken out of the script host, and native programs become
its second user. A second screen for programs, with Lua moved to it later, would mean two for a while and a
change to one that has no fault. `files/openfiles.c` is the pattern: it serves scripts and programs, and
knows no mailbox, no core 1 and no shell of its own.

| Part | Today | Then |
|---|---|---|
| The rows, their attributes, the queue of keys | `script_screen_view.c`, already without a script in it | shared where it is |
| The view: the terminal's size, waiting for a key, a new size, Ctrl-C, Ctrl-L, closing | `script_host.c`, tied to its mailbox and job | shared, `edit/taskscreen.c`: takes a request, gives an answer or "not yet" |
| The mailbox, whose job it is, what runs once the screen has closed | `script_host.c` | stays with each: `script_host.c`, `run_host.c` |
| What the programmer sees | `lua_screen.c`: rows, attributes and keys by name | stays Lua's. C has `screen.h` in `sdk/libc` |

What the shared view asks of its kind is a small table: is the task still there, serve its other requests,
take its printed text (dropped and counted while the screen is open), the request that waits, its
answer, and the job to go on with. MicroPython has no screen yet and can use the same table. Four rules for it:

- **"Serve its other requests" only serves.** It never ends or frees the task: for a program that is `serve()`
  under `poll_task()`'s conditions (loaded, no stop asked), not `poll_task()`, which frees the task
  after a `core1 stop` whose output nobody takes. For a script it is `script_host_poll(false)`, as today.
- **"Is it still there"** compares the run's number too, not only that there is a task. Freeing a task without
  its shell (`finish_unseen()`) makes the view forget it, or the next program would find the screen taken.
- **A request for the screen waits** as a read of the person's line does, and doesn't fall through to the
  file calls. Without an open view, draw, key and close are answered at once: no step of the job would do it.
- **A view that is closing answers nothing.** After Ctrl-\ it stays until the shell's next pass.

**Errors** are numbers in the shared view. `script_host.c` turns them into the sentences scripts get now.

**One owner.** Core 1 runs one task, a script or a program, so there is one screen at most. One closing on a
shell after `core1 stop` belongs to that shell until its next step, as today; the next task may open its own.

### 13.2 The calls

| Number | Call | Words | Answer |
|---|---|---|---|
| 37 | `SCREEN_OPEN` | to, bytes | 0, and the size: `uint16_t` rows, columns |
| 38 | `SCREEN_DRAW` | from, bytes (at most 4 KB) | 0 |
| 39 | `SCREEN_KEY` | to, bytes, how many ms at most: 0 none, 2^32 - 1 no limit | how many keys, 0 when the time is over; the size, then a `uint32_t` a key |
| 40 | `SCREEN_CLOSE` | | 0, also when none is open |

- **The order of the checks:** the span first (`EFAULT`), then its length (`EINVAL`).
- **A draw** is what scripts send too (`edit/taskscreen_abi.h`): a header with the cursor and "the frame is complete",
  then rows, each with its number, its length and its text. In the text a zero byte and two more switch
  the attributes. More than 4 KB goes in several draws, the last one with that flag. A draw longer than 4 KB is
  refused, not cut: half a row would be no draw. After `EINVAL` or `ENOMEM` the rows before the bad one are
  applied, and the frame isn't shown. Unknown flags in the header are refused before any row is applied, as `open` does with its own,
  so that a program can find out what it runs on.
- **An answer to `SCREEN_KEY`** has as many keys as there is room for, 64 at most. The others stay queued; today's
  code always takes up to 64.
- **It becomes a promise.** Today both ends are in one image and the format may change. The constants
  move to a header of their own without other SOS headers, as `openfiles_abi.h` is, and from the first
  release with these calls the format only grows. Attribute bits 12 to 15 are free, and colours 9 to 15: they are ignored,
  so a program that uses a later one is still readable on older firmware.
- **Key codes need numbers of their own.** Scripts are sent the values of `shell/keys.h`, an enumeration
  that numbers itself, where a key added in the middle moves the rest. Core 1's Lua code comes from the
  same image, so that is right for Lua and wrong for programs. The new header gives each key a fixed number, core 0
  translates with one table for both kinds, and a key the table doesn't have isn't sent. A program
  skips codes it doesn't know. So that no new key is lost without a word, for Lua too, a host test goes through the
  whole enumeration, which gets an end marker: each key is in the table, or in the short list of those the
  shell's full-screen host takes itself. Lua's names change to the new numbers in step 2, not in step 1.
- **A new size** is a key too. The size comes with every answer to `SCREEN_KEY`, so no other call is needed.
- **There is no "key released".** A terminal doesn't send it; a key held down repeats as the terminal repeats it.
- **For a game's tick,** the program asks for a key with the time to its next step as the limit.

**When there is no screen:**

| | |
|---|---|
| Output is a pipe or a file; a line of a shell script; started with `&` | `SCREEN_OPEN` gives `ENOTTY` (25, new) |
| A second open; reading file 0 without a pipe while the screen is open, as its question would be under it | `EBUSY` |
| No memory for it, or for a row | `ENOMEM`; for a row the screen stays open, and the rows before it are applied |
| A draw or a key without an open screen; a draw cut short or over 4 KB; room for no key, or not for the size | `EINVAL` |
| A shell that is detached | the calls go on: rows are kept, no key comes, and attaching draws the whole screen (ssh-detach.md §6) |

**With a pipe on its input** the last program of a line may open the screen, as a pager does. The screen's host is then
the shell's job, and in each of its steps it steps the commands before this one (`shell_line_feed()`). The program reads file 0 while
the screen is open, and waits for the pipe, keys and connections together with `SOS_CALL_POLL` (`SOS_POLL_INPUT`). It may also
leave the pipe full and wait for a key alone: the writer then waits for room.

| What ends | What follows |
|---|---|
| A command before it | The program reads the end, or `EIO` if that one's output was cut: it was stopped or crashed. An exit status other than 0 alone cuts nothing, unless the program said so first (`SOS_CALL_OUTPUT_CUT`). The screen stays |
| The program, by itself | The commands before it are stopped without a word; a `tee` file between them still gets everything |
| The program, by `kill` or a crash | The commands before it are stopped without a word, and a `tee` file between them says that it is incomplete ([binary-pipes.md](binary-pipes.md) §6) |
| Ctrl-\, or the session | The whole line |

What the other commands say while the screen is open is held, 1 KB of it, and shown once the screen has gone.

### 13.3 Safety

- **Checks and copies** are §12.2's. The runner checks the whole span against the program's memory and its length
  against 4 KB, copies it into the mailbox, and only then asks core 0. The program can't reach the mailbox and
  doesn't run meanwhile. Core 0 checks number, length and every row again. Lengths are compared with what
  is left, never added or multiplied first.
- **The shared code doesn't rely on that.** A script's payload lies where the script can write, also once scripts
  are unprivileged ([#1741](https://github.com/j3m7/sos/pull/1741): their requests stay a mailbox), and at any
  moment, also while core 0 serves the request. So the view reads each length and offset once into a variable of
  its own, checks that and uses only that; it copies a row's text before it looks at it. What it keeps between
  requests (the size, the time limit of a key wait, the keys not taken yet) is in core 0's memory and is never read
  back from a payload.
- **No escape sequence of a program's reaches the terminal.** Text is laid out in `edit`'s cells: a control character,
  an escape, a character that hides or reorders others, or a broken one shows as `?`. Core 0 writes
  the switches for the attributes itself. A row is cut at the right edge.
- **A program can draw what looks like a prompt of the board's own**, over the whole terminal. A script can
  today. Ctrl-\ always leaves it, and no key typed there reaches anything but the program.
- **Memory on core 0:** a row keeps at most 15 bytes a column. A program can make 80 x 24 hold about 29 KB for as
  long as it runs, and a terminal of 200 x 400 all that the heap has above its reserve, which is never touched.
  It is so for scripts today.

### 13.4 The terminal is given back

The terminal's state is core 0's, in the shell's full-screen host. The program is never needed to restore it.

| The end | What happens |
|---|---|
| `SCREEN_CLOSE` | the shell's screen comes back; the program goes on |
| `exit` with the screen open, a fault, a bad call | the view sees that core 1 is done and closes; then the job says how it ended, on the shell's screen |
| Ctrl-\ | the view takes the key itself: it closes, `^\`, and the program is stopped as by Ctrl-C without a screen |
| Ctrl-C | the program's key, which it answers (§13.5). Not taken for 5 s: as Ctrl-\, with `^C` |
| `core1 stop`, `user del` | the wait for a key ends at once, as any wait of the runner's; the view closes at its next step |
| A program without calls, cut off after 1 s | the same: nothing is asked of core 1 |
| A dropped connection | detached and drawn again (above); if its shell ends, the program is stopped |

**Its last words.** What is printed while the screen is open can't be shown there. A script's error comes another way,
but a C program's are such prints: `perror()` and `exit(1)`, a failed `assert`. So core 0 keeps the last 256 bytes of
what it drops, and shows them once the screen is gone, if the program ended with a failure while it was open: a
status other than 0, a fault, a bad call or a cut-off, not the person's Ctrl-C or Ctrl-\. They start on a line of
their own and at a whole character, and go out as its normal output does, through the same filter. That needs no help
from the program and covers `abort()` and libraries. Otherwise the number of bytes dropped is said, as for scripts. Dropped text never goes into the note of what stands in front of a
question (`note_tail()`), so that stays true after a close.

**The stop rule** (§12.4) needs nothing new. A key wait is the runner's wait for core 0's answer: it looks
for the stop, it is one unbroken wait however long, and core 0 drops the answer to a request that a
stop has overtaken. Core 0 keeps the time limit, as for scripts.

### 13.5 Ctrl-C is the program's key

*Decided by the user on 2026-12-31.* In an editor Ctrl-C copies, in a pager it stops a search, and both are to become
programs. So a program with a screen gets it as the key 0x03 and answers it; `mail`, `irc` and Tetris end. A
script doesn't: there it ends the script, as before.

- **A program that hangs doesn't hold the terminal.** If it hasn't asked for its keys 5 s after a Ctrl-C, that ends it.
  The time core 0 works on its calls doesn't count: whoever copies while a slow card saves must not lose the
  text. A wait that it chose itself, for a connection without its keys, does count.
- **One that takes its keys and ignores Ctrl-C** is ended by Ctrl-\, as on Linux, at once and whatever it does. The
  program never sees that key. `kill` from another session does the same.
- **`ssh` to another machine** isn't such a program. There both keys go to the other side, and `~.` leaves.
- **SOS drops nothing that was typed before a Ctrl-C,** since it may be a key like the others.
- **Keys wait for the program.** SOS keeps about 250; the rest of a paste stays in the session, and then with the sender,
  until the program takes some. One that takes fewer than 128 in 5 s, without the time core 0 works for it, holds nothing back any more,
  so that a Ctrl-C behind a paste is found. At a program that hangs, the 5 s of that Ctrl-C begin only then: up to 10 s in all.
  What has no room then is dropped, and a Ctrl-C takes the last one's place.
- **Ctrl-\ overtakes the keys that wait,** as Ctrl-C does for a script: in the 256 bytes of type-ahead, and over SSH also in
  the 1 KB behind them. On the console one further back waits until the program has got that far, or falls behind as above.
- **When a program ends in the middle of a paste,** the rest is typed nowhere: not at the prompt, nor for what runs next. It is
  dropped until nothing has come for 300 ms or somebody types, a key by itself, and the shell says how much it was. A line that may have lost its beginning so isn't run. That is a paste: 32 keys with less than 100 ms
  between them, or 16 that the program hasn't taken. Fewer go with the program, without a word, as before.
- **The rest of the typed line doesn't run** (`tetris; rm x`) when Ctrl-\ or the 5 s end a program, or when it ends itself
  with 130, as one does that answers Ctrl-C by it.
- **A program built before this** ignores the key, so its own way to quit or Ctrl-\ ends it.

### 13.6 What it costs

- **Without a screen in use:** no memory but two or three words. The code is there already for
  scripts; what programs add is measured in step 2. If scripts are left out of a build, programs bring it in.
- **In use:** about 7 KB of the board's memory on a terminal of 80 columns, plus the rows' text; nothing in the program but what it
  builds its draws in, up to 4 KB.
- **Time:** a frame is one draw and one wait for a key, so two passes of core 0's loop. Nobody has measured that for
  a program. Joining the two calls would save one pass; it is not done before the figures ask for it.
- **A program that draws without a pause** keeps core 0 as busy as one that writes without a pause. Each
  request is at most 4 KB, one for the screen is served per pass, and rows go out only as the connection takes them, so
  frames in between are skipped.

### 13.7 The steps

| | What | Tested |
|---|---|---|
| Before | Tetris's rules in `apps/tetris`, no firmware (done): the same games from the PC's compiler and from ours | on the PC, in the emulator |
| 1 | The view leaves `script_host.c`, no change in behaviour. Two commits: the table put in where the code is, then the move alone. Between steps 2 and 3 of the scripts' own box (script-box.md §10) | the host tests of the screen; a short board run with an app that has one |
| 2 | The header, the key table, the four calls; `man native`, §5's table | host tests: every refusal of §13.2, each end of §13.4; the script bridge's fuzzer drives the shared view, no new target |
| 3 | `screen.h` in `sdk/libc`, Tetris in `apps/tetris`; the emulator gets the four calls | the emulator with keys from a file; hostile programs: spans outside its memory, broken draws, escapes in the text, no pause, no calls with the screen open |
| | **A board run**, with the user's yes as for any with hostile programs: those, then Tetris from the PC's compiler and from `cc` on the board | dev-3 |

What Tetris is to show, since that is what it is for: how long a frame takes from draw to answer, how late
a key is, whether a piece falls on time while the board is busy, and what is awkward to write.

On a board (Pico Plus 2 W, over SSH, 2026-12-25, one short run each):

| | |
|---|---|
| Tetris, one frame from draw to answer | 4.4 ms on average, 5.6 ms at most |
| A piece that falls by time | 1.8 ms late on average, 2.0 ms at most |
| Key to picture, network included | 20 to 23 ms median, 119 ms at most |
| A key in another session's shell, the board idle | 12 ms median, 52 ms at most |
| The same while a program draws without a pause (about 100 whole screens a second) | 26 ms median, 175 ms at most |
| Ctrl-C to the prompt, from a loop without a call | 17 to 22 ms; core 1 is free about a second later, and until then says "try again in a second" |

Every wrong call got its error, a fault and a failed `exit` gave the terminal back with the last words, and so did
Ctrl-C, `core1 stop` and Ctrl-C after a dropped connection. The program built by `cc` on the board was as fast.

### 13.8 Not verified

- That one pass per call is fast enough at the highest levels, where a row takes 7 ms: several rows
  would then fall between two frames, which is right for the game if it looks right.
- That the view needs nothing else of the script host than the table in §13.1 names: read, not tried.
- What a full-screen program does under `ssh -T` or on the locked console: to be as with a script's.
