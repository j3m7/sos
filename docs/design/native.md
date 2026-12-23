# Native programs on core 1, up to a C compiler that compiles itself: design note

Status (2026-12-22): **a draft for discussion; nothing is built, nothing was run on a board.** It
pins down the work between today's firmware and the user's goal: compiled programs as a kind of
core 1 task, and in the end a C compiler on the board that compiles itself. It builds on
[lua-arena.md](lua-arena.md) (its §13 lists what the two share) and takes the place
[groups.md](groups.md) §5 kept for a `native` runtime. §10 has the questions for the user; §11
says what is not verified.

## 1. The goal, and what is not in it

- **The end state:** on a Pico Plus 2 W with a card, `cc -o hello hello.c` and then `hello`, with
  the compiler itself built by the compiler, on the board, to the same bytes twice.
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

lua-arena.md's step 2 (float conversions, the statics core 1 writes) is Lua's alone: a native
program brings its own C library and writes none of SOS's statics. So B can follow A's parts
without waiting for it, if that is ever wanted.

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

What its documentation says of size and time, under YasOS on a board with PSRAM:

| | |
|---|---|
| The compiler without its optimizer | 0.91 MB built by the PC's cross at `-O2`; 1.27 MB built by itself |
| The full compiler | 1.85 MB and 2.49 MB, likewise |
| Building itself on the board | about 1 minute at `-O0`, about 15 at `-O2` |
| The largest single block while linking itself | 1.24 MB (`-O2`) to 1.40 MB (`-O0`) |

- **The compiler without its optimizer** is the one to start with: half the size, and its `-O0`
  code is the same.
- **Total memory is the open figure.** The code, the data and the peak heap must fit one arena of
  a pool a little under 8 MB. It is measured on the PC first (§9, phase 0).
- **It is one program**: preprocessor, compiler, assembler and linker in one process. So it needs
  no way for a program to start another.
- **It moves fast** and has one main author. SOS pins a commit, as for its other dependencies.
- **It is a program on the card, not in the firmware**: updated without flashing, and boxed like
  any other program.

## 4. The box

A native program is not trusted. groups.md §5 sets the bar: a member of `native` must not be
able to get out of it any more than another user could. YasOS runs its programs on this chip with
the same mechanism (unprivileged, the default map for the kernel only), which is some evidence
that it works.

- **Unprivileged, on the process stack.** The runner stays privileged on the main stack. It
  drops the privilege as it enters the program; only an exception gets it back.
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
  last user left: mail, another user's file), and every register, the floating point ones
  included, before it enters the program and when a system call returns. What clearing several MB
  of PSRAM costs is to be measured.
- **Interrupts go on.** Unprivileged code can't mask them, so the pause a flash write asks of core
  1 still works, whatever the program does.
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
hands over to the runner in thread mode, on the main stack, which checks the arguments, passes a
request to core 0 through a mailbox and waits for the answer, as Lua's `sos.*` calls do. It isn't
done inside the handler, because a wait there would hold off other exceptions.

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
| The program | `exit`; its arguments are on its stack at the start | runner |
| Memory | none: the arena is the program's from the start, and the library's `malloc` lives in it | |
| Files | `open`, `close`, `read`, `write`, `lseek`, `fstat`, `stat`, `unlink`, `rename`, `mkdir` | core 0 |
| Directories | `opendir`, `readdir`, `closedir` | core 0 |
| Terminal | handles 0, 1 and 2: standard input (a pipe, or a line from the person), output, errors; `isatty` | core 0 |
| Time | `time`, `clock` (microseconds since boot), `sleep` | runner; `time` core 0 |
| Paths | `getcwd` | runner, told at the start |

- **Open files are new.** Lua's calls name a path each time; a compiler reads, seeks and patches.
  Core 0 keeps a table of the program's open files. Its size is a limit to set from what TinyCC
  opens at once; the card pulled out makes each handle stale, as elsewhere.
- **A request costs a pass of core 0's loop**, so small reads and writes are what makes a program
  slow. The library buffers in blocks of 4 KB. What a call costs is measured before anything is
  tuned.
- **The numbers and structures are a promise**: programs on the card outlive a firmware update.
  Numbers are never reused, structures carry their size, and an unknown call returns an error.
- **Not offered:** starting a program, running a shell line (the user decided the same for Lua,
  #415), network, GPIO, permissions and owners, signals. Each can be added later by its own
  decision.

## 6. The program file

The arena is wherever the pool has room, and an MPU doesn't translate addresses. So a program has
to run at any address.

| | For | Against |
|---|---|---|
| **ELF, position independent, linked statically** | standard tools make and read it; the loader copies two segments and nothing more | the compiler's ELF output has to be made to fit; a little larger |
| YAFF, the fork's own format | what its author uses, tested on this chip | the loader resolves relocations, symbols and libraries (YasOS's is some thousands of lines); the format is at version 6 and moving |
| A format of our own | smallest | one more tool, on the PC and on the board |

**Recommended: ELF**, and the program relocates itself:

- The loader reads the header and the program headers, checks sizes against the arena, copies
  code and data, and sets the regions. It reads no relocation and no symbol.
- The program's own startup code, already inside the box, adds the load address to the words
  listed in its relocation table, then clears its `.bss` and calls `main`. A damaged or hostile
  table can only hurt the program itself.
- **Tried on the PC** with SOS's toolchain (GCC 16.2, GNU ld, a 10-line program with a table of
  strings and a function pointer): `-fPIE` and `-pie` give two loadable segments, code and data,
  with `R_ARM_RELATIVE` as the only kind of relocation, all of it in the data. The code needs none,
  so it can be read-only from the start.
- **The two segments keep their distance** (code finds its data relative to itself), so the image
  is one piece: code, then data, `.bss`, heap, and the stack at the end. Segment ends lie on
  32-byte boundaries, for the MPU.
- **To be shown:** that the fork's ELF output with `-pie` does the same. Its source has the
  pieces (`ET_DYN`, `R_ARM_RELATIVE`), but YasOS uses YAFF, so this path is less used. If it
  doesn't hold up, a small converter from YAFF run after the link is the way back.
- **Stack and heap sizes:** a note in the file may ask for an arena size; without one the default
  is 2 MB, as for a script, and an option on the command line gives another.
- **Checked at load:** ELF for ARM, the entry inside the code, sizes without overflow, nothing
  asking to be both writable and executable, and a mark with the version of §5's calls.

## 7. The C library

| | For | Against |
|---|---|---|
| **[yasos_libc](https://github.com/matgla/yasos_libc)** (from neatlibc, with parts of musl) | made for this compiler and compiled by it; its system calls are one thin file | young; larger than we need; its licences (ISC and MIT) to be checked file by file |
| newlib, from the toolchain | already here | its library isn't position independent (its objects hold about 90,000 absolute addresses), and the compiler can't be expected to build it |
| One of our own | exactly the calls of §5 | weeks of work, and every bug ours |

**Recommended: yasos_libc**, cut down to what §5 can serve, with its system calls replaced. It
has to be compiled by the compiler on the board too: "compiles itself" means little if the library
needs a PC. The library, its headers and the startup code live on the card, under `/var` like
other installed files; where exactly is settled with the layout (fs-layout.md).

## 8. Starting a program

- **The gate:** `/sys/bin/native`, made `root:root` 0700, so only root may start programs until
  root gives it to a group. groups.md §5 is built for it.
- **By name:** run-by-name.md looks at a file's first bytes. A file that starts with ELF's four is
  a native program, found in the same places and needing the same `x` bit. The long form is
  `native [-m <size>] <file> [<arg>...]`.
- **Like a script otherwise:** Ctrl-C, `&`, pipes, `>`, `time`, and `native ps` and `native stop`,
  or one command for whatever core 1 runs (question 5). A program's exit status other than 0 fails
  the command.
- **The compiler** is then nothing special: `cc` is a program in `/var/bin`. Building something of
  several files is an `sh` script of `cc` lines.
- **Not at first:** cron and start at boot.

**On a secured board** the firmware is signed and programs on the card are not. That is the point
of the box: the signature covers the code that enforces it. Whether a secured board allows native
programs at all is question 2.

## 9. Phases

Each ends with something that can be judged, and a reason to stop.

0. **On the PC, no firmware.** Build the fork's cross compiler. Compile a few programs and the
   compiler itself. Measure the total memory of a self-compile as 32-bit code, file by file and at
   the link; list the system calls it makes and the most files open at once; try §6's ELF output.
   *Stop if* the compiler, with its largest file or its own link, can't fit an arena of about 6 MB.
1. **lua-arena.md's steps 1, 3 and 4** (step 2 with them, for Lua).
2. **The box** (§4), in test builds, with small hand-made programs and only `exit` and `write`.
   Programs that try to get out, one per way: read core 0's memory, the flash, a peripheral, the
   MPU; drive a pin through the coprocessor; run their data; overflow the stack; point the stack
   at core 0; loop for ever; pass bad pointers.
   *Stop if* any of them does anything but end itself.
3. **System calls, the loader, the library, the shell** (§5 to §8). Programs built on the PC.
   *Measured:* a system call's cost, a program's start, core 0's slowdown beside one.
4. **The compiler built on the PC runs on the board** and compiles small programs.
   *Stop if* a small program takes minutes, or SSH is unusable beside it.
5. **It compiles its library, then itself**; the result does it again, and the two are identical.

The checks of pointers, ELF headers and handles are pure functions, tested and fuzzed on the
host like the rest of SOS.

## 10. Questions for the user

1. **Who does a program run as?** *Recommended:* as scripts do: a user's as the user, root's as
   "nobody". Root then compiles in a directory "nobody" may write, or as a user.
2. **Does a secured board run native programs?** *Recommended:* yes, behind the gate, root only by
   default, once phase 2 has passed.
3. **The compiler:** the TinyCC fork, pinned, without its optimizer at first? *Recommended:* yes.
4. **Where do the compiler, its library and the example programs live?** *Recommended:* a repo of
   their own, so SOS's holds the firmware and the call numbers. Where it is public, the LGPL
   source of the compiler is there with it.
5. **One command for core 1's task?** `lua ps`, `lua stop` and now `native ps`, `native stop`.
   *Recommended:* `native ps` and `native stop` first, joined later if it bothers anyone.
6. **Is phase 0 wanted now?** It is PC work that changes nothing in SOS and answers the question
   that could end the project.

## 11. Not verified

- **The compiler's figures and claims** are its documentation's. Nothing of it was built or run.
- **Speed here.** YasOS places code, caches and clocks differently, and its times may not carry
  over. #700's estimate for a different compiler, interpreted, was 6 to 45 minutes.
- **The MPU, privilege and coprocessor rules** are from Arm's and Raspberry Pi's documents.
- **Atomics.** Exclusive accesses don't work across the cores in PSRAM; a single program on one
  core shouldn't need them to, but what the compiler and the library emit was not looked at.
- **The double coprocessor:** whether anything privileged on core 1 uses it.
- **Licences** of the library's files, one by one.
