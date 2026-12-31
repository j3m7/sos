# Sharing a program's own code

Status (2026-12-31): **a plan on paper, nothing built.** The order is the user's (2026-12-30): first optimisations of the compiler, then this, then the shared C library
([shared-library-trial.md](shared-library-trial.md)). §9 has what is still to be decided. Pico Plus 2 W only.

A program that is started twice keeps its code in memory once. The figures are from `sdk/tools/shared-sums.py`, with the compiler at 01a27323 (j3m7/tinycc) and
musl as on main. **Counted** means read from the programs' object files. **Worked out** means what those counts would cost with r9: nobody has built that yet.

## 1. In short

- **It can be done before any shared library, and nothing of it is thrown away later,** if the files are FDPIC from the start: one module, without names, without a table of jumps.
- **It costs next to nothing.** With r9 a program that is one module gets *smaller*, by 1 to 4 %, because its variables are cheaper to reach.
- **It saves from the second copy on:** 289 KB for `mail`, 119 for `irc`, 52 for Tetris, 338 for `cc`.
- **But a copy is more than its code.** `mail` takes 1,435 KB, most of it heap and variables, so a second one gets only a fifth smaller. `irc` and Tetris are halved.
- **Five steps,** each with a point where we'd stop. The first, addresses by r9, is a step of #2126 anyway.

## 2. What it saves

Bytes for two copies. Each program's own variables, heap and stack are left out, as they are the same in all columns.

| Started twice | Today | Code shared, plain function pointers | **Code shared, FDPIC** | C library shared too |
|---|---|---|---|---|
| `mail` | 607,664 | 309,014 | **312,088** | 400,507 |
| `irc` | 258,104 | 135,432 | **136,318** | 209,310 |
| Tetris | 126,190 | 73,133 | **73,427** | 147,911 |
| `cc` | 682,524 | 335,654 | **336,388** | 399,581 |

What that is of a whole copy, with its variables, its heap as built today and its stack (`cc`: the 2 MB of its Makefile):

| | One copy today | The second saves | |
|---|---|---|---|
| `mail` | 1,435 KB | 289 KB | 20 % |
| `irc` | 234 KB | 119 KB | 51 % |
| Tetris | 115 KB | 52 KB | 45 % |
| `cc` | 2,724 KB | 338 KB | 12 % |

A program that doesn't say what heap it needs gets 2 MB for everything, code included. Its second copy takes 2 MB all the same and only has more heap.

**The worth depends on use:** whether two people, or one in two sessions, run the same program. Nobody has counted that.

## 3. With or without FDPIC

Two ways to share only a program's own code:

| | r9 set once, plain function pointers | **FDPIC, one module** |
|---|---|---|
| Function pointers | an address in the code | a pair of words, made by the linker |
| Two copies of `mail` | 309,014 | 312,088: 1 % more |
| Speed | no cost | three loads more for each call through a pointer. In "sort", which does it 45,501 times, 3.3 % more instructions; in the other seven programs nothing |
| The file | needs a mark of our own: ELF as such says that code and data keep their distance | OS/ABI 65, a standard |
| GCC and GNU ld as a check | GCC yes (`-msingle-pic-base`), the file no | both |
| When the shared library comes | pointers, their relocations, tests and every file on the cards are made again | stays |

**Recommended: FDPIC from the start.** The 1 % is what the simpler way would save, and it would be thrown away.

**Left out until the library comes,** because one module needs none of it: names and their search, `DT_NEEDED`, the table of jumps (PLT), a second region for a library, the list of offered names.
What is needed: OS/ABI 65, `DT_PLTGOT`, relocations 23 (`R_ARM_RELATIVE`) and 164 (`R_ARM_FUNCDESC_VALUE`). So the routine in the box stays about as simple as it is.

## 4. The compiler: to be settled before other work

These bind the steps "addresses of globals" and "local variables in registers" of #2126.

**1. r9 holds the start of the module's table (`DT_PLTGOT`), and nothing else, ever.** Also in static programs, in assembly, and in the runtime's helpers, where it isn't a scratch register even if it is saved: a turn may end anywhere.

**2. The order of the data:** the table, then small variables, then large ones. `movw` reaches 64 KB from r9. `mail` has 351 KB of variables, so not all of them fit, and the compiler has to know which ones do:
- **small** is a variable of at most 1 KB, by its type. It is reached with two instructions;
- **large,** or of unknown size (`extern char buf[];`), takes four, as today. That form is right for a small one as well, so a wrong guess costs time and never correctness;
- if the small ones pass 64 KB, the linker says so and stops. The limit is an option, as RISC-V's `-msmall-data-limit` is.

| Variables up to | `mail` | `irc` | Tetris | `cc` |
|---|---|---|---|---|
| 1 KB: their bytes, and their part of all accesses | 19,482, 54 % | 4,493, 65 % | 1,096, 60 % | 2,838, 96 % |
| 2 KB | 41,919, 61 % | 6,557, 65 % | 2,128, 60 % | 6,191, 96 % |
| 4 KB | **78,645**: too many | 15,361, 75 % | 6,224, 65 % | 6,191, 96 % |

**3. The forms:**

| | Today | With r9 |
|---|---|---|
| Load or store of a small variable | `movw`, `movt`, `add lr, pc`, `ldr`: 14 bytes | `movw lr, #offset`; `ldr rt, [r9, lr]`: 8 |
| Address of a small variable | three, 10 bytes | `movw`; `add rd, r9`: 6 |
| Large variable | the same three | `movw`, `movt`, `add rd, r9`: 10 |
| Constant of the same file, without addresses in it | by pc | by pc, unchanged |
| `extern const` of another file | by pc | from the table, `ldr rd, [r9, #n]`: the compiler can't know on which side it lies |
| A function's address | by pc | a pair in the data: `movw`; `add rd, r9` |

**4. r9 is loaded again only after a call that can leave the module:** through a pointer, or to a function that is declared to be outside. The earlier rule loaded it after every call to
another file, as the compiler doesn't see where that goes. It can be told: C's own headers mark the library's functions, all else is hidden, and ELF has the bit for it (`STV_HIDDEN` on an undefined
name). The linker refuses a hidden name that isn't in the module, so a mistake can't become a wrong program. In one module that leaves the calls through pointers alone.

**5. Registers for local variables, later:** r4, r5, r6 first (16-bit forms reach them), then r10, r11, and r8 last. r7 stays the frame, r9 stays ours. r8 is last because a copy of r9 in it would
make "load again" a 16-bit `mov` and no access to memory; whether that pays is measured then.

**What it brings,** counted in the emulator by how often each address runs. The most it can be, if every variable were near:

| loop | hash | sort | strings | 64-bit | double | parse | zlib |
|---|---|---|---|---|---|---|---|
| 5.6 % | 1.0 % | 1.3 % | 0.8 % | 11.4 % | 0.1 % | 10.8 % | 0.2 % |

"loop" gets nothing at the limit of 1 KB: its variables are arrays of 2 and 8 KB. So the step is worth having for size and for sharing, and as a gain in speed it is small in most programs.

**Recommended: build "addresses of globals" as r9 at once,** not first as a better pc-relative form that is then replaced.

**GNU ld can't check our object files in this form.** The relocations are standard (`R_ARM_THM_MOVW_BREL` and its two relatives, 87 to 89), but GNU ld 2.47 doesn't subtract the base (read in its
source), and GCC's own FDPIC objects use others. So the earlier order "our generator with GNU ld first" falls away. Instead our linker is checked against `readelf` and the emulator's strict loader, and GCC's finished files check our loader. GNU ld
leaves `DT_PLTGOT` out of a file without a table of jumps, which one module never has (shared-library-trial.md §3): GCC's test files need a small linker script that puts it in, or a jump that brings the table along. To be tried first in step 2.

## 5. The loader

**In memory:**

```
shared part:  | header, relocations, code, constants |          one, made by core 0, read and run, a count of its users
copy A:       | table, variables | heap ... | stack | arguments |    its own arena, read and write
copy B:       | table, variables | heap ... | stack | arguments |
```

- **Two bases.** An address in the file belongs to the segment whose range holds it (shared-library-trial.md §4).
- **Every relocation lies in the data,** which is each copy's own. Nothing is written into the shared part once it is loaded.
- **The fix-up routine runs from the firmware's flash,** through a region that covers it and nothing else (32-byte steps, filled up). Today it is copied behind the program's code, which is no longer possible. It has no data and calls nothing, and the build checks that already. Its region goes at the end of the start, on every way out of it.
- **Regions:** two while it runs, as today, and three during the start.
- **The check of a call's addresses** gets the shared part as a range for reading only. A call that makes core 0 write must never reach it.
- **Where it lies:** arenas are cut from the end of the free PSRAM. Shared parts come from its start, or one that outlives its first user would split the pool.

**The start:**

1. Core 0 opens the file with the starter's rights and the `x` bit, **each time,** before anything is looked up.
2. Is it OS/ABI 65, root's, writable by nobody else, in directories that are root's alone, up to the top, without a link? If not, the copy gets its code for itself, by the same way, and is never in the list.
   `files_untrusted_why()` makes this check for a warning today. It lets sticky directories and errors pass, so a strict one of its own is needed.
3. Core 0 reads the file **once**, from start to end, and hashes it. The data goes into the new arena. If a part of the same length is there, the code is only hashed, and at the end the hash decides: the same means one user more. Otherwise the code is read into a new part and hashed again, and that hash is kept.
4. The routine relocates the data. The program starts with r9 set.

**The list of shared parts** has the hash, the place, the users, and "being loaded" or "ready". Its rules are those of shared-library-trial.md §5: the reference is a field of the program's record, given back with its memory and never by a mechanism beside it.

**The safety rules stay as they are:** only programs in root's directories, nothing a user controls in a shared part (no byte, no place, no size), and the privileged part reads no symbol and no relocation.

## 6. Steps

| | What | Tests | We stop when |
|---|---|---|---|
| **1. r9 in the compiler** | §4 behind an option; the linker orders the data, writes the pairs and OS/ABI 65. Today's form stays the default. No change to SOS | the random programs and the type tests in both forms; a test for each kind of address and pointer; the emulator's loader puts code and data at unrelated places, a different distance each run | code gets larger than today's by more than 1 % in `mail`, `irc` or `cc`; any of the eight programs over 5 % slower on the board |
| **2. Two bases in the loader** | files of OS/ABI 65 load, each copy with its own code. The routine from flash | damaged files and the fuzzer as for ELF, with GCC's FDPIC files and ours; the hostile programs; each check taken out once | the privileged part has to read relocations, or believe a number from the box |
| **3. The list, not wired in** | a pure module: every order of start, end, kill, failure, reset | PC, all orders of up to four users, a fuzzer | the count needs a release that isn't tied to the program's own memory |
| **4. Sharing** | §5 whole, behind a build switch | emulator: one is killed in its start while another waits for the part; the last user goes while core 0 writes out one of its constants; core 1's reset with two users; `read()` into shared code; a user's copy of root's file. Freed parts are filled with an instruction that faults | any of these fails for a reason of the design |
| **5. dev-4** | `mail`, `irc`, `cc` twice, with the hostile programs beside them | memory back after the last end; start times first and second; the eight programs against today's form | a second start takes over 50 ms longer than today's; memory is missing at the end |

**After step 1 there is something to keep** (smaller programs), and after step 2 the way to code in flash is open. Steps 3 to 5 are for sharing alone. The limits are proposals.

**Effort:** the session that wrote the compiler estimated 150 lines in the generator and 400 in the linker for all of FDPIC. This part leaves out names and jumps, so it is less. The loader's part isn't estimated.

## 7. The allocator

TLSF comes to programs before this (Worker C). So that each program has its own heap once the library is shared:

1. **All state is in the program's memory.** The control block lies at the start of the heap, made by the first `malloc()`. The library has one pointer to it, an ordinary static variable: with r9 each program has its own.
2. **No address of a variable in a constant or in initialised data,** no table of functions, no hook set from outside. TLSF's lists point into the control block and the heap only, which is right as it is.
3. **No constructor.** A program that never allocates pays nothing.
4. **No `printf()` in it.** Upstream's checks call it, and that brings 9.6 KB of `vfprintf()` into every program.
5. **Memory comes through `sbrk()`,** whose two variables are static in `sos.c` and need no change. Whether the heap is taken whole at once or in steps is a choice for speed and for programs that call `sbrk()` themselves.
6. **`malloc()`, `free()` and the others are one set.** A program with a `malloc()` of its own stays static later: memory from the library's `strdup()` would otherwise go to the wrong `free()`.

**Its size matters more than sharing does.** The firmware's settings give a control block of 2,396 bytes, 15 % of the 16 KB heap of `irc` and Tetris. With 16 classes in place of 32 it is 1,312. Today's allocator needs 4 bytes.

Nothing in it has to know whether the library is shared.

## 8. The firmware's services

**There is nothing to share for them.** `gunzip`'s service (#2114) runs code that lies in the firmware's flash once, for any number of users and for core 0 as well. It has no fixed variables, and brings its state in its own memory. TLS, SSH and
the web server are planned the same way ([services.md](services.md) §2). No program on the card carries a copy of zlib or wolfSSL: `mail` gets TLS by a call.

So this plan neither helps the services nor waits for them. It would be otherwise if a service became a file on the card, which nobody has proposed.

## 9. Open: whose memory it is

**There is no limit for each user today.** A program has a limit (`-m`, or what its file says), and all share the PSRAM. So the question is smaller than it sounded:

| | `-m` counts | What a second user sees | |
|---|---|---|---|
| **A. Nobody's** | variables, heap, stack | the same heap, whoever was first | **recommended** |
| B. Everybody's | the code as well, in full, for each | the same as today; the sum of all programs is more than what is taken | the least change to what `-m` means |
| C. The first one's | the code, for the first | `-m` gives another heap depending on who else is there | no |

- **Recommended: A.** `ps` shows each program's own memory, and a line of its own for a shared part, with its size and users.
- **A start never needs more than today.** With the code there already it needs less, otherwise as much. So nobody's start can fail because of sharing.
- **After an update** programs that run keep the old part, new ones get the new one. Both are there until the last old copy ends. Today each old copy keeps its code too, so that isn't new. The log of a fault should name the part's hash, or nobody knows which version it was.
- **What it depends on for a second user:** the right to start the file (checked each time) and free PSRAM. Not on the first one going on: the part stays until its last user has ended.
- **One thing can be learned:** a faster start says that somebody else runs the program. `ps` shows that to everyone already.
- **A part whose last user ended is freed at once.** Keeping it for the next start would save the loading, but then somebody has to decide when it goes. Not now.
