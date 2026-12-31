# A trial of shared libraries (FDPIC)

**Draft, nothing built.** It continues [program-file.md](program-file.md) §8 and §9: the format is decided (FDPIC as its ABI says), and
this is the smallest thing that shows whether it works on our boards. It comes after the switch to our own compiler. Shared libraries
are for the Pico Plus 2 W, as programs are.

## 1. In short

- **The trial:** one library, the C library as `libc.so.1`, and two programs that use it at the same time.
- **What is new in the loader:** a program's code and data get an address each, a library is a second pair, and a routine in the box
  connects names. The privileged part still reads no symbol and no relocation.
- **What is new in the compiler:** register r9 holds the address of a module's data, and a function pointer points to a pair of words.
- **It saves little memory, and with `mail` it costs some** (§2). The reasons for it are repairs in one place, smaller files, and the way to
  shared program code.

## 2. What it would save

Bytes of code, all built by our compiler as it is now, without an optimiser. The C library has musl's strings, `stdlib` and time (local
branch):

| | `mail` | `irc` | Tetris | the whole library |
|---|---|---|---|---|
| its own code | 257,979 | 92,542 | 6,379 | |
| taken from the C library today | 32,973 | 41,309 | 29,276 | 47,575 without maths, 141,729 with |
| more code for r9 (below) | 23,412 | 8,840 | 576 | 3,872 without maths |

- **r9 is loaded again after every call:** 4 bytes for each call and 4 for each function that calls, close to 10 %. That is the simple rule
  that is always right (§6). The figures count the calls in today's object files; nothing was built this way yet.
- **Maths is two thirds of the library**, and these programs hardly use it. So the trial's library leaves it out; it stays a static library,
  `libm.a`.

What is in memory at the same time, code only:

| Programs at once | Static | Shared | |
|---|---|---|---|
| `mail` and `irc` | 74,282 | 83,699 | 9 KB **more** |
| `irc` and Tetris | 70,585 | 60,863 | 10 KB less |
| Tetris twice | 58,552 | 52,599 | 6 KB less |
| `mail`, `irc`, and Tetris twice | 132,834 | 84,851 | 47 KB less |

("Static" is what they take from the library, "shared" the library once and everybody's extra code. Descriptors aren't counted.)

- **On the card** `mail` gets 10 KB smaller, `irc` 32 KB, Tetris 29 KB of its 36.
- **A better rule for r9** would change this most: no reload after a call to a function of the same file. It is safe only if every function
  gives r9 back as it got it. Our compiler's would, GCC's needn't.
- **Speed:** a call into the library costs four more instructions, and each call one load. The trial measures it.

## 3. The files

A module is a program or a library: ELF, `ET_DYN`, OS/ABI 65, with one segment to read and run and one to read and write.

| | Program | Library |
|---|---|---|
| Note `SOS` (calls' version, heap) | yes | yes, its heap is ignored |
| `DT_NEEDED` | `libc.so.1` or none | none in the trial |
| `DT_SONAME`, `DT_HASH`, `.dynsym` | only names it takes | the names it offers |
| `DT_PLTGOT` | required | required |

**`DT_PLTGOT` gives r9's value for a module.** The ABI has it in every module. GNU ld 2.47 leaves it out where there is no PLT, seen with
a small library, so a file made that way is refused with a message, or the library gets a symbol at that place. Ours always writes it.

**Relocations in the file**, all in the writable segment; any other number is refused:

| Number | Name | What the routine writes |
|---|---|---|
| 23 | `R_ARM_RELATIVE` | the word there, moved by the base of the segment it points into |
| 21 | `R_ARM_GLOB_DAT` | the address of a name's data |
| 2 | `R_ARM_ABS32` | the same plus the word there: a pointer to another module's data in initialised data |
| 163 | `R_ARM_FUNCDESC` | the address of a function's one descriptor (§5) |
| 164 | `R_ARM_FUNCDESC_VALUE` | two words: the function's address and its module's r9 |

A weak name that nobody has gives 0, for a function too: not a descriptor with 0 in it, or the program's test for it would fail.

Everything is looked up at the start. The ABI's lazy lookup isn't built; it would need code that writes descriptors while the program runs.

## 4. In memory

```
shared:       | libc code, constants |                      one copy, made by core 0, a count of users
program A:    | code, constants | libc's data | A's data | heap ... | stack | arguments |
program B:    | code, constants | libc's data | B's data | heap ... | stack | arguments |
```

- **A module has two bases**, one for each segment. An address in a file belongs to the segment whose range holds it; an address in neither
  is damage. The two ranges don't touch in the file, so that an end address isn't taken for the other's start: the linker leaves a gap.
- **Each program has the library's data for itself:** `errno`, stdio's buffers, the heap's lists, the time zone. That is 5.7 KB today. So
  one program's `errno` or half-written line is never another's, and nothing in the shared part can be written by anybody.
- **The heap and the stack belong to the program.** The library's `sbrk()` asks SOS for their limits, as today.
- **The program's own code** is in the program's arena in the trial. Sharing it between two copies is the same step with another file and
  comes later (program-file.md §8).

**Protection.** The chip has eight regions for each core. The table changes with the turns, so programs don't add up:

| Region | Today | With one library |
|---|---|---|
| The program's code: read, run | 1 | 1 |
| Data, heap, stack: read, write | 1 | 1 |
| The library's code: read, run | | 1 |
| The routine of §5, only during the start | in the code region | 1 |
| **In use, of 8** | **2** | **3, and 4 during the start** |

A second library (SOS's own code for screens) makes it 4 and 5. Three are left then, one of which code in flash wouldn't need: a region
covers flash as it does PSRAM.

**The check of pointers in calls gets a third range.** `box_may()` knows a program's code and data. A program may well pass a constant of the
library to `write()`, so the library's code counts as readable. Forgetting this looks like a fault of the library.

## 5. Who does what at a start

1. **Core 0** opens the program and works out its layout from the header, as now, with two bases. For OS/ABI 65 it leaves room in the data
   region for one library's data, whose size it reads from the library's header.
2. **Which library:** the trial knows one, at a fixed path in a directory of root's. Core 0 opens it if the program's note asks for
   libraries (the note's third word, kept free for this). It must be root's and writable by nobody else, as must its directory;
   otherwise the program doesn't start.
3. **Is it in memory already?** Core 0 reads the library's file and compares its SHA-256 with that of the copy in memory. The same: one user
   more. Another: a second copy. The trial measures what the reading costs; a cheaper sign that a file is unchanged can come later.
4. **Core 0 clears the memory, loads the parts**, and gives the routine a description: for each module its two bases, their lengths, and
   where its dynamic section is.
5. **The routine, in the box**, checks each table's bounds before it uses it, compares `DT_NEEDED` with the library's `DT_SONAME`,
   relocates the library's data, then the program's. A name that isn't found ends the start with that name in the message.
6. **The program starts** at its entry with r9 set to its own value; r0 to r2 as now. The ABI's load maps in r7 and r8 are not passed: they
   are for a program that relocates itself, and here that is done.

**Names.** The routine searches the library with its `DT_HASH`, then the program. **A program can't replace a library's function:** calls
inside the library are bound when it is linked. So a program's own `malloc()` serves the program alone, and `strdup()` still uses the library's;
they mustn't be mixed. C allows neither, but some programs do it; those stay static.

**One descriptor for each function.** Two pointers to `strcmp` must be equal, wherever they were taken. So for `R_ARM_FUNCDESC` the routine
makes one descriptor per function in a table in the program's data and finds it again by address. The table's room is the number of such
relocations, counted first. The defining module asks for its own offered functions the same way; only static and hidden functions have a
descriptor made by the linker.

**Where a function's address crosses between program and firmware** it is plain code, with its Thumb bit, never a descriptor. There is one such
place, the entry in the file's header. No call of `src/native/abi.h` takes a function. `.init_array` and `.fini_array` aren't used by us and
their meaning differs between tools, so a file that has them is refused in the trial.

**The count of users.** Core 0 keeps a list of shared parts: hash, place, users. One more user is counted before anything of the program is
loaded, and one less only after core 1 has reported that the program has ended and its regions are out of the table, also after a kill, a
fault or a failed start. At zero the memory is freed. **This is the one new way to harm others:** memory freed while somebody still runs in it.
So the list is a pure module with a test of every order of starts and ends, and a fuzzer.

**Rights.** The library runs with its program's rights, no others. It is read by core 0 as the system's file, so a user needs no right to it.
No variable, option or folder of a user names another library.

## 6. The compiler and its linker

| | Change |
|---|---|
| Own data | offset from r9 in place of an offset from PC. Constants beside the code stay with PC |
| Data of another file, also `extern const` | its address from the table at r9: the compiler can't know where it lies |
| A function's address | the address of a descriptor: r9 plus an offset for a static function, from the table for any other |
| A call through a pointer | r9 from the pair's second word, then a jump to the first |
| r9 over calls | saved in the frame by every function that calls, and loaded again after each call, wherever it goes |
| Initialised data | function addresses there become relocation 163 |
| Linker | `-shared`, a name, a list of names to offer, `DT_HASH`, `DT_NEEDED`, PLT entries of 16 bytes, descriptors, the gap of §4 |
| Assembly in a program that names r9 | refused |
| Runtime helpers | each module has its own, hidden: no call leaves the module for a 64-bit division |

A build switch chooses between this and today's PC-relative code. Static programs stay as they are, and the default stays static in the trial.

**Effort**, an estimate by the session that writes the compiler, from reading its code: about 150 lines in the generator, 400 in the
linker, about 3 hours of its time with checks and review. The generator is the small part: calls and addresses are each made in one or two
places. Of TinyCC's own linker for shared libraries little is usable: its PLT entries are ARM instructions, which the M33 can't run, it knows none
of the FUNCDESC relocations, and by reading it exports hidden names too.

**The order: GCC and GNU ld first.** Both make such files today, so the loader is proved before our compiler can write one. Then our
generator with GNU ld, then our linker: each half is tested against a proven other half.

## 7. The C library

- **musl's own dynamic loader isn't used**, nor its start code: §5 does that work, and `_start` in `sdk/start` stays.
- **What it offers is a list**, `libc.names`: the names in our headers. All else stays hidden. A name in the list is a promise as long as the
  file is called `libc.so.1`; so are the sizes of `FILE`, `struct tm`, `struct stat` and `jmp_buf`, and `time_t`, which
  gets 64 bits before this for that reason.
- **`errno` is a function's result** (`__errno_location()`), done on the local branch. `stdin`, `stdout`, `stderr`, `environ` and `tzname`
  are data that programs name, so they go through the table.
- **`setjmp`** is the one assembly file. It saves r9 already; the caller loads its own again after the return, as after any call.
- **Pointers the library calls** (`qsort`, `bsearch`, `atexit`, stdio's functions) work by themselves once they are compiled this way.
- **stdio** isn't replaced by musl's before the trial has passed.

## 8. Code in flash, later

Nothing in the shared part is written after loading, and it finds its data by r9. So it runs from any address, also in flash, without a change to
the file or the compiler. Core 0's list then says "in flash at" in place of "in PSRAM at". Missing for it are the things
in program-file.md §8: blocks, updates while it is in use, wear, and what a secured board says to unsigned code there. The trial puts nothing
into flash.

## 9. The trial

| Step | What | Passes when |
|---|---|---|
| 1 | GCC and GNU ld: the library and two small programs, loaded on the PC by the pure loader, run in the emulator `run.py` | the C library's tests print what the static ones print, and the cases below |
| 2 | Loader, routine and list of users in the firmware, behind a build switch | host tests, fuzzers for headers and tables, damaged files refused |
| 3 | The firmware in the emulator: two programs at once, one ends, is killed or faults while the other works in the library | the other goes on; no memory is missing at the end |
| 4 | The same on dev-4, with `irc` and a program that calls the library all the time | as in 3, and the times below |
| 5 | Our compiler makes the same files | steps 1, 3 and 4 again, also mixed with GCC's |

**Cases of step 1:** function pointers compared across modules; a callback from the library into the program; a table of functions in
initialised data; a weak function that is missing; `setjmp` in the program and `longjmp` from a callback of the library.

Measured on dev-4, against the same programs linked statically: the time of a start, first and second; memory with one, two and four programs; the
seven speed programs of the compiler's last run.

**We stop, and stay with static programs, when**
- speed: a program that uses strings and sorting gets more than 10 % slower, from the calls alone;
- start: a small program's second start takes over 50 ms longer than a static one's;
- memory: `irc` and Tetris together need more than their static sum;
- safety: the auditor finds that the privileged part must read symbols or relocations after all, or the count of users can't be made
  simple enough to test in full;
- effort: our compiler's part turns out to be more than the optimisations that the user wants first.

These limits are proposals. What remains in any case is the loader with two bases, which code in flash needs too.

**Not in the trial:** a second library, versions of names, `dlopen()`, loading by a program's own path, threads, C++, sharing a program's own
code, and the Pico 2 W.

## 10. For the user to decide

1. Whether repairs in one place and smaller files are reason enough: memory is won only with several small programs at once (§2).
2. Whether the trial comes before the compiler's optimisations or after them. Optimised code also makes the library smaller.
3. The limits in §9.
